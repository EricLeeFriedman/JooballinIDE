// solution.cpp - solution model storage, shared helpers and the top level loader.
#include "solution.h"
#include "platform.h"
#include "text.h"

SolutionCapacity solution_default_capacity(void) {
    SolutionCapacity c;
    c.folders         = 16 * 1024;
    c.files           = 64 * 1024;
    c.configs         = 1024;
    c.projects        = 16 * 1024;
    c.items           = 512 * 1024;
    c.references      = 128 * 1024;
    c.targets         = 64 * 1024;
    c.project_configs = 128 * 1024;
    c.properties      = 128 * 1024;
    c.diagnostics     = 16 * 1024;
    return c;
}

b32 solution_init(Solution* sol, Arena* model, SolutionCapacity capacity) {
    memset(sol, 0, sizeof(*sol));
    sol->capacity = capacity;
    sol->folders         = ARENA_PUSH_ARRAY_NOZERO(model, SolutionFolder, capacity.folders);
    sol->files           = ARENA_PUSH_ARRAY_NOZERO(model, SolutionFile, capacity.files);
    sol->configs         = ARENA_PUSH_ARRAY_NOZERO(model, SolutionConfig, capacity.configs);
    sol->projects        = ARENA_PUSH_ARRAY_NOZERO(model, Project, capacity.projects);
    sol->items           = ARENA_PUSH_ARRAY_NOZERO(model, ProjectItem, capacity.items);
    sol->references      = ARENA_PUSH_ARRAY_NOZERO(model, ProjectReference, capacity.references);
    sol->targets         = ARENA_PUSH_ARRAY_NOZERO(model, ProjectTarget, capacity.targets);
    sol->project_configs = ARENA_PUSH_ARRAY_NOZERO(model, ProjectConfig, capacity.project_configs);
    sol->properties      = ARENA_PUSH_ARRAY_NOZERO(model, ProjectProperty, capacity.properties);
    sol->diagnostics     = ARENA_PUSH_ARRAY_NOZERO(model, String, capacity.diagnostics);

    u64 slots = 16;
    while (slots < (u64)capacity.items * 2) slots <<= 1;
    if (slots > 0x80000000ull) return 0;
    sol->item_slots       = ARENA_PUSH_ARRAY_NOZERO(model, u32, slots);
    sol->item_slot_hashes = ARENA_PUSH_ARRAY_NOZERO(model, u32, slots);
    if (!sol->folders || !sol->files || !sol->configs || !sol->projects || !sol->items || !sol->references ||
        !sol->targets || !sol->project_configs || !sol->properties || !sol->diagnostics || !sol->item_slots ||
        !sol->item_slot_hashes) {
        return 0;
    }
    memset(sol->item_slots, 0xFF, (size_t)(slots * sizeof(u32)));
    sol->item_slot_mask = (u32)(slots - 1);
    return 1;
}

ProjectKind project_kind_from_path(String path) {
    String ext = path_extension(path);
    if (str_eq_nocase(ext, STR(".vcxproj"))) return PROJECT_KIND_CPP;
    if (str_eq_nocase(ext, STR(".csproj"))) return PROJECT_KIND_CSHARP;
    if (str_eq_nocase(ext, STR(".vbproj"))) return PROJECT_KIND_VB;
    if (str_eq_nocase(ext, STR(".fsproj"))) return PROJECT_KIND_FSHARP;
    if (str_eq_nocase(ext, STR(".vcxitems")) || str_eq_nocase(ext, STR(".shproj")) ||
        str_eq_nocase(ext, STR(".projitems"))) {
        return PROJECT_KIND_SHARED;
    }
    if (str_find(path, STR("://"), 0) != INVALID_INDEX) return PROJECT_KIND_WEBSITE;
    // .vdproj (installer) and friends are not MSBuild files.
    if (str_eq_nocase(ext, STR(".vdproj"))) return PROJECT_KIND_UNKNOWN;
    if (ext.len > 5 && str_ends_with_nocase(ext, STR("proj"))) return PROJECT_KIND_OTHER_MSBUILD;
    if (ext.len == 0) return PROJECT_KIND_WEBSITE;
    return PROJECT_KIND_UNKNOWN;
}

void solution_add_diagnostic(Solution* sol, Memory* memory, String a, String b, String c) {
    if (sol->diagnostic_count >= sol->capacity.diagnostics) {
        sol->truncated = 1;
        return;
    }
    sol->diagnostics[sol->diagnostic_count++] = str_concat3(&memory->strings, a, b, c);
}

u32 solution_add_folder(Solution* sol, String name, u32 parent) {
    if (sol->folder_count >= sol->capacity.folders) {
        sol->truncated = 1;
        return INVALID_INDEX;
    }
    u32 index = sol->folder_count++;
    SolutionFolder* folder = &sol->folders[index];
    memset(folder, 0, sizeof(*folder));
    folder->name = name;
    folder->parent_folder = parent;
    return index;
}

u32 solution_add_project(Solution* sol, Memory* memory, String name, String path, String type_guid, String guid, u32 parent) {
    if (sol->project_count >= sol->capacity.projects) {
        sol->truncated = 1;
        return INVALID_INDEX;
    }
    u32 index = sol->project_count++;
    Project* project = &sol->projects[index];
    memset(project, 0, sizeof(*project));
    project->name = name;
    project->path = path;
    project->type_guid = type_guid;
    project->guid = guid;
    project->parent_folder = parent;
    project->kind = project_kind_from_path(path);
    if (project->kind == PROJECT_KIND_WEBSITE && str_find(path, STR("://"), 0) != INVALID_INDEX) {
        project->abs_path = path;
        project->dir = path;
    } else {
        project->abs_path = path_join_normalize(&memory->strings, sol->dir, path, PATH_SEP);
        project->dir = path_directory(project->abs_path);
    }
    if (name.len == 0) project->name = path_stem(path);
    return index;
}

u32 solution_add_file(Solution* sol, Memory* memory, String path, u32 parent) {
    if (sol->file_count >= sol->capacity.files) {
        sol->truncated = 1;
        return INVALID_INDEX;
    }
    u32 index = sol->file_count++;
    SolutionFile* file = &sol->files[index];
    file->path = path;
    file->abs_path = path_join_normalize(&memory->strings, sol->dir, path, PATH_SEP);
    file->parent_folder = parent;
    return index;
}

void solution_add_config(Solution* sol, String configuration, String platform) {
    for (u32 i = 0; i < sol->config_count; ++i) {
        if (str_eq_nocase(sol->configs[i].configuration, configuration) && str_eq_nocase(sol->configs[i].platform, platform)) return;
    }
    if (sol->config_count >= sol->capacity.configs) {
        sol->truncated = 1;
        return;
    }
    SolutionConfig* config = &sol->configs[sol->config_count++];
    config->configuration = configuration;
    config->platform = platform;
}

static b32 looks_like_xml(String text) {
    text = str_trim(text);
    return text.len > 0 && text.data[0] == '<';
}

b32 solution_load(Memory* memory, String path, SolutionCapacity capacity, Solution* out) {
    u64 start = platform_ticks();
    if (!solution_init(out, &memory->model, capacity)) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    out->path = platform_absolute_path(&memory->strings, &memory->scratch, path);
    out->dir = path_directory(out->path);
    out->name = path_stem(out->path);

    String raw;
    if (!platform_read_file(&memory->files, &memory->scratch, out->path, &raw)) {
        solution_add_diagnostic(out, memory, STR("Unable to read solution file: "), out->path, STR(""));
        out->load_ms = platform_ticks_to_ms(platform_ticks() - start);
        return 0;
    }
    String text = text_decode_to_utf8(&memory->files, raw);

    b32 slnx = str_ends_with_nocase(out->path, STR(".slnx")) ||
               (!str_ends_with_nocase(out->path, STR(".sln")) && looks_like_xml(text));
    if (slnx) {
        out->format = SOLUTION_FORMAT_SLNX;
        solution_parse_slnx(out, memory, text);
    } else {
        out->format = SOLUTION_FORMAT_SLN;
        solution_parse_sln(out, memory, text);
    }

    for (u32 i = 0; i < out->project_count; ++i) {
        ArenaMark mark = arena_mark(&memory->scratch);
        project_load(out, memory, i);
        arena_restore(mark);
    }

    if (memory->files.overflowed || memory->strings.overflowed || memory->model.overflowed) out->truncated = 1;
    if (out->truncated) {
        solution_add_diagnostic(out, memory, STR("The solution is too large for the configured memory budget; "),
                                STR("the explorer shows a partial view."), STR(""));
    }
    out->load_ms = platform_ticks_to_ms(platform_ticks() - start);
    return 1;
}
