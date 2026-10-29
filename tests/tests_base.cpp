// tests_base.cpp - tests of memory and arenas, strings and paths, text decoding, XML, globs, jobs and the platform layer.
#include "tests.h"

// ---------------------------------------------------------------------------
// Memory

static void test_arena_alignment_and_overflow(void) {
    static u8 buffer[256];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "test");
    u8* a = (u8*)arena_push(&arena, 3, 1);
    u64* b = (u64*)arena_push(&arena, sizeof(u64), 8);
    CHECK(a != 0 && b != 0);
    CHECK(((uintptr_t)b & 7) == 0);
    CHECK((u8*)b >= a + 3);

    // Overflow must fail gracefully rather than hand out memory outside the arena.
    u64 before = arena.used;
    void* too_big = arena_push(&arena, 1024, 1);
    CHECK(too_big == 0);
    CHECK(arena.overflowed);
    CHECK(arena.used == before);
    CHECK(arena_push(&arena, ~0ull, 1) == 0);

    // Mark/restore releases temporary allocations; zeroed pushes are zero.
    ArenaMark mark = arena_mark(&arena);
    u8* temp = (u8*)arena_push(&arena, 16, 1);
    memset(temp, 0xAB, 16);
    arena_restore(mark);
    CHECK(arena.used == mark.used);
    u8* zero = (u8*)arena_push_zero(&arena, 16, 1);
    b32 all_zero = 1;
    for (u32 i = 0; i < 16; ++i) all_zero &= zero[i] == 0;
    CHECK(all_zero);

    arena_reset(&arena);
    CHECK(arena.used == 0 && !arena.overflowed);
    CHECK(arena.high_water > 0);
}

static void test_chunked_arena_restore_reuses_chunks(void) {
    static u8 buffer[KB(64)];
    Arena backing;
    arena_init(&backing, buffer, sizeof(buffer), "backing");
    Arena chunked;
    arena_init_chunked(&chunked, &backing, KB(1), "chunked");

    u8* kept = (u8*)arena_push(&chunked, 100, 1);
    CHECK(kept != 0);
    memset(kept, 0x5A, 100);

    // A temporary region crossing several chunks must give all of them back,
    // so repeating it does not keep consuming the shared backing arena.
    u64 backing_after_first = 0;
    for (u32 round = 0; round < 50; ++round) {
        ArenaMark mark = arena_mark(&chunked);
        for (u32 i = 0; i < 8; ++i) {
            u8* temp = (u8*)arena_push(&chunked, 400, 8);
            CHECK(temp != 0);
            if (temp) memset(temp, 0xCD, 400);
        }
        arena_restore(mark);
        CHECK(chunked.used == mark.used);
        if (round == 0) backing_after_first = backing.used;
    }
    CHECK(!backing.overflowed);
    CHECK(backing.used == backing_after_first);

    b32 intact = 1;
    for (u32 i = 0; i < 100; ++i) intact &= kept[i] == 0x5A;
    CHECK(intact);
}

static void test_memory_is_one_block_split_into_disjoint_arenas(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arenas[] = { &memory.permanent, &memory.files, &memory.strings, &memory.model,
                        &memory.tree, &memory.scratch, &memory.ui, &memory.search };
    u8* block_begin = (u8*)memory.block;
    u8* block_end = block_begin + memory.block_size;
    u64 total = 0;
    for (u32 i = 0; i < ARRAY_COUNT(arenas); ++i) {
        CHECK(arenas[i]->base >= block_begin);
        CHECK(arenas[i]->base + arenas[i]->capacity <= block_end);
        total += arenas[i]->capacity;
        for (u32 j = i + 1; j < ARRAY_COUNT(arenas); ++j) {
            b32 disjoint = arenas[i]->base + arenas[i]->capacity <= arenas[j]->base ||
                           arenas[j]->base + arenas[j]->capacity <= arenas[i]->base;
            CHECK(disjoint);
        }
    }
    CHECK(total <= memory.block_size);
    CHECK(memory.files.capacity >= MB(16));

    arena_push(&memory.files, 100, 1);
    arena_push(&memory.ui, 100, 1);
    arena_push(&memory.permanent, 100, 1);
    memory_reset_solution(&memory);
    CHECK(memory.files.used == 0);
    CHECK(memory.ui.used == 100);        // UI and permanent memory survive a solution reload
    CHECK(memory.permanent.used == 100);
    memory_shutdown(&memory);
}

// ---------------------------------------------------------------------------
// Strings, paths, hashing, text

static void test_string_and_path_helpers(void) {
    CHECK(STR("abc") == STR("abc"));
    CHECK(STR("abc") != STR("abd"));
    CHECK(str_eq_nocase(STR("Debug"), STR("DEBUG")));
    CHECK_STR(str_trim(STR("  x y \r\n")), "x y");
    CHECK_STR(path_file_name(STR("a\\b/c.txt")), "c.txt");
    CHECK_STR(path_directory(STR("a\\b/c.txt")), "a\\b");
    CHECK_STR(path_extension(STR("dir.v2\\file.vcxproj")), ".vcxproj");
    CHECK_STR(path_extension(STR(".editorconfig")), "");
    CHECK_STR(path_stem(STR("src\\App.Core.csproj")), "App.Core");
    CHECK(path_is_absolute(STR("C:\\x")));
    CHECK(path_is_absolute(STR("/x")));
    CHECK(!path_is_absolute(STR("x\\y")));
    const char bytes[] = { 'a', 0, 'b', '\xFF', 'z' };
    String slice = str_make(bytes, 4);
    CHECK(str_find_char(slice, 0, 0) == 1);
    CHECK(str_find_char(slice, 'b', 0) == 2);
    CHECK(str_find_char(slice, '\xFF', 0) == 3);
    CHECK(str_find_char(slice, 'z', 0) == INVALID_INDEX);
    CHECK(str_find_char(slice, 'a', 1) == INVALID_INDEX);
    CHECK(str_find_char(slice, 'a', ~0u) == INVALID_INDEX);
    CHECK(str_find_char(str_make(0, 0), 'a', 0) == INVALID_INDEX);

    static u8 buffer[4096];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "test");
    CHECK_STR(path_join_normalize(&arena, STR("C:\\sln"), STR("src\\..\\lib\\.\\a.vcxproj"), '\\'), "C:\\sln\\lib\\a.vcxproj");
    CHECK_STR(path_join_normalize(&arena, STR("/home/u/sln"), STR("..\\..\\shared/x.txt"), '/'), "/home/shared/x.txt");
    CHECK_STR(path_join_normalize(&arena, STR("C:\\sln"), STR("D:\\other\\p.csproj"), '\\'), "D:\\other\\p.csproj");
    CHECK_STR(path_join_normalize(&arena, STR("C:\\"), STR("..\\..\\a"), '\\'), "C:\\a");
    CHECK_STR(path_join_normalize(&arena, STR("rel"), STR("..\\..\\a"), '/'), "../a");
    CHECK_STR(path_join_normalize(&arena, STR("\\\\server\\share"), STR("x\\y"), '\\'), "\\\\server\\share\\x\\y");
    // Results are null terminated for OS calls.
    String joined = path_join_normalize(&arena, STR("a"), STR("b"), '/');
    CHECK(joined.data[joined.len] == 0);
}

static void test_natural_sort_order(void) {
    CHECK(str_cmp_natural(STR("file2.cpp"), STR("file10.cpp")) < 0);
    CHECK(str_cmp_natural(STR("File10"), STR("file2")) > 0);
    CHECK(str_cmp_natural(STR("abc"), STR("ABC")) == 0);
    CHECK(str_cmp_natural(STR("a"), STR("ab")) < 0);
    CHECK(str_cmp_natural(STR("v007"), STR("v7")) == 0);
}

static void test_strmap_matches_paths_like_windows(void) {
    static u8 buffer[64 * 1024];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "test");
    StrMap map;
    CHECK(strmap_init(&map, &arena, 8));
    CHECK(strmap_insert(&map, STR("Src\\Main.cpp"), 1));
    CHECK(!strmap_insert(&map, STR("src/main.CPP"), 2)); // same path
    CHECK(strmap_get(&map, STR("SRC/MAIN.cpp")) == 1);
    CHECK(strmap_get(&map, STR("src\\other.cpp")) == INVALID_INDEX);
    CHECK(strmap_set(&map, STR("src/main.cpp"), 7));
    CHECK(strmap_get(&map, STR("Src\\Main.cpp")) == 7);
    CHECK(strmap_get_or_insert(&map, STR("SRC/main.cpp"), 9) == 7);
    CHECK(strmap_get_or_insert(&map, STR("src\\new.cpp"), 11) == 11);
    CHECK(strmap_get_or_insert(&map, STR("SRC/new.cpp"), 12) == 11);
    CHECK(map.count == 2);

    // A full table refuses inserts instead of corrupting memory.
    u32 inserted = 0;
    char name[16];
    for (u32 i = 0; i < 1000; ++i) {
        int len = snprintf(name, sizeof(name), "k%u", i);
        String key = str_copy(&arena, str_make(name, (u32)len));
        if (strmap_insert(&map, key, i)) ++inserted;
    }
    CHECK(inserted < 1000);
    CHECK(map.count <= map.capacity);
    CHECK(strmap_get_or_insert(&map, STR("overflow"), 1001) == INVALID_INDEX);
    CHECK(strmap_get_or_insert(&map, STR("src/main.cpp"), 9) == 7);
}

static void test_text_decoding(void) {
    static u8 buffer[1024];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "test");
    const char utf8_bom[] = "\xEF\xBB\xBFhello";
    CHECK_STR(text_decode_to_utf8(&arena, str_make(utf8_bom, 8)), "hello");
    CHECK_STR(text_decode_to_utf8(&arena, STR("plain")), "plain");
    // UTF-16LE: BOM, "A", U+00E9, U+1F600 (surrogate pair)
    const u8 utf16le[] = { 0xFF, 0xFE, 'A', 0, 0xE9, 0, 0x3D, 0xD8, 0x00, 0xDE };
    CHECK_STR(text_decode_to_utf8(&arena, str_make((const char*)utf16le, sizeof(utf16le))), "A\xC3\xA9\xF0\x9F\x98\x80");
    const u8 utf16be[] = { 0xFE, 0xFF, 0, '<', 0, 'P' };
    CHECK_STR(text_decode_to_utf8(&arena, str_make((const char*)utf16be, sizeof(utf16be))), "<P");
}

// ---------------------------------------------------------------------------
// XML

static void test_xml_tokens(void) {
    String doc = STR("<?xml version=\"1.0\"?>\n<!DOCTYPE x [ <!ENTITY e 'v'> ]>\n<!-- c <a> -->"
                     "<Root a='1' b=\"x > y\">\n  <Child Name=\"A&amp;B\"/>\n  <Text>Hi &lt;there&gt;</Text>"
                     "<Data><![CDATA[<raw>]]></Data></Root>");
    XmlParser p;
    xml_init(&p, doc);
    XmlToken t;
    String v;

    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_OPEN && t.name == STR("Root") && t.depth == 1);
    CHECK(xml_attr(t.attrs, STR("a"), &v) && v == STR("1"));
    CHECK(xml_attr(t.attrs, STR("b"), &v) && v == STR("x > y"));
    CHECK(!xml_attr(t.attrs, STR("c"), &v));

    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_OPEN && t.name == STR("Child") && t.depth == 2 && t.self_closing);
    CHECK(xml_attr(t.attrs, STR("Name"), &v));
    static u8 buffer[256];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "test");
    CHECK_STR(xml_decode(&arena, v), "A&B");
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_CLOSE && t.name == STR("Child") && t.depth == 2);

    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_OPEN && t.name == STR("Text"));
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_TEXT);
    CHECK_STR(xml_decode(&arena, t.text), "Hi <there>");
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_CLOSE);

    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_OPEN && t.name == STR("Data"));
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_TEXT && t.is_cdata && t.text == STR("<raw>"));
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_CLOSE && t.name == STR("Data"));
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_CLOSE && t.name == STR("Root") && t.depth == 1);
    CHECK(!xml_next(&p, &t) && t.kind == XML_TOKEN_EOF);
    CHECK(!p.error);

    CHECK_STR(xml_decode(&arena, STR("&#65;&#x42;&bogus;&")), "AB&bogus;&");
    CHECK_STR(xml_local_name(STR("ms:Project")), "Project");

    xml_init(&p, STR("<Root><Skip>ignored<Child attr='>'/>text<!-- <fake/> -->"
                     "<![CDATA[</Skip>]]></Skip><Keep/>tail</Root>"));
    CHECK(xml_next(&p, &t) && t.name == STR("Root"));
    CHECK(xml_next(&p, &t) && t.name == STR("Skip"));
    xml_skip_element(&p, &t);
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_OPEN && t.name == STR("Keep"));
    xml_skip_element(&p, &t);
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_TEXT && t.text == STR("tail"));
    CHECK(xml_next(&p, &t) && t.kind == XML_TOKEN_CLOSE && t.name == STR("Root"));
    CHECK(!xml_next(&p, &t) && !p.error);
}

static void test_xml_malformed_input_reports_error(void) {
    const char* bad[] = {
        "<Root><Child></Root",   // unterminated close tag
        "<Root a=\"1>",          // unterminated attribute
        "<Root>",                // truncated document
        "<Root><!-- never closed",
        "<>",
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        XmlParser p;
        xml_init(&p, str_cstr(bad[i]));
        XmlToken t;
        u32 guard = 0;
        while (xml_next(&p, &t) && guard < 100) ++guard;
        CHECK(t.kind == XML_TOKEN_ERROR);
        CHECK(guard < 100);
    }
    String doc = STR("<Root attr='text > value'>content</Root>");
    for (u32 length = 1; length < doc.len; ++length) {
        XmlParser p;
        xml_init(&p, str_prefix(doc, length));
        XmlToken t;
        while (xml_next(&p, &t)) {}
        CHECK(t.kind == XML_TOKEN_ERROR);
        xml_init(&p, str_prefix(doc, length));
        if (xml_next(&p, &t)) xml_skip_element(&p, &t);
        CHECK(p.error);
    }
}

static void test_xml_attribute_iteration_preserves_lookup(void) {
    String attrs = STR("  Include = 'a&amp;b.cpp' Unused=\"x > y\" Include='ignored' Link = \"shown.cpp\"  ");
    String rest = attrs;
    String name, value;
    CHECK(xml_next_attr(&rest, &name, &value) && name == STR("Include") && value == STR("a&amp;b.cpp"));
    CHECK(xml_next_attr(&rest, &name, &value) && name == STR("Unused") && value == STR("x > y"));
    CHECK(xml_next_attr(&rest, &name, &value) && name == STR("Include") && value == STR("ignored"));
    CHECK(xml_next_attr(&rest, &name, &value) && name == STR("Link") && value == STR("shown.cpp"));
    CHECK(!xml_next_attr(&rest, &name, &value));
    CHECK(!xml_next_attr(&rest, &name, &value));
    CHECK(xml_attr(attrs, STR("Include"), &value) && value == STR("a&amp;b.cpp"));
    CHECK(!xml_attr(attrs, STR("include"), &value));
    rest = STR("Missing Unquoted=x Include='unreachable'");
    CHECK(!xml_next_attr(&rest, &name, &value));
}

static void test_glob_matching(void) {
    CHECK(glob_match(STR("*.cs"), STR("Program.CS")));
    CHECK(!glob_match(STR("*.cs"), STR("Models\\User.cs")));     // '*' does not cross directories
    CHECK(glob_match(STR("**\\*.cs"), STR("Program.cs")));       // "**" matches zero directories
    CHECK(glob_match(STR("**/*.cs"), STR("a\\b\\c.cs")));
    CHECK(glob_match(STR("Generated\\**"), STR("Generated\\x\\y.cs")));
    CHECK(!glob_match(STR("Generated\\**"), STR("Other\\y.cs")));
    CHECK(glob_match(STR("file?.txt"), STR("file1.txt")));
    CHECK(!glob_match(STR("file?.txt"), STR("file10.txt")));
}

static void test_platform_delete_file(void) {
    Memory memory;
    CHECK(memory_init(&memory, memory_default_budget()));
    char path[64];
    snprintf(path, sizeof(path), "jooballin_delete_test_%d.tmp", (int)(platform_ticks() & 0xFFFF));
    FILE* f = fopen(path, "wb");
    CHECK(f != 0);
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    CHECK(platform_file_exists(&memory.scratch, str_cstr(path)));
    CHECK(platform_delete_file(&memory.scratch, str_cstr(path)));
    CHECK(!platform_file_exists(&memory.scratch, str_cstr(path)));
    CHECK(platform_delete_file(&memory.scratch, str_cstr(path))); // already gone
    CHECK(memory.scratch.used == 0);
    memory_shutdown(&memory);
}

static void test_platform_cpu_usage(void) {
    Memory memory;
    CHECK(memory_init(&memory, memory_default_budget()));
    PlatformCpuUsage before, after;
    memset(&before, 0, sizeof(before));
    memset(&after, 0, sizeof(after));
    CHECK(platform_cpu_usage(&memory.scratch, &before));
    // Spinning shows up as the process's CPU time. A busy machine gives the
    // thread less of the wall clock, so it spins until it does (or 2 s).
    volatile u64 spin = 0;
    u64 start = platform_ticks();
    b32 measured = 0;
    while (!measured && platform_ticks_to_ms(platform_ticks() - start) < 2000.0) {
        u64 slice = platform_ticks();
        while (platform_ticks_to_ms(platform_ticks() - slice) < 25.0) spin += 1;
        CHECK(platform_cpu_usage(&memory.scratch, &after));
        measured = after.process_ms >= before.process_ms + 20;
    }
    CHECK(measured);
    CHECK(after.antimalware_ms >= before.antimalware_ms);
#if !defined(_WIN32)
    CHECK(!after.antimalware_running && after.antimalware_ms == 0);
#endif
    CHECK(memory.scratch.used == 0 && !memory.scratch.overflowed);
    memory_shutdown(&memory);
}

struct JobTestData {
    volatile u32* hits;
    u32 index;
};

static void test_job_counts_hit(void* data, u32 worker) {
    (void)worker;
    JobTestData* job = (JobTestData*)data;
    atomic_add_u32(&job->hits[job->index], 1);
}

struct JobTestParent {
    JobTestData* children;
    u32 child_count;
};

static void test_job_spawns_children(void* data, u32 worker) {
    JobTestParent* parent = (JobTestParent*)data;
    JobCounter counter = {};
    for (u32 i = 0; i < parent->child_count; ++i) {
        jobs_submit(JOB_FINE, test_job_counts_hit, &parent->children[i], &counter, worker);
    }
    jobs_wait(&counter, worker, 1);
}

// Every submitted job, including jobs submitted by jobs, runs exactly once
// before the wait for it returns.
void test_jobs_run_every_job_once(Arena* arena) {
    const u32 parents = 64, children = 128;
    ArenaMark mark = arena_mark(arena);
    volatile u32* hits = (volatile u32*)ARENA_PUSH_ARRAY(arena, u32, parents * children);
    JobTestData* data = ARENA_PUSH_ARRAY(arena, JobTestData, parents * children);
    JobTestParent* parent = ARENA_PUSH_ARRAY(arena, JobTestParent, parents);
    CHECK(hits && data && parent);
    if (!hits || !data || !parent) return;
    JobCounter counter = {};
    for (u32 p = 0; p < parents; ++p) {
        for (u32 c = 0; c < children; ++c) {
            data[p * children + c].hits = hits;
            data[p * children + c].index = p * children + c;
        }
        parent[p].children = &data[p * children];
        parent[p].child_count = children;
        jobs_submit(JOB_COARSE, test_job_spawns_children, &parent[p], &counter, 0);
    }
    jobs_wait(&counter, 0, 0);
    CHECK(counter.pending == 0);
    u32 wrong = 0;
    for (u32 i = 0; i < parents * children; ++i) wrong += hits[i] != 1;
    CHECK(wrong == 0);
    arena_restore(mark);
}

void run_base_tests(void) {
    test_arena_alignment_and_overflow();
    test_chunked_arena_restore_reuses_chunks();
    test_memory_is_one_block_split_into_disjoint_arenas();
    test_string_and_path_helpers();
    test_natural_sort_order();
    test_strmap_matches_paths_like_windows();
    test_text_decoding();
    test_xml_tokens();
    test_xml_malformed_input_reports_error();
    test_xml_attribute_iteration_preserves_lookup();
    test_glob_matching();
    test_platform_delete_file();
    test_platform_cpu_usage();
}
