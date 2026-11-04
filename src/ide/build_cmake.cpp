// build_cmake.cpp - CMake command lines and the file API replies that say
// what a CMake target builds (see build.h).
#include "ide/build.h"
#include "base/json.h"

#include <stdio.h>

#define CMAKE_REPLY_MAX_BYTES MB(16)   // a larger reply file is not read

String build_cmake_build_dir(Arena* arena, String folder, String configuration, String platform) {
    if (folder.len == 0 || configuration.len == 0) return str_make("", 0);
    String name = str_concat3(arena, STR("jooballin-"), platform.len ? platform : STR("x64"), STR("-"));
    name = str_concat(arena, name, configuration);
    String dir = path_join_normalize(arena, folder, STR("out" PATH_SEP_STR "build"), PATH_SEP);
    return name.len && dir.len ? str_concat3(arena, dir, STR(PATH_SEP_STR), name) : str_make("", 0);
}

static b32 cmake_arg(char* line, u32* length, u32 capacity, const char* text) {
    return platform_append_argument(line, length, capacity, str_cstr(text));
}

b32 build_cmake_arguments(const BuildRequest* request, u32 step, b32 platform, char* line, u32* length,
                          u32 capacity) {
    u32 start = *length;
    b32 ok = 1;
    if (step == BUILD_CMAKE_CONFIGURE) {
        char define[BUILD_NAME_CAPACITY + 32];
        snprintf(define, sizeof(define), "-DCMAKE_BUILD_TYPE=%s", request->configuration);
        ok = cmake_arg(line, length, capacity, "-S") &&
             platform_append_argument(line, length, capacity, str_cstr(request->source_dir)) &&
             cmake_arg(line, length, capacity, "-B") &&
             platform_append_argument(line, length, capacity, str_cstr(request->build_dir)) &&
             cmake_arg(line, length, capacity, define);
        if (ok && platform && request->platform[0]) {
            ok = cmake_arg(line, length, capacity, "-A") &&
                 platform_append_argument(line, length, capacity, str_cstr(request->platform));
        }
    } else {
        ok = cmake_arg(line, length, capacity, "--build") &&
             platform_append_argument(line, length, capacity, str_cstr(request->build_dir)) &&
             cmake_arg(line, length, capacity, "--config") &&
             platform_append_argument(line, length, capacity, str_cstr(request->configuration)) &&
             cmake_arg(line, length, capacity, "--target");
        if (ok && request->action == BUILD_ACTION_CLEAN) {
            ok = cmake_arg(line, length, capacity, "clean");
        } else if (ok) {
            ok = platform_append_argument(line, length, capacity, str_cstr(request->project_name));
            if (ok && request->action == BUILD_ACTION_REBUILD) ok = cmake_arg(line, length, capacity, "--clean-first");
            if (ok) ok = cmake_arg(line, length, capacity, "--parallel");
        }
    }
    if (!ok) {
        *length = start;
        if (capacity) line[start] = 0;
    }
    return ok;
}

String build_cmake_query_path(Arena* arena, String build_dir) {
    if (build_dir.len == 0) return build_dir;
    return path_join_normalize(arena, build_dir, STR(".cmake/api/v1/query/codemodel-v2"), PATH_SEP);
}

String build_cmake_bundled(Arena* arena, String msbuild) {
    // The install folder is the one above "MSBuild".
    u32 cut = INVALID_INDEX;
    for (u32 i = 0; i + 9 <= msbuild.len; ++i) {
        if (char_is_sep(msbuild.data[i]) && str_eq_nocase(str_make(msbuild.data + i + 1, 7), STR("MSBuild")) &&
            char_is_sep(msbuild.data[i + 8])) {
            cut = i;
        }
    }
    if (cut == INVALID_INDEX || cut == 0) return str_make("", 0);
    return str_concat(arena, str_prefix(msbuild, cut),
                      STR("\\Common7\\IDE\\CommonExtensions\\Microsoft\\CMake\\CMake\\bin\\cmake.exe"));
}

// ---------------------------------------------------------------------------
// The file API's replies.

struct CmakeIndexSearch {
    Arena* arena;
    String newest;   // the largest index-*.json name: CMake's newest reply
};

static void cmake_visit_reply(void* user, String name, b32 is_directory) {
    CmakeIndexSearch* s = (CmakeIndexSearch*)user;
    if (is_directory || !str_starts_with(name, STR("index-")) || !str_ends_with_nocase(name, STR(".json"))) return;
    if (s->newest.len && str_cmp_nocase(name, s->newest) <= 0) return;
    s->newest = str_copy(s->arena, name);
}

// Reads a reply file named `name` (a plain file name: one with separators
// or ".." would leave the reply folder).
static b32 cmake_read_reply(Arena* arena, Arena* scratch, String reply_dir, String name, JsonValue* out) {
    out->kind = JSON_NONE;
    if (name.len == 0 || str_contains_char(name, '/') || str_contains_char(name, '\\') ||
        str_find(name, STR(".."), 0) != INVALID_INDEX) {
        return 0;
    }
    String path = str_concat3(arena, reply_dir, STR(PATH_SEP_STR), name);
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    String text = str_make("", 0);
    if (!path.len || !platform_file_info(scratch, path, &info) || info.size > CMAKE_REPLY_MAX_BYTES ||
        !platform_read_file(arena, scratch, path, &text)) {
        return 0;
    }
    return json_parse(text, out) && out->kind == JSON_OBJECT;
}

static String cmake_member_string(Arena* arena, JsonValue object, String name) {
    JsonValue value = {};
    String out = str_make("", 0);
    if (json_member(object, name, &value)) json_string(arena, value, &out);
    return out;
}

b32 build_cmake_program(Arena* arena, Arena* scratch, String build_dir, String configuration, String target,
                        String* program, String* error) {
    *program = str_make("", 0);
    *error = str_make("", 0);
    String reply_dir = path_join_normalize(arena, build_dir, STR(".cmake/api/v1/reply"), PATH_SEP);
    CmakeIndexSearch search;
    search.arena = arena;
    search.newest = str_make("", 0);
    if (reply_dir.len) platform_list_directory(scratch, reply_dir, cmake_visit_reply, &search);
    JsonValue index = {}, reply = {}, codemodel_ref = {};
    String codemodel_name = str_make("", 0);
    if (search.newest.len && cmake_read_reply(arena, scratch, reply_dir, search.newest, &index) &&
        json_member(index, STR("reply"), &reply) && json_member(reply, STR("codemodel-v2"), &codemodel_ref)) {
        codemodel_name = cmake_member_string(arena, codemodel_ref, STR("jsonFile"));
    }
    JsonValue codemodel = {};
    if (!cmake_read_reply(arena, scratch, reply_dir, codemodel_name, &codemodel)) {
        *error = STR("CMake did not describe its targets (its file API needs CMake 3.14 or later), so what to start "
                     "is not known.");
        return 0;
    }
    // The configuration's targets: a single-configuration generator has
    // one, named after CMAKE_BUILD_TYPE.
    JsonValue configurations = {}, config = {}, chosen = {};
    u32 config_count = 0;
    if (json_member(codemodel, STR("configurations"), &configurations)) {
        u32 cursor = 0;
        while (json_next(configurations, &cursor, &config)) {
            if (config.kind != JSON_OBJECT) continue;
            if (config_count++ == 0) chosen = config;
            ArenaMark mark = arena_mark(arena);
            String name = cmake_member_string(arena, config, STR("name"));
            b32 match = str_eq_nocase(name, configuration);
            arena_restore(mark);
            if (match) {
                chosen = config;
                config_count = 1;
                break;
            }
        }
    }
    JsonValue targets = {}, entry = {};
    String target_file = str_make("", 0);
    if (config_count == 1 && json_member(chosen, STR("targets"), &targets)) {
        u32 cursor = 0;
        while (json_next(targets, &cursor, &entry)) {
            if (entry.kind != JSON_OBJECT) continue;
            ArenaMark mark = arena_mark(arena);
            String name = cmake_member_string(arena, entry, STR("name"));
            if (name == target) {
                target_file = cmake_member_string(arena, entry, STR("jsonFile"));
                break;
            }
            arena_restore(mark);
        }
    }
    JsonValue described = {};
    if (!cmake_read_reply(arena, scratch, reply_dir, target_file, &described)) {
        *error = str_concat3(arena, STR("CMake does not describe the target "), target,
                             str_concat3(arena, STR(" in the "), configuration, STR(" configuration.")));
        return 0;
    }
    String type = cmake_member_string(arena, described, STR("type"));
    if (type != STR("EXECUTABLE")) {
        String kind = type == STR("STATIC_LIBRARY")   ? STR("a static library")
                      : type == STR("SHARED_LIBRARY") ? STR("a DLL")
                      : type == STR("MODULE_LIBRARY") ? STR("a module")
                      : type == STR("UTILITY")        ? STR("a utility target")
                                                      : STR("no program");
        *error = str_concat3(arena, target, STR(" builds "), kind);
        *error = str_concat(arena, *error, STR(", not a program. Choose the target of a program (add_executable) as "
                                               "the startup item."));
        return 0;
    }
    // The program among the artifacts (a .pdb comes along on Windows): the
    // one named nameOnDisk, else the first.
    String on_disk = cmake_member_string(arena, described, STR("nameOnDisk"));
    JsonValue artifacts = {}, artifact = {};
    String found = str_make("", 0);
    if (json_member(described, STR("artifacts"), &artifacts)) {
        u32 cursor = 0;
        while (json_next(artifacts, &cursor, &artifact)) {
            String path = cmake_member_string(arena, artifact, STR("path"));
            if (path.len == 0) continue;
            if (found.len == 0) found = path;
            if (on_disk.len && path_file_name(path) == on_disk) {
                found = path;
                break;
            }
        }
    }
    if (found.len == 0) {
        *error = str_concat(arena, STR("CMake did not say what the program of "), target);
        *error = str_concat(arena, *error, STR(" is called, so there is nothing to start."));
        return 0;
    }
    // Artifact paths are relative to the top of the build tree.
    *program = path_is_absolute(found) ? path_join_normalize(arena, STR(""), found, PATH_SEP)
                                       : path_join_normalize(arena, build_dir, found, PATH_SEP);
    return program->len != 0;
}
