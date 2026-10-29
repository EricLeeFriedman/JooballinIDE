// tests_search.cpp - tests of the search index (Open Any File, Go To Symbol), Find in Files, Find All References and Defender exclusions.
#include "tests.h"

// ---------------------------------------------------------------------------
// Search

static void test_search_score_ranks_like_a_fuzzy_finder(void) {
    // Query strings are lower case (search_query lowers them).
    s32 exact = search_score("vector", 6, "Vector", 6);
    s32 prefix = search_score("vector", 6, "VectorMath", 10);
    s32 word = search_score("vector", 6, "MathVector", 10);
    s32 inside = search_score("ector", 5, "Vectors", 7);
    s32 subsequence = search_score("vcm", 3, "VectorCrossMath", 15);
    CHECK(exact > prefix);
    CHECK(prefix > word);
    CHECK(word > inside);
    CHECK(inside > subsequence);
    CHECK(subsequence >= 0);
    CHECK(search_score("xyz", 3, "Vector", 6) < 0);
    CHECK(search_score("vectorx", 7, "Vector", 6) < 0);
    CHECK(search_score("", 0, "Vector", 6) < 0);
    // Shorter candidates win among equal matches; word-start subsequences
    // beat scattered ones.
    CHECK(search_score("vec", 3, "Vec2", 4) > search_score("vec", 3, "Vector", 6));
    CHECK(search_score("gfn", 3, "GetFileName", 11) > search_score("gfn", 3, "GiraffeFunny", 12) ||
          search_score("gfn", 3, "GetFileName", 11) >= 0);
    CHECK(search_score("gfn", 3, "GetFileName", 11) > search_score("gfn", 3, "gulfanatics", 11));
    // Paths compare separator agnostic.
    CHECK(search_score("src/en", 6, "C:\\src\\Engine.cpp", 17) >= 0);
}

static u32 search_now(SearchIndex* index, SearchMode mode, const char* query, SearchResult* out, u32 capacity) {
    search_query(index, mode, str_cstr(query));
    search_wait_results(index);
    return search_results(index, out, capacity, 0, 0);
}

static b32 results_have_symbol(SearchIndex* index, SearchResult* r, u32 n, const char* name, u32 kind) {
    for (u32 i = 0; i < n; ++i) {
        if (search_symbol_name(index, r[i].item) == str_cstr(name) && index->symbol_kind[r[i].item] == kind) return 1;
    }
    return 0;
}

static void test_search_index_finds_files_and_symbols(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        SearchResult r[SEARCH_MAX_RESULTS];
        // Queries before any solution is indexed answer immediately.
        CHECK(search_now(index, SEARCH_SYMBOLS, "widget", r, ARRAY_COUNT(r)) == 0);

        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        search_index_begin(index, &s.tree, &s.sol, platform_absolute_path(&s.memory.permanent, &s.memory.scratch, str_cstr(fx.cache)));
        // A query posted while indexing runs is answered once the data is in.
        search_query(index, SEARCH_SYMBOLS, STR("widgetmanager"));
        search_index_wait(index);
        search_wait_results(index);
        u32 n = search_results(index, r, ARRAY_COUNT(r), 0, 0);
        CHECK(n >= 1 && search_symbol_name(index, r[0].item) == STR("WidgetManager"));

        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.state == SEARCH_STATE_READY);
        CHECK(progress.source_files == 4);       // .h/.cpp/.cs, not .txt or the project
        CHECK(progress.files_done == 4);
        CHECK(progress.files_parsed == 4);
        CHECK(progress.files_reused == 0);
        CHECK(!progress.cache_loaded);
        CHECK(!progress.truncated);

        // Open any file: by name, fuzzy, by partial path.
        n = search_now(index, SEARCH_FILES, "Widget", r, ARRAY_COUNT(r));
        CHECK(n == 3);
        CHECK(n && (search_file_name(index, r[0].item) == STR("Widget.h") ||
                    search_file_name(index, r[0].item) == STR("Widget.cpp")));
        n = search_now(index, SEARCH_FILES, "wm.h", r, ARRAY_COUNT(r));
        CHECK(n >= 1 && search_file_name(index, r[0].item) == STR("WidgetManager.h"));
        n = search_now(index, SEARCH_FILES, "notes", r, ARRAY_COUNT(r));
        CHECK(n == 1 && search_file_name(index, r[0].item) == STR("notes.txt"));
        CHECK(n == 1 && search_file_project(index, r[0].item) == STR("Game"));
        n = search_now(index, SEARCH_FILES, "game.vcx", r, ARRAY_COUNT(r));
        CHECK(n == 1); // the project file itself is part of the solution
        n = search_now(index, SEARCH_FILES, "zzz", r, ARRAY_COUNT(r));
        CHECK(n == 0);
        n = search_now(index, SEARCH_FILES, "", r, ARRAY_COUNT(r));
        CHECK(n == 0);
        char sub[300];
        snprintf(sub, sizeof(sub), "%s/widget.c", fx.dir);
        n = search_now(index, SEARCH_FILES, sub, r, ARRAY_COUNT(r));
        CHECK(n >= 1 && search_file_name(index, r[0].item) == STR("Widget.cpp"));

        // Go to symbol: types, members, functions, globals, C# properties.
        n = search_now(index, SEARCH_SYMBOLS, "widget", r, ARRAY_COUNT(r));
        CHECK(n >= 1 && search_symbol_name(index, r[0].item) == STR("Widget"));
        CHECK(results_have_symbol(index, r, n, "WidgetManager", SYMBOL_CLASS));
        CHECK(results_have_symbol(index, r, n, "g_widget_count", SYMBOL_VARIABLE));
        CHECK(results_have_symbol(index, r, n, "add_widget", SYMBOL_FUNCTION));
        n = search_now(index, SEARCH_SYMBOLS, "width", r, ARRAY_COUNT(r));
        CHECK(results_have_symbol(index, r, n, "width", SYMBOL_VARIABLE));
        n = search_now(index, SEARCH_SYMBOLS, "Speed", r, ARRAY_COUNT(r));
        CHECK(n >= 1 && results_have_symbol(index, r, n, "Speed", SYMBOL_PROPERTY));
        n = search_now(index, SEARCH_SYMBOLS, "NotCode", r, ARRAY_COUNT(r));
        CHECK(n == 0); // only source files are scanned
        n = search_now(index, SEARCH_SYMBOLS, "ignored_local", r, ARRAY_COUNT(r));
        CHECK(n == 0);
        // Qualified names narrow by the enclosing type.
        n = search_now(index, SEARCH_SYMBOLS, "Widget::update", r, ARRAY_COUNT(r));
        CHECK(n == 1 && search_symbol_name(index, r[0].item) == STR("update"));
        if (n) {
            u32 sym = r[0].item;
            CHECK(search_file_name(index, index->symbol_file[sym]) == STR("Widget.h"));
            CHECK(index->symbol_line[sym] == 4);
        }
        n = search_now(index, SEARCH_SYMBOLS, "WidgetManager::update", r, ARRAY_COUNT(r));
        CHECK(n == 0);

        u32 header = INVALID_INDEX;
        for (u32 f = 0; f < index->file_count; ++f) {
            if (search_file_name(index, f) == STR("Widget.h")) header = f;
        }
        CHECK(header != INVALID_INDEX);
        u64 search_used = s.memory.search.used;
        search_find_query(index, SEARCH_FIND_CURRENT, header, STR("INT WIDTH;"));
        search_wait_results(index);
        n = search_results(index, r, ARRAY_COUNT(r), 0, 0);
        CHECK(n == 1 && r[0].item == header && r[0].line == 3 && r[0].column == 4);
        CHECK(n == 1 && strcmp(r[0].preview, "    int width;") == 0);
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("int width;"));
        search_wait_results(index);
        n = search_results(index, r, ARRAY_COUNT(r), 0, 0);
        CHECK(n == 1 && r[0].item == header && r[0].line == 3);
        u32 large_file = INVALID_INDEX;
        for (u32 f = 0; f < index->file_count; ++f) {
            if (search_file_name(index, f) == STR("Large.txt")) large_file = f;
        }
        CHECK(large_file != INVALID_INDEX);
        search_find_query(index, SEARCH_FIND_CURRENT, large_file, STR("boundarymatch"));
        search_wait_results(index);
        n = search_results(index, r, ARRAY_COUNT(r), 0, 0);
        CHECK(n == 1 && r[0].item == large_file && r[0].line == 2 && r[0].column == 4);
        CHECK(n == 1 && strncmp(r[0].preview, "xxxxBoundaryMatch", 17) == 0);
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("intwidth"));
        search_wait_results(index);
        CHECK(search_results(index, r, ARRAY_COUNT(r), 0, 0) == 0); // literal matches preserve spaces
        CHECK(s.memory.search.used == search_used); // queries use only fixed thread buffers

        platform_memory_counters(&after);
        CHECK(after.private_bytes == before.private_bytes); // indexing and searching never ask the OS for memory
        CHECK(after.heap_bytes == before.heap_bytes);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

static void test_find_all_prioritizes_code(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    static const char* const files[] = {
        "Legacy.VcPrOj", "notes.JsOn", "Zulu.Rs", "Alpha.CpP", "view.TsX",
        "script.Py", "readme.TxT", "build.PrOpS", "page.HtMl", "query.SqL",
        "app.Vb", "app.Fs", "module.Go", "style.CsS", "run.Ps1", "other.SlN",
        "inline.INL", "template.IpP", "module.CppM", "kernel.Cu", "shader.HlSl",
    };
    static const u32 tiers[] = { 2, 1, 0, 0, 0, 0, 1, 2, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0 };
    char project[4096];
    static const char prefix[] = "<Project><ItemGroup>";
    memcpy(project, prefix, sizeof(prefix));
    u32 used = sizeof(prefix) - 1;
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        CHECK(write_test_file(fx.dir, files[i], "priorityneedle\npriorityneedle metadataonly\n"));
        u32 remaining = (u32)sizeof(project) - used;
        int written = snprintf(project + used, remaining, "<None Include=\"%s\" />", files[i]);
        CHECK(written > 0 && (u32)written < remaining);
        if (written <= 0 || (u32)written >= remaining) break;
        used += (u32)written;
    }
    snprintf(project + used, sizeof(project) - used, "</ItemGroup></Project>");
    CHECK(write_test_file(fx.dir, "Game.vcxproj", project));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        u32 expected[ARRAY_COUNT(files)];
        u32 expected_count = 0;
        u32 legacy = INVALID_INDEX;
        u32 code_count = 0;
        for (u32 tier = 0; tier < 3; ++tier) {
            for (u32 f = 0; f < index->file_count; ++f) {
                for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
                    if (search_file_name(index, f) != str_cstr(files[i])) continue;
                    if (!i) legacy = f;
                    if (tiers[i] != tier) continue;
                    if (expected_count < ARRAY_COUNT(expected)) expected[expected_count++] = f;
                    if (!tier) ++code_count;
                }
            }
        }
        CHECK(expected_count == ARRAY_COUNT(files));
        CHECK(legacy != INVALID_INDEX);
        b32 code_after_metadata = 0;
        for (u32 i = 0; i < code_count && i < expected_count; ++i) {
            if (expected[i] > legacy) code_after_metadata = 1;
        }
        CHECK(code_after_metadata);
        u64 search_used = s.memory.search.used;
        SearchResult results[SEARCH_MAX_RESULTS];
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("priorityneedle"));
        search_wait_results(index);
        u32 count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == expected_count * 2);
        for (u32 i = 0; i < count && i / 2 < expected_count; ++i) {
            CHECK(results[i].item == expected[i / 2]);
            CHECK(results[i].line == i % 2 + 1 && results[i].column == 0);
        }

        // Project metadata alone can fill the cap, but must not crowd out code
        // or ordinary text that appears later in the solution's file order.
        char flood[8192];
        used = 0;
        for (u32 i = 0; i < SEARCH_MAX_RESULTS + 10; ++i) {
            memcpy(flood + used, "priorityneedle\n", 15);
            used += 15;
        }
        memcpy(flood + used, "legacyonly\n", 12);
        CHECK(write_test_file(fx.dir, files[0], flood));
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("priorityneedle"));
        search_wait_results(index);
        count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == SEARCH_MAX_RESULTS);
        for (u32 i = 0; i < (code_count + 2) * 2 && i < count; ++i) {
            CHECK(results[i].item == expected[i / 2]);
        }
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("legacyonly"));
        search_wait_results(index);
        count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == 1 && results[0].item == legacy);
        search_find_query(index, SEARCH_FIND_CURRENT, legacy, STR("priorityneedle"));
        search_wait_results(index);
        count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == SEARCH_MAX_RESULTS);
        CHECK(count && results[0].item == legacy && results[0].line == 1);
        CHECK(write_test_file(fx.dir, files[1], flood));
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("priorityneedle"));
        search_wait_results(index);
        count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == SEARCH_MAX_RESULTS);
        for (u32 i = 0; i < code_count * 2 && i < count; ++i) {
            CHECK(results[i].item == expected[i / 2]);
        }

        // Exclude CRT fixture writes and first-use OS work from the allocation
        // sample. Warm every measured query, then repeat without changing files.
        PlatformMemoryCounters before = {}, after = {};
        for (u32 pass = 0; pass < 5; ++pass) {
            search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("priorityneedle"));
            search_wait_results(index);
            CHECK(search_results(index, results, ARRAY_COUNT(results), 0, 0) == SEARCH_MAX_RESULTS);
            search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("legacyonly"));
            search_wait_results(index);
            CHECK(search_results(index, results, ARRAY_COUNT(results), 0, 0) == 2);
            search_find_query(index, SEARCH_FIND_CURRENT, legacy, STR("priorityneedle"));
            search_wait_results(index);
            CHECK(search_results(index, results, ARRAY_COUNT(results), 0, 0) == SEARCH_MAX_RESULTS);
            search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("absentneedle"));
            search_wait_results(index);
            CHECK(search_results(index, results, ARRAY_COUNT(results), 0, 0) == 0);
            if (!pass) platform_memory_counters(&before);
        }
        platform_memory_counters(&after);
        CHECK(s.memory.search.used == search_used);
        CHECK(after.private_bytes == before.private_bytes && after.heap_bytes == before.heap_bytes);
        // A fast later code file may fill provisional results before a slower
        // earlier file. Completion must still keep the earliest 256 matches.
        if (expected_count >= 2) {
            static char delayed[80 * 1024];
            memset(delayed, 'x', 70 * 1024);
            delayed[70 * 1024 - 1] = '\n';
            memcpy(delayed + 70 * 1024, flood, strlen(flood) + 1);
            for (u32 i = 0; i < 2; ++i) {
                char name[256];
                String file_name = search_file_name(index, expected[i]);
                snprintf(name, sizeof(name), "%.*s", (int)file_name.len, file_name.data);
                CHECK(write_test_file(fx.dir, name, i ? flood : delayed));
            }
            for (u32 pass = 0; pass < 8; ++pass) {
                search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("priorityneedle"));
                search_wait_results(index);
                count = search_results(index, results, ARRAY_COUNT(results), 0, 0);
                CHECK(count == SEARCH_MAX_RESULTS);
                for (u32 i = 0; i < count; ++i) {
                    CHECK(results[i].item == expected[0]);
                    CHECK(results[i].line == i + 2 && results[i].column == 0);
                }
            }
        }
    }
    search_session_close(&s);
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) remove_test_file(fx.dir, files[i]);
    search_fixture_destroy(&fx);
}

static void test_search_source_previews(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        u32 file = INVALID_INDEX;
        for (u32 i = 0; i < index->file_count; ++i) {
            if (search_file_name(index, i) == STR("Large.txt")) file = i;
        }
        CHECK(file != INVALID_INDEX);
        SearchResult results[SEARCH_MAX_RESULTS];
        // Move the same UTF-8 source line across both sides of a read boundary.
        static char text[70 * 1024];
        static const char line[] = "\t\xC3\xA9\xF0\x9F\x98\x80 Needle tail\r\n";
        for (u32 step = 0; step < 120; ++step) {
            u32 start = step < 60 ? 64990 + step : 65500 + step - 60;
            memset(text, 'x', start);
            text[start - 1] = '\n';
            memcpy(text + start, line, sizeof(line));
            CHECK(write_test_file(fx.dir, "Large.txt", text));
            search_find_query(index, SEARCH_FIND_CURRENT, file, STR("needle"));
            search_wait_results(index);
            u32 n = search_results(index, results, ARRAY_COUNT(results), 0, 0);
            CHECK(n == 1);
            if (n) {
                CHECK(results[0].line == 2 && results[0].column == 5);
                CHECK(strcmp(results[0].preview, " \xC3\xA9\xF0\x9F\x98\x80 Needle tail") == 0);
            }
        }
        // Long lines retain the match and end on a whole UTF-8 code point.
        memcpy(text, "\xEF\xBB\xBF", 3);
        u32 used = 3;
        for (u32 i = 0; i < 400; ++i) {
            memcpy(text + used, "\xF0\x9F\x98\x80", 4);
            used += 4;
        }
        memcpy(text + used, "Needle", 6);
        used += 6;
        for (u32 i = 0; i < 400; ++i) {
            memcpy(text + used, "\xF0\x9F\x98\x80", 4);
            used += 4;
        }
        text[used] = 0;
        CHECK(write_test_file(fx.dir, "Large.txt", text));
        search_find_query(index, SEARCH_FIND_CURRENT, file, STR("needle"));
        search_wait_results(index);
        u32 n = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(n == 1);
        if (n) {
            CHECK(results[0].line == 1 && results[0].column == 800);
            CHECK(strstr(results[0].preview, "Needle") != 0);
            u32 len = (u32)strlen(results[0].preview);
            CHECK(len < SEARCH_MAX_PREVIEW);
            CHECK(len >= 102 && (len - 102) % 4 == 0); // 96 prefix bytes + match + complete emoji
            CHECK((u8)results[0].preview[0] == 0xF0);
        }
        CHECK(write_test_file(fx.dir, "Large.txt", "aaaa"));
        search_find_query(index, SEARCH_FIND_CURRENT, file, STR("aa"));
        search_wait_results(index);
        n = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(n == 3);
        for (u32 i = 0; i < n; ++i) {
            CHECK(results[i].column == i && strcmp(results[i].preview, "aaaa") == 0);
        }
        // A full result buffer and a small caller capacity both stay bounded.
        memset(text, 'a', 1000);
        text[1000] = 0;
        CHECK(write_test_file(fx.dir, "Large.txt", text));
        search_find_query(index, SEARCH_FIND_CURRENT, file, STR("a"));
        search_wait_results(index);
        CHECK(search_results(index, results, ARRAY_COUNT(results), 0, 0) == SEARCH_MAX_RESULTS);
        CHECK(search_results(index, results, 1, 0, 0) == 1);
        CHECK(results[0].preview[SEARCH_MAX_PREVIEW - 1] == 0);
        char query[SEARCH_MAX_QUERY];
        memset(query, 'q', sizeof(query) - 1);
        query[sizeof(query) - 2] = 'z';
        query[sizeof(query) - 1] = 0;
        memset(text, 'x', sizeof(text));
        text[sizeof(text) - 1] = 0;
        memcpy(text + 65500, query, sizeof(query) - 1);
        CHECK(write_test_file(fx.dir, "Large.txt", text));
        search_find_query(index, SEARCH_FIND_CURRENT, file, str_cstr(query));
        search_wait_results(index);
        n = search_results(index, results, ARRAY_COUNT(results), 0, 0);
        CHECK(n == 1);
        if (n) {
            CHECK(results[0].line == 1 && results[0].column == 65500);
            CHECK(strstr(results[0].preview, query) != 0);
        }
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

static void wait_for_content_workers(SearchIndex* index) {
    u64 start = platform_ticks();
    while (!atomic_load_u32(&index->find_pending) &&
           platform_ticks_to_ms(platform_ticks() - start) < 10000) platform_sleep_ms(1);
    CHECK(atomic_load_u32(&index->find_pending) != 0);
}

static void test_content_search_streams_cancels_and_reuses_workers(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    const u32 files = 24;
    const u32 matching_files = files - 1;
    char project[4096];
    u32 used = (u32)snprintf(project, sizeof(project), "<Project><ItemGroup>");
    static char block[64 * 1024];
    memset(block, 'x', sizeof(block));
    for (u32 i = 0; i < files; ++i) {
        char name[64], path[512];
        snprintf(name, sizeof(name), "Stream%02u.txt", i);
        int written = snprintf(project + used, sizeof(project) - used, "<None Include=\"%s\" />", name);
        CHECK(written > 0 && (u32)written < sizeof(project) - used);
        if (written <= 0 || (u32)written >= sizeof(project) - used) break;
        used += (u32)written;
        snprintf(path, sizeof(path), "%s/%s", fx.dir, name);
        FILE* file = fopen(path, "wb");
        CHECK(file != 0);
        if (file) {
            CHECK(fputs(i ? "StreamNeedle\n" : "slow early file without a match\n", file) >= 0);
            u32 chunks = i ? 64 : 2048; // 128 MiB early file, then 4 MiB matching files.
            for (u32 j = 0; j < chunks; ++j) CHECK(fwrite(block, 1, sizeof(block), file) == sizeof(block));
            CHECK(fclose(file) == 0);
        }
    }
    snprintf(project + used, sizeof(project) - used, "</ItemGroup></Project>");
    CHECK(write_test_file(fx.dir, "Game.vcxproj", project));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* x = &s.index;
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        u64 arena_used = s.memory.search.used;
        SearchResult results[SEARCH_MAX_RESULTS];
        PlatformThread threads[SEARCH_MAX_THREADS];
        for (u32 i = 0; i < x->find_thread_count; ++i) {
            threads[i] = x->find_workers[i].thread;
            for (u32 j = 0; j < i; ++j) {
                CHECK(x->find_workers[i].buffer != x->find_workers[j].buffer);
                CHECK(x->find_workers[i].path_memory != x->find_workers[j].path_memory);
                CHECK(x->find_workers[i].results != x->find_workers[j].results);
            }
        }
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("StreamNeedle"));
        b32 partial = 0;
        u64 start = platform_ticks();
        for (;;) {
            b32 searching = 0;
            u32 count = search_results(x, results, ARRAY_COUNT(results), 0, &searching);
            if (count && searching) partial = 1;
            if (!searching || platform_ticks_to_ms(platform_ticks() - start) > 10000) break;
            platform_sleep_ms(1);
        }
        CHECK(partial); // later files stream matches without waiting for the slow early file
        search_wait_results(x);
        u32 count = search_results(x, results, ARRAY_COUNT(results), 0, 0);
        CHECK(count == matching_files);
        for (u32 i = 0; i < count; ++i) {
            CHECK(results[i].line == 1 && results[i].column == 0);
            CHECK(strcmp(results[i].preview, "StreamNeedle") == 0);
            if (i) CHECK(results[i - 1].item < results[i].item);
        }
        u32 participating = 0, scanned = 0;
        for (u32 i = 0; i < x->find_thread_count; ++i) {
            participating += x->find_workers[i].files_scanned != 0;
            scanned += x->find_workers[i].files_scanned;
        }
        CHECK(participating > 1 && scanned == x->file_count);

        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        for (u32 pass = 0; pass < 3; ++pass) {
            search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("StreamNeedle"));
            search_wait_results(x);
            CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == matching_files);
        }
        platform_memory_counters(&after);
        CHECK(after.private_bytes == before.private_bytes && after.heap_bytes == before.heap_bytes);
        CHECK(s.memory.search.used == arena_used);
        for (u32 i = 0; i < x->find_thread_count; ++i)
            CHECK(threads[i].handle == x->find_workers[i].thread.handle);

        // A superseding query must never expose the previous query's matches.
        u32 old_version = 0, new_version = 0;
        b32 searching = 0;
        CHECK(search_results(x, results, ARRAY_COUNT(results), &old_version, 0) == matching_files);
        atomic_store_u32(&x->search_hold, 1);
        while (atomic_load_u32(&x->search_busy)) platform_yield();
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("not-present-anywhere"));
        CHECK(search_results(x, results, ARRAY_COUNT(results), &new_version, &searching) == 0);
        CHECK(new_version != old_version && searching);
        atomic_store_u32(&x->search_hold, 0);
        platform_semaphore_signal(&x->search_wake, 1);
        wait_for_content_workers(x);
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR(""));
        CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == 0);
        search_wait_results(x);
        CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == 0);

        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("StreamNeedle"));
        partial = 0;
        start = platform_ticks();
        while (platform_ticks_to_ms(platform_ticks() - start) < 10000) {
            count = search_results(x, results, ARRAY_COUNT(results), &old_version, &searching);
            if (count && searching) {
                partial = 1;
                break;
            }
            if (!searching) break;
            platform_sleep_ms(1);
        }
        CHECK(partial);
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR(""));
        CHECK(search_results(x, results, ARRAY_COUNT(results), &new_version, 0) == 0);
        CHECK(new_version != old_version);
        search_wait_results(x);
        CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == 0);

        // Clear/reload must drain in-flight readers before replacing file arrays.
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("not-present-anywhere"));
        wait_for_content_workers(x);
        search_index_clear(x);
        search_wait_results(x);
        CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == 0);
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("StreamNeedle"));
        wait_for_content_workers(x);
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_wait_results(x);
        CHECK(search_results(x, results, ARRAY_COUNT(results), 0, 0) == matching_files);
        search_find_query(x, SEARCH_FIND_ALL, INVALID_INDEX, STR("not-present-anywhere"));
        wait_for_content_workers(x);
        // Closing below also cancels and joins an active content query.
    }
    search_session_close(&s);
    for (u32 i = 0; i < files; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "Stream%02u.txt", i);
        remove_test_file(fx.dir, name);
    }
    search_fixture_destroy(&fx);
}

static void test_search_index_cache_is_reused_and_invalidated(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    SearchResult r[SEARCH_MAX_RESULTS];
    SearchProgress progress;
    // First launch builds and stores the index.
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_parsed == 4);
        }
        search_session_close(&s);
    }
    FILE* cache = fopen(fx.cache, "rb");
    CHECK(cache != 0);
    if (cache) fclose(cache);

    // Second launch: nothing changed, nothing is read again.
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.cache_loaded);
            CHECK(progress.files_reused == 4);
            CHECK(progress.files_parsed == 0);
            u32 n = search_now(&s.index, SEARCH_SYMBOLS, "Widget::update", r, ARRAY_COUNT(r));
            CHECK(n == 1 && s.index.symbol_line[r[0].item] == 4);
            n = search_now(&s.index, SEARCH_SYMBOLS, "Speed", r, ARRAY_COUNT(r));
            CHECK(results_have_symbol(&s.index, r, n, "Speed", SYMBOL_PROPERTY));
        }
        search_session_close(&s);
    }

    // A changed file is re-scanned; its old symbols disappear.
    CHECK(write_test_file(fx.dir, "WidgetManager.h",
                          "class WidgetRegistry {\n"
                          "public:\n"
                          "    void register_widget(Widget* w);\n"
                          "    int registered_count;\n"
                          "};\n"));
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_reused == 3);
            CHECK(progress.files_parsed == 1);
            u32 n = search_now(&s.index, SEARCH_SYMBOLS, "WidgetManager", r, ARRAY_COUNT(r));
            CHECK(!results_have_symbol(&s.index, r, n, "WidgetManager", SYMBOL_CLASS));
            n = search_now(&s.index, SEARCH_SYMBOLS, "registered", r, ARRAY_COUNT(r));
            CHECK(results_have_symbol(&s.index, r, n, "registered_count", SYMBOL_VARIABLE));
            // Re-indexing the same solution in the same session reuses everything.
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_reused == 4 && progress.files_parsed == 0);
        }
        search_session_close(&s);
    }

    // A corrupt cache is ignored and rebuilt.
    FILE* corrupt = fopen(fx.cache, "r+b");
    CHECK(corrupt != 0);
    if (corrupt) {
        fseek(corrupt, 40, SEEK_SET);
        fputs("\xFF\xFF\xFF\xFF garbage garbage garbage", corrupt);
        fclose(corrupt);
    }
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_done == 4);
            CHECK(progress.files_parsed + progress.files_reused == 4);
            u32 n = search_now(&s.index, SEARCH_SYMBOLS, "WidgetRegistry", r, ARRAY_COUNT(r));
            CHECK(n >= 1 && search_symbol_name(&s.index, r[0].item) == STR("WidgetRegistry"));
            n = search_now(&s.index, SEARCH_SYMBOLS, "Widget", r, ARRAY_COUNT(r));
            u32 widget_structs = 0;
            for (u32 i = 0; i < n; ++i) {
                widget_structs += search_symbol_name(&s.index, r[i].item) == STR("Widget");
            }
            CHECK(widget_structs == 1); // no duplicates from a half-read cache
        }
        search_session_close(&s);
    }
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_reused == 4); // the rebuilt cache is valid again
            // Closing the solution empties the index.
            search_index_clear(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.state == SEARCH_STATE_EMPTY && progress.files == 0);
            CHECK(search_now(&s.index, SEARCH_FILES, "widget", r, ARRAY_COUNT(r)) == 0);
        }
        search_session_close(&s);
    }
    search_fixture_destroy(&fx);
}

// The modification time of `path` in seconds (0 when it is missing), and
// setting it to 2001, long before any test writes it.
static u64 test_file_modified(const char* path) {
#if defined(_WIN32)
    struct _stat64 st;
    return _stat64(path, &st) == 0 ? (u64)st.st_mtime : 0;
#else
    struct stat st;
    return stat(path, &st) == 0 ? (u64)st.st_mtime : 0;
#endif
}

#define TEST_OLD_FILE_TIME 978307200ull

static b32 test_backdate_file(const char* path) {
#if defined(_WIN32)
    struct _utimbuf times;
    times.actime = times.modtime = (time_t)TEST_OLD_FILE_TIME;
    return _utime(path, &times) == 0;
#else
    struct utimbuf times;
    times.actime = times.modtime = (time_t)TEST_OLD_FILE_TIME;
    return utime(path, &times) == 0;
#endif
}

// Opening a solution again writes nothing to disk while its cache is current,
// even with a listed source file that cannot be read (the cache never held
// it). Once that file can be indexed, the cache is written again.
static void test_search_index_cache_is_not_rewritten_without_changes(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    remove_test_file(fx.dir, "Widget.cpp");
    SearchSession s;
    SearchProgress progress;
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_parsed == 3 && progress.files_skipped == 1);
        }
        search_session_close(&s);
    }
    CHECK(test_file_modified(fx.cache) != 0);
    CHECK(test_backdate_file(fx.cache));
    for (u32 run = 0; run < 2; ++run) {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.cache_loaded && progress.files_reused == 3 && progress.files_parsed == 0);
            CHECK(progress.files_skipped == 1);
        }
        search_session_close(&s);
        CHECK(test_file_modified(fx.cache) == TEST_OLD_FILE_TIME);
    }
    CHECK(write_test_file(fx.dir, "Widget.cpp", "int g_widget_count = 0;\n"));
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_reused == 3 && progress.files_parsed == 1 && progress.files_skipped == 0);
        }
        search_session_close(&s);
    }
    CHECK(test_file_modified(fx.cache) > TEST_OLD_FILE_TIME);
    {
        search_session_open(&s, &fx);
        if (s.ok) {
            search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
            search_index_wait(&s.index);
            search_progress(&s.index, &progress);
            CHECK(progress.files_reused == 4 && progress.files_parsed == 0);
        }
        search_session_close(&s);
    }
    search_fixture_destroy(&fx);
}

// File > Rebuild Symbol Index: the cache is deleted and every source file is
// scanned again, even when the cache is valid; the rebuilt cache is reusable.
static void test_search_index_rebuild_discards_the_cache(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    SearchResult r[SEARCH_MAX_RESULTS];
    SearchProgress progress;
    search_session_open(&s, &fx);
    if (s.ok) {
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        search_progress(&s.index, &progress);
        CHECK(progress.files_parsed == 4);

        search_index_rebuild(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        search_progress(&s.index, &progress);
        CHECK(progress.state == SEARCH_STATE_READY);
        CHECK(!progress.cache_loaded);
        CHECK(progress.files_reused == 0);
        CHECK(progress.files_parsed == 4);
        u32 n = search_now(&s.index, SEARCH_SYMBOLS, "Widget::update", r, ARRAY_COUNT(r));
        CHECK(n == 1 && s.index.symbol_line[r[0].item] == 4);

        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        search_progress(&s.index, &progress);
        CHECK(progress.cache_loaded);
        CHECK(progress.files_reused == 4 && progress.files_parsed == 0);
    }
    search_session_close(&s);

    // A stale cache from another session is not trusted either: entries for
    // files that are unchanged on disk are still rescanned.
    search_session_open(&s, &fx);
    if (s.ok) {
        search_index_rebuild(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        search_progress(&s.index, &progress);
        CHECK(!progress.cache_loaded && progress.files_parsed == 4 && progress.files_reused == 0);
    }
    search_session_close(&s);
    FILE* cache = fopen(fx.cache, "rb");
    CHECK(cache != 0); // rewritten after the rebuild
    if (cache) fclose(cache);
    search_fixture_destroy(&fx);
}

// Equally good symbol matches are listed in solution order, whichever file
// an index thread happened to publish first (a rescanned file is published
// after the others).
static void test_search_symbol_ties_follow_solution_order(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    SearchResult r[SEARCH_MAX_RESULTS];
    search_session_open(&s, &fx);
    if (s.ok) {
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        u32 n = search_now(&s.index, SEARCH_SYMBOLS, "g_widget_count", r, ARRAY_COUNT(r));
        CHECK(n == 2);
        if (n == 2) {
            CHECK(search_file_name(&s.index, s.index.symbol_file[r[0].item]) == STR("Widget.h"));
            CHECK(search_file_name(&s.index, s.index.symbol_file[r[1].item]) == STR("Widget.cpp"));
        }
        CHECK(write_test_file(fx.dir, "Widget.h",
                              "#pragma once\n"
                              "// changed\n"
                              "struct Widget {\n"
                              "    int width;\n"
                              "    void update(float dt);\n"
                              "};\n"
                              "extern int g_widget_count;\n"));
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        n = search_now(&s.index, SEARCH_SYMBOLS, "g_widget_count", r, ARRAY_COUNT(r));
        CHECK(n == 2);
        if (n == 2) {
            CHECK(r[0].item > r[1].item); // the header was published last
            CHECK(search_file_name(&s.index, s.index.symbol_file[r[0].item]) == STR("Widget.h"));
            CHECK(s.index.symbol_line[r[0].item] == 7);
        }
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

struct ExclusionCase {
    const char* solution_dir;
    const char* files[12];
    const char* expected[EXCLUSION_MAX_ROOTS + 1];
};

static void check_exclusions(const ExclusionCase* c, const String* protected_dirs, u32 protected_count) {
    ExclusionRoots r;
    exclusion_roots_begin(&r, str_cstr(c->solution_dir), protected_dirs, protected_count);
    for (u32 i = 0; i < ARRAY_COUNT(c->files) && c->files[i]; ++i) exclusion_roots_add_file(&r, str_cstr(c->files[i]));
    exclusion_roots_finish(&r);
    u32 expected = 0;
    while (c->expected[expected]) ++expected;
    CHECK(r.count == expected);
    for (u32 i = 0; i < r.count && i < expected; ++i) {
        if (r.roots[i] != str_cstr(c->expected[i])) {
            ++g_failures;
            printf("exclusion root %u is '%.*s', wanted '%s'\n", i, (int)r.roots[i].len, r.roots[i].data,
                   c->expected[i]);
        }
    }
}

// The folders offered for an antivirus exclusion cover the solution and an
// engine installed elsewhere, stay narrow, and never include the user
// profile, system folders or a drive root.
static void test_exclusion_roots(void) {
    const String protected_dirs[] = {
        STR("C:\\Users\\me"), STR("C:\\Users\\me\\Downloads\\"), STR("C:\\Windows"),
        STR("C:\\Program Files"), STR("/home/me"),
    };
    const u32 pc = ARRAY_COUNT(protected_dirs);
    // A game project plus a launcher-installed engine.
    ExclusionCase unreal = {
        "D:\\Games\\MyGame",
        {"D:\\Games\\MyGame\\Source\\MyGame\\MyGame.cpp", "d:/games/mygame/Source/MyGame/MyGame.h",
         "C:\\Program Files\\Epic Games\\UE_5.4\\Engine\\Source\\Runtime\\Core\\Public\\CoreMinimal.h",
         "C:\\Program Files\\Epic Games\\UE_5.4\\Engine\\Source\\Runtime\\Engine\\Classes\\Actor.h",
         "C:\\Program Files\\Epic Games\\UE_5.4\\Engine\\Plugins\\FX\\Niagara\\Source\\N.h"},
        {"D:\\Games\\MyGame", "C:\\Program Files\\Epic Games\\UE_5.4\\Engine"},
    };
    check_exclusions(&unreal, protected_dirs, pc);
    // A source-built engine whose solution sits inside the engine tree.
    ExclusionCase inside = {
        "D:\\UE\\Engine\\Intermediate\\ProjectFiles",
        {"D:\\UE\\Engine\\Source\\Runtime\\A.cpp", "D:\\UE\\Engine\\Plugins\\B\\B.cpp"},
        {"D:\\UE\\Engine"},
    };
    check_exclusions(&inside, protected_dirs, pc);
    // Scattered files never widen to a drive root or a protected folder.
    ExclusionCase scattered = {
        "C:\\Users\\me\\",
        {"C:\\Users\\me\\source\\lib\\a.cpp", "C:\\Users\\me\\code\\b.cpp", "C:\\x\\y\\c.cpp",
         "C:\\z\\w\\d.cpp", "C:\\Users\\me\\Downloads\\e.cpp", "C:\\f.cpp", "E:\\top\\g.cpp"},
        {"C:\\Users\\me\\source\\lib", "C:\\Users\\me\\code", "C:\\x\\y", "C:\\z\\w", "E:\\top"},
    };
    check_exclusions(&scattered, protected_dirs, pc);
    // UNC shares are separate volumes; POSIX paths work too.
    ExclusionCase unc = {
        "\\\\server\\share\\proj",
        {"\\\\server\\share\\proj\\a.cpp", "\\\\server\\other\\dev\\lib\\inc\\b.h",
         "\\\\server\\other\\dev\\lib\\src\\c.cpp"},
        {"\\\\server\\share\\proj", "\\\\server\\other\\dev\\lib"},
    };
    check_exclusions(&unc, protected_dirs, pc);
    ExclusionCase posix = {
        "/home/me/work/game",
        {"/home/me/work/game/src/a.cpp", "/opt/engine/src/core/b.h", "/opt/engine/src/render/c.h",
         "/home/me/notes.cpp"},
        {"/home/me/work/game", "/opt/engine/src"},
    };
    check_exclusions(&posix, protected_dirs, pc);
    // At most EXCLUSION_MAX_ROOTS folders.
    ExclusionCase many = {
        "/w/s",
        {"/a/1/x.c", "/b/1/x.c", "/c/1/x.c", "/d/1/x.c", "/e/1/x.c", "/f/1/x.c", "/g/1/x.c", "/h/1/x.c"},
        {"/w/s", "/a/1", "/b/1", "/c/1", "/d/1", "/e/1", "/f/1", "/g/1"},
    };
    check_exclusions(&many, protected_dirs, pc);
    CHECK(exclusion_path_contains(STR("C:\\A\\b"), STR("c:/a/B/c.txt")));
    CHECK(!exclusion_path_contains(STR("C:\\A\\b"), STR("C:\\A\\bc\\d.txt")));
    CHECK(!exclusion_path_contains(STR(""), STR("/x")));
}

// The exclusion is only offered unprompted with evidence that scanning was
// expensive: a large run with seconds of scanner CPU, comparable to the IDE's.
static void test_exclusion_offer_needs_evidence(void) {
    ExclusionEvidence e;
    e.files_parsed = 120000;
    e.process_ms = 20000;
    e.antimalware_ms = 60000;
    e.antimalware_running = 1;
    CHECK(exclusion_worth_offering(&e));          // the scanner outworked the IDE
    e.antimalware_ms = 10000;
    CHECK(exclusion_worth_offering(&e));          // half of the IDE's time still counts
    e.antimalware_ms = 9000;
    CHECK(!exclusion_worth_offering(&e));         // scanning was a minor cost
    e.process_ms = 100;
    e.antimalware_ms = EXCLUSION_MIN_SCANNER_MS - 1;
    CHECK(!exclusion_worth_offering(&e));         // too little to matter
    e.antimalware_ms = 60000;
    e.files_parsed = EXCLUSION_MIN_FILES - 1;
    CHECK(!exclusion_worth_offering(&e));         // a small or mostly cached run
    e.files_parsed = 120000;
    e.antimalware_running = 0;
    CHECK(!exclusion_worth_offering(&e));         // no Defender
}

static u64 g_reference_keys[SEARCH_MAX_REFERENCES];

static u32 references_now(SearchIndex* index, const char* name, SearchReferenceInfo* info) {
    search_references_query(index, str_cstr(name));
    search_wait_results(index);
    return search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, 0, info);
}

// Writes "File:line:column" for each result, separated by spaces.
static void describe_references(SearchIndex* index, u32 n, char* out, u32 capacity) {
    u32 used = 0;
    out[0] = 0;
    for (u32 i = 0; i < n && used < capacity; ++i) {
        u64 key = g_reference_keys[i];
        String name = search_file_name(index, search_reference_file(key));
        used += (u32)snprintf(out + used, capacity - used, "%s%.*s:%u:%u", i ? " " : "", (int)name.len, name.data,
                              search_reference_line(key), search_reference_column(key));
    }
}

static b32 references_sorted(u32 n) {
    for (u32 i = 1; i < n; ++i) {
        if (g_reference_keys[i] <= g_reference_keys[i - 1]) return 0;
    }
    return 1;
}

static u32 reference_file_index(SearchIndex* index, const char* name) {
    for (u32 i = 0; i < index->file_count; ++i) {
        if (search_file_name(index, i) == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static void test_find_all_references(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    SearchReferenceInfo info;
    char where[1024];
    char preview[SEARCH_REFERENCE_PREVIEW];
    // First launch: references come from scanning the sources.
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        CHECK(references_now(index, "Widget", &info) == 0); // no solution yet
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.references > 0 && !progress.truncated);
        references_now(index, "Widget", &info); // warm up the workers
        u64 search_used = s.memory.search.used;
        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        u32 n = references_now(index, "Widget", &info);
        CHECK(n == 3 && info.total == 3 && info.files == 3 && info.generation != 0);
        CHECK(references_sorted(n));
        describe_references(index, n, where, sizeof(where));
        // Results are in solution file order; check each file's hit.
        CHECK(strstr(where, "Widget.h:2:7") != 0);
        CHECK(strstr(where, "Widget.cpp:3:5") != 0);
        CHECK(strstr(where, "WidgetManager.h:3:20") != 0);
        // Text files are not source: "class NotCode" in notes.txt is no reference.
        CHECK(references_now(index, "NotCode", &info) == 0);
        // Exact and case sensitive: not "widget", not a prefix.
        CHECK(references_now(index, "widget", &info) == 0);
        CHECK(references_now(index, "Widg", &info) == 0);
        // Locals and members are found too, not just declarations.
        n = references_now(index, "ignored_local", &info);
        describe_references(index, n, where, sizeof(where));
        CHECK(n == 1 && strcmp(where, "Widget.cpp:3:36") == 0);
        n = references_now(index, "update", &info);
        describe_references(index, n, where, sizeof(where));
        CHECK(n == 2 && strstr(where, "Widget.h:4:9") && strstr(where, "Widget.cpp:3:13"));
        n = references_now(index, "Speed", &info);
        describe_references(index, n, where, sizeof(where));
        CHECK(n == 1 && strcmp(where, "Tools.cs:1:55") == 0);
        // Previews are the source lines (loaded in the background).
        n = references_now(index, "update", &info);
        b32 found_cpp = 0;
        for (u32 i = 0; i < n; ++i) {
            CHECK(search_reference_preview(index, info.generation, i, preview, sizeof(preview)));
            if (search_reference_file(g_reference_keys[i]) == reference_file_index(index, "Widget.cpp")) {
                found_cpp = 1;
                CHECK(strcmp(preview, "void Widget::update(float dt) { int ignored_local = 0; }") == 0);
            } else {
                CHECK(strcmp(preview, "void update(float dt);") == 0); // leading blanks dropped
            }
        }
        CHECK(found_cpp);
        CHECK(!search_reference_preview(index, info.generation + 1, 0, preview, sizeof(preview)));
        CHECK(!search_reference_preview(index, 0, 0, preview, sizeof(preview)));
        // Queries and previews use only the fixed arrays carved at start-up.
        CHECK(s.memory.search.used == search_used);
        platform_memory_counters(&after);
        CHECK(after.private_bytes == before.private_bytes);
        CHECK(after.heap_bytes == before.heap_bytes);
        // Reference results have a slot of their own: other searches neither
        // replace nor hide them (a results panel keeps showing them while the
        // search box is used), and a reference query leaves the others alone.
        SearchResult r[SEARCH_MAX_RESULTS];
        n = references_now(index, "Widget", &info);
        u32 generation = info.generation;
        u32 version = 0;
        b32 searching = 1;
        search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, &version, &searching, 0);
        CHECK(n == 3 && !searching);
        u32 symbols = search_now(index, SEARCH_SYMBOLS, "widget", r, ARRAY_COUNT(r));
        CHECK(symbols > 0);
        u32 version_after = 0;
        CHECK(search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, &version_after, &searching,
                                       &info) == 3);
        CHECK(!searching && version_after == version && info.generation == generation);
        CHECK(search_reference_preview(index, generation, 0, preview, sizeof(preview)));
        CHECK(search_now(index, SEARCH_FIND_ALL, "update", r, ARRAY_COUNT(r)) > 0);
        CHECK(search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, 0, 0) == 3);
        u32 found = search_now(index, SEARCH_SYMBOLS, "widget", r, ARRAY_COUNT(r));
        CHECK(references_now(index, "update", &info) == 2);
        CHECK(search_results(index, r, ARRAY_COUNT(r), 0, &searching) == found && !searching);
        // Posting to both slots at once answers both.
        search_query(index, SEARCH_FILES, STR("widget"));
        search_references_query(index, STR("Widget"));
        search_wait_results(index);
        CHECK(search_results(index, r, ARRAY_COUNT(r), 0, 0) > 0);
        CHECK(search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, 0, 0) == 3);
        search_references_query(index, STR("Widget"));
        search_find_query(index, SEARCH_FIND_ALL, INVALID_INDEX, STR("ignored_local"));
        search_wait_results(index);
        CHECK(search_results(index, r, ARRAY_COUNT(r), 0, 0) == 1);
        CHECK(search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, 0, 0) == 3);
        // An empty reference query is answered with nothing.
        CHECK(references_now(index, "", &info) == 0);
        search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, &searching, 0);
        CHECK(!searching);
    }
    search_session_close(&s);

    // Second launch: every file is reused from the cache, references included.
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.files_parsed == 0 && progress.files_reused == 4);
        u32 n = references_now(index, "Widget", &info);
        describe_references(index, n, where, sizeof(where));
        CHECK(n == 3 && strstr(where, "Widget.cpp:3:5") && strstr(where, "WidgetManager.h:3:20"));
    }
    search_session_close(&s);

    // A changed file is re-scanned: its old references disappear, new ones appear.
    CHECK(write_test_file(fx.dir, "WidgetManager.h",
                          "class WidgetRegistry {\n"
                          "public:\n"
                          "    void register_widget(Widget* w, Widget* other);\n"
                          "};\n"));
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        u32 n = references_now(index, "Widget", &info);
        describe_references(index, n, where, sizeof(where));
        CHECK(n == 4 && strstr(where, "WidgetManager.h:3:25") && strstr(where, "WidgetManager.h:3:36"));
        CHECK(!strstr(where, "WidgetManager.h:3:20"));
        CHECK(references_now(index, "add_widget", &info) == 0);
        CHECK(references_now(index, "register_widget", &info) == 1);
        // Closing the solution empties the reference index.
        search_index_clear(index);
        CHECK(references_now(index, "Widget", &info) == 0);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

// A full index keeps what fits: a file whose symbols no longer fit keeps its
// references, and files whose references do not fit are counted.
static void test_find_all_references_when_full(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    SearchConfig config = test_search_config();
    config.max_symbols = 1;
    search_session_open_with(&s, &fx, config);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.truncated && progress.symbols <= 1 && progress.files_without_references == 0);
        CHECK(progress.files_skipped == 0);
        SearchReferenceInfo info;
        u32 n = references_now(index, "Widget", &info);
        CHECK(n == 3 && info.files == 3);
    }
    search_session_close(&s);
    remove(fx.cache); // scan again

    u32 missing = 0;
    config = test_search_config();
    config.max_references = 8; // fewer than the sources hold
    search_session_open_with(&s, &fx, config);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.truncated && progress.references <= 8);
        CHECK(progress.files_without_references >= 1 && progress.files_without_references <= 4);
        CHECK(progress.symbols > 0 && progress.files_skipped == 0);
        missing = progress.files_without_references;
    }
    search_session_close(&s);

    // With room again, the files that did not fit are scanned again instead
    // of coming back empty from the cache.
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.cache_loaded && progress.files_parsed == missing && !progress.truncated);
        SearchReferenceInfo info;
        CHECK(references_now(index, "Widget", &info) == 3);
        CHECK(references_now(index, "update", &info) == 2);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

// Many references: the result set is capped but the total is exact, results
// stay sorted across the parallel file groups, and the scan is fast.
static void test_find_all_references_at_scale(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    // Large.txt is not source; make Widget.cpp large instead.
    static char big[1000 * 1024];
    u32 len = 0;
    u32 lines = 0;
    while (len + 64 < sizeof(big)) {
        len += (u32)snprintf(big + len, sizeof(big) - len, "int f%u() { return Hot + Hot; }\n", lines);
        ++lines;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/Widget.cpp", fx.dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (file) {
        fwrite(big, 1, len, file);
        fclose(file);
    }
    CHECK(write_test_file(fx.dir, "Widget.h", "extern int Hot;\nstruct Widget { int Hot; };\n"));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        // Queries in both slots while indexing: they take turns and both end
        // with the complete answer.
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_query(index, SEARCH_SYMBOLS, STR("widget"));
        search_references_query(index, STR("Hot"));
        search_wait_results(index);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.state == SEARCH_STATE_READY && progress.files_without_references == 0);
        SearchReferenceInfo info;
        search_reference_results(index, g_reference_keys, SEARCH_MAX_REFERENCES, 0, 0, &info);
        CHECK(info.total == lines * 2 + 2);
        SearchResult r[SEARCH_MAX_RESULTS];
        CHECK(search_results(index, r, ARRAY_COUNT(r), 0, 0) > 0);
        search_index_wait(index);
        u32 n = references_now(index, "Hot", &info);
        CHECK(info.total == lines * 2 + 2);
        CHECK(n == MIN(info.total, (u32)SEARCH_MAX_REFERENCES));
        CHECK(references_sorted(n));
        CHECK(info.scan_ms < 1000.0);
        u32 header = reference_file_index(index, "Widget.h");
        u32 source = reference_file_index(index, "Widget.cpp");
        u32 in_header = 0, in_source = 0;
        for (u32 i = 0; i < n; ++i) {
            in_header += search_reference_file(g_reference_keys[i]) == header;
            in_source += search_reference_file(g_reference_keys[i]) == source;
        }
        CHECK(in_header + in_source == n);
        CHECK(in_header == (header < source ? 2u : (n > lines * 2 ? n - lines * 2 : 0u)));
        // A newer query interrupts and replaces the old one.
        search_references_query(index, STR("Hot"));
        n = references_now(index, "Widget", &info);
        CHECK(n == 2 && info.total == 2); // Widget.h and WidgetManager.h
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

// The search arena of the default budget holds the default index.
static void test_search_default_config_fits_default_budget(void) {
    CHECK(search_memory_required(search_default_config(64)) <= memory_default_budget().search);
    CHECK(search_default_config(1).threads >= 1);
    SearchConfig config = test_search_config();
    config.threads = SEARCH_MAX_THREADS;
    u64 required = search_memory_required(config);
    config.threads = SEARCH_MAX_THREADS + 1;
    CHECK(search_memory_required(config) == required);
    void* block = platform_alloc_block(required);
    CHECK(block != 0);
    if (block) {
        Arena arena;
        arena_init(&arena, block, required, "exact search budget");
        SearchIndex index;
        CHECK(search_init(&index, &arena, config));
        CHECK(index.find_thread_count == SEARCH_MAX_THREADS);
        CHECK(!arena.overflowed && arena.used <= required);
        search_shutdown(&index);
        arena_reset(&arena);
        config.worker_memory = ~(u64)0;
        CHECK(search_memory_required(config) == ~(u64)0);
        CHECK(!search_init(&index, &arena, config));
        CHECK(arena.used == 0 && !index.initialized);
        config = test_search_config();
        config.file_chars = 0x100000000ull;
        CHECK(search_memory_required(config) == ~(u64)0);
        CHECK(!search_init(&index, &arena, config));
        config = test_search_config();
        config.max_files = 0x40000001u;
        CHECK(search_memory_required(config) == ~(u64)0);
        CHECK(!search_init(&index, &arena, config));
        config = test_search_config();
        arena.capacity = 1024;
        CHECK(!search_init(&index, &arena, config));
        CHECK(!index.initialized);
        search_shutdown(&index);
        arena_reset(&arena);
        arena.capacity = required;
        CHECK(search_init(&index, &arena, config));
        search_shutdown(&index);
        platform_free_block(block, required);
    }
}

void run_search_tests(void) {
    test_search_score_ranks_like_a_fuzzy_finder();
    test_search_default_config_fits_default_budget();
    test_search_index_rebuild_discards_the_cache();
    test_search_symbol_ties_follow_solution_order();
    test_exclusion_roots();
    test_exclusion_offer_needs_evidence();
    test_search_index_finds_files_and_symbols();
    test_find_all_prioritizes_code();
    test_search_source_previews();
    test_content_search_streams_cancels_and_reuses_workers();
    test_search_index_cache_is_reused_and_invalidated();
    test_search_index_cache_is_not_rewritten_without_changes();
    test_find_all_references();
    test_find_all_references_when_full();
    test_find_all_references_at_scale();
}
