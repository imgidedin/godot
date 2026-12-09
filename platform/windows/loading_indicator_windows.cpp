/**************************************************************************/
/*  loading_indicator_windows.cpp                                         */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "display_server_windows.h"

#include "core/io/image.h"

#include <d3d11.h>
#include <dcomp.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

// One per window, created by the first indicator shown on it and kept until the window is destroyed.
// Creating the D3D11 device and uploading the atlas are the slow parts (~158 ms for the first device
// of the process, then ~20 ms each time); showing the indicator again only rebuilds the animation.
struct LoadingIndicatorWindows {
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDCompositionDevice> composition;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual> root;
	ComPtr<IDCompositionVisual> sprite;
	ComPtr<IDCompositionSurface> surface;
	Ref<Image> image; // the atlas in `surface`
	int columns = 0;
	int frames = 0;
	double fps = 0;
	Size2i frame_size;
	bool shown = false;

	bool open(HWND p_hwnd) {
		ComPtr<IDXGIDevice> dxgi;
		return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) &&
				SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(composition.GetAddressOf()))) &&
				SUCCEEDED(composition->CreateTargetForHwnd(p_hwnd, TRUE, &target)) && SUCCEEDED(composition->CreateVisual(&root)) &&
				SUCCEEDED(composition->CreateVisual(&sprite)) && SUCCEEDED(root->AddVisual(sprite.Get(), FALSE, nullptr));
	}

	// The GPU was reset or removed (driver update, TDR): the device, the surface and the atlas in it are
	// gone. DirectComposition reports its own device separately.
	bool lost() const {
		BOOL valid = FALSE;
		return device->GetDeviceRemovedReason() != S_OK || FAILED(composition->CheckDeviceState(&valid)) || !valid;
	}

	// The atlas is already premultiplied RGBA8, the layout of the surface: it is copied as is.
	bool load(const Ref<Image> &p_image) {
		if (image == p_image) {
			return true;
		}
		image.unref();
		surface.Reset();
		const int width = p_image->get_width();
		const int height = p_image->get_height();
		if (FAILED(composition->CreateSurface(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surface))) {
			return false;
		}
		POINT origin;
		ComPtr<IDXGISurface> update;
		if (FAILED(surface->BeginDraw(nullptr, IID_PPV_ARGS(update.GetAddressOf()), &origin))) {
			return false;
		}
		ComPtr<ID3D11Texture2D> destination;
		const HRESULT resource = update.As(&destination);
		if (SUCCEEDED(resource)) {
			// DirectComposition may allocate this surface in the middle of a larger texture.
			const D3D11_BOX box = { UINT(origin.x), UINT(origin.y), 0, UINT(origin.x + width), UINT(origin.y + height), 1 };
			context->UpdateSubresource(destination.Get(), 0, &box, p_image->ptr(), width * 4, 0);
		}
		if (FAILED(surface->EndDraw()) || FAILED(resource) || FAILED(sprite->SetContent(surface.Get()))) {
			return false;
		}
		image = p_image;
		return true;
	}

	bool animate(int p_first_frame) {
		ComPtr<IDCompositionAnimation> x, y;
		if (FAILED(composition->CreateAnimation(&x)) || FAILED(composition->CreateAnimation(&y))) {
			return false;
		}
		for (int i = 0; i < frames; i++) {
			const int frame = (int64_t(p_first_frame) + i) % frames;
			const double t = i / fps;
			if (FAILED(x->AddCubic(t, -(frame % columns) * frame_size.x, 0, 0, 0)) ||
					FAILED(y->AddCubic(t, -(frame / columns) * frame_size.y, 0, 0, 0))) {
				return false;
			}
		}
		const double period = frames / fps;
		const D2D_RECT_F clip = { 0, 0, float(frame_size.x), float(frame_size.y) };
		return SUCCEEDED(x->AddRepeat(period, period)) && SUCCEEDED(y->AddRepeat(period, period)) &&
				SUCCEEDED(sprite->SetOffsetX(x.Get())) && SUCCEEDED(sprite->SetOffsetY(y.Get())) &&
				SUCCEEDED(root->SetClip(clip)) && SUCCEEDED(target->SetRoot(root.Get()));
	}

	bool place(const Rect2i &p_rect) const {
		D2D_MATRIX_3X2_F transform = {};
		transform._11 = float(p_rect.size.x) / frame_size.x;
		transform._22 = float(p_rect.size.y) / frame_size.y;
		transform._31 = p_rect.position.x;
		transform._32 = p_rect.position.y;
		return SUCCEEDED(root->SetTransform(transform)) && SUCCEEDED(composition->Commit());
	}

	void hide() {
		if (shown) {
			target->SetRoot(nullptr);
			composition->Commit();
			shown = false;
		}
	}

	~LoadingIndicatorWindows() {
		if (target) {
			target->SetRoot(nullptr);
			composition->Commit();
		}
	}
};

void loading_indicator_free(LoadingIndicatorWindows *p_indicator) {
	memdelete(p_indicator);
}

bool DisplayServerWindows::window_set_loading_indicator(const Ref<Image> &p_image, int p_columns, int p_frames, double p_fps, const Rect2i &p_rect, DisplayServerEnums::WindowID p_window, int p_first_frame) {
	_THREAD_SAFE_METHOD_
	ERR_FAIL_COND_V(!windows.has(p_window), false);
	WindowData &wd = windows[p_window];
	LoadingIndicatorWindows *&indicator = wd.loading_indicator;
	if (p_image.is_null()) {
		if (indicator) {
			indicator->hide();
		}
		return true;
	}
	if (indicator && indicator->lost()) {
		// A new device below, and the atlas sent to it again.
		memdelete(indicator);
		indicator = nullptr;
	}
	if (indicator && indicator->shown && indicator->image == p_image && indicator->columns == p_columns && indicator->frames == p_frames &&
			indicator->fps == p_fps && p_rect.has_area() && indicator->place(p_rect)) {
		return true;
	}
	if (indicator) {
		indicator->hide();
	}
	if (!p_rect.has_area() || p_image->is_empty() || p_image->get_format() != Image::FORMAT_RGBA8 ||
			p_columns <= 0 || p_frames <= 0 || p_first_frame < 0 || p_first_frame >= p_frames || !Math::is_finite(p_fps) || p_fps <= 0) {
		return false;
	}
	const int rows = 1 + (p_frames - 1) / p_columns;
	if (p_image->get_width() % p_columns || p_image->get_height() % rows) {
		return false;
	}

	if (!indicator) {
		indicator = memnew(LoadingIndicatorWindows);
		if (!indicator->open(wd.hWnd)) {
			memdelete(indicator);
			indicator = nullptr;
			return false;
		}
	}
	indicator->columns = p_columns;
	indicator->frames = p_frames;
	indicator->fps = p_fps;
	indicator->frame_size = Size2i(p_image->get_width() / p_columns, p_image->get_height() / rows);
	if (!indicator->load(p_image) || !indicator->animate(p_first_frame) || !indicator->place(p_rect)) {
		// A failed call (or the device lost in the middle): start over with a new one the next time.
		memdelete(indicator);
		indicator = nullptr;
		return false;
	}
	indicator->shown = true;
	return true;
}
