/**************************************************************************/
/*  vaga_windows.h                                                        */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

// Jornada: a vaga na maquina (tools/godot/vaga-na-maquina.patch no jogo; docs/sistemas/godot-proprio.md).
// No maximo VAGAS Godots de editor rodando juntos na maquina, venham de onde vierem (a fila das
// sessoes, um .bat, o editor do MCP, um exe chamado direto). Cada processo pega uma vaga no inicio do
// main e solta na saida; as vagas sao mutex com nome do Windows, que o Windows solta quando o dono
// morre (taskkill /F, queda), e sao as mesmas da fila das sessoes (tools/fila_maquina.py). O modelo
// de exportacao (sem TOOLS_ENABLED, o jogo de quem joga) nao tem.

// Saida de quem passou da espera sem vaga, ou a cancelou na janela (a fila usa 124 para o teto e
// 125 para o travou).
#define VAGA_SEM_VAGA 123

// Pega a vaga (ou roda de carona: na da rodada da fila cujo nome veio em `--vaga-carona=<nome>`, ou
// na de um Godot ancestral com vaga). Tira o `--vaga-espera=<s>` e o `--vaga-carona=<nome>` de argv.
// Devolve 0 para seguir, ou o codigo de saida: VAGA_SEM_VAGA sem vaga, EXIT_FAILURE com o
// --vaga-espera invalido. `--version` e `--help` nao pegam vaga.
int vaga_pegar(int &r_argc, wchar_t **r_argv);
// Solta a vaga (na saida do main).
void vaga_soltar();

#endif // TOOLS_ENABLED
