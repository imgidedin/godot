/**************************************************************************/
/*  texture_rd.cpp                                                        */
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

#include "texture_rd.h"

#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/thread.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

// Who writes what (textura-rd-sem-corrida), as in the RenderingServer's FUNCRIDTEX: the RID is reserved on the
// thread that asks for it and only the filling goes to the rendering thread.
// - texture_rid: only the thread that owns the resource writes it (get_rid, set_texture_rd_rid, the destructor),
//   creating a placeholder of the right type. The rendering thread receives it bound to the call and only does
//   texture_replace on it. (Before, both threads created it when they saw it empty, and one was lost: leaked at
//   exit, and the material could keep the placeholder.) On the rendering thread (when it is not the main one),
//   set_texture_rd_rid is an error unless the owner already has the RID (get_rid before handing the resource
//   over) and the call fills it: there it does not create the RID, and it does not clear it.
// - texture_rd_rid: written by whoever calls set_texture_rd_rid; atomic, read from any thread. It is written
//   before the rendering thread validates the texture, so a refused RID stays in get_texture_rd_rid.
// - The description (size, format, layers, mipmaps): written only on the rendering thread, by _set_texture_rd_rid
//   and _clear_description, in the order of the command queue (a clear after a set always wins); atomic, read
//   from any thread. It is valid once the rendering thread has run the call (as before).

////////////////////////////////////////////////////////////////////////////
// Texture2DRD

void Texture2DRD::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_texture_rd_rid", "texture_rd_rid"), &Texture2DRD::set_texture_rd_rid);
	ClassDB::bind_method(D_METHOD("get_texture_rd_rid"), &Texture2DRD::get_texture_rd_rid);

	ADD_PROPERTY(PropertyInfo(Variant::RID, "texture_rd_rid", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "set_texture_rd_rid", "get_texture_rd_rid");
}

int Texture2DRD::get_width() const {
	return width.get();
}

int Texture2DRD::get_height() const {
	return height.get();
}

RID Texture2DRD::get_rid() const {
	if (texture_rid.is_null()) {
		// Until the rendering thread fills it, a placeholder.
		texture_rid = RenderingServer::get_singleton()->texture_2d_placeholder_create();
	}

	return texture_rid;
}

bool Texture2DRD::has_alpha() const {
	return false;
}

Ref<Image> Texture2DRD::get_image() const {
	ERR_FAIL_NULL_V(RS::get_singleton(), Ref<Image>());
	if (texture_rid.is_valid()) {
		return RS::get_singleton()->texture_2d_get(texture_rid);
	} else {
		return Ref<Image>();
	}
}

void Texture2DRD::set_texture_rd_rid(RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RS::get_singleton());

	if (RS::get_singleton()->is_on_render_thread() && !Thread::is_main_thread()) {
		ERR_FAIL_COND_MSG(texture_rid.is_null() || p_texture_rd_rid.is_null(), "On the rendering thread, set_texture_rd_rid only fills a texture whose owner already has the RID (call get_rid() first); it does not create or clear it.");
	}
	texture_rd_rid.set(p_texture_rd_rid.get_id());
	if (p_texture_rd_rid.is_valid()) {
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &Texture2DRD::_set_texture_rd_rid).bind(get_rid(), p_texture_rd_rid));
	} else if (texture_rid.is_valid()) {
		// (queued after any pending _set_texture_rd_rid: the texture goes, and then the description)
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &Texture2DRD::_clear_description));
	}
}

void Texture2DRD::_set_texture_rd_rid(RID p_texture_rid, RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RD::get_singleton());
	ERR_FAIL_COND(!RD::get_singleton()->texture_is_valid(p_texture_rd_rid));

	RD::TextureFormat tf = RD::get_singleton()->texture_get_format(p_texture_rd_rid);
	ERR_FAIL_COND(tf.texture_type != RD::TEXTURE_TYPE_2D);
	ERR_FAIL_COND(tf.depth > 1);
	ERR_FAIL_COND(tf.array_layers > 1);

	RS::get_singleton()->texture_replace(p_texture_rid, RS::get_singleton()->texture_rd_create(p_texture_rd_rid));

	width.set(tf.width);
	height.set(tf.height);

	notify_property_list_changed();
	emit_changed();
}

void Texture2DRD::_clear_description() {
	width.set(0);
	height.set(0);

	notify_property_list_changed();
	emit_changed();
}

RID Texture2DRD::get_texture_rd_rid() const {
	return RID::from_uint64(texture_rd_rid.get());
}

Texture2DRD::Texture2DRD() {
}

Texture2DRD::~Texture2DRD() {
	if (texture_rid.is_valid()) {
		ERR_FAIL_NULL(RS::get_singleton());
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
	}
}

////////////////////////////////////////////////////////////////////////////
// TextureLayeredRD

void TextureLayeredRD::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_texture_rd_rid", "texture_rd_rid"), &TextureLayeredRD::set_texture_rd_rid);
	ClassDB::bind_method(D_METHOD("get_texture_rd_rid"), &TextureLayeredRD::get_texture_rd_rid);

	ADD_PROPERTY(PropertyInfo(Variant::RID, "texture_rd_rid", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "set_texture_rd_rid", "get_texture_rd_rid");
}

TextureLayered::LayeredType TextureLayeredRD::get_layered_type() const {
	return layer_type;
}

Image::Format TextureLayeredRD::get_format() const {
	return Image::Format(image_format.get());
}

int TextureLayeredRD::get_width() const {
	return width.get();
}

int TextureLayeredRD::get_height() const {
	return height.get();
}

int TextureLayeredRD::get_layers() const {
	return (int)layers.get();
}

bool TextureLayeredRD::has_mipmaps() const {
	return mipmaps.get() > 1;
}

RSE::TextureLayeredType TextureLayeredRD::_rs_layer_type() const {
	switch (layer_type) {
		case LAYERED_TYPE_CUBEMAP:
			return RSE::TEXTURE_LAYERED_CUBEMAP;
		case LAYERED_TYPE_CUBEMAP_ARRAY:
			return RSE::TEXTURE_LAYERED_CUBEMAP_ARRAY;
		default:
			return RSE::TEXTURE_LAYERED_2D_ARRAY;
	}
}

RID TextureLayeredRD::get_rid() const {
	if (texture_rid.is_null()) {
		// Until the rendering thread fills it, a placeholder.
		texture_rid = RenderingServer::get_singleton()->texture_2d_layered_placeholder_create(_rs_layer_type());
	}

	return texture_rid;
}

Ref<Image> TextureLayeredRD::get_layer_data(int p_layer) const {
	ERR_FAIL_INDEX_V(p_layer, (int)layers.get(), Ref<Image>());
	return RS::get_singleton()->texture_2d_layer_get(texture_rid, p_layer);
}

void TextureLayeredRD::set_texture_rd_rid(RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RS::get_singleton());

	if (RS::get_singleton()->is_on_render_thread() && !Thread::is_main_thread()) {
		ERR_FAIL_COND_MSG(texture_rid.is_null() || p_texture_rd_rid.is_null(), "On the rendering thread, set_texture_rd_rid only fills a texture whose owner already has the RID (call get_rid() first); it does not create or clear it.");
	}
	texture_rd_rid.set(p_texture_rd_rid.get_id());
	if (p_texture_rd_rid.is_valid()) {
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &TextureLayeredRD::_set_texture_rd_rid).bind(get_rid(), p_texture_rd_rid));
	} else if (texture_rid.is_valid()) {
		// (queued after any pending _set_texture_rd_rid: the texture goes, and then the description)
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &TextureLayeredRD::_clear_description));
	}
}

void TextureLayeredRD::_set_texture_rd_rid(RID p_texture_rid, RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RD::get_singleton());
	ERR_FAIL_COND(!RD::get_singleton()->texture_is_valid(p_texture_rd_rid));

	RD::TextureFormat tf = RD::get_singleton()->texture_get_format(p_texture_rd_rid);
	ERR_FAIL_COND(tf.texture_type != RD::TEXTURE_TYPE_2D_ARRAY && tf.texture_type != RD::TEXTURE_TYPE_CUBE && tf.texture_type != RD::TEXTURE_TYPE_CUBE_ARRAY);
	ERR_FAIL_COND(tf.depth > 1);
	switch (layer_type) {
		case LAYERED_TYPE_2D_ARRAY: {
			ERR_FAIL_COND(tf.array_layers <= 1);
		} break;
		case LAYERED_TYPE_CUBEMAP: {
			ERR_FAIL_COND(tf.array_layers != 6);
		} break;
		case LAYERED_TYPE_CUBEMAP_ARRAY: {
			ERR_FAIL_COND((tf.array_layers == 0) || ((tf.array_layers % 6) != 0));
		} break;
		default: {
			ERR_FAIL_MSG("Unknown layer type selected");
		} break;
	}

	RS::get_singleton()->texture_replace(p_texture_rid, RS::get_singleton()->texture_rd_create(p_texture_rd_rid, _rs_layer_type()));

	width.set(tf.width);
	height.set(tf.height);
	layers.set(tf.array_layers);
	mipmaps.set(tf.mipmaps);
	image_format.set(RS::get_singleton()->texture_get_format(p_texture_rid));

	notify_property_list_changed();
	emit_changed();
}

void TextureLayeredRD::_clear_description() {
	image_format.set(Image::FORMAT_MAX);
	width.set(0);
	height.set(0);
	layers.set(0);
	mipmaps.set(0);

	notify_property_list_changed();
	emit_changed();
}

RID TextureLayeredRD::get_texture_rd_rid() const {
	return RID::from_uint64(texture_rd_rid.get());
}

TextureLayeredRD::TextureLayeredRD(LayeredType p_layer_type) {
	layer_type = p_layer_type;
}

TextureLayeredRD::~TextureLayeredRD() {
	if (texture_rid.is_valid()) {
		ERR_FAIL_NULL(RS::get_singleton());
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
	}
}

////////////////////////////////////////////////////////////////////////////
// Texture3DRD

void Texture3DRD::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_texture_rd_rid", "texture_rd_rid"), &Texture3DRD::set_texture_rd_rid);
	ClassDB::bind_method(D_METHOD("get_texture_rd_rid"), &Texture3DRD::get_texture_rd_rid);

	ADD_PROPERTY(PropertyInfo(Variant::RID, "texture_rd_rid", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "set_texture_rd_rid", "get_texture_rd_rid");
}

Image::Format Texture3DRD::get_format() const {
	return Image::Format(image_format.get());
}

int Texture3DRD::get_width() const {
	return width.get();
}

int Texture3DRD::get_height() const {
	return height.get();
}

int Texture3DRD::get_depth() const {
	return depth.get();
}

bool Texture3DRD::has_mipmaps() const {
	return mipmaps.get() > 1;
}

RID Texture3DRD::get_rid() const {
	if (texture_rid.is_null()) {
		// Until the rendering thread fills it, a placeholder.
		texture_rid = RenderingServer::get_singleton()->texture_3d_placeholder_create();
	}

	return texture_rid;
}

void Texture3DRD::set_texture_rd_rid(RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RS::get_singleton());

	if (RS::get_singleton()->is_on_render_thread() && !Thread::is_main_thread()) {
		ERR_FAIL_COND_MSG(texture_rid.is_null() || p_texture_rd_rid.is_null(), "On the rendering thread, set_texture_rd_rid only fills a texture whose owner already has the RID (call get_rid() first); it does not create or clear it.");
	}
	texture_rd_rid.set(p_texture_rd_rid.get_id());
	if (p_texture_rd_rid.is_valid()) {
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &Texture3DRD::_set_texture_rd_rid).bind(get_rid(), p_texture_rd_rid));
	} else if (texture_rid.is_valid()) {
		// (queued after any pending _set_texture_rd_rid: the texture goes, and then the description)
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
		RS::get_singleton()->call_on_render_thread(callable_mp(this, &Texture3DRD::_clear_description));
	}
}

void Texture3DRD::_set_texture_rd_rid(RID p_texture_rid, RID p_texture_rd_rid) {
	ERR_FAIL_NULL(RD::get_singleton());
	ERR_FAIL_COND(!RD::get_singleton()->texture_is_valid(p_texture_rd_rid));

	RD::TextureFormat tf = RD::get_singleton()->texture_get_format(p_texture_rd_rid);
	ERR_FAIL_COND(tf.texture_type != RD::TEXTURE_TYPE_3D);
	ERR_FAIL_COND(tf.array_layers > 1);

	RS::get_singleton()->texture_replace(p_texture_rid, RS::get_singleton()->texture_rd_create(p_texture_rd_rid));

	width.set(tf.width);
	height.set(tf.height);
	depth.set(tf.depth);
	mipmaps.set(tf.mipmaps);
	image_format.set(RS::get_singleton()->texture_get_format(p_texture_rid));

	notify_property_list_changed();
	emit_changed();
}

void Texture3DRD::_clear_description() {
	image_format.set(Image::FORMAT_MAX);
	width.set(0);
	height.set(0);
	depth.set(0);
	mipmaps.set(0);

	notify_property_list_changed();
	emit_changed();
}

RID Texture3DRD::get_texture_rd_rid() const {
	return RID::from_uint64(texture_rd_rid.get());
}

Texture3DRD::Texture3DRD() {
}

Texture3DRD::~Texture3DRD() {
	if (texture_rid.is_valid()) {
		ERR_FAIL_NULL(RS::get_singleton());
		RS::get_singleton()->free_rid(texture_rid);
		texture_rid = RID();
	}
}
