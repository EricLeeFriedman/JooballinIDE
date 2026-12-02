// build.cpp - configurations, the startup project, MSBuild command lines and
// the build runner (see build.h; NMake projects are evaluated in
// build_eval.cpp).
#include "ide/build.h"
#include "ide/debugger.h"
#include "base/hash.h"
#include "base/json.h"
#include "solution/tree.h"

#include <stdio.h>

// ---------------------------------------------------------------------------
// Configurations and the startup project.

b32 build_project_buildable(const Solution* sol, u32 project) {
    if (project >= sol->project_count) return 0;
    const Project* p = &sol->projects[project];
    if (!(p->flags & PROJECT_FLAG_LOADED)) return 0;
    switch (p->kind) {
    case PROJECT_KIND_CPP:
    case PROJECT_KIND_CSHARP:
    case PROJECT_KIND_VB:
    case PROJECT_KIND_FSHARP:
    case PROJECT_KIND_OTHER_MSBUILD:
    case PROJECT_KIND_CMAKE:
        return 1;
    default:
        return 0;
    }
}

// An empty pattern (or "*") matches everything.
static b32 build_pattern_matches(String pattern, String value) {
    return pattern.len == 0 || pattern == STR("*") || str_eq_nocase(pattern, value);
}

// Case-insensitive, with ' ' and '_' equal: Unreal Engine names the solution
// configuration "Development Editor" and the project's "Development_Editor".
static b32 build_name_like(String a, String b) {
    if (a.len != b.len) return 0;
    for (u32 i = 0; i < a.len; ++i) {
        char x = char_lower(a.data[i]);
        char y = char_lower(b.data[i]);
        if (x == ' ') x = '_';
        if (y == ' ') y = '_';
        if (x != y) return 0;
    }
    return 1;
}

static const ProjectConfig* build_project_find(const Solution* sol, const Project* p, String configuration,
                                               String platform, b32 like) {
    for (u32 i = 0; i < p->config_count; ++i) {
        const ProjectConfig* c = &sol->project_configs[p->first_config + i];
        b32 name = like ? build_name_like(c->configuration, configuration) : str_eq_nocase(c->configuration, configuration);
        if (name && (platform.len == 0 || str_eq_nocase(c->platform, platform))) return c;
    }
    return 0;
}

// Platforms Visual Studio treats as the same between solutions and projects.
static String build_platform_alias(String platform) {
    static const char* const pairs[][2] = {
        { "Any CPU", "AnyCPU" }, { "AnyCPU", "Any CPU" }, { "x86", "Win32" }, { "Win32", "x86" },
        { "Win64", "x64" }, { "x64", "Win64" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(pairs); ++i) {
        if (str_eq_nocase(platform, str_cstr(pairs[i][0]))) return str_cstr(pairs[i][1]);
    }
    return str_make("", 0);
}

void build_project_config(const Solution* sol, u32 project, u32 config, BuildProjectConfig* out) {
    memset(out, 0, sizeof(*out));
    out->configuration = str_make("", 0);
    out->platform = str_make("", 0);
    if (project >= sol->project_count || config >= sol->config_count) return;
    const Project* p = &sol->projects[project];
    const SolutionConfig* sc = &sol->configs[config];
    // A .sln names every mapping (a project without one is not in the
    // configuration); a .slnx only names exceptions to "same names, builds".
    b32 sln = sol->format == SOLUTION_FORMAT_SLN;
    String configuration = sc->configuration;
    String platform = sc->platform;
    b32 build = !sln;
    b32 explicit_configuration = 0, explicit_platform = 0;
    for (u32 i = 0; i < sol->config_rule_count; ++i) {
        const SolutionConfigRule* rule = &sol->config_rules[i];
        if (rule->project != project || !build_pattern_matches(rule->solution_configuration, sc->configuration) ||
            !build_pattern_matches(rule->solution_platform, sc->platform)) {
            continue;
        }
        if (rule->configuration.len) {
            configuration = rule->configuration;
            explicit_configuration = 1;
        }
        if (rule->platform.len) {
            platform = rule->platform;
            explicit_platform = 1;
        }
        if (rule->build >= 0) build = rule->build;
    }

    // Names nobody chose explicitly are matched against what the project
    // declares, the way Visual Studio fills in missing mappings.
    b32 known = p->config_count == 0 || build_project_find(sol, p, configuration, platform, 0) != 0;
    if (!known && !explicit_platform) {
        String alias = build_platform_alias(platform);
        if (alias.len && build_project_find(sol, p, configuration, alias, 0)) {
            platform = alias;
            known = 1;
        }
    }
    if (!known && !explicit_configuration) {
        const ProjectConfig* like = build_project_find(sol, p, configuration, explicit_platform ? platform : STR(""), 1);
        if (!like && !explicit_platform) {
            String alias = build_platform_alias(platform);
            if (alias.len) like = build_project_find(sol, p, configuration, alias, 1);
        }
        if (like) {
            configuration = like->configuration;
            if (!explicit_platform) platform = like->platform;
            known = 1;
        }
    }
    if (!known && !explicit_platform && build_project_find(sol, p, configuration, STR(""), 0)) {
        // The project has the configuration on another platform only.
        platform = build_project_find(sol, p, configuration, STR(""), 0)->platform;
        known = 1;
    }
    // MSBuild calls the solution's "Any CPU" "AnyCPU" in projects.
    if (str_eq_nocase(platform, STR("Any CPU"))) platform = STR("AnyCPU");
    out->configuration = configuration;
    out->platform = platform;
    out->build = build;
    out->known = known;
}

u32 build_find_config(const Solution* sol, String configuration, String platform) {
    for (u32 i = 0; i < sol->config_count; ++i) {
        if (str_eq_nocase(sol->configs[i].configuration, configuration) && str_eq_nocase(sol->configs[i].platform, platform)) {
            return i;
        }
    }
    return INVALID_INDEX;
}

u32 build_pick_configuration(const Solution* sol, u32 current, String configuration) {
    if (current < sol->config_count) {
        u32 same = build_find_config(sol, configuration, sol->configs[current].platform);
        if (same != INVALID_INDEX) return same;
    }
    for (u32 i = 0; i < sol->config_count; ++i) {
        if (str_eq_nocase(sol->configs[i].configuration, configuration)) return i;
    }
    return current;
}

u32 build_pick_platform(const Solution* sol, u32 current, String platform) {
    if (current < sol->config_count) {
        u32 same = build_find_config(sol, sol->configs[current].configuration, platform);
        if (same != INVALID_INDEX) return same;
    }
    for (u32 i = 0; i < sol->config_count; ++i) {
        if (str_eq_nocase(sol->configs[i].platform, platform)) return i;
    }
    return current;
}

static u32 build_distinct(const Solution* sol, u32* out, u32 capacity, b32 platforms) {
    u32 count = 0;
    for (u32 i = 0; i < sol->config_count && count < capacity; ++i) {
        String name = platforms ? sol->configs[i].platform : sol->configs[i].configuration;
        b32 seen = 0;
        for (u32 k = 0; k < count && !seen; ++k) {
            const SolutionConfig* c = &sol->configs[out[k]];
            seen = str_eq_nocase(platforms ? c->platform : c->configuration, name);
        }
        if (!seen) out[count++] = i;
    }
    return count;
}

u32 build_configuration_names(const Solution* sol, u32* out, u32 capacity) {
    return build_distinct(sol, out, capacity, 0);
}

u32 build_platform_names(const Solution* sol, u32* out, u32 capacity) {
    return build_distinct(sol, out, capacity, 1);
}

static b32 build_project_before(const Solution* sol, u32 a, u32 b) {
    s32 c = str_cmp_natural(sol->projects[a].name, sol->projects[b].name);
    return c < 0 || (c == 0 && a < b);
}

u32 build_projects(const Solution* sol, u32* out, u32 capacity) {
    u32 count = 0;
    for (u32 i = 0; i < sol->project_count && count < capacity; ++i) {
        if (!build_project_buildable(sol, i)) continue;
        // Insertion by binary search: a few hundred projects at most in practice.
        u32 lo = 0, hi = count;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            if (build_project_before(sol, out[mid], i)) lo = mid + 1;
            else hi = mid;
        }
        memmove(out + lo + 1, out + lo, (size_t)(count - lo) * sizeof(u32));
        out[lo] = i;
        ++count;
    }
    return count;
}

void build_selection_default(const Solution* sol, BuildSelection* out) {
    out->project = INVALID_INDEX;
    out->config = INVALID_INDEX;
    // Of a folder's CMake targets a program comes first, as Visual Studio's
    // startup item: the first the top CMakeLists.txt declares, else the
    // first declared anywhere.
    u32 program = INVALID_INDEX, top_program = INVALID_INDEX;
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (!build_project_buildable(sol, i)) continue;
        if (out->project == INVALID_INDEX) out->project = i;
        const Project* p = &sol->projects[i];
        if (p->flags & PROJECT_FLAG_PROGRAM) {
            if (program == INVALID_INDEX) program = i;
            if (top_program == INVALID_INDEX && path_eq(p->dir, sol->dir)) top_program = i;
        }
        if (str_eq_nocase(p->name, sol->name)) {
            out->project = i;
            program = top_program = INVALID_INDEX;
            break;
        }
    }
    if (top_program != INVALID_INDEX) out->project = top_program;
    else if (program != INVALID_INDEX) out->project = program;
    if (sol->config_count == 0) return;
    static const char* const names[] = { "Development Editor", "Debug" };
    static const char* const platforms[] = { "x64", "Win64", "Any CPU", "AnyCPU" };
    String configuration = sol->configs[0].configuration;
    for (u32 n = 0; n < ARRAY_COUNT(names); ++n) {
        if (build_pick_configuration(sol, INVALID_INDEX, str_cstr(names[n])) != INVALID_INDEX) {
            configuration = str_cstr(names[n]);
            break;
        }
    }
    for (u32 p = 0; p < ARRAY_COUNT(platforms) && out->config == INVALID_INDEX; ++p) {
        out->config = build_find_config(sol, configuration, str_cstr(platforms[p]));
    }
    if (out->config == INVALID_INDEX) out->config = build_pick_configuration(sol, INVALID_INDEX, configuration);
    if (out->config == INVALID_INDEX) out->config = 0;
}

String build_settings_path(Arena* arena, const Solution* sol) {
    String dir = path_directory(sol->path);
    String name = path_file_name(sol->path);
    if (dir.len == 0 || name.len == 0) return str_make("", 0);
    String path = str_concat3(arena, dir, STR(PATH_SEP_STR ".jooballin" PATH_SEP_STR), name);
    return path.len ? str_concat(arena, path, STR(".build")) : path;
}

void build_selection_load(const Solution* sol, Arena* scratch, BuildSelection* out) {
    build_selection_default(sol, out);
    ArenaMark mark = arena_mark(scratch);
    String path = build_settings_path(scratch, sol);
    String text;
    if (path.len && platform_read_file(scratch, scratch, path, &text)) {
        String configuration = str_make("", 0), platform = str_make("", 0);
        b32 has_configuration = 0, has_platform = 0;
        String line;
        while (str_next_token(&text, '\n', &line)) {
            line = str_trim(line);
            u32 eq = str_find_char(line, '=', 0);
            if (line.len == 0 || line.data[0] == '#' || eq == INVALID_INDEX) continue;
            String key = str_trim(str_prefix(line, eq));
            String value = str_trim(str_skip(line, eq + 1));
            if (key == STR("project")) {
                for (u32 i = 0; i < sol->project_count; ++i) {
                    if (path_eq(sol->projects[i].path, value) && build_project_buildable(sol, i)) {
                        out->project = i;
                        break;
                    }
                }
            } else if (key == STR("configuration")) {
                configuration = value;
                has_configuration = 1;
            } else if (key == STR("platform")) {
                platform = value;
                has_platform = 1;
            }
        }
        if (has_configuration && has_platform) {
            u32 config = build_find_config(sol, configuration, platform);
            if (config != INVALID_INDEX) out->config = config;
        }
    }
    arena_restore(mark);
}

b32 build_selection_save(const Solution* sol, Arena* scratch, const BuildSelection* selection) {
    ArenaMark mark = arena_mark(scratch);
    String path = build_settings_path(scratch, sol);
    b32 ok = path.len != 0;
    if (ok) ok = platform_create_directory(scratch, path_directory(path), 1);
    String text = STR("# Jooballin IDE: the toolbar's startup project and configuration\n");
    if (ok && selection->project < sol->project_count) {
        text = str_concat3(scratch, text, STR("project="), sol->projects[selection->project].path);
        text = str_concat(scratch, text, STR("\n"));
    }
    if (ok && selection->config < sol->config_count) {
        const SolutionConfig* c = &sol->configs[selection->config];
        text = str_concat3(scratch, text, STR("configuration="), c->configuration);
        text = str_concat3(scratch, text, STR("\nplatform="), c->platform);
        text = str_concat(scratch, text, STR("\n"));
    }
    PlatformFile file;
    if (ok && text.len) ok = platform_file_create(scratch, path, &file);
    else ok = 0;
    if (ok) {
        ok = platform_file_write(&file, text.data, text.len);
        platform_file_close(&file);
    }
    arena_restore(mark);
    return ok;
}

// ---------------------------------------------------------------------------
// MSBuild command lines.

static b32 build_copy(char* out, u32 capacity, String text) {
    if (text.len >= capacity) return 0;
    memcpy(out, text.data, text.len);
    out[text.len] = 0;
    return 1;
}

b32 build_request_init(BuildRequest* request, const Solution* sol, u32 project, u32 config, u32 action) {
    memset(request, 0, sizeof(*request));
    if (!build_project_buildable(sol, project) || config >= sol->config_count) return 0;
    const Project* p = &sol->projects[project];
    BuildProjectConfig pc;
    build_project_config(sol, project, config, &pc);
    request->action = action;
    request->kind = p->kind;
    if (p->kind == PROJECT_KIND_CMAKE) {
        char buffer[BUILD_PATH_CAPACITY * 2];
        Arena arena;
        arena_init(&arena, buffer, sizeof(buffer), "build dir");
        String build_dir = build_cmake_build_dir(&arena, sol->dir, pc.configuration, pc.platform);
        if (!build_dir.len || !build_copy(request->build_dir, sizeof(request->build_dir), build_dir) ||
            !build_copy(request->source_dir, sizeof(request->source_dir), sol->dir)) {
            return 0;
        }
    }
    request->restore = (p->flags & PROJECT_FLAG_SDK_STYLE) != 0;
    for (u32 i = 0; !request->restore && i < p->reference_count; ++i) {
        u32 r = p->first_reference + i;
        request->restore = r < sol->reference_count && sol->references[r].kind == REFERENCE_PACKAGE;
    }
    return build_copy(request->project_name, sizeof(request->project_name), p->name) &&
           build_copy(request->project_path, sizeof(request->project_path), p->abs_path) &&
           build_copy(request->solution_path, sizeof(request->solution_path), sol->path) &&
           build_copy(request->configuration, sizeof(request->configuration), pc.configuration) &&
           build_copy(request->platform, sizeof(request->platform), pc.platform) &&
           build_copy(request->solution_configuration, sizeof(request->solution_configuration),
                      sol->configs[config].configuration) &&
           build_copy(request->solution_platform, sizeof(request->solution_platform), sol->configs[config].platform);
}

// "-p:Name=value" with MSBuild's %XX escapes for characters that separate
// or expand properties.
static b32 build_property(char* line, u32* length, u32 capacity, const char* name, String value) {
    char text[BUILD_PATH_CAPACITY * 3 + 64];
    int n = snprintf(text, sizeof(text), "-p:%s=", name);
    if (n <= 0) return 0;
    u32 len = (u32)n;
    for (u32 i = 0; i < value.len; ++i) {
        char c = value.data[i];
        if (len + 4 > sizeof(text)) return 0;
        if (c == '%' || c == ';' || c == ',' || c == '$' || c == '@' || c == '\'') {
            static const char hex[] = "0123456789ABCDEF";
            text[len++] = '%';
            text[len++] = hex[(u8)c >> 4];
            text[len++] = hex[(u8)c & 15];
        } else {
            text[len++] = c;
        }
    }
    return platform_append_argument(line, length, capacity, str_make(text, len));
}

static b32 build_switch(char* line, u32* length, u32 capacity, const char* text) {
    return platform_append_argument(line, length, capacity, str_cstr(text));
}

static const char* const g_run_properties[BUILD_PROP_COUNT] = {
    "LocalDebuggerCommand", "LocalDebuggerCommandArguments", "LocalDebuggerWorkingDirectory", "NMakeOutput",
    "TargetPath", "ConfigurationType", "RunCommand", "RunArguments", "RunWorkingDirectory", "StartAction",
    "StartProgram", "StartArguments", "StartWorkingDirectory", "OutputType", "ProjectDir",
};

String build_run_property_name(u32 property) {
    return property < BUILD_PROP_COUNT ? str_cstr(g_run_properties[property]) : str_make("", 0);
}

b32 build_msbuild_arguments(const BuildRequest* request, b32 query, char* line, u32* length, u32 capacity) {
    u32 start = *length;
    String solution = str_cstr(request->solution_path);
    String solution_dir = path_directory(solution);
    char dir[BUILD_PATH_CAPACITY + 2];
    // $(SolutionDir) ends with a separator, as in Visual Studio.
    b32 ok = solution_dir.len + 2 <= sizeof(dir);
    if (ok) {
        memcpy(dir, solution_dir.data, solution_dir.len);
        dir[solution_dir.len] = PATH_SEP;
        dir[solution_dir.len + 1] = 0;
    }
    ok = ok && platform_append_argument(line, length, capacity, str_cstr(request->project_path)) &&
         build_switch(line, length, capacity, "-nologo") && build_switch(line, length, capacity, "-nodeReuse:false");
    if (ok && !query) {
        static const char* const targets[] = { "-t:Build", "-t:Rebuild", "-t:Clean", "-t:Build", "-t:Build" };
        ok = build_switch(line, length, capacity, "-maxCpuCount") &&
             build_switch(line, length, capacity, "-verbosity:minimal") &&
             build_switch(line, length, capacity, "-consoleLoggerParameters:ForceNoAlign;DisableConsoleColor") &&
             build_switch(line, length, capacity, targets[request->action < ARRAY_COUNT(targets) ? request->action : 0]);
        if (ok && request->restore) ok = build_switch(line, length, capacity, "-restore");
    }
    ok = ok && build_property(line, length, capacity, "Configuration", str_cstr(request->configuration)) &&
         build_property(line, length, capacity, "Platform", str_cstr(request->platform)) &&
         build_property(line, length, capacity, "SolutionDir", str_make(dir, solution_dir.len + 1)) &&
         build_property(line, length, capacity, "SolutionPath", solution) &&
         build_property(line, length, capacity, "SolutionName", path_stem(solution)) &&
         build_property(line, length, capacity, "SolutionFileName", path_file_name(solution)) &&
         build_property(line, length, capacity, "SolutionExt", path_extension(solution));
    for (u32 i = 0; ok && query && i < BUILD_PROP_COUNT; ++i) {
        char text[64];
        snprintf(text, sizeof(text), "-getProperty:%s", g_run_properties[i]);
        ok = build_switch(line, length, capacity, text);
    }
    if (!ok) {
        *length = start;
        if (capacity) line[start] = 0;
    }
    return ok;
}

// ---------------------------------------------------------------------------
// -getProperty output.

b32 build_parse_properties(Arena* arena, String output, BuildRunProperties* out) {
    for (u32 i = 0; i < BUILD_PROP_COUNT; ++i) out->values[i] = str_make("", 0);
    u32 key = str_find(output, STR("\"Properties\""), 0);
    if (key == INVALID_INDEX) return 0;
    u32 at = key + 12;
    json_skip_space(output, &at);
    if (at >= output.len || output.data[at] != ':') return 0;
    ++at;
    json_skip_space(output, &at);
    if (at >= output.len || output.data[at] != '{') return 0;
    ++at;
    for (;;) {
        json_skip_space(output, &at);
        if (at >= output.len) return 0;
        if (output.data[at] == '}') return 1;
        String name, value = str_make("", 0);
        if (!json_decode_string(arena, output, &at, &name)) return 0;
        json_skip_space(output, &at);
        if (at >= output.len || output.data[at] != ':') return 0;
        ++at;
        json_skip_space(output, &at);
        if (at < output.len && output.data[at] == '"') {
            if (!json_decode_string(arena, output, &at, &value)) return 0;
        } else {
            while (at < output.len && output.data[at] != ',' && output.data[at] != '}') ++at;
        }
        for (u32 i = 0; i < BUILD_PROP_COUNT; ++i) {
            if (name == str_cstr(g_run_properties[i])) out->values[i] = value;
        }
        json_skip_space(output, &at);
        if (at < output.len && output.data[at] == ',') ++at;
    }
}

// ---------------------------------------------------------------------------
// What Start runs.

static String build_resolve(Arena* arena, String dir, String path) {
    path = str_trim(path);
    if (path.len >= 2 && path.data[0] == '"' && path.data[path.len - 1] == '"') path = str_make(path.data + 1, path.len - 2);
    if (path.len == 0) return path;
    // A bare command name ("dotnet") is found on the PATH.
    if (!path_is_absolute(path) && !str_contains_char(path, '\\') && !str_contains_char(path, '/')) return path;
    // "$(ProjectDir)..\..\Binaries\Game.exe" is shown without the "..".
    return path_join_normalize(arena, dir, path, PATH_SEP);
}

static b32 build_is_program(String path) {
    String ext = path_extension(path);
    return ext.len == 0 || str_eq_nocase(ext, STR(".exe")) || str_eq_nocase(ext, STR(".com")) ||
           str_eq_nocase(ext, STR(".bat")) || str_eq_nocase(ext, STR(".cmd"));
}

b32 build_choose_launch(Arena* arena, const BuildRequest* request, const BuildRunProperties* properties,
                        BuildLaunch* out, String* error) {
    const String* v = properties->values;
    String project_dir = path_directory(str_cstr(request->project_path));
    if (v[BUILD_PROP_PROJECT_DIR].len) project_dir = v[BUILD_PROP_PROJECT_DIR];
    String program = str_make("", 0), arguments = str_make("", 0), dir = str_make("", 0);
    b32 from_target = 0;
    *error = str_make("", 0);
    if (request->kind == PROJECT_KIND_CPP) {
        program = v[BUILD_PROP_LOCAL_DEBUGGER_COMMAND];
        if (program.len == 0 || str_find(program, STR("$("), 0) != INVALID_INDEX) {
            program = v[BUILD_PROP_NMAKE_OUTPUT].len ? v[BUILD_PROP_NMAKE_OUTPUT] : v[BUILD_PROP_TARGET_PATH];
            from_target = 1;
        }
        arguments = v[BUILD_PROP_LOCAL_DEBUGGER_ARGUMENTS];
        dir = v[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY].len ? v[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY] : project_dir;
        String type = v[BUILD_PROP_CONFIGURATION_TYPE];
        if (from_target && (str_eq_nocase(type, STR("StaticLibrary")) || str_eq_nocase(type, STR("DynamicLibrary")) ||
                            str_eq_nocase(type, STR("Utility")))) {
            *error = str_concat3(arena, str_cstr(request->project_name), STR(" builds a "),
                                 str_eq_nocase(type, STR("Utility")) ? STR("utility project")
                                 : str_eq_nocase(type, STR("StaticLibrary")) ? STR("static library") : STR("DLL"));
            *error = str_concat(arena, *error, STR(", not a program. Choose the project of a program as the startup "
                                                   "project, or set its Debugging command."));
            return 0;
        }
    } else {
        if (str_eq_nocase(v[BUILD_PROP_START_ACTION], STR("Program")) && v[BUILD_PROP_START_PROGRAM].len) {
            program = v[BUILD_PROP_START_PROGRAM];
            arguments = v[BUILD_PROP_START_ARGUMENTS];
            dir = v[BUILD_PROP_START_DIRECTORY];
        } else if (v[BUILD_PROP_RUN_COMMAND].len) {
            program = v[BUILD_PROP_RUN_COMMAND];
            arguments = v[BUILD_PROP_RUN_ARGUMENTS];
            dir = v[BUILD_PROP_RUN_DIRECTORY];
        } else {
            if (str_eq_nocase(v[BUILD_PROP_OUTPUT_TYPE], STR("Library"))) {
                *error = str_concat(arena, str_cstr(request->project_name),
                                    STR(" builds a class library, not a program. Choose the project of a program as "
                                        "the startup project."));
                return 0;
            }
            program = v[BUILD_PROP_TARGET_PATH];
            from_target = 1;
        }
    }
    program = build_resolve(arena, project_dir, program);
    if (program.len == 0) {
        *error = str_concat(arena, STR("MSBuild did not say what "), str_cstr(request->project_name));
        *error = str_concat(arena, *error, STR(" builds, so there is nothing to start."));
        return 0;
    }
    if (from_target && !build_is_program(program)) {
        *error = str_concat3(arena, str_cstr(request->project_name), STR(" builds "), path_file_name(program));
        *error = str_concat(arena, *error, STR(", which is not a program. Choose the project of a program as the "
                                               "startup project."));
        return 0;
    }
    dir = build_resolve(arena, project_dir, dir);
    if (dir.len == 0) {
        dir = path_is_absolute(program) ? path_directory(program) : project_dir;
    }
    // Directories keep no trailing separator ("$(ProjectDir)" has one).
    while (dir.len > 3 && char_is_sep(dir.data[dir.len - 1])) --dir.len;
    out->program = program;
    out->arguments = str_trim(arguments);
    out->working_dir = dir;
    return 1;
}

b32 build_is_console_program(String header) {
    if (header.len < 0x40 || header.data[0] != 'M' || header.data[1] != 'Z') return 0;
    const u8* h = (const u8*)header.data;
    u32 pe = (u32)h[0x3C] | ((u32)h[0x3D] << 8) | ((u32)h[0x3E] << 16) | ((u32)h[0x3F] << 24);
    // Signature (4), file header (20), then the optional header whose
    // Subsystem is at offset 68 in both PE32 and PE32+.
    u64 subsystem = (u64)pe + 4 + 20 + 68;
    if (subsystem + 2 > header.len || memcmp(header.data + pe, "PE\0\0", 4) != 0) return 0;
    u32 value = (u32)h[subsystem] | ((u32)h[subsystem + 1] << 8);
    return value == 3;   // IMAGE_SUBSYSTEM_WINDOWS_CUI
}

void build_count_line(String line, u32* errors, u32* warnings) {
    // CMake's own ("CMake Error at CMakeLists.txt:3 (add_executable):").
    if (str_starts_with(line, STR("CMake Error"))) {
        ++*errors;
        return;
    }
    if (str_starts_with(line, STR("CMake Warning"))) {
        ++*warnings;
        return;
    }
    if (str_find(line, STR(": error "), 0) != INVALID_INDEX || str_find(line, STR(": fatal error "), 0) != INVALID_INDEX) {
        ++*errors;
    } else if (str_find(line, STR(": warning "), 0) != INVALID_INDEX) {
        ++*warnings;
    }
}

// ---------------------------------------------------------------------------
// Diagnostics.

// Reads decimal digits at *at; 0 when there are none or the number is
// absurdly large.
static b32 diag_number(String s, u32* at, u32* out) {
    u32 i = *at, value = 0;
    while (i < s.len && s.data[i] >= '0' && s.data[i] <= '9') {
        if (value > 99999999u) return 0;
        value = value * 10 + (u32)(s.data[i] - '0');
        ++i;
    }
    if (i == *at) return 0;
    *at = i;
    *out = value;
    return 1;
}

static b32 diag_is_digit(char c) {
    return c >= '0' && c <= '9';
}

// Splits an origin into the file and its location: "a.cpp(12)",
// "a.cpp(12,5)", "a.cpp(12,5,12,9)", "a.cpp(12-14)" (MSBuild), "a.cpp:12"
// or "a.cpp:12:5" (Clang, GCC, CMake). Without one, the file is the origin.
static void diag_location(String origin, String* file, u32* line, u32* column) {
    *file = origin;
    *line = 0;
    *column = 0;
    if (origin.len > 2 && origin.data[origin.len - 1] == ')') {
        u32 open = str_find_last_char(origin, '(');
        if (open == INVALID_INDEX || open == 0) return;
        for (u32 i = open + 1; i + 1 < origin.len; ++i) {
            char c = origin.data[i];
            if (!diag_is_digit(c) && c != ',' && c != '-') return;
        }
        u32 at = open + 1, l = 0, c = 0;
        if (!diag_number(origin, &at, &l)) return;
        if (at < origin.len && origin.data[at] == ',') {
            ++at;
            if (!diag_number(origin, &at, &c)) c = 0;
        }
        String name = str_trim(str_prefix(origin, open));
        if (!name.len) return;
        *file = name;
        *line = l;
        *column = c;
        return;
    }
    // Trailing ":<digits>", up to twice.
    u32 numbers[2] = { 0, 0 };
    u32 count = 0;
    u32 end = origin.len;
    while (count < 2) {
        u32 i = end;
        while (i > 0 && diag_is_digit(origin.data[i - 1])) --i;
        if (i == end || i < 2 || origin.data[i - 1] != ':') break;
        u32 at = i, value = 0;
        if (!diag_number(origin, &at, &value)) break;
        numbers[count++] = value;
        end = i - 1;
    }
    // "C:12" is a drive, not a file and a line.
    if (count == 0 || end < 2) return;
    *file = str_prefix(origin, end);
    *line = numbers[count - 1];
    *column = count == 2 ? numbers[0] : 0;
}

static b32 diag_word_is(String word, const char* text) {
    return str_eq_nocase(word, str_cstr(text));
}

static b32 diag_code_valid(String code) {
    if (code.len == 0 || code.len > 32) return 0;
    for (u32 i = 0; i < code.len; ++i) {
        char c = code.data[i];
        b32 ok = diag_is_digit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        if (!ok) return 0;
    }
    return 1;
}

// The last word of `s` (trimmed), with what comes before it in *before.
static String diag_last_word(String s, String* before) {
    s = str_trim(s);
    u32 i = s.len;
    while (i > 0 && !char_is_space(s.data[i - 1])) --i;
    *before = str_trim(str_prefix(s, i));
    return str_skip(s, i);
}

// "[subcategory] error|warning [code]": the severity and code, or 0.
static b32 diag_category(String segment, u32* severity, String* code) {
    String before = str_make("", 0);
    String last = diag_last_word(segment, &before);
    String category = last;
    *code = str_make("", 0);
    if (!diag_word_is(last, "error") && !diag_word_is(last, "warning")) {
        if (!diag_code_valid(last)) return 0;
        String rest = str_make("", 0);
        category = diag_last_word(before, &rest);
        *code = last;
    }
    if (diag_word_is(category, "error")) *severity = BUILD_SEVERITY_ERROR;
    else if (diag_word_is(category, "warning")) *severity = BUILD_SEVERITY_WARNING;
    else return 0;
    return 1;
}

b32 build_parse_diagnostic(String line, BuildDiagnosticLine* out) {
    memset(out, 0, sizeof(*out));
    line = str_trim(line);
    // MSBuild's node prefix in parallel builds ("12>").
    u32 digits = 0;
    while (digits < line.len && diag_is_digit(line.data[digits])) ++digits;
    if (digits && digits < line.len && line.data[digits] == '>') line = str_trim(str_skip(line, digits + 1));
    if (!line.len) return 0;

    // CMake's own: "CMake Error at CMakeLists.txt:3 (add_executable):",
    // "CMake Warning (dev) at CMakeLists.txt:5 (project):"; what went wrong
    // follows on the next lines.
    if (str_starts_with(line, STR("CMake Error")) || str_starts_with(line, STR("CMake Warning"))) {
        out->severity = str_starts_with(line, STR("CMake Error")) ? BUILD_SEVERITY_ERROR : BUILD_SEVERITY_WARNING;
        String message = line;
        if (message.len && message.data[message.len - 1] == ':') --message.len;
        out->message = str_trim(message);
        u32 at = str_find(message, STR(" at "), 0);
        if (at != INVALID_INDEX) {
            String where = str_skip(message, at + 4);
            u32 paren = str_find(where, STR(" ("), 0);
            if (paren != INVALID_INDEX) where = str_prefix(where, paren);
            diag_location(str_trim(where), &out->file, &out->line, &out->column);
            if (!out->line) out->file = str_make("", 0);
        }
        return 1;
    }

    // "origin : [subcategory] category [code] : text". A Windows path
    // never holds ": ", so the first one ends the origin.
    u32 colon = str_find(line, STR(": "), 0);
    if (colon == INVALID_INDEX) return 0;
    String origin = str_trim(str_prefix(line, colon));
    String rest = str_skip(line, colon + 2);
    u32 end = str_find_char(rest, ':', 0);
    if (end == INVALID_INDEX) return 0;
    if (!diag_category(str_prefix(rest, end), &out->severity, &out->code)) return 0;
    // Clang and GCC: "a.cpp:12:5: error: ..." needs a location.
    diag_location(origin, &out->file, &out->line, &out->column);
    String message = str_trim(str_skip(rest, end + 1));
    // MSBuild names the project at the end: "... [C:\src\a.vcxproj]".
    if (message.len && message.data[message.len - 1] == ']') {
        u32 open = str_find_last_char(message, '[');
        if (open != INVALID_INDEX && open > 0 && message.data[open - 1] == ' ') {
            String project = str_make(message.data + open + 1, message.len - open - 2);
            if (str_ends_with_nocase(project, STR("proj"))) {
                out->project = project;
                message = str_trim(str_prefix(message, open));
            }
        }
    }
    out->message = message;
    return 1;
}

u64 build_diagnostics_memory_required(void) {
    return (u64)sizeof(BuildDiagnostic) * BUILD_DIAGNOSTICS_CAPACITY + (u64)sizeof(u32) * BUILD_DIAGNOSTICS_SLOTS +
           BUILD_DIAGNOSTICS_TEXT + 3 * 64;
}

b32 build_diagnostics_init(BuildDiagnostics* d, Arena* arena) {
    memset(d, 0, sizeof(*d));
    d->items = (BuildDiagnostic*)arena_push(arena, (u64)sizeof(BuildDiagnostic) * BUILD_DIAGNOSTICS_CAPACITY, 64);
    d->slots = (u32*)arena_push(arena, (u64)sizeof(u32) * BUILD_DIAGNOSTICS_SLOTS, 64);
    d->text = (char*)arena_push(arena, BUILD_DIAGNOSTICS_TEXT, 64);
    if (!d->items || !d->slots || !d->text) return 0;
    build_diagnostics_clear(d);
    return 1;
}

void build_diagnostics_clear(BuildDiagnostics* d) {
    if (!d->slots) return;
    memset(d->slots, 0, sizeof(u32) * BUILD_DIAGNOSTICS_SLOTS);
    d->text_used = 0;
    atomic_store_u32(&d->dropped, 0);
    atomic_store_u32(&d->count, 0);
}

static u64 diag_hash(u64 hash, String s) {
    for (u32 i = 0; i < s.len; ++i) hash = (hash ^ (u8)s.data[i]) * 1099511628211ull;
    return (hash ^ 0xFF) * 1099511628211ull;
}

static b32 diag_append(BuildDiagnostics* d, String s, u32* offset, u32* length) {
    if (s.len > BUILD_DIAGNOSTICS_TEXT - d->text_used) return 0;
    if (s.len) memcpy(d->text + d->text_used, s.data, s.len);   // an empty string may have no data
    *offset = d->text_used;
    *length = s.len;
    d->text_used += s.len;
    return 1;
}

// A relative file of a diagnostic with a location, relative to `base_dir`.
static String diag_resolve(Arena* scratch, String file, u32 line, String base_dir) {
    if (!line || !file.len || path_is_absolute(file) || !base_dir.len) return file;
    String joined = path_join_normalize(scratch, base_dir, file, PATH_SEP);
    return joined.len ? joined : file;
}

b32 build_diagnostics_add(BuildDiagnostics* d, Arena* scratch, const BuildDiagnosticLine* line, String base_dir) {
    if (!d->items) return 0;
    ArenaMark mark = arena_mark(scratch);
    String file = diag_resolve(scratch, line->file, line->line, base_dir);
    u64 hash = 1469598103934665603ull;
    hash = (hash ^ line->severity) * 1099511628211ull;
    hash = (hash ^ line->line) * 1099511628211ull;
    hash = (hash ^ line->column) * 1099511628211ull;
    hash = diag_hash(hash, file);
    hash = diag_hash(hash, line->code);
    hash = diag_hash(hash, line->message);
    u32 count = d->count;   // this thread is the only writer
    u32 mask = BUILD_DIAGNOSTICS_SLOTS - 1;
    u32 slot = (u32)(hash ^ (hash >> 32)) & mask;
    for (;;) {
        u32 held = d->slots[slot];
        if (held == 0) break;
        const BuildDiagnostic* g = &d->items[held - 1];
        if (g->severity == line->severity && g->line == line->line && g->column == line->column &&
            build_diagnostic_file(d, g) == file && build_diagnostic_code(d, g) == line->code &&
            build_diagnostic_message(d, g) == line->message) {
            arena_restore(mark);
            return 0;
        }
        slot = (slot + 1) & mask;
    }
    u32 used = d->text_used;
    BuildDiagnostic* g = count < BUILD_DIAGNOSTICS_CAPACITY ? &d->items[count] : 0;
    b32 ok = g != 0;
    if (ok) {
        memset(g, 0, sizeof(*g));
        g->severity = line->severity;
        g->line = line->line;
        g->column = line->column;
        ok = diag_append(d, file, &g->file, &g->file_length) &&
             diag_append(d, line->code, &g->code, &g->code_length) &&
             diag_append(d, line->message, &g->message, &g->message_length) &&
             diag_append(d, line->project, &g->project, &g->project_length);
    }
    arena_restore(mark);
    if (!ok) {
        d->text_used = used;
        atomic_add_u32(&d->dropped, 1);
        return 0;
    }
    d->slots[slot] = count + 1;
    atomic_store_u32(&d->count, count + 1);
    return 1;
}

b32 build_diagnostic_location(Arena* arena, String line, String base_dir, String* file, u32* line_number,
                              u32* column) {
    BuildDiagnosticLine parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (!build_parse_diagnostic(line, &parsed) || !parsed.line || !parsed.file.len) return 0;
    String resolved = path_is_absolute(parsed.file) || !base_dir.len
                          ? str_copy(arena, parsed.file)
                          : path_join_normalize(arena, base_dir, parsed.file, PATH_SEP);
    if (!resolved.len) return 0;
    *file = resolved;
    *line_number = parsed.line;
    *column = parsed.column;
    return 1;
}

String build_request_directory(const BuildRequest* request) {
    return request->kind == PROJECT_KIND_CMAKE ? str_cstr(request->source_dir)
                                               : path_directory(str_cstr(request->project_path));
}

// ---------------------------------------------------------------------------
// Finding MSBuild.

// The major version a Visual Studio folder stands for: years up to 2022,
// major versions from Visual Studio 2026 ("18"). 0 for other folders
// ("Installer", "Shared").
static u32 msbuild_folder_version(String name) {
    u32 n = 0;
    if (name.len == 0 || name.len > 4) return 0;
    for (u32 i = 0; i < name.len; ++i) {
        char c = name.data[i];
        if (c < '0' || c > '9') return 0;
        n = n * 10 + (u32)(c - '0');
    }
    if (n == 2017) return 15;
    if (n == 2019) return 16;
    if (n == 2022) return 17;
    return n >= 15 && n < 100 ? n : 0;
}

static u32 msbuild_edition_rank(String name) {
    static const char* const editions[] = { "BuildTools", "Community", "Professional", "Enterprise" };
    for (u32 i = 0; i < ARRAY_COUNT(editions); ++i) {
        if (str_eq_nocase(name, str_cstr(editions[i]))) return i + 2;
    }
    return 1;
}

struct MsbuildSearch {
    Arena* arena;
    Arena* scratch;
    String folder;    // <root>/Microsoft Visual Studio, then a version folder in it
    u32    version;   // the version folder's
    u32    best_version;
    u32    best_rank;
    char   best[BUILD_PATH_CAPACITY];
};

static void msbuild_visit_edition(void* user, String name, b32 is_directory) {
    MsbuildSearch* s = (MsbuildSearch*)user;
    u32 rank = msbuild_edition_rank(name);
    if (!is_directory || s->version < s->best_version || (s->version == s->best_version && rank <= s->best_rank)) {
        return;
    }
    ArenaMark mark = arena_mark(s->arena);
    String path = str_concat3(s->arena, s->folder, STR(PATH_SEP_STR), name);
    path = str_concat(s->arena, path, STR(PATH_SEP_STR "MSBuild" PATH_SEP_STR "Current" PATH_SEP_STR "Bin"
                                          PATH_SEP_STR "MSBuild.exe"));
    if (path.len < sizeof(s->best) && platform_file_exists(s->scratch, path)) {
        memcpy(s->best, path.data, path.len);
        s->best[path.len] = 0;
        s->best_version = s->version;
        s->best_rank = rank;
    }
    arena_restore(mark);
}

static void msbuild_visit_version(void* user, String name, b32 is_directory) {
    MsbuildSearch* s = (MsbuildSearch*)user;
    u32 version = msbuild_folder_version(name);
    if (!is_directory || version == 0 || version < s->best_version) return;
    ArenaMark mark = arena_mark(s->arena);
    String parent = s->folder;
    s->folder = str_concat3(s->arena, parent, STR(PATH_SEP_STR), name);
    s->version = version;
    platform_list_directory(s->scratch, s->folder, msbuild_visit_edition, s);
    s->folder = parent;
    arena_restore(mark);
}

b32 build_find_msbuild_in(Arena* arena, Arena* scratch, const String* roots, u32 root_count, String* out) {
    MsbuildSearch s;
    memset(&s, 0, sizeof(s));
    s.arena = arena;
    s.scratch = scratch;
    for (u32 i = 0; i < root_count; ++i) {
        if (roots[i].len == 0) continue;
        ArenaMark mark = arena_mark(arena);
        s.folder = str_concat(arena, roots[i], STR(PATH_SEP_STR "Microsoft Visual Studio"));
        platform_list_directory(scratch, s.folder, msbuild_visit_version, &s);
        arena_restore(mark);
    }
    if (!s.best[0]) return 0;
    *out = str_copy(arena, str_cstr(s.best));
    return out->len != 0;
}

String build_toolchain_msbuild(String text) {
    String line;
    while (str_next_token(&text, '\n', &line)) {
        line = str_trim(line);
        u32 eq = str_find_char(line, '=', 0);
        if (line.len == 0 || line.data[0] == '#' || eq == INVALID_INDEX) continue;
        if (str_eq_nocase(str_trim(str_prefix(line, eq)), STR("msbuild"))) return str_trim(str_skip(line, eq + 1));
    }
    return str_make("", 0);
}

String build_toolchain_text(Arena* arena, String msbuild) {
    String text = STR("# Jooballin IDE: the MSBuild that builds, found at start-up. Name another one here to use it\n"
                      "# instead; when it no longer exists, Visual Studio is looked for again.\n");
    text = str_concat3(arena, text, STR("msbuild="), msbuild);
    return str_concat(arena, text, STR("\n"));
}

// ---------------------------------------------------------------------------
// The runner.

static void runner_lock(BuildRunner* r) {
    while (atomic_cas_u32(&r->process_lock, 0, 1) != 0) cpu_relax();
}

static void runner_unlock(BuildRunner* r) {
    atomic_store_u32(&r->process_lock, 0);
}

static void runner_set_phase(BuildRunner* r, u32 phase) {
    atomic_store_u32(&r->phase, phase);
    if (r->notify) r->notify(r->user);
}

// Appends to the ring, waiting while the UI has not drained it.
static void runner_write(BuildRunner* r, const char* data, u32 size) {
    while (size) {
        u64 head = r->ring_head;
        u64 tail = atomic_load_u64(&r->ring_tail);
        u64 room = BUILD_RING_CAPACITY - (head - tail);
        if (room == 0) {
            if (atomic_load_u32(&r->quit)) return;
            platform_sleep_ms(2);
            continue;
        }
        u32 n = (u32)MIN((u64)size, room);
        u32 at = (u32)(head & (BUILD_RING_CAPACITY - 1));
        u32 first = MIN(n, (u32)(BUILD_RING_CAPACITY - at));
        memcpy(r->ring + at, data, first);
        memcpy(r->ring, data + first, n - first);
        atomic_store_u64(&r->ring_head, head + n);
        data += n;
        size -= n;
    }
}

static void runner_print(BuildRunner* r, String text) {
    runner_write(r, text.data, text.len);
}

// Output of the build: shown and counted line by line.
static void runner_output(BuildRunner* r, const char* data, u32 size) {
    runner_write(r, data, size);
    for (u32 i = 0; i < size; ++i) {
        char c = data[i];
        if (c == '\n') {
            String line = str_make(r->line, r->line_length);
            if (line.len && line.data[line.len - 1] == '\r') --line.len;
            u32 errors = r->errors, warnings = r->warnings;
            build_count_line(line, &errors, &warnings);
            atomic_store_u32(&r->errors, errors);
            atomic_store_u32(&r->warnings, warnings);
            BuildDiagnosticLine diagnostic;
            memset(&diagnostic, 0, sizeof(diagnostic));
            if (build_parse_diagnostic(line, &diagnostic)) {
                build_diagnostics_add(&r->diagnostics, &r->scratch, &diagnostic, build_request_directory(&r->request));
            }
            r->line_length = 0;
        } else if (r->line_length < sizeof(r->line)) {
            r->line[r->line_length++] = c;
        }
    }
}

static void runner_message(BuildRunner* r, String text) {
    u32 n = MIN(text.len, (u32)sizeof(r->message) - 1);
    memcpy(r->message, text.data, n);
    r->message[n] = 0;
}

// Runs a command line to its end. Output goes to the ring (`show`) or into
// r->query. Returns 1 when the process ran, with its exit code.
static b32 runner_run(BuildRunner* r, String command, String dir, b32 show, String* captured, s32* exit_code) {
    runner_lock(r);
    b32 started = !atomic_load_u32(&r->cancel) &&
                  platform_process_start(&r->process, &r->scratch, command, dir, PLATFORM_PROCESS_CAPTURE);
    if (started) atomic_store_u32(&r->process_live, 1);
    runner_unlock(r);
    if (!started) return 0;
    u32 query_length = 0;
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        u32 got = platform_process_read(&r->process, buffer, sizeof(buffer), 20, &finished);
        if (got && show) runner_output(r, buffer, got);
        if (got && !show) {
            u32 n = (u32)MIN((u64)got, BUILD_QUERY_CAPACITY - 1 - query_length);
            memcpy(r->query + query_length, buffer, n);
            query_length += n;
        }
        if (finished) break;
        if (atomic_load_u32(&r->quit)) platform_process_kill(&r->process);
    }
    if (show && r->line_length) runner_output(r, "\n", 1);
    s32 code = 1;
    platform_process_wait(&r->process, 0xFFFFFFFFu, &code);
    runner_lock(r);
    atomic_store_u32(&r->process_live, 0);
    platform_process_close(&r->process);
    runner_unlock(r);
    r->query[query_length] = 0;
    if (captured) *captured = str_make(r->query, query_length);
    *exit_code = code;
    return 1;
}

// The first line of a command's output, or "".
static String runner_first_line(String text) {
    String line = str_make("", 0);
    str_next_token(&text, '\n', &line);
    return str_trim(line);
}

static b32 runner_set_msbuild(BuildRunner* r, String path) {
    u32 length = 0;
    if (!platform_append_argument(r->msbuild, &length, sizeof(r->msbuild), path)) return 0;
    if (path.len < sizeof(r->msbuild_path)) {
        memcpy(r->msbuild_path, path.data, path.len);
        r->msbuild_path[path.len] = 0;
    }
    r->msbuild_found = 1;
    return 1;
}

// Keeps the MSBuild found in the toolchain file. One that cannot be written
// (a read-only folder) is simply looked for again on the next start.
static void runner_keep_msbuild(BuildRunner* r, String path) {
    String file_path = str_cstr(r->toolchain_file);
    if (file_path.len == 0) return;
    Arena* scratch = &r->scratch;
    ArenaMark mark = arena_mark(scratch);
    String text = build_toolchain_text(scratch, path);
    PlatformFile file;
    if (text.len && platform_file_create(scratch, file_path, &file)) {
        platform_file_write(&file, text.data, text.len);
        platform_file_close(&file);
    }
    arena_restore(mark);
}

// Finds MSBuild once: the one the toolchain file names while it exists, else
// with vswhere (any Visual Studio 2017 or later, Build Tools included), else
// in Visual Studio's default folders (Visual Studio 2026, 2022, ...). What is
// found is kept in the toolchain file.
static b32 runner_find_msbuild(BuildRunner* r) {
    if (r->msbuild_found) return 1;
    Arena* scratch = &r->scratch;
    ArenaMark mark = arena_mark(scratch);
    String text;
    if (r->toolchain_file[0] && platform_read_file(scratch, scratch, str_cstr(r->toolchain_file), &text)) {
        String path = build_toolchain_msbuild(text);
        if (path.len && platform_file_exists(scratch, path)) runner_set_msbuild(r, path);
    }
    if (r->msbuild_found) {
        arena_restore(mark);
        return 1;
    }
    String x86 = str_make("", 0), programs = str_make("", 0), found = str_make("", 0);
    b32 has_x86 = platform_environment(scratch, scratch, "ProgramFiles(x86)", &x86);
    platform_environment(scratch, scratch, "ProgramFiles", &programs);
    if (has_x86) {
        String vswhere = str_concat(scratch, x86, STR("\\Microsoft Visual Studio\\Installer\\vswhere.exe"));
        if (platform_file_exists(scratch, vswhere)) {
            char* line = r->command;
            u32 length = 0;
            b32 ok = platform_append_argument(line, &length, BUILD_COMMAND_CAPACITY, vswhere);
            static const char* const args[] = { "-latest", "-prerelease", "-products", "*", "-requires",
                                                "Microsoft.Component.MSBuild", "-utf8", "-find",
                                                "MSBuild\\**\\Bin\\MSBuild.exe" };
            for (u32 i = 0; ok && i < ARRAY_COUNT(args); ++i) ok = build_switch(line, &length, BUILD_COMMAND_CAPACITY, args[i]);
            String output;
            s32 code = 1;
            if (ok && runner_run(r, str_make(line, length), STR(""), 0, &output, &code) && code == 0) {
                String path = runner_first_line(output);
                if (path.len && platform_file_exists(scratch, path)) found = path;
            }
        }
    }
    // Build Tools install into Program Files (x86) by default.
    String roots[2] = { programs, x86 };
    if (found.len || build_find_msbuild_in(scratch, scratch, roots, ARRAY_COUNT(roots), &found)) {
        if (runner_set_msbuild(r, found)) runner_keep_msbuild(r, found);
    }
    arena_restore(mark);
    return r->msbuild_found;
}

// The MSBuild command (a quoted path, or the override prefix as given) and
// the request's arguments, in r->command.
static b32 runner_msbuild_command(BuildRunner* r, const BuildRequest* q, b32 query, u32* length) {
    String msbuild = str_cstr(r->msbuild);
    *length = 0;
    if (msbuild.len >= BUILD_COMMAND_CAPACITY) return 0;
    memcpy(r->command, msbuild.data, msbuild.len);
    *length = msbuild.len;
    r->command[*length] = 0;
    return build_msbuild_arguments(q, query, r->command, length, BUILD_COMMAND_CAPACITY);
}

static void runner_finish(BuildRunner* r, u32 result, u64 start) {
    r->elapsed_ms = platform_ticks_to_ms(platform_ticks() - start);
    atomic_store_u32(&r->result, result);
    runner_set_phase(r, BUILD_PHASE_DONE);
}

// Asks MSBuild for what Start runs.
static b32 runner_query(BuildRunner* r, const BuildRequest* q, BuildRunProperties* properties, String* error) {
    Arena* scratch = &r->scratch;
    if (!runner_find_msbuild(r)) {
        *error = STR("MSBuild was not found, so what to start cannot be found out. Install Visual Studio 2026 or its "
                     "Build Tools, or set JOOBALLIN_MSBUILD to the MSBuild command.");
        return 0;
    }
    u32 length = 0;
    b32 ok = runner_msbuild_command(r, q, 1, &length);
    String output = str_make("", 0);
    s32 code = 1;
    if (ok) ok = runner_run(r, str_make(r->command, length), path_directory(str_cstr(q->project_path)), 0, &output, &code);
    if (atomic_load_u32(&r->cancel)) {
        *error = STR("Start cancelled");
        return 0;
    }
    if (!ok || code != 0 || !build_parse_properties(scratch, output, properties)) {
        if (output.len) runner_print(r, output);
        *error = STR("MSBuild could not tell what to start (Visual Studio 2022 17.8 or later is needed).");
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// CMake targets.

// Finds CMake once: the override, else the one that comes with Visual
// Studio (next to the MSBuild found), else "cmake" on PATH.
static void runner_find_cmake(BuildRunner* r) {
    if (r->cmake_found) return;
    Arena* scratch = &r->scratch;
    ArenaMark mark = arena_mark(scratch);
    runner_find_msbuild(r);
    String bundled = r->msbuild_path[0] ? build_cmake_bundled(scratch, str_cstr(r->msbuild_path)) : str_make("", 0);
    String path = bundled.len && platform_file_exists(scratch, bundled) ? bundled : STR("cmake");
    u32 length = 0;
    r->cmake_found = platform_append_argument(r->cmake, &length, sizeof(r->cmake), path);
    arena_restore(mark);
}

// Creates `path` and the folders above it that are missing.
static b32 runner_make_directories(Arena* scratch, String path) {
    for (u32 i = 1; i < path.len; ++i) {
        if (!char_is_sep(path.data[i]) || char_is_sep(path.data[i - 1]) || path.data[i - 1] == ':') continue;
        platform_create_directory(scratch, str_prefix(path, i), 0);
    }
    return platform_create_directory(scratch, path, 0);
}

// Runs one CMake step of the request, shown in the output.
static b32 runner_cmake_step(BuildRunner* r, const BuildRequest* q, u32 step, b32 platform, s32* code) {
    u32 length = 0;
    String cmake = str_cstr(r->cmake);
    if (cmake.len >= BUILD_COMMAND_CAPACITY) return 0;
    memcpy(r->command, cmake.data, cmake.len);
    length = cmake.len;
    r->command[length] = 0;
    if (!build_cmake_arguments(q, step, platform, r->command, &length, BUILD_COMMAND_CAPACITY)) return 0;
    runner_print(r, str_concat(&r->scratch, str_make(r->command, length), STR("\n")));
    return runner_run(r, str_make(r->command, length), str_cstr(q->source_dir), 1, 0, code);
}

// Configures the build tree when it has not been (or CMake has not
// described it yet), then builds, rebuilds or cleans the target. Returns 0
// when CMake could not be run, else 1 with the exit code of the last step.
static b32 runner_cmake(BuildRunner* r, const BuildRequest* q, s32* code) {
    Arena* scratch = &r->scratch;
    ArenaMark mark = arena_mark(scratch);
    *code = 0;
    String build_dir = str_cstr(q->build_dir);
    String cache = path_join_normalize(scratch, build_dir, STR("CMakeCache.txt"), PATH_SEP);
    String reply = path_join_normalize(scratch, build_dir, STR(".cmake/api/v1/reply"), PATH_SEP);
    b32 configured = platform_file_exists(scratch, cache);
    if (q->action == BUILD_ACTION_CLEAN && !configured) {
        runner_print(r, str_concat3(scratch, STR("Nothing to clean: "), build_dir, STR(" was never configured.\n")));
        arena_restore(mark);
        return 1;
    }
    // The query makes every configure (also the one a build reruns after a
    // CMakeLists.txt changed) describe the targets.
    String query = build_cmake_query_path(scratch, build_dir);
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    if (query.len && runner_make_directories(scratch, path_directory(query)) &&
        !platform_file_exists(scratch, query) && platform_file_create(scratch, query, &file)) {
        platform_file_close(&file);
    }
    b32 ok = 1;
    if (!configured || !platform_directory_exists(scratch, reply)) {
        // A new build tree gets CMake's default generator (Visual Studio's
        // on Windows, which needs no developer prompt) for the platform,
        // unless CMAKE_GENERATOR chooses another.
        String generator = str_make("", 0);
        b32 platform = 0;
#if defined(_WIN32)
        platform = !configured && !platform_environment(scratch, scratch, "CMAKE_GENERATOR", &generator);
#endif
        (void)generator;
        ok = runner_cmake_step(r, q, BUILD_CMAKE_CONFIGURE, platform, code);
    }
    if (ok && *code == 0 && !atomic_load_u32(&r->cancel)) ok = runner_cmake_step(r, q, BUILD_CMAKE_BUILD, 0, code);
    arena_restore(mark);
    return ok;
}

// Starts the program a successful build made.
static b32 runner_launch(BuildRunner* r, const BuildRequest* q) {
    Arena* scratch = &r->scratch;
    ArenaMark mark = arena_mark(scratch);
    u32 length = 0;
    String error = str_make("", 0);
    b32 debug = q->action == BUILD_ACTION_DEBUG;
    BuildRunProperties properties;
    BuildLaunch launch;
    memset(&properties, 0, sizeof(properties));
    memset(&launch, 0, sizeof(launch));
    // NMake projects say what to start in the properties already evaluated.
    String unresolved = str_make("", 0);
    b32 cmake = q->kind == PROJECT_KIND_CMAKE;
    b32 ok = !cmake && r->nmake && build_evaluation_run_properties(&r->evaluation, &properties, &unresolved);
    if (cmake) {
        // What CMake's file API says the target builds, in its folder.
        ok = build_cmake_program(&r->project, scratch, str_cstr(q->build_dir), str_cstr(q->configuration),
                                 str_cstr(q->project_name), &launch.program, &error);
        if (ok) {
            launch.arguments = str_make("", 0);
            launch.working_dir = path_directory(launch.program);
        }
    } else if (!ok) {
        if (unresolved.len) {
            String text = str_concat3(scratch, STR("The debugger settings refer to "), unresolved,
                                      STR(", which only MSBuild can evaluate; asking MSBuild what to start.\n"));
            runner_print(r, text);
        }
        memset(&properties, 0, sizeof(properties));
        ok = runner_query(r, q, &properties, &error);
    }
    if (ok && !cmake) ok = build_choose_launch(scratch, q, &properties, &launch, &error);
    if (ok && path_is_absolute(launch.program) && !platform_file_exists(scratch, launch.program)) {
        error = str_concat(scratch, STR("The program does not exist: "), launch.program);
        ok = 0;
    }
    if (ok) {
        // Console programs keep their window open after they end.
        b32 console = 0;
        PlatformFile file;
        PlatformFileInfo info;
        memset(&info, 0, sizeof(info));
        if (path_is_absolute(launch.program) && platform_file_open_read(scratch, launch.program, &file, &info)) {
            char header[4096];
            u32 size = (u32)MIN(info.size, (u64)sizeof(header));
            if (platform_file_read(&file, header, size)) console = build_is_console_program(str_make(header, size));
            platform_file_close(&file);
        }
        length = 0;
        if (debug) {
            ok = debugger_command_line(r->command, &length, BUILD_COMMAND_CAPACITY, str_cstr(q->debugger),
                                       launch.program, launch.arguments);
        } else {
            ok = platform_append_argument(r->command, &length, BUILD_COMMAND_CAPACITY, launch.program);
            if (ok && launch.arguments.len) {
                ok = length + 1 + launch.arguments.len < BUILD_COMMAND_CAPACITY;
                if (ok) {
                    r->command[length++] = ' ';
                    memcpy(r->command + length, launch.arguments.data, launch.arguments.len);
                    length += launch.arguments.len;
                    r->command[length] = 0;
                }
            }
        }
        String shown = str_concat3(scratch, STR("Starting "), str_make(r->command, length), STR("\n"));
        runner_print(r, shown);
        // The debugger gives a console program its own console; raddbg
        // takes its working directory from its own.
        if (ok) {
            ok = platform_process_start(&r->program, scratch, str_make(r->command, length), launch.working_dir,
                                        console && !debug ? PLATFORM_PROCESS_PAUSE : 0);
        }
        if (!ok) {
            error = debug ? str_concat(scratch, STR("Unable to start the debugger: "), str_cstr(q->debugger))
                          : str_concat(scratch, STR("Unable to start "), launch.program);
        }
    }
    if (ok) {
        String name = path_file_name(launch.program);
        u32 n = MIN(name.len, (u32)sizeof(r->program_name) - 1);
        memcpy(r->program_name, name.data, n);
        r->program_name[n] = 0;
        atomic_store_u32(&r->debugging, debug ? 1u : 0u);
        runner_message(r, str_concat3(scratch, STR("Started "), name, debug ? STR(" in raddbg") : STR("")));
    } else {
        runner_print(r, str_concat(scratch, error, STR("\n")));
        runner_message(r, error);
    }
    arena_restore(mark);
    return ok;
}

// Runs the NMake command lines from a script next to the solution (in
// .jooballin), in the project's directory, until one fails. Returns 0 when
// one could not be run, else 1 with the exit code of the last.
static b32 runner_nmake(BuildRunner* r, const BuildRequest* q, const BuildNmake* nmake, s32* code) {
    Arena* scratch = &r->scratch;
    String project_dir = path_directory(str_cstr(q->project_path));
    *code = 0;
    for (u32 i = 0; i < nmake->count && *code == 0; ++i) {
        ArenaMark mark = arena_mark(scratch);
        String command = str_trim(nmake->commands[i]);
        if (command.len == 0) {
            // Visual Studio skips an action without a command line, with a warning.
            char text[BUILD_PATH_CAPACITY + 2 * BUILD_NAME_CAPACITY + 128];
            int n = snprintf(text, sizeof(text), "%s : warning : %.*s is not set for %s|%s, so there is nothing to run.\n",
                             q->project_path, (int)nmake->names[i].len, nmake->names[i].data, q->configuration,
                             q->platform);
            if (n > 0) runner_output(r, text, MIN((u32)n, (u32)sizeof(text) - 1));
            arena_restore(mark);
            continue;
        }
        runner_print(r, str_concat(scratch, command, STR("\n")));
#if defined(_WIN32)
        const char* extension = ".cmd";
#else
        const char* extension = ".sh";
#endif
        char name[64];
        snprintf(name, sizeof(name), "nmake-%u%s", atomic_load_u32(&r->generation), extension);
        String dir = str_concat(scratch, path_directory(str_cstr(q->solution_path)), STR(PATH_SEP_STR ".jooballin"));
        String script = str_concat3(scratch, dir, STR(PATH_SEP_STR), str_cstr(name));
        String body = build_script_text(scratch, command);
        PlatformFile file;
        b32 ok = dir.len && script.len && body.len && platform_create_directory(scratch, dir, 1) &&
                 platform_file_create(scratch, script, &file);
        if (ok) {
            ok = platform_file_write(&file, body.data, body.len);
            platform_file_close(&file);
        }
        u32 length = 0;
        ok = ok && build_script_command(script, r->command, &length, BUILD_COMMAND_CAPACITY) &&
             runner_run(r, str_make(r->command, length), project_dir, 1, 0, code);
        if (script.len) platform_delete_file(scratch, script);
        arena_restore(mark);
        if (!ok) return 0;
    }
    return 1;
}

static void runner_execute(BuildRunner* r) {
    const BuildRequest* q = &r->request;
    Arena* scratch = &r->scratch;
    u64 start = platform_ticks();
    char text[2048];
    static const char* const verbs[] = { "Build", "Rebuild", "Clean", "Build", "Build" };
    const char* verb = verbs[q->action < ARRAY_COUNT(verbs) ? q->action : 0];
    int n = snprintf(text, sizeof(text), "------ %s started: Project: %s, Configuration: %s %s ------\n", verb,
                     q->project_name, q->configuration, q->platform);
    if (n > 0) runner_print(r, str_make(text, (u32)MIN((u32)n, (u32)sizeof(text) - 1)));

    // A Makefile project runs its NMake command lines, as Visual Studio's
    // makefile targets do; MSBuild builds everything else, and what refers
    // to properties only MSBuild can evaluate.
    BuildNmake nmake;
    memset(&nmake, 0, sizeof(nmake));
    r->nmake = 0;
    if (q->kind == PROJECT_KIND_CPP && build_evaluate(&r->evaluation, &r->project, scratch, q)) {
        build_nmake_commands(&r->evaluation, q->action, &nmake);
        if (nmake.makefile && nmake.unresolved.len) {
            String note = str_concat3(scratch, nmake.unresolved_in, STR(" refers to "), nmake.unresolved);
            runner_print(r, str_concat(scratch, note, STR(", which only MSBuild can evaluate; building with MSBuild.\n")));
        }
        r->nmake = nmake.makefile && nmake.unresolved.len == 0;
    }
    b32 ok = 0;
    s32 code = 1;
    b32 cmake = q->kind == PROJECT_KIND_CMAKE;
    if (cmake) {
        runner_set_phase(r, BUILD_PHASE_LOCATING);
        runner_find_cmake(r);
        runner_set_phase(r, BUILD_PHASE_BUILDING);
        ok = r->cmake_found && runner_cmake(r, q, &code);
    } else if (r->nmake) {
        runner_set_phase(r, BUILD_PHASE_BUILDING);
        ok = runner_nmake(r, q, &nmake, &code);
    } else {
        runner_set_phase(r, BUILD_PHASE_LOCATING);
        if (!runner_find_msbuild(r)) {
            String error = STR("MSBuild was not found. Install Visual Studio 2026 or its Build Tools, or set "
                               "JOOBALLIN_MSBUILD to the MSBuild command.");
            runner_print(r, str_concat(scratch, error, STR("\n")));
            runner_message(r, error);
            runner_finish(r, BUILD_RESULT_ERROR, start);
            return;
        }
        runner_set_phase(r, BUILD_PHASE_BUILDING);
        u32 length = 0;
        ok = runner_msbuild_command(r, q, 0, &length);
        if (ok) {
            runner_print(r, str_concat(scratch, str_make(r->command, length), STR("\n")));
            ok = runner_run(r, str_make(r->command, length), path_directory(str_cstr(q->project_path)), 1, 0, &code);
        }
    }
    b32 cancelled = atomic_load_u32(&r->cancel) != 0;
    f64 seconds = platform_ticks_to_ms(platform_ticks() - start) / 1000.0;
    u32 errors = atomic_load_u32(&r->errors), warnings = atomic_load_u32(&r->warnings);
    // Like MSBuild's Exec task, errors printed fail an NMake command line.
    if (r->nmake && ok && code == 0 && errors) code = 1;
    u32 result;
    if (cancelled) {
        result = BUILD_RESULT_CANCELLED;
        n = snprintf(text, sizeof(text), "%s cancelled", verb);
    } else if (!ok && cmake) {
        result = BUILD_RESULT_ERROR;
        n = snprintf(text, sizeof(text), "Unable to start CMake: %s. Install Visual Studio's C++ CMake tools or CMake, "
                     "or set JOOBALLIN_CMAKE to the CMake command.", r->cmake);
    } else if (!ok && r->nmake) {
        result = BUILD_RESULT_ERROR;
        n = snprintf(text, sizeof(text), "Unable to run the NMake command line of %s", q->project_name);
    } else if (!ok) {
        result = BUILD_RESULT_ERROR;
        n = snprintf(text, sizeof(text), "Unable to start MSBuild: %s", r->msbuild);
    } else if (code != 0) {
        result = BUILD_RESULT_FAILED;
        n = snprintf(text, sizeof(text), "%s failed: %u error%s, %u warning%s (%.1f s)", verb, errors,
                     errors == 1 ? "" : "s", warnings, warnings == 1 ? "" : "s", seconds);
    } else {
        result = BUILD_RESULT_SUCCEEDED;
        n = snprintf(text, sizeof(text), "%s succeeded: %u warning%s (%.1f s)", verb, warnings,
                     warnings == 1 ? "" : "s", seconds);
    }
    String summary = str_make(text, n > 0 ? (u32)MIN((u32)n, (u32)sizeof(text) - 1) : 0);
    runner_message(r, summary);
    runner_print(r, str_concat3(scratch, STR("========== "), summary, STR(" ==========\n")));
    if (result == BUILD_RESULT_SUCCEEDED && (q->action == BUILD_ACTION_RUN || q->action == BUILD_ACTION_DEBUG)) {
        runner_set_phase(r, BUILD_PHASE_QUERYING);
        if (!runner_launch(r, q)) result = atomic_load_u32(&r->cancel) ? BUILD_RESULT_CANCELLED : BUILD_RESULT_ERROR;
    }
    runner_finish(r, result, start);
}

static void runner_thread(void* data) {
    BuildRunner* r = (BuildRunner*)data;
    // MSBuild is looked for at start-up, so builds need not wait for it.
    if (atomic_load_u32(&r->phase) == BUILD_PHASE_LOCATING) {
        runner_find_msbuild(r);
        arena_reset(&r->scratch);
        runner_set_phase(r, BUILD_PHASE_IDLE);
    }
    for (;;) {
        platform_semaphore_wait(&r->wake);
        if (atomic_load_u32(&r->quit)) break;
        arena_reset(&r->scratch);
        arena_reset(&r->project);
        runner_execute(r);
    }
}

u64 build_runner_memory_required(void) {
    return BUILD_RING_CAPACITY + BUILD_QUERY_CAPACITY + BUILD_SCRATCH_CAPACITY + BUILD_COMMAND_CAPACITY +
           BUILD_EVAL_CAPACITY + 5 * 64 + build_diagnostics_memory_required();
}

b32 build_runner_init(BuildRunner* r, Arena* arena, String msbuild_override, String toolchain_file,
                      BuildNotifyFn notify, void* user) {
    memset(r, 0, sizeof(*r));
    r->notify = notify;
    r->user = user;
    r->ring = (char*)arena_push(arena, BUILD_RING_CAPACITY, 64);
    r->query = (char*)arena_push(arena, BUILD_QUERY_CAPACITY, 64);
    r->command = (char*)arena_push(arena, BUILD_COMMAND_CAPACITY, 64);
    void* scratch = arena_push(arena, BUILD_SCRATCH_CAPACITY, 64);
    void* project = arena_push(arena, BUILD_EVAL_CAPACITY, 64);
    if (!r->ring || !r->query || !r->command || !scratch || !project) return 0;
    if (!build_diagnostics_init(&r->diagnostics, arena)) return 0;
    arena_init(&r->scratch, scratch, BUILD_SCRATCH_CAPACITY, "build");
    arena_init(&r->project, project, BUILD_EVAL_CAPACITY, "build project");
    if (msbuild_override.len) {
        if (msbuild_override.len >= sizeof(r->msbuild)) return 0;
        memcpy(r->msbuild, msbuild_override.data, msbuild_override.len);
        r->msbuild[msbuild_override.len] = 0;
        r->msbuild_found = 1;
    }
    if (toolchain_file.len >= sizeof(r->toolchain_file)) toolchain_file = str_make("", 0);
    memcpy(r->toolchain_file, toolchain_file.data, toolchain_file.len);
    r->toolchain_file[toolchain_file.len] = 0;
    if (!platform_semaphore_init(&r->wake)) return 0;
    // Busy until the thread has looked for MSBuild.
    if (!r->msbuild_found) r->phase = BUILD_PHASE_LOCATING;
    if (!platform_thread_start(&r->thread, runner_thread, r)) {
        r->phase = BUILD_PHASE_IDLE;
        platform_semaphore_destroy(&r->wake);
        return 0;
    }
    r->started = 1;
    return 1;
}

void build_runner_set_cmake(BuildRunner* r, String command) {
    if (command.len == 0 || command.len >= sizeof(r->cmake)) return;
    memcpy(r->cmake, command.data, command.len);
    r->cmake[command.len] = 0;
    r->cmake_found = 1;
}

void build_runner_shutdown(BuildRunner* r) {
    if (!r->started) return;
    atomic_store_u32(&r->quit, 1);
    build_runner_cancel(r);
    platform_semaphore_signal(&r->wake, 1);
    platform_thread_join(&r->thread);
    platform_semaphore_destroy(&r->wake);
    // A program that was started keeps running.
    if (r->program.process) platform_process_close(&r->program);
    r->started = 0;
}

b32 build_runner_start(BuildRunner* r, const BuildRequest* request) {
    if (!r->started || build_runner_busy(r)) return 0;
    if (r->program.process) platform_process_close(&r->program);
    atomic_store_u32(&r->debugging, 0);
    r->request = *request;
    r->program_name[0] = 0;
    r->message[0] = 0;
    r->line_length = 0;
    build_diagnostics_clear(&r->diagnostics);
    atomic_store_u32(&r->cancel, 0);
    atomic_store_u32(&r->errors, 0);
    atomic_store_u32(&r->warnings, 0);
    atomic_store_u32(&r->result, BUILD_RESULT_NONE);
    atomic_add_u32(&r->generation, 1);
    // Busy from now on, so a second request cannot slip in.
    atomic_store_u32(&r->phase, BUILD_PHASE_PREPARING);
    platform_semaphore_signal(&r->wake, 1);
    return 1;
}

void build_runner_cancel(BuildRunner* r) {
    atomic_store_u32(&r->cancel, 1);
    runner_lock(r);
    if (atomic_load_u32(&r->process_live)) platform_process_kill(&r->process);
    runner_unlock(r);
}

u32 build_runner_read(BuildRunner* r, char* out, u32 capacity) {
    u64 tail = r->ring_tail;
    u64 head = atomic_load_u64(&r->ring_head);
    u32 n = (u32)MIN(head - tail, (u64)capacity);
    u32 at = (u32)(tail & (BUILD_RING_CAPACITY - 1));
    u32 first = MIN(n, (u32)(BUILD_RING_CAPACITY - at));
    memcpy(out, r->ring + at, first);
    memcpy(out + first, r->ring, n - first);
    atomic_store_u64(&r->ring_tail, tail + n);
    return n;
}

b32 build_runner_program_running(BuildRunner* r) {
    if (build_runner_busy(r) || !r->program.process) return 0;
    return !platform_process_wait(&r->program, 0, 0);
}

void build_runner_stop_program(BuildRunner* r) {
    if (build_runner_busy(r) || !r->program.process) return;
    platform_process_kill(&r->program);
}

b32 build_runner_debugger_running(BuildRunner* r) {
    return atomic_load_u32(&r->debugging) && build_runner_program_running(r);
}
