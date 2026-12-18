// sln_dump.cpp - console tool that loads a solution and prints the Solution
// Explorer tree. Useful for diagnostics, benchmarking and CI.
//
// usage: jooballin_dump [--kinds] [--quiet] [--profile] [--repeat N] [--threads N]
//                       [--search-threads N] [--index] [--reindex] [--find-file TEXT]
//                       [--find-symbol TEXT] [--find-text TEXT] [--find-refs NAME]
//                       [--targets] [--config "NAME|PLATFORM"] <file.sln|file.slnx|folder>
//
//   --targets    print what the toolbar offers (configurations, platforms,
//                startup projects) and, for the chosen solution configuration
//                (--config, else the saved or default one), the configuration
//                every project builds in and what Build runs for the
//                startup project (its NMake command line, else the MSBuild
//                arguments; a folder's CMake target: the CMake arguments)
//   --profile    print where load time goes (phases, workers, slowest
//                projects), arena usage and whether the process asked the OS
//                for memory while loading
//   --repeat N   load N times (warm file cache) and report min/avg/max
//   --threads N  job worker threads (default: logical processors - 1; 0 runs
//                everything on the main thread)
//   --index      also build the file/symbol search index: N full scans
//                without a cache, then a cold build that writes the cache
//                and a warm build that reuses it
//   --reindex    like File > Rebuild Symbol Index: delete the cache and build
//                the index once from scratch (writing the cache), reporting
//                the time and the CPU used by this process and by the
//                Microsoft Defender antimalware service meanwhile
//   --find-file TEXT, --find-symbol TEXT
//                search the index (implies --index) and print the best
//                matches with the search time
//   --find-text TEXT
//                literal content search (implies --index), repeated N times;
//                reports first-result and completion latency
//   --find-refs NAME
//                Find All References of an identifier (implies --index),
//                repeated N times; reports the index scan time, the time to
//                the published result set and to the loaded previews
//   --search-threads N
//                startup index/content workers, independently of load workers
#include <stdio.h>
#include <stdlib.h>

#include "ide/build.h"
#include "base/jobs.h"
#include "base/memory.h"
#include "base/platform.h"
#include "code/search.h"
#include "solution/solution.h"
#include "solution/tree.h"
static const char* const kind_names[NODE_KIND_COUNT] = {
    "solution", "solution-folder", "solution-file", "project", "unavailable", "folder", "file",
    "group", "reference", "target", "property", "diagnostic",
};

static f64 ms(u64 ticks) {
    return platform_ticks_to_ms(ticks);
}

static void print_profile(Solution* sol, Memory* memory) {
    LoadStats* s = &sol->stats;
    static const char* const phase_names[LOAD_PHASE_COUNT] = {
        "init model", "read solution", "parse solution", "projects (parallel)", "merge",
    };
    fprintf(stderr, "load profile: %.2f ms total, %u workers\n", ms(s->total_ticks), s->worker_count);
    for (u32 i = 0; i < LOAD_PHASE_COUNT; ++i) {
        fprintf(stderr, "  phase %-20s %9.2f ms\n", phase_names[i], ms(s->phase_ticks[i]));
    }
    fprintf(stderr, "  read %llu files, %.2f MB; scanned %llu directories, %llu entries\n",
            (unsigned long long)s->files_read, (f64)s->bytes_read / (1024.0 * 1024.0),
            (unsigned long long)s->dirs_scanned, (unsigned long long)s->entries_scanned);

    f64 projects_ms = ms(s->phase_ticks[LOAD_PHASE_PROJECTS]);
    f64 busy_total = 0;
    for (u32 w = 0; w < s->worker_count && w < ARRAY_COUNT(s->workers); ++w) {
        LoadWorkerStats* ws = &s->workers[w];
        f64 busy = ms(ws->busy_ticks);
        busy_total += busy;
        fprintf(stderr, "  worker %2u busy %9.2f ms (%5.1f%%) fine %6u coarse %4u inline %u\n", w, busy,
                projects_ms > 0 ? 100.0 * busy / projects_ms : 0.0, ws->fine_jobs, ws->coarse_jobs, ws->inline_jobs);
    }
    if (s->worker_count > 1 && projects_ms > 0) {
        fprintf(stderr, "  parallel efficiency %.1f%% (job time / (workers * phase time))\n",
                100.0 * busy_total / (projects_ms * s->worker_count));
    }

    // The ten slowest projects (wall time of their job).
    if (s->projects && sol->project_count) {
        u32 top[10];
        u32 top_count = 0;
        for (u32 i = 0; i < sol->project_count; ++i) {
            u64 t = s->projects[i].end_ticks - s->projects[i].start_ticks;
            u32 at = top_count < ARRAY_COUNT(top) ? top_count++ : ARRAY_COUNT(top);
            while (at > 0) {
                ProjectLoadStats* prev = &s->projects[top[at - 1]];
                if (prev->end_ticks - prev->start_ticks >= t) break;
                if (at < ARRAY_COUNT(top)) top[at] = top[at - 1];
                --at;
            }
            if (at < ARRAY_COUNT(top)) top[at] = i;
        }
        u32 last = 0;
        for (u32 i = 1; i < sol->project_count; ++i) {
            if (s->projects[i].end_ticks > s->projects[last].end_ticks) last = i;
        }
        fprintf(stderr, "  slowest projects:        start     wall     read    parse     scan  filters  dirs    entries      KB  worker\n");
        for (u32 k = 0; k < top_count; ++k) {
            ProjectLoadStats* p = &s->projects[top[k]];
            String name = sol->projects[top[k]].name;
            fprintf(stderr, "    %-20.*s %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f %5u %10u %7llu  %u\n",
                    (int)(name.len > 20 ? 20 : name.len), name.data, ms(p->start_ticks),
                    ms(p->end_ticks - p->start_ticks), ms(p->read_ticks), ms(p->parse_ticks), ms(p->scan_ticks),
                    ms(p->filters_ticks), p->dirs, p->entries, (unsigned long long)(p->bytes_read / 1024), p->worker);
        }
        String name = sol->projects[last].name;
        fprintf(stderr, "  last project to finish: %.*s at %.2f ms\n", (int)name.len, name.data,
                ms(s->projects[last].end_ticks));
    }
    fprintf(stderr, "  global scratch at end of parallel phase: %.2f MB\n", (f64)s->scratch_peak / (1024.0 * 1024.0));
    (void)memory;
}

static f64 index_run(SearchIndex* index, Tree* tree, Solution* sol, String cache, SearchProgress* progress) {
    u64 start = platform_ticks();
    search_index_begin(index, tree, sol, cache);
    search_index_wait(index);
    f64 elapsed = ms(platform_ticks() - start);
    search_progress(index, progress);
    return elapsed;
}

// Rebuilds the index from scratch and reports where the CPU time went: a
// cold index that waits on antivirus scans shows little CPU for this process
// and a lot for the scanner.
static void reindex_run(SearchIndex* index, Tree* tree, Solution* sol, String cache, Memory* memory) {
    PlatformCpuUsage before, after;
    b32 cpu = platform_cpu_usage(&memory->scratch, &before);
    u64 start = platform_ticks();
    search_index_rebuild(index, tree, sol, cache);
    search_index_wait(index);
    f64 elapsed = ms(platform_ticks() - start);
    cpu = platform_cpu_usage(&memory->scratch, &after) && cpu;
    SearchProgress progress;
    search_progress(index, &progress);
    f64 mb = (f64)progress.bytes_parsed / (1024.0 * 1024.0);
    fprintf(stderr, "index: %u files, %u source files, %u parsed (%.2f MB), %u skipped, %u symbols, %u references%s\n",
            progress.files, progress.source_files, progress.files_parsed, mb, progress.files_skipped,
            progress.symbols, progress.references, progress.truncated ? " (TRUNCATED)" : "");
    fprintf(stderr, "  external dependencies: %u system headers included (of %u in the include folders)\n",
            progress.external_files, progress.system_headers);
    fprintf(stderr, "  rebuild + cache write, %u threads: %.2f ms (%.0f MB/s)\n", index->config.threads, elapsed,
            elapsed > 0 ? mb * 1000.0 / elapsed : 0.0);
    if (!cpu) {
        fprintf(stderr, "  CPU time: unavailable\n");
        return;
    }
    f64 wall_cpu = elapsed * (f64)platform_logical_processor_count();
    u64 own = after.process_ms - before.process_ms;
    fprintf(stderr, "  CPU time: this process %llu ms (%.0f%% of all logical processors)\n", (unsigned long long)own,
            wall_cpu > 0 ? (f64)own * 100.0 / wall_cpu : 0.0);
    if (after.antimalware_running) {
        u64 scanner = after.antimalware_ms - before.antimalware_ms;
        fprintf(stderr, "  CPU time: Microsoft Defender (MsMpEng.exe) %llu ms (%.0f%%)%s\n", (unsigned long long)scanner,
                wall_cpu > 0 ? (f64)scanner * 100.0 / wall_cpu : 0.0,
                scanner > own ? "  <-- antivirus scanning outweighs indexing" : "");
    }
}

// Uncached full scans (repeated), then a cold build that writes the cache and
// a warm build that reuses it.
static void index_benchmark(SearchIndex* index, Tree* tree, Solution* sol, String cache_path, u32 repeat,
                            PlatformMemoryCounters* index_first) {
    SearchProgress progress;
    // The cold build below must not find a cache (cache_path is NUL terminated).
    if (cache_path.len) remove(cache_path.data);
    f64 scan_min = index_run(index, tree, sol, str_make("", 0), &progress);
    f64 scan_sum = scan_min, scan_max = scan_min;
    platform_memory_counters(index_first);
    for (u32 r = 1; r < repeat; ++r) {
        f64 t = index_run(index, tree, sol, str_make("", 0), &progress);
        if (t < scan_min) scan_min = t;
        if (t > scan_max) scan_max = t;
        scan_sum += t;
    }
    f64 mb = (f64)progress.bytes_parsed / (1024.0 * 1024.0);
    fprintf(stderr, "index: %u files, %u source files, %u parsed (%.2f MB), %u skipped, %u symbols, %u references%s\n",
            progress.files, progress.source_files, progress.files_parsed, mb, progress.files_skipped,
            progress.symbols, progress.references, progress.truncated ? " (TRUNCATED)" : "");
    fprintf(stderr, "  external dependencies: %u system headers included (of %u in the include folders)\n",
            progress.external_files, progress.system_headers);
    fprintf(stderr, "  full scan, %u threads, %u runs: min %.2f avg %.2f max %.2f ms (%.0f MB/s)\n", index->config.threads,
            repeat, scan_min, scan_sum / repeat, scan_max, scan_min > 0 ? mb * 1000.0 / scan_min : 0.0);
    if (cache_path.len) {
        f64 cold = index_run(index, tree, sol, cache_path, &progress);
        fprintf(stderr, "  cold build + cache write: %.2f ms (%u parsed)\n", cold, progress.files_parsed);
        f64 warm = index_run(index, tree, sol, cache_path, &progress);
        fprintf(stderr, "  warm build from cache:    %.2f ms (%u reused, %u parsed)\n", warm, progress.files_reused,
                progress.files_parsed);
    }
}

static void find(SearchIndex* index, SearchMode mode, const char* text, b32 print) {
    static SearchResult results[SEARCH_MAX_RESULTS];
    PlatformMemoryCounters before = {}, after = {};
    if (print && mode == SEARCH_FIND_ALL) platform_memory_counters(&before);
    u64 start = platform_ticks();
    if (mode == SEARCH_FIND_ALL) search_find_query(index, mode, INVALID_INDEX, str_cstr(text));
    else search_query(index, mode, str_cstr(text));
    u32 count = 0;
    f64 first_result = -1;
    for (;;) {
        u32 version = 0;
        b32 searching = 1;
        count = search_results(index, results, SEARCH_MAX_RESULTS, &version, &searching);
        if (count && first_result < 0) first_result = ms(platform_ticks() - start);
        if (!searching) break;
        platform_sleep_ms(1);
    }
    f64 elapsed = ms(platform_ticks() - start);
    if (!print) return;
    if (mode == SEARCH_FIND_ALL) platform_memory_counters(&after);
    fprintf(stderr, "%s '%s': %u results in %.3f ms (first result %.3f ms)\n",
            mode == SEARCH_FILES ? "file" : mode == SEARCH_FIND_ALL ? "text" : "symbol",
            text, count, elapsed, first_result);
    if (mode == SEARCH_FIND_ALL) {
        u32 participants = 0, scanned = 0;
        for (u32 i = 0; i < index->find_thread_count; ++i) {
            participants += index->find_workers[i].files_scanned != 0;
            scanned += index->find_workers[i].files_scanned;
        }
        fprintf(stderr, "  content workers %u/%u, %u files; OS memory delta private %+lld, heap %+lld bytes\n",
                participants, index->find_thread_count, scanned,
                (long long)after.private_bytes - (long long)before.private_bytes,
                (long long)after.heap_bytes - (long long)before.heap_bytes);
    }
    for (u32 i = 0; i < count && i < 20; ++i) {
        u32 item = results[i].item;
        if (mode == SEARCH_FILES) {
            String path = search_file_path(index, item);
            printf("  %8d  %.*s\n", results[i].score, (int)path.len, path.data);
        } else if (mode == SEARCH_FIND_ALL) {
            String file = search_file_path(index, item);
            printf("  %.*s:%u:%u  %s\n", (int)file.len, file.data, results[i].line,
                   results[i].column, results[i].preview);
        } else {
            String name = search_symbol_name(index, item);
            String file = search_file_path(index, index->symbol_file[item]);
            printf("  %8d  %-10s %.*s  %.*s:%u\n", results[i].score, symbol_kind_name(index->symbol_kind[item]),
                   (int)name.len, name.data, (int)file.len, file.data, index->symbol_line[item]);
        }
    }
}

static u64 g_reference_keys[SEARCH_MAX_REFERENCES];

static void find_refs(SearchIndex* index, const char* name, b32 print) {
    u64 start = platform_ticks();
    search_references_query(index, str_cstr(name));
    f64 published = -1;
    u32 count = 0;
    SearchReferenceInfo info;
    for (;;) {
        u32 version = 0;
        b32 searching = 1;
        count = search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, &version, &searching, &info);
        if (info.generation && published < 0) published = ms(platform_ticks() - start);
        if (!searching) break;
        platform_yield();
    }
    f64 elapsed = ms(platform_ticks() - start);
    if (!print) return;
    SearchProgress progress;
    search_progress(index, &progress);
    fprintf(stderr, "references '%s': %u found in %u files (%u kept) of %u indexed; scan %.3f ms, results %.3f ms, "
                    "previews %.3f ms\n",
            name, info.total, info.files, count, progress.references, info.scan_ms, published, elapsed);
    for (u32 i = 0; i < count && i < 20; ++i) {
        char preview[SEARCH_REFERENCE_PREVIEW];
        search_reference_preview(index, info.generation, i, preview, sizeof(preview));
        String file = search_file_path(index, search_reference_file(g_reference_keys[i]));
        printf("  %.*s:%u:%u  %s\n", (int)file.len, file.data, search_reference_line(g_reference_keys[i]),
               search_reference_column(g_reference_keys[i]) + 1, preview);
    }
}

// The toolbar's view of a solution.
static void print_targets(Solution* sol, Memory* memory, const char* config_text) {
    BuildSelection selection;
    build_selection_load(sol, &memory->scratch, &selection);
    if (config_text) {
        String text = str_cstr(config_text);
        u32 bar = str_find_char(text, '|', 0);
        String configuration = bar == INVALID_INDEX ? text : str_prefix(text, bar);
        String platform = bar == INVALID_INDEX ? str_make("", 0) : str_skip(text, bar + 1);
        u32 config = bar == INVALID_INDEX ? build_pick_configuration(sol, INVALID_INDEX, configuration)
                                          : build_find_config(sol, configuration, platform);
        if (config == INVALID_INDEX) {
            printf("No solution configuration '%s'\n", config_text);
            return;
        }
        selection.config = config;
    }
    ArenaMark mark = arena_mark(&memory->scratch);
    u32 capacity = sol->config_count + sol->project_count + 1;
    u32* list = ARENA_PUSH_ARRAY_NOZERO(&memory->scratch, u32, capacity);
    if (!list) return;
    u32 count = build_configuration_names(sol, list, capacity);
    printf("Configurations (%u):", count);
    for (u32 i = 0; i < count; ++i) printf("%s %.*s", i ? "," : "", (int)sol->configs[list[i]].configuration.len,
                                           sol->configs[list[i]].configuration.data);
    count = build_platform_names(sol, list, capacity);
    printf("\nPlatforms (%u):", count);
    for (u32 i = 0; i < count; ++i) printf("%s %.*s", i ? "," : "", (int)sol->configs[list[i]].platform.len,
                                           sol->configs[list[i]].platform.data);
    printf("\n");
    if (selection.config == INVALID_INDEX) {
        printf("The solution has no configurations.\n");
        arena_restore(mark);
        return;
    }
    const SolutionConfig* sc = &sol->configs[selection.config];
    count = build_projects(sol, list, capacity);
    printf("Startup projects (%u), building %.*s|%.*s:\n", count, (int)sc->configuration.len, sc->configuration.data,
           (int)sc->platform.len, sc->platform.data);
    for (u32 i = 0; i < count; ++i) {
        const Project* p = &sol->projects[list[i]];
        BuildProjectConfig pc;
        build_project_config(sol, list[i], selection.config, &pc);
        printf("  %c %.*s -> %.*s|%.*s%s%s\n", list[i] == selection.project ? '*' : ' ', (int)p->name.len, p->name.data,
               (int)pc.configuration.len, pc.configuration.data, (int)pc.platform.len, pc.platform.data,
               pc.build ? "" : " (not built in this configuration)",
               pc.known ? "" : " (not declared by the project)");
    }
    BuildRequest* request = ARENA_PUSH_STRUCT(&memory->scratch, BuildRequest);
    char* line = (char*)arena_push(&memory->scratch, BUILD_COMMAND_CAPACITY, 1);
    u32 length = 0;
    BuildEvaluation* evaluation = ARENA_PUSH_STRUCT(&memory->scratch, BuildEvaluation);
    b32 ready = request && line && evaluation &&
                build_request_init(request, sol, selection.project, selection.config, BUILD_ACTION_BUILD);
    BuildNmake nmake;
    memset(&nmake, 0, sizeof(nmake));
    if (ready && request->kind == PROJECT_KIND_CPP && build_evaluate(evaluation, &memory->files, &memory->scratch, request)) {
        build_nmake_commands(evaluation, BUILD_ACTION_BUILD, &nmake);
    }
    if (ready && request->kind == PROJECT_KIND_CMAKE) {
        if (build_cmake_arguments(request, BUILD_CMAKE_CONFIGURE, 0, line, &length, BUILD_COMMAND_CAPACITY)) {
            printf("CMake configure arguments for %s:\n  %s\n", request->project_name, line);
        }
        length = 0;
        if (build_cmake_arguments(request, BUILD_CMAKE_BUILD, 0, line, &length, BUILD_COMMAND_CAPACITY)) {
            printf("CMake build arguments for %s:\n  %s\n", request->project_name, line);
        }
    } else if (nmake.makefile && nmake.unresolved.len == 0) {
        printf("NMake command line for %s (%.*s):\n  %.*s\n", request->project_name, (int)nmake.names[0].len,
               nmake.names[0].data, (int)nmake.commands[0].len, nmake.commands[0].data);
    } else {
        if (nmake.makefile) {
            printf("%.*s of %s refers to %.*s, which only MSBuild can evaluate.\n", (int)nmake.unresolved_in.len,
                   nmake.unresolved_in.data, request->project_name, (int)nmake.unresolved.len, nmake.unresolved.data);
        }
        if (ready && build_msbuild_arguments(request, 0, line, &length, BUILD_COMMAND_CAPACITY)) {
            printf("MSBuild arguments for %s:\n  %s\n", request->project_name, line);
        }
    }
    arena_restore(mark);
}

int main(int argc, char** argv) {
    b32 show_kinds = 0;
    b32 quiet = 0;
    b32 profile = 0;
    u32 repeat = 1;
    u32 threads = platform_logical_processor_count() - 1;
    const char* path = 0;
    b32 index_wanted = 0;
    b32 reindex = 0;
    const char* find_file = 0;
    const char* find_symbol = 0;
    const char* find_text = 0;
    const char* find_references = 0;
    u32 search_threads = 0;
    b32 targets = 0;
    const char* config_text = 0;
    for (int i = 1; i < argc; ++i) {
        String arg = str_cstr(argv[i]);
        if (arg == STR("--kinds")) show_kinds = 1;
        else if (arg == STR("--quiet")) quiet = 1;
        else if (arg == STR("--profile")) profile = 1;
        else if (arg == STR("--repeat") && i + 1 < argc) repeat = (u32)atoi(argv[++i]);
        else if (arg == STR("--threads") && i + 1 < argc) threads = (u32)atoi(argv[++i]);
        else if (arg == STR("--search-threads") && i + 1 < argc) search_threads = (u32)atoi(argv[++i]);
        else if (arg == STR("--index")) index_wanted = 1;
        else if (arg == STR("--reindex")) reindex = 1, index_wanted = 1;
        else if (arg == STR("--find-file") && i + 1 < argc) find_file = argv[++i], index_wanted = 1;
        else if (arg == STR("--find-symbol") && i + 1 < argc) find_symbol = argv[++i], index_wanted = 1;
        else if (arg == STR("--find-text") && i + 1 < argc) find_text = argv[++i], index_wanted = 1;
        else if (arg == STR("--find-refs") && i + 1 < argc) find_references = argv[++i], index_wanted = 1;
        else if (arg == STR("--targets")) targets = 1;
        else if (arg == STR("--config") && i + 1 < argc) config_text = argv[++i], targets = 1;
        else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "usage: jooballin_dump [--kinds] [--quiet] [--profile] [--repeat N] [--threads N]\n"
                        "                      [--search-threads N] [--index] [--reindex] [--find-file TEXT]\n"
                        "                      [--find-symbol TEXT]"
                        "                      [--find-text TEXT] [--find-refs NAME] [--targets]\n"
                        "                      [--config \"NAME|PLATFORM\"] <file.sln|file.slnx>\n");
        return 2;
    }
    if (repeat == 0) repeat = 1;

    Memory memory;
    if (!memory_init(&memory, memory_default_budget())) {
        fprintf(stderr, "error: unable to allocate memory\n");
        return 1;
    }
    jobs_init(&memory.permanent, threads);

    // Everything the OS hands out from here on would be a bug: loading must
    // only use the block allocated by memory_init.
    PlatformMemoryCounters before, first, after;
    platform_memory_counters(&before);
    first = before;
    Solution sol;
    Tree tree;
    memset(&sol, 0, sizeof(sol));
    memset(&tree, 0, sizeof(tree));
    f64 load_min = 0, load_max = 0, load_sum = 0, tree_min = 0, tree_max = 0, tree_sum = 0;
    for (u32 r = 0; r < repeat; ++r) {
        memory_reset_solution(&memory);
        if (!solution_load(&memory, str_cstr(path), solution_default_capacity(), &sol)) {
            fprintf(stderr, "error: unable to load '%s'\n", path);
            return 1;
        }
        u64 start = platform_ticks();
        if (!tree_build(&tree, &sol, &memory)) {
            fprintf(stderr, "error: unable to build tree\n");
            return 1;
        }
        f64 tree_ms = platform_ticks_to_ms(platform_ticks() - start);
        if (r == 0 || sol.load_ms < load_min) load_min = sol.load_ms;
        if (r == 0 || sol.load_ms > load_max) load_max = sol.load_ms;
        if (r == 0 || tree_ms < tree_min) tree_min = tree_ms;
        if (r == 0 || tree_ms > tree_max) tree_max = tree_ms;
        load_sum += sol.load_ms;
        tree_sum += tree_ms;
        if (r == 0) platform_memory_counters(&first);
    }
    platform_memory_counters(&after);

    if (!quiet && tree.count) {
        // Iterative depth-first walk with an explicit stack.
        u32* stack = ARENA_PUSH_ARRAY_NOZERO(&memory.scratch, u32, tree.count);
        u32* depth = ARENA_PUSH_ARRAY_NOZERO(&memory.scratch, u32, tree.count);
        u32 top = 0;
        if (stack && depth) {
            stack[top] = 0;
            depth[top] = 0;
            ++top;
        }
        while (top) {
            --top;
            u32 node = stack[top];
            u32 d = depth[top];
            TreeNode* n = &tree.nodes[node];
            for (u32 i = 0; i < d; ++i) fputs("  ", stdout);
            if (show_kinds) printf("[%s] ", kind_names[n->kind]);
            printf("%.*s\n", (int)n->label.len, n->label.data);
            // Push children in reverse so they print in order.
            u32 count = 0;
            for (u32 c = n->first_child; c != INVALID_INDEX; c = tree.nodes[c].next_sibling) ++count;
            u32 base = top;
            top += count;
            u32 k = 0;
            for (u32 c = n->first_child; c != INVALID_INDEX; c = tree.nodes[c].next_sibling, ++k) {
                stack[base + count - 1 - k] = c;
                depth[base + count - 1 - k] = d + 1;
            }
        }
    }

    if (repeat == 1) {
        fprintf(stderr, "%u projects, %u files, %u nodes; load %.2f ms, tree %.2f ms\n", sol.project_count,
                tree.file_count, tree.count, sol.load_ms, tree_min);
    } else {
        fprintf(stderr, "%u projects, %u files, %u nodes; %u runs: load min %.2f avg %.2f max %.2f ms, tree min %.2f avg %.2f max %.2f ms\n",
                sol.project_count, tree.file_count, tree.count, repeat, load_min, load_sum / repeat, load_max, tree_min,
                tree_sum / repeat, tree_max);
    }
    if (profile) print_profile(&sol, &memory);
    if (targets) print_targets(&sol, &memory, config_text);
    if (index_wanted) {
        SearchIndex index;
        SearchConfig config = search_default_config(platform_logical_processor_count());
        if (search_threads) config.threads = MIN(search_threads, (u32)SEARCH_MAX_THREADS);
        if (!search_init(&index, &memory.search, config)) {
            fprintf(stderr, "error: unable to start the search index\n");
            return 1;
        }
        char cache[4096];
        String dir = path_directory(sol.path);
        String name = path_file_name(sol.path);
        int written = snprintf(cache, sizeof(cache), "%.*s%c.jooballin%c%.*s.index", (int)dir.len, dir.data, PATH_SEP,
                               PATH_SEP, (int)name.len, name.data);
        String cache_path = written > 0 && written < (int)sizeof(cache) ? str_make(cache, (u32)written) : str_make("", 0);
        PlatformMemoryCounters index_first, index_after;
        if (reindex) {
            reindex_run(&index, &tree, &sol, cache_path, &memory);
            platform_memory_counters(&index_first);
        } else {
            index_benchmark(&index, &tree, &sol, cache_path, repeat, &index_first);
        }
        // Search first without printing: console output is allowed to allocate.
        if (find_file) find(&index, SEARCH_FILES, find_file, 0);
        if (find_symbol) find(&index, SEARCH_SYMBOLS, find_symbol, 0);
        if (find_text) find(&index, SEARCH_FIND_ALL, find_text, 0);
        if (find_references) find_refs(&index, find_references, 0);
        platform_memory_counters(&index_after);
        if (find_file) find(&index, SEARCH_FILES, find_file, 1);
        if (find_symbol) find(&index, SEARCH_SYMBOLS, find_symbol, 1);
        if (find_text) {
            for (u32 r = 0; r < repeat; ++r) find(&index, SEARCH_FIND_ALL, find_text, 1);
        }
        if (find_references) {
            for (u32 r = 0; r < repeat; ++r) find_refs(&index, find_references, 1);
        }
        if (profile && repeat > 1) {
            long long private_delta = (long long)index_after.private_bytes - (long long)index_first.private_bytes;
            long long heap_delta = (long long)index_after.heap_bytes - (long long)index_first.heap_bytes;
            fprintf(stderr, "  OS memory later index runs: private bytes %+lld, process heap %+lld bytes%s\n",
                    private_delta, heap_delta,
                    (private_delta > 0 || heap_delta > 0) ? "  <-- indexing allocated outside the arenas" : "");
        }
    }
    Arena* arenas[] = { &memory.permanent, &memory.files, &memory.strings, &memory.model, &memory.tree, &memory.scratch,
                        &memory.search };
    for (u32 i = 0; i < ARRAY_COUNT(arenas); ++i) {
        fprintf(stderr, "  arena %-9s %10llu / %10llu bytes (peak %llu)\n", arenas[i]->name, (unsigned long long)arenas[i]->used,
                (unsigned long long)arenas[i]->capacity, (unsigned long long)arenas[i]->high_water);
    }
    if (profile) {
        // The first load also pays one-time OS costs on fresh worker threads
        // (stack pages, per-thread file system state), so later loads are the
        // ones that must not grow.
        long long private_delta = (long long)first.private_bytes - (long long)before.private_bytes;
        long long heap_delta = (long long)first.heap_bytes - (long long)before.heap_bytes;
        fprintf(stderr, "  OS memory first load: private bytes %+lld, process heap %+lld bytes\n", private_delta, heap_delta);
        if (repeat > 1) {
            private_delta = (long long)after.private_bytes - (long long)first.private_bytes;
            heap_delta = (long long)after.heap_bytes - (long long)first.heap_bytes;
            fprintf(stderr, "  OS memory later loads: private bytes %+lld, process heap %+lld bytes%s\n", private_delta,
                    heap_delta, (private_delta > 0 || heap_delta > 0) ? "  <-- loading allocated outside the arenas" : "");
        }
    }
    return 0;
}