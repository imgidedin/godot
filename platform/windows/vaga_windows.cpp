/**************************************************************************/
/*  vaga_windows.cpp                                                      */
/**************************************************************************/

#ifdef TOOLS_ENABLED

#include "vaga_windows.h"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

// O desenho (docs/sistemas/godot-proprio.md, "A vaga na maquina"):
// - As vagas sao VAGAS mutex com nome, VAGA_NOME, as mesmas que a fila das sessoes pega
//   (tools/fila_maquina.py, VAGA): um contador so para os Godots da maquina, de dentro e de fora da
//   fila. Um semaforo de contagem VAGAS nao serve: ele nao tem dono, e a vaga de um processo que morre
//   sem soltar (taskkill /F, queda) nao volta nunca. O mutex de quem morre fica abandonado, e a proxima
//   espera o pega (WAIT_ABANDONED conta como pegar).
// - O mutex e da linha que o pega. A linha principal pega no inicio do main e solta na saida; a de
//   carona (abaixo) pega e fica viva ate a saida.
// - Quem segura a vaga N se anuncia em QUEM_NOME (um pedaco de memoria com nome, que some quando o
//   dono fecha ou morre): "pid<TAB>origem<TAB>texto", origem "fila" (uma rodada da fila: a sessao e o
//   que roda) ou "fora" (um Godot por fora dela: o exe e os argumentos). E o que a espera mostra, e o
//   que o --estado da fila le.
// - Carona: o Godot aberto dentro de uma vaga nao pega outra: pegar esperaria uma vaga que o proprio
//   dono pode estar segurando (com as 4 assim, ninguem sairia). Dois caminhos, um para cada dono:
//   - a rodada da fila: ela cria a marca dela (CARONA em tools/fila_maquina.py) e quem abre o Godot da
//     rodada passa o nome so a ele, `--vaga-carona=<nome>` nos argumentos do motor. Explicito, e nao
//     pela arvore: o pai do Godot da rodada (o node do MCP) abre outros Godots que nao sao dela (o
//     editor), e esses pegam a vaga deles;
//   - um Godot com vaga (o editor rodando o jogo, um teste que abre o jogo, o jogo que importa por um
//     script): ele cria a marca MARCA_NOME com o proprio pid, e o Godot que nasce sobe pela arvore de
//     processos e roda na vaga do primeiro ancestral com ela. A carona cria a sua tambem (os filhos dela
//     vao junto).
//   A marca dura enquanto o dono a segura aberta; a carona olha a cada CARONA_OLHAR_MS e, quando ela
//   some (o dono saiu, a rodada da fila acabou, o gerente de projetos que abre o editor fechou), pega
//   uma vaga propria: sem teto, porque o processo ja esta rodando, mas avisando no stderr enquanto
//   espera (sem a janela: o jogo ja esta aberto). Ela passa a contar como um Godot a mais enquanto
//   espera; a fila mata a rodada inteira no teto, entao quem fica assim e o filho de um Godot de fora
//   da fila que fechou antes dele.
// - Sem vaga, espera com teto (VAGA_ESPERA_S, ou o `--vaga-espera=<s>`), escrevendo no stderr quem
//   espera e quem esta com as vagas, e, no exe que abre janela, mostrando uma janela pequena com a
//   lista e um Cancelar; passou do teto (ou cancelou), sai com VAGA_SEM_VAGA.

namespace {

constexpr int VAGAS = 4; // igual a VAGAS em tools/fila_maquina.py do jogo: mudar junto
// A espera de quem chega por fora da fila: igual ao TETO_PISO de tools/fila_maquina.py (o teto de
// uma rodada sem estimativa): quem espera mais que isso esta atras de algo travado ou de uma medida
// longa. Mudar junto. Nao corre com o teto da fila (124): o Godot de uma rodada vai de carona e nunca
// espera aqui; so espera quem veio por fora dela.
constexpr DWORD VAGA_ESPERA_S = 600;
constexpr DWORD AVISO_MS = 30000; // so o intervalo entre um aviso e outro no stderr; nao muda a espera
constexpr DWORD JANELA_MS = 1000; // de quanto em quanto a janela de espera refaz a lista e o tempo
constexpr DWORD CARONA_OLHAR_MS = 1000; // de quanto em quanto a carona olha se a marca do dono ainda existe
constexpr int ARVORE_MAX = 64; // ancestrais olhados, no maximo
constexpr DWORD QUEM_BYTES = 1024; // igual a QUEM_BYTES em tools/fila_maquina.py: mudar junto
constexpr int QUEM_CHARS = QUEM_BYTES / sizeof(wchar_t);
// Os nomes, iguais aos de tools/fila_maquina.py (VAGA, MARCA, QUEM): mudar junto.
const wchar_t VAGA_NOME[] = L"Local\\jornada_godot_vaga_%d";
const wchar_t MARCA_NOME[] = L"Local\\jornada_godot_com_vaga_%lu";
const wchar_t QUEM_NOME[] = L"Local\\jornada_godot_vaga_%d_quem";
const wchar_t OPCAO_ESPERA[] = L"--vaga-espera=";
const wchar_t OPCAO_CARONA[] = L"--vaga-carona="; // o nome da marca da rodada da fila (CARONA em tools/fila_maquina.py)
const wchar_t OPCAO_TITULO[] = L"--titulo=";

HANDLE vagas[VAGAS] = {};
int vaga_minha = -1; // a vaga da linha principal
HANDLE quem_minha = nullptr; // o anuncio dela
HANDLE marca = nullptr;
wchar_t carona_marca[128] = {}; // a marca do dono em cuja vaga este roda (a da rodada, ou a MARCA_NOME do Godot)
HANDLE carona_dono = nullptr; // o Godot dono, pela arvore (aberto: o pid nao e reusado enquanto olhamos a marca)
HANDLE carona_fim = nullptr; // o main saindo
HANDLE carona_linha = nullptr;
wchar_t descricao[QUEM_CHARS] = {}; // o exe e os argumentos deste processo, para o anuncio
wchar_t titulo[128] = {}; // o --titulo do jogo, se veio, para a janela

void fechar(HANDLE &r_h) {
	if (r_h) {
		CloseHandle(r_h);
		r_h = nullptr;
	}
}

bool nascimento(HANDLE p_processo, ULONGLONG &r_quando) {
	FILETIME criado, saiu, nucleo, usuario;
	if (!GetProcessTimes(p_processo, &criado, &saiu, &nucleo, &usuario)) {
		return false;
	}
	r_quando = (ULONGLONG(criado.dwHighDateTime) << 32) | criado.dwLowDateTime;
	return true;
}

// Se a marca existe. Abre e fecha: segurar o handle a manteria viva depois de o dono a fechar.
bool existe(const wchar_t *p_nome) {
	HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, p_nome);
	if (!h) {
		return false;
	}
	CloseHandle(h);
	return true;
}

bool tem_marca(DWORD p_pid) {
	wchar_t nome[64];
	_snwprintf_s(nome, 64, _TRUNCATE, MARCA_NOME, (unsigned long)p_pid);
	return existe(nome);
}

bool marcar() {
	wchar_t nome[64];
	_snwprintf_s(nome, 64, _TRUNCATE, MARCA_NOME, (unsigned long)GetCurrentProcessId());
	marca = CreateEventW(nullptr, TRUE, FALSE, nome);
	return marca != nullptr;
}

// Anuncia que este processo segura a vaga `p_vaga` (QUEM_NOME). Devolve o handle, que o dono fecha
// antes de soltar a vaga.
HANDLE anunciar(int p_vaga) {
	wchar_t nome[64];
	_snwprintf_s(nome, 64, _TRUNCATE, QUEM_NOME, p_vaga);
	HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, QUEM_BYTES, nome);
	if (!h) {
		return nullptr;
	}
	wchar_t *v = (wchar_t *)MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, QUEM_BYTES);
	if (v) {
		_snwprintf_s(v, QUEM_CHARS, _TRUNCATE, L"%lu\tfora\t%ls", (unsigned long)GetCurrentProcessId(), descricao);
		UnmapViewOfFile(v);
	}
	return h;
}

struct Quem {
	unsigned long pid = 0;
	bool fila = false;
	wchar_t texto[QUEM_CHARS] = {};
};

// Quem segura cada vaga, pelos anuncios. Devolve quantas tem dono anunciado.
int ler_quem(Quem r_quem[VAGAS]) {
	int n = 0;
	for (int i = 0; i < VAGAS; i++) {
		r_quem[i] = Quem();
		wchar_t nome[64];
		_snwprintf_s(nome, 64, _TRUNCATE, QUEM_NOME, i);
		HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, nome);
		if (!h) {
			continue;
		}
		const wchar_t *v = (const wchar_t *)MapViewOfFile(h, FILE_MAP_READ, 0, 0, QUEM_BYTES);
		if (v) {
			wchar_t linha[QUEM_CHARS];
			wcsncpy_s(linha, QUEM_CHARS, v, _TRUNCATE);
			UnmapViewOfFile(v);
			wchar_t *origem = wcschr(linha, L'\t');
			wchar_t *texto = origem ? wcschr(origem + 1, L'\t') : nullptr;
			if (texto) {
				*origem = 0;
				*texto = 0;
				r_quem[i].pid = wcstoul(linha, nullptr, 10);
				r_quem[i].fila = wcscmp(origem + 1, L"fila") == 0;
				wcsncpy_s(r_quem[i].texto, QUEM_CHARS, texto + 1, _TRUNCATE);
				n++;
			}
		}
		CloseHandle(h);
	}
	return n;
}

// Os mesmos anuncios numa linha, para o stderr.
void quem_em_linha(char *r_texto, size_t p_tamanho) {
	Quem quem[VAGAS];
	ler_quem(quem);
	size_t usado = 0;
	r_texto[0] = 0;
	for (int i = 0; i < VAGAS && usado + 1 < p_tamanho; i++) {
		if (!quem[i].pid) {
			continue;
		}
		const int escrito = snprintf(r_texto + usado, p_tamanho - usado, "%svaga %d: %s, pid %lu, %ls", usado ? "; " : "com as vagas: ", i,
				quem[i].fila ? "fila" : "fora da fila", quem[i].pid, quem[i].texto);
		if (escrito < 0) {
			break;
		}
		usado += size_t(escrito);
	}
	if (!usado) {
		snprintf(r_texto, p_tamanho, "nenhuma vaga anunciada");
	}
}

// O ancestral mais perto com a marca, ou 0; em `r_processo`, o processo dele aberto. Cada ancestral e
// aberto antes de olhar a hora em que nasceu e a marca: com o handle aberto o Windows nao da o pid a
// outro, entao a marca e a hora sao do mesmo processo (o pai que morreu e teve o pid reusado nasceu
// depois do filho: a arvore acaba ali).
DWORD ancestral_com_vaga(HANDLE &r_processo) {
	r_processo = nullptr;
	HANDLE foto = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (foto == INVALID_HANDLE_VALUE) {
		return 0;
	}
	int cap = 1024;
	int n = 0;
	PROCESSENTRY32W *lista = new PROCESSENTRY32W[cap];
	PROCESSENTRY32W pe;
	pe.dwSize = sizeof(pe);
	for (BOOL ok = Process32FirstW(foto, &pe); ok; ok = Process32NextW(foto, &pe)) {
		if (n == cap) {
			PROCESSENTRY32W *maior = new PROCESSENTRY32W[cap * 2];
			memcpy(maior, lista, sizeof(PROCESSENTRY32W) * cap);
			delete[] lista;
			lista = maior;
			cap *= 2;
		}
		lista[n++] = pe;
	}
	CloseHandle(foto);

	DWORD atual = GetCurrentProcessId();
	ULONGLONG atual_nasceu = 0;
	DWORD achou = 0;
	if (nascimento(GetCurrentProcess(), atual_nasceu)) {
		for (int nivel = 0; nivel < ARVORE_MAX && !achou; nivel++) {
			DWORD pai = 0;
			for (int i = 0; i < n; i++) {
				if (lista[i].th32ProcessID == atual) {
					pai = lista[i].th32ParentProcessID;
					break;
				}
			}
			if (pai == 0 || pai == atual) {
				break;
			}
			HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pai);
			ULONGLONG pai_nasceu;
			if (!h || !nascimento(h, pai_nasceu) || pai_nasceu > atual_nasceu) {
				if (h) {
					CloseHandle(h);
				}
				break;
			}
			if (tem_marca(pai)) {
				achou = pai;
				r_processo = h;
			} else {
				CloseHandle(h);
				atual = pai;
				atual_nasceu = pai_nasceu;
			}
		}
	}
	delete[] lista;
	return achou;
}

// Escreve no fim de `r_texto` (de `p_cap` caracteres, `r_usado` ja usados), cortando no fim.
void anexar(wchar_t *r_texto, size_t p_cap, size_t &r_usado, const wchar_t *p_formato, ...) {
	if (r_usado + 1 >= p_cap) {
		return;
	}
	va_list a;
	va_start(a, p_formato);
	const int e = _vsnwprintf_s(r_texto + r_usado, p_cap - r_usado, _TRUNCATE, p_formato, a);
	va_end(a);
	r_usado = e < 0 ? wcslen(r_texto) : r_usado + size_t(e);
}

// A janela de espera, no exe que abre janela: quem abre sem console (o Jogar.bat, o Estudio.bat, o
// abrir_editor do MCP) ve que o jogo espera vaga, e quem a segura. So Win32, sem o motor (ele ainda
// nao subiu).
struct Janela {
	HWND janela = nullptr;
	HWND cabecalho = nullptr;
	HWND itens[VAGAS] = {}; // uma linha por vaga, cortada com reticencias
	HWND rodape = nullptr;
	HFONT fonte = nullptr;
	bool cancelou = false;

	static LRESULT CALLBACK proc(HWND p_janela, UINT p_msg, WPARAM p_w, LPARAM p_l) {
		Janela *j = (Janela *)GetWindowLongPtrW(p_janela, GWLP_USERDATA);
		switch (p_msg) {
			case WM_COMMAND:
				if (LOWORD(p_w) == IDCANCEL && j) {
					j->cancelou = true;
				}
				return 0;
			case WM_CLOSE:
				if (j) {
					j->cancelou = true;
				}
				return 0;
			case WM_CTLCOLORSTATIC:
				SetBkMode((HDC)p_w, TRANSPARENT);
				return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
		}
		return DefWindowProcW(p_janela, p_msg, p_w, p_l);
	}

	void abrir() {
		const HINSTANCE inst = GetModuleHandleW(nullptr);
		WNDCLASSEXW c = {};
		c.cbSize = sizeof(c);
		c.lpfnWndProc = proc;
		c.hInstance = inst;
		c.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
		c.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
		c.lpszClassName = L"JornadaVaga";
		RegisterClassExW(&c);

		HDC tela = GetDC(nullptr);
		const int dpi = GetDeviceCaps(tela, LOGPIXELSY);
		ReleaseDC(nullptr, tela);
		auto px = [dpi](int p_v) { return MulDiv(p_v, dpi, 96); };
		NONCLIENTMETRICSW m = {};
		m.cbSize = sizeof(m);
		if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(m), &m, 0)) {
			fonte = CreateFontIndirectW(&m.lfMessageFont);
		}

		wchar_t legenda[256];
		_snwprintf_s(legenda, 256, _TRUNCATE, titulo[0] ? L"Jornada: esperando vaga (%ls)" : L"Jornada: esperando vaga%ls", titulo);
		const DWORD estilo = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
		RECT r = { 0, 0, px(560), px(230) };
		AdjustWindowRectEx(&r, estilo, FALSE, 0);
		RECT area;
		SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
		const int w = r.right - r.left;
		const int h = r.bottom - r.top;
		janela = CreateWindowExW(0, c.lpszClassName, legenda, estilo, area.left + (area.right - area.left - w) / 2,
				area.top + (area.bottom - area.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
		if (!janela) {
			return;
		}
		SetWindowLongPtrW(janela, GWLP_USERDATA, (LONG_PTR)this);
		auto rotulo = [&](int p_y, int p_h, DWORD p_estilo) {
			HWND r = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | p_estilo,
					px(14), px(p_y), px(532), px(p_h), janela, nullptr, inst, nullptr);
			if (fonte) {
				SendMessageW(r, WM_SETFONT, (WPARAM)fonte, FALSE);
			}
			return r;
		};
		cabecalho = rotulo(12, 20, 0);
		for (int i = 0; i < VAGAS; i++) {
			itens[i] = rotulo(40 + i * 22, 20, SS_ENDELLIPSIS);
		}
		rodape = rotulo(40 + VAGAS * 22 + 10, 40, 0);
		HWND botao = CreateWindowExW(0, L"BUTTON", L"Cancelar", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
				px(560 - 14 - 96), px(230 - 12 - 30), px(96), px(30), janela, (HMENU)(INT_PTR)IDCANCEL, inst, nullptr);
		if (fonte) {
			SendMessageW(botao, WM_SETFONT, (WPARAM)fonte, FALSE);
		}
		// (sem tirar o foco de quem esta na frente: a janela aparece, e quem quer cancelar clica nela)
		ShowWindow(janela, SW_SHOWNOACTIVATE);
		UpdateWindow(janela);
	}

	void atualizar(ULONGLONG p_esperou_ms, DWORD p_teto_ms) {
		if (!janela) {
			return;
		}
		Quem quem[VAGAS];
		const int n = ler_quem(quem);
		wchar_t t[QUEM_CHARS + 64];
		size_t usado = 0;
		anexar(t, QUEM_CHARS + 64, usado, L"Esperando vaga: %d jogos abertos por sess\u00f5es", n);
		trocar(cabecalho, t);
		int linha = 0;
		for (int i = 0; i < VAGAS; i++) {
			if (quem[i].pid) {
				usado = 0;
				anexar(t, QUEM_CHARS + 64, usado, L"\u2022 %ls%ls", quem[i].fila ? L"" : L"fora da fila: ", quem[i].texto);
				trocar(itens[linha++], t);
			}
		}
		while (linha < VAGAS) {
			trocar(itens[linha++], L"");
		}
		const ULONGLONG resta = p_teto_ms > p_esperou_ms ? (p_teto_ms - p_esperou_ms) / 1000 : 0;
		usado = 0;
		anexar(t, QUEM_CHARS + 64, usado, L"No m\u00e1ximo %d Godots na m\u00e1quina. Abre sozinho quando um fechar; desiste em %llu:%02llu.",
				VAGAS, resta / 60, resta % 60);
		trocar(rodape, t);
	}

	// (so troca o texto que mudou: refazer o mesmo a cada segundo pisca)
	static void trocar(HWND p_rotulo, const wchar_t *p_texto) {
		wchar_t agora[QUEM_CHARS + 64];
		GetWindowTextW(p_rotulo, agora, QUEM_CHARS + 64);
		if (wcscmp(agora, p_texto) != 0) {
			SetWindowTextW(p_rotulo, p_texto);
		}
	}

	void processar() {
		MSG m;
		while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
			if (!janela || !IsDialogMessageW(janela, &m)) {
				TranslateMessage(&m);
				DispatchMessageW(&m);
			}
		}
	}

	void fechar() {
		if (janela) {
			DestroyWindow(janela);
			janela = nullptr;
			processar();
		}
		if (fonte) {
			DeleteObject(fonte);
			fonte = nullptr;
		}
		UnregisterClassW(L"JornadaVaga", GetModuleHandleW(nullptr));
	}
};

constexpr int ESPERA_TETO = -1;
constexpr int ESPERA_FALHOU = -2;
constexpr int ESPERA_CANCELADA = -3;

// Espera uma das vagas, olhando antes `p_antes` (o main saindo, na carona). Devolve o indice em
// `p_handles` (0 = `p_antes`, se veio), ou ESPERA_*. Com `p_janela`, mostra a janela de espera.
int esperar(HANDLE p_antes, DWORD p_teto_ms, const char *p_quem, bool p_janela) {
	HANDLE handles[VAGAS + 1];
	DWORD n = 0;
	if (p_antes) {
		handles[n++] = p_antes;
	}
	for (int i = 0; i < VAGAS; i++) {
		handles[n++] = vagas[i];
	}
	DWORD r = WaitForMultipleObjects(n, handles, FALSE, 0);
	if (r == WAIT_TIMEOUT) {
		Janela janela;
		if (p_janela) {
			janela.abrir();
		}
		const ULONGLONG inicio = GetTickCount64();
		ULONGLONG proximo_aviso = 0;
		while (r == WAIT_TIMEOUT || r == WAIT_OBJECT_0 + n) {
			const ULONGLONG esperou = GetTickCount64() - inicio;
			if (p_teto_ms != INFINITE && esperou >= p_teto_ms) {
				janela.fechar();
				return ESPERA_TETO;
			}
			if (janela.cancelou) {
				janela.fechar();
				return ESPERA_CANCELADA;
			}
			if (esperou >= proximo_aviso) {
				char texto[2048];
				quem_em_linha(texto, sizeof(texto));
				if (p_teto_ms == INFINITE) {
					fprintf(stderr, "Godot %lu (%s): esperando uma vaga ha %llu s; %s\n",
							(unsigned long)GetCurrentProcessId(), p_quem, esperou / 1000, texto);
				} else {
					fprintf(stderr, "Godot %lu (%s): esperando uma vaga ha %llu s (teto %lu s; no maximo %d Godots na maquina); %s\n",
							(unsigned long)GetCurrentProcessId(), p_quem, esperou / 1000, (unsigned long)(p_teto_ms / 1000), VAGAS, texto);
				}
				fflush(stderr);
				proximo_aviso += AVISO_MS;
			}
			janela.atualizar(esperou, p_teto_ms);
			ULONGLONG trecho = proximo_aviso - esperou;
			if (p_teto_ms != INFINITE && p_teto_ms - esperou < trecho) {
				trecho = p_teto_ms - esperou;
			}
			if (janela.janela) {
				if (trecho > JANELA_MS) {
					trecho = JANELA_MS;
				}
				r = MsgWaitForMultipleObjects(n, handles, FALSE, DWORD(trecho), QS_ALLINPUT);
				janela.processar();
			} else {
				r = WaitForMultipleObjects(n, handles, FALSE, DWORD(trecho));
			}
		}
		janela.fechar(); // (a vaga veio: fecha sozinha)
	}
	if (r < WAIT_OBJECT_0 + n) {
		return int(r - WAIT_OBJECT_0);
	}
	if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + n) {
		return int(r - WAIT_ABANDONED_0); // a vaga de quem morreu sem soltar: agora e desta linha
	}
	return ESPERA_FALHOU;
}

// A carona: olha a marca do dono ate o main sair; se ela some antes (o dono saiu, a rodada da fila
// acabou), pega uma vaga propria e a segura ate o main sair.
DWORD WINAPI carona(LPVOID) {
	while (WaitForSingleObject(carona_fim, CARONA_OLHAR_MS) == WAIT_TIMEOUT) {
		if (!existe(carona_marca)) {
			fprintf(stderr, "Godot %lu: a vaga em que ele rodava (%ls) acabou; pegando uma propria\n",
					(unsigned long)GetCurrentProcessId(), carona_marca);
			fflush(stderr);
			const int i = esperar(carona_fim, INFINITE, "carona sem dono", false);
			if (i <= 0) {
				return 0; // o main saindo (ou a espera falhou: segue sem vaga, como antes desta trava)
			}
			HANDLE quem = anunciar(i - 1);
			WaitForSingleObject(carona_fim, INFINITE);
			fechar(quem);
			ReleaseMutex(vagas[i - 1]);
			return 0;
		}
	}
	return 0;
}

bool igual(const wchar_t *p_a, const wchar_t *p_b) {
	return wcscmp(p_a, p_b) == 0;
}

// O ultimo nome de um caminho, com a barra do fim se tiver: `D:/a/b/` da `b/`, `D:/a/b.exe` da `b.exe`.
const wchar_t *nome_no_fim(const wchar_t *p_caminho) {
	const size_t n = wcslen(p_caminho);
	size_t fim = n;
	while (fim > 0 && (p_caminho[fim - 1] == L'\\' || p_caminho[fim - 1] == L'/')) {
		fim--;
	}
	size_t inicio = fim;
	while (inicio > 0 && p_caminho[inicio - 1] != L'\\' && p_caminho[inicio - 1] != L'/') {
		inicio--;
	}
	return p_caminho + inicio;
}

} // namespace

int vaga_pegar(int &r_argc, wchar_t **r_argv) {
	DWORD espera_s = VAGA_ESPERA_S;
	bool janela = true;
	const size_t opcao = wcslen(OPCAO_ESPERA);
	int fim_do_motor = r_argc; // onde comecam os argumentos do jogo (depois do --)
	for (int i = 1; i < r_argc; i++) {
		const wchar_t *a = r_argv[i];
		if (igual(a, L"--") || igual(a, L"++")) {
			fim_do_motor = i;
			break;
		}
		if (igual(a, L"--version") || igual(a, L"--help") || igual(a, L"-h") || igual(a, L"/?")) {
			return 0; // (so imprime e sai: nao abre nada, nao ocupa vaga)
		}
		// (a janela de espera so para quem abre tela: sem tela, o aviso vai so no stderr)
		if (igual(a, L"--headless") || igual(a, L"--import") || wcsncmp(a, L"--export-", 9) == 0 ||
				igual(a, L"--display-driver=headless") ||
				(igual(a, L"--display-driver") && i + 1 < r_argc && igual(r_argv[i + 1], L"headless"))) {
			janela = false;
		}
		if (wcsncmp(a, OPCAO_CARONA, wcslen(OPCAO_CARONA)) == 0) {
			wcsncpy_s(carona_marca, 128, a + wcslen(OPCAO_CARONA), _TRUNCATE);
			for (int j = i; j + 1 < r_argc; j++) {
				r_argv[j] = r_argv[j + 1];
			}
			r_argc--;
			i--;
			continue;
		}
		if (wcsncmp(a, OPCAO_ESPERA, opcao) == 0) {
			wchar_t *resto = nullptr;
			const unsigned long long s = wcstoull(a + opcao, &resto, 10);
			if (resto == a + opcao || *resto != 0 || s > 86400) {
				fprintf(stderr, "Godot: --vaga-espera=<s> pede os segundos de espera por uma vaga, de 0 a 86400 (veio: %ls)\n", a + opcao);
				fflush(stderr);
				return EXIT_FAILURE;
			}
			espera_s = DWORD(s);
			for (int j = i; j + 1 < r_argc; j++) {
				r_argv[j] = r_argv[j + 1];
			}
			r_argc--;
			i--;
		}
	}
	for (int i = fim_do_motor + 1; i < r_argc; i++) {
		if (wcsncmp(r_argv[i], OPCAO_TITULO, wcslen(OPCAO_TITULO)) == 0) {
			wcsncpy_s(titulo, 128, r_argv[i] + wcslen(OPCAO_TITULO), _TRUNCATE);
		}
	}
	// o anuncio: o nome do exe e os argumentos; das pastas (o exe, o --path), so o nome, que diz qual
	// worktree e (o caminho inteiro enche a linha da janela antes do que importa)
	wcsncpy_s(descricao, QUEM_CHARS, nome_no_fim(r_argv[0]), _TRUNCATE);
	for (int i = 1; i < r_argc; i++) {
		wcsncat_s(descricao, QUEM_CHARS, L" ", _TRUNCATE);
		const bool pasta = igual(r_argv[i - 1], L"--path") || igual(r_argv[i - 1], L"--main-pack");
		wcsncat_s(descricao, QUEM_CHARS, pasta ? nome_no_fim(r_argv[i]) : r_argv[i], _TRUNCATE);
	}

	for (int i = 0; i < VAGAS; i++) {
		wchar_t nome[64];
		_snwprintf_s(nome, 64, _TRUNCATE, VAGA_NOME, i);
		vagas[i] = CreateMutexW(nullptr, FALSE, nome);
		if (!vagas[i]) {
			fprintf(stderr, "Godot: nao abriu a vaga %d (CreateMutexW, erro %lu); sem vaga nao roda\n", i, GetLastError());
			fflush(stderr);
			vaga_soltar();
			return VAGA_SEM_VAGA;
		}
	}

	// a carona: a da rodada da fila, pelo nome que veio; sem ele, a de um Godot ancestral, pela arvore
	bool vai_de_carona = false;
	if (carona_marca[0]) {
		vai_de_carona = existe(carona_marca);
		if (!vai_de_carona) {
			fprintf(stderr, "Godot %lu: a rodada %ls ja acabou; pegando uma vaga propria\n",
					(unsigned long)GetCurrentProcessId(), carona_marca);
			fflush(stderr);
		}
	} else {
		const DWORD dono = ancestral_com_vaga(carona_dono);
		if (dono) {
			_snwprintf_s(carona_marca, 128, _TRUNCATE, MARCA_NOME, (unsigned long)dono);
			vai_de_carona = true;
		}
	}
	if (vai_de_carona) {
		carona_fim = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (carona_fim && marcar()) {
			carona_linha = CreateThread(nullptr, 0, carona, nullptr, 0, nullptr);
			if (carona_linha) {
				return 0;
			}
		}
		// (faltou handle: pega uma vaga propria)
		fechar(marca);
		fechar(carona_fim);
		fechar(carona_dono);
	}

	const int i = esperar(nullptr, espera_s * 1000, "comecando", janela);
	if (i < 0) {
		char texto[2048];
		quem_em_linha(texto, sizeof(texto));
		if (i == ESPERA_TETO) {
			fprintf(stderr, "Godot %lu: sem vaga depois de %lu s (no maximo %d Godots na maquina; %s); saindo com %d\n",
					(unsigned long)GetCurrentProcessId(), (unsigned long)espera_s, VAGAS, texto, VAGA_SEM_VAGA);
		} else if (i == ESPERA_CANCELADA) {
			fprintf(stderr, "Godot %lu: a espera da vaga foi cancelada na janela; saindo com %d\n",
					(unsigned long)GetCurrentProcessId(), VAGA_SEM_VAGA);
		} else {
			fprintf(stderr, "Godot %lu: a espera da vaga falhou (erro %lu); saindo com %d\n",
					(unsigned long)GetCurrentProcessId(), GetLastError(), VAGA_SEM_VAGA);
		}
		fflush(stderr);
		vaga_soltar();
		return VAGA_SEM_VAGA;
	}
	vaga_minha = i;
	quem_minha = anunciar(i);
	if (!marcar()) {
		fprintf(stderr, "Godot %lu: sem a marca da vaga (CreateEventW, erro %lu); um Godot aberto por este pega vaga propria\n",
				(unsigned long)GetCurrentProcessId(), GetLastError());
		fflush(stderr);
	}
	return 0;
}

void vaga_soltar() {
	if (carona_linha) {
		SetEvent(carona_fim);
		WaitForSingleObject(carona_linha, INFINITE); // (ela so solta a vaga dela e sai)
		fechar(carona_linha);
	}
	fechar(carona_fim);
	fechar(carona_dono);
	fechar(marca);
	fechar(quem_minha); // (o anuncio sai antes da vaga: quem a pegar em seguida anuncia o seu)
	if (vaga_minha >= 0) {
		ReleaseMutex(vagas[vaga_minha]);
		vaga_minha = -1;
	}
	for (int i = 0; i < VAGAS; i++) {
		fechar(vagas[i]);
	}
}

#endif // TOOLS_ENABLED
