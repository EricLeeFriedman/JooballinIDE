// solution.cpp - solution model storage, shared helpers and the top level loader.
#include "solution/solution.h"
#include "base/jobs.h"
#include "base/platform.h"
#include "base/text.h"

static_assert(JOBS_MAX_WORKERS == ARRAY_COUNT(((LoadStats*)0)->workers), "LoadStats.workers must cover every job worker");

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
    c.config_rules    = 128 * 1024;
    return c;
}

b32 solution_path_is_folder(String path) {
    return path.len && char_is_sep(path.data[path.len - 1]);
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
    sol->config_rules    = ARENA_PUSH_ARRAY_NOZERO(model, SolutionConfigRule, capacity.config_rules);
    if (!sol->folders || !sol->files || !sol->configs || !sol->projects || !sol->items || !sol->references ||
        !sol->targets || !sol->project_configs || !sol->properties || !sol->diagnostics || !sol->config_rules) {
        return 0;
    }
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

SolutionConfigRule* solution_add_config_rule(Solution* sol, u32 project, String solution_configuration,
                                             String solution_platform) {
    if (sol->config_rule_count >= sol->capacity.config_rules) {
        sol->truncated = 1;
        return 0;
    }
    SolutionConfigRule* rule = &sol->config_rules[sol->config_rule_count++];
    rule->solution_configuration = solution_configuration;
    rule->solution_platform = solution_platform;
    rule->configuration = str_make("", 0);
    rule->platform = str_make("", 0);
    rule->project = project;
    rule->build = -1;
    return rule;
}

static b32 looks_like_xml(String text) {
    text = str_trim(text);
    return text.len > 0 && text.data[0] == '<';
}

b32 load_context_init(LoadContext* ctx, Solution* sol, Memory* memory, u32 worker_count) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->sol = sol;
    ctx->memory = memory;
    ctx->start_ticks = platform_ticks();
    if (worker_count == 0) worker_count = 1;
    ctx->workers = ARENA_PUSH_ARRAY(&memory->scratch, LoadWorker, worker_count);
    ctx->outputs = ARENA_PUSH_ARRAY(&memory->scratch, ProjectOutput, sol->project_count ? sol->project_count : 1);
    if (!ctx->workers || !ctx->outputs) return 0;
    ctx->worker_count = worker_count;
    // Chunk sizes keep a worker's hot allocations within its L2 (512 KB on
    // the reference Zen 3) while making chunk hand-outs rare.
    for (u32 i = 0; i < worker_count; ++i) {
        LoadWorker* w = &ctx->workers[i];
        arena_init_chunked(&w->own[0], &memory->files, MB(1), "worker files");
        arena_init_chunked(&w->own[1], &memory->strings, KB(256), "worker strings");
        arena_init_chunked(&w->own[2], &memory->scratch, KB(256), "worker scratch");
        arena_init_chunked(&w->own[3], &memory->scratch, KB(512), "worker stage");
        b32 shared = worker_count == 1;
        w->files = shared ? &memory->files : &w->own[0];
        w->strings = shared ? &memory->strings : &w->own[1];
        w->scratch = &w->own[2];
        w->stage = &w->own[3];
    }
    return 1;
}

struct ProjectJob {
    LoadContext* ctx;
    u32          project_index;
};

static void project_job(void* data, u32 worker) {
    ProjectJob* job = (ProjectJob*)data;
    project_load_staged(job->ctx, job->project_index, worker);
}

b32 solution_load(Memory* memory, String path, SolutionCapacity capacity, Solution* out) {
    u64 start = platform_ticks();
    u64 phase_start = start;
    LoadStats stats;
    memset(&stats, 0, sizeof(stats));
    if (!solution_init(out, &memory->model, capacity)) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    u64 now = platform_ticks();
    stats.phase_ticks[LOAD_PHASE_INIT] = now - phase_start;
    phase_start = now;

    out->path = platform_absolute_path(&memory->strings, &memory->scratch, path);
    out->dir = path_directory(out->path);
    out->name = path_stem(out->path);

    String raw = str_make("", 0);
    b32 folder = solution_path_is_folder(path) || solution_path_is_folder(out->path);
    b32 read = !folder && out->path.len && platform_read_file(&memory->files, &memory->scratch, out->path, &raw);
    if (!folder && !read) folder = out->path.len && platform_directory_exists(&memory->scratch, out->path);
    if (folder) {
        // The folder's path keeps one trailing separator; `dir` has none
        // (but a root keeps its own, as in C:\ or /).
        String dir = out->path;
        while (dir.len > 1 && char_is_sep(dir.data[dir.len - 1]) && !(dir.len == 3 && dir.data[1] == ':')) --dir.len;
        b32 exists = dir.len && platform_directory_exists(&memory->scratch, dir);
        if (exists) {
            out->dir = dir;
            out->path = char_is_sep(dir.data[dir.len - 1]) ? dir : str_concat(&memory->strings, dir, STR(PATH_SEP_STR));
            out->name = path_file_name(dir);
            if (out->name.len == 0) out->name = dir;
            exists = out->path.len != 0;
        }
        if (!exists) {
            solution_add_diagnostic(out, memory, STR("Unable to open the folder: "), out->path, STR(""));
            out->load_ms = platform_ticks_to_ms(platform_ticks() - start);
            out->stats = stats;
            return 0;
        }
        out->format = SOLUTION_FORMAT_FOLDER;
        now = platform_ticks();
        stats.phase_ticks[LOAD_PHASE_READ_SOLUTION] = now - phase_start;
        phase_start = now;
        // The folder's own project lists its files; the CMake targets come
        // after it.
        u32 index = solution_add_project(out, memory, out->name, STR(""), STR(""), STR(""), INVALID_INDEX);
        if (index != INVALID_INDEX) {
            Project* project = &out->projects[index];
            project->kind = PROJECT_KIND_FOLDER;
            project->abs_path = out->dir;
            project->dir = out->dir;
        }
        solution_parse_cmake(out, memory, out->dir);
    } else {
        if (!read) {
            solution_add_diagnostic(out, memory, STR("Unable to read solution file: "), out->path, STR(""));
            out->load_ms = platform_ticks_to_ms(platform_ticks() - start);
            out->stats = stats;
            return 0;
        }
        String text = text_decode_to_utf8(&memory->files, raw);
        stats.files_read = 1;
        stats.bytes_read = raw.len;
        now = platform_ticks();
        stats.phase_ticks[LOAD_PHASE_READ_SOLUTION] = now - phase_start;
        phase_start = now;

        b32 slnx = str_ends_with_nocase(out->path, STR(".slnx")) ||
                   (!str_ends_with_nocase(out->path, STR(".sln")) && looks_like_xml(text));
        if (slnx) {
            out->format = SOLUTION_FORMAT_SLNX;
            solution_parse_slnx(out, memory, text);
        } else {
            out->format = SOLUTION_FORMAT_SLN;
            solution_parse_sln(out, memory, text);
        }
    }
    now = platform_ticks();
    stats.phase_ticks[LOAD_PHASE_PARSE_SOLUTION] = now - phase_start;
    phase_start = now;

    // Projects: one coarse job each. Workers stage their results in chunked
    // arenas carved from the shared arenas; the model arrays are only
    // touched by the serial merge below.
    stats.projects = ARENA_PUSH_ARRAY(&memory->model, ProjectLoadStats, out->project_count ? out->project_count : 1);
    out->stats.projects = stats.projects;
    ArenaMark scratch_mark = arena_mark(&memory->scratch);
    LoadContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    u32 worker_count = jobs_worker_count();
    ProjectJob* project_jobs = 0;
    b32 ready = stats.projects && load_context_init(&ctx, out, memory, worker_count);
    if (ready) {
        ctx.start_ticks = start;
        out->stats.projects = stats.projects;
        project_jobs = ARENA_PUSH_ARRAY_NOZERO(&memory->scratch, ProjectJob, out->project_count ? out->project_count : 1);
        ready = project_jobs != 0;
    }
    if (ready) {
        jobs_reset_stats();
        JobCounter counter;
        counter.pending = 0;
        for (u32 i = 0; i < out->project_count; ++i) {
            project_jobs[i].ctx = &ctx;
            project_jobs[i].project_index = i;
            jobs_submit(JOB_COARSE, project_job, &project_jobs[i], &counter, 0);
        }
        jobs_wait(&counter, 0, 0);
        stats.scratch_peak = memory->scratch.used;
        now = platform_ticks();
        stats.phase_ticks[LOAD_PHASE_PROJECTS] = now - phase_start;
        phase_start = now;

        for (u32 i = 0; i < out->project_count; ++i) project_merge(out, i, &ctx.outputs[i]);
        stats.worker_count = worker_count;
        for (u32 w = 0; w < worker_count && w < ARRAY_COUNT(stats.workers); ++w) {
            JobWorkerStats* js = jobs_stats(w);
            if (!js) continue;
            stats.workers[w].busy_ticks = js->busy_ticks;
            stats.workers[w].fine_jobs = js->jobs[JOB_FINE];
            stats.workers[w].coarse_jobs = js->jobs[JOB_COARSE];
            stats.workers[w].inline_jobs = js->inline_jobs;
        }
        for (u32 i = 0; i < out->project_count; ++i) {
            ProjectLoadStats* ps = &stats.projects[i];
            stats.files_read += ps->files_read;
            stats.bytes_read += ps->bytes_read;
            stats.dirs_scanned += ps->dirs;
            stats.entries_scanned += ps->entries;
        }
    } else {
        out->truncated = 1;
    }
    arena_restore(scratch_mark);
    now = platform_ticks();
    stats.phase_ticks[LOAD_PHASE_MERGE] = now - phase_start;

    if (memory->files.overflowed || memory->strings.overflowed || memory->model.overflowed ||
        memory->scratch.overflowed) {
        out->truncated = 1;
    }
    if (out->truncated) {
        solution_add_diagnostic(out, memory, STR("The solution is too large for the configured memory budget; "),
                                STR("the explorer shows a partial view."), STR(""));
    }
    stats.total_ticks = platform_ticks() - start;
    out->stats = stats;
    out->load_ms = platform_ticks_to_ms(stats.total_ticks);
    return 1;
}
