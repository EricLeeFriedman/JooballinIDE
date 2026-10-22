// tests.cpp - unit and integration tests for the JooballinIDE core.
//
// The tests describe what the product must do (open .sln/.slnx files and show
// everything a Solution Explorer would show, using only up-front memory, and
// never crash on bad input), not how the current code happens to work.
#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "arena.h"
#include "hash.h"
#include "jobs.h"
#include "memory.h"
#include "platform.h"
#include "solution.h"
#include "text.h"
#include "tree.h"
#include "xml.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                             \
    } while (0)

#define CHECK_STR(actual, expected)                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        String a_ = (actual);                                                         \
        String e_ = STR(expected);                                                    \
        if (a_ != e_) {                                                               \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK_STR failed: %s == \"%.*s\", expected \"%s\"\n",      \
                   __FILE__, __LINE__, #actual, (int)a_.len, a_.data, expected);      \
        }                                                                             \
    } while (0)

static MemoryBudget test_budget(void) {
    MemoryBudget b;
    b.permanent = MB(1);
    b.files = MB(16);
    b.strings = MB(8);
    b.model = MB(16);
    b.tree = MB(8);
    b.scratch = MB(16);
    b.ui = MB(1);
    b.search = MB(64);
    return b;
}

static SolutionCapacity test_capacity(void) {
    SolutionCapacity c;
    c.folders = 256;
    c.files = 256;
    c.configs = 64;
    c.projects = 256;
    c.items = 4096;
    c.references = 1024;
    c.targets = 1024;
    c.project_configs = 1024;
    c.properties = 1024;
    c.diagnostics = 256;
    return c;
}

static String data_path(Arena* arena, const char* rel) {
    return path_join_normalize(arena, str_cstr(JOOBALLIN_TEST_DATA_DIR), str_cstr(rel), PATH_SEP);
}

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

// ---------------------------------------------------------------------------
// Solution parsing from memory

struct Fixture {
    Memory   memory;
    Solution sol;
};

static b32 fixture_begin(Fixture* f, SolutionCapacity capacity) {
    if (!memory_init(&f->memory, test_budget())) return 0;
    if (!solution_init(&f->sol, &f->memory.model, capacity)) return 0;
    f->sol.dir = STR("/base");
    f->sol.path = STR("/base/Test.sln");
    f->sol.name = STR("Test");
    return 1;
}

static u32 find_project(Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static u32 find_folder(Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->folder_count; ++i) {
        if (sol->folders[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static void test_sln_parsing(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    String text = STR(
        "\r\nMicrosoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Outer\", \"Outer\", \"{F1}\"\r\n"
        "\tProjectSection(SolutionItems) = preProject\r\n"
        "\t\tdocs\\notes.md = docs\\notes.md\r\n"
        "\tEndProjectSection\r\n"
        "EndProject\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Inner\", \"Inner\", \"{F2}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Native\", \"native\\Native.vcxproj\", \"{P1}\"\r\n"
        "\tProjectSection(ProjectDependencies) = postProject\r\n"
        "\t\t{P2} = {P2}\r\n"
        "\tEndProjectSection\r\n"
        "EndProject\r\n"
        "Project(\"{9A19103F-16F7-4668-BE54-9A1E7A4F7556}\") = \"Managed\", \"managed\\Managed.csproj\", \"{P2}\"\r\n"
        "EndProject\r\n"
        "Project(\"{garbage\r\n"
        "Global\r\n"
        "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\r\n"
        "\t\tDebug|x64 = Debug|x64\r\n"
        "\t\tRelease|ARM64 = Release|ARM64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(NestedProjects) = preSolution\r\n"
        "\t\t{F2} = {F1}\r\n"
        "\t\t{p1} = {f2}\r\n"           // GUIDs are case-insensitive
        "\t\t{F1} = {F2}\r\n"           // would create a cycle: must be ignored
        "\t\t{P2} = {UNKNOWN}\r\n"
        "\tEndGlobalSection\r\n"
        "EndGlobal\r\n");
    solution_parse_sln(&f.sol, &f.memory, text);
    Solution* sol = &f.sol;

    CHECK(sol->folder_count == 2);
    CHECK(sol->project_count == 2);
    u32 outer = find_folder(sol, "Outer");
    u32 inner = find_folder(sol, "Inner");
    u32 native = find_project(sol, "Native");
    u32 managed = find_project(sol, "Managed");
    CHECK(outer != INVALID_INDEX && inner != INVALID_INDEX && native != INVALID_INDEX && managed != INVALID_INDEX);
    if (outer != INVALID_INDEX && inner != INVALID_INDEX && native != INVALID_INDEX && managed != INVALID_INDEX) {
        CHECK(sol->folders[outer].parent_folder == INVALID_INDEX);
        CHECK(sol->folders[inner].parent_folder == outer);
        CHECK(sol->projects[native].parent_folder == inner);
        CHECK(sol->projects[managed].parent_folder == INVALID_INDEX);
        CHECK(sol->projects[native].kind == PROJECT_KIND_CPP);
        CHECK(sol->projects[managed].kind == PROJECT_KIND_CSHARP);
        // Absolute paths use the native separator.
#if defined(_WIN32)
        CHECK_STR(sol->projects[native].abs_path, "\\base\\native\\Native.vcxproj");
#else
        CHECK_STR(sol->projects[native].abs_path, "/base/native/Native.vcxproj");
#endif
    }
    CHECK(sol->file_count == 1);
    if (sol->file_count == 1) {
        CHECK_STR(sol->files[0].path, "docs\\notes.md");
        CHECK(sol->files[0].parent_folder == outer);
    }
    CHECK(sol->config_count == 2);
    if (sol->config_count == 2) {
        CHECK_STR(sol->configs[0].configuration, "Debug");
        CHECK_STR(sol->configs[0].platform, "x64");
        CHECK_STR(sol->configs[1].platform, "ARM64");
    }
    // The malformed project line, the cycle and the unknown parent are reported.
    CHECK(sol->diagnostic_count >= 3);
    memory_shutdown(&f.memory);
}

static void test_slnx_parsing(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    String text = STR(
        "\xEF\xBB\xBF"
        "<Solution>\n"
        "  <Folder Name=\"/a/b/c/\">\n"
        "    <Project Path=\"a\\b\\c\\Deep.csproj\" />\n"
        "    <File Path=\"a/notes.txt\" />\n"
        "  </Folder>\n"
        "  <Folder Name=\"/a/\" />\n"
        "  <Project Path=\"Root.vcxproj\" DisplayName=\"Pretty Root\">\n"
        "    <Platform Project=\"x64\" />\n"
        "  </Project>\n"
        "  <Properties Name=\"Visual Studio\"><Property Name=\"OpenWith\" Value=\"17\" /></Properties>\n"
        "</Solution>\n");
    // The BOM is handled by the loader; strip it like solution_load does.
    solution_parse_slnx(&f.sol, &f.memory, text_decode_to_utf8(&f.memory.files, text));
    Solution* sol = &f.sol;

    CHECK(sol->folder_count == 3); // a, b, c created once each
    u32 a = find_folder(sol, "a");
    u32 b = find_folder(sol, "b");
    u32 c = find_folder(sol, "c");
    CHECK(a != INVALID_INDEX && b != INVALID_INDEX && c != INVALID_INDEX);
    if (a != INVALID_INDEX && b != INVALID_INDEX && c != INVALID_INDEX) {
        CHECK(sol->folders[a].parent_folder == INVALID_INDEX);
        CHECK(sol->folders[b].parent_folder == a);
        CHECK(sol->folders[c].parent_folder == b);
    }
    u32 deep = find_project(sol, "Deep");
    u32 root = find_project(sol, "Pretty Root");
    CHECK(deep != INVALID_INDEX && root != INVALID_INDEX);
    if (deep != INVALID_INDEX) CHECK(sol->projects[deep].parent_folder == c);
    if (root != INVALID_INDEX) CHECK(sol->projects[root].parent_folder == INVALID_INDEX);
    CHECK(sol->file_count == 1 && sol->files[0].parent_folder == c);

    // No <Configurations>: Visual Studio's defaults apply.
    CHECK(sol->config_count == 2);
    if (sol->config_count == 2) {
        CHECK_STR(sol->configs[0].configuration, "Debug");
        CHECK_STR(sol->configs[1].configuration, "Release");
        CHECK_STR(sol->configs[0].platform, "Any CPU");
    }
    CHECK(sol->diagnostic_count == 0);
    memory_shutdown(&f.memory);
}

static void test_capacity_limits_truncate_instead_of_crashing(void) {
    SolutionCapacity capacity = test_capacity();
    capacity.projects = 2;
    capacity.diagnostics = 1;
    Fixture f;
    CHECK(fixture_begin(&f, capacity));
    String text = STR(
        "<Solution>"
        "<Project Path=\"1.csproj\"/><Project Path=\"2.csproj\"/><Project Path=\"3.csproj\"/><Project Path=\"4.csproj\"/>"
        "</Solution>");
    solution_parse_slnx(&f.sol, &f.memory, text);
    CHECK(f.sol.project_count == 2);
    CHECK(f.sol.truncated);
    memory_shutdown(&f.memory);
}

// ---------------------------------------------------------------------------
// Full load of the sample solution on disk

static u32 child(Tree* tree, u32 parent, const char* label) {
    if (parent == INVALID_INDEX) return INVALID_INDEX;
    return tree_find_child(tree, parent, str_cstr(label));
}

// Writes the labels of the children of `node` separated by '|' into `out`.
static void child_labels(Tree* tree, u32 node, char* out, u32 cap) {
    u32 len = 0;
    out[0] = 0;
    if (node == INVALID_INDEX) return;
    for (u32 c = tree->nodes[node].first_child; c != INVALID_INDEX; c = tree->nodes[c].next_sibling) {
        String l = tree->nodes[c].label;
        if (len + l.len + 2 >= cap) break;
        if (len) out[len++] = '|';
        memcpy(out + len, l.data, l.len);
        len += l.len;
        out[len] = 0;
    }
}

#define CHECK_CHILDREN(tree, node, expected)                                              \
    do {                                                                                  \
        char buf_[2048];                                                                  \
        child_labels((tree), (node), buf_, sizeof(buf_));                                 \
        ++g_checks;                                                                       \
        if (strcmp(buf_, (expected)) != 0) {                                              \
            ++g_failures;                                                                 \
            printf("%s:%d: children mismatch\n  actual:   %s\n  expected: %s\n",          \
                   __FILE__, __LINE__, buf_, (expected));                                 \
        }                                                                                 \
    } while (0)

static void check_sample_tree(Tree* tree, Solution* sol) {
    CHECK(tree->count > 0);
    if (tree->count == 0) return;
    u32 root = 0;
    CHECK(tree->nodes[root].kind == NODE_SOLUTION);
    CHECK_STR(tree->nodes[root].label, "Solution 'Sample' (3 of 4 projects)");
    CHECK_CHILDREN(tree, root, "Solution Configurations|Solution Items|src|Missing (unavailable)|Load Warnings (1)");
    CHECK_CHILDREN(tree, child(tree, root, "Solution Configurations"), "Debug|x64|Release|x64");
    CHECK_CHILDREN(tree, child(tree, root, "Solution Items"), ".editorconfig|README.md");

    u32 src = child(tree, root, "src");
    CHECK(src != INVALID_INDEX && tree->nodes[src].kind == NODE_SOLUTION_FOLDER);
    CHECK_CHILDREN(tree, src, "Libraries|App|Legacy");

    // Visual C++ project: virtual folders come from the .filters file.
    u32 engine = child(tree, child(tree, src, "Libraries"), "Engine");
    CHECK(engine != INVALID_INDEX && tree->nodes[engine].kind == NODE_PROJECT);
    CHECK_CHILDREN(tree, engine, "Configurations|Project Properties|Targets|Header Files|Resource Files|Source Files|readme.txt");
    CHECK_CHILDREN(tree, child(tree, engine, "Configurations"), "Debug|x64|Release|x64");
    CHECK_CHILDREN(tree, child(tree, engine, "Targets"), "GenerateVersion (before ClCompile)");
    CHECK_CHILDREN(tree, child(tree, engine, "Project Properties"),
                   "ProjectGuid = {AAAAAAAA-0000-0000-0000-000000000001}|RootNamespace = Engine|"
                   "ConfigurationType = StaticLibrary|PlatformToolset = v143");
    u32 source_files = child(tree, engine, "Source Files");
    CHECK_CHILDREN(tree, source_files, "Math|Engine.cpp");
    CHECK_CHILDREN(tree, child(tree, source_files, "Math"), "Vector.cpp");
    CHECK_CHILDREN(tree, child(tree, engine, "Header Files"), "Engine.h|Vector.h");
    CHECK_CHILDREN(tree, child(tree, engine, "Resource Files"), "");

    // SDK-style C# project: implicit files from disk, minus bin/obj/hidden/removed.
    u32 app = child(tree, src, "App");
    CHECK(app != INVALID_INDEX);
    CHECK_CHILDREN(tree, app, "References|Configurations|Project Properties|Targets|Empty|Linked|Models|appsettings.json|Program.cs");
    CHECK_CHILDREN(tree, child(tree, app, "References"), "Legacy|Newtonsoft.Json (13.0.3)|Serilog (3.1.1)");
    CHECK_CHILDREN(tree, child(tree, app, "Configurations"), "Debug|AnyCPU|Release|AnyCPU");
    CHECK_CHILDREN(tree, child(tree, app, "Project Properties"),
                   "Sdk = Microsoft.NET.Sdk|OutputType = Exe|TargetFramework = net8.0|Nullable = enable");
    CHECK_CHILDREN(tree, child(tree, app, "Targets"), "PrintMessage (after Build)");
    CHECK_CHILDREN(tree, child(tree, app, "Models"), "Order.cs|User.cs");
    CHECK_CHILDREN(tree, child(tree, app, "Linked"), "Shared.txt");
    CHECK_CHILDREN(tree, child(tree, app, "Empty"), "");

    // Linked file resolves to the real file outside the project directory.
    u32 shared = child(tree, child(tree, app, "Linked"), "Shared.txt");
    String shared_path = tree_node_path(tree, sol, shared);
    String expected_suffix = PATH_SEP == '\\' ? STR("Sample\\shared\\Shared.txt") : STR("Sample/shared/Shared.txt");
    CHECK(str_ends_with_nocase(shared_path, expected_suffix));

    // Classic C# project: explicit items, wildcards, escaped names, conditions.
    u32 legacy = child(tree, src, "Legacy");
    CHECK_CHILDREN(tree, legacy, "References|Configurations|Project Properties|Images|Properties|Class 10.cs|Class1.cs|Class2.cs");
    CHECK_CHILDREN(tree, child(tree, legacy, "References"), "System|System.Xml");
    CHECK_CHILDREN(tree, child(tree, legacy, "Configurations"), "Debug|AnyCPU|Release|AnyCPU");
    CHECK_CHILDREN(tree, child(tree, legacy, "Images"), "a.png|b.png");
    CHECK_CHILDREN(tree, child(tree, legacy, "Properties"), "AssemblyInfo.cs");

    u32 missing = child(tree, root, "Missing (unavailable)");
    CHECK(missing != INVALID_INDEX && tree->nodes[missing].kind == NODE_PROJECT_UNAVAILABLE);
    CHECK(missing != INVALID_INDEX && tree->nodes[missing].child_count == 1);

    CHECK(tree->loaded_projects == 3);
    // 2 solution items + Engine 5 + App 5 + Legacy 6
    CHECK(tree->file_count == 18);
}

static void test_load_sample_sln(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Solution sol;
    String path = data_path(&memory.permanent, "Sample/Sample.sln");
    CHECK(solution_load(&memory, path, test_capacity(), &sol));
    CHECK(sol.format == SOLUTION_FORMAT_SLN);
    CHECK(!sol.truncated);
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    check_sample_tree(&tree, &sol);
    memory_shutdown(&memory);
}

static void test_load_sample_slnx(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Solution sol;
    String path = data_path(&memory.permanent, "Sample/Sample.slnx");
    CHECK(solution_load(&memory, path, test_capacity(), &sol));
    CHECK(sol.format == SOLUTION_FORMAT_SLNX);
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    // The .slnx describes the same solution, so the explorer must look the same.
    check_sample_tree(&tree, &sol);
    memory_shutdown(&memory);
}

static void test_reloading_reuses_the_same_memory(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    String path = data_path(&memory.permanent, "Sample/Sample.sln");
    u64 first_used = 0;
    for (u32 i = 0; i < 5; ++i) {
        memory_reset_solution(&memory);
        Solution sol;
        CHECK(solution_load(&memory, path, test_capacity(), &sol));
        Tree tree;
        CHECK(tree_build(&tree, &sol, &memory));
        u64 used = memory.files.used + memory.strings.used + memory.model.used + memory.tree.used;
        if (i == 0) first_used = used;
        CHECK(used == first_used); // no leaks or growth across reloads
    }
    memory_shutdown(&memory);
}

static void test_missing_solution_file(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Solution sol;
    String path = data_path(&memory.permanent, "does_not_exist.sln");
    CHECK(!solution_load(&memory, path, test_capacity(), &sol));
    memory_shutdown(&memory);
}

static void test_project_item_paths_and_attribute_precedence(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    String dirs[] = { STR("/base/src"), STR("/"), STR("C:"), STR("C:\\src"),
                      STR("//server/share"), STR("relative/../src"),
                      STR(PATH_SEP_STR "base" PATH_SEP_STR "src"),
                      STR("C:" PATH_SEP_STR "src" PATH_SEP_STR "nested"),
                      STR("\\\\server\\share\\Intermediate\\ProjectFiles"), STR("relative/src/nested") };
    String paths[] = { STR("Source\\File.cpp"), STR("./Local.cpp"), STR("../Shared.cpp"),
                       STR("a//Repeated.cpp"), STR("Trailing/"), STR("a/../Other.cpp"),
                       STR("/absolute/File.cpp"), STR("D:\\elsewhere\\File.cpp"),
                       STR("nested/./File.cpp"), STR("dots.../File.cpp"),
                       STR("../../Source/Runtime/Parent.cpp"), STR("../../../Engine/Source/Deep.cpp"),
                       STR("../../../../../../AboveRoot.cpp"), STR(".././Complex.cpp"),
                       STR("../a/../Nested.cpp"), STR("..//RepeatedParent.cpp"), STR("../"),
                       STR("../../Drive:C.cpp"), STR("../../..hidden/Hidden.cpp") };
    for (u32 d = 0; d < ARRAY_COUNT(dirs); ++d) {
        u32 p = solution_add_project(&f.sol, &f.memory, STR("Paths"), STR("Paths.csproj"),
                                     STR(""), STR(""), INVALID_INDEX);
        f.sol.projects[p].dir = dirs[d];
        String xml = STR("<Project><ItemGroup>");
        for (u32 i = 0; i < ARRAY_COUNT(paths); ++i) {
            char item[256];
            int len = snprintf(item, sizeof(item), "<None Include='%.*s'/>", (int)paths[i].len, paths[i].data);
            CHECK(len > 0 && (u32)len < sizeof(item));
            xml = str_concat(&f.memory.files, xml, str_cstr(item));
        }
        xml = str_concat(&f.memory.files, xml, STR(
            "<None Link='Linked/First.cpp' Include='Encoded%20&amp;Name.cpp' Include='ignored.cpp'/>"
            "<PackageReference VersionOverride='fallback' Include='PackageA' Version='primary'/>"
            "<PackageReference Version='' Include='PackageB' VersionOverride='fallback'/>"
            "<PackageReference Include='PackageC' Version='attribute'><Version>child</Version></PackageReference>"
            "</ItemGroup></Project>"));
        project_parse(&f.sol, &f.memory, p, xml);
        Project* project = &f.sol.projects[p];
        CHECK(project->load_error.len == 0);
        CHECK(project->item_count == ARRAY_COUNT(paths) + 1);
        for (u32 i = 0; i < ARRAY_COUNT(paths) && i < project->item_count; ++i) {
            ArenaMark mark = arena_mark(&f.memory.scratch);
            String expected = path_join_normalize(&f.memory.scratch, dirs[d], paths[i], PATH_SEP);
            ProjectItem* item = &f.sol.items[project->first_item + i];
            CHECK(item->include == paths[i]);
            CHECK(item->abs_path == expected);
            CHECK(item->abs_path.data[item->abs_path.len] == 0);
            arena_restore(mark);
        }
        CHECK_STR(f.sol.items[project->first_item + ARRAY_COUNT(paths)].include, "Encoded &Name.cpp");
        CHECK_STR(f.sol.items[project->first_item + ARRAY_COUNT(paths)].virtual_dir, "Linked");
        CHECK(project->reference_count == 3);
        CHECK_STR(f.sol.references[project->first_reference].detail, "primary");
        CHECK_STR(f.sol.references[project->first_reference + 1].detail, "fallback");
        CHECK_STR(f.sol.references[project->first_reference + 2].detail, "child");
    }
    CHECK(!f.sol.truncated);
    memory_shutdown(&f.memory);
}

static b32 test_make_directory(const char* path) {
#if defined(_WIN32)
    return _mkdir(path) == 0;
#else
    return mkdir(path, 0700) == 0;
#endif
}

static void test_remove_directory(const char* path) {
#if defined(_WIN32)
    CHECK(_rmdir(path) == 0);
#else
    CHECK(rmdir(path) == 0);
#endif
}

static void test_large_solution_keeps_all_files_filters_configs_and_implicit_items(void) {
    const u32 projects = 8;
    const u32 files = 2048;
    const u32 configs = 128;
    const u32 implicit_files = 256;
    const char* platforms[] = { "x64", "Win64", "ARM64" };
    const char* upper_platforms[] = { "X64", "WIN64", "ARM64" };
    char dir[128], path[256];
    snprintf(dir, sizeof(dir), "jooballin_core_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    const char* native_dirs[] = { "Engine", "Engine/Intermediate", "Engine/Intermediate/ProjectFiles" };
    for (u32 i = 0; i < ARRAY_COUNT(native_dirs); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, native_dirs[i]);
        CHECK(test_make_directory(path));
    }
    snprintf(path, sizeof(path), "%s/Engine/Intermediate/ProjectFiles/Core.vcxproj", dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) { test_remove_directory(dir); return; }
    fputs("<Project><ItemGroup>\n", file);
    for (u32 c = 0; c < configs; ++c) {
        fprintf(file, "<ProjectConfiguration Include='Config%u|%s'/>\n", c, platforms[c % 3]);
    }
    for (u32 i = 0; i < files; ++i) {
        const char* prefix = i % 2 ? "..\\..\\Source" : "..\\..\\..\\Engine\\Source";
        fprintf(file, "<ClCompile Include='%s\\Module%u\\File%u.cpp' Ignored='a &gt; b'/>\n", prefix, i % 16, i);
    }
    fputs("</ItemGroup>\n", file);
    // Conditions rediscover the same configurations with different casing.
    for (u32 repeat = 0; repeat < 4; ++repeat) {
        for (u32 c = 0; c < configs; ++c) {
            fprintf(file, "<PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='CONFIG%u|%s'\">"
                          "<NMakeOutput>unused</NMakeOutput></PropertyGroup>\n", c, upper_platforms[c % 3]);
        }
    }
    fputs("<Target Name='BuildAll'/></Project>", file);
    CHECK(fclose(file) == 0);
    snprintf(path, sizeof(path), "%s/Engine/Intermediate/ProjectFiles/Core.vcxproj.filters", dir);
    file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) return;
    fputs("<Project><ItemGroup>", file);
    for (u32 i = 0; i < files; ++i) {
        const char* prefix = i % 2 ? "../../source" : "../../../engine/source";
        fprintf(file, "<ClCompile Include='%s/Module%u/File%u.CPP'><Filter>Source Files\\Module%u</Filter></ClCompile>\n",
                prefix, i % 16, i, i % 16);
    }
    fputs("<ClCompile Include='..\\..\\..\\Engine\\Source\\Module0\\File0.cpp'><Filter>Ignored duplicate</Filter></ClCompile>"
          "<Filter Include='Empty Filter'/></ItemGroup></Project>", file);
    CHECK(fclose(file) == 0);
    snprintf(path, sizeof(path), "%s/Managed", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Managed/Files", dir);
    CHECK(test_make_directory(path));
    for (u32 i = 0; i < implicit_files; ++i) {
        snprintf(path, sizeof(path), "%s/Managed/Files/File%u.%s", dir, i, i % 2 ? "cs" : "txt");
        file = fopen(path, "wb");
        CHECK(file != 0);
        if (file) CHECK(fclose(file) == 0);
    }
    snprintf(path, sizeof(path), "%s/Managed/Managed.csproj", dir);
    file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) return;
    fputs("<Project Sdk='Microsoft.NET.Sdk'><ItemGroup>"
          "<Compile Remove='Files\\File1.cs'/><Compile Include='Files\\File1.cs'/>"
          "</ItemGroup></Project>", file);
    CHECK(fclose(file) == 0);
    snprintf(path, sizeof(path), "%s/Large.sln", dir);
    file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) return;
    fputs("Microsoft Visual Studio Solution File, Format Version 12.00\n"
          "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Native\", \"Native\", \"{F}\"\nEndProject\n", file);
    for (u32 p = 0; p < projects; ++p) {
        fprintf(file, "Project(\"{TYPE}\") = \"Native%u\", \"Engine/Intermediate/ProjectFiles/Core.vcxproj\", \"{P%u}\"\nEndProject\n", p, p);
    }
    fputs("Project(\"{TYPE}\") = \"Managed\", \"Managed/Managed.csproj\", \"{M}\"\nEndProject\n"
          "Global\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n", file);
    for (u32 c = 0; c < configs; ++c) fprintf(file, "Config%u|%s = Config%u|%s\n", c, platforms[c % 3], c, platforms[c % 3]);
    fputs("EndGlobalSection\nGlobalSection(ProjectConfigurationPlatforms) = postSolution\n", file);
    for (u32 p = 0; p < projects; ++p) {
        for (u32 c = 0; c < configs; ++c) {
            fprintf(file, "{P%u}.Config%u|x64.ActiveCfg = Config%u|x64\n"
                          "{P%u}.Config%u|x64.Build.0 = Config%u|x64\n", p, c, c, p, c, c);
        }
    }
    fputs("EndGlobalSection\nGlobalSection(NestedProjects) = preSolution\n", file);
    for (u32 p = 0; p < projects; ++p) fprintf(file, "{P%u} = {F}\n", p);
    fputs("EndGlobalSection\nEndGlobal\n", file);
    CHECK(fclose(file) == 0);

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    SolutionCapacity capacity = test_capacity();
    capacity.items = projects * (files + 1) + implicit_files;
    capacity.configs = configs;
    capacity.project_configs = projects * configs + 2;
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    Solution sol;
    CHECK(solution_load(&memory, solution_path, capacity, &sol));
    CHECK(!sol.truncated && sol.diagnostic_count == 0);
    CHECK(!memory.files.overflowed && !memory.strings.overflowed && !memory.scratch.overflowed);
    CHECK(sol.project_count == projects + 1);
    CHECK(sol.config_count == configs);
    CHECK(sol.item_count == capacity.items);
    for (u32 p = 0; p < projects; ++p) {
        Project* project = &sol.projects[p];
        CHECK(project->load_error.len == 0 && (project->flags & PROJECT_FLAG_HAS_FILTERS));
        CHECK(project->parent_folder == 0);
        CHECK(project->item_count == files + 1);
        CHECK(project->config_count == configs && project->target_count == 1);
        for (u32 c = 0; c < configs; ++c) {
            char config[32];
            snprintf(config, sizeof(config), "Config%u", c);
            CHECK(sol.project_configs[project->first_config + c].configuration == str_cstr(config));
            CHECK(sol.project_configs[project->first_config + c].platform == str_cstr(platforms[c % 3]));
        }
        for (u32 i = 0; i < files; ++i) {
            char include[96], filter[64];
            const char* prefix = i % 2 ? "..\\..\\Source" : "..\\..\\..\\Engine\\Source";
            snprintf(include, sizeof(include), "%s\\Module%u\\File%u.cpp", prefix, i % 16, i);
            snprintf(filter, sizeof(filter), "Source Files\\Module%u", i % 16);
            ProjectItem* item = &sol.items[project->first_item + i];
            CHECK(item->include == str_cstr(include));
            CHECK(item->virtual_dir == str_cstr(filter));
            CHECK(item->flags == 0);
        }
        CHECK_STR(sol.items[project->first_item + files].virtual_dir, "Empty Filter");
        CHECK(sol.items[project->first_item + files].flags & ITEM_FLAG_FOLDER);
    }
    Project* managed = &sol.projects[projects];
    CHECK(managed->item_count == implicit_files);
    u32 compile = 0, none = 0;
    for (u32 i = managed->first_item; i < managed->first_item + managed->item_count; ++i) {
        CHECK(!(sol.items[i].flags & ITEM_FLAG_REMOVED));
        CHECK_STR(sol.items[i].virtual_dir, "Files");
        compile += sol.items[i].item_type == STR("Compile");
        none += sol.items[i].item_type == STR("None");
    }
    CHECK(compile == implicit_files / 2 && none == implicit_files / 2);
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    CHECK(tree.file_count == projects * files + implicit_files);
    CHECK(tree.loaded_projects == projects + 1);
    for (u32 p = 0; p < projects; ++p) {
        char name[32];
        snprintf(name, sizeof(name), "Native%u", p);
        u32 node = child(&tree, child(&tree, 0, "Native"), name);
        CHECK(node != INVALID_INDEX);
        CHECK(child(&tree, node, "Empty Filter") != INVALID_INDEX);
    }
    memory_reset_solution(&memory);
    CHECK(solution_init(&sol, &memory.model, capacity));
    String text;
    CHECK(platform_read_file(&memory.files, &memory.scratch, solution_path, &text));
    // Thousands of build mappings must not consume the nesting-pair budget.
    memory.scratch.capacity = KB(16);
    solution_parse_sln(&sol, &memory, text);
    CHECK(!memory.scratch.overflowed);
    CHECK(sol.project_count == projects + 1 && sol.config_count == configs);
    for (u32 p = 0; p < projects; ++p) CHECK(sol.projects[p].parent_folder == 0);
    memory_shutdown(&memory);

    const char* generated[] = { "Engine/Intermediate/ProjectFiles/Core.vcxproj",
                               "Engine/Intermediate/ProjectFiles/Core.vcxproj.filters",
                               "Large.sln", "Managed/Managed.csproj" };
    for (u32 i = 0; i < ARRAY_COUNT(generated); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, generated[i]);
        CHECK(remove(path) == 0);
    }
    for (u32 i = 0; i < implicit_files; ++i) {
        snprintf(path, sizeof(path), "%s/Managed/Files/File%u.%s", dir, i, i % 2 ? "cs" : "txt");
        CHECK(remove(path) == 0);
    }
    snprintf(path, sizeof(path), "%s/Managed/Files", dir);
    test_remove_directory(path);
    snprintf(path, sizeof(path), "%s/Managed", dir);
    test_remove_directory(path);
    for (u32 i = ARRAY_COUNT(native_dirs); i > 0; --i) {
        snprintf(path, sizeof(path), "%s/%s", dir, native_dirs[i - 1]);
        test_remove_directory(path);
    }
    test_remove_directory(dir);
}

// Feeds truncated and corrupted variants of real files to every parser. The
// requirement is stability: no crash, no hang, no out-of-bounds access.
static void test_parsers_survive_corrupted_input(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    const char* files[] = { "Sample/Sample.sln", "Sample/Sample.slnx", "Sample/src/App/App.csproj",
                            "Sample/src/Engine/Engine.vcxproj" };
    u32 seed = 12345;
    for (u32 f = 0; f < ARRAY_COUNT(files); ++f) {
        memory_reset_solution(&memory);
        arena_reset(&memory.permanent);
        String path = data_path(&memory.permanent, files[f]);
        String original;
        CHECK(platform_read_file(&memory.permanent, &memory.scratch, path, &original));
        char* copy = (char*)arena_push(&memory.permanent, original.len + 1, 1);
        for (u32 iteration = 0; copy && iteration < 300; ++iteration) {
            memcpy(copy, original.data, original.len);
            u32 len = original.len;
            if (iteration % 3 == 0) {
                seed = seed * 1103515245u + 12345u;
                len = (seed >> 8) % (original.len + 1);
            } else {
                for (u32 k = 0; k < 8; ++k) {
                    seed = seed * 1103515245u + 12345u;
                    u32 at = (seed >> 8) % original.len;
                    seed = seed * 1103515245u + 12345u;
                    const char specials[] = "<>/\"'=&;!?-[]\n|{}%*$";
                    copy[at] = (iteration & 1) ? specials[(seed >> 8) % (sizeof(specials) - 1)] : (char)(seed >> 16);
                }
            }
            String text = str_make(copy, len);
            memory_reset_solution(&memory);
            Solution sol;
            if (!solution_init(&sol, &memory.model, test_capacity())) break;
            sol.dir = path_directory(path);
            sol.path = path;
            sol.name = STR("Fuzz");
            if (f == 0) solution_parse_sln(&sol, &memory, text);
            else if (f == 1) solution_parse_slnx(&sol, &memory, text);
            else {
                u32 project = solution_add_project(&sol, &memory, STR("Fuzz"), path_file_name(path), STR(""), STR(""), INVALID_INDEX);
                CHECK(project != INVALID_INDEX);
                if (project != INVALID_INDEX) project_parse(&sol, &memory, project, text);
            }
            Tree tree;
            CHECK(tree_build(&tree, &sol, &memory));
            XmlParser parser;
            xml_init(&parser, text);
            XmlToken token;
            u32 guard = 0;
            while (xml_next(&parser, &token) && guard < 1000000) ++guard;
            CHECK(guard < 1000000);
        }
    }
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
static void test_jobs_run_every_job_once(Arena* arena) {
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

int main(void) {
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
    test_sln_parsing();
    test_slnx_parsing();
    test_capacity_limits_truncate_instead_of_crashing();
    test_load_sample_sln();
    test_load_sample_slnx();
    test_reloading_reuses_the_same_memory();
    test_missing_solution_file();
    test_project_item_paths_and_attribute_precedence();
    test_large_solution_keeps_all_files_filters_configs_and_implicit_items();
    test_parsers_survive_corrupted_input();

    // Loading with worker threads must produce exactly the same solutions.
    Memory jobs_memory;
    MemoryBudget jobs_budget = test_budget();
    jobs_budget.permanent = MB(4); // job queues
    CHECK(memory_init(&jobs_memory, jobs_budget));
    CHECK(jobs_init(&jobs_memory.permanent, 4) == 4);
    test_jobs_run_every_job_once(&jobs_memory.scratch);
    test_load_sample_sln();
    test_load_sample_slnx();
    test_project_item_paths_and_attribute_precedence();
    test_large_solution_keeps_all_files_filters_configs_and_implicit_items();
    jobs_shutdown();
    memory_shutdown(&jobs_memory);

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
