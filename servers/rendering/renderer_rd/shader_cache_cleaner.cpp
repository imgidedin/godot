/**************************************************************************/
/*  shader_cache_cleaner.cpp                                              */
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

#include "shader_cache_cleaner.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/shader_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"

// The names that ShaderRD (and ShaderGLES3, in the same directory) gives: <name>/<sha256>/<sha1>[.<api>].cache.
// Anything else in there is not theirs and is left alone.
static bool _is_group_name(const String &p_name) {
	return p_name.length() == 64 && p_name.is_valid_hex_number(false);
}

static bool _is_cache_file_name(const String &p_name) {
	return p_name.ends_with(".cache") && p_name.get_slicec('.', 0).length() == 40 && p_name.get_slicec('.', 0).is_valid_hex_number(false);
}

// DirAccess::get_files_at() and get_directories_at() without their error for a directory that doesn't open. (In Windows,
// DirAccess can't enter one with a path of more than ~250 characters. The cleaner finds it empty, so it stays.)
static PackedStringArray _get_files(const String &p_dir) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	return dir.is_valid() ? dir->get_files() : PackedStringArray();
}

static PackedStringArray _get_directories(const String &p_dir) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	return dir.is_valid() ? dir->get_directories() : PackedStringArray();
}

// Gives the file the current modification time, by writing over its first byte what is already there.
static void _refresh_modified_time(const String &p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ_WRITE);
	if (f.is_null() || f->get_length() == 0) {
		return;
	}
	const uint8_t first = f->get_8();
	f->seek(0);
	f->store_8(first);
}

void ShaderCacheCleaner::_list_groups(ShaderRD *p_shader, RID p_version) {
	const String api_name = String(RD::get_singleton()->get_device_api_name()).validate_filename().to_lower();
	// (Added to the ones already there: an effect can have a shader twice, each with its own defines.)
	HashSet<String> &groups = groups_in_use[p_shader->get_name()];
	for (int i = 0; i < p_shader->get_group_count(); i++) {
		groups.insert(p_shader->version_get_cache_file_relative_path(p_version, i, api_name).get_base_dir().get_file());
	}
	versions_listed.insert(p_version);
}

bool ShaderCacheCleaner::_list_next_shader() {
	// The same two lists that the shader baker exports: the shaders of the effects and the ones of the materials that
	// the engine creates. Looked up again for each shader: an effect can be freed between two frames.
	bool found = false;

	ShaderRD::shaders_embedded_set_lock();
	for (const ShaderRD::ShaderVersionPair &pair : ShaderRD::shaders_embedded_set_get()) {
		if (!versions_listed.has(pair.second)) {
			_list_groups(pair.first, pair.second);
			found = true;
			break;
		}
	}
	ShaderRD::shaders_embedded_set_unlock();
	if (found) {
		return true;
	}

	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	material_storage->shader_embedded_set_lock();
	for (const RID &rid : material_storage->shader_embedded_set_get()) {
		const RendererRD::MaterialStorage::ShaderData *shader_data = material_storage->shader_get_data(rid);
		if (shader_data == nullptr) {
			continue;
		}
		const Pair<ShaderRD *, RID> pair = shader_data->get_native_shader_and_version();
		if (pair.second.is_valid() && !versions_listed.has(pair.second)) {
			_list_groups(pair.first, pair.second);
			found = true;
			break;
		}
	}
	material_storage->shader_embedded_set_unlock();
	return found;
}

void ShaderCacheCleaner::process() {
	switch (state) {
		case STATE_WAITING: {
			if (OS::get_singleton()->get_ticks_msec() - start_msec >= START_DELAY_MSEC) {
				state = STATE_LISTING;
			}
		} break;
		case STATE_LISTING: {
			if (!_list_next_shader()) {
				Thread::Settings settings;
				settings.priority = Thread::PRIORITY_LOW;
				thread.start(_thread_func, this, settings);
				state = STATE_CLEANING;
			}
		} break;
		case STATE_CLEANING: {
			if (thread_done.is_set()) {
				thread.wait_to_finish();
				versions_listed.clear();
				groups_in_use.clear();
				state = STATE_DONE;
				print_verbose(vformat("Shader cache: deleted %d old folders, %d files, %d pipeline caches (%.1f MiB).", deleted_groups, deleted_files, deleted_pipeline_caches, deleted_bytes / (1024.0 * 1024.0)));
			}
		} break;
		case STATE_DONE: {
		} break;
	}
}

bool ShaderCacheCleaner::_pause_if_needed() {
	if (--files_until_pause == 0) {
		files_until_pause = PAUSE_EVERY;
		for (uint32_t i = 0; i < PAUSE_MSEC / 10 && !thread_exit.is_set(); i++) {
			OS::get_singleton()->delay_usec(10000);
		}
	}
	return !thread_exit.is_set();
}

void ShaderCacheCleaner::_clean_group(const String &p_shader, const String &p_group) {
	const String group_dir = user_dir.path_join(p_shader).path_join(p_group);

	uint64_t newest_file_time = 0;
	String newest_file;
	Vector<String> files;
	for (const String &file : _get_files(group_dir)) {
		if (!_is_cache_file_name(file)) {
			continue;
		}
		const uint64_t time = FileAccess::get_modified_time(group_dir.path_join(file));
		if (newest_file.is_empty() || time > newest_file_time) {
			newest_file = file;
			newest_file_time = time;
		}
		files.push_back(file);
	}

	const uint64_t now = OS::get_singleton()->get_unix_time();
	const HashSet<String> *shader_groups = groups_in_use.getptr(p_shader);
	if (shader_groups != nullptr && shader_groups->has(p_group)) {
		if (!newest_file.is_empty() && newest_file_time + DAY < now) {
			_refresh_modified_time(group_dir.path_join(newest_file));
		}
		return;
	}

	// (The time of the directory, when a file was last added to it, is all that an empty one has.)
	const uint64_t last_used = MAX(newest_file_time, FileAccess::get_modified_time(group_dir));
	const uint64_t days = shader_groups != nullptr ? replaced_days : MAX(replaced_days, UNKNOWN_DAYS);
	if (last_used + days * DAY >= now) {
		return;
	}
	for (const String &file : files) {
		const String path = group_dir.path_join(file);
		const uint64_t size = FileAccess::get_size(path);
		if (DirAccess::remove_absolute(path) == OK) { // (Fails if another session deleted it, or has it open.)
			deleted_files++;
			deleted_bytes += size;
		}
		if (!_pause_if_needed()) {
			return;
		}
	}
	if (DirAccess::remove_absolute(group_dir) == OK) { // (Fails if there is anything else in it.)
		deleted_groups++;
	}
}

void ShaderCacheCleaner::_clean_pipeline_caches() {
	if (pipeline_cache_path.is_empty()) {
		return;
	}
	const uint64_t now = OS::get_singleton()->get_unix_time();
	const String dir = pipeline_cache_path.get_base_dir();
	for (const String &file : _get_files(dir)) {
		// (What a session that crashed was saving ends in .tmp. The editor refreshes nothing: how old its cache is, its
		// date doesn't tell.)
		if (!file.begins_with("pipelines.") || !(file.ends_with(".cache") || file.ends_with(".tmp")) || file.contains(".editor.")) {
			continue;
		}
		const String path = dir.path_join(file);
		const uint64_t time = FileAccess::get_modified_time(path);
		if (path == pipeline_cache_path) {
			if (time + DAY < now) {
				_refresh_modified_time(path);
			}
			continue;
		}
		if (time + replaced_days * DAY >= now) {
			continue;
		}
		const uint64_t size = FileAccess::get_size(path);
		if (DirAccess::remove_absolute(path) == OK) { // (Fails if another session deleted it, or has it open.)
			deleted_pipeline_caches++;
			deleted_bytes += size;
		}
	}
}

void ShaderCacheCleaner::_thread_func(void *p_self) {
	ShaderCacheCleaner *self = static_cast<ShaderCacheCleaner *>(p_self);
	for (const String &shader : _get_directories(self->user_dir)) {
		for (const String &group : _get_directories(self->user_dir.path_join(shader))) {
			if (_is_group_name(group)) {
				self->_clean_group(shader, group);
			}
			if (self->thread_exit.is_set()) {
				return;
			}
		}
		if (!self->groups_in_use.has(shader)) {
			DirAccess::remove_absolute(self->user_dir.path_join(shader)); // (Fails if there is anything left in it.)
		}
	}
	self->_clean_pipeline_caches();
	self->thread_done.set();
}

ShaderCacheCleaner::ShaderCacheCleaner(const String &p_user_dir, const String &p_pipeline_cache_path, uint32_t p_replaced_days) {
	user_dir = p_user_dir;
	pipeline_cache_path = p_pipeline_cache_path;
	replaced_days = p_replaced_days;
	start_msec = OS::get_singleton()->get_ticks_msec();
}

ShaderCacheCleaner::~ShaderCacheCleaner() {
	thread_exit.set();
	if (thread.is_started()) {
		thread.wait_to_finish();
	}
}
