/**************************************************************************/
/*  shader_cache_cleaner.h                                                */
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

#pragma once

#include "core/os/thread.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/rid.h"
#include "core/templates/safe_refcount.h"

class ShaderRD;

// Deletes from the shader cache of the user (user://shader_cache) what is no longer used. ShaderRD only adds to it: the
// folder of a shader ("group": <name>/<sha256>) is named after its code, its defines and the tools that compile it, so
// every engine that changes one of them starts other folders, and the ones it replaced stay there forever.
//
// What goes away, once per session, in the background:
//  - a replaced group (this engine keeps the same shader in another folder) that no session has used for a while;
//  - any other group that this engine doesn't know (a shader that it doesn't have, or that this session didn't
//    create), after a longer while;
//  - next to them, a pipeline cache (user://vulkan) that no session has used for as long as a replaced group. There is
//    one for each read-only cache that the project has had (RenderingDevice::_add_read_only_pipeline_cache()).
//
// The last use of a group is the newest modification time in it: the sessions refresh it in the groups they use, and
// in their pipeline cache. In a group in use nothing is deleted: which of its shaders are old can't be told from here.
class ShaderCacheCleaner {
	enum State {
		STATE_WAITING,
		STATE_LISTING, // The groups in use, a shader per frame.
		STATE_CLEANING, // The files, in the thread.
		STATE_DONE,
	};

	static constexpr uint64_t DAY = 24 * 60 * 60;
	static constexpr uint64_t START_DELAY_MSEC = 60 * 1000; // Away from the start of the project, when it loads.
	static constexpr uint64_t UNKNOWN_DAYS = 30; // Groups that this engine doesn't know.
	static constexpr uint32_t PAUSE_EVERY = 40; // Files deleted between pauses.
	static constexpr uint32_t PAUSE_MSEC = 250;

	State state = STATE_WAITING;
	String user_dir;
	String pipeline_cache_path; // Of this session.
	uint64_t replaced_days = 0;
	uint64_t start_msec = 0;

	HashSet<RID> versions_listed; // The shaders that are already in groups_in_use.
	HashMap<String, HashSet<String>> groups_in_use; // By shader. Read-only once the thread starts.

	Thread thread;
	SafeFlag thread_exit;
	SafeFlag thread_done;
	uint32_t files_until_pause = PAUSE_EVERY;
	uint32_t deleted_groups = 0;
	uint32_t deleted_files = 0;
	uint32_t deleted_pipeline_caches = 0;
	uint64_t deleted_bytes = 0;

	bool _list_next_shader(); // False: all of them are in groups_in_use.
	void _list_groups(ShaderRD *p_shader, RID p_version);

	static void _thread_func(void *p_self);
	void _clean_group(const String &p_shader, const String &p_group);
	void _clean_pipeline_caches();
	bool _pause_if_needed(); // False: the engine is closing.

public:
	void process(); // Every frame, by the rendering thread.

	// p_replaced_days: how many days without use a replaced group is kept.
	ShaderCacheCleaner(const String &p_user_dir, const String &p_pipeline_cache_path, uint32_t p_replaced_days);
	~ShaderCacheCleaner();
};
