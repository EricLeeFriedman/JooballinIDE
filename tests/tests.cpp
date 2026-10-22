// tests.cpp - unit and integration tests for the JooballinIDE core.
//
// The tests describe what the product must do (open .sln/.slnx files and show
// everything a Solution Explorer would show, using only up-front memory, and
// never crash on bad input), not how the current code happens to work.
#include <stdio.h>
#include <stdlib.h>

#include "arena.h"
#include "hash.h"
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

static void test_memory_is_one_block_split_into_disjoint_arenas(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arenas[] = { &memory.permanent, &memory.files, &memory.strings, &memory.model,
                        &memory.tree, &memory.scratch, &memory.ui };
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
    const char utf16le[] = { (char)0xFF, (char)0xFE, 'A', 0, (char)0xE9, 0, (char)0x3D, (char)0xD8, (char)0x00, (char)0xDE };
    CHECK_STR(text_decode_to_utf8(&arena, str_make(utf16le, sizeof(utf16le))), "A\xC3\xA9\xF0\x9F\x98\x80");
    const char utf16be[] = { (char)0xFE, (char)0xFF, 0, '<', 0, 'P' };
    CHECK_STR(text_decode_to_utf8(&arena, str_make(utf16be, sizeof(utf16be))), "<P");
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

int main(void) {
    test_arena_alignment_and_overflow();
    test_memory_is_one_block_split_into_disjoint_arenas();
    test_string_and_path_helpers();
    test_natural_sort_order();
    test_strmap_matches_paths_like_windows();
    test_text_decoding();
    test_xml_tokens();
    test_xml_malformed_input_reports_error();
    test_glob_matching();
    test_sln_parsing();
    test_slnx_parsing();
    test_capacity_limits_truncate_instead_of_crashing();
    test_load_sample_sln();
    test_load_sample_slnx();
    test_reloading_reuses_the_same_memory();
    test_missing_solution_file();
    test_parsers_survive_corrupted_input();

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
