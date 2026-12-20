// tests.cpp - unit and integration tests for the JooballinIDE core.
//
// The tests describe what the product must do (open .sln/.slnx files and show
// everything a Solution Explorer would show, using only up-front memory, and
// never crash on bad input), not how the current code happens to work.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#if defined(_WIN32)
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/utime.h>
#else
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

#include "base/arena.h"
#include "ide/exclusions.h"
#include "base/hash.h"
#include "base/jobs.h"
#include "base/memory.h"
#include "base/platform.h"
#include "code/search.h"
#include "solution/solution.h"
#include "code/symbols.h"
#include "code/syntax.h"
#include "base/text.h"
#include "solution/tree.h"
#include "base/xml.h"
#include "ide/explorer.h"
#include "ide/workspace.h"
#include "code/finder.h"
#include "code/editor.h"
#include "code/rename.h"
#include "ide/rename_files.h"
#include "code/symbol_colors.h"
#include "code/completion.h"
#include "ui/dock.h"
#include "ide/build.h"
#include "ide/debugger.h"
#include "ide/scaffold.h"
#include "ide/git_publish.h"
#include "code/dotnet.h"
#include "render/draw.h"
#include "ide/reveal.h"
#include "ide/source_watch.h"
#include "ide/jumplist.h"
#include "ide/terminal.h"
#include "ide/watch.h"
#include "ide/git.h"
#include "ide/update.h"
#include "ide/session.h"
#include "base/sha256.h"
#include "base/json.h"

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
    b.search = MB(96);   // the index, its workers and the live thread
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
    c.config_rules = 1024;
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
    CHECK_CHILDREN(tree, root, "Solution Items|src|Missing (unavailable)|Load Warnings (1)");
    CHECK_CHILDREN(tree, child(tree, root, "Solution Items"), ".editorconfig|README.md");

    u32 src = child(tree, root, "src");
    CHECK(src != INVALID_INDEX && tree->nodes[src].kind == NODE_SOLUTION_FOLDER);
    CHECK_CHILDREN(tree, src, "Libraries|App|Legacy");

    // Visual C++ project: virtual folders come from the .filters file.
    u32 engine = child(tree, child(tree, src, "Libraries"), "Engine");
    CHECK(engine != INVALID_INDEX && tree->nodes[engine].kind == NODE_PROJECT);
    CHECK_CHILDREN(tree, engine, "Project Properties|Targets|Header Files|Resource Files|Source Files|readme.txt");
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
    CHECK_CHILDREN(tree, app, "References|Project Properties|Targets|Empty|Linked|Models|appsettings.json|Program.cs");
    CHECK_CHILDREN(tree, child(tree, app, "References"), "Legacy|Newtonsoft.Json (13.0.3)|Serilog (3.1.1)");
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
    CHECK_CHILDREN(tree, legacy, "References|Project Properties|Images|Properties|Class 10.cs|Class1.cs|Class2.cs");
    CHECK_CHILDREN(tree, child(tree, legacy, "References"), "System|System.Xml");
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
    capacity.config_rules = projects * configs;
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    Solution sol;
    CHECK(solution_load(&memory, solution_path, capacity, &sol));
    CHECK(!sol.truncated && sol.diagnostic_count == 0);
    CHECK(!memory.files.overflowed && !memory.strings.overflowed && !memory.scratch.overflowed);
    CHECK(sol.project_count == projects + 1);
    CHECK(sol.config_count == configs);
    CHECK(sol.config_rule_count == projects * configs);   // ActiveCfg and Build.0 share a rule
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

// ---------------------------------------------------------------------------
// Symbol scanner

struct ScanResult {
    ScannedSymbol symbols[512];
    u32 count;
    b32 truncated;
    String text;
};

static void scan_text(ScanResult* r, const char* text, SourceLanguage lang) {
    r->text = str_cstr(text);
    r->truncated = 0;
    r->count = symbols_scan(r->text, lang, r->symbols, ARRAY_COUNT(r->symbols), &r->truncated);
}

static String scanned_name(ScanResult* r, u32 i) {
    return str_make(r->text.data + r->symbols[i].name_start, r->symbols[i].name_len);
}

// Index of the symbol with this name and kind (and parent name when given).
static u32 find_scanned(ScanResult* r, const char* name, u32 kind, const char* parent = 0) {
    for (u32 i = 0; i < r->count; ++i) {
        if (r->symbols[i].kind != kind || !(scanned_name(r, i) == str_cstr(name))) continue;
        u32 p = r->symbols[i].parent;
        if (parent && (p >= r->count || !(scanned_name(r, p) == str_cstr(parent)))) continue;
        return i;
    }
    return INVALID_INDEX;
}

static b32 has_scanned_name(ScanResult* r, const char* name) {
    for (u32 i = 0; i < r->count; ++i) {
        if (scanned_name(r, i) == str_cstr(name)) return 1;
    }
    return 0;
}

#define CHECK_SYMBOL(...) CHECK(find_scanned(__VA_ARGS__) != INVALID_INDEX)

static void test_symbol_scanner_cpp(void) {
    static ScanResult r;
    const char* text =
        "#pragma once\n"
        "#include <vector>\n"
        "#define MAX_PLAYERS 64\n"
        "#define SQUARE(x) ((x) * (x))\n"
        "#if 0\n"
        "void disabled_function();\n"
        "#endif\n"
        "// void commented_function();\n"
        "/* struct CommentedStruct {}; */\n"
        "const char* g_message = \"struct NotAStruct { int not_a_member; };\";\n"
        "namespace engine { namespace math {\n"
        "template <typename T>\n"
        "struct Vector3 : public VectorBase<T> {\n"
        "    T x, y = 0, z{1};\n"
        "    static const int kDimensions = 3;\n"
        "    Vector3() : x(0), y(0), z(0) {}\n"
        "    explicit Vector3(T v);\n"
        "    ~Vector3();\n"
        "    T length() const;\n"
        "    bool operator==(const Vector3& other) const;\n"
        "    void (*on_change)(Vector3*);\n"
        "    enum class Axis : int { AxisX = 1, AxisY, AxisZ };\n"
        "private:\n"
        "    union Storage { float f; int i; } storage;\n"
        "};\n"
        "} }\n"
        "class Engine final {\n"
        "public:\n"
        "    virtual void tick(float dt) = 0;\n"
        "    int frame_count;\n"
        "};\n"
        "void Engine::run(int argc, char** argv)\n"
        "{\n"
        "    int local_variable = 0;\n"
        "    struct LocalType { int local_member; };\n"
        "}\n"
        "UCLASS(Blueprintable)\n"
        "class GAME_API AHero : public ACharacter\n"
        "{\n"
        "    GENERATED_BODY()\n"
        "public:\n"
        "    UPROPERTY(EditAnywhere, Category = \"Stats\")\n"
        "    int32 Health = 100;\n"
        "    UFUNCTION(BlueprintCallable)\n"
        "    void Heal(int32 Amount);\n"
        "};\n"
        "typedef struct { int handle; } FileHandle;\n"
        "typedef unsigned int u32_alias;\n"
        "using StringList = std::vector<const char*>;\n"
        "extern \"C\" {\n"
        "int c_api_function(int value);\n"
        "}\n"
        "static int g_counter = 0, g_second_counter;\n"
        "enum Color { COLOR_RED, COLOR_GREEN = 2 };\n"
        "int after_everything(void);\n";
    scan_text(&r, text, SOURCE_C_FAMILY);
    CHECK(!r.truncated);
    CHECK_SYMBOL(&r, "MAX_PLAYERS", SYMBOL_MACRO);
    CHECK_SYMBOL(&r, "SQUARE", SYMBOL_MACRO);
    CHECK_SYMBOL(&r, "g_message", SYMBOL_VARIABLE);
    CHECK_SYMBOL(&r, "engine", SYMBOL_NAMESPACE);
    CHECK_SYMBOL(&r, "math", SYMBOL_NAMESPACE, "engine");
    CHECK_SYMBOL(&r, "Vector3", SYMBOL_STRUCT, "math");
    CHECK_SYMBOL(&r, "x", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "y", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "z", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "kDimensions", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "Vector3", SYMBOL_FUNCTION, "Vector3");
    CHECK_SYMBOL(&r, "~Vector3", SYMBOL_FUNCTION, "Vector3");
    CHECK_SYMBOL(&r, "length", SYMBOL_FUNCTION, "Vector3");
    CHECK_SYMBOL(&r, "operator==", SYMBOL_FUNCTION, "Vector3");
    CHECK_SYMBOL(&r, "on_change", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "Axis", SYMBOL_ENUM, "Vector3");
    CHECK_SYMBOL(&r, "AxisX", SYMBOL_ENUMERATOR, "Axis");
    CHECK_SYMBOL(&r, "AxisY", SYMBOL_ENUMERATOR, "Axis");
    CHECK_SYMBOL(&r, "AxisZ", SYMBOL_ENUMERATOR, "Axis");
    CHECK_SYMBOL(&r, "Storage", SYMBOL_UNION, "Vector3");
    CHECK_SYMBOL(&r, "f", SYMBOL_VARIABLE, "Storage");
    CHECK_SYMBOL(&r, "storage", SYMBOL_VARIABLE, "Vector3");
    CHECK_SYMBOL(&r, "Engine", SYMBOL_CLASS);
    CHECK_SYMBOL(&r, "tick", SYMBOL_FUNCTION, "Engine");
    CHECK_SYMBOL(&r, "frame_count", SYMBOL_VARIABLE, "Engine");
    CHECK_SYMBOL(&r, "run", SYMBOL_FUNCTION);
    CHECK_SYMBOL(&r, "AHero", SYMBOL_CLASS);
    CHECK_SYMBOL(&r, "Health", SYMBOL_VARIABLE, "AHero");
    CHECK_SYMBOL(&r, "Heal", SYMBOL_FUNCTION, "AHero");
    // An untagged typedef body is the type its first declarator names, as in C.
    CHECK_SYMBOL(&r, "FileHandle", SYMBOL_STRUCT);
    CHECK_SYMBOL(&r, "handle", SYMBOL_VARIABLE, "FileHandle");
    CHECK(find_scanned(&r, "FileHandle", SYMBOL_TYPEDEF) == INVALID_INDEX);
    CHECK_SYMBOL(&r, "u32_alias", SYMBOL_TYPEDEF);
    CHECK_SYMBOL(&r, "StringList", SYMBOL_TYPEDEF);
    CHECK_SYMBOL(&r, "c_api_function", SYMBOL_FUNCTION);
    CHECK_SYMBOL(&r, "g_counter", SYMBOL_VARIABLE);
    CHECK_SYMBOL(&r, "g_second_counter", SYMBOL_VARIABLE);
    CHECK_SYMBOL(&r, "Color", SYMBOL_ENUM);
    CHECK_SYMBOL(&r, "COLOR_RED", SYMBOL_ENUMERATOR, "Color");
    CHECK_SYMBOL(&r, "COLOR_GREEN", SYMBOL_ENUMERATOR, "Color");
    CHECK_SYMBOL(&r, "after_everything", SYMBOL_FUNCTION);
    // Inactive code, comments, strings, function bodies and annotation macros
    // are not declarations.
    const char* absent[] = { "disabled_function", "commented_function", "CommentedStruct", "NotAStruct",
                             "not_a_member", "local_variable", "LocalType", "local_member", "UCLASS",
                             "GENERATED_BODY", "UPROPERTY", "UFUNCTION", "GAME_API", "argc", "dt",
                             "public", "private" };
    for (u32 i = 0; i < ARRAY_COUNT(absent); ++i) {
        if (has_scanned_name(&r, absent[i])) {
            printf("unexpected symbol %s\n", absent[i]);
            CHECK(0);
        }
    }
    // Lines are 1-based and point at the declaration.
    u32 engine = find_scanned(&r, "Engine", SYMBOL_CLASS);
    CHECK(engine != INVALID_INDEX && r.symbols[engine].line == 27);
}

static void test_symbol_scanner_csharp(void) {
    static ScanResult r;
    const char* text =
        "using System;\n"
        "namespace Game.Models;\n"
        "[Serializable]\n"
        "public sealed partial class Player : Entity, IComparable<Player>\n"
        "{\n"
        "    public const int MaxLevel = 99;\n"
        "    private readonly List<int> _scores = new();\n"
        "    public string Name { get; set; } = \"{ not a block\";\n"
        "    public event EventHandler Changed;\n"
        "    public Player(string name) : base(name) { var local_value = 1; }\n"
        "    public static T Create<T>(int id) where T : class { return null; }\n"
        "    public override string ToString() => $\"Player {{ {Name} }}\";\n"
        "    public delegate void LevelUp(int level);\n"
        "    string _path = @\"C:\\dir\\{\";\n"
        "}\n"
        "public interface IInventory { int Count { get; } void Add(Item item); }\n"
        "public enum Rarity { Common, Rare = 5 }\n"
        "public record Point(int X, int Y);\n"
        "public struct Slot { public int Index; }\n";
    scan_text(&r, text, SOURCE_CSHARP);
    CHECK_SYMBOL(&r, "Game.Models", SYMBOL_NAMESPACE);
    CHECK_SYMBOL(&r, "Player", SYMBOL_CLASS, "Game.Models");
    CHECK_SYMBOL(&r, "MaxLevel", SYMBOL_VARIABLE, "Player");
    CHECK_SYMBOL(&r, "_scores", SYMBOL_VARIABLE, "Player");
    CHECK_SYMBOL(&r, "Name", SYMBOL_PROPERTY, "Player");
    CHECK_SYMBOL(&r, "Changed", SYMBOL_VARIABLE, "Player");
    CHECK_SYMBOL(&r, "Player", SYMBOL_FUNCTION, "Player");
    CHECK_SYMBOL(&r, "Create", SYMBOL_FUNCTION, "Player");
    CHECK_SYMBOL(&r, "ToString", SYMBOL_FUNCTION, "Player");
    CHECK_SYMBOL(&r, "LevelUp", SYMBOL_TYPEDEF, "Player");
    CHECK_SYMBOL(&r, "_path", SYMBOL_VARIABLE, "Player");
    CHECK_SYMBOL(&r, "IInventory", SYMBOL_INTERFACE);
    CHECK_SYMBOL(&r, "Count", SYMBOL_PROPERTY, "IInventory");
    CHECK_SYMBOL(&r, "Add", SYMBOL_FUNCTION, "IInventory");
    CHECK_SYMBOL(&r, "Rarity", SYMBOL_ENUM);
    CHECK_SYMBOL(&r, "Common", SYMBOL_ENUMERATOR, "Rarity");
    CHECK_SYMBOL(&r, "Rare", SYMBOL_ENUMERATOR, "Rarity");
    CHECK_SYMBOL(&r, "Point", SYMBOL_CLASS);
    CHECK_SYMBOL(&r, "Slot", SYMBOL_STRUCT);
    CHECK_SYMBOL(&r, "Index", SYMBOL_VARIABLE, "Slot");
    CHECK(!has_scanned_name(&r, "local_value"));
    CHECK(source_language_from_path(STR("a/b/File.CS")) == SOURCE_CSHARP);
    CHECK(source_language_from_path(STR("a/b/File.hpp")) == SOURCE_C_FAMILY);
    CHECK(source_language_from_path(STR("a/b/File.cpp")) == SOURCE_C_FAMILY);
    CHECK(source_language_from_path(STR("a/b/File.h")) == SOURCE_C_FAMILY);
    CHECK(source_language_from_path(STR("a/b/File.txt")) == SOURCE_NONE);
    CHECK(source_language_from_path(STR("a/b/File.vcxproj")) == SOURCE_NONE);
}

// Garbage and truncated input must never crash, hang or report a name
// outside the text; a full output buffer must be reported.
static void test_symbol_scanner_survives_garbage(void) {
    static char text[4096];
    static ScannedSymbol out[64];
    const char pieces[] = "{}()[]<>;:,=*&#\"'/\\\nabc struct class enum namespace template operator R\"x( @$ 0x1'2";
    u32 seed = 777;
    for (u32 iteration = 0; iteration < 2000; ++iteration) {
        u32 len = (iteration * 37) % (sizeof(text) - 1);
        for (u32 i = 0; i < len; ++i) {
            seed = seed * 1103515245u + 12345u;
            text[i] = (iteration & 1) ? pieces[(seed >> 8) % (sizeof(pieces) - 1)] : (char)(seed >> 16);
        }
        b32 truncated = 0;
        u32 n = symbols_scan(str_make(text, len), (iteration & 2) ? SOURCE_CSHARP : SOURCE_C_FAMILY, out,
                             ARRAY_COUNT(out), &truncated);
        CHECK(n <= ARRAY_COUNT(out));
        for (u32 i = 0; i < n; ++i) {
            if (out[i].name_start + out[i].name_len > len || out[i].name_len == 0 ||
                out[i].kind >= SYMBOL_KIND_COUNT || (out[i].parent != INVALID_INDEX && out[i].parent >= i)) {
                CHECK(0);
                break;
            }
        }
    }
    static char many[64 * 16];
    u32 len = 0;
    for (u32 i = 0; i < 100 && len + 16 < sizeof(many); ++i) len += (u32)snprintf(many + len, 16, "int v%u;\n", i);
    b32 truncated = 0;
    CHECK(symbols_scan(str_make(many, len), SOURCE_C_FAMILY, out, 10, &truncated) == 10);
    CHECK(truncated);
}

// ---------------------------------------------------------------------------
// Reference scanner

struct RefScan {
    u16 key[512];
    u32 check[512];
    u32 pos[512];
    u32 count;
    b32 truncated;
};

static void scan_refs(RefScan* r, const char* text, SourceLanguage language) {
    r->truncated = 0;
    r->count = symbols_scan_references(str_cstr(text), language, r->key, r->check, r->pos, ARRAY_COUNT(r->key),
                                       &r->truncated);
}

// Returns the number of references to `name`; writes "line:column" of each.
static u32 refs_of(RefScan* r, const char* name, char* where, u32 capacity) {
    u64 h = symbols_identifier_hash(name, (u32)strlen(name));
    u32 n = 0;
    u32 used = 0;
    if (capacity) where[0] = 0;
    for (u32 i = 0; i < r->count; ++i) {
        if (r->key[i] != reference_key(h) || r->check[i] != reference_check(h)) continue;
        ++n;
        if (used < capacity) {
            used += (u32)snprintf(where + used, capacity - used, "%s%u:%u", used ? " " : "",
                                  reference_line(r->pos[i]), reference_column(r->pos[i]));
            if (used > capacity) used = capacity;
        }
    }
    return n;
}

static void test_reference_scanner_cpp(void) {
    static RefScan r;
    char where[256];
    const char* text =
        "#include \"Widget.h\"\n"                                   // 1 a path, not code
        "// Widget in a comment\n"                                  // 2
        "/* Widget\n   Widget */ int Widget_count = 1'000;\n"       // 3-4
        "const char* s = \"Widget\"; char c = 'W';\n"               // 5
        "Widget* make(Widget* w) { return w; }\n"                   // 6
        "#define MAKE(x) Widget(x)\n"                               // 7
        "#if 0\n"                                                   // 8
        "Widget hidden;\n"                                          // 9 inactive code is still searched
        "#endif\n"                                                  // 10
        "auto r = R\"x(Widget \" )\" Widget)x\"; auto u = u8\"Widget\";\n" // 11
        "int \xC3\xA9\xF0\x9F\x98\x80 = Widget;\n"                  // 12 columns are UTF-16 units
        "struct Widget2 { Widget\tinner; };\n";                     // 13
    scan_refs(&r, text, SOURCE_C_FAMILY);
    CHECK(!r.truncated);
    CHECK(refs_of(&r, "Widget", where, sizeof(where)) == 6);
    CHECK(strcmp(where, "6:0 6:13 7:16 9:0 12:10 13:17") == 0);
    CHECK(refs_of(&r, "Widget_count", where, sizeof(where)) == 1 && strcmp(where, "4:17") == 0);
    CHECK(refs_of(&r, "w", where, sizeof(where)) == 2 && strcmp(where, "6:21 6:33") == 0);
    CHECK(refs_of(&r, "x", where, sizeof(where)) == 2 && strcmp(where, "7:13 7:23") == 0);
    CHECK(refs_of(&r, "MAKE", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "hidden", where, sizeof(where)) == 1 && strcmp(where, "9:7") == 0);
    CHECK(refs_of(&r, "s", where, sizeof(where)) == 1 && strcmp(where, "5:12") == 0);
    CHECK(refs_of(&r, "r", where, sizeof(where)) == 1 && refs_of(&r, "u", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "inner", where, sizeof(where)) == 1 && strcmp(where, "13:24") == 0);
    // Not references: keywords, the include path, literals and number suffixes.
    CHECK(refs_of(&r, "int", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "return", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "define", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "h", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "W", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "R", where, sizeof(where)) == 0 && refs_of(&r, "u8", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "000", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "Widget2", where, sizeof(where)) == 1);
}

static void test_reference_scanner_csharp(void) {
    static RefScan r;
    char where[256];
    const char* text =
        "using System;\n"                                                         // 1
        "var s = $\"Hi {user.Name:N2} {{Name}} {(ok ? \"Name\" : other)}\";\n"   // 2
        "var t = @\"Name \"\"q\"\" \n Name\"; var @class = Name;\n"              // 3-4
        "var raw = $$\"\"\"{Name} {{Name}}\"\"\";\n"                             // 5
        "#region Name of a region\n"                                              // 6
        "string Name => name;\n";                                                 // 7
    scan_refs(&r, text, SOURCE_CSHARP);
    CHECK(!r.truncated);
    CHECK(refs_of(&r, "Name", where, sizeof(where)) == 4);
    CHECK(strcmp(where, "2:19 4:21 5:24 7:7") == 0);
    CHECK(refs_of(&r, "user", where, sizeof(where)) == 1 && strcmp(where, "2:14") == 0);
    CHECK(refs_of(&r, "ok", where, sizeof(where)) == 1 && refs_of(&r, "other", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "N2", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "class", where, sizeof(where)) == 1 && strcmp(where, "4:13") == 0);
    CHECK(refs_of(&r, "@class", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "System", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "name", where, sizeof(where)) == 1);
    CHECK(refs_of(&r, "string", where, sizeof(where)) == 0);
    CHECK(refs_of(&r, "q", where, sizeof(where)) == 0);
}

// Garbage must never crash or report a position past the text; a full
// buffer and the line limit must be reported.
static void test_reference_scanner_survives_garbage(void) {
    static char text[4096];
    static RefScan r;
    const char pieces[] = "{}()[]<>;:,=*&#\"'/\\\n$@abc R\"x( u8\"\" @\"\" $\"{x:}\" \"\"\" 0x1'2e+5";
    u32 seed = 4242;
    for (u32 iteration = 0; iteration < 2000; ++iteration) {
        u32 len = (iteration * 41) % (sizeof(text) - 1);
        u32 lines = 1;
        for (u32 i = 0; i < len; ++i) {
            seed = seed * 1103515245u + 12345u;
            text[i] = (iteration & 1) ? pieces[(seed >> 8) % (sizeof(pieces) - 1)] : (char)(seed >> 16);
            lines += text[i] == '\n';
        }
        b32 truncated = 0;
        u32 n = symbols_scan_references(str_make(text, len), (iteration & 2) ? SOURCE_CSHARP : SOURCE_C_FAMILY,
                                        r.key, r.check, r.pos, ARRAY_COUNT(r.key), &truncated);
        CHECK(n <= ARRAY_COUNT(r.key));
        for (u32 i = 0; i < n; ++i) {
            u32 line = reference_line(r.pos[i]);
            if (line == 0 || line > lines || (i && r.pos[i] < r.pos[i - 1])) {
                CHECK(0);
                break;
            }
        }
    }
    static char many[64 * 16];
    u32 len = 0;
    for (u32 i = 0; i < 100 && len + 16 < sizeof(many); ++i) len += (u32)snprintf(many + len, 16, "v%u = 1;\n", i);
    b32 truncated = 0;
    CHECK(symbols_scan_references(str_make(many, len), SOURCE_C_FAMILY, r.key, r.check, r.pos, 10, &truncated) == 10);
    CHECK(truncated);
    CHECK(symbols_scan_references(str_make("", 0), SOURCE_C_FAMILY, r.key, r.check, r.pos, 10, &truncated) == 0);
    CHECK(!truncated);
    CHECK(reference_column(reference_pos(3, 100000)) == REFERENCE_MAX_COLUMN);
    CHECK(reference_line(reference_pos(REFERENCE_MAX_LINE, 7)) == REFERENCE_MAX_LINE);
}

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

struct SearchFixture {
    char dir[256];
    char cache[300];
    char sln[300];
};

static b32 write_test_file(const char* dir, const char* rel, const char* text) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    FILE* file = fopen(path, "wb");
    if (!file) return 0;
    fputs(text, file);
    return fclose(file) == 0;
}

static void remove_test_file(const char* dir, const char* rel) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    remove(path);
}

static const char* const k_search_fixture_files[] = { "Game.vcxproj", "Game.slnx", "Widget.h", "Widget.cpp",
                                                      "WidgetManager.h", "notes.txt", "Tools.cs", "Large.txt" };

static b32 search_fixture_create(SearchFixture* fx) {
    snprintf(fx->dir, sizeof(fx->dir), "jooballin_search_test_%llu", (unsigned long long)platform_ticks());
    if (!test_make_directory(fx->dir)) return 0;
    snprintf(fx->sln, sizeof(fx->sln), "%s/Game.slnx", fx->dir);
    snprintf(fx->cache, sizeof(fx->cache), "%s/.jooballin/Game.slnx.index", fx->dir);
    b32 ok = write_test_file(fx->dir, "Game.slnx", "<Solution><Project Path=\"Game.vcxproj\" /></Solution>");
    ok &= write_test_file(fx->dir, "Game.vcxproj",
                          "<Project><ItemGroup>"
                          "<ClInclude Include=\"Widget.h\" /><ClCompile Include=\"Widget.cpp\" />"
                          "<ClInclude Include=\"WidgetManager.h\" /><None Include=\"notes.txt\" />"
                          "<None Include=\"Tools.cs\" /><None Include=\"Large.txt\" />"
                          "</ItemGroup></Project>");
    ok &= write_test_file(fx->dir, "Widget.h",
                          "#pragma once\n"
                          "struct Widget {\n"
                          "    int width;\n"
                          "    void update(float dt);\n"
                          "};\n"
                          "extern int g_widget_count;\n");
    ok &= write_test_file(fx->dir, "Widget.cpp",
                          "#include \"Widget.h\"\n"
                          "int g_widget_count = 0;\n"
                          "void Widget::update(float dt) { int ignored_local = 0; }\n");
    ok &= write_test_file(fx->dir, "WidgetManager.h",
                          "class WidgetManager {\n"
                          "public:\n"
                          "    void add_widget(Widget* w);\n"
                          "};\n");
    ok &= write_test_file(fx->dir, "notes.txt", "class NotCode {};\n");
    ok &= write_test_file(fx->dir, "Tools.cs", "namespace Tools { public class ToolRunner { public int Speed { get; set; } } }\n");
    char large[70 * 1024];
    memset(large, 'x', sizeof(large) - 1);
    large[65530] = '\n';
    memcpy(large + 65535, "BoundaryMatch", 13);
    large[sizeof(large) - 1] = 0;
    char large_path[512];
    snprintf(large_path, sizeof(large_path), "%s/Large.txt", fx->dir);
    FILE* large_file = fopen(large_path, "wb");
    if (!large_file) return 0;
    ok &= fputs(large, large_file) >= 0;
    ok &= fclose(large_file) == 0;
    return ok;
}

static void search_fixture_destroy(SearchFixture* fx) {
    for (u32 i = 0; i < ARRAY_COUNT(k_search_fixture_files); ++i) remove_test_file(fx->dir, k_search_fixture_files[i]);
    remove(fx->cache);
    char path[512];
    snprintf(path, sizeof(path), "%s/.jooballin", fx->dir);
    test_remove_directory(path);
    test_remove_directory(fx->dir);
}

static SearchConfig test_search_config(void) {
    SearchConfig c;
    c.threads = 3;
    c.max_files = 1024;
    c.max_symbols = 64 * 1024;
    c.max_references = 256 * 1024;
    c.file_chars = MB(1);
    c.name_chars = MB(1);
    c.worker_memory = MB(4);
    return c;
}

struct SearchSession {
    Memory memory;
    Solution sol;
    Tree tree;
    SearchIndex index;
    b32 ok;
};

static void search_session_open_with(SearchSession* s, SearchFixture* fx, SearchConfig config) {
    s->ok = memory_init(&s->memory, test_budget());
    CHECK(s->ok);
    if (!s->ok) return;
    CHECK(search_memory_required(config) <= s->memory.search.capacity);
    s->ok = search_init(&s->index, &s->memory.search, config);
    CHECK(s->ok);
    if (!s->ok) return;
    String path = platform_absolute_path(&s->memory.permanent, &s->memory.scratch, str_cstr(fx->sln));
    s->ok = solution_load(&s->memory, path, test_capacity(), &s->sol) && tree_build(&s->tree, &s->sol, &s->memory);
    CHECK(s->ok);
}

static void search_session_open(SearchSession* s, SearchFixture* fx) {
    search_session_open_with(s, fx, test_search_config());
}

static void search_session_close(SearchSession* s) {
    search_shutdown(&s->index);
    memory_shutdown(&s->memory);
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

        PlatformMemoryCounters before = {};
        PlatformMemoryCounters after = {};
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

        PlatformMemoryCounters before = {};
        PlatformMemoryCounters after = {};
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

// ---------------------------------------------------------------------------
// New solutions and projects

static void test_scaffold_names_and_paths(void) {
    // Names Visual Studio accepts, and the ones it refuses.
    CHECK(scaffold_check_name(STR("Project1")) == 0);
    CHECK(scaffold_check_name(STR("My Game.Core")) == 0);
    CHECK(scaffold_check_name(STR("Caf\xC3\xA9")) == 0);
    CHECK(scaffold_check_name(STR("COM10")) == 0);
    const char* refused[] = { "", "a/b", "a\\b", "a:b", "a&b", "a#b", "a%b", "a*b", "a?b", "a\"b", "a<b", "a|b",
                              " lead", "trail ", "trail.", ".", "..", "CON", "con.Tools", "Nul", "COM1", "lpt9",
                              "tab\there" };
    for (u32 i = 0; i < ARRAY_COUNT(refused); ++i) CHECK(scaffold_check_name(str_cstr(refused[i])) != 0);
    char long_name[SCAFFOLD_NAME_MAX + 2];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    CHECK(scaffold_check_name(str_cstr(long_name)) != 0);
    long_name[SCAFFOLD_NAME_MAX] = 0;
    CHECK(scaffold_check_name(str_cstr(long_name)) == 0);

    CHECK(scaffold_check_location(STR("C:\\Projects")) == 0);
    CHECK(scaffold_check_location(STR("/home/user/src")) == 0);
    CHECK(scaffold_check_location(STR("\\\\server\\share\\src")) == 0);
    CHECK(scaffold_check_location(STR("")) != 0);
    CHECK(scaffold_check_location(STR("relative\\dir")) != 0);
    CHECK(scaffold_check_location(STR("C:\\a|b")) != 0);
    CHECK(scaffold_check_location(STR("C:\\a:b")) != 0);
    CHECK(scaffold_check_location(STR("C:\\*")) != 0);

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* a = &memory.scratch;
    // <location>\<name>\<name>.<extension>, trailing separators ignored.
    CHECK_STR(scaffold_path(a, STR("C:\\src\\"), STR("Game"), SCAFFOLD_SOLUTION, 1),
              "C:\\src" PATH_SEP_STR "Game" PATH_SEP_STR "Game.slnx");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Game"), SCAFFOLD_SOLUTION, 0),
              "/src" PATH_SEP_STR "Game" PATH_SEP_STR "Game.sln");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Core"), SCAFFOLD_CPP_PROJECT, 0),
              "/src" PATH_SEP_STR "Core" PATH_SEP_STR "Core.vcxproj");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1),
              "/src" PATH_SEP_STR "Tools" PATH_SEP_STR "Tools.csproj");

    // Project paths as solutions write them.
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("C:\\src\\Sol\\Game\\Game.vcxproj"), '\\'),
              "Game\\Game.vcxproj");
    CHECK_STR(scaffold_relative_path(a, STR("c:\\SRC\\sol\\"), STR("C:\\src\\Sol\\Game\\Game.vcxproj"), '/'),
              "Game/Game.vcxproj");
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("C:\\src\\Other\\Lib\\Lib.csproj"), '\\'),
              "..\\Other\\Lib\\Lib.csproj");
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("D:\\Lib\\Lib.csproj"), '\\'), "D:\\Lib\\Lib.csproj");
    CHECK_STR(scaffold_relative_path(a, STR("/home/u/Sol"), STR("/home/u/Sol/P/P.csproj"), '/'), "P/P.csproj");

    // GUIDs: version 4, the same for the same seed, formatted both ways.
    char text[39], other[39];
    scaffold_guid_format(scaffold_guid(42), 1, 1, text);
    CHECK(strlen(text) == 38 && text[0] == '{' && text[37] == '}' && text[9] == '-' && text[15] == '4');
    CHECK(strchr("89AB", text[20]) != 0);
    scaffold_guid_format(scaffold_guid(42), 0, 0, other);
    CHECK(strlen(other) == 36 && other[14] == '4');
    for (u32 i = 0; i < 36; ++i) CHECK(char_lower(text[i + 1]) == other[i]);
    scaffold_guid_format(scaffold_guid(43), 1, 1, other);
    CHECK(strcmp(text, other) != 0);
    memory_shutdown(&memory);
}

// How many times `needle` occurs in `text`.
static u32 test_count(String text, const char* needle) {
    u32 count = 0;
    for (u32 at = 0; (at = str_find(text, str_cstr(needle), at)) != INVALID_INDEX; ++at) ++count;
    return count;
}

static void test_scaffold_edits_solution_files(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    ScaffoldGuid game = scaffold_guid(1);
    ScaffoldGuid lib = scaffold_guid(2);
    char game_guid[39];
    scaffold_guid_format(game, 1, 1, game_guid);
    String out = str_make("", 0);
    const char* error = 0;

    // A blank .sln has no projects and no configurations.
    String sln = scaffold_solution_text(a, 0, scaffold_guid(3));
    CHECK(str_starts_with(sln, STR("\xEF\xBB\xBF\r\nMicrosoft Visual Studio Solution File, Format Version 12.00\r\n")));
    String blank = text_decode_to_utf8(a, sln);
    solution_parse_sln(&f.sol, &f.memory, blank);
    CHECK(f.sol.project_count == 0 && f.sol.config_count == 0 && f.sol.diagnostic_count == 0);

    // The first C++ project brings Visual Studio's configurations.
    CHECK(scaffold_add_to_sln(a, blank, STR("Game"), STR("Game\\Game.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error));
    String with_game = out;
    CHECK(test_count(with_game, "\r\n") == test_count(with_game, "\n"));   // CRLF kept
    CHECK(str_find(with_game, STR("Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Game\", "
                                  "\"Game\\Game.vcxproj\", \""), 0) != INVALID_INDEX);
    char line[128];
    snprintf(line, sizeof(line), "\t\t%s.Debug|x86.ActiveCfg = Debug|Win32\r\n", game_guid);
    CHECK(str_find(with_game, str_cstr(line), 0) != INVALID_INDEX);
    snprintf(line, sizeof(line), "\t\t%s.Release|x64.Build.0 = Release|x64\r\n", game_guid);
    CHECK(str_find(with_game, str_cstr(line), 0) != INVALID_INDEX);
    CHECK(str_find(with_game, STR("SolutionGuid = "), 0) != INVALID_INDEX);   // the rest is kept
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, with_game);
    CHECK(f.sol.project_count == 1 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 1) {
        CHECK_STR(f.sol.projects[0].name, "Game");
        CHECK(f.sol.projects[0].kind == PROJECT_KIND_CPP);
    }
    if (f.sol.config_count == 4) {
        CHECK_STR(f.sol.configs[1].configuration, "Debug");
        CHECK_STR(f.sol.configs[1].platform, "x86");
    }
    CHECK(f.sol.config_rule_count >= 4);

    // A C# project maps the existing configurations to Any CPU.
    CHECK(scaffold_add_to_sln(a, with_game, STR("Lib"), STR("..\\Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                              &error));
    CHECK(test_count(out, "GlobalSection(SolutionConfigurationPlatforms)") == 1);
    CHECK(test_count(out, "GlobalSection(ProjectConfigurationPlatforms)") == 1);
    CHECK(test_count(out, "Any CPU") == 8);
    CHECK(str_find(out, STR("EndProject\r\nProject(\"{9A19103F-16F7-4668-BE54-9A1E7A4F7556}\") = \"Lib\""), 0) !=
          INVALID_INDEX);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 2 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 2) CHECK(f.sol.projects[1].kind == PROJECT_KIND_CSHARP);

    // The first C# project of a solution without configurations brings Any CPU.
    String bare = STR("Microsoft Visual Studio Solution File, Format Version 12.00\n");
    CHECK(scaffold_add_to_sln(a, bare, STR("Lib"), STR("Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out, &error));
    CHECK(test_count(out, "\r\n") == 0 && test_count(out, "\nGlobal\n") == 1 && test_count(out, "\nEndGlobal\n") == 1);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 1 && f.sol.config_count == 2 && f.sol.diagnostic_count == 0);
    if (f.sol.config_count == 2) CHECK_STR(f.sol.configs[0].platform, "Any CPU");

    // Text that is not a solution, or a broken one, is refused.
    CHECK(!scaffold_add_to_sln(a, STR("<Solution />"), STR("X"), STR("X\\X.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out,
                               &error) && error && out.len == 0);
    CHECK(!scaffold_add_to_sln(a, STR("Microsoft Visual Studio Solution File\r\nGlobal\r\n"), STR("X"),
                               STR("X\\X.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error) && error);

    // A blank .slnx gets the platforms C++ needs and the project with its id.
    String slnx = scaffold_solution_text(a, 1, scaffold_guid(3));
    CHECK_STR(slnx, "<Solution />\r\n");
    CHECK(scaffold_add_to_slnx(a, slnx, STR("Game/Game.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error));
    char game_id[39];
    scaffold_guid_format(game, 0, 0, game_id);
    char expected[512];
    snprintf(expected, sizeof(expected),
             "<Solution>\r\n  <Configurations>\r\n    <Platform Name=\"x64\" />\r\n    <Platform Name=\"x86\" />\r\n"
             "  </Configurations>\r\n  <Project Path=\"Game/Game.vcxproj\" Id=\"%s\" />\r\n</Solution>\r\n", game_id);
    CHECK(out == str_cstr(expected));
    String slnx_game = out;
    // A C# project after it: on its own line before the end, platforms kept once.
    CHECK(scaffold_add_to_slnx(a, slnx_game, STR("../Tools & More/Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                               &error));
    CHECK(test_count(out, "<Configurations>") == 1);
    CHECK(str_find(out, STR("\" />\r\n  <Project Path=\"../Tools &amp; More/Lib.csproj\" />\r\n</Solution>\r\n"), 0) !=
          INVALID_INDEX);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_slnx(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 2 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 2) {
        CHECK_STR(f.sol.projects[0].name, "Game");
        CHECK_STR(f.sol.projects[1].path, "../Tools & More/Lib.csproj");
    }

    // Existing content and line endings are kept; C# adds no platforms.
    String existing = STR("<?xml version=\"1.0\"?>\n<Solution Description=\"a > b\">\n"
                          "  <Folder Name=\"/x/\" />\n</Solution>\n<!-- end -->\n");
    CHECK(scaffold_add_to_slnx(a, existing, STR("Lib/Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out, &error));
    CHECK_STR(out, "<?xml version=\"1.0\"?>\n<Solution Description=\"a > b\">\n"
                   "  <Folder Name=\"/x/\" />\n  <Project Path=\"Lib/Lib.csproj\" />\n</Solution>\n<!-- end -->\n");
    CHECK(scaffold_add_to_slnx(a, STR("<Solution></Solution>"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                               &error));
    CHECK_STR(out, "<Solution>\n  <Project Path=\"A/A.csproj\" />\n</Solution>");
    CHECK(!scaffold_add_to_slnx(a, STR("<Solutions />"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                                &error) && error);
    CHECK(!scaffold_add_to_slnx(a, STR("<Solution>\n  <Project Path=\"x\" />\n"), STR("A/A.csproj"),
                                SCAFFOLD_CSHARP_PROJECT, lib, &out, &error) && error);
    CHECK(!scaffold_add_to_slnx(a, STR("<Solution Name=\"unterminated"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT,
                                lib, &out, &error) && error);

    // Every cut of a solution is either edited or refused; nothing is read
    // outside the text.
    for (u32 cut = 0; cut <= with_game.len; ++cut) {
        ArenaMark cut_mark = arena_mark(a);
        char* copy = (char*)arena_push(a, cut ? cut : 1, 1);
        CHECK(copy != 0);
        if (!copy) break;
        memcpy(copy, with_game.data, cut);
        b32 ok = scaffold_add_to_sln(a, str_make(copy, cut), STR("Lib"), STR("Lib\\Lib.csproj"),
                                     SCAFFOLD_CSHARP_PROJECT, lib, &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        ok = scaffold_add_to_slnx(a, str_make(copy, MIN(cut, slnx_game.len)), STR("Lib/Lib.csproj"),
                                  SCAFFOLD_CPP_PROJECT, lib, &out, &error);
        CHECK(ok ? out.len > 0 : error != 0);
        arena_restore(cut_mark);
    }
    for (u32 cut = 0; cut <= slnx_game.len; ++cut) {
        ArenaMark cut_mark = arena_mark(a);
        b32 ok = scaffold_add_to_slnx(a, str_make(slnx_game.data, cut), STR("Lib/Lib.csproj"), SCAFFOLD_CPP_PROJECT,
                                      lib, &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        arena_restore(cut_mark);
    }

    // A full arena refuses instead of writing half a file.
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_add_to_sln(&tiny, with_game, STR("Lib"), STR("Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib,
                               &out, &error) && out.len == 0);
    CHECK(scaffold_vcxproj_text(&tiny, STR("Game"), game, 0).len == 0);
    CHECK(scaffold_vcxproj_text(&tiny, STR("Game"), game, SCAFFOLD_STATIC_LIBRARY).len == 0);
    CHECK(scaffold_vcxproj_text(&tiny, STR("Game"), game, SCAFFOLD_WINDOWS_APP).len == 0);
    CHECK(scaffold_winmain_text(&tiny, STR("Game")).len == 0);
    memory_shutdown(&f.memory);
}

// Every way the Toolbar maps a solution configuration onto the project.
static void test_check_project_config(const Solution* sol, u32 project, const char* config, const char* expected,
                                      const char* platform) {
    u32 index = INVALID_INDEX;
    for (u32 i = 0; i < sol->config_count; ++i) {
        char name[128];
        snprintf(name, sizeof(name), "%.*s|%.*s", (int)sol->configs[i].configuration.len,
                 sol->configs[i].configuration.data, (int)sol->configs[i].platform.len, sol->configs[i].platform.data);
        if (strcmp(name, config) == 0) index = i;
    }
    CHECK(index != INVALID_INDEX);
    if (index == INVALID_INDEX) return;
    BuildProjectConfig c;
    memset(&c, 0, sizeof(c));
    build_project_config(sol, project, index, &c);
    CHECK(c.build && c.known && c.configuration == str_cstr(expected) && c.platform == str_cstr(platform));
}

static void test_scaffold_creates_solutions_and_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_scaffold_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;

    // A blank solution in folders that do not exist yet.
    String location = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "New" PATH_SEP_STR "Deeper"));
    String sol_path = scaffold_path(&memory.permanent, location, STR("Game"), SCAFFOLD_SOLUTION, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(platform_file_exists(scratch, sol_path));
    // Nothing is overwritten.
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 2, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);

    // Projects next to the solution, and one in a folder of its own.
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(&memory.permanent, root, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 3, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 4, error, sizeof(error)));
    // A C++ static library: a .vcxproj (with its .filters) that builds a .lib.
    String engine = scaffold_path(&memory.permanent, sol_dir, STR("Engine"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, engine, SCAFFOLD_STATIC_LIBRARY, 11, error,
                          sizeof(error)));
    CHECK(platform_file_exists(scratch, str_concat(&memory.permanent, engine, STR(".filters"))));
    String engine_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_text) &&
          test_count(engine_text, "<ConfigurationType>StaticLibrary</ConfigurationType>") == 4 &&
          test_count(engine_text, "<ConfigurationType>Application</ConfigurationType>") == 0);
    String core_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, core, &core_text) &&
          test_count(core_text, "<ConfigurationType>Application</ConfigurationType>") == 4);
    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    CHECK(platform_file_exists(scratch, core) && platform_file_exists(scratch, filters) &&
          platform_file_exists(scratch, tools));
    // The C# project restores without package sources; the C++ one gets none.
    String nuget = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR "NuGet.Config"));
    String nuget_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, nuget, &nuget_text));
    CHECK(str_find(nuget_text, STR("<packageSources>\r\n    <clear />"), 0) != INVALID_INDEX);
    CHECK(str_find(nuget_text, STR("<auditSources>\r\n    <clear />"), 0) != INVALID_INDEX);
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(core),
                                                     STR(PATH_SEP_STR "NuGet.Config"))));
    // The same project again is refused and leaves the solution alone.
    String before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &before));
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 5, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);
    String after = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &after) && before == after);
    CHECK(files->used == 0 && scratch->used == 0);

    // A NuGet.Config already in the folder is kept.
    String own_dir = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Own"));
    CHECK(platform_create_directory(scratch, own_dir, 0));
    String own_nuget = str_concat(&memory.permanent, own_dir, STR(PATH_SEP_STR "NuGet.Config"));
    PlatformFile own_file;
    memset(&own_file, 0, sizeof(own_file));
    CHECK(platform_file_create(scratch, own_nuget, &own_file));
    CHECK(platform_file_write(&own_file, "<configuration />", 17));
    platform_file_close(&own_file);
    String own = scaffold_path(&memory.permanent, root, STR("Own"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, own, 0, 10, error, sizeof(error)));
    String own_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, own_nuget, &own_text) && own_text == STR("<configuration />"));

    // The solution loads with its projects, and the toolbar's
    // configurations build them.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 4 && sol.diagnostic_count == 0 && !sol.truncated);
    if (sol.project_count == 4) {
        CHECK_STR(sol.projects[0].name, "Core");
        CHECK_STR(sol.projects[1].name, "Tools");
        CHECK_STR(sol.projects[2].name, "Engine");
        // The static library is a C++ project the toolbar builds like any other.
        CHECK(sol.projects[2].kind == PROJECT_KIND_CPP && (sol.projects[2].flags & PROJECT_FLAG_LOADED));
        CHECK(build_project_buildable(&sol, 2));
        test_check_project_config(&sol, 2, "Debug|x86", "Debug", "Win32");
        test_check_project_config(&sol, 2, "Release|x64", "Release", "x64");
        CHECK(sol.projects[0].kind == PROJECT_KIND_CPP && (sol.projects[0].flags & PROJECT_FLAG_LOADED));
        CHECK(sol.projects[1].kind == PROJECT_KIND_CSHARP && (sol.projects[1].flags & PROJECT_FLAG_LOADED));
        CHECK(sol.projects[1].flags & PROJECT_FLAG_SDK_STYLE);
        CHECK_STR(sol.projects[1].path, "../../../Tools/Tools.csproj");
        CHECK(path_eq(sol.projects[1].abs_path, tools));
        // Debug|x86 builds the C++ project's Debug|Win32; C# builds Any CPU.
        test_check_project_config(&sol, 0, "Debug|x86", "Debug", "Win32");
        test_check_project_config(&sol, 0, "Release|x64", "Release", "x64");
        test_check_project_config(&sol, 1, "Debug|x64", "Debug", "AnyCPU");
    }
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    // The empty project shows Visual Studio's filters.
    b32 source_files = 0;
    for (u32 i = 0; i < tree.count; ++i) if (tree.nodes[i].label == STR("Source Files")) source_files = 1;
    CHECK(source_files);
    memory_reset_solution(&memory);

    // A .sln: the project goes in with configuration mappings.
    String classic = scaffold_path(&memory.permanent, root, STR("Classic"), SCAFFOLD_SOLUTION, 0);
    String app = scaffold_path(&memory.permanent, path_directory(classic), STR("App"), SCAFFOLD_CPP_PROJECT, 0);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, classic, STR(""), 0, 6, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, classic, app, 0, 7, error, sizeof(error)));
    CHECK(solution_load(&memory, classic, test_capacity(), &sol));
    CHECK(sol.format == SOLUTION_FORMAT_SLN && sol.project_count == 1 && sol.config_count == 4);
    CHECK(sol.diagnostic_count == 0);
    if (sol.project_count == 1) {
        CHECK_STR(sol.projects[0].path, "App\\App.vcxproj");
        CHECK(sol.projects[0].flags & PROJECT_FLAG_LOADED);
        test_check_project_config(&sol, 0, "Debug|x86", "Debug", "Win32");
    }
    memory_reset_solution(&memory);

    // A missing or broken solution is reported, and nothing is created.
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.sln"));
    String lost = scaffold_path(&memory.permanent, root, STR("Lost"), SCAFFOLD_CPP_PROJECT, 0);
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, missing, lost, 0, 8, error, sizeof(error)));
    CHECK(strstr(error, "Unable to read") != 0 && !platform_file_exists(scratch, lost));
    String broken = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Broken.sln"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    CHECK(platform_file_create(scratch, broken, &file));
    CHECK(platform_file_write(&file, "garbage", 7));
    platform_file_close(&file);
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, broken, lost, 0, 9, error, sizeof(error)));
    CHECK(strstr(error, "Unable to add the project") != 0 && !platform_file_exists(scratch, lost));
    CHECK(!platform_directory_exists(scratch, path_directory(lost)));

    // Clean up.
    String remove_files[] = { sol_path, core, filters, tools, nuget, own, own_nuget, classic, app, broken };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String app_filters = str_concat(&memory.permanent, app, STR(".filters"));
    CHECK(platform_delete_file(scratch, app_filters));
    CHECK(platform_delete_file(scratch, engine));
    CHECK(platform_delete_file(scratch, str_concat(&memory.permanent, engine, STR(".filters"))));
    String remove_dirs[] = { path_directory(core), path_directory(tools), path_directory(engine), own_dir,
                             path_directory(app), path_directory(classic), sol_dir, location, path_directory(location), root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

// A Windows Desktop Application: the linker's subsystem is Windows and the
// program starts at wWinMain; an application's subsystem switches between
// Console and Windows in the project file.
static void test_scaffold_windows_app_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    String console = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), 0);
    String windows = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), SCAFFOLD_WINDOWS_APP);
    CHECK(test_count(windows, "<ConfigurationType>Application</ConfigurationType>") == 4);
    CHECK(test_count(windows, "<SubSystem>Windows</SubSystem>") == 4 && test_count(windows, "<SubSystem>Console") == 0);
    CHECK(test_count(windows, ";_WINDOWS;") == 4 && test_count(windows, "_CONSOLE") == 0);
    CHECK(test_count(windows, "WIN32;_DEBUG;_WINDOWS;") == 1 && test_count(windows, "NDEBUG;_WINDOWS;") == 2);
    // Otherwise it is the Empty Project (the libraries MSBuild links by
    // default bring user32 and gdi32).
    CHECK(windows.len == console.len + 4 * (u32)(strlen("_WINDOWS") - strlen("_CONSOLE")) +
                             4 * (u32)(strlen("Windows") - strlen("Console")));
    CHECK(test_count(windows, "AdditionalDependencies") == 0);
    // A static library wins over a Windows application.
    String library = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), SCAFFOLD_STATIC_LIBRARY | SCAFFOLD_WINDOWS_APP);
    CHECK(test_count(library, "<SubSystem>") == 0 && test_count(library, "_WINDOWS") == 0);

    // The starter file: wWinMain registers a class, creates a window titled
    // with the project's name and runs the message loop.
    String starter = scaffold_winmain_text(a, STR("Game"));
    CHECK(str_starts_with(starter, STR("\xEF\xBB\xBF// Game.cpp : ")));
    CHECK(str_find(starter, STR("#include <windows.h>\r\n"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("int APIENTRY wWinMain(_In_ HINSTANCE hInstance,"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("RegisterClassExW(&wcex)"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("CreateWindowExW(0, kWindowClass, L\"Game\", WS_OVERLAPPEDWINDOW,"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("while (GetMessageW(&msg, nullptr, 0, 0) > 0)"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("DispatchMessageW(&msg);"), 0) != INVALID_INDEX);
    CHECK(str_find(starter, STR("PostQuitMessage(0);"), 0) != INVALID_INDEX);
    CHECK(str_ends_with_nocase(starter, STR("    return (int)msg.wParam;\r\n}\r\n")));
    // Every line ends with CRLF.
    CHECK(test_count(starter, "\n") == test_count(starter, "\r\n"));
    // A title that is not ASCII is kept byte for byte (the file is UTF-8).
    String accented = scaffold_winmain_text(a, STR("Caf\xC3\xA9"));
    CHECK(str_find(accented, STR("L\"Caf\xC3\xA9\", WS_OVERLAPPEDWINDOW"), 0) != INVALID_INDEX);

    // Switching: every <SubSystem> and the _CONSOLE / _WINDOWS macro change,
    // nothing else does.
    String out = str_make("", 0);
    u32 count = 0;
    const char* error = 0;
    CHECK(scaffold_set_subsystem(a, console, 1, &out, &count, &error) && error == 0);
    CHECK(count == 8 && out == windows);
    CHECK(scaffold_set_subsystem(a, windows, 0, &out, &count, &error));
    CHECK(count == 8 && out == console);
    // Already set: the text comes back as it was.
    CHECK(scaffold_set_subsystem(a, windows, 1, &out, &count, &error));
    CHECK(count == 0 && out.data == windows.data && out.len == windows.len);
    // Other macros, and _CONSOLE outside a list entry, are left alone; spaces
    // around entries are kept.
    String spaced = STR("<Project>\n  <ItemDefinitionGroup Condition=\"x\">\n    <ClCompile>\n"
                        "      <PreprocessorDefinitions> MY_CONSOLE; _CONSOLE ;%(PreprocessorDefinitions)"
                        "</PreprocessorDefinitions>\n    </ClCompile>\n    <Link>\n      <SubSystem> Console </SubSystem>\n"
                        "    </Link>\n  </ItemDefinitionGroup>\n</Project>\n");
    CHECK(scaffold_set_subsystem(a, spaced, 1, &out, &count, &error) && count == 2);
    CHECK(str_find(out, STR("<PreprocessorDefinitions> MY_CONSOLE; _WINDOWS ;%(PreprocessorDefinitions)"), 0) !=
          INVALID_INDEX);
    CHECK(str_find(out, STR("<SubSystem> Windows </SubSystem>"), 0) != INVALID_INDEX);
    // A <SubSystem> outside an item definition's <Link> is not the linker's.
    String elsewhere = STR("<Project>\n  <PropertyGroup>\n    <SubSystem>Console</SubSystem>\n  </PropertyGroup>\n"
                           "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />\n</Project>\n");
    CHECK(scaffold_set_subsystem(a, elsewhere, 1, &out, &count, &error) && count == 1);
    CHECK(str_find(out, STR("<PropertyGroup>\n    <SubSystem>Console</SubSystem>"), 0) != INVALID_INDEX);
    // A project that sets none gets one item definition for every
    // configuration, before the C++ targets, with the file's line endings.
    CHECK(str_find(out, STR("  <ItemDefinitionGroup>\n    <Link>\n      <SubSystem>Windows</SubSystem>\n    </Link>\n"
                            "  </ItemDefinitionGroup>\n  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />"),
                   0) != INVALID_INDEX);
    String bare = STR("<Project>\r\n  <ItemDefinitionGroup>\r\n    <ClCompile>\r\n      <PreprocessorDefinitions>"
                      "_CONSOLE</PreprocessorDefinitions>\r\n    </ClCompile>\r\n  </ItemDefinitionGroup>\r\n</Project>\r\n");
    CHECK(scaffold_set_subsystem(a, bare, 1, &out, &count, &error) && count == 2);
    CHECK(str_ends_with_nocase(out, STR("<PreprocessorDefinitions>_WINDOWS</PreprocessorDefinitions>\r\n"
                                        "    </ClCompile>\r\n  </ItemDefinitionGroup>\r\n  <ItemDefinitionGroup>\r\n"
                                        "    <Link>\r\n      <SubSystem>Windows</SubSystem>\r\n    </Link>\r\n"
                                        "  </ItemDefinitionGroup>\r\n</Project>\r\n")));

    // Refused: what builds no program, and what is not a project.
    String static_library = scaffold_vcxproj_text(a, STR("Engine"), scaffold_guid(2), SCAFFOLD_STATIC_LIBRARY);
    CHECK(!scaffold_set_subsystem(a, static_library, 1, &out, &count, &error) && error != 0 && out.len == 0);
    CHECK(strstr(error, "does not build a program") != 0);
    String makefile = STR("<Project>\n  <PropertyGroup>\n    <ConfigurationType>Makefile</ConfigurationType>\n"
                          "  </PropertyGroup>\n</Project>\n");
    CHECK(!scaffold_set_subsystem(a, makefile, 0, &out, &count, &error) && error != 0);
    CHECK(!scaffold_set_subsystem(a, STR("<Other />"), 1, &out, &count, &error) && error != 0);
    CHECK(!scaffold_set_subsystem(a, STR(""), 1, &out, &count, &error) && error != 0);
    CHECK(!scaffold_set_subsystem(a, STR("<Project><ItemDefinitionGroup>"), 1, &out, &count, &error) && error != 0);
    // Every cut of a project is refused or edited, never read past its end.
    for (u32 cut = 0; cut <= console.len; cut += 7) {
        ArenaMark cut_mark = arena_mark(a);
        b32 ok = scaffold_set_subsystem(a, str_make(console.data, cut), 1, &out, &count, &error);
        CHECK(ok ? out.len != 0 || cut == 0 : error != 0);
        arena_restore(cut_mark);
    }
    // A full arena refuses instead of writing half a file.
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_set_subsystem(&tiny, console, 1, &out, &count, &error) && out.len == 0 && error != 0);
    CHECK(!scaffold_set_subsystem(&tiny, bare, 1, &out, &count, &error) && out.len == 0 && error != 0);
    memory_shutdown(&f.memory);
}

static void test_scaffold_creates_windows_apps(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_winapp_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));

    // Add New Project > Windows Desktop Application: the project, its
    // .filters and its Viewer.cpp, listed in both.
    String viewer = scaffold_path(&memory.permanent, sol_dir, STR("Viewer"), SCAFFOLD_CPP_PROJECT, 1);
    String viewer_dir = path_directory(viewer);
    String viewer_filters = str_concat(&memory.permanent, viewer, STR(".filters"));
    String viewer_cpp = str_concat(&memory.permanent, viewer_dir, STR(PATH_SEP_STR "Viewer.cpp"));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, viewer, SCAFFOLD_WINDOWS_APP, 2, error,
                          sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    String text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, viewer, &text));
    CHECK(test_count(text, "<SubSystem>Windows</SubSystem>") == 4 && test_count(text, "_CONSOLE") == 0);
    CHECK(test_count(text, "<ClCompile Include=\"Viewer.cpp\" />") == 1);
    String filters_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, viewer_filters, &filters_text));
    CHECK(str_find(filters_text, STR("<ClCompile Include=\"Viewer.cpp\">\r\n      <Filter>Source Files</Filter>"), 0) !=
          INVALID_INDEX);
    String starter = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, viewer_cpp, &starter));
    CHECK(starter == scaffold_winmain_text(&memory.permanent, STR("Viewer")));
    String sol_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &sol_text) &&
          str_find(sol_text, STR("Viewer/Viewer.vcxproj"), 0) != INVALID_INDEX);
    // The solution loads it as a C++ project with its file.
    Solution sol;
    memset(&sol, 0, sizeof(sol));
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol) && sol.project_count == 1);
    if (sol.project_count == 1) {
        const Project* p = &sol.projects[0];
        CHECK(p->kind == PROJECT_KIND_CPP && (p->flags & PROJECT_FLAG_LOADED));
        u32 sources = 0;
        for (u32 i = 0; i < p->item_count; ++i) {
            const ProjectItem* item = &sol.items[p->first_item + i];
            if (item->item_type == STR("ClCompile")) {
                ++sources;
                CHECK(path_file_name(item->abs_path) == STR("Viewer.cpp") && item->virtual_dir == STR("Source Files"));
            }
        }
        CHECK(sources == 1);
    }
    memory_reset_solution(&memory);
    // A file in the way is not overwritten, and nothing is created.
    String blocked = scaffold_path(&memory.permanent, sol_dir, STR("Blocked"), SCAFFOLD_CPP_PROJECT, 1);
    String blocked_cpp = str_concat(&memory.permanent, path_directory(blocked), STR(PATH_SEP_STR "Blocked.cpp"));
    char blocked_dir[1024];
    snprintf(blocked_dir, sizeof(blocked_dir), "%.*s", (int)path_directory(blocked).len, path_directory(blocked).data);
    CHECK(test_make_directory(blocked_dir));
    PlatformFile in_the_way;
    memset(&in_the_way, 0, sizeof(in_the_way));
    CHECK(platform_file_create(scratch, blocked_cpp, &in_the_way));
    CHECK(platform_file_write(&in_the_way, "int x;\n", 7));
    platform_file_close(&in_the_way);
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, blocked, SCAFFOLD_WINDOWS_APP, 3, error,
                           sizeof(error)));
    CHECK(strstr(error, "already exists") != 0 && !platform_file_exists(scratch, blocked));
    String kept = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, blocked_cpp, &kept) && kept == STR("int x;\n"));

    // The subsystem of a project on disk: Console, then Windows again.
    CHECK(scaffold_set_project_subsystem(files, scratch, viewer, 0, error, sizeof(error)) && error[0] == 0);
    CHECK(files->used == 0 && scratch->used == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, viewer, &text));
    CHECK(test_count(text, "<SubSystem>Console</SubSystem>") == 4 && test_count(text, ";_CONSOLE;") == 4);
    CHECK(test_count(text, "<SubSystem>Windows") == 0 && test_count(text, "_WINDOWS") == 0);
    CHECK(str_starts_with(text, STR("\xEF\xBB\xBF")));   // the byte order mark stays
    CHECK(scaffold_set_project_subsystem(files, scratch, viewer, 1, error, sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, viewer, &text));
    CHECK(test_count(text, "<SubSystem>Windows</SubSystem>") == 4 && test_count(text, "_CONSOLE") == 0);
    // Refused: not a C++ project, a static library, a file that is missing.
    CHECK(!scaffold_set_project_subsystem(files, scratch, sol_path, 1, error, sizeof(error)));
    CHECK(strstr(error, "Only C++ projects") != 0);
    String engine = scaffold_path(&memory.permanent, sol_dir, STR("Engine"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, engine, SCAFFOLD_STATIC_LIBRARY, 4, error,
                          sizeof(error)));
    String engine_before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_before));
    CHECK(!scaffold_set_project_subsystem(files, scratch, engine, 1, error, sizeof(error)));
    CHECK(strstr(error, "does not build a program") != 0);
    String engine_after = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_after) && engine_before == engine_after);
    String missing = str_concat(&memory.permanent, sol_dir, STR(PATH_SEP_STR "Missing.vcxproj"));
    CHECK(!scaffold_set_project_subsystem(files, scratch, missing, 1, error, sizeof(error)));
    CHECK(strstr(error, "Unable to read the project") != 0);
    CHECK(files->used == 0 && scratch->used == 0);

    // Clean up.
    String remove_files[] = { viewer, viewer_filters, viewer_cpp, blocked_cpp, engine,
                              str_concat(&memory.permanent, engine, STR(".filters")), sol_path };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String remove_dirs[] = { viewer_dir, path_directory(blocked), path_directory(engine), sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

// Add New Item: the names, item types and project edits Visual Studio makes.
static void test_scaffold_item_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;

    CHECK_STR(scaffold_item_name(a, STR("Source"), STR(".cpp")), "Source.cpp");
    CHECK_STR(scaffold_item_name(a, STR("main.c"), STR(".cpp")), "main.c");
    CHECK_STR(scaffold_item_name(a, STR("My.Game"), STR(".cs")), "My.Game");

    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.cpp")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.C")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.ixx")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.hpp")), "ClInclude") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("notes.txt")), "None") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CSHARP_PROJECT, STR("A.cs")), "Compile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CSHARP_PROJECT, STR("a.cpp")), "None") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("ClCompile")), "Source Files") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("ClInclude")), "Header Files") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("None")), "") == 0);

    CHECK(scaffold_is_sdk_project(scaffold_csproj_text(a)));
    CHECK(scaffold_is_sdk_project(STR("<Project>\n  <Sdk Name=\"Microsoft.NET.Sdk\" />\n</Project>")));
    CHECK(scaffold_is_sdk_project(STR("<Project>\n  <Import Project=\"Sdk.props\" Sdk=\"Microsoft.NET.Sdk\" />\n</Project>")));
    CHECK(!scaffold_is_sdk_project(scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), 0)));
    CHECK(!scaffold_is_sdk_project(scaffold_vcxproj_text(a, STR("Engine"), scaffold_guid(1), SCAFFOLD_STATIC_LIBRARY)));
    CHECK(!scaffold_is_sdk_project(STR("<Other Sdk=\"x\" />")));
    CHECK(!scaffold_is_sdk_project(STR("")));

    String out = str_make("", 0);
    const char* error = 0;
    String vcxproj = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), 0);
    // An Empty Project is a console application in every configuration; a
    // Static Library builds a .lib (no linker subsystem, _LIB like Visual
    // Studio's template) and is otherwise the same project.
    String library = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), SCAFFOLD_STATIC_LIBRARY);
    CHECK(test_count(vcxproj, "<ConfigurationType>Application</ConfigurationType>") == 4);
    CHECK(test_count(vcxproj, "<SubSystem>Console</SubSystem>") == 4);
    CHECK(test_count(vcxproj, ";_CONSOLE;") == 4 && test_count(vcxproj, "_LIB") == 0);
    CHECK(test_count(library, "<ConfigurationType>StaticLibrary</ConfigurationType>") == 4);
    CHECK(test_count(library, "<ConfigurationType>Application</ConfigurationType>") == 0);
    CHECK(test_count(library, "<SubSystem>") == 0 && test_count(library, "_CONSOLE") == 0);
    CHECK(test_count(library, "WIN32;_DEBUG;_LIB;") == 1 && test_count(library, "NDEBUG;_LIB;") == 2);
    CHECK(str_find(library, STR("<ProjectGuid>{"), 0) != INVALID_INDEX &&
          str_find(library, STR("<RootNamespace>Game</RootNamespace>"), 0) != INVALID_INDEX);
    // The new <ItemGroup> goes before the import of the C++ targets, with
    // the file's line endings.
    CHECK(scaffold_add_item(a, vcxproj, STR("ClCompile"), STR("Source.cpp"), STR(""), &out, &error));
    u32 group = str_find(out, STR("  <ItemGroup>\r\n    <ClCompile Include=\"Source.cpp\" />\r\n  </ItemGroup>\r\n"
                                  "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />"), 0);
    CHECK(group != INVALID_INDEX && out.len == vcxproj.len + 71);
    // A filters file gets the item under its filter, last in <Project>.
    String filters = scaffold_filters_text(a);
    CHECK(scaffold_add_item(a, filters, STR("ClInclude"), STR("inc\\A&B;$x.h"), STR("Header Files"), &out, &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <ClInclude Include=\"inc\\A&amp;B%3B%24x.h\">\r\n"
                                        "      <Filter>Header Files</Filter>\r\n    </ClInclude>\r\n  </ItemGroup>\r\n"
                                        "</Project>\r\n")));
    // A legacy C# project: before the C# targets.
    String legacy = STR("<Project ToolsVersion=\"15.0\">\n  <ItemGroup>\n    <Compile Include=\"A.cs\" />\n  </ItemGroup>\n"
                        "  <Import Project=\"$(MSBuildToolsPath)\\Microsoft.CSharp.targets\" />\n</Project>");
    CHECK(scaffold_add_item(a, legacy, STR("Compile"), STR("B.cs"), STR(""), &out, &error));
    CHECK_STR(out, "<Project ToolsVersion=\"15.0\">\n  <ItemGroup>\n    <Compile Include=\"A.cs\" />\n  </ItemGroup>\n"
                   "  <ItemGroup>\n    <Compile Include=\"B.cs\" />\n  </ItemGroup>\n"
                   "  <Import Project=\"$(MSBuildToolsPath)\\Microsoft.CSharp.targets\" />\n</Project>");
    // A closing tag sharing its line gets one of its own.
    CHECK(scaffold_add_item(a, STR("<Project><PropertyGroup /></Project>"), STR("None"), STR("x.txt"), STR(""), &out,
                            &error));
    CHECK_STR(out, "<Project><PropertyGroup />\n  <ItemGroup>\n    <None Include=\"x.txt\" />\n  </ItemGroup>\n  </Project>");

    // What is not a project is refused, never read past.
    const char* refused[] = { "", "<Solution />", "<Project", "<Project />", "<Project>\n<ItemGroup>\n</Project>",
                              "garbage" };
    for (u32 i = 0; i < ARRAY_COUNT(refused); ++i) {
        CHECK(!scaffold_add_item(a, str_cstr(refused[i]), STR("None"), STR("x.txt"), STR(""), &out, &error) && error &&
              out.len == 0);
    }
    CHECK(!scaffold_add_item(a, vcxproj, STR(""), STR("x.txt"), STR(""), &out, &error));
    // Every prefix of a project is either edited or refused.
    static char copy[16384];
    for (u32 cut = 0; cut < vcxproj.len && cut < sizeof(copy); cut += 7) {
        memcpy(copy, vcxproj.data, cut);
        b32 ok = scaffold_add_item(a, str_make(copy, cut), STR("ClCompile"), STR("a.cpp"), STR(""), &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        scaffold_is_sdk_project(str_make(copy, cut));
    }
    // A full arena refuses the edit.
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_add_item(&tiny, vcxproj, STR("ClCompile"), STR("a.cpp"), STR(""), &out, &error) && error);
    CHECK(scaffold_nuget_config_text(&tiny).len == 0);
    memory_shutdown(&f.memory);
}

// Renaming rewrites exactly the entries that name the file, wherever and
// however a project or solution writes them, and nothing else.
static void test_scaffold_rename_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
#if defined(_WIN32)
    String dir = STR("C:\\src\\Game");
    String old_path = STR("C:\\src\\Game\\src\\Old.cpp");
    String solution_dir = STR("C:\\src");
    String project_path = STR("C:\\src\\Game\\Game.vcxproj");
#else
    String dir = STR("/src/Game");
    String old_path = STR("/src/Game/src/Old.cpp");
    String solution_dir = STR("/src");
    String project_path = STR("/src/Game/Game.vcxproj");
#endif

    CHECK(scaffold_check_file_name(STR("New.cpp")) == 0);
    CHECK(scaffold_check_file_name(STR("Na#me & 100%.cpp")) == 0);
    CHECK(scaffold_check_file_name(STR("")) != 0);
    CHECK(scaffold_check_file_name(STR("a/b.cpp")) != 0);
    CHECK(scaffold_check_file_name(STR("a\\b.cpp")) != 0);
    CHECK(scaffold_check_file_name(STR("a?.cpp")) != 0);
    CHECK(scaffold_check_file_name(STR("a.cpp.")) != 0);
    CHECK(scaffold_check_file_name(STR(" a.cpp")) != 0);
    CHECK(scaffold_check_file_name(STR("..")) != 0);
    CHECK(scaffold_check_file_name(STR("con.h")) != 0);
    CHECK(scaffold_check_file_name(STR("LPT1")) != 0);
    char long_name[SCAFFOLD_FILE_NAME_MAX + 2];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    CHECK(scaffold_check_file_name(str_cstr(long_name)) != 0);
    long_name[SCAFFOLD_FILE_NAME_MAX] = 0;
    CHECK(scaffold_check_file_name(str_cstr(long_name)) == 0);

    // Every spelling of the item is renamed: case, separators, a ".." that
    // comes back, the project directory property and a list entry; its
    // folder stays as written. Other files, wildcards and other properties
    // are left alone.
    String project = STR(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        "<Project DefaultTargets=\"Build\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\r\n"
        "  <ItemGroup>\r\n"
        "    <ClCompile Include=\"src\\Old.cpp\" />\r\n"
        "    <ClCompile Include=\"src\\Older.cpp\" />\r\n"
        "    <ClCompile Include=\"SRC/old.CPP\">\r\n"
        "      <ExcludedFromBuild>true</ExcludedFromBuild>\r\n"
        "    </ClCompile>\r\n"
        "    <None Include=\"a.txt; ..\\Game\\src\\Old.cpp ;b.txt\" />\r\n"
        "    <ClCompile Include=\"$(ProjectDir)src\\Old.cpp\" />\r\n"
        "    <ClCompile Include=\"$(Other)src\\Old.cpp\" />\r\n"
        "    <ClCompile Include=\"src\\*.cpp\" />\r\n"
        "    <ClCompile Update=\"src\\Old.cpp\" Remove=\"other\\Old.cpp\" />\r\n"
        "  </ItemGroup>\r\n"
        "  <Import Project=\"src\\Old.cpp\" />\r\n"
        "</Project>\r\n");
    String out = str_make("", 0);
    u32 count = 0;
    const char* error = 0;
    CHECK(scaffold_rename_item(a, project, dir, old_path, STR("New Name.cpp"), &out, &count, &error));
    CHECK(count == 5 && error == 0);
    CHECK_STR(out, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<Project DefaultTargets=\"Build\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\r\n"
                   "  <ItemGroup>\r\n"
                   "    <ClCompile Include=\"src\\New Name.cpp\" />\r\n"
                   "    <ClCompile Include=\"src\\Older.cpp\" />\r\n"
                   "    <ClCompile Include=\"SRC/New Name.cpp\">\r\n"
                   "      <ExcludedFromBuild>true</ExcludedFromBuild>\r\n"
                   "    </ClCompile>\r\n"
                   "    <None Include=\"a.txt; ..\\Game\\src\\New Name.cpp ;b.txt\" />\r\n"
                   "    <ClCompile Include=\"$(ProjectDir)src\\New Name.cpp\" />\r\n"
                   "    <ClCompile Include=\"$(Other)src\\Old.cpp\" />\r\n"
                   "    <ClCompile Include=\"src\\*.cpp\" />\r\n"
                   "    <ClCompile Update=\"src\\New Name.cpp\" Remove=\"other\\Old.cpp\" />\r\n"
                   "  </ItemGroup>\r\n"
                   "  <Import Project=\"src\\Old.cpp\" />\r\n"
                   "</Project>\r\n");
    // The new name is escaped for MSBuild and XML; an escaped old name is found.
    String escaped = STR("<Project>\n  <ItemGroup>\n    <None Include=\"src\\O%6Cd.cpp\" />\n  </ItemGroup>\n</Project>\n");
    CHECK(scaffold_rename_item(a, escaped, dir, old_path, STR("A&B;100%.cpp"), &out, &count, &error) && count == 1);
    CHECK(test_count(out, "Include=\"src\\A&amp;B%3B100%25.cpp\"") == 1);
    // A text without the file comes back as it is; one that is not a project is refused.
    String other = STR("<Project>\n  <ItemGroup>\n    <None Include=\"x.txt\" />\n  </ItemGroup>\n</Project>\n");
    CHECK(scaffold_rename_item(a, other, dir, old_path, STR("New.cpp"), &out, &count, &error));
    CHECK(count == 0 && out == other);
    CHECK(!scaffold_rename_item(a, STR("<Solution />"), dir, old_path, STR("New.cpp"), &out, &count, &error));
    CHECK(error != 0);
    CHECK(!scaffold_rename_item(a, STR("<Project><ItemGroup>"), dir, old_path, STR("New.cpp"), &out, &count, &error));
    CHECK(!scaffold_rename_item(a, STR("garbage"), dir, old_path, STR("New.cpp"), &out, &count, &error));

    // A .sln: the project's path and name, and a solution item on both sides
    // of its line; another project with the same file name is left alone.
#if defined(_WIN32)
    String renamed_project = STR("C:\\src\\Game\\Game.vcxproj");
    String readme = STR("C:\\src\\docs\\Readme.md");
#else
    String renamed_project = STR("/src/Game/Game.vcxproj");
    String readme = STR("/src/docs/Readme.md");
#endif
    String sln = STR(
        "\r\nMicrosoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Game\", \"Game\\Game.vcxproj\", \"{11111111-1111-1111-1111-111111111111}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Other\", \"Other\\Game.vcxproj\", \"{22222222-2222-2222-2222-222222222222}\"\r\n"
        "EndProject\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Docs\", \"Docs\", \"{33333333-3333-3333-3333-333333333333}\"\r\n"
        "\tProjectSection(SolutionItems) = preProject\r\n"
        "\t\tdocs\\Readme.md = docs\\Readme.md\r\n"
        "\tEndProjectSection\r\n"
        "EndProject\r\n"
        "Global\r\nEndGlobal\r\n");
    CHECK(scaffold_rename_in_solution(a, sln, 0, solution_dir, renamed_project, STR("Engine.vcxproj"), STR("Engine"),
                                      &out, &count, &error));
    CHECK(count == 2);
    CHECK(test_count(out, "= \"Engine\", \"Game\\Engine.vcxproj\", \"{11111111") == 1);
    CHECK(test_count(out, "= \"Other\", \"Other\\Game.vcxproj\"") == 1);
    CHECK(out.len == sln.len + 2 * (STR("Engine").len - STR("Game").len));
    CHECK(scaffold_rename_in_solution(a, sln, 0, solution_dir, readme, STR("ReadMe2.md"), STR(""), &out, &count,
                                      &error));
    CHECK(count == 2 && test_count(out, "\t\tdocs\\ReadMe2.md = docs\\ReadMe2.md\r\n") == 1);
    CHECK(test_count(out, "= \"Game\", \"Game\\Game.vcxproj\"") == 1);
    String projects[4];
    CHECK(scaffold_solution_projects(a, sln, 0, solution_dir, projects, 4) == 2);
    CHECK(path_eq(projects[0], renamed_project));
    CHECK(scaffold_solution_projects(a, sln, 0, solution_dir, projects, 1) == 1);
    CHECK(!scaffold_rename_in_solution(a, STR("not a solution"), 0, solution_dir, readme, STR("x.md"), STR(""), &out,
                                       &count, &error));

    // A .slnx: the project's path, a dependency on it and a solution item.
    String slnx = STR(
        "<Solution>\r\n"
        "  <Folder Name=\"/Docs/\">\r\n"
        "    <File Path=\"docs/Readme.md\" />\r\n"
        "  </Folder>\r\n"
        "  <Project Path=\"Game/Game.vcxproj\" />\r\n"
        "  <Project Path=\"Tools/Tools.csproj\">\r\n"
        "    <BuildDependency Project=\"Game/Game.vcxproj\" />\r\n"
        "  </Project>\r\n"
        "</Solution>\r\n");
    CHECK(scaffold_rename_in_solution(a, slnx, 1, solution_dir, renamed_project, STR("Engine.vcxproj"),
                                      STR("Engine"), &out, &count, &error));
    CHECK(count == 2 && test_count(out, "Game/Engine.vcxproj") == 2 && test_count(out, "Game.vcxproj") == 0);
    CHECK(scaffold_rename_in_solution(a, slnx, 1, solution_dir, readme, STR("A&B.md"), STR(""), &out, &count,
                                      &error));
    CHECK(count == 1 && test_count(out, "<File Path=\"docs/A&amp;B.md\" />") == 1);
    CHECK(scaffold_solution_projects(a, slnx, 1, solution_dir, projects, 4) == 2);
    CHECK(path_eq(path_file_name(projects[1]), STR("Tools.csproj")));
    CHECK(!scaffold_rename_in_solution(a, STR("<Project />"), 1, solution_dir, readme, STR("x.md"), STR(""), &out,
                                       &count, &error));
    (void)project_path;

    // Damaged input never reads out of bounds; a full arena refuses.
    for (u32 cut = 0; cut < project.len; cut += 7) {
        char copy[2048];
        CHECK(cut < sizeof(copy));
        memcpy(copy, project.data, cut);
        b32 ok = scaffold_rename_item(a, str_make(copy, cut), dir, old_path, STR("N.cpp"), &out, &count, &error);
        CHECK(ok || error != 0);
    }
    for (u32 cut = 0; cut < sln.len; cut += 5) {
        char copy[2048];
        CHECK(cut < sizeof(copy));
        memcpy(copy, sln.data, cut);
        b32 ok = scaffold_rename_in_solution(a, str_make(copy, cut), 0, solution_dir, renamed_project,
                                             STR("E.vcxproj"), STR("E"), &out, &count, &error);
        CHECK(ok || error != 0);
        scaffold_solution_projects(a, str_make(copy, cut), 0, solution_dir, projects, 4);
    }
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_rename_item(&tiny, project, dir, old_path, STR("New.cpp"), &out, &count, &error) && error);
    memory_shutdown(&f.memory);
}

// Renaming on disk: the file, the project and solution files that list it,
// the tabs' paths aside; a refused rename changes nothing.
static void test_scaffold_renames_files(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_rename_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    Arena* p = &memory.permanent;
    String sol_path = scaffold_path(p, root, STR("Game"), SCAFFOLD_SOLUTION, 0);
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(p, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 0);
    String app = scaffold_path(p, sol_dir, STR("App"), SCAFFOLD_CPP_PROJECT, 0);
    String tools = scaffold_path(p, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 0);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, SCAFFOLD_STATIC_LIBRARY, 2, error,
                          sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, app, 0, 3, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 4, error, sizeof(error)));
    CHECK(scaffold_create_reference(files, scratch, app, SCAFFOLD_PROJECT_REFERENCE, core, STR(""), error,
                                    sizeof(error)));
    String core_dir = path_directory(core);
    String source = str_concat(p, core_dir, STR(PATH_SEP_STR "Source.cpp"));
    String renamed = str_concat(p, core_dir, STR(PATH_SEP_STR "Engine.cpp"));
    String code = str_concat(p, path_directory(tools), STR(PATH_SEP_STR "Code.cs"));
    CHECK(scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(scaffold_create_item(files, scratch, tools, code, error, sizeof(error)));
    String filters = str_concat(p, core, STR(".filters"));

    // A C++ item: the file, the project and its filters.
    CHECK(scaffold_rename(files, scratch, sol_path, core, source, renamed, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(!platform_file_exists(scratch, source) && platform_file_exists(scratch, renamed));
    String text = str_make("", 0);
    CHECK(platform_read_file(p, scratch, core, &text));
    CHECK(test_count(text, "Include=\"Engine.cpp\"") == 1 && test_count(text, "Source.cpp") == 0);
    CHECK(str_starts_with(text, STR("\xEF\xBB\xBF")));
    CHECK(platform_read_file(p, scratch, filters, &text));
    CHECK(test_count(text, "Include=\"Engine.cpp\"") == 1 && test_count(text, "Source.cpp") == 0);
    // A change of case alone is a rename too.
    String cased = str_concat(p, core_dir, STR(PATH_SEP_STR "engine.cpp"));
    CHECK(scaffold_rename(files, scratch, sol_path, core, renamed, cased, error, sizeof(error)));
    CHECK(platform_read_file(p, scratch, core, &text) && test_count(text, "Include=\"engine.cpp\"") == 1);
    // An SDK-style C# project includes its .cs files by itself: only the disk changes.
    String tools_before = str_make("", 0);
    CHECK(platform_read_file(p, scratch, tools, &tools_before));
    String code2 = str_concat(p, path_directory(tools), STR(PATH_SEP_STR "Program2.cs"));
    CHECK(scaffold_rename(files, scratch, sol_path, tools, code, code2, error, sizeof(error)));
    CHECK(platform_file_exists(scratch, code2) && platform_read_file(p, scratch, tools, &text) && text == tools_before);

    // Refused: a name another file has, a bad name, another folder, a
    // missing file. Nothing changes.
    String core_before = str_make("", 0);
    CHECK(platform_read_file(p, scratch, core, &core_before));
    String taken = str_concat(p, core_dir, STR(PATH_SEP_STR "Taken.cpp"));
    CHECK(scaffold_create_item(files, scratch, core, taken, error, sizeof(error)));
    CHECK(platform_read_file(p, scratch, core, &core_before));
    CHECK(!scaffold_rename(files, scratch, sol_path, core, cased, taken, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0 && platform_file_exists(scratch, cased));
    CHECK(!scaffold_rename(files, scratch, sol_path, core, cased, str_concat(p, core_dir, STR(PATH_SEP_STR "a?.cpp")),
                           error, sizeof(error)));
    CHECK(!scaffold_rename(files, scratch, sol_path, core, cased, str_concat(p, root, STR(PATH_SEP_STR "x.cpp")), error,
                           sizeof(error)));
    CHECK(strstr(error, "only the name") != 0);
    CHECK(!scaffold_rename(files, scratch, sol_path, core, source, str_concat(p, core_dir, STR(PATH_SEP_STR "y.cpp")),
                           error, sizeof(error)));
    CHECK(strstr(error, "does not exist") != 0);
    CHECK(platform_read_file(p, scratch, core, &text) && text == core_before);
    CHECK(files->used == 0 && scratch->used == 0);

    // A project: its file, filters, the solution's path and name, and the
    // reference of the project that uses it.
    String engine = str_concat(p, core_dir, STR(PATH_SEP_STR "Engine.vcxproj"));
    CHECK(scaffold_rename(files, scratch, sol_path, core, core, engine, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(!platform_file_exists(scratch, core) && platform_file_exists(scratch, engine));
    CHECK(!platform_file_exists(scratch, filters) &&
          platform_file_exists(scratch, str_concat(p, engine, STR(".filters"))));
    CHECK(platform_read_file(p, scratch, sol_path, &text));
    CHECK(test_count(text, "\"Engine\", \"Core\\Engine.vcxproj\"") == 1 && test_count(text, "Core.vcxproj") == 0);
    CHECK(platform_read_file(p, scratch, app, &text));
    CHECK(test_count(text, "Engine.vcxproj") == 1 && test_count(text, "Core.vcxproj") == 0);
    // A project keeps its extension; only C++ and C# projects are renamed.
    CHECK(!scaffold_rename(files, scratch, sol_path, engine, engine, str_concat(p, core_dir, STR(PATH_SEP_STR "E.txt")),
                           error, sizeof(error)));
    CHECK(platform_file_exists(scratch, engine));

    // The solution loads with the new names.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 3 && sol.diagnostic_count == 0);
    b32 found_project = 0, found_item = 0;
    for (u32 i = 0; i < sol.project_count; ++i) {
        if (path_eq(sol.projects[i].abs_path, engine)) found_project = sol.projects[i].name == STR("Engine");
    }
    for (u32 i = 0; i < sol.item_count; ++i) {
        if (path_eq(sol.items[i].abs_path, cased)) found_item = sol.items[i].virtual_dir == STR("Source Files");
    }
    CHECK(found_project && found_item);
    memory_reset_solution(&memory);

    // A file of an opened folder: only the disk.
    String folder = str_concat(p, root, STR(PATH_SEP_STR));
    String loose = str_concat(p, root, STR(PATH_SEP_STR "notes.txt"));
    String loose2 = str_concat(p, root, STR(PATH_SEP_STR "notes2.txt"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    CHECK(platform_file_create(scratch, loose, &file));
    platform_file_close(&file);
    CHECK(scaffold_rename(files, scratch, folder, STR(""), loose, loose2, error, sizeof(error)));
    CHECK(platform_file_exists(scratch, loose2) && !platform_file_exists(scratch, loose));

    String app_dir = path_directory(app);
    String tools_dir = path_directory(tools);
    String remove_files[] = { sol_path, engine, str_concat(p, engine, STR(".filters")), cased, taken, app,
                              str_concat(p, app, STR(".filters")), tools,
                              str_concat(p, tools_dir, STR(PATH_SEP_STR "NuGet.Config")), code2, loose2 };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String remove_dirs[] = { core_dir, app_dir, tools_dir, sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

// Deleting removes exactly the entries that name the file: the whole item
// (and its group when it empties), or its entry of a list; a project goes
// from the solution with every line about it.
static void test_scaffold_delete_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
#if defined(_WIN32)
    String dir = STR("C:\\src\\Game");
    String old_path = STR("C:\\src\\Game\\src\\Old.cpp");
    String solution_dir = STR("C:\\src");
    String game = STR("C:\\src\\Game\\Game.vcxproj");
    String readme = STR("C:\\src\\docs\\Readme.md");
#else
    String dir = STR("/src/Game");
    String old_path = STR("/src/Game/src/Old.cpp");
    String solution_dir = STR("/src");
    String game = STR("/src/Game/Game.vcxproj");
    String readme = STR("/src/docs/Readme.md");
#endif
    String project = STR(
        "<Project>\r\n"
        "  <ItemGroup>\r\n"
        "    <ClCompile Include=\"src\\Old.cpp\" />\r\n"
        "    <ClCompile Include=\"src\\Keep.cpp\" />\r\n"
        "    <None Include=\"a.txt;SRC/old.cpp;b.txt\" />\r\n"
        "  </ItemGroup>\r\n"
        "  <ItemGroup>\r\n"
        "    <ClCompile Include=\"$(ProjectDir)src\\Old.cpp\">\r\n"
        "      <Filter>Source Files</Filter>\r\n"
        "    </ClCompile>\r\n"
        "  </ItemGroup>\r\n"
        "  <ItemGroup>\r\n"
        "    <ClCompile Include=\"src\\*.cpp\" />\r\n"
        "  </ItemGroup>\r\n"
        "  <Import Project=\"src\\Old.cpp\" />\r\n"
        "</Project>\r\n");
    String out = str_make("", 0);
    u32 count = 0;
    const char* error = 0;
    CHECK(scaffold_remove_item(a, project, dir, old_path, &out, &count, &error));
    CHECK(count == 3 && error == 0);
    CHECK_STR(out, "<Project>\r\n"
                   "  <ItemGroup>\r\n"
                   "    <ClCompile Include=\"src\\Keep.cpp\" />\r\n"
                   "    <None Include=\"a.txt;b.txt\" />\r\n"
                   "  </ItemGroup>\r\n"
                   "  <ItemGroup>\r\n"
                   "    <ClCompile Include=\"src\\*.cpp\" />\r\n"
                   "  </ItemGroup>\r\n"
                   "  <Import Project=\"src\\Old.cpp\" />\r\n"
                   "</Project>\r\n");
    String other = STR("<Project>\n  <ItemGroup>\n    <None Include=\"x.txt\" />\n  </ItemGroup>\n</Project>\n");
    CHECK(scaffold_remove_item(a, other, dir, old_path, &out, &count, &error) && count == 0 && out == other);
    CHECK(!scaffold_remove_item(a, STR("<Solution />"), dir, old_path, &out, &count, &error) && error);
    CHECK(!scaffold_remove_item(a, STR("<Project><ItemGroup>"), dir, old_path, &out, &count, &error));

    // A .sln: a project's block and every line with its GUID; a solution item's line.
    String sln = STR(
        "\r\nMicrosoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"App\", \"App\\App.vcxproj\", \"{22222222-2222-2222-2222-222222222222}\"\r\n"
        "\tProjectSection(ProjectDependencies) = postProject\r\n"
        "\t\t{11111111-1111-1111-1111-111111111111} = {11111111-1111-1111-1111-111111111111}\r\n"
        "\tEndProjectSection\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Game\", \"Game\\Game.vcxproj\", \"{11111111-1111-1111-1111-111111111111}\"\r\n"
        "EndProject\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Docs\", \"Docs\", \"{33333333-3333-3333-3333-333333333333}\"\r\n"
        "\tProjectSection(SolutionItems) = preProject\r\n"
        "\t\tdocs\\Readme.md = docs\\Readme.md\r\n"
        "\t\tdocs\\Other.md = docs\\Other.md\r\n"
        "\tEndProjectSection\r\n"
        "EndProject\r\n"
        "Global\r\n"
        "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\r\n"
        "\t\t{22222222-2222-2222-2222-222222222222}.Debug|x64.ActiveCfg = Debug|x64\r\n"
        "\t\t{11111111-1111-1111-1111-111111111111}.Debug|x64.ActiveCfg = Debug|x64\r\n"
        "\t\t{11111111-1111-1111-1111-111111111111}.Debug|x64.Build.0 = Debug|x64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(NestedProjects) = preSolution\r\n"
        "\t\t{11111111-1111-1111-1111-111111111111} = {33333333-3333-3333-3333-333333333333}\r\n"
        "\tEndGlobalSection\r\n"
        "EndGlobal\r\n");
    CHECK(scaffold_remove_from_solution(a, sln, 0, solution_dir, game, &out, &count, &error) && count == 1);
    CHECK(test_count(out, "11111111") == 0 && test_count(out, "Game") == 0);
    CHECK(test_count(out, "{22222222-2222") == 2 && test_count(out, "\tProjectSection(ProjectDependencies) = postProject\r\n"
                                                              "\tEndProjectSection\r\n") == 1);
    CHECK(test_count(out, "\tGlobalSection(NestedProjects) = preSolution\r\n\tEndGlobalSection\r\n") == 1);
    CHECK(scaffold_remove_from_solution(a, sln, 0, solution_dir, readme, &out, &count, &error) && count == 1);
    CHECK(test_count(out, "Readme") == 0 && test_count(out, "\t\tdocs\\Other.md = docs\\Other.md\r\n") == 1);
    CHECK(out.len == sln.len - STR("\t\tdocs\\Readme.md = docs\\Readme.md\r\n").len);
    CHECK(scaffold_remove_from_solution(a, sln, 0, solution_dir, old_path, &out, &count, &error) && count == 0);
    CHECK(!scaffold_remove_from_solution(a, STR("nope"), 0, solution_dir, game, &out, &count, &error) && error);

    // A .slnx: the project, a dependency on it, and a solution item.
    String slnx = STR(
        "<Solution>\r\n"
        "  <Folder Name=\"/Docs/\">\r\n"
        "    <File Path=\"docs/Readme.md\" />\r\n"
        "  </Folder>\r\n"
        "  <Project Path=\"Game/Game.vcxproj\">\r\n"
        "    <Platform Project=\"x64\" />\r\n"
        "  </Project>\r\n"
        "  <Project Path=\"App/App.vcxproj\">\r\n"
        "    <BuildDependency Project=\"Game/Game.vcxproj\" />\r\n"
        "  </Project>\r\n"
        "</Solution>\r\n");
    CHECK(scaffold_remove_from_solution(a, slnx, 1, solution_dir, game, &out, &count, &error) && count == 2);
    CHECK_STR(out, "<Solution>\r\n"
                   "  <Folder Name=\"/Docs/\">\r\n"
                   "    <File Path=\"docs/Readme.md\" />\r\n"
                   "  </Folder>\r\n"
                   "  <Project Path=\"App/App.vcxproj\">\r\n"
                   "  </Project>\r\n"
                   "</Solution>\r\n");
    CHECK(scaffold_remove_from_solution(a, slnx, 1, solution_dir, readme, &out, &count, &error) && count == 1);
    CHECK(test_count(out, "Readme") == 0 && test_count(out, "<Folder Name=\"/Docs/\">\r\n  </Folder>") == 1);

    // Damaged input never reads out of bounds; a full arena refuses.
    for (u32 cut = 0; cut < sln.len; cut += 5) {
        char copy[4096];
        CHECK(cut < sizeof(copy));
        memcpy(copy, sln.data, cut);
        b32 ok = scaffold_remove_from_solution(a, str_make(copy, cut), 0, solution_dir, game, &out, &count, &error);
        CHECK(ok || error != 0);
    }
    for (u32 cut = 0; cut < project.len; cut += 3) {
        char copy[4096];
        CHECK(cut < sizeof(copy));
        memcpy(copy, project.data, cut);
        b32 ok = scaffold_remove_item(a, str_make(copy, cut), dir, old_path, &out, &count, &error);
        CHECK(ok || error != 0);
    }
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_remove_item(&tiny, project, dir, old_path, &out, &count, &error) && error);
    memory_shutdown(&f.memory);
}

// Deleting on disk: removed from the project (and filters) and gone from
// the disk, or only removed; a project leaves the solution and keeps its
// files; what cannot be done changes nothing.
static void test_scaffold_deletes_files(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_delete_items_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    Arena* p = &memory.permanent;
    String none = str_make("", 0);
    String sol_path = scaffold_path(p, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(p, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(p, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, none, 0, 1, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 2, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 3, error, sizeof(error)));
    String core_dir = path_directory(core);
    String tools_dir = path_directory(tools);
    String filters = str_concat(p, core, STR(".filters"));
    String source = str_concat(p, core_dir, STR(PATH_SEP_STR "Source.cpp"));
    String header = str_concat(p, core_dir, STR(PATH_SEP_STR "Header.h"));
    String code = str_concat(p, tools_dir, STR(PATH_SEP_STR "Code.cs"));
    CHECK(scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(scaffold_create_item(files, scratch, core, header, error, sizeof(error)));
    CHECK(scaffold_create_item(files, scratch, tools, code, error, sizeof(error)));
    String text = str_make("", 0);

    // Delete: out of the project and the filters, and off the disk.
    CHECK(scaffold_delete(files, scratch, sol_path, core, source, SCAFFOLD_DELETE_FILE, none, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(!platform_file_exists(scratch, source));
    CHECK(platform_read_file(p, scratch, core, &text) && test_count(text, "Source.cpp") == 0 &&
          test_count(text, "Header.h") == 1);
    CHECK(platform_read_file(p, scratch, filters, &text) && test_count(text, "Source.cpp") == 0);
    // Remove: out of the project, still on disk.
    CHECK(scaffold_delete(files, scratch, sol_path, core, header, SCAFFOLD_DELETE_REMOVE, none, error, sizeof(error)));
    CHECK(platform_file_exists(scratch, header));
    CHECK(platform_read_file(p, scratch, core, &text) && test_count(text, "Header.h") == 0);
    // A file nothing lists cannot be removed, only deleted (an SDK-style
    // C# project's .cs file).
    String tools_before = str_make("", 0);
    CHECK(platform_read_file(p, scratch, tools, &tools_before));
    CHECK(!scaffold_delete(files, scratch, sol_path, tools, code, SCAFFOLD_DELETE_REMOVE, none, error, sizeof(error)));
    CHECK(strstr(error, "wildcard") != 0 && platform_file_exists(scratch, code));
    CHECK(scaffold_delete(files, scratch, sol_path, tools, code, SCAFFOLD_DELETE_FILE, none, error, sizeof(error)));
    CHECK(!platform_file_exists(scratch, code) && platform_read_file(p, scratch, tools, &text) && text == tools_before);
    // A missing file nothing lists is refused.
    CHECK(!scaffold_delete(files, scratch, sol_path, core, source, SCAFFOLD_DELETE_FILE, none, error, sizeof(error)));
    CHECK(strstr(error, "does not exist") != 0);
    // A helper that fails leaves the file and puts the project back.
    String kept = str_concat(p, core_dir, STR(PATH_SEP_STR "Kept.cpp"));
    CHECK(scaffold_create_item(files, scratch, core, kept, error, sizeof(error)));
    String core_before = str_make("", 0);
    CHECK(platform_read_file(p, scratch, core, &core_before));
    String missing_helper = str_concat(p, root, STR(PATH_SEP_STR "no-such-helper.exe"));
    CHECK(!scaffold_delete(files, scratch, sol_path, core, kept, SCAFFOLD_DELETE_FILE, missing_helper, error,
                           sizeof(error)));
    CHECK(strstr(error, "Recycle Bin") != 0 && platform_file_exists(scratch, kept));
    CHECK(platform_read_file(p, scratch, core, &text) && text == core_before);
    CHECK(files->used == 0 && scratch->used == 0);

    // A project leaves the solution; its files stay.
    CHECK(scaffold_delete(files, scratch, sol_path, tools, tools, SCAFFOLD_DELETE_FILE, none, error, sizeof(error)));
    CHECK(platform_file_exists(scratch, tools));
    CHECK(platform_read_file(p, scratch, sol_path, &text) && test_count(text, "Tools") == 0 &&
          test_count(text, "Core.vcxproj") == 1);
    CHECK(!scaffold_delete(files, scratch, sol_path, tools, tools, SCAFFOLD_DELETE_REMOVE, none, error, sizeof(error)));
    CHECK(strstr(error, "does not list") != 0);

    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 1 && sol.diagnostic_count == 0);
    b32 has_kept = 0, has_header = 0;
    for (u32 i = 0; i < sol.item_count; ++i) {
        if (path_eq(sol.items[i].abs_path, kept)) has_kept = 1;
        if (path_eq(sol.items[i].abs_path, header)) has_header = 1;
    }
    CHECK(has_kept && !has_header);
    memory_reset_solution(&memory);

    String remove_files[] = { sol_path, core, filters, header, kept, tools,
                              str_concat(p, tools_dir, STR(PATH_SEP_STR "NuGet.Config")) };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String remove_dirs[] = { core_dir, tools_dir, sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

static void test_scaffold_creates_items(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_item_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(&memory.permanent, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 2, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 3, error, sizeof(error)));
    String core_dir = path_directory(core);
    String tools_dir = path_directory(tools);
    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    String tools_before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &tools_before));

    // A source file next to the project, a header in a new folder, and a
    // C# file (an SDK-style project lists it by itself).
    String source = str_concat(&memory.permanent, core_dir, STR(PATH_SEP_STR "Source.cpp"));
    String inc = str_concat(&memory.permanent, core_dir, STR(PATH_SEP_STR "inc"));
    String header = str_concat(&memory.permanent, inc, STR(PATH_SEP_STR "Header.h"));
    String code = str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR "CodeFile1.cs"));
    CHECK(scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(scaffold_create_item(files, scratch, core, header, error, sizeof(error)));
    CHECK(scaffold_create_item(files, scratch, tools, code, error, sizeof(error)));
    String text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, source, &text) && text.len == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, code, &text) && text.len == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) && text == tools_before);
    // The project keeps its byte order mark.
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && str_starts_with(text, STR("\xEF\xBB\xBF<?xml")));
    CHECK(str_find(text, STR("<ClInclude Include=\"inc\\Header.h\" />"), 0) != INVALID_INDEX);

    // Nothing is overwritten, and a refused file leaves the project alone.
    String before = text;
    CHECK(!scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && text == before);
    // Default names skip the files and folders the folder has.
    char name[ITEM_NAME_CAPACITY];
    CHECK(scaffold_free_item_name(scratch, core_dir, STR("Source"), STR(".cpp"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Source1.cpp") == 0);
    CHECK(scaffold_free_item_name(scratch, core_dir, STR("Header"), STR(".h"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Header.h") == 0);
    CHECK(scaffold_free_item_name(scratch, inc, STR("Header"), STR(".h"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Header1.h") == 0);
    CHECK(scaffold_free_item_name(scratch, str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR)), STR("CodeFile"),
                                  STR(".cs"), 1, name, sizeof(name)));
    CHECK(strcmp(name, "CodeFile2.cs") == 0);
    CHECK(scaffold_free_item_name(scratch, root, STR("Game"), STR(""), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Game1") == 0);   // the solution's folder
    CHECK(!scaffold_free_item_name(scratch, core_dir, STR("Source"), STR(".cpp"), 0, name, 8));
    CHECK(scratch->used == 0);

    // The finder thread answers the same, newest request only.
    ItemNameFinder finder;
    memset(&finder, 0, sizeof(finder));
    static const ItemNameTemplate cpp[] = { { STR("Source"), STR(".cpp"), 0 }, { STR("Header"), STR(".h"), 0 } };
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 2) == 0);   // not started
    CHECK(item_name_finder_init(&finder, 0, 0));
    char names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    u32 older = item_name_finder_post(&finder, inc, cpp, 2);
    u32 request = item_name_finder_post(&finder, core_dir, cpp, 2);
    CHECK(older && request && older != request);
    b32 answered = 0;
    for (u32 i = 0; i < 5000 && !answered; ++i) {
        answered = item_name_finder_answer(&finder, request, names, 2);
        if (!answered) platform_sleep_ms(1);
    }
    CHECK(answered && strcmp(names[0], "Source1.cpp") == 0 && strcmp(names[1], "Header.h") == 0);
    CHECK(!item_name_finder_answer(&finder, older, names, 2));
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 0) == 0);
    CHECK(item_name_finder_post(&finder, core_dir, cpp, ITEM_NAME_MAX_TEMPLATES + 1) == 0);
    item_name_finder_shutdown(&finder);
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 2) == 0);

    // A file the project lists is refused even when it is missing on disk.
    CHECK(platform_delete_file(scratch, header));
    CHECK(!scaffold_create_item(files, scratch, core, header, error, sizeof(error)));
    CHECK(strstr(error, "already in the project") != 0 && !platform_file_exists(scratch, header));
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && text == before);
    String other = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Other.txt"));
    String not_project = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Game.vcxitems"));
    CHECK(!scaffold_create_item(files, scratch, not_project, other, error, sizeof(error)));
    CHECK(strstr(error, "Only C++ and C#") != 0 && !platform_file_exists(scratch, other));
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.vcxproj"));
    CHECK(!scaffold_create_item(files, scratch, missing, other, error, sizeof(error)));
    CHECK(strstr(error, "Unable to read") != 0 && !platform_file_exists(scratch, other));
    String broken = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Broken.vcxproj"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    CHECK(platform_file_create(scratch, broken, &file));
    CHECK(platform_file_write(&file, "<Project>", 9));
    platform_file_close(&file);
    CHECK(!scaffold_create_item(files, scratch, broken, other, error, sizeof(error)));
    CHECK(strstr(error, "Unable to add the file") != 0 && !platform_file_exists(scratch, other));
    CHECK(files->used == 0 && scratch->used == 0);

    // The solution shows the files where Visual Studio would.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 2 && sol.diagnostic_count == 0);
    b32 found_source = 0, found_header = 0, found_code = 0;
    for (u32 i = 0; i < sol.item_count; ++i) {
        const ProjectItem* item = &sol.items[i];
        if (path_eq(item->abs_path, source)) {
            found_source = item->item_type == STR("ClCompile") && item->virtual_dir == STR("Source Files");
        }
        if (path_eq(item->abs_path, header)) {
            found_header = item->item_type == STR("ClInclude") && item->virtual_dir == STR("Header Files");
        }
        if (path_eq(item->abs_path, code)) found_code = item->item_type == STR("Compile");
    }
    CHECK(found_source && found_header && found_code);
    memory_reset_solution(&memory);

    String nuget = str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR "NuGet.Config"));
    String remove_files[] = { sol_path, core, filters, tools, nuget, source, header, code, broken };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String remove_dirs[] = { inc, core_dir, tools_dir, sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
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
        PlatformMemoryCounters before = {};
        PlatformMemoryCounters after = {};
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
// ---------------------------------------------------------------------------
// Live updates

// The indexed path of the file named `name`.
static String live_path(SearchIndex* index, const char* name) {
    for (u32 f = 0; f < index->file_count; ++f) {
        if (search_file_name(index, f) == str_cstr(name)) return search_file_path(index, f);
    }
    return str_make("", 0);
}

static b32 live_has_symbol(SearchIndex* index, const char* name) {
    SearchResult r[SEARCH_MAX_RESULTS];
    u32 n = search_now(index, SEARCH_SYMBOLS, name, r, ARRAY_COUNT(r));
    for (u32 i = 0; i < n; ++i) {
        if (search_symbol_name(index, r[i].item) == str_cstr(name)) return 1;
    }
    return 0;
}

static void test_search_live_updates_follow_edits_and_the_disk(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        // Nothing to update before a solution is indexed.
        CHECK(!search_live_text(index, STR("/nowhere/Widget.h"), STR("int x;")));
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        u32 generation = search_live_generation(index);
        String header = live_path(index, "Widget.h");
        String source = live_path(index, "Widget.cpp");
        String manager = live_path(index, "WidgetManager.h");
        String tools = live_path(index, "Tools.cs");
        CHECK(header.len && source.len && manager.len && tools.len);
        CHECK(references_now(index, "g_widget_count", 0) == 2);
        CHECK(!live_has_symbol(index, "height_of"));

        // An open document's text replaces the file's symbols and references.
        const char* edited = "struct Widget { int width; int height; };\nint height_of(Widget w) { return w.height; }\n";
        CHECK(search_live_text(index, header, str_cstr(edited)));
        search_live_wait(index);
        CHECK(live_has_symbol(index, "height_of"));
        CHECK(references_now(index, "height", 0) == 2);
        CHECK(references_now(index, "g_widget_count", 0) == 1);   // only Widget.cpp's now
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(progress.live_updates >= 1 && progress.live_pending == 0 && progress.state == SEARCH_STATE_READY);
        // The newest text wins.
        CHECK(search_live_text(index, header, STR("struct Widget { int depth; };\n")));
        search_live_wait(index);
        CHECK(!live_has_symbol(index, "height_of") && references_now(index, "depth", 0) == 1);

        // While the document is open its file on disk is left alone ...
        CHECK(write_test_file(fx.dir, "Widget.h", "struct OnDisk {};\n"));
        CHECK(search_live_disk(index, header));
        search_live_wait(index);
        CHECK(!live_has_symbol(index, "OnDisk") && references_now(index, "depth", 0) == 1);
        // ... and closing it reads the disk again.
        CHECK(search_live_close(index, header));
        search_live_wait(index);
        CHECK(live_has_symbol(index, "OnDisk") && references_now(index, "depth", 0) == 0);

        // A file changed on disk by another program.
        CHECK(write_test_file(fx.dir, "Widget.cpp", "int brand_new_global = 1;\n"));
        CHECK(search_live_disk(index, source));
        search_live_wait(index);
        CHECK(references_now(index, "brand_new_global", 0) == 1 && references_now(index, "g_widget_count", 0) == 0);
        // A deleted file has no symbols any more.
        remove_test_file(fx.dir, "WidgetManager.h");
        CHECK(search_live_disk(index, manager));
        search_live_wait(index);
        CHECK(!live_has_symbol(index, "WidgetManager"));
        // Changes nobody reported are found by checking every file.
        CHECK(write_test_file(fx.dir, "Tools.cs", "namespace Tools { public class SilentlyChanged {} }\n"));
        search_live_check_all(index);
        search_live_wait(index);
        CHECK(live_has_symbol(index, "SilentlyChanged") && !live_has_symbol(index, "ToolRunner"));

        // What is not an indexed source file, or does not fit, is refused.
        CHECK(!search_live_text(index, live_path(index, "notes.txt"), STR("class X {};")));
        CHECK(!search_live_disk(index, STR("/nowhere/else.cpp")));
        char* huge = (char*)malloc(SEARCH_LIVE_TEXT_BYTES + 1);
        if (huge) {
            memset(huge, 'a', SEARCH_LIVE_TEXT_BYTES + 1);
            CHECK(!search_live_text(index, source, str_make(huge, SEARCH_LIVE_TEXT_BYTES + 1)));
            free(huge);
        }
        // Damaged text is scanned without harm.
        const char damaged[] = { 'i', 'n', 't', ' ', '"', '\0', '/', '*', '\xFF', 'R', '"', 'x', '(' };
        CHECK(search_live_text(index, source, str_make(damaged, sizeof(damaged))));
        search_live_wait(index);

        // Replacing the index drops live updates and says so.
        CHECK(search_live_generation(index) == generation);
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        CHECK(search_live_generation(index) != generation);
        CHECK(live_has_symbol(index, "OnDisk"));
        CHECK(write_test_file(fx.dir, "WidgetManager.h", "class WidgetManager {};\n"));
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

static void test_source_watch_covers_folders_with_few_trees(void) {
    SourceRoots* r = (SourceRoots*)malloc(sizeof(SourceRoots));
    source_roots_clear(r);
    CHECK(source_roots_add(r, STR("C:\\UE\\Engine\\Source\\Runtime\\Core")));
    CHECK(source_roots_add(r, STR("C:\\UE\\Engine\\Source\\Runtime\\Core\\Private")));   // under it
    CHECK(r->count == 1);
    // A parent folder replaces the roots under it; case and separators do not matter.
    CHECK(source_roots_add(r, STR("C:\\UE\\Engine\\Source\\Runtime\\Engine")));
    CHECK(r->count == 2);
    CHECK(source_roots_add(r, STR("c:/ue/engine/source")));
    CHECK(r->count == 1 && str_make(r->root[0], r->length[0]) == STR("c:/ue/engine/source"));
    CHECK(source_roots_add(r, STR("C:\\UE\\Engine\\Source\\Developer")));
    CHECK(source_roots_add(r, STR("D:\\Game\\Source")));
    CHECK(r->count == 2 && r->dropped == 0);
    CHECK(source_roots_find(r, STR("C:\\UE\\Engine\\Source\\Runtime\\Core\\Public\\Core.h")) == 0);
    CHECK(source_roots_find(r, STR("D:\\Game\\Source\\Game.cpp")) == 1);
    CHECK(source_roots_find(r, STR("D:\\Game\\SourceCode\\Other.cpp")) == INVALID_INDEX);   // a sibling, not under it
    CHECK(source_roots_find(r, STR("E:\\Other.cpp")) == INVALID_INDEX);

    // With every root taken, the root sharing the deepest folder widens to it.
    source_roots_clear(r);
    char dir[64];
    for (u32 i = 0; i < SOURCE_WATCH_ROOTS; ++i) {
        snprintf(dir, sizeof(dir), "E:\\Plugins\\P%02u\\Source", i);
        CHECK(source_roots_add(r, str_cstr(dir)));
    }
    CHECK(r->count == SOURCE_WATCH_ROOTS);
    CHECK(source_roots_add(r, STR("E:\\Plugins\\P07\\Shaders")));
    CHECK(r->count == SOURCE_WATCH_ROOTS && source_roots_find(r, STR("E:\\Plugins\\P07\\Shaders\\a.h")) != INVALID_INDEX);
    CHECK(source_roots_find(r, STR("E:\\Plugins\\P07\\Source\\a.cpp")) != INVALID_INDEX);
    CHECK(source_roots_add(r, STR("E:\\Docs")));   // only the drive is shared: one tree for it all
    CHECK(r->count == 1 && str_make(r->root[0], r->length[0]) == STR("E:\\"));
    CHECK(source_roots_find(r, STR("E:\\Plugins\\P31\\Source\\x.cpp")) == 0);
    // Folders on other drives than the full roots' are dropped, and counted.
    source_roots_clear(r);
    for (u32 i = 0; i < SOURCE_WATCH_ROOTS; ++i) {
        snprintf(dir, sizeof(dir), "%c:\\Src", 'A' + (char)(i % 26));
        if (i >= 26) snprintf(dir, sizeof(dir), "%c:\\Other%u", 'A' + (char)(i - 26), i);
        CHECK(source_roots_add(r, str_cstr(dir)));
    }
    CHECK(r->count == SOURCE_WATCH_ROOTS);
    CHECK(source_roots_add(r, STR("A:\\Src2")));   // A's two roots become the drive's
    CHECK(r->count == SOURCE_WATCH_ROOTS - 1 && source_roots_find(r, STR("A:\\Other26\\x.c")) != INVALID_INDEX);
    CHECK(source_roots_add(r, STR("\\\\server\\share\\src")));   // the free root
    CHECK(!source_roots_add(r, STR("\\\\other\\share\\src")) && r->dropped == 1);   // shares only "\\"
    // POSIX paths share "/" at least.
    source_roots_clear(r);
    CHECK(source_roots_add(r, STR("/home/a/src")) && source_roots_add(r, STR("/home/a/include")));
    CHECK(r->count == 2);
    // Damaged input: empty, or longer than a root may be.
    CHECK(!source_roots_add(r, str_make("", 0)));
    char* longest = (char*)malloc(SOURCE_WATCH_PATH + 8);
    memset(longest, 'a', SOURCE_WATCH_PATH + 8);
    longest[0] = '/';
    CHECK(!source_roots_add(r, str_make(longest, SOURCE_WATCH_PATH + 8)));
    CHECK(r->dropped == 2 && r->count == 2);
    free(longest);
    free(r);
}

static void test_source_watch_posts_changed_files(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        String source = live_path(index, "Widget.cpp");
        CHECK(source.len != 0);
        u32 sep = source.len;
        while (sep > 0 && source.data[sep - 1] != '/' && source.data[sep - 1] != '\\') --sep;
        CHECK(sep > 1);
        String folder = str_make(source.data, sep - 1);
        String name = str_make(source.data + sep, source.len - sep);

        // The thread works out the folders to watch after an update.
        u8* block = (u8*)malloc(MB(4));
        Arena arena;
        arena_init(&arena, block, MB(4), "source watch");
        SourceWatcher* w = (SourceWatcher*)malloc(sizeof(SourceWatcher));
        CHECK(source_watch_memory_required() <= MB(4));
        CHECK(source_watch_init(w, &arena, index));
        source_watch_update(w);
        u64 start = platform_ticks();
        while (atomic_load_u32(&w->updates) == 0 && platform_ticks_to_ms(platform_ticks() - start) < 10000) {
            platform_sleep_ms(1);
        }
        CHECK(atomic_load_u32(&w->updates) == 1);
        CHECK(source_roots_find(&w->roots, source) != INVALID_INDEX);
        CHECK(atomic_load_u32(&w->unwatched) == w->roots.count - atomic_load_u32(&w->watched));
        source_watch_shutdown(w);

        // A reported change reads the file again; lost notifications check every file.
        source_roots_clear(&w->roots);
        CHECK(source_roots_add(&w->roots, folder));
        CHECK(write_test_file(fx.dir, "Widget.cpp", "int watched_global = 1;\nint watched_too = 2;\n"));
        source_watch_changed(w, 0, name);
        search_live_wait(index);
        CHECK(atomic_load_u32(&w->changes) == 1 && references_now(index, "watched_global", 0) == 1);
        source_watch_changed(w, 0, STR("not_indexed.cpp"));
        source_watch_changed(w, 7, name);   // no such root
        CHECK(atomic_load_u32(&w->changes) == 1);
        CHECK(write_test_file(fx.dir, "Tools.cs", "namespace Tools { public class SeenByChecking {} }\n"));
        source_watch_changed(w, 0, str_make("", 0));
        search_live_wait(index);
        CHECK(atomic_load_u32(&w->overflows) == 1 && live_has_symbol(index, "SeenByChecking"));
        // A name too long to follow counts as a lost notification; checks
        // that close together wait for the gap.
        static char long_name[sizeof(w->path) + 16];
        memset(long_name, 'a', sizeof(long_name));
        // The last full check was just now, whatever the runner's speed.
        w->last_check = platform_ticks();
        source_watch_changed(w, 0, str_make(long_name, (u32)sizeof(long_name)));
        CHECK(w->check_pending && atomic_load_u32(&w->overflows) == 1);
        free(w);
        free(block);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

static void test_search_live_updates_start_over_when_full(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchConfig config = test_search_config();
    config.max_references = 160;   // the sources take about a third of it
    SearchSession s;
    search_session_open_with(&s, &fx, config);
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        String source = live_path(index, "Widget.cpp");
        u32 generation = search_live_generation(index);
        char text[512];
        u32 restarts = 0;
        for (u32 i = 0; i < 40; ++i) {
            snprintf(text, sizeof(text),
                     "int edit_%u = a + b + c + d + e + f + g + h + i + j + k + l + m + n + o + p + q + r;\n", i);
            CHECK(search_live_text(index, source, str_cstr(text)));
            search_live_wait(index);
            // When the index started over, the open document posts its text again.
            if (search_live_generation(index) != generation) {
                generation = search_live_generation(index);
                ++restarts;
                CHECK(search_live_text(index, source, str_cstr(text)));
                search_live_wait(index);
            }
            char name[32];
            snprintf(name, sizeof(name), "edit_%u", i);
            CHECK(references_now(index, name, 0) == 1);
        }
        // Retired references filled the room more than once; nothing was lost.
        CHECK(restarts >= 2 && index->live_restarts == restarts);
        SearchProgress progress;
        search_progress(index, &progress);
        CHECK(!progress.truncated && progress.references <= config.max_references);
        CHECK(references_now(index, "g_widget_count", 0) == 1);   // Widget.h, from the disk
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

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

static void check_syntax_token(const wchar_t* text, SyntaxLanguage language, SyntaxKind kind) {
    u8 kinds[512];
    u32 length = 0;
    while (text[length]) ++length;
    CHECK(length + 2 <= ARRAY_COUNT(kinds));
    if (length + 2 > ARRAY_COUNT(kinds)) return;
    memset(kinds, 0xCD, sizeof(kinds));
    syntax_classify(text, length, language, kinds + 1);
    CHECK(kinds[0] == 0xCD && kinds[length + 1] == 0xCD);
    for (u32 i = 0; i < length; ++i) {
        if (kinds[i + 1] != kind)
            printf("Syntax token %ls at %u: got %u, expected %u\n", text, i,
                   (u32)kinds[i + 1], (u32)kind);
        CHECK(kinds[i + 1] == kind);
    }
}

static void check_syntax_token(const wchar_t* text, SourceLanguage language, SyntaxKind kind) {
    SyntaxLanguage syntax = language == SOURCE_C_FAMILY ? SYNTAX_LANG_C :
                            language == SOURCE_CSHARP ? SYNTAX_LANG_CSHARP : SYNTAX_LANG_PLAIN;
    check_syntax_token(text, syntax, kind);
}

static void check_syntax_spans(const wchar_t* const* spans, const SyntaxKind* expected,
                               u32 count, SyntaxLanguage language) {
    wchar_t text[1024];
    u8 kinds[1026];
    u32 length = 0;
    for (u32 s = 0; s < count; ++s) {
        for (u32 i = 0; spans[s][i]; ++i) {
            CHECK(length < ARRAY_COUNT(text));
            if (length >= ARRAY_COUNT(text)) return;
            text[length++] = spans[s][i];
        }
    }
    memset(kinds, 0xCD, sizeof(kinds));
    syntax_classify(text, length, language, kinds + 1);
    CHECK(kinds[0] == 0xCD && kinds[length + 1] == 0xCD);
    u32 offset = 0;
    for (u32 s = 0; s < count; ++s) {
        for (u32 i = 0; spans[s][i]; ++i) {
            CHECK(kinds[offset + 1] == expected[s]);
            ++offset;
        }
    }
}

static void check_syntax_spans(const wchar_t* const* spans, const SyntaxKind* expected,
                               u32 count, SourceLanguage language) {
    SyntaxLanguage syntax = language == SOURCE_C_FAMILY ? SYNTAX_LANG_C :
                            language == SOURCE_CSHARP ? SYNTAX_LANG_CSHARP : SYNTAX_LANG_PLAIN;
    check_syntax_spans(spans, expected, count, syntax);
}

static void test_syntax_language_accuracy(void) {
    const wchar_t* cpp_keywords[] = { L"constexpr", L"static_cast", L"template", L"co_await",
                                      L"_Generic", L"restrict", L"nullptr" };
    for (u32 i = 0; i < ARRAY_COUNT(cpp_keywords); ++i) {
        check_syntax_token(cpp_keywords[i], SOURCE_C_FAMILY, SYNTAX_KEYWORD);
        check_syntax_token(cpp_keywords[i], SOURCE_CSHARP, SYNTAX_TEXT);
    }
    const wchar_t* cs_keywords[] = { L"namespace", L"public", L"return", L"if" };
    for (u32 i = 0; i < ARRAY_COUNT(cs_keywords); ++i) {
        check_syntax_token(cs_keywords[i], SOURCE_C_FAMILY, SYNTAX_KEYWORD);
        check_syntax_token(cs_keywords[i], SOURCE_CSHARP, SYNTAX_KEYWORD);
    }
    const wchar_t* cs_only[] = { L"foreach", L"async", L"await", L"record", L"lock", L"null" };
    for (u32 i = 0; i < ARRAY_COUNT(cs_only); ++i) {
        check_syntax_token(cs_only[i], SOURCE_CSHARP, SYNTAX_KEYWORD);
        check_syntax_token(cs_only[i], SOURCE_C_FAMILY, SYNTAX_TEXT);
    }
    check_syntax_token(L"int", SOURCE_CSHARP, SYNTAX_TYPE);
    check_syntax_token(L"int", SOURCE_C_FAMILY, SYNTAX_TYPE);
    check_syntax_token(L"wchar_t", SOURCE_C_FAMILY, SYNTAX_TYPE);
    check_syntax_token(L"wchar_t", SOURCE_CSHARP, SYNTAX_TEXT);
    check_syntax_token(L"string", SOURCE_CSHARP, SYNTAX_TYPE);
    check_syntax_token(L"string", SOURCE_C_FAMILY, SYNTAX_TEXT);
    check_syntax_token(L"@class", SOURCE_CSHARP, SYNTAX_TEXT);
    check_syntax_token(L"returnValue int32 IF Class", SOURCE_C_FAMILY, SYNTAX_TEXT);
    check_syntax_token(L"return\u03B1 \u03B1return \u4E2Dint int\u4E2D", SOURCE_CSHARP, SYNTAX_TEXT);
    CHECK(syntax_identifier_start(L'\u03B1'));
    CHECK(syntax_identifier_start(L'_'));
    CHECK(!syntax_identifier_start(L'7'));
    CHECK(syntax_identifier_continue(L'7'));
    CHECK(!syntax_identifier_continue(L' '));
}

static void test_syntax_comments_strings_and_recovery(void) {
    const wchar_t* spans[] = {
        L"// \"return\" 123", L"\r\n", L"/* first\r\n\"not a string\" //\nlast */",
        L"\r\n", L"int", L" x = ", L"\"escaped \\\" //\"", L"; ",
        L"'\\''", L"; ", L"'\\\\'", L";\r\n", L"return", L" x;" };
    const SyntaxKind expected[] = {
        SYNTAX_COMMENT, SYNTAX_TEXT, SYNTAX_COMMENT, SYNTAX_TEXT, SYNTAX_TYPE,
        SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT,
        SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT };
    check_syntax_spans(spans, expected, ARRAY_COUNT(spans), SOURCE_C_FAMILY);
    check_syntax_token(L"/* unterminated\r\nreturn", SOURCE_C_FAMILY, SYNTAX_COMMENT);
    check_syntax_token(L"// unterminated", SOURCE_CSHARP, SYNTAX_COMMENT);
    check_syntax_token(L"// continued\\\r\nreturn", SOURCE_C_FAMILY, SYNTAX_COMMENT);
    const wchar_t* cs_comment[] = { L"// not continued\\", L"\r\n", L"return" };
    const SyntaxKind cs_comment_kinds[] = { SYNTAX_COMMENT, SYNTAX_TEXT, SYNTAX_KEYWORD };
    check_syntax_spans(cs_comment, cs_comment_kinds, ARRAY_COUNT(cs_comment), SOURCE_CSHARP);
    check_syntax_token(L"\"unterminated\\", SOURCE_C_FAMILY, SYNTAX_STRING);
    check_syntax_token(L"'\\", SOURCE_CSHARP, SYNTAX_STRING);
    const wchar_t* recovery[] = { L"\"unfinished", L"\r\n", L"return", L"; ", L"\"ok\"" };
    const SyntaxKind recovery_kinds[] = {
        SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING };
    check_syntax_spans(recovery, recovery_kinds, ARRAY_COUNT(recovery), SOURCE_C_FAMILY);
    check_syntax_token(L"\"line\\\r\ncontinued\"", SOURCE_C_FAMILY, SYNTAX_STRING);
    check_syntax_token(L"u8\"utf8\"", SOURCE_C_FAMILY, SYNTAX_STRING);
    check_syntax_token(L"L'\\n'", SOURCE_C_FAMILY, SYNTAX_STRING);
    const wchar_t* literal_suffix[] = { L"\"x\"", L"; ", L"return" };
    const SyntaxKind literal_suffix_kinds[] = { SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD };
    check_syntax_spans(literal_suffix, literal_suffix_kinds, ARRAY_COUNT(literal_suffix), SOURCE_CSHARP);
}

static void test_syntax_raw_and_verbatim_strings(void) {
    const wchar_t* raw[] = {
        L"R\"(text \" // /*\r\nreturn)\"",
        L"u8R\"tag(one )wrong\" two\n)tag\"",
        L"LR\"1234567890123456(body)1234567890123456\"",
        L"uR\"x(unterminated )y\"",
        L"UR\"(unterminated",
    };
    for (u32 i = 0; i < ARRAY_COUNT(raw); ++i)
        check_syntax_token(raw[i], SOURCE_C_FAMILY, SYNTAX_STRING);
    const wchar_t* cs[] = {
        L"@\"c:\\path\\file\"",
        L"@\"first \"\"quoted\"\"\r\nsecond // /*\"",
        L"$@\"value {call()} \"\"ok\"\"\"",
        L"@$\"value {call()}\"",
        L"$\"value {name}\"",
        L"@\"unterminated\r\nreturn",
        L"@\"ends with doubled \"\"",
    };
    for (u32 i = 0; i < ARRAY_COUNT(cs); ++i)
        check_syntax_token(cs[i], SOURCE_CSHARP, SYNTAX_STRING);
    const wchar_t* spans[] = { L"R\"tag(/*\r\n)tag\"", L"; ", L"int", L" value;" };
    const SyntaxKind kinds[] = { SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT };
    check_syntax_spans(spans, kinds, ARRAY_COUNT(spans), SOURCE_C_FAMILY);
}

static void test_syntax_numbers_functions_and_directives(void) {
    const wchar_t* numbers[] = { L"0", L"42", L"0xffUL", L"0b1010", L".5", L"1.25e-3f",
                                 L"0x1.fp+2", L"1'000", L"1." };
    for (u32 i = 0; i < ARRAY_COUNT(numbers); ++i)
        check_syntax_token(numbers[i], SOURCE_C_FAMILY, SYNTAX_NUMBER);
    check_syntax_token(L"1_000.25M", SOURCE_CSHARP, SYNTAX_NUMBER);
    check_syntax_token(L"1.25D", SOURCE_CSHARP, SYNTAX_NUMBER);
    const wchar_t* spans[] = {
        L" \t", L"#include", L" ", L"\"file.h\"", L"\r\n", L"# define", L" X ",
        L"/* multi\r\nline */", L" ", L"42", L"\r\n", L"int", L" ", L"main",
        L"() { ", L"return", L" ", L"call", L" \t(", L"12", L"+", L"3",
        L"); } x # notDirective\r\n", L"// #ignored", L"\n", L"#if", L" X" };
    const SyntaxKind kinds[] = {
        SYNTAX_TEXT, SYNTAX_PREPROCESSOR, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT,
        SYNTAX_PREPROCESSOR, SYNTAX_TEXT, SYNTAX_COMMENT, SYNTAX_TEXT, SYNTAX_NUMBER,
        SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT,
        SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT, SYNTAX_NUMBER,
        SYNTAX_TEXT, SYNTAX_NUMBER, SYNTAX_TEXT, SYNTAX_COMMENT, SYNTAX_TEXT,
        SYNTAX_PREPROCESSOR, SYNTAX_TEXT };
    check_syntax_spans(spans, kinds, ARRAY_COUNT(spans), SOURCE_C_FAMILY);
    const wchar_t* cs[] = { L"#nullable", L" enable\r\n", L"@if", L"() ", L"if", L" (", L"true", L")" };
    const SyntaxKind cs_kinds[] = { SYNTAX_PREPROCESSOR, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT,
                                    SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT };
    check_syntax_spans(cs, cs_kinds, ARRAY_COUNT(cs), SOURCE_CSHARP);
}

static void test_syntax_bounds_and_plain_text(void) {
    const wchar_t* plain = L"int f() { /* comment */ return \"text\" + 42; }\r\n#if X";
    check_syntax_token(plain, source_language_from_path(STR("notes.txt")), SYNTAX_TEXT);
    check_syntax_token(plain, (SourceLanguage)99, SYNTAX_TEXT);
    check_syntax_token(L"/", SOURCE_C_FAMILY, SYNTAX_TEXT);
    check_syntax_token(L"\"", SOURCE_C_FAMILY, SYNTAX_STRING);
    check_syntax_token(L"#", SOURCE_CSHARP, SYNTAX_PREPROCESSOR);
    u8 output[] = { 0xCD, 0xCD, 0xCD, 0xCD, 0xCD };
    const wchar_t no_terminator[] = { L'i', L'n', L't' };
    syntax_classify(no_terminator, ARRAY_COUNT(no_terminator), SOURCE_C_FAMILY, output + 1);
    CHECK(output[0] == 0xCD && output[4] == 0xCD);
    CHECK(output[1] == SYNTAX_TYPE && output[2] == SYNTAX_TYPE && output[3] == SYNTAX_TYPE);
    syntax_classify(0, 0, SOURCE_C_FAMILY, output);
    CHECK(output[0] == 0xCD);
    syntax_classify(0, 3, SOURCE_C_FAMILY, output + 1);
    CHECK(output[1] == SYNTAX_TEXT && output[2] == SYNTAX_TEXT && output[3] == SYNTAX_TEXT);
    syntax_classify(no_terminator, 3, SOURCE_C_FAMILY, 0);
    syntax_classify(0, 0, SOURCE_NONE, 0);
    const wchar_t embedded_zero[] = { L'/', L'*', 0, L'*', L'/', L' ', L'i', L'n', L't' };
    u8 embedded_kinds[ARRAY_COUNT(embedded_zero)];
    syntax_classify(embedded_zero, ARRAY_COUNT(embedded_zero), SOURCE_C_FAMILY, embedded_kinds);
    for (u32 i = 0; i < 5; ++i) CHECK(embedded_kinds[i] == SYNTAX_COMMENT);
    CHECK(embedded_kinds[5] == SYNTAX_TEXT);
    for (u32 i = 6; i < ARRAY_COUNT(embedded_zero); ++i) CHECK(embedded_kinds[i] == SYNTAX_TYPE);

    // Every prefix is a valid editor buffer, including cuts inside escapes,
    // raw delimiters, comments and CRLF. Bytes outside the requested output stay untouched.
    const wchar_t* prefix_cases[] = {
        L"u8R\"tag(/*)tag\" /*x*/ @\"a\"\"b\" 1e-2\r\n//x\nint f(",
        L"<a name='value'><!-- body --><![CDATA[<x>]]></a>",
        L"fr'''body\\'''more\r\n''' #comment\n{\"x\":-1.5e+2}" };
    for (u32 sample = 0; sample < ARRAY_COUNT(prefix_cases); ++sample) {
        const wchar_t* prefixes = prefix_cases[sample];
        u32 length = 0;
        while (prefixes[length]) ++length;
        for (u32 lang = SYNTAX_LANG_PLAIN; lang < SYNTAX_LANG_COUNT; ++lang) {
            for (u32 n = 0; n <= length; ++n) {
                u8 kinds[128];
                memset(kinds, 0xCD, sizeof(kinds));
                syntax_classify(prefixes, n, (SyntaxLanguage)lang, kinds + 1);
                CHECK(kinds[0] == 0xCD && kinds[n + 1] == 0xCD);
                for (u32 i = 0; i < n; ++i) CHECK(kinds[i + 1] < SYNTAX_KIND_COUNT);
            }
        }
    }
}

static void test_syntax_editable_file_languages(void) {
    CHECK(syntax_language_from_path(STR("src/FILE.CPP")) == SYNTAX_LANG_C);
    CHECK(syntax_language_from_path(STR("src/FILE.CS")) == SYNTAX_LANG_CSHARP);
    const char* scripts[] = { "a.js", "a.jsx", "a.ts", "a.tsx", "a.mjs", "a.cjs",
                              "a.java", "a.rs" };
    for (u32 i = 0; i < ARRAY_COUNT(scripts); ++i)
        CHECK(syntax_language_from_path(str_cstr(scripts[i])) == SYNTAX_LANG_SCRIPT);
    CHECK(syntax_language_from_path(STR("src/main.go")) == SYNTAX_LANG_GO);
    CHECK(syntax_language_from_path(STR("src/MAIN.GO")) == SYNTAX_LANG_GO);
    CHECK(syntax_language_from_path(STR("scripts/Main.PY")) == SYNTAX_LANG_PYTHON);
    CHECK(syntax_language_from_path(STR("scripts/a.pyi")) == SYNTAX_LANG_PYTHON);
    CHECK(syntax_language_from_path(STR("data/FILE.JSON")) == SYNTAX_LANG_JSON);
    const char* markup[] = { "a.xml", "a.HTML", "a.svg", "a.xaml", "a.csproj", "a.vcxproj",
                             "a.vcxproj.filters", "a.props", "a.targets", "a.slnx", "a.config" };
    for (u32 i = 0; i < ARRAY_COUNT(markup); ++i)
        CHECK(syntax_language_from_path(str_cstr(markup[i])) == SYNTAX_LANG_MARKUP);
    CHECK(syntax_language_from_path(STR("notes.txt")) == SYNTAX_LANG_PLAIN);
    CHECK(syntax_language_from_path(STR("file.unknown")) == SYNTAX_LANG_PLAIN);
    CHECK(syntax_language_from_path(STR("README")) == SYNTAX_LANG_PLAIN);
    CHECK(syntax_language_from_path(STR("dir.json/notes.txt")) == SYNTAX_LANG_PLAIN);
    check_syntax_token(L"int f() // # <xml> \"text\"", SYNTAX_LANG_PLAIN, SYNTAX_TEXT);
    check_syntax_token(L"int \"text\"", (SyntaxLanguage)99, SYNTAX_TEXT);
}

static void test_syntax_json(void) {
    const wchar_t* spans[] = {
        L"{", L"\"active\"", L": ", L"true", L", ", L"\"value\"", L": ", L"-1.5e+2",
        L", ", L"\"empty\"", L": ", L"null", L", ", L"\"items\"", L": [", L"false", L"]}" };
    const SyntaxKind kinds[] = {
        SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING,
        SYNTAX_TEXT, SYNTAX_NUMBER, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD,
        SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT };
    check_syntax_spans(spans, kinds, ARRAY_COUNT(spans), SYNTAX_LANG_JSON);
    check_syntax_token(L"// comment /* text */ #define int class undefined True return(x)",
                       SYNTAX_LANG_JSON, SYNTAX_TEXT);
    check_syntax_token(L"'single-quoted'", SYNTAX_LANG_JSON, SYNTAX_TEXT);
    check_syntax_token(L"\"/* # null */ \\\"quoted\\\"\"", SYNTAX_LANG_JSON, SYNTAX_STRING);
    check_syntax_token(L"\"unterminated\\", SYNTAX_LANG_JSON, SYNTAX_STRING);
}

static void test_syntax_python_and_scripts(void) {
    const wchar_t* spans[] = {
        L"def", L" ", L"greet", L"(name):\r\n    ", L"# comment \"not a string\"",
        L"\r\n    ", L"return", L" ", L"f\"hello {name}\"", L"\r\n", L"print", L"(",
        L"'''multiple\r\nlines # not a comment'''", L")\n", L"42", L" // ", L"2" };
    const SyntaxKind kinds[] = {
        SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT, SYNTAX_COMMENT, SYNTAX_TEXT,
        SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT,
        SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_NUMBER, SYNTAX_TEXT, SYNTAX_NUMBER };
    check_syntax_spans(spans, kinds, ARRAY_COUNT(spans), SYNTAX_LANG_PYTHON);
    check_syntax_token(L"r\"C:\\path\"", SYNTAX_LANG_PYTHON, SYNTAX_STRING);
    check_syntax_token(L"fr'''{value}\r\n# body'''", SYNTAX_LANG_PYTHON, SYNTAX_STRING);
    check_syntax_token(L"\"\"\"unterminated\r\n# body", SYNTAX_LANG_PYTHON, SYNTAX_STRING);
    check_syntax_token(L"'''escaped \\''' still body'''", SYNTAX_LANG_PYTHON, SYNTAX_STRING);
    check_syntax_token(L"True", SYNTAX_LANG_PYTHON, SYNTAX_KEYWORD);
    check_syntax_token(L"true", SYNTAX_LANG_PYTHON, SYNTAX_TEXT);
    check_syntax_token(L"None", SYNTAX_LANG_PYTHON, SYNTAX_KEYWORD);
    const wchar_t* scripts[] = {
        L"function", L" ", L"greet", L"() { ", L"return", L" ",
        L"`hello\r\n${name} // text`", L"; } ", L"/* comment */" };
    const SyntaxKind script_kinds[] = {
        SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT, SYNTAX_KEYWORD,
        SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_COMMENT };
    check_syntax_spans(scripts, script_kinds, ARRAY_COUNT(scripts), SYNTAX_LANG_SCRIPT);
    check_syntax_token(L"let", SYNTAX_LANG_SCRIPT, SYNTAX_KEYWORD);
    check_syntax_token(L"func", SYNTAX_LANG_SCRIPT, SYNTAX_KEYWORD);
    check_syntax_token(L"fn", SYNTAX_LANG_SCRIPT, SYNTAX_KEYWORD);
    check_syntax_token(L"boolean", SYNTAX_LANG_SCRIPT, SYNTAX_TYPE);
    const wchar_t* go[] = {
        L"const", L" p = ", L"`C:\\`", L"\n", L"func", L" ", L"main", L"() {} ",
        L"// after raw string" };
    const SyntaxKind go_kinds[] = {
        SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD,
        SYNTAX_TEXT, SYNTAX_FUNCTION, SYNTAX_TEXT, SYNTAX_COMMENT };
    check_syntax_spans(go, go_kinds, ARRAY_COUNT(go), SYNTAX_LANG_GO);
    check_syntax_token(L"``", SYNTAX_LANG_GO, SYNTAX_STRING);
    check_syntax_token(L"`\"quotes\" \\\r\n// raw body /* text */`", SYNTAX_LANG_GO, SYNTAX_STRING);
    check_syntax_token(L"`unterminated\\\nfunc main() {}", SYNTAX_LANG_GO, SYNTAX_STRING);
    check_syntax_token(L"int", SYNTAX_LANG_GO, SYNTAX_TYPE);
    const wchar_t* quoted[] = { L"\"escaped \\\" quote\"", L" ", L"'\\''", L" ", L"return" };
    const SyntaxKind quoted_kinds[] = {
        SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD };
    check_syntax_spans(quoted, quoted_kinds, ARRAY_COUNT(quoted), SYNTAX_LANG_GO);
    const wchar_t* template_spans[] = { L"`escaped \\` still\r\n${name}`", L"; ", L"return" };
    const SyntaxKind template_kinds[] = { SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_KEYWORD };
    check_syntax_spans(template_spans, template_kinds, ARRAY_COUNT(template_spans), SYNTAX_LANG_SCRIPT);
}

static void test_syntax_markup(void) {
    const wchar_t* spans[] = {
        L"<?", L"xml", L" ", L"version", L"=", L"\"1.0\"", L"?>\r\n",
        L"<!-- <not-a-tag attr='x'>\r\nstill a comment -->", L"\r\n<", L"Project",
        L" ", L"Include", L"=", L"\"src/*.cpp\"", L">body 42 true ",
        L"<![CDATA[<plain> \"not a string\" ]]>", L"</", L"Project", L">" };
    const SyntaxKind kinds[] = {
        SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING,
        SYNTAX_TEXT, SYNTAX_COMMENT, SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT, SYNTAX_KEYWORD,
        SYNTAX_TEXT, SYNTAX_STRING, SYNTAX_TEXT, SYNTAX_TEXT, SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT };
    check_syntax_spans(spans, kinds, ARRAY_COUNT(spans), SYNTAX_LANG_MARKUP);
    check_syntax_token(L"<!-- unterminated\r\n<tag>", SYNTAX_LANG_MARKUP, SYNTAX_COMMENT);
    check_syntax_token(L"int 123 return // /* plain body */", SYNTAX_LANG_MARKUP, SYNTAX_TEXT);
    const wchar_t* attrs[] = { L"<", L"input", L" ", L"data-id", L"=", L"unquoted", L" ",
                               L"disabled", L" ", L"title", L"=", L"'multi\r\nline'", L"/>" };
    const SyntaxKind attr_kinds[] = {
        SYNTAX_TEXT, SYNTAX_TYPE, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_STRING,
        SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT, SYNTAX_KEYWORD, SYNTAX_TEXT,
        SYNTAX_STRING, SYNTAX_TEXT };
    check_syntax_spans(attrs, attr_kinds, ARRAY_COUNT(attrs), SYNTAX_LANG_MARKUP);
}

static void test_syntax_large_identifier_buffer(void) {
    static wchar_t text[(512 * 1024) / sizeof(wchar_t)];
    static u8 kinds[ARRAY_COUNT(text) + 2];
    const wchar_t pattern[] = L"int itemx;\n";
    const u32 stride = ARRAY_COUNT(pattern) - 1;
    const u32 length = (ARRAY_COUNT(text) / stride) * stride;
    for (u32 i = 0; i < length; ++i) text[i] = pattern[i % stride];
    for (u32 language = SYNTAX_LANG_PLAIN; language < SYNTAX_LANG_COUNT; ++language) {
        memset(kinds, 0xCD, sizeof(kinds));
        syntax_classify(text, length, (SyntaxLanguage)language, kinds + 1);
        CHECK(kinds[0] == 0xCD && kinds[length + 1] == 0xCD);
        b32 correct = 1;
        for (u32 i = 0; i < length; ++i) {
            SyntaxKind expected = ((language >= SYNTAX_LANG_C && language <= SYNTAX_LANG_SCRIPT) ||
                                   language == SYNTAX_LANG_GO) &&
                                  i % stride < 3 ? SYNTAX_TYPE : SYNTAX_TEXT;
            correct &= kinds[i + 1] == expected;
        }
        CHECK(correct);
    }
}

// ---------------------------------------------------------------------------
// Solution Explorer rows and the workspace

static void test_explorer_rows(void) {
    // Solution > A > (a1, a2), B > b1, in the tree's pre-order layout.
    TreeNode nodes[6];
    memset(nodes, 0, sizeof(nodes));
    const char* labels[6] = { "Solution", "A", "a1", "a2", "B", "b1" };
    const u32 parents[6] = { INVALID_INDEX, 0, 1, 1, 0, 4 };
    for (u32 i = 0; i < 6; ++i) {
        nodes[i].label = str_cstr(labels[i]);
        nodes[i].parent = parents[i];
        nodes[i].first_child = nodes[i].last_child = nodes[i].next_sibling = INVALID_INDEX;
    }
    for (u32 i = 1; i < 6; ++i) {
        TreeNode* p = &nodes[parents[i]];
        if (p->first_child == INVALID_INDEX) p->first_child = i;
        else nodes[p->last_child].next_sibling = i;
        p->last_child = i;
        ++p->child_count;
    }
    Tree tree;
    memset(&tree, 0, sizeof(tree));
    tree.nodes = nodes;
    tree.count = 6;
    u8 memory[1024];
    Arena arena;
    arena_init(&arena, memory, sizeof(memory), "explorer");
    CHECK(explorer_memory_required(6) <= sizeof(memory));
    Explorer e;
    CHECK(explorer_init(&e, &arena, &tree));
    // The root starts expanded.
    CHECK(e.row_count == 3 && e.rows[0] == 0 && e.rows[1] == 1 && e.rows[2] == 4);
    CHECK(e.depths[0] == 0 && e.depths[1] == 1 && e.depths[2] == 1);
    CHECK(explorer_row(&e, 4) == 2 && explorer_row(&e, 2) == INVALID_INDEX);
    explorer_toggle(&e, 1);
    CHECK(e.row_count == 5 && e.rows[2] == 2 && e.rows[3] == 3 && e.rows[4] == 4 && e.depths[3] == 2);
    CHECK(explorer_is_expanded(&e, 1) && !explorer_is_expanded(&e, 4));
    // Collapsed children keep their own expansion for the next time.
    explorer_toggle(&e, 4);
    explorer_toggle(&e, 0);
    CHECK(e.row_count == 1 && explorer_row(&e, 5) == INVALID_INDEX);
    explorer_toggle(&e, 0);
    CHECK(e.row_count == 6 && e.rows[5] == 5 && e.depths[5] == 2);
    explorer_collapse_all(&e);
    CHECK(e.row_count == 3 && explorer_is_expanded(&e, 0));
    // Revealing opens every ancestor.
    CHECK(explorer_reveal(&e, 5) == 3 && e.row_count == 4 && explorer_is_expanded(&e, 4));
    CHECK(explorer_reveal(&e, 0) == 0);
    CHECK(explorer_reveal(&e, 99) == INVALID_INDEX);
    explorer_expand_all(&e);
    CHECK(e.row_count == 6);
    for (u32 i = 0; i < 6; ++i) CHECK(e.rows[i] == i && explorer_row(&e, i) == i);
    // Expanding a leaf changes nothing visible.
    explorer_set_expanded(&e, 2, 1);
    CHECK(e.row_count == 6);
    // An empty tree has no rows.
    Tree empty;
    memset(&empty, 0, sizeof(empty));
    Explorer none;
    CHECK(explorer_init(&none, &arena, &empty) && none.row_count == 0);
    explorer_expand_all(&none);
    CHECK(none.row_count == 0 && explorer_row(&none, 0) == INVALID_INDEX);
}

// Builds a tree from labels and parents (each parent before its children).
static void test_tree_from(TreeNode* nodes, Tree* tree, const char* const* labels, const u32* parents, u32 count) {
    memset(nodes, 0, sizeof(TreeNode) * count);
    for (u32 i = 0; i < count; ++i) {
        nodes[i].label = str_cstr(labels[i]);
        nodes[i].parent = parents[i];
        nodes[i].kind = i == 0 ? (u8)NODE_SOLUTION : (u8)NODE_FOLDER;
        nodes[i].first_child = nodes[i].last_child = nodes[i].next_sibling = INVALID_INDEX;
    }
    for (u32 i = 1; i < count; ++i) {
        TreeNode* p = &nodes[parents[i]];
        if (p->first_child == INVALID_INDEX) p->first_child = i;
        else nodes[p->last_child].next_sibling = i;
        p->last_child = i;
        ++p->child_count;
    }
    memset(tree, 0, sizeof(*tree));
    tree->nodes = nodes;
    tree->count = count;
}

// A reload builds another tree: what was expanded is found again by what it
// is, wherever it went, and what is gone is ignored.
static void test_explorer_keeps_expansion(void) {
    // Solution > A > (x > deep, y), B > x > deep.
    TreeNode before_nodes[8];
    Tree before;
    const char* before_labels[8] = { "Solution", "A", "x", "deep", "y", "B", "x", "deep" };
    const u32 before_parents[8] = { INVALID_INDEX, 0, 1, 2, 1, 0, 5, 6 };
    test_tree_from(before_nodes, &before, before_labels, before_parents, 8);
    u8 memory[4096];
    Arena arena;
    arena_init(&arena, memory, sizeof(memory), "explorer");
    Explorer e;
    CHECK(explorer_init(&e, &arena, &before));
    explorer_set_expanded(&e, 1, 1);   // A
    explorer_set_expanded(&e, 2, 1);   // A > x
    explorer_set_expanded(&e, 6, 1);   // B > x, hidden: B is collapsed
    u64 keys[16];
    u32 count = explorer_save_expanded(&e, keys, ARRAY_COUNT(keys));
    CHECK(count == 3);                 // the root, A and A > x; hidden nodes are not kept
    CHECK(explorer_save_expanded(&e, keys, 1) == 1);
    count = explorer_save_expanded(&e, keys, ARRAY_COUNT(keys));

    // The new tree: B first, a new C, A without y; indices all differ.
    TreeNode after_nodes[8];
    Tree after;
    const char* after_labels[8] = { "Solution", "B", "x", "deep", "C", "A", "x", "deep" };
    const u32 after_parents[8] = { INVALID_INDEX, 0, 1, 2, 0, 0, 5, 6 };
    test_tree_from(after_nodes, &after, after_labels, after_parents, 8);
    Explorer k;
    CHECK(explorer_init(&k, &arena, &after));
    u8 scratch_memory[4096];
    Arena scratch;
    arena_init(&scratch, scratch_memory, sizeof(scratch_memory), "scratch");
    explorer_restore_expanded(&k, &scratch, keys, count);
    CHECK(scratch.used == 0);
    CHECK(explorer_is_expanded(&k, 0) && explorer_is_expanded(&k, 5) && explorer_is_expanded(&k, 6));
    CHECK(!explorer_is_expanded(&k, 1) && !explorer_is_expanded(&k, 2) && !explorer_is_expanded(&k, 4));
    // Solution, B, C, A, A > x, A > x > deep.
    CHECK(k.row_count == 6 && k.rows[3] == 5 && k.rows[4] == 6 && k.rows[5] == 7);
    // Too little scratch changes nothing; no keys change nothing.
    Explorer full;
    CHECK(explorer_init(&full, &arena, &after));
    u8 tiny[8];
    Arena small;
    arena_init(&small, tiny, sizeof(tiny), "small");
    explorer_restore_expanded(&full, &small, keys, count);
    explorer_restore_expanded(&full, &scratch, keys, 0);
    CHECK(full.row_count == 4 && !explorer_is_expanded(&full, 5));
}

struct WorkspaceProbe {
    volatile u32 worker_calls;
    volatile u32 notify_calls;
    volatile u32 rebuilds;
    volatile u32 incomplete;   // the hook ran before the tree was ready
    volatile u32 hold;         // the hook waits while it is set (a load in flight)
};

static void probe_worker(Workspace* ws, void* user) {
    WorkspaceProbe* probe = (WorkspaceProbe*)user;
    atomic_add_u32(&probe->worker_calls, 1);
    if (ws->worker_rebuild) atomic_add_u32(&probe->rebuilds, 1);
    // The tree and explorer are ready when the hook runs (checked by the
    // test thread: CHECK is not thread safe).
    if (ws->tree.count == 0 || ws->explorer.row_count == 0) atomic_add_u32(&probe->incomplete, 1);
    while (atomic_load_u32(&probe->hold)) platform_sleep_ms(1);
}

static void probe_notify(Workspace* ws, void* user) {
    (void)ws;
    atomic_add_u32(&((WorkspaceProbe*)user)->notify_calls, 1);
}

static u32 find_tree_node(Tree* tree, const char* label) {
    for (u32 i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].label == str_cstr(label)) return i;
    }
    return INVALID_INDEX;
}

static void test_workspace_loading(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    SearchIndex search;
    CHECK(search_init(&search, &memory.search, test_search_config()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, &search, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char status[512];
    workspace_status(&ws, status, sizeof(status));
    CHECK(strstr(status, "open a .sln or .slnx") != 0);
    CHECK(!workspace_poll(&ws));

    String path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(fx.sln));
    CHECK(workspace_open(&ws, path));
    CHECK(ws.state == WORKSPACE_LOADING || ws.state == WORKSPACE_READY);
    workspace_status(&ws, status, sizeof(status));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && !ws.thread_running);
    CHECK(probe.worker_calls == 1 && probe.notify_calls == 1 && probe.rebuilds == 0 && probe.incomplete == 0);
    CHECK(ws.tree.count > 0 && ws.explorer.row_count >= 2);
    workspace_status(&ws, status, sizeof(status));
    CHECK(strncmp(status, "1 of 1 projects loaded | 6 files", 32) == 0);
    SearchProgress progress;
    search_progress(&search, &progress);
    // Indexing started with every file of the tree (projects included).
    CHECK(progress.state != SEARCH_STATE_EMPTY && progress.files == 8);

    // Once indexing is done, its cost is judged exactly once per load.
    ExclusionEvidence evidence;
    CHECK(ws.index_watch);
    search_index_wait(&search);
    // The process list takes room on a busy machine: the scratch arena, not
    // the test's small UI arena.
    u64 scratch_used = memory.scratch.used;
    CHECK(workspace_take_index_evidence(&ws, &memory.scratch, &evidence));
    CHECK(evidence.files_parsed == 4 && memory.scratch.used == scratch_used);
    CHECK(!workspace_take_index_evidence(&ws, &memory.scratch, &evidence));

    // Details of the solution and of a file.
    ArenaMark mark = arena_mark(&memory.ui);
    String details = workspace_details(&ws, &memory.ui, 0);
    CHECK(str_find(details, STR("Kind: Solution\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Format: .slnx (XML)\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Projects: 1\n"), 0) != INVALID_INDEX);
    u32 header = find_tree_node(&ws.tree, "Widget.h");
    CHECK(header != INVALID_INDEX);
    details = workspace_details(&ws, &memory.ui, header);
    CHECK(str_find(details, STR("Kind: File\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Item Type: ClInclude\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Full Path: "), 0) != INVALID_INDEX);
    CHECK(workspace_details(&ws, &memory.ui, ws.tree.count).len == 0);
    arena_restore(mark);
    // Revealing a file opens the folders above it.
    u32 row = explorer_reveal(&ws.explorer, header);
    CHECK(row != INVALID_INDEX && ws.explorer.rows[row] == header);

    // A reload that rebuilds the index tells the loader.
    CHECK(workspace_reload(&ws, 1));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && probe.rebuilds == 1 && probe.worker_calls == 2);

    // Requests made while loading are coalesced: the newest one wins.
    CHECK(workspace_open(&ws, STR("/definitely/missing/Other.slnx")));
    CHECK(workspace_open(&ws, path));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.tree.count > 0 && strcmp(ws.path, path.data) == 0);

    // A missing solution fails and leaves nothing loaded.
    CHECK(workspace_open(&ws, STR("/definitely/missing/Other.slnx")));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_FAILED && ws.tree.count == 0 && memory.model.used == 0);
    workspace_status(&ws, status, sizeof(status));
    CHECK(strstr(status, "Unable to open /definitely/missing/Other.slnx") != 0);
    CHECK(!workspace_open(&ws, STR("")));

    // Closing during a load throws the result away.
    CHECK(workspace_open(&ws, path));
    workspace_close(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.path[0] == 0);
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.tree.count == 0 && memory.model.used == 0);
    CHECK(!workspace_reload(&ws, 0));
    // Closing a loaded solution releases it at once.
    CHECK(workspace_open(&ws, path));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws));
    workspace_close(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && memory.model.used == 0 && memory.tree.used == 0);
    // Shutting down during a load waits for it.
    CHECK(workspace_open(&ws, path));
    workspace_shutdown(&ws);
    CHECK(!ws.thread_running);

    search_shutdown(&search);
    memory_shutdown(&memory);
    search_fixture_destroy(&fx);
}

static void test_workspace_creates_solutions_and_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, 0, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_create_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    u32 kind = 0;
    const char* error = 0;
    u32 node = 0;

    // A blank solution is created, then loaded like any other.
    String sol = scaffold_path(&memory.permanent, root, STR("Blank"), SCAFFOLD_SOLUTION, 1);
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    char status[256];
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Creating the solution...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 0 && strcmp(ws.path, sol.data) == 0);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_SOLUTION && error == 0);
    CHECK(node == INVALID_INDEX);
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));   // reported once

    // A project is added and the solution loads again with it.
    String sol_dir = path_directory(sol);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, core, STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CPP_PROJECT && error == 0);
    // The loader found the new project's node.
    CHECK(node != INVALID_INDEX && node == find_tree_node(&ws.tree, "Core"));
    if (node != INVALID_INDEX) CHECK(ws.tree.nodes[node].kind == NODE_PROJECT);

    // A project that cannot be created leaves the solution loaded and says why.
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, core, STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CPP_PROJECT && error &&
          strstr(error, "already exists") && node == INVALID_INDEX);

    // A solution that cannot be created leaves nothing open.
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.path[0] == 0 && ws.tree.count == 0 && memory.model.used == 0);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_SOLUTION && error);

    // A request made while a load runs waits for it; a newer request
    // replaces it before anything is created.
    String late = scaffold_path(&memory.permanent, sol_dir, STR("Late"), SCAFFOLD_CSHARP_PROJECT, 1);
    String queued = scaffold_path(&memory.permanent, sol_dir, STR("Queued"), SCAFFOLD_CSHARP_PROJECT, 1);
    probe.hold = 1;
    CHECK(workspace_open(&ws, sol));
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, late, STR(""), 0, STR("")));
    CHECK(workspace_open(&ws, sol));
    probe.hold = 0;
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1 && !platform_file_exists(&memory.scratch, late));
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));
    probe.hold = 1;
    CHECK(workspace_open(&ws, sol));
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, queued, STR(""), 0, STR("")));
    probe.hold = 0;
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 2);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CSHARP_PROJECT && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].label == STR("Queued"));
    // A file is added to a project and the loader finds its node.
    String source = str_concat(&memory.permanent, path_directory(core), STR(PATH_SEP_STR "Source.cpp"));
    CHECK(workspace_create(&ws, SCAFFOLD_ITEM, sol, core, source, 0, STR("")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Adding the file...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && platform_file_exists(&memory.scratch, source));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_ITEM && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].kind == NODE_FILE &&
          ws.tree.nodes[node].label == STR("Source.cpp"));
    // Again: refused, and the solution stays loaded.
    CHECK(workspace_create(&ws, SCAFFOLD_ITEM, sol, core, source, 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_ITEM && error &&
          strstr(error, "already exists") && node == INVALID_INDEX);
    // A rename keeps the user's place: the file being edited is found at
    // its new name, and the loader finds the renamed node.
    String renamed = str_concat(&memory.permanent, path_directory(core), STR(PATH_SEP_STR "Renamed.cpp"));
    workspace_keep(&ws, source);
    CHECK(workspace_rename(&ws, sol, core, source, renamed));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && platform_file_exists(&memory.scratch, renamed));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_RENAME && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].label == STR("Renamed.cpp"));
    u32 kept_node = INVALID_INDEX;
    CHECK(workspace_take_kept(&ws, &kept_node) && kept_node == node);
    // A refused rename says why and the solution stays loaded.
    CHECK(workspace_rename(&ws, sol, core, source, renamed));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_RENAME && error &&
          strstr(error, "does not exist") && node == INVALID_INDEX);
    CHECK(!workspace_rename(&ws, sol, core, STR(""), renamed));
    CHECK(!workspace_rename(&ws, STR(""), core, source, renamed));
    CHECK(!workspace_create(&ws, SCAFFOLD_RENAME, sol, core, source, 0, STR("")));
    source = renamed;
    // A delete takes the file out of the project and off the disk.
    CHECK(workspace_delete(&ws, sol, core, source, SCAFFOLD_DELETE_FILE));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Deleting...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && !platform_file_exists(&memory.scratch, source));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_DELETE && error == 0);
    for (u32 i = 0; i < ws.tree.count; ++i) CHECK(ws.tree.nodes[i].label != STR("Renamed.cpp"));
    CHECK(!workspace_delete(&ws, sol, core, source, 7));
    CHECK(!workspace_delete(&ws, sol, core, STR(""), SCAFFOLD_DELETE_FILE));
    CHECK(!workspace_create(&ws, SCAFFOLD_DELETE, sol, core, source, 0, STR("")));
    // Bad requests are refused.
    CHECK(!workspace_create(&ws, SCAFFOLD_ITEM, sol, core, STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_NONE, sol, core, STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, STR(""), STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_SOLUTION, STR(""), STR(""), STR(""), 0, STR("")));
    workspace_shutdown(&ws);

    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    String nuget = str_concat(&memory.permanent, path_directory(queued), STR(PATH_SEP_STR "NuGet.Config"));
    String remove_files[] = { sol, core, filters, queued, nuget, source };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(&memory.scratch, remove_files[i]));
    String remove_dirs[] = { path_directory(core), path_directory(queued), sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

static void test_workspace_text_files(void) {
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_text_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    CHECK(write_test_file(dir, "plain.txt", "hello\nworld\n"));
    CHECK(write_test_file(dir, "bom.cpp", "\xEF\xBB\xBFint x;\n"));
    CHECK(write_test_file(dir, "latin1.txt", "caf\xE9\n"));
    CHECK(write_test_file(dir, "overlong.txt", "\xC0\xAF"));
    CHECK(write_test_file(dir, "cut.txt", "ab\xE2\x82"));
    CHECK(write_test_file(dir, "utf8.txt", "\xE2\x82\xAC \xF0\x9F\x98\x80"));
    char path[512];
    snprintf(path, sizeof(path), "%s/binary.bin", dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (file) {
        fwrite("ab\0cd", 1, 5, file);
        fclose(file);
    }
    u8* block = (u8*)malloc(MB(2));
    Arena dest, scratch;
    arena_init(&dest, block, MB(1), "dest");
    arena_init(&scratch, block + MB(1), MB(1), "scratch");
    struct Case {
        const char* name;
        b32 ok;
        const char* text;
        const char* error;
    };
    const Case cases[] = {
        { "plain.txt", 1, "hello\nworld\n", 0 },
        { "bom.cpp", 1, "int x;\n", 0 },
        { "utf8.txt", 1, "\xE2\x82\xAC \xF0\x9F\x98\x80", 0 },
        { "latin1.txt", 0, 0, "File is not valid UTF-8 text." },
        { "overlong.txt", 0, 0, "File is not valid UTF-8 text." },
        { "cut.txt", 0, 0, "File is not valid UTF-8 text." },
        { "binary.bin", 0, 0, "This file contains binary data and cannot be shown." },
        { "missing.txt", 0, 0, "Unable to read this file." },
    };
    for (u32 i = 0; i < ARRAY_COUNT(cases); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, cases[i].name);
        String text;
        const char* error = 0;
        u64 used = dest.used;
        b32 ok = workspace_read_text(&dest, &scratch, str_cstr(path), KB(64), &text, &error);
        CHECK(ok == cases[i].ok);
        if (cases[i].ok) CHECK(text == str_cstr(cases[i].text) && error == 0);
        else CHECK(error && strcmp(error, cases[i].error) == 0 && text.len == 0 && dest.used == used);
        CHECK(scratch.used == 0);
    }
    // Files over the limit are refused before they are read.
    String text;
    const char* error = 0;
    snprintf(path, sizeof(path), "%s/plain.txt", dir);
    u64 used = dest.used;
    CHECK(!workspace_read_text(&dest, &scratch, str_cstr(path), 4, &text, &error));
    CHECK(error && strcmp(error, "File is too large to open here.") == 0 && dest.used == used);
    free(block);

    CHECK(workspace_is_text_file(STR("C:\\src\\Main.CPP")) && workspace_is_text_file(STR("a/b/.editorconfig")));
    CHECK(workspace_is_text_file(STR("Game.slnx")) && !workspace_is_text_file(STR("logo.png")));
    CHECK(!workspace_is_text_file(STR("Makefile")));
    CHECK(strcmp(workspace_kind_name(NODE_PROJECT), "Project") == 0 && strcmp(workspace_kind_name(999), "Item") == 0);

    const char* names[] = { "plain.txt", "bom.cpp", "latin1.txt", "overlong.txt", "cut.txt", "utf8.txt", "binary.bin" };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) remove_test_file(dir, names[i]);
    test_remove_directory(dir);
}

// Posts a finder query and copies its final results.
static void finder_now(Finder* f, SearchIndex* index, u32 mode, const char* text) {
    finder_query(f, index, mode, str_cstr(text), 1);
    search_wait_results(index);
    finder_poll(f, index);
    // Reference previews are filled after the results.
    for (u32 i = 0; i < 200 && f->searching; ++i) {
        platform_sleep_ms(5);
        finder_poll(f, index);
    }
}

static void test_finder(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    Finder f;
    CHECK(finder_init(&f, &s.memory.permanent));
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        char buffer[1024];
        char status[256];

        // Open Any File: name, project, folder.
        finder_now(&f, index, SEARCH_FILES, "wm.h");
        CHECK(f.count >= 1 && f.selected == 0);
        CHECK(finder_cell(&f, index, 0, 0, buffer, sizeof(buffer)) == STR("WidgetManager.h"));
        CHECK(finder_cell(&f, index, 0, 1, buffer, sizeof(buffer)) == STR("Game"));
        CHECK(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)).len > 0);
        FinderTarget target;
        CHECK(finder_target(&f, index, 0, &target) && target.line == 0 && target.length == 0);
        CHECK(s.tree.nodes[target.node].label == STR("WidgetManager.h"));
        CHECK(finder_column_title(SEARCH_FILES, 1) == STR("Project"));
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "match") && strstr(status, "symbols indexed"));
        CHECK(!finder_cell(&f, index, f.count, 0, buffer, sizeof(buffer)).len);
        CHECK(!finder_target(&f, index, f.count, &target));

        // Go To Symbol: scoped name, kind and location.
        finder_now(&f, index, SEARCH_SYMBOLS, "update");
        CHECK(f.count >= 1);
        CHECK(finder_cell(&f, index, 0, 0, buffer, sizeof(buffer)) == STR("Widget::update"));
        CHECK(finder_cell(&f, index, 0, 1, buffer, sizeof(buffer)) == STR("member function"));
        CHECK(str_find(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)), STR(":"), 0) != INVALID_INDEX);
        CHECK(finder_target(&f, index, 0, &target) && target.line >= 3 && target.length == 0);

        // Find in Files: location and the matched text's place.
        finder_now(&f, index, SEARCH_FIND_ALL, "g_widget_count");
        CHECK(f.count == 2);
        String location = finder_cell(&f, index, 0, 1, buffer, sizeof(buffer));
        CHECK(str_find(location, STR("Widget.h:6:12"), 0) != INVALID_INDEX ||
              str_find(location, STR("Widget.cpp:2:5"), 0) != INVALID_INDEX);
        CHECK(str_find(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)), STR("g_widget_count"), 0) != INVALID_INDEX);
        CHECK(finder_target(&f, index, 0, &target) && target.line > 0 && target.length == 14);
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "2 matches | all files") != 0);

        // Find All References: declarations name their kind; columns show 1-based.
        finder_now(&f, index, SEARCH_REFERENCES, "  update ");
        CHECK(f.count == 2 && strcmp(f.query, "update") == 0);
        u32 header = INVALID_INDEX;
        for (u32 i = 0; i < f.count; ++i) {
            if (str_find(finder_cell(&f, index, i, 1, buffer, sizeof(buffer)), STR("Widget.h:4:10"), 0) != INVALID_INDEX) {
                header = i;
            }
        }
        CHECK(header != INVALID_INDEX);
        if (header != INVALID_INDEX) {
            String file = finder_cell(&f, index, header, 0, buffer, sizeof(buffer));
            CHECK(str_find(file, STR("Widget.h  -  "), 0) == 0);
            CHECK(str_find(finder_cell(&f, index, header, 2, buffer, sizeof(buffer)), STR("update(float dt)"), 0) !=
                  INVALID_INDEX);
            CHECK(finder_target(&f, index, header, &target) && target.line == 4 && target.column == 9 &&
                  target.length == 6);
        }
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "2 references in 2 files") != 0);

        // The selection follows its result while results change; a query
        // that finds the same results keeps it.
        f.selected = 1;
        u64 kept = f.refs[1];
        CHECK(!finder_poll(&f, index) && f.selected == 1);
        f.fresh = 0;
        search_references_query(index, STR("update"));
        search_wait_results(index);
        finder_poll(&f, index);
        CHECK(f.selected != INVALID_INDEX && f.refs[f.selected] == kept);

        // Without a solution, text and reference queries are empty.
        finder_query(&f, index, SEARCH_REFERENCES, STR("update"), 0);
        CHECK(f.query[0] == 0 && f.count == 0 && f.selected == INVALID_INDEX);
        finder_status(&f, index, 0, 1, status, sizeof(status));
        CHECK(strcmp(status, "Loading solution...") == 0);
        finder_status(&f, index, 0, 0, status, sizeof(status));
        CHECK(strcmp(status, "No solution is open.") == 0);
        CHECK(strcmp(finder_title(SEARCH_SYMBOLS), "Go To Symbol") == 0 && finder_placeholder(SEARCH_FILES)[0]);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

// ---------------------------------------------------------------------------
// Editor

// Monospace layout for the editor tests: 10 px per byte, tabs to 4 columns.
static f32 test_x_of(void* user, String line, u32 byte) {
    (void)user;
    u32 column = 0;
    for (u32 i = 0; i < byte && i < line.len; ++i) column = line.data[i] == '\t' ? (column / 4 + 1) * 4 : column + 1;
    return (f32)column * 10.0f;
}

static u32 test_hit(void* user, String line, f32 x) {
    for (u32 i = 0; i <= line.len; ++i) {
        f32 here = test_x_of(user, line, i);
        f32 next = i < line.len ? test_x_of(user, line, i + 1) : here;
        if (x < (here + next) * 0.5f || i == line.len) return i;
    }
    return line.len;
}

static const EditorLayout g_test_layout = { 0, test_x_of, test_hit };

static b32 editor_is(EditorBuffer* e, const char* text) {
    return editor_text(e) == str_cstr(text);
}

// The line index must match the text after every edit.
static b32 editor_lines_ok(EditorBuffer* e) {
    String text = editor_text(e);
    u32 line = 0;
    if (e->line_starts[0] != 0) return 0;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n' && (++line >= e->line_count || e->line_starts[line] != i + 1)) return 0;
    }
    return line + 1 == e->line_count;
}

static void test_editor_basics(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_memory_required(4096, 256, 64, 4096) <= MB(4));
    CHECK(editor_init(&e, &arena, 4096, 256, 64, 4096));
    CHECK(editor_length(&e) == 0 && e.line_count == 1 && !editor_dirty(&e));
    CHECK(editor_set_text(&e, STR("int main() {\r\n    return 0;\r\n}")));
    CHECK(e.crlf && e.line_count == 3 && editor_lines_ok(&e));
    CHECK(editor_line(&e, 1) == STR("    return 0;") && editor_line(&e, 2) == STR("}"));
    CHECK(editor_line_end(&e, 0) == 12 && editor_line_start(&e, 1) == 14 && editor_line_of(&e, 13) == 0);

    // Typing coalesces into one undo group; moving the caret ends it.
    editor_set_caret(&e, 12, 12);
    CHECK(editor_insert(&e, STR(" "))  && editor_insert(&e, STR("/")) && editor_insert(&e, STR("/")));
    CHECK(editor_line(&e, 0) == STR("int main() { //") && editor_dirty(&e) && editor_lines_ok(&e));
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);
    CHECK(editor_insert(&e, STR("x")));
    CHECK(editor_undo(&e) && editor_line(&e, 0) == STR("int main() { //") && e.carets[0].head == 0);
    CHECK(editor_undo(&e) && editor_is(&e, "int main() {\r\n    return 0;\r\n}") && e.carets[0].head == 12);
    CHECK(!editor_dirty(&e) && !editor_undo(&e));
    CHECK(editor_redo(&e) && editor_line(&e, 0) == STR("int main() { //") && e.carets[0].head == 15);
    CHECK(editor_redo(&e) && editor_line(&e, 0) == STR("xint main() { //") && !editor_redo(&e));
    editor_mark_saved(&e);
    CHECK(!editor_dirty(&e));
    CHECK(editor_undo(&e) && editor_dirty(&e) && editor_redo(&e) && !editor_dirty(&e));

    // A new line keeps the indentation and uses the file's line breaks.
    editor_set_caret(&e, editor_line_end(&e, 1), editor_line_end(&e, 1));
    CHECK(editor_newline(&e) && editor_line(&e, 2) == STR("    ") && e.line_count == 4 && editor_lines_ok(&e));
    CHECK(editor_byte(&e, editor_line_end(&e, 1)) == '\r');
    CHECK(editor_insert(&e, STR("x++;")) && editor_line(&e, 2) == STR("    x++;"));
    // Backspace and Delete, by character and by word; CRLF is one character.
    CHECK(editor_delete(&e, 0, 1) && editor_line(&e, 2) == STR("    x") && editor_lines_ok(&e));
    editor_set_caret(&e, editor_line_start(&e, 2), editor_line_start(&e, 2));
    CHECK(editor_delete(&e, 0, 0) && e.line_count == 3 && editor_line(&e, 1) == STR("    return 0;    x"));
    CHECK(editor_lines_ok(&e));
    CHECK(editor_delete(&e, 1, 0) && editor_line(&e, 1) == STR("    return 0;   x"));
    // Selections are replaced and deleted as a whole.
    editor_set_caret(&e, 1, 4);
    CHECK(editor_insert(&e, STR("long")) && editor_line(&e, 0) == STR("xlong main() { //"));
    CHECK(e.carets[0].head == 5 && e.carets[0].anchor == 5);
    editor_select_all(&e);
    CHECK(editor_delete(&e, 0, 0) && editor_length(&e) == 0 && e.line_count == 1);
    CHECK(editor_undo(&e) && e.line_count == 3 && editor_lines_ok(&e));

    // Words, Home (smart) and End.
    CHECK(editor_set_text(&e, STR("  foo_bar(baz, 42);\nnext")));
    editor_set_caret(&e, 0, 0);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 2);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 9);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 1, 0, &g_test_layout);
    CHECK(e.carets[0].head == 10 && e.carets[0].anchor == 9);
    editor_move(&e, EDITOR_MOVE_END, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 19);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 20);   // stops at the line break
    editor_move(&e, EDITOR_MOVE_WORD_LEFT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 19);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 2);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);
    u32 from, to;
    editor_word_at(&e, 5, &from, &to);
    CHECK(from == 2 && to == 9);
    editor_word_at(&e, 9, &from, &to);
    CHECK(from == 2 && to == 9);   // right after a word still means it
    editor_word_at(&e, 14, &from, &to);
    CHECK(from == 14 && to == 14);

    // Up and down keep the pixel column across short lines and tabs.
    CHECK(editor_set_text(&e, STR("abcdefgh\nab\n\tcdefgh")));
    editor_set_caret(&e, 6, 6);
    editor_move(&e, EDITOR_MOVE_DOWN, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 11);   // end of "ab"
    editor_move(&e, EDITOR_MOVE_DOWN, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 15);   // x 60 after the tab (x 40): "cd|"
    editor_move(&e, EDITOR_MOVE_UP, 1, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_UP, 1, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6 && e.carets[0].anchor == 15);
    editor_move(&e, EDITOR_MOVE_UP, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6);
    editor_move(&e, EDITOR_MOVE_PAGE_DOWN, 0, 10, &g_test_layout);
    CHECK(e.carets[0].head == 15);
    editor_move(&e, EDITOR_MOVE_PAGE_DOWN, 0, 10, &g_test_layout);
    CHECK(e.carets[0].head == editor_length(&e));
    editor_move(&e, EDITOR_MOVE_DOCUMENT_START, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);

    // Finding wraps around and ignores ASCII case.
    CHECK(editor_set_text(&e, STR("Foo bar foo\nFOO")));
    CHECK(editor_find(&e, STR("foo"), 0, 1) == 0 && editor_find(&e, STR("foo"), 1, 1) == 8);
    CHECK(editor_find(&e, STR("foo"), 9, 1) == 12 && editor_find(&e, STR("foo"), 13, 1) == 0);
    CHECK(editor_find(&e, STR("foo"), 8, 0) == 0 && editor_find(&e, STR("foo"), 0, 0) == 12);
    CHECK(editor_find(&e, STR("baz"), 0, 1) == INVALID_INDEX && editor_find(&e, STR(""), 0, 1) == INVALID_INDEX);
    CHECK(editor_count_matches(&e, STR("FOO"), 100) == 3 && editor_count_matches(&e, STR("o"), 2) == 2);
    CHECK(editor_count_matches(&e, STR("oo"), 100) == 3);

    // Multi-byte characters move and delete as one.
    CHECK(editor_set_text(&e, STR("a\xC3\xA9\xE2\x82\xAC" "b")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6);
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "a\xC3\xA9" "b"));
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "ab"));

    // Edits that do not fit are refused whole.
    char big[5000];
    memset(big, 'x', sizeof(big));
    CHECK(!editor_insert(&e, str_make(big, sizeof(big))) && e.overflowed && editor_is(&e, "ab"));
    CHECK(!editor_set_text(&e, str_make(big, sizeof(big))));
    char lines[600];
    memset(lines, '\n', sizeof(lines));
    CHECK(!editor_insert(&e, str_make(lines, sizeof(lines))) && e.line_count == 1);
    free(block);
}

static void test_editor_multi_caret(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 8192, 512, 256, 8192));
    CHECK(editor_set_text(&e, STR("alpha\nbeta\ngamma\ndelta")));
    // Column selection: one caret per line at the same x.
    editor_column_select(&e, 0, 10.0f, 2, 30.0f, &g_test_layout);
    CHECK(e.caret_count == 3 && e.primary == 2);
    CHECK(e.carets[0].anchor == 1 && e.carets[0].head == 3 && e.carets[1].head == 9 && e.carets[2].head == 14);
    // Typing replaces every selection; one undo puts them all back.
    CHECK(editor_insert(&e, STR("_")));
    CHECK(editor_is(&e, "a_ha\nb_a\ng_ma\ndelta") && editor_lines_ok(&e));
    CHECK(e.caret_count == 3 && e.carets[0].head == 2 && e.carets[1].head == 7 && e.carets[2].head == 11);
    CHECK(editor_insert(&e, STR("!")) && editor_is(&e, "a_!ha\nb_!a\ng_!ma\ndelta"));
    CHECK(editor_undo(&e) && editor_is(&e, "alpha\nbeta\ngamma\ndelta"));
    CHECK(editor_redo(&e) && editor_is(&e, "a_!ha\nb_!a\ng_!ma\ndelta") && e.caret_count == 3);
    // Copy gives one line per caret; pasting as many lines gives one each.
    char copied[256];
    b32 whole = 0;
    editor_move(&e, EDITOR_MOVE_LEFT, 1, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_LEFT, 1, 0, &g_test_layout);
    u32 n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(!whole && str_make(copied, n) == STR("_!\n_!\n_!"));
    editor_move(&e, EDITOR_MOVE_END, 0, 0, &g_test_layout);
    CHECK(editor_paste(&e, STR("1\n2\n3")) && editor_is(&e, "a_!ha1\nb_!a2\ng_!ma3\ndelta"));
    // Otherwise every caret gets all of it.
    CHECK(editor_paste(&e, STR("xy")) && editor_is(&e, "a_!ha1xy\nb_!a2xy\ng_!ma3xy\ndelta"));
    // Backspace at every caret, a new line at every caret.
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "a_!ha1x\nb_!a2x\ng_!ma3x\ndelta"));
    CHECK(editor_newline(&e) && e.line_count == 7 && editor_lines_ok(&e));
    CHECK(editor_undo(&e) && e.line_count == 4);
    // Escape keeps the primary caret.
    editor_single_caret(&e);
    CHECK(e.caret_count == 1 && editor_line_of(&e, e.carets[0].head) == 2);
    // Carets that meet merge.
    editor_set_caret(&e, 2, 2);
    CHECK(editor_add_caret(&e, 3, 3) && e.caret_count == 2 && e.primary == 1);
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    CHECK(e.caret_count == 2);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.caret_count == 1 && e.carets[0].head == 0);
    // Ctrl+Alt+Down adds carets below at the same column.
    editor_set_caret(&e, 2, 2);
    editor_add_caret_vertical(&e, 1, &g_test_layout);
    editor_add_caret_vertical(&e, 1, &g_test_layout);
    CHECK(e.caret_count == 3 && e.primary == 2 && editor_line_of(&e, e.carets[2].head) == 2);
    // Backspace with neighbors whose words overlap deletes each part once.
    CHECK(editor_set_text(&e, STR("abcdef")));
    editor_set_caret(&e, 2, 2);
    CHECK(editor_add_caret(&e, 4, 4));
    CHECK(editor_delete(&e, 0, 1) && editor_is(&e, "ef") && e.caret_count == 1);
    free(block);
}

static void test_editor_lines_cut_indent(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 8192, 512, 256, 8192));
    CHECK(editor_set_text(&e, STR("one\ntwo\nthree")));
    // Without a selection, copy and cut take whole lines.
    editor_set_caret(&e, 5, 5);
    char copied[64];
    b32 whole = 0;
    u32 n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(whole && str_make(copied, n) == STR("two\n"));
    editor_set_caret(&e, 10, 10);
    n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(whole && str_make(copied, n) == STR("three\n"));
    CHECK(editor_copy_selection(&e, copied, 2, &whole) == 6);   // the size needed
    editor_set_caret(&e, 5, 5);
    CHECK(editor_cut(&e) && editor_is(&e, "one\nthree") && e.carets[0].head == 4 && editor_lines_ok(&e));
    // Indent and outdent every touched line; empty lines stay empty.
    CHECK(editor_set_text(&e, STR("a\n\nb\nc")));
    editor_set_caret(&e, 5, 0);   // lines 0..2: the selection ends where line 3 starts
    CHECK(editor_line_of(&e, 5) == 3);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "    a\n\n    b\nc") && editor_lines_ok(&e));
    CHECK(e.carets[0].anchor == 0 && e.carets[0].head == 13);
    CHECK(editor_indent(&e, 1, 4) && editor_is(&e, "a\n\nb\nc"));
    // A selection ending at a line start does not touch that line.
    editor_set_caret(&e, 0, 3);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "    a\n\nb\nc"));
    // Tab without a selection: spaces to the next stop; Shift+Tab outdents.
    CHECK(editor_set_text(&e, STR("ab")));
    editor_set_caret(&e, 1, 1);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "a   b") && e.carets[0].head == 4);
    CHECK(editor_set_text(&e, STR("\tx")));
    editor_set_caret(&e, 2, 2);
    CHECK(editor_indent(&e, 1, 4) && editor_is(&e, "x"));
    free(block);
}

// Typing braces: Enter after "{" indents one level deeper, and a closing
// bracket typed after only blanks snaps back to its opener's indentation.
// Tab and Shift+Tab act on every selected line, however many: more lines
// than there can be carets still indent whole and undo in one step.
static void test_editor_indent_many_lines(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    const u32 lines = 3000;   // well over EDITOR_MAX_CARETS
    CHECK(lines > EDITOR_MAX_CARETS);
    static char plain[2 * 3000];
    static char indented[6 * 3000];
    for (u32 i = 0; i < lines; ++i) {
        memcpy(plain + 2 * i, "x\n", 2);
        memcpy(indented + 6 * i, "    x\n", 6);
    }
    String plain_text = str_make(plain, 2 * lines - 1);
    String indented_text = str_make(indented, 6 * lines - 1);

    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 32768, 4096, 4096, 32768));
    CHECK(editor_set_text(&e, plain_text));
    editor_select_all(&e);
    CHECK(editor_indent(&e, 0, 4) && editor_text(&e) == indented_text && editor_lines_ok(&e));
    // The selection still covers every line.
    CHECK(e.caret_count == 1 && editor_caret_start(&e.carets[0]) == 0 &&
          editor_caret_end(&e.carets[0]) == indented_text.len);
    // One undo puts every line back; one redo indents them all again.
    CHECK(editor_undo(&e) && editor_text(&e) == plain_text && editor_lines_ok(&e));
    // Too many lines for a caret each: the lines come back selected.
    CHECK(e.caret_count == 1 && editor_caret_start(&e.carets[0]) == 0 &&
          editor_caret_end(&e.carets[0]) == plain_text.len);
    CHECK(!editor_undo(&e));
    CHECK(editor_redo(&e) && editor_text(&e) == indented_text && editor_lines_ok(&e));
    CHECK(e.caret_count == 1 && editor_caret_start(&e.carets[0]) == 0 &&
          editor_caret_end(&e.carets[0]) == indented_text.len);
    // Shift+Tab takes the level off every line.
    editor_select_all(&e);
    CHECK(editor_indent(&e, 1, 4) && editor_text(&e) == plain_text && editor_lines_ok(&e));
    CHECK(editor_undo(&e) && editor_text(&e) == indented_text);

    // Carets whose selections share lines indent each line once, and lines
    // between the selections stay as they are.
    CHECK(editor_set_text(&e, plain_text));
    editor_set_caret(&e, 0, 2 * 1500 + 1);           // lines 0..1500
    CHECK(editor_add_caret(&e, 2 * 1500, 2 * 2000));   // lines 1500..1999 (ends at line 2000's start)
    CHECK(editor_add_caret(&e, 2 * 2500, 2 * 2999 + 1));   // lines 2500..2999
    CHECK(editor_indent(&e, 0, 4) && editor_lines_ok(&e));
    {
        String t = editor_text(&e);
        b32 ok = t.len == plain_text.len + 4 * 2500;
        u32 at = 0;
        for (u32 i = 0; i < lines && ok; ++i) {
            b32 in = i < 2000 || i >= 2500;
            String want = in ? STR("    x") : STR("x");
            ok = at + want.len <= t.len && str_make(t.data + at, want.len) == want;
            at += want.len + 1;
        }
        CHECK(ok);
    }
    CHECK(editor_undo(&e) && editor_text(&e) == plain_text && editor_lines_ok(&e));

    // A history too small for the command ends it; every line still changes.
    EditorBuffer small;
    CHECK(editor_init(&small, &arena, 32768, 4096, 64, 1024));
    CHECK(editor_set_text(&small, plain_text));
    editor_select_all(&small);
    CHECK(editor_indent(&small, 0, 4) && editor_text(&small) == indented_text && editor_lines_ok(&small));
    CHECK(!editor_undo(&small) && editor_text(&small) == indented_text);

    // Text that would not fit is refused whole: no line changes.
    EditorBuffer tight;
    CHECK(editor_init(&tight, &arena, 8192, 4096, 4096, 32768));
    CHECK(editor_set_text(&tight, plain_text));
    editor_select_all(&tight);
    CHECK(!editor_indent(&tight, 0, 4) && tight.overflowed && editor_text(&tight) == plain_text);
    free(block);
}

static void test_editor_braces(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 8192, 512, 256, 8192));

    // Enter after "{" goes one level deeper; "}" then snaps back.
    CHECK(editor_set_text(&e, STR("    if (x) {")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_newline(&e) && editor_is(&e, "    if (x) {\n        "));
    CHECK(editor_type(&e, STR("y();")) && editor_newline(&e));
    CHECK(editor_is(&e, "    if (x) {\n        y();\n        "));
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "    if (x) {\n        y();\n    }") && editor_lines_ok(&e));
    CHECK(e.carets[0].head == editor_length(&e));
    // One undo takes back the dedent with the brace.
    CHECK(editor_undo(&e) && editor_line(&e, 2) == STR("        "));

    // Enter between "{" and "}" gives the brace its own line; the caret sits
    // on the indented line between.
    CHECK(editor_set_text(&e, STR("\tvoid f() {}")));
    editor_set_caret(&e, 11, 11);
    CHECK(editor_newline(&e) && editor_is(&e, "\tvoid f() {\n\t\t\n\t}") && editor_lines_ok(&e));
    CHECK(e.carets[0].head == 14 && e.caret_count == 1);
    CHECK(editor_undo(&e) && editor_is(&e, "\tvoid f() {}"));
    // Blanks between the caret and the brace go away.
    CHECK(editor_set_text(&e, STR("{  }")));
    editor_set_caret(&e, 1, 1);
    CHECK(editor_newline(&e) && editor_is(&e, "{\n    \n}") && e.carets[0].head == 6);
    // A brace in a comment or a literal opens nothing.
    CHECK(editor_set_text(&e, STR("  x; // {")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_newline(&e) && editor_is(&e, "  x; // {\n  "));
    CHECK(editor_set_text(&e, STR("  s = \"{")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_newline(&e) && editor_is(&e, "  s = \"{\n  "));

    // Closing brackets find their opener past nested pairs, literals and comments.
    CHECK(editor_set_text(&e, STR("  void f() {\n      if (a) { b(); }\n      s = \"}\"; c = '}';\n      /* } */ // }\n      ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 4) == STR("  }"));
    // A block comment spanning lines hides its brackets.
    CHECK(editor_set_text(&e, STR("x {\n    /*\n    }\n    */\n        ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 4) == STR("}"));
    // Parentheses and square brackets too.
    CHECK(editor_set_text(&e, STR("  call(a,\n         b\n         ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR(")")) && editor_line(&e, 2) == STR("  )"));
    CHECK(editor_set_text(&e, STR("int v[] = [\n    1,\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("]")) && editor_line(&e, 2) == STR("]"));

    // No dedent after text, with no opener, or over a selection.
    CHECK(editor_set_text(&e, STR("{\n    x")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "{\n    x}"));
    CHECK(editor_set_text(&e, STR("x\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "x\n    }"));
    CHECK(editor_set_text(&e, STR("{\n    ab")));
    editor_set_caret(&e, 6, 8);
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "{\n    }"));
    // A dedent that changes nothing still types the brace.
    CHECK(editor_set_text(&e, STR("{\n")));
    editor_set_caret(&e, 2, 2);
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "{\n}") && e.carets[0].head == 3);

    // Every caret dedents to its own opener.
    CHECK(editor_set_text(&e, STR("a {\n    \n}\n  b {\n        \n  }")));
    editor_set_caret(&e, 8, 8);
    CHECK(editor_add_caret(&e, 25, 25));
    CHECK(editor_type(&e, STR("}")) && editor_is(&e, "a {\n}\n}\n  b {\n  }\n  }") && editor_lines_ok(&e));
    CHECK(e.caret_count == 2 && e.carets[0].head == 5 && e.carets[1].head == 17);

    // Inside a block comment nothing indents or dedents.
    CHECK(editor_set_text(&e, STR("void f() {\n    /**\n     * see {")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_newline(&e) && editor_line(&e, 3) == STR("     "));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 3) == STR("     }"));
    CHECK(editor_set_text(&e, STR("{\n    /* open {\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR(")")) && editor_line(&e, 2) == STR("    )"));
    // So is an operator that continues an expression, even before " * ".
    CHECK(editor_set_text(&e, STR("if (x) {\n    y = a\n      * b;\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 3) == STR("}"));
    CHECK(editor_set_text(&e, STR("    y = a\n      * b {")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_newline(&e) && editor_line(&e, 2) == STR("          "));
    // A comment's " * " lines after a closed comment are code again.
    CHECK(editor_set_text(&e, STR("{\n    /* a */\n    * p = 0;\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 3) == STR("}"));
    // A dereference at the start of a line is code.
    CHECK(editor_set_text(&e, STR("if (p) {\n    *p = 0;\n    ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 2) == STR("}"));
    // Only closers, or a line of nothing but brackets, find no opener.
    CHECK(editor_set_text(&e, STR("}}}\n)))]]]\n  ")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    CHECK(editor_type(&e, STR("}")) && editor_line(&e, 2) == STR("  }"));
    {
        static char brackets[4000];
        brackets[0] = '{';
        for (u32 i = 1; i < sizeof(brackets) - 1; ++i) brackets[i] = (i & 1) ? '{' : '(';
        brackets[sizeof(brackets) - 1] = '\n';
        CHECK(editor_set_text(&e, str_make(brackets, sizeof(brackets))));
        editor_set_caret(&e, editor_length(&e), editor_length(&e));
        CHECK(editor_insert(&e, STR("  ")));
        CHECK(editor_type(&e, STR("}")) && editor_line(&e, 1) == STR("}"));   // the last '{' of many matches
    }

    {
        // The opener comes before more matched pairs on its line than the
        // scan keeps track of at once.
        static char pairs[2 + 2 * 100 + 6];
        u32 n = 0;
        pairs[n++] = ' ';
        pairs[n++] = '{';
        for (u32 i = 0; i < 100; ++i) {
            pairs[n++] = '{';
            pairs[n++] = '}';
        }
        memcpy(pairs + n, "\n     ", 6);
        n += 6;
        CHECK(editor_set_text(&e, str_make(pairs, n)));
        editor_set_caret(&e, n, n);
        CHECK(editor_type(&e, STR("}")) && editor_line(&e, 1) == STR(" }"));
    }

    // An edit that does not fit is refused whole.
    CHECK(editor_init(&e, &arena, 16, 16, 16, 64));
    CHECK(editor_set_text(&e, STR("{}0123456789abc")));
    editor_set_caret(&e, 1, 1);
    CHECK(!editor_newline(&e) && e.overflowed && editor_is(&e, "{}0123456789abc"));
    free(block);
}

// A typed closing bracket looks back at most EDITOR_BRACKET_SCAN bytes, for
// all carets together, and reads the text in place.
static void test_editor_bracket_budget(void) {
    u64 size = MB(8);
    u8* block = (u8*)malloc(size);
    Arena arena;
    arena_init(&arena, block, size, "editor");
    EditorBuffer e;
    u32 capacity = EDITOR_BRACKET_SCAN * 3;
    CHECK(editor_init(&e, &arena, capacity, capacity / 8, 64, 4096));
    char* text = (char*)malloc(capacity);
    const char filler[] = "    x = y;\n";   // 11 bytes, 10 of them scanned
    u32 filler_len = (u32)sizeof(filler) - 1;
    u32 budget_lines = EDITOR_BRACKET_SCAN / (filler_len - 1);   // filler lines the budget covers
    u32 sixty = budget_lines * 6 / 10;
    u32 fifty = budget_lines * 5 / 10;

    // An opener just past the budget is not found; just inside it is.
    for (u32 inside = 0; inside < 2; ++inside) {
        u32 n = 0;
        memcpy(text + n, "{\n", 2);
        n += 2;
        u32 lines = inside ? budget_lines - 1 : budget_lines + 1;
        for (u32 i = 0; i < lines; ++i) {
            memcpy(text + n, filler, filler_len);
            n += filler_len;
        }
        memcpy(text + n, "    ", 4);
        n += 4;
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, n, n);
        CHECK(editor_type(&e, STR("}")));
        String last = editor_line(&e, e.line_count - 1);
        CHECK(inside ? last == STR("}") : last == STR("    }"));
    }

    // One line longer than the budget ends the scan.
    {
        u32 n = 0;
        memcpy(text + n, "{\n", 2);
        n += 2;
        for (u32 i = 0; i < EDITOR_BRACKET_SCAN + 1; ++i) text[n++] = 'x';
        memcpy(text + n, "\n  ", 3);
        n += 3;
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, n, n);
        CHECK(editor_type(&e, STR("}")) && editor_line(&e, 2) == STR("  }"));
    }

    // Carets share the budget: each alone finds its opener, together the
    // second runs out.
    {
        u32 n = 0;
        memcpy(text + n, "{\n", 2);
        n += 2;
        for (u32 i = 0; i < sixty; ++i) {
            memcpy(text + n, filler, filler_len);
            n += filler_len;
        }
        memcpy(text + n, "    \n{\n", 7);
        u32 first = n + 4;
        n += 7;
        for (u32 i = 0; i < fifty; ++i) {
            memcpy(text + n, filler, filler_len);
            n += filler_len;
        }
        memcpy(text + n, "    ", 4);
        n += 4;
        u32 second = n;
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, second, second);
        CHECK(editor_type(&e, STR("}")) && editor_line(&e, e.line_count - 1) == STR("}"));
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, first, first);
        CHECK(editor_add_caret(&e, second, second));
        // The scan reads in place and never touches the heap.
        PlatformMemoryCounters before = {};
        PlatformMemoryCounters after = {};
        platform_memory_counters(&before);
        CHECK(editor_type(&e, STR("}")));
        platform_memory_counters(&after);
        CHECK(after.heap_bytes == before.heap_bytes && after.private_bytes == before.private_bytes);
        CHECK(editor_line(&e, sixty + 1) == STR("}"));
        CHECK(editor_line(&e, e.line_count - 1) == STR("    }"));
        CHECK(editor_lines_ok(&e));
    }
    // Following " * " lines up to their "/*" spends the budget too: when it
    // runs out the text is left alone.
    for (u32 enter = 0; enter < 2; ++enter) {
        u32 n = 0;
        memcpy(text + n, "{\n", 2);
        n += 2;
        u32 star_len = 2000;
        // Enter: more than the budget; a closer: 60% of it, read once to
        // follow the " * " lines and again to look for the opener.
        u32 stars = enter ? EDITOR_BRACKET_SCAN / star_len + 8 : EDITOR_BRACKET_SCAN / star_len * 6 / 10;
        for (u32 i = 0; i < stars; ++i) {
            memcpy(text + n, " * ", 3);
            n += 3;
            for (u32 k = 3; k < star_len; ++k) text[n++] = 'x';
            text[n++] = '\n';
        }
        const char* tail = enter ? " * y {" : " * a\n    ";
        u32 tail_len = (u32)strlen(tail);
        memcpy(text + n, tail, tail_len);
        n += tail_len;
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, n, n);
        if (enter) {
            CHECK(editor_newline(&e) && editor_line(&e, e.line_count - 1) == STR(" "));
        } else {
            CHECK(editor_type(&e, STR("}")) && editor_line(&e, e.line_count - 1) == STR("    }"));
        }
    }
    // Enter after a line longer than the budget keeps its indentation.
    {
        u32 n = 0;
        text[n++] = ' ';
        for (u32 i = 0; i < EDITOR_BRACKET_SCAN; ++i) text[n++] = 'x';
        text[n++] = '{';
        CHECK(editor_set_text(&e, str_make(text, n)));
        editor_set_caret(&e, n, n);
        CHECK(editor_newline(&e) && editor_line(&e, 1) == STR(" "));
    }
    free(text);
    free(block);
}

// The Output panel's log: appends never fail; the oldest lines make room.
static void test_editor_append_log(void) {
    static u8 block[KB(512)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "editor");
    CHECK(editor_memory_required(64, 8, 0, 0) <= sizeof(block));
    EditorBuffer e;
    if (!editor_init(&e, &arena, 64, 8, 0, 0)) {
        CHECK(!"editor init");
        return;
    }
    CHECK(editor_append(&e, STR("one\ntwo\n")) == 0);
    CHECK(editor_text(&e) == STR("one\ntwo\n") && e.line_count == 3 && !editor_dirty(&e));
    u32 version = e.version;
    editor_set_caret(&e, 4, 4);
    // Line capacity (8): the oldest lines go, a quarter more than needed.
    CHECK(editor_append(&e, STR("3\n4\n5\n")) == 0);
    CHECK(editor_append(&e, STR("6\n7\n8\n")) == 10);
    String text = editor_text(&e);
    CHECK(e.version != version && text == STR("4\n5\n6\n7\n8\n") && e.line_count == 6);
    // A text with more lines than half the index keeps its newest ones.
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("1\n2\n3\n4\n5\n6\n"));
    CHECK(editor_text(&e) == STR("3\n4\n5\n6\n"));
    CHECK(editor_set_text(&e, STR("one\ntwo\n3\n4\n5\n")));
    editor_set_caret(&e, 4, 4);
    editor_append(&e, STR("6\n7\n8\n"));
    // The caret moved with its text ("two" was dropped too: it is at the start).
    CHECK(e.caret_count == 1 && e.carets[0].head == 0);
    // Byte capacity (64): long lines push older ones out, whole lines only.
    for (u32 i = 0; i < 4; ++i) editor_append(&e, STR("abcdefghijklmnopqrs\n"));
    text = editor_text(&e);
    CHECK(text.len <= 64 && str_ends_with_nocase(text, STR("abcdefghijklmnopqrs\nabcdefghijklmnopqrs\n")));
    CHECK(text.data[0] == 'a');
    // More than half the buffer at once: its newest whole lines are kept...
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("aaaaaaaaaa\nbbbbbbbbbb\ncccccccccc\ndddddddddd\n"));
    CHECK(editor_text(&e) == STR("cccccccccc\ndddddddddd\n"));
    // ... or the end of a line longer than that.
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("0123456789012345678901234567890123456789\n"));
    CHECK(editor_text(&e) == STR("901234567890123456789012345678\n") || editor_text(&e).len == 32);
    CHECK(str_ends_with_nocase(editor_text(&e), STR("6789\n")));
    CHECK(!e.overflowed && !editor_dirty(&e));
}

static void test_editor_undo_limits(void) {
    u8* block = (u8*)malloc(MB(1));
    Arena arena;
    arena_init(&arena, block, MB(1), "editor");
    EditorBuffer e;
    // A small log: 4 records, 16 bytes.
    CHECK(editor_init(&e, &arena, 4096, 256, 4, 16));
    CHECK(editor_set_text(&e, STR("")));
    for (u32 i = 0; i < 6; ++i) {
        editor_close_group(&e);
        CHECK(editor_insert(&e, STR("ab")));
    }
    CHECK(editor_is(&e, "abababababab") && e.undo_count == 4);
    // The oldest edits were forgotten; the saved state can no longer be reached.
    u32 undone = 0;
    while (editor_undo(&e)) ++undone;
    CHECK(undone == 4 && editor_is(&e, "abab") && editor_dirty(&e));
    // An edit larger than the whole log is made but cannot be undone.
    CHECK(editor_insert(&e, STR("0123456789abcdefghij")) && e.undo_count == 0 && !editor_undo(&e));
    // Redo is forgotten by a new edit.
    CHECK(editor_set_text(&e, STR("x")));
    editor_set_caret(&e, 1, 1);
    CHECK(editor_insert(&e, STR("y")) && editor_undo(&e) && editor_insert(&e, STR("z")) && !editor_redo(&e));
    CHECK(editor_is(&e, "xz"));
    // Saving, undoing past it and editing: dirty until saved again.
    editor_mark_saved(&e);
    CHECK(editor_undo(&e) && editor_dirty(&e));
    CHECK(editor_insert(&e, STR("w")) && editor_dirty(&e) && !editor_redo(&e));
    editor_mark_saved(&e);
    CHECK(!editor_dirty(&e));
    free(block);
}

static void test_syntax_utf8(void) {
    const char text[] = "// caf\xC3\xA9\nint x = \"\xE2\x82\xAC\";";
    u32 length = (u32)sizeof(text) - 1;
    wchar_t wide[64];
    u8 wide_kinds[64];
    u8 kinds[64];
    memset(kinds, 0xFF, sizeof(kinds));
    syntax_classify_utf8(text, length, SYNTAX_LANG_C, wide, wide_kinds, kinds);
    // The comment covers both bytes of the e-acute; the string all three of the euro sign.
    for (u32 i = 0; i < 8; ++i) CHECK(kinds[i] == SYNTAX_COMMENT);
    CHECK(kinds[9] == SYNTAX_TYPE && kinds[10] == SYNTAX_TYPE && kinds[11] == SYNTAX_TYPE);   // a built-in type
    for (u32 i = 17; i < 22; ++i) CHECK(kinds[i] == SYNTAX_STRING);
    CHECK(kinds[length - 1] == SYNTAX_TEXT && kinds[length] == 0xFF);
    syntax_classify_utf8(text, 0, SYNTAX_LANG_C, wide, wide_kinds, kinds);
}

static u8 kind_of(const char* text, const u8* kinds, const char* word) {
    const char* at = strstr(text, word);
    return at ? kinds[at - text] : 0xFF;
}

static void test_symbol_colors(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    if (s.ok) {
        // Names are entered by the index threads as they publish symbols:
        // they are all there as soon as indexing is.
        u32 names = atomic_load_u32(&s.index.names_version);
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        CHECK(atomic_load_u32(&s.index.names_version) != names);
        const char text[] = "Widget w; w.update(1); WidgetManager* m; int Widgets; // Widget";
        u32 length = (u32)sizeof(text) - 1;
        wchar_t wide[128];
        u8 wide_kinds[128];
        u8 kinds[128];
        syntax_classify_utf8(text, length, SYNTAX_LANG_C, wide, wide_kinds, kinds);
        symbol_colors_apply(&s.index, text, length, kinds, 0);
        CHECK(kinds[0] == SYNTAX_TYPE && kinds[5] == SYNTAX_TYPE && kinds[7] == SYNTAX_TEXT);
        CHECK(kinds[12] == SYNTAX_FUNCTION);                        // update
        CHECK(kinds[23] == SYNTAX_TYPE && kinds[35] == SYNTAX_TYPE);  // WidgetManager
        CHECK(kinds[45] == SYNTAX_TEXT);                            // Widgets is not Widget
        CHECK(kinds[length - 1] == SYNTAX_COMMENT);                  // comments stay comments

        // A file changed since the cache was written is scanned again: the
        // names it still declares stay, new ones come and removed ones go.
        CHECK(write_test_file(fx.dir, "WidgetManager.h", "class WidgetHub {\n};\nclass WidgetManager {\n};\n"));
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        const char renamed[] = "WidgetHub h; WidgetManager m; Widget w; add_widget;";
        length = (u32)sizeof(renamed) - 1;
        syntax_classify_utf8(renamed, length, SYNTAX_LANG_C, wide, wide_kinds, kinds);
        symbol_colors_apply(&s.index, renamed, length, kinds, 0);
        CHECK(kind_of(renamed, kinds, "WidgetHub") == SYNTAX_TYPE);
        CHECK(kind_of(renamed, kinds, "WidgetManager") == SYNTAX_TYPE);
        CHECK(kind_of(renamed, kinds, "Widget w") == SYNTAX_TYPE);
        CHECK(kind_of(renamed, kinds, "add_widget") == SYNTAX_TEXT);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

// However many names a solution declares, each is colored; a name declared
// both as a type and a function (a constructor) is a type, and enumerators
// have a color of their own.
static void test_symbol_colors_large_solution(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    const u32 types = 80000; // more than a 65536-slot table holds
    u64 cap = (u64)types * 24 + 256;
    char* source = (char*)malloc(cap);
    CHECK(source != 0);
    if (!source) return;
    u64 used = (u64)snprintf(source, cap, "Gadget::Gadget() {}\nstruct Gadget {};\nenum Mode { MODE_FAST, MODE_SLOW };\n");
    for (u32 i = 0; i < types; ++i) used += (u64)snprintf(source + used, cap - used, "struct Type%05u {};\n", i);
    CHECK(write_test_file(fx.dir, "Many.h", source));
    free(source);
    CHECK(write_test_file(fx.dir, "Game.vcxproj", "<Project><ItemGroup><ClInclude Include=\"Many.h\" /></ItemGroup></Project>"));
    SearchConfig config = test_search_config();
    config.threads = 1;
    config.max_symbols = 128 * 1024;
    config.max_references = 512 * 1024;
    config.name_chars = MB(2);
    config.worker_memory = MB(32);
    SearchSession s;
    search_session_open_with(&s, &fx, config);
    if (s.ok) {
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        CHECK(!s.index.truncated);
        const char text[] = "Type00000 a; Type79999 b; Gadget g; Mode m = MODE_SLOW; Type80000 c;";
        u32 length = (u32)sizeof(text) - 1;
        wchar_t wide[128];
        u8 wide_kinds[128];
        u8 kinds[128];
        syntax_classify_utf8(text, length, SYNTAX_LANG_C, wide, wide_kinds, kinds);
        symbol_colors_apply(&s.index, text, length, kinds, 0);
        u32 colored = 0;
        for (u32 i = 0; i < types; ++i) {
            char name[16];
            u32 n = (u32)snprintf(name, sizeof(name), "Type%05u", i);
            u8 name_kinds[16];
            memset(name_kinds, SYNTAX_TEXT, n);
            symbol_colors_apply(&s.index, name, n, name_kinds, 0);
            if (name_kinds[0] == SYNTAX_TYPE) ++colored;
        }
        CHECK(colored == types);
        CHECK(kind_of(text, kinds, "Type00000") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "Type79999") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "Gadget") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "Mode") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "MODE_SLOW") == SYNTAX_ENUMERATOR);
        CHECK(kind_of(text, kinds, "Type80000") == SYNTAX_TEXT); // not declared
        CHECK(kind_of(text, kinds, " a;") == SYNTAX_TEXT);

        // Loaded from the cache, the names are all there again.
        search_index_begin(&s.index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(&s.index);
        CHECK(s.index.cache_loaded);
        syntax_classify_utf8(text, length, SYNTAX_LANG_C, wide, wide_kinds, kinds);
        symbol_colors_apply(&s.index, text, length, kinds, 0);
        CHECK(kind_of(text, kinds, "Type79999") == SYNTAX_TYPE && kind_of(text, kinds, "Gadget") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "MODE_SLOW") == SYNTAX_ENUMERATOR);
    }
    search_session_close(&s);
    remove_test_file(fx.dir, "Many.h");
    search_fixture_destroy(&fx);
}

// ---------------------------------------------------------------------------
// Completion

static b32 decl_named(const CompletionContext* c, const char* text, const char* name, u32 kind, const char* type) {
    for (u32 i = 0; i < c->decl_count; ++i) {
        const CompletionDecl* d = &c->decls[i];
        if (str_make(text + d->name_start, d->name_len) != str_cstr(name) || d->kind != kind) continue;
        if (type && str_make(text + d->type_start, d->type_len) != str_cstr(type)) continue;
        return 1;
    }
    return 0;
}

// The caret is where `|` is in `marked`, which is copied without it.
static u32 caret_text(const char* marked, char* out, u32 capacity) {
    const char* bar = strchr(marked, '|');
    u32 len = (u32)strlen(marked);
    if (!bar || len >= capacity) return 0;
    u32 caret = (u32)(bar - marked);
    memcpy(out, marked, caret);
    memcpy(out + caret, bar + 1, len - caret - 1);
    out[len - 1] = 0;
    return caret;
}

static CompletionContext g_context;

static const CompletionContext* analyze(const char* marked, SourceLanguage language, char* text, u32 capacity) {
    u32 caret = caret_text(marked, text, capacity);
    completion_analyze(str_cstr(text), caret, language, &g_context);
    return &g_context;
}

static b32 chain_is(const CompletionChain* chain, const char* text, const char* names) {
    char joined[256];
    u32 n = 0;
    for (u32 i = 0; i < chain->count && n + chain->len[i] + 4 < sizeof(joined); ++i) {
        if (i) joined[n++] = ' ';
        memcpy(joined + n, text + chain->start[i], chain->len[i]);
        n += chain->len[i];
        if (chain->flags[i] & COMPLETION_CHAIN_CALL) joined[n++] = '(';
        if (chain->flags[i] & COMPLETION_CHAIN_INDEX) joined[n++] = '[';
    }
    joined[n] = 0;
    return strcmp(joined, names) == 0;
}

static void test_completion_match(void) {
    // Exact and prefix matches, case-sensitive first, then word starts,
    // initials and substrings; scattered letters do not match.
    CHECK(completion_match("wid", "wid", 3, "wid", 3) > completion_match("wid", "wid", 3, "width", 5));
    CHECK(completion_match("wid", "wid", 3, "width", 5) > completion_match("wid", "wid", 3, "Widget", 6));
    CHECK(completion_match("wid", "wid", 3, "Widget", 6) > completion_match("wid", "wid", 3, "g_widget_count", 14));
    CHECK(completion_match("aad", "aad", 3, "app_active_document", 19) > 0);
    CHECK(completion_match("aad", "aad", 3, "app_active_document", 19) <
          completion_match("aad", "aad", 3, "g_widget_count", 14) || completion_match("aad", "aad", 3, "g_widget_count", 14) < 0);
    CHECK(completion_match("wt", "wt", 2, "widget", 6) < 0);           // not a substring or initials
    CHECK(completion_match("dge", "dge", 3, "widget", 6) > 0);         // a substring
    CHECK(completion_match("", "", 0, "anything", 8) > 0);             // nothing typed matches all
    CHECK(completion_match("toolong", "toolong", 7, "tool", 4) < 0);
}

static void test_completion_analyze(void) {
    static char text[4096];
    // An out-of-line member function: its class, parameters and the locals
    // declared before the caret in open blocks; closed blocks are gone.
    const CompletionContext* c = analyze(
        "struct Widget { int width; void update(float dt); };\n"
        "void Widget::update(float dt) {\n"
        "    int local_count = 0, *more = 0;\n"
        "    const Widget* other = 0;\n"
        "    { int gone = 1; }\n"
        "    for (int i = 0; i < 4; ++i) {\n"
        "        if (Widget* found = find(i)) {\n"
        "            lo|\n",
        SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->in_code && c->in_function && c->access == COMPLETION_ACCESS_NONE);
    CHECK(str_make(text + c->class_start, c->class_len) == STR("Widget"));
    CHECK(str_make(text + c->function_start, c->function_len) == STR("update"));
    CHECK(str_make(text + c->word_start, c->caret - c->word_start) == STR("lo"));
    CHECK(decl_named(c, text, "dt", COMPLETION_KIND_PARAMETER, "float"));
    CHECK(decl_named(c, text, "local_count", COMPLETION_KIND_LOCAL, "int"));
    CHECK(decl_named(c, text, "more", COMPLETION_KIND_LOCAL, "int"));
    CHECK(decl_named(c, text, "other", COMPLETION_KIND_LOCAL, "Widget"));
    CHECK(decl_named(c, text, "i", COMPLETION_KIND_PARAMETER, "int"));
    CHECK(decl_named(c, text, "found", COMPLETION_KIND_PARAMETER, "Widget"));
    CHECK(!decl_named(c, text, "gone", COMPLETION_KIND_LOCAL, 0));
    CHECK(!decl_named(c, text, "width", SYMBOL_VARIABLE, 0));     // the class body is closed
    CHECK(!decl_named(c, text, "lo", COMPLETION_KIND_LOCAL, 0));  // being typed

    // Inline in a class body: the class, its bases and the members so far.
    c = analyze("class Button : public Widget, private Clickable {\n"
                "    int clicks;\n"
                "    std::vector<Item*> items;\n"
                "    void press(int times) { cl| }\n"
                "};\n",
                SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(str_make(text + c->class_start, c->class_len) == STR("Button") && c->base_count == 2);
    CHECK(str_make(text + c->base_start[0], c->base_len[0]) == STR("Widget"));
    CHECK(str_make(text + c->base_start[1], c->base_len[1]) == STR("Clickable"));
    CHECK(decl_named(c, text, "clicks", SYMBOL_VARIABLE, "int"));
    CHECK(decl_named(c, text, "items", SYMBOL_VARIABLE, "vector"));
    CHECK(decl_named(c, text, "times", COMPLETION_KIND_PARAMETER, "int"));
    for (u32 i = 0; i < c->decl_count; ++i) {
        if (str_make(text + c->decls[i].name_start, c->decls[i].name_len) == STR("items")) {
            CHECK(str_make(text + c->decls[i].arg_start, c->decls[i].arg_len) == STR("Item"));
        }
    }

    // Member access: the expression before '.', '->' or '::'.
    c = analyze("void f() { a.b()->c[2].|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->access == COMPLETION_ACCESS_MEMBER && chain_is(&c->access_chain, text, "a b( c["));
    c = analyze("void f() { this->wi|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->access == COMPLETION_ACCESS_MEMBER && chain_is(&c->access_chain, text, "this") &&
          c->access_chain.arrow[0]);
    c = analyze("void f() { ns::Type::|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->access == COMPLETION_ACCESS_SCOPE && chain_is(&c->access_chain, text, "ns Type"));
    c = analyze("void f() { x = ::glob|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->access == COMPLETION_ACCESS_NONE);
    c = analyze("void f() { float v = 1.|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->access == COMPLETION_ACCESS_NONE);                // a number, not a member access
    c = analyze("void f() { auto p = new Foo(1); p->|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(decl_named(c, text, "p", COMPLETION_KIND_LOCAL, 0) && c->access == COMPLETION_ACCESS_MEMBER);

    // Comments, strings and directives.
    c = analyze("void f() { // wid|\n}", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(!c->in_code);
    c = analyze("void f() { /* wid|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(!c->in_code);
    c = analyze("void f() { s = \"wid|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(!c->in_code);
    c = analyze("void f() { s = R\"x(a \" wid|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(!c->in_code);
    c = analyze("void f() { s = \"a\"; wid|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->in_code);
    c = analyze("#inc|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->directive_name && !c->in_code && c->word_start == 1);
    c = analyze("#include \"wid|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(!c->in_code && !c->directive_name);
    c = analyze("#if defined(WID|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->in_code && c->in_directive);
    c = analyze("#define A(x) \\\n  (x + 1)\nint b|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->in_code && !c->in_directive);

    // The call around the caret, for parameter info.
    c = analyze("void f() { g(1, h(2), obj.method(x, (y + 1), |", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(str_make(text + c->call_name_start, c->call_name_len) == STR("method") && c->call_argument == 2);
    CHECK(chain_is(&c->call_chain, text, "obj method"));
    c = analyze("void f() { if (ready(a|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(str_make(text + c->call_name_start, c->call_name_len) == STR("ready") && c->call_argument == 0);
    c = analyze("void f() { if (a|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(c->call_name_len == 0);

    // A lambda's parameters and a for statement without braces.
    c = analyze("void f() { each(items, [&](Item& it) { it.|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(decl_named(c, text, "it", COMPLETION_KIND_PARAMETER, "Item") && chain_is(&c->access_chain, text, "it"));
    c = analyze("void f() { for (Item* it : items) it->|", SOURCE_C_FAMILY, text, sizeof(text));
    CHECK(decl_named(c, text, "it", COMPLETION_KIND_PARAMETER, "Item"));

    // C#: classes, properties, methods, var and foreach.
    c = analyze("namespace Tools {\n"
                "public class Runner : Base {\n"
                "    public int Speed { get; set; }\n"
                "    private List<Job> jobs = new();\n"
                "    public void Run(int times) {\n"
                "        var job = new Job();\n"
                "        foreach (var j in jobs) {\n"
                "            j.|\n",
                SOURCE_CSHARP, text, sizeof(text));
    CHECK(str_make(text + c->class_start, c->class_len) == STR("Runner") && c->in_function);
    CHECK(decl_named(c, text, "Speed", SYMBOL_PROPERTY, "int"));
    CHECK(decl_named(c, text, "jobs", SYMBOL_VARIABLE, "List"));
    CHECK(decl_named(c, text, "times", COMPLETION_KIND_PARAMETER, "int"));
    CHECK(decl_named(c, text, "job", COMPLETION_KIND_LOCAL, 0));
    CHECK(decl_named(c, text, "j", COMPLETION_KIND_PARAMETER, 0));
    CHECK(c->access == COMPLETION_ACCESS_MEMBER && chain_is(&c->access_chain, text, "j"));

    // Garbage never crashes and stays in bounds.
    static const char* const garbage[] = {
        "}}}}{{{(((;;;", "struct { { ( [ < > ] ) } } ::: -> . .", "#", "\"", "'", "R\"(", "/*", "a::", "->",
        "for (;;) { if ( } else { ) }", "template <class T> struct X<T>::Y : Z<int, (1 > 2)> {",
    };
    for (u32 i = 0; i < ARRAY_COUNT(garbage); ++i) {
        u32 len = (u32)strlen(garbage[i]);
        for (u32 caret = 0; caret <= len; ++caret) {
            completion_analyze(str_cstr(garbage[i]), caret, SOURCE_C_FAMILY, &g_context);
            CHECK(g_context.word_start <= caret && g_context.decl_count <= COMPLETION_MAX_DECLS);
            completion_analyze(str_cstr(garbage[i]), caret, SOURCE_CSHARP, &g_context);
        }
    }
    // Deep nesting and many declarations are bounded.
    static char deep[64 * 1024];
    u32 n = 0;
    for (u32 i = 0; i < 200; ++i) n += (u32)snprintf(deep + n, sizeof(deep) - n, "void f%u() { ", i);
    for (u32 i = 0; i < 2000; ++i) n += (u32)snprintf(deep + n, sizeof(deep) - n, "int v%u; ", i);
    completion_analyze(str_make(deep, n), n, SOURCE_C_FAMILY, &g_context);
    CHECK(g_context.in_code && g_context.decl_count == COMPLETION_MAX_DECLS && g_context.decls_truncated);
}

static const char* const k_completion_files[] = { "Game.vcxproj", "Game.slnx", "Shapes.h", "Shapes.cpp", "Tools.cs",
                                                   "ChainA.h", "ChainB.h", "ChainR.h", "WinApi.h" };

static const char g_shapes_h[] =
    "#pragma once\n"
    "#define SHAPE_MAX 16\n"
    "namespace geo {\n"
    "enum Color { COLOR_RED, COLOR_GREEN };\n"
    "struct Point { float x; float y; float length() const; };\n"
    "class Shape {\n"
    "public:\n"
    "    virtual float area() const;\n"
    "    Point origin;\n"
    "    Color color;\n"
    "    int shape_id;\n"
    "};\n"
    "class Circle : public Shape {\n"
    "public:\n"
    "    Circle(float r);\n"
    "    float radius;\n"
    "    float area() const override;\n"
    "    Point* center_point();\n"
    "    void resize(float factor, bool keep_center);\n"
    "    void resize(float factor);\n"
    "};\n"
    "typedef Circle Round;\n"
    "}\n"
    "extern geo::Circle g_circle;\n"
    "float compute_total(int count, float scale);\n";

static const char g_shapes_cpp[] =
    "#include \"Shapes.h\"\n"
    "geo::Circle g_circle(1.0f);\n"
    "float compute_total(int count, float scale) { return count * scale; }\n"
    "float geo::Circle::area() const { return radius * radius; }\n";

// Functions named through macros, as the Windows SDK names its A and W
// versions.
static const char g_winapi_h[] =
    "#pragma once\n"
    "WINBASEAPI HANDLE WINAPI OpenThingA(_In_ LPCSTR lpName, _In_ DWORD dwFlags);\n"
    "WINBASEAPI HANDLE WINAPI OpenThingW(_In_ LPCWSTR lpName, _In_ DWORD dwFlags);\n"
    "#ifdef UNICODE\n"
    "#define OpenThing  OpenThingW\n"
    "#else\n"
    "#define OpenThing  OpenThingA\n"
    "#endif // !UNICODE\n"
    "#define OPEN_THING_ALIAS OpenThing // an alias of an alias\n"
    "#define MakeWidgetW(cls, name) MakeWidgetExW(0, cls, name)\n"
    "#define MakeWidget MakeWidgetW\n"
    "#define ALIAS_LOOP_A ALIAS_LOOP_B\n"
    "#define ALIAS_LOOP_B ALIAS_LOOP_A\n"
    "#define ALIAS_SELF ALIAS_SELF\n"
    "#define NOT_AN_ALIAS OpenThingW + 1\n"
    "#define ALIAS_TO_VALUE SHAPE_MAX\n";

struct CompletionFixture {
    SearchFixture fx;
    SearchSession s;
    u8* block;              // the file cache's memory
    Arena arena;
    CompletionFiles files;  // files as they are on disk, as the IDE reads them
};

static b32 completion_fixture_create(CompletionFixture* f) {
    SearchFixture* fx = &f->fx;
    snprintf(fx->dir, sizeof(fx->dir), "jooballin_completion_test_%llu", (unsigned long long)platform_ticks());
    if (!test_make_directory(fx->dir)) return 0;
    snprintf(fx->sln, sizeof(fx->sln), "%s/Game.slnx", fx->dir);
    snprintf(fx->cache, sizeof(fx->cache), "%s/.jooballin/Game.slnx.index", fx->dir);
    b32 ok = write_test_file(fx->dir, "Game.slnx", "<Solution><Project Path=\"Game.vcxproj\" /></Solution>");
    ok &= write_test_file(fx->dir, "Game.vcxproj",
                          "<Project><ItemGroup><ClInclude Include=\"Shapes.h\" /><ClCompile Include=\"Shapes.cpp\" />"
                          "<None Include=\"Tools.cs\" /><ClInclude Include=\"ChainA.h\" />"
                          "<ClInclude Include=\"ChainB.h\" /><ClInclude Include=\"ChainR.h\" />"
                          "<ClInclude Include=\"WinApi.h\" /></ItemGroup></Project>");
    // A member chain whose types are declared across three files.
    ok &= write_test_file(fx->dir, "ChainA.h", "auto g_obj = Handle::make().self;\n");
    ok &= write_test_file(fx->dir, "ChainB.h", "using Handle = Mid;\ntypedef Real Mid;\n");
    ok &= write_test_file(fx->dir, "ChainR.h", "struct Real { static Real* make(); Real* self; int zzzz; };\n");
    ok &= write_test_file(fx->dir, "Shapes.h", g_shapes_h);
    ok &= write_test_file(fx->dir, "WinApi.h", g_winapi_h);
    ok &= write_test_file(fx->dir, "Shapes.cpp", g_shapes_cpp);
    ok &= write_test_file(fx->dir, "Tools.cs",
                          "namespace Tools {\n"
                          "public class Job { public int Id { get; set; } public void Start(int delay) {} }\n"
                          "public class Runner { public Job Current; public static Runner Make() { return null; } }\n"
                          "}\n");
    if (!ok) return 0;
    u64 size = completion_files_memory_required();
    f->block = (u8*)malloc(size);
    if (!f->block) return 0;
    arena_init(&f->arena, f->block, size, "completion files");
    if (!completion_files_init(&f->files, &f->arena)) return 0;
    search_session_open(&f->s, fx);
    if (!f->s.ok) return 0;
    search_index_begin(&f->s.index, &f->s.tree, &f->s.sol, str_cstr(fx->cache));
    search_index_wait(&f->s.index);
    return 1;
}

static void completion_fixture_destroy(CompletionFixture* f) {
    search_session_close(&f->s);
    free(f->block);
    for (u32 i = 0; i < ARRAY_COUNT(k_completion_files); ++i) remove_test_file(f->fx.dir, k_completion_files[i]);
    remove(f->fx.cache);
    char path[512];
    snprintf(path, sizeof(path), "%s/.jooballin", f->fx.dir);
    test_remove_directory(path);
    test_remove_directory(f->fx.dir);
}

static u32 completion_file(CompletionFixture* f, const char* name) {
    for (u32 i = 0; i < f->s.index.file_count; ++i) {
        if (search_file_name(&f->s.index, i) == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static CompletionSession g_completion;
static char g_completion_text[8192];

// Completes at `|` in `marked` (a document of the fixture's file `file`).
static CompletionSession* complete(CompletionFixture* f, const char* file, const char* marked,
                                   SourceLanguage language = SOURCE_C_FAMILY) {
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.text = g_completion_text;
    src.length = (u32)strlen(g_completion_text);
    src.language = language;
    src.file = file ? completion_file(f, file) : INVALID_INDEX;
    src.files = &f->files;
    completion_begin(&g_completion, &f->s.index, &src);
    while (!completion_step(&g_completion, 1 << 20)) {}
    return &g_completion;
}

static u32 item_rank(CompletionSession* s, const char* name) {
    for (u32 i = 0; i < s->count; ++i) {
        if (str_make(completion_item(s, i)->name, completion_item(s, i)->name_len) == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static b32 has_item(CompletionSession* s, const char* name) {
    return item_rank(s, name) != INVALID_INDEX;
}

static String first_item(CompletionSession* s) {
    const CompletionItem* it = completion_item(s, 0);
    return it ? str_make(it->name, it->name_len) : str_make("", 0);
}

static void test_completion_ranks_members_and_locals(void) {
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        // In a member function the class's members (and then its bases')
        // come before keywords and every other symbol.
        CompletionSession* s = complete(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    r|");
        CHECK(first_item(s) == STR("radius"));
        CHECK(item_rank(s, "resize") < item_rank(s, "return") && item_rank(s, "return") != INVALID_INDEX);
        s = complete(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    c|");
        CHECK(first_item(s) == STR("center_point"));           // its own member
        CHECK(item_rank(s, "color") == 1);                      // then the base's
        CHECK(item_rank(s, "compute_total") > item_rank(s, "color"));
        CHECK(has_item(s, "COLOR_RED") && has_item(s, "Circle"));
        CHECK(!has_item(s, "Circle") || item_rank(s, "Circle") > 1);
        // Parameters and locals come first of all.
        s = complete(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    int count_local = 0;\n    c|");
        CHECK(first_item(s) == STR("count_local"));
        s = complete(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    f|");
        CHECK(first_item(s) == STR("factor"));
        // Outside the class, other classes' members are not offered.
        s = complete(&f, "Shapes.cpp", "void free_function() {\n    ra|");
        CHECK(!has_item(s, "radius"));
        s = complete(&f, "Shapes.cpp", "void free_function() {\n    comp|");
        CHECK(first_item(s) == STR("compute_total"));
        // Word-start and initials matches.
        s = complete(&f, "Shapes.cpp", "void free_function() {\n    ct|");
        CHECK(has_item(s, "compute_total"));
        // Nothing to complete in comments.
        s = complete(&f, "Shapes.cpp", "void free_function() {\n    // ra|");
        CHECK(!s->active && s->count == 0);
        // Directives and macros.
        s = complete(&f, "Shapes.cpp", "#inc|");
        CHECK(first_item(s) == STR("include"));
        s = complete(&f, "Shapes.cpp", "#if SH|");
        CHECK(first_item(s) == STR("SHAPE_MAX"));
        // Other words of the document's code complete too (not those of comments).
        s = complete(&f, "Shapes.cpp", "void g() { call(zebra_crossing); }\n// zebu\nvoid f() { zeb|");
        CHECK(first_item(s) == STR("zebra_crossing") && !has_item(s, "zebu"));
        // Without a solution: the document's own declarations and keywords.
        CompletionSource src = g_completion.source;
        u32 caret = caret_text("struct Local { int member_a; };\nvoid f(int param_b) { int local_c; |", g_completion_text,
                               sizeof(g_completion_text));
        src.text = g_completion_text;
        src.length = (u32)strlen(g_completion_text);
        src.caret = caret;
        src.file = INVALID_INDEX;
        completion_begin(&g_completion, 0, &src);
        CHECK(completion_step(&g_completion, 1) && first_item(&g_completion) == STR("local_c"));
        CHECK(item_rank(&g_completion, "param_b") == 1 && has_item(&g_completion, "while"));
    }
    completion_fixture_destroy(&f);
}

static void test_completion_member_lists(void) {
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        // A local's members, and its bases' members; not its constructor.
        CompletionSession* s = complete(&f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.|");
        CHECK(s->resolved && has_item(s, "radius") && has_item(s, "center_point") && has_item(s, "resize"));
        CHECK(has_item(s, "shape_id") && has_item(s, "origin") && has_item(s, "area"));
        CHECK(!has_item(s, "Circle") && !has_item(s, "compute_total") && !has_item(s, "x") && !has_item(s, "return"));
        CHECK(first_item(s) == STR("area"));                     // alphabetical without a prefix
        s = complete(&f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.sh|");
        CHECK(first_item(s) == STR("shape_id") && s->count == 1);
        // Through return types, member types and pointers.
        s = complete(&f, "Shapes.cpp", "void f() {\n    geo::Circle* c = 0;\n    c->center_point()->|");
        CHECK(has_item(s, "x") && has_item(s, "y") && has_item(s, "length") && !has_item(s, "radius"));
        s = complete(&f, "Shapes.cpp", "void f(geo::Circle& c) {\n    c.origin.|");
        CHECK(has_item(s, "x") && has_item(s, "length"));
        s = complete(&f, "Shapes.cpp", "void f(geo::Circle& c) {\n    auto p = c.center_point();\n    p->|");
        CHECK(has_item(s, "x"));
        s = complete(&f, "Shapes.cpp", "void f() {\n    auto* c = new geo::Circle(1);\n    c->|");
        CHECK(has_item(s, "radius"));
        // A global declared in another file; an alias.
        s = complete(&f, "Shapes.cpp", "void f() {\n    g_circle.ra|");
        CHECK(first_item(s) == STR("radius"));
        s = complete(&f, "Shapes.cpp", "void f(geo::Round& r) {\n    r.|");
        CHECK(has_item(s, "radius"));
        // Through an initializer in one file, an alias in another and the type in a third.
        s = complete(&f, 0, "void f() {\n    g_obj.|");
        CHECK(s->resolved && has_item(s, "zzzz") && has_item(s, "self"));
        // this-> in a member function.
        s = complete(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    this->|");
        CHECK(has_item(s, "radius") && has_item(s, "shape_id") && !has_item(s, "factor"));
        // Scopes: namespaces, enums and static access.
        s = complete(&f, "Shapes.cpp", "void f() {\n    geo::|");
        CHECK(has_item(s, "Circle") && has_item(s, "Point") && has_item(s, "Color") && !has_item(s, "radius"));
        s = complete(&f, "Shapes.cpp", "void f() {\n    geo::Color::|");
        CHECK(has_item(s, "COLOR_RED") && has_item(s, "COLOR_GREEN") && s->count == 2);
        // An unknown type lists nothing it cannot know.
        s = complete(&f, "Shapes.cpp", "void f(Unknown u) {\n    u.|");
        CHECK(!s->resolved);
        // C#.
        s = complete(&f, "Tools.cs", "class T { void M() { var r = Runner.Make(); r.Current.|", SOURCE_CSHARP);
        CHECK(has_item(s, "Id") && has_item(s, "Start") && !has_item(s, "Current"));
        s = complete(&f, "Tools.cs", "class T { void M() { Runner.|", SOURCE_CSHARP);
        CHECK(has_item(s, "Make") && has_item(s, "Current"));

        // Declarations of items: a member's line, a local's statement.
        s = complete(&f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.res|");
        const CompletionItem* it = completion_item(s, 0);
        char decl[256];
        CHECK(it && completion_declaration(s, it, &s->source, decl, sizeof(decl)) &&
              (strcmp(decl, "void resize(float factor, bool keep_center)") == 0 ||
               strcmp(decl, "void resize(float factor)") == 0));
        s = complete(&f, "Shapes.cpp", "void f() {\n    const geo::Point*  /* where */ spot = 0;\n    sp|");
        it = completion_item(s, 0);
        CHECK(it && completion_declaration(s, it, &s->source, decl, sizeof(decl)) &&
              strcmp(decl, "const geo::Point* spot") == 0);

        // A small budget finds the same items as a large one.
        CompletionSource src = s->source;
        u32 caret = caret_text("void geo::Circle::resize(float factor) {\n    c|", g_completion_text,
                               sizeof(g_completion_text));
        src.text = g_completion_text;
        src.length = (u32)strlen(g_completion_text);
        src.caret = caret;
        completion_begin(&g_completion, &f.s.index, &src);
        u32 steps = 0;
        while (!completion_step(&g_completion, 1)) ++steps;
        CHECK(steps > 10 && first_item(&g_completion) == STR("center_point") &&
              item_rank(&g_completion, "color") == 1);
    }
    completion_fixture_destroy(&f);
}

// Without an index (or before a file is saved and indexed again), the class
// bodies the document itself declares still give members, bases and types.
static void test_completion_document_classes(void) {
    static const char classes[] =
        "struct Base { int base_count; };\n"
        "struct Thing : Base {\n"
        "    Thing();\n"
        "    int field_a;\n"
        "    float field_b;\n"
        "    Base* parent();\n"
        "    void run();\n"
        "};\n"
        "struct Holder { Thing inner; };\n";
    static char marked[4096];
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.language = SOURCE_C_FAMILY;
    src.file = INVALID_INDEX;
    src.text = g_completion_text;
    CompletionSession* s = &g_completion;
#define COMPLETE_DOC(body)                                                                      \
    snprintf(marked, sizeof(marked), "%s%s", classes, body);                                  \
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));             \
    src.length = (u32)strlen(g_completion_text);                                              \
    completion_begin(s, 0, &src);                                                             \
    completion_step(s, 1)

    COMPLETE_DOC("void Thing::run() {\n    fi|");
    CHECK(first_item(s) == STR("field_a") && item_rank(s, "field_b") == 1);
    COMPLETE_DOC("void Thing::run() {\n    b|");
    CHECK(first_item(s) == STR("base_count"));                 // a base's member, before keywords
    COMPLETE_DOC("void Thing::run() {\n    this->|");
    CHECK(s->resolved && has_item(s, "field_a") && has_item(s, "run") && has_item(s, "base_count"));
    CHECK(!has_item(s, "Thing") && !has_item(s, "inner"));
    COMPLETE_DOC("void f() {\n    Thing t;\n    t.|");
    CHECK(s->resolved && s->count == 5 && first_item(s) == STR("base_count"));
    COMPLETE_DOC("void f(Holder& h) {\n    h.inner.parent()->|");
    CHECK(s->resolved && first_item(s) == STR("base_count") && s->count == 1);
    COMPLETE_DOC("void f() {\n    Thing t;\n    t.fie|");
    const CompletionItem* it = completion_item(s, 0);
    char decl[128];
    CHECK(it && completion_declaration(s, it, &s->source, decl, sizeof(decl)) && strcmp(decl, "int field_a") == 0);

    // Typing on in the word filters the same analysis again; leaving the
    // word analyzes anew.
    COMPLETE_DOC("void Thing::run() {\n    int fizz = 0;\n    fi|");
    u32 before = s->count;
    CHECK(first_item(s) == STR("fizz") && before >= 3);
    u32 caret = src.caret;
    memmove(g_completion_text + caret + 1, g_completion_text + caret, src.length - caret + 1);
    g_completion_text[caret] = 'e';
    src.length += 1;
    src.caret += 1;
    CHECK(completion_refine(s, 0, &src) && first_item(s) == STR("field_a") && s->count == 2);
    src.caret -= 2;                                             // back before the word: "f"
    CHECK(completion_refine(s, 0, &src) && s->prefix_len == 1 && first_item(s) == STR("fizz"));
    src.caret = 5;                                              // elsewhere entirely
    completion_refine(s, 0, &src);
    CHECK(s->context.caret == 5 && s->context.class_len == 0);
#undef COMPLETE_DOC
}

// Completion, its declarations and parameter info stay in bounds at every
// caret position of tricky sources.
static void test_completion_survives_every_caret(void) {
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        static const char* const sources[] = {
            g_shapes_h,
            g_shapes_cpp,
            "template <class T, int N = (1 > 2)> struct Box : Base<T>, Other { T items[N]; auto get() -> T&; };\n"
            "#define CALL(x, ...) f(x, __VA_ARGS__) \\\n  + 1\n"
            "void g() { auto l = [&](geo::Circle* c) { return c->center_point()->x; }; R\"d(raw \" ( ) )d\"; }\n"
            "int h(int a, ...) { for (auto& [k, v] : map) { k.f(v[a].g()->h, 'c', L\"s\"); } /* unterminated",
            "namespace A.B { [Attr] public sealed class C<T> : D where T : class { public T this[int i] => default;\n"
            "  public event Action E; public int P { get => _p; init { _p = value; } } void M() { var s = $@\"{P}\"; \n"
            "  foreach (var (x, y) in pairs) x.ToString(); } }",
        };
        static CompletionSignature sig;
        // Initializers with nothing after `new` or `*` (256 of them fill a parse buffer).
        static char stars[512];
        u32 n = (u32)snprintf(stars, sizeof(stars), "void f() { auto p = new; p.x; auto q = *; q.y; auto r = ");
        for (u32 k = 0; k < 256; ++k) stars[n++] = '*';
        snprintf(stars + n, sizeof(stars) - n, "; r.z; }");
        const char* all[ARRAY_COUNT(sources) + 1];
        for (u32 i = 0; i < ARRAY_COUNT(sources); ++i) all[i] = sources[i];
        all[ARRAY_COUNT(sources)] = stars;
        for (u32 i = 0; i < ARRAY_COUNT(all); ++i) {
            u32 len = (u32)strlen(all[i]);
            memcpy(g_completion_text, all[i], len + 1);
            CompletionSource src;
            memset(&src, 0, sizeof(src));
            src.text = g_completion_text;
            src.length = len;
            src.language = i == 3 ? SOURCE_CSHARP : SOURCE_C_FAMILY;
            src.file = i == 0 ? completion_file(&f, "Shapes.h") : i == 1 ? completion_file(&f, "Shapes.cpp") : INVALID_INDEX;
            CHECK(len < sizeof(g_completion_text));
            src.files = &f.files;
            for (u32 caret = 0; caret <= len; ++caret) {
                src.caret = caret;
                if (caret % 3 == 1) completion_refine(&g_completion, &f.s.index, &src);
                else completion_begin(&g_completion, &f.s.index, &src);
                completion_step(&g_completion, 64);
                const CompletionItem* it = completion_item(&g_completion, 0);
                char decl[COMPLETION_SIGNATURE_CAP];
                if (it) completion_declaration(&g_completion, it, &src, decl, sizeof(decl));
                CHECK(g_completion.count <= COMPLETION_MAX_ITEMS && g_completion.context.word_start <= caret);
                if (completion_signature(&f.s.index, &src, &g_context, &sig)) {
                    CHECK(sig.length < sizeof(sig.text) && sig.param_start <= sig.param_end && sig.param_end <= sig.length);
                    completion_signature_select(&f.s.index, &src, &sig, -1);
                }
            }
        }
        // A caret past the text's end completes at its end.
        CompletionSource src;
        memset(&src, 0, sizeof(src));
        memcpy(g_completion_text, "int abc; ab", 12);
        src.text = g_completion_text;
        src.length = 11;
        src.caret = 1u << 30;
        src.language = SOURCE_C_FAMILY;
        src.file = INVALID_INDEX;
        CHECK(completion_begin(&g_completion, 0, &src) && g_completion.context.caret == 11 &&
              first_item(&g_completion) == STR("abc"));
    }
    completion_fixture_destroy(&f);
}

static u32 worker_post(CompletionWorker* w, CompletionFixture* f, const char* file, const char* marked, u32 flags,
                       u32 refine_base = 0) {
    CompletionRequest* r = completion_worker_request(w);
    char text[4096];
    r->caret = caret_text(marked, text, sizeof(text));
    r->length = (u32)strlen(text);
    memcpy(r->text, text, r->length);
    r->language = SOURCE_C_FAMILY;
    r->file = file ? completion_file(f, file) : INVALID_INDEX;
    r->flags = flags;
    r->refine_base = refine_base;
    return completion_worker_post(w);
}

static const CompletionResult* worker_result(CompletionWorker* w, const CompletionResult* last) {
    completion_worker_wait(w);
    const CompletionResult* r = completion_worker_take(w);
    return r ? r : last;
}

static String result_item(const CompletionResult* r, u32 i) {
    return r && i < r->count ? str_make(r->items[i].name, r->items[i].name_len) : str_make("", 0);
}

// Go To Definition answers announced (the worker's definition_notify), and
// whether each announced answer could already be taken then.
static volatile u32 g_definitions_notified;
static volatile u32 g_definitions_ready;
static CompletionWorker* g_notifying_worker;

static void count_definitions(void* user) {
    (void)user;
    // Called after publishing: the newest result is there to take.
    CompletionWorker* w = g_notifying_worker;
    if (w && (atomic_load_u32(&w->result_middle) & 4u)) atomic_add_u32(&g_definitions_ready, 1);
    atomic_add_u32(&g_definitions_notified, 1);
}

// Completion off the UI thread: requests are answered on the worker, the
// newest one wins, and replacing the index under it is safe.
static void test_completion_worker(void) {
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        static CompletionWorker worker;
        u64 size = completion_worker_memory_required(4096);
        u8* block = (u8*)malloc(size);
        Arena arena;
        arena_init(&arena, block, size, "worker");
        g_notifying_worker = &worker;
        CHECK(block && completion_worker_init(&worker, &arena, &f.s.index, 4096, 0, count_definitions, 0));
        CompletionWorker* w = &worker;
        const u32 list = COMPLETION_REQUEST_LIST | COMPLETION_REQUEST_INDEX;
        CHECK(completion_worker_take(w) == 0);                 // nothing yet
        const CompletionResult* r = 0;

        // A list, ranked like completion_begin's.
        u32 seq = worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    c|", list);
        r = worker_result(w, r);
        CHECK(r && r->list_seq == seq && r->active && !r->searching && result_item(r, 0) == STR("center_point") &&
              result_item(r, 1) == STR("color") && r->word_start + 1 == r->caret);
        CHECK(completion_worker_take(w) == 0);                 // nothing newer

        // Requests posted faster than answered: the newest wins.
        worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    r|", list);
        worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    ra|", list);
        seq = worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    rad|", list);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && r->count == 1 && result_item(r, 0) == STR("radius"));
        // Typing on in the word refines that analysis to the same answer.
        u32 base = worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    re|", list);
        r = worker_result(w, r);
        seq = worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    res|", list, base);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && result_item(r, 0) == STR("resize"));
        // A stale base (the analysis is of another request) analyzes again.
        seq = worker_post(w, &f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.sh|", list, base);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && r->resolved && r->count == 1 && result_item(r, 0) == STR("shape_id"));
        // Each item says what its context added, to rank it for a longer word.
        CHECK(r->items[0].score == completion_match("sh", "sh", 2, "shape_id", 8) + r->items[0].bonus);

        // Describing an item of the newest list.
        u32 described = completion_worker_describe(w, &r->items[0]);
        r = worker_result(w, r);
        CHECK(r->described == described && str_make(r->description, r->description_len) == STR("int shape_id"));

        // Go To Definition: answered on the worker, a list's place taken.
        // The answer is announced once, when it can be taken: the UI need
        // not poll for it. Lists are not announced.
        CHECK(g_definitions_notified == 0);
        seq = worker_post(w, &f, 0, "void f() {\n    geo::Circle c(1);\n    float a = c.ar|ea();\n}",
                          COMPLETION_REQUEST_DEFINITION | COMPLETION_REQUEST_INDEX);
        r = worker_result(w, r);
        CHECK(g_definitions_notified == 1 && g_definitions_ready == 1);
        CHECK(r->definition_seq == seq && r->list_seq == 0 && r->signature_seq == 0 &&
              r->definition.kind == COMPLETION_DEFINITION_FILE && r->definition.line == 4 &&
              search_file_name(&f.s.index, r->definition.file) == STR("Shapes.cpp"));
        // It carries the file's text, so the UI opens it without reading the disk.
        CHECK(r->definition.text && str_make(r->definition.text, r->definition.text_len) == str_cstr(g_shapes_cpp));
        // Without the index flag the index is not read: the document only.
        seq = worker_post(w, &f, 0, "void f() {\n    geo::Circle c(1);\n    float a = c.ar|ea();\n}",
                          COMPLETION_REQUEST_DEFINITION);
        r = worker_result(w, r);
        CHECK(r->definition_seq == seq && r->definition.kind == COMPLETION_DEFINITION_NONE);
        // The next request clears it.
        seq = worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    c|", list);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && r->definition_seq == 0 && g_definitions_notified == 2 && g_definitions_ready == 2);

        // Parameter info, and another overload on request.
        seq = worker_post(w, &f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.resize(2.0f, |",
                          COMPLETION_REQUEST_SIGNATURE | COMPLETION_REQUEST_INDEX);
        r = worker_result(w, r);
        CHECK(r->signature_seq == seq && r->list_seq == 0 && r->signature.overloads == 2 &&
              str_make(r->signature.text, r->signature.length) == STR("void resize(float factor, bool keep_center)"));
        completion_worker_overload(w, 1);
        r = worker_result(w, r);
        CHECK(r->signature_seq == seq && str_make(r->signature.text, r->signature.length) == STR("void resize(float factor)"));

        // Without the index flag the index is not read.
        seq = worker_post(w, &f, "Shapes.cpp", "void f() {\n    comp|", COMPLETION_REQUEST_LIST);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && result_item(r, 0) != STR("compute_total"));

        // Replacing the index while requests come: answers stay sound.
        for (u32 round = 0; round < 6; ++round) {
            worker_post(w, &f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    c|", list);
            search_index_begin(&f.s.index, &f.s.tree, &f.s.sol, str_cstr(f.fx.cache));
            worker_post(w, &f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.|", list);
            search_index_wait(&f.s.index);
        }
        seq = worker_post(w, &f, "Shapes.cpp", "void f() {\n    geo::Circle c(1);\n    c.|", list);
        r = worker_result(w, r);
        CHECK(r->list_seq == seq && r->resolved && r->count == 7);
        completion_worker_shutdown(w);
        free(block);
    }
    completion_fixture_destroy(&f);
}

// Use Explicit Type at the '|' of `marked` (C#): the type, "" when the
// caret is on a var whose type is not known, "-" when it is on no var.
static CompletionExplicitType g_explicit;
static const char* explicit_type(const char* marked, SearchIndex* index = 0, u32 file = INVALID_INDEX,
                                 CompletionFiles* files = 0, const DotnetNamespaces* namespaces = 0,
                                 const DotnetTypes* types = 0) {
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.language = SOURCE_CSHARP;
    src.namespaces = namespaces;
    src.types = types;
    src.text = g_completion_text;
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.length = (u32)strlen(g_completion_text);
    src.file = file;
    src.files = files;
    b32 found = completion_explicit_type(index, &src, &g_context, &g_explicit);
    if (found != (g_explicit.len > 0)) return "mismatch";
    if (!g_explicit.var_len) return "-";
    if (str_make(g_completion_text + g_explicit.var_start, g_explicit.var_len) != STR("var")) return "bad range";
    return g_explicit.len ? g_explicit.text : "";
}

static void test_completion_explicit_type(void) {
    // Literals.
    CHECK(strcmp(explicit_type("void F() { |var a = 5; }"), "int") == 0);
    CHECK(strcmp(explicit_type("void F() { va|r a = 5; }"), "int") == 0);
    CHECK(strcmp(explicit_type("void F() { var| a = 5; }"), "int") == 0);
    CHECK(strcmp(explicit_type("var a = -2147483648;|"), "-") == 0);         // not on the var
    CHECK(strcmp(explicit_type("|var a = -2147483648;"), "int") == 0);
    CHECK(strcmp(explicit_type("|var a = 3000000000;"), "uint") == 0);
    CHECK(strcmp(explicit_type("|var a = -3000000000;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = -9223372036854775808;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = -9223372036854775809;"), "") == 0);
    // Hex and binary literals have their own type before the minus.
    CHECK(strcmp(explicit_type("|var a = -0x7FFFFFFF;"), "int") == 0);
    CHECK(strcmp(explicit_type("|var a = -0x80000000;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = -0b10000000000000000000000000000000;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = -0x7FFFFFFFFFFFFFFF;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = -0x8000000000000000;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = -0x5L;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = 0x7FFFFFFFFFFFFFFF;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = 0xFFFFFFFFFFFFFFFF;"), "ulong") == 0);
    CHECK(strcmp(explicit_type("|var a = 5L;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = 5u;"), "uint") == 0);
    CHECK(strcmp(explicit_type("|var a = 5UL;"), "ulong") == 0);
    CHECK(strcmp(explicit_type("|var a = 1_000;"), "int") == 0);
    CHECK(strcmp(explicit_type("|var a = 2.5;"), "double") == 0);
    CHECK(strcmp(explicit_type("|var a = 1e3;"), "double") == 0);
    CHECK(strcmp(explicit_type("|var a = 2.5f;"), "float") == 0);
    CHECK(strcmp(explicit_type("|var a = 2m;"), "decimal") == 0);
    CHECK(strcmp(explicit_type("|var a = 0x1F;"), "int") == 0);              // F is a hex digit
    CHECK(strcmp(explicit_type("|var a = \"text\";"), "string") == 0);
    CHECK(strcmp(explicit_type("|var a = $\"{x} {y}\";"), "string") == 0);
    CHECK(strcmp(explicit_type("|var a = @\"c:\\dir\";"), "string") == 0);
    CHECK(strcmp(explicit_type("|var a = 'c';"), "char") == 0);
    CHECK(strcmp(explicit_type("|var a = true;"), "bool") == 0);
    // Creation, casts and operators that name their type.
    CHECK(strcmp(explicit_type("|var list = new List<string>();"), "List<string>") == 0);
    CHECK(strcmp(explicit_type("|var map = new Dictionary< string ,List<int> >();"),
                 "Dictionary<string, List<int>>") == 0);
    CHECK(strcmp(explicit_type("|var o = new Options { Size = 3, Name = \"n\" };"), "Options") == 0);
    CHECK(strcmp(explicit_type("|var o = new Ns.Options(1) { Size = 3 };"), "Ns.Options") == 0);
    CHECK(strcmp(explicit_type("|var a = new int[10];"), "int[]") == 0);
    CHECK(strcmp(explicit_type("|var a = new int[3, f(1, 2)];"), "int[,]") == 0);
    CHECK(strcmp(explicit_type("|var a = new string[] { \"a\", \"b\" };"), "string[]") == 0);
    CHECK(strcmp(explicit_type("|var a = new int[3][];"), "int[][]") == 0);
    CHECK(strcmp(explicit_type("|var a = (long)count;"), "long") == 0);
    CHECK(strcmp(explicit_type("|var a = (IList<int>)items.Values;"), "IList<int>") == 0);
    CHECK(strcmp(explicit_type("|var a = item as Circle;"), "Circle") == 0);
    CHECK(strcmp(explicit_type("|var a = item is Circle;"), "bool") == 0);
    CHECK(strcmp(explicit_type("|var a = typeof(int);"), "Type") == 0);
    CHECK(strcmp(explicit_type("|var a = nameof(Foo);"), "string") == 0);
    CHECK(strcmp(explicit_type("|var a = default(KeyValuePair<int, string>);"), "KeyValuePair<int, string>") == 0);
    // What is not known is not guessed.
    CHECK(strcmp(explicit_type("|var a = new();"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = new { X = 1 };"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = new[] { 1, 2 };"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = new Foo().Bar();"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = 1 + 2.0;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = (a) - b;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = (1 + 2);"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = x => x + 1;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = null;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = Unknown();"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = 5"), "") == 0);                    // unfinished
    CHECK(strcmp(explicit_type("|var a = 99999999999999999999;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = -5u;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = \"x\"u8;"), "") == 0);
    CHECK(strcmp(explicit_type("|var a = 1, b = 2;"), "") == 0);
    // Damaged declarations: brackets that do not pair are not a type.
    CHECK(strcmp(explicit_type("Task<(a]> Foo(); void F() { foreach (|var x in await Foo()) { } }"), "") == 0);
    CHECK(strcmp(explicit_type("Task<a]> Foo(); void F() { foreach (|var x in await Foo()) { } }"), "") == 0);
    CHECK(strcmp(explicit_type("List<(a]> Foo(); void F() { foreach (|var x in Foo()) { } }"), "") == 0);
    CHECK(strcmp(explicit_type("(a] Foo(); void F() { |var x = Foo(); }"), "") == 0);
    CHECK(strcmp(explicit_type("|var x = (List<(a]>)y;"), "") == 0);
    // Not a local's var.
    CHECK(strcmp(explicit_type("|var (a, b) = (1, 2);"), "-") == 0);
    CHECK(strcmp(explicit_type("// |var a = 5;\n"), "-") == 0);
    CHECK(strcmp(explicit_type("string s = \"|var a = 5;\";"), "-") == 0);
    CHECK(strcmp(explicit_type("int |variable = 5;"), "-") == 0);
    CHECK(strcmp(explicit_type("x.|var = 5;"), "-") == 0);
    CHECK(strcmp(explicit_type("int @|var = 5;"), "-") == 0);
    CHECK(strcmp(explicit_type("|var == 5;"), "-") == 0);

    // The document's own declarations, as completion resolves them.
    static const char* const document =
        "class Shape {\n"
        "    public string? Name { get; set; }\n"
        "    public Dictionary<string, List<int>> Groups;\n"
        "    public int[] Sizes;\n"
        "    public Task<Shape> LoadAsync() { return null; }\n"
        "    public ValueTask<int> CountAsync() { return default; }\n"
        "    public Task SaveAsync() { return null; }\n"
        "    public T Get<T>() { return default; }\n"
        "}\n"
        "class Program {\n"
        "    Shape _shape;\n"
        "    async Task Run(Shape shape, List<Shape> shapes) {\n"
        "        %s\n"
        "    }\n"
        "}\n";
    static const char* const cases[][2] = {
        { "|var n = shape.Name;", "string?" },
        { "|var g = shape.Groups;", "Dictionary<string, List<int>>" },
        { "|var g = _shape.Groups;", "Dictionary<string, List<int>>" },
        { "|var s = shape;", "Shape" },
        { "|var s = shapes;", "List<Shape>" },
        { "var copy = shape; |var again = copy;", "Shape" },
        { "|var t = shape.LoadAsync();", "Task<Shape>" },
        { "|var t = await shape.LoadAsync();", "Shape" },
        { "|var t = await shape.CountAsync();", "int" },
        { "|var t = await shape.SaveAsync();", "" },                 // nothing comes of it
        { "|var t = shape.Get<int>();", "" },
        { "|var t = shape.Sizes[0];", "" },
        { "|var t = shape?.Name;", "" },
        { "foreach (|var s in shapes) { }", "Shape" },
        { "foreach (|var size in shape.Sizes) { }", "int" },
        { "foreach (|var pair in shape.Groups) { }", "KeyValuePair<string, List<int>>" },
        { "foreach (|var c in shape.Name) { }", "" },              // string? may be null
        { "foreach (|var c in \"abc\") { }", "char" },
        { "foreach (|var s in shape) { }", "" },                   // not a known collection
        { "for (|var i = 0; i < 10; ++i) { }", "int" },
        { "using (|var s = new Shape()) { }", "Shape" },
        { "foreach (|var s = shapes) { }", "" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(cases); ++i) {
        char marked[2048];
        snprintf(marked, sizeof(marked), document, cases[i][0]);
        const char* got = explicit_type(marked);
        if (strcmp(got, cases[i][1]) != 0) printf("  explicit type of `%s`: `%s`\n", cases[i][0], got);
        CHECK(strcmp(got, cases[i][1]) == 0);
    }

    // Declarations of other files, from the index.
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        u32 file = completion_file(&f, "Tools.cs");
        static const char* const indexed[][2] = {
            { "using Tools;\nclass P { void F() { |var r = Runner.Make(); } }", "Runner" },
            { "using Tools;\nclass P { void F() { |var j = Runner.Make().Current; } }", "Job" },
            { "using Tools;\nclass P { void F() { |var id = Runner.Make().Current.Id; } }", "int" },
            { "using Tools;\nclass P { void F(Runner r) { |var j = r.Current; } }", "Job" },
            { "using Tools;\nclass P { void F(Job j) { |var n = j.Start(1); } }", "" },   // void
        };
        for (u32 i = 0; i < ARRAY_COUNT(indexed); ++i) {
            const char* got = explicit_type(indexed[i][0], &f.s.index, file, &f.files);
            if (strcmp(got, indexed[i][1]) != 0) printf("  explicit type of `%s`: `%s`\n", indexed[i][0], got);
            CHECK(strcmp(got, indexed[i][1]) == 0);
        }
    }
    completion_fixture_destroy(&f);

    // Every caret of every case, and damaged text, answers without reading
    // outside the document.
    for (u32 i = 0; i < ARRAY_COUNT(cases); ++i) {
        char marked[2048];
        snprintf(marked, sizeof(marked), document, cases[i][0]);
        static char text[2048];
        u32 bar = caret_text(marked, text, sizeof(text));
        u32 len = (u32)strlen(text);
        for (u32 cut = bar; cut <= len; cut += 7) {
            for (u32 caret = 0; caret <= cut; ++caret) {
                CompletionSource src;
                memset(&src, 0, sizeof(src));
                src.language = SOURCE_CSHARP;
                src.text = text;
                src.length = cut;
                src.caret = caret;
                completion_explicit_type(0, &src, &g_context, &g_explicit);
                CHECK(g_explicit.len < sizeof(g_explicit.text) &&
                      (!g_explicit.var_len || g_explicit.var_start + g_explicit.var_len <= cut));
            }
        }
    }
}

static void test_completion_parameter_info(void) {
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        static CompletionSignature sig;
        CompletionSource src;
        memset(&src, 0, sizeof(src));
        src.language = SOURCE_C_FAMILY;
        src.file = completion_file(&f, "Shapes.cpp");
        src.files = &f.files;
        src.text = g_completion_text;
        // A member function's overloads: the first that takes the argument.
        src.caret = caret_text("void f() {\n    geo::Circle c(1);\n    c.resize(2.0f, |", g_completion_text,
                               sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(sig.overloads == 2 && sig.argument == 1);
        CHECK(strcmp(sig.text, "void resize(float factor, bool keep_center)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("bool keep_center"));
        completion_signature_select(&f.s.index, &src, &sig, 1);
        CHECK(strcmp(sig.text, "void resize(float factor)") == 0 && sig.param_start == sig.param_end);
        // A free function.
        src.caret = caret_text("void f() {\n    compute_total(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "float compute_total(int count, float scale)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("int count"));
        // A constructor.
        src.caret = caret_text("void f() {\n    geo::Circle c(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && strcmp(sig.text, "Circle(float r)") == 0);
        src.caret = caret_text("void f() {\n    auto c = new geo::Circle(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && strcmp(sig.text, "Circle(float r)") == 0);
        // Outside a call there is none.
        src.caret = caret_text("void f() {\n    compute_total(1, 2); |", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(!completion_signature(&f.s.index, &src, &g_context, &sig));
        // The current argument follows commas outside nested calls,
        // brackets, strings and comments, before and after the caret.
        const char* const k_second[] = {
            "void f() {\n    compute_total(other(1, 2), |",
            "void f() {\n    compute_total(\"a,b\", |",
            "void f() {\n    compute_total(values[1], /* , */ |",
            "void f() {\n    compute_total(\n        1,\n        2|",
            "void f() {\n    compute_total(1, |2);\n}",
        };
        for (u32 i = 0; i < ARRAY_COUNT(k_second); ++i) {
            src.caret = caret_text(k_second[i], g_completion_text, sizeof(g_completion_text));
            src.length = (u32)strlen(g_completion_text);
            CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && sig.argument == 1);
            CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("float scale"));
        }
        // Inside a nested call it is that call's; after it, the outer one's again.
        src.caret = caret_text("void f() {\n    g_circle.resize(compute_total(1, |", g_completion_text,
                               sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "float compute_total(int count, float scale)") == 0);
        src.caret = caret_text("void f() {\n    g_circle.resize(compute_total(1, 2), |", g_completion_text,
                               sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "void resize(float factor, bool keep_center)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("bool keep_center"));
        // Edited since it was indexed: a use of a name on the line its
        // declaration was on is not the declaration (Shapes.cpp declares
        // g_circle on line 2; here line 2 uses it).
        src.caret = caret_text("void f() {\n    g_circle.center_point()->length(|", g_completion_text,
                               sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && strcmp(sig.text, "float length() const") == 0);
        // A macro without parameters takes no arguments.
        src.caret = caret_text("void f() {\n    SHAPE_MAX(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(!completion_signature(&f.s.index, &src, &g_context, &sig));

        // A macro that stands for a function (the Windows API's
        // `#define CreateFile CreateFileW`): that function's parameters,
        // through aliases of aliases and to function-like macros.
        const char* const k_aliases[] = {
            "void f() {\n    OpenThing(L\"a\", |",
            "void f() {\n    ::OpenThing(L\"a\", |",
            "void f() {\n    OPEN_THING_ALIAS(L\"a\", |",
        };
        for (u32 i = 0; i < ARRAY_COUNT(k_aliases); ++i) {
            src.caret = caret_text(k_aliases[i], g_completion_text, sizeof(g_completion_text));
            src.length = (u32)strlen(g_completion_text);
            CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && sig.argument == 1);
            CHECK(strcmp(sig.text, "WINBASEAPI HANDLE WINAPI OpenThingW(_In_ LPCWSTR lpName, _In_ DWORD dwFlags)") == 0);
            CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("_In_ DWORD dwFlags"));
        }
        src.caret = caret_text("void f() {\n    MakeWidget(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "#define MakeWidgetW(cls, name) MakeWidgetExW(0, cls, name)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("cls"));
        // Macros that stand for no function show nothing: loops, a value,
        // an expression.
        const char* const k_not_aliases[] = {
            "void f() {\n    ALIAS_LOOP_A(|", "void f() {\n    ALIAS_SELF(|",
            "void f() {\n    NOT_AN_ALIAS(|", "void f() {\n    ALIAS_TO_VALUE(|",
        };
        for (u32 i = 0; i < ARRAY_COUNT(k_not_aliases); ++i) {
            src.caret = caret_text(k_not_aliases[i], g_completion_text, sizeof(g_completion_text));
            src.length = (u32)strlen(g_completion_text);
            CHECK(!completion_signature(&f.s.index, &src, &g_context, &sig));
        }

        // Functions the document declares that the index does not know yet,
        // return type and all, overloads included; calls and constructed
        // variables of the same name are not declarations.
        src.caret = caret_text("static int helper(int a);\n"
                               "int helper(int a, int b) {\n    return helper(a) + helper(b, 2);\n}\n"
                               "Foo helper(x, y);\nFoo helper(x);\n"
                               "void g() {\n    helper(1, |",
                               g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && sig.document && sig.overloads == 2);
        CHECK(strcmp(sig.text, "int helper(int a, int b)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("int b"));
        completion_signature_select(&f.s.index, &src, &sig, 1);
        CHECK(strcmp(sig.text, "static int helper(int a)") == 0 && sig.param_start == sig.param_end);
        // Declared after the call, the return type on the line before.
        src.caret = caret_text("void f() {\n    blend(1, |);\n}\n"
                               "static float\nblend(float a,\n      float b) noexcept {\n    return a;\n}\n",
                               g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "static float blend(float a, float b) noexcept") == 0);
        // The document's own declaration wins over another one the index has.
        src.caret = caret_text("int area(int w, int h);\nvoid f() { area(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && strcmp(sig.text, "int area(int w, int h)") == 0);
        // Without an index (a file outside the solution) as well.
        src.file = INVALID_INDEX;
        CHECK(completion_signature(0, &src, &g_context, &sig) && strcmp(sig.text, "int area(int w, int h)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("int w"));
        src.caret = caret_text("void f() { area(|", g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(!completion_signature(0, &src, &g_context, &sig));
        // Damaged documents: parameter lists that never end, longer than
        // anything read, and nothing but `name(` over and over cost little
        // and find nothing (a hostile document cannot make this slow).
        {
            static char hostile[MB(1)];
            const char* const k_units[] = { "int f(", "f(", "int f(int a, ", "f(f(f(\"" };
            for (u32 u = 0; u < ARRAY_COUNT(k_units); ++u) {
                u32 unit = (u32)strlen(k_units[u]);
                u32 n = 0;
                while (n + unit < sizeof(hostile) - 1) {
                    memcpy(hostile + n, k_units[u], unit);
                    n += unit;
                }
                hostile[n] = 0;
                src.language = SOURCE_C_FAMILY;
                src.file = INVALID_INDEX;
                src.text = hostile;
                src.length = n;
                src.caret = n;
                u64 start = platform_ticks();
                completion_signature(0, &src, &g_context, &sig);
                CHECK(sig.length < sizeof(sig.text) && sig.param_start <= sig.param_end && sig.param_end <= sig.length);
                CHECK(platform_ticks_to_ms(platform_ticks() - start) < 5000.0);
            }
            // A list of more parameters than are read is not a declaration.
            u32 n = (u32)snprintf(hostile, sizeof(hostile), "int wide(");
            for (u32 i = 0; i < 100; ++i) n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "int a%u, ", i);
            n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "int last);\nvoid g() { wide(|");
            src.text = g_completion_text;
            src.caret = caret_text(hostile, g_completion_text, sizeof(g_completion_text));
            src.length = (u32)strlen(g_completion_text);
            CHECK(!completion_signature(0, &src, &g_context, &sig));
            // So is one whose last token read closes a nested pair, not the list.
            n = (u32)snprintf(hostile, sizeof(hostile), "int deep(f(");
            for (u32 i = 0; i < 126; ++i) n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "a ");
            n += (u32)snprintf(hostile + n, sizeof(hostile) - n, ") int b) {}\nvoid g() { deep(|");
            src.caret = caret_text(hostile, g_completion_text, sizeof(g_completion_text));
            src.length = (u32)strlen(g_completion_text);
            CHECK(!completion_signature(0, &src, &g_context, &sig));
        }
        // C#: access modifiers are left out, as in Visual Studio.
        src.language = SOURCE_CSHARP;
        src.file = completion_file(&f, "Tools.cs");
        src.caret = caret_text("class X { void f(Job j) {\n    j.Start(|", g_completion_text,
                               sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig) && strcmp(sig.text, "void Start(int delay)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("int delay"));
        src.caret = caret_text("class X {\n    public static string Join(string a, int count) { return a; }\n"
                               "    void f() { Join(\"x\", |",
                               g_completion_text, sizeof(g_completion_text));
        src.length = (u32)strlen(g_completion_text);
        CHECK(completion_signature(&f.s.index, &src, &g_context, &sig));
        CHECK(strcmp(sig.text, "static string Join(string a, int count)") == 0);
        CHECK(str_make(sig.text + sig.param_start, sig.param_end - sig.param_start) == STR("int count"));
    }
    completion_fixture_destroy(&f);
}

static void test_recent_list(void) {
    u8* block = (u8*)malloc(MB(1));
    Arena arena;
    arena_init(&arena, block, MB(1), "recent");
    RecentList list;
    CHECK(recent_init(&list, &arena) && list.count == 0);
    CHECK(recent_get(&list, 0).len == 0);
    recent_add(&list, STR("a.sln"));
    recent_add(&list, STR("b.sln"));
    recent_add(&list, STR(""));
    CHECK(list.count == 2 && recent_get(&list, 0) == STR("b.sln") && recent_get(&list, 1) == STR("a.sln"));
    // Opening a listed solution again moves it to the front.
    recent_add(&list, STR("a.sln"));
    CHECK(list.count == 2 && recent_get(&list, 0) == STR("a.sln") && recent_get(&list, 1) == STR("b.sln"));
    // The oldest entry falls off a full list.
    char name[16];
    for (u32 i = 0; i < 8; ++i) {
        snprintf(name, sizeof(name), "%u.slnx", i);
        recent_add(&list, str_cstr(name));
    }
    CHECK(list.count == WORKSPACE_RECENT_CAPACITY);
    CHECK(recent_get(&list, 0) == STR("7.slnx") && recent_get(&list, 7) == STR("0.slnx"));
    recent_remove(&list, 0);
    CHECK(list.count == 7 && recent_get(&list, 0) == STR("6.slnx") && recent_get(&list, 7).len == 0);
    recent_remove(&list, 6);
    CHECK(list.count == 6 && recent_get(&list, 5) == STR("1.slnx"));
    recent_remove(&list, 9);
    CHECK(list.count == 6);
    free(block);
}

enum TestPanelKind {
    TEST_PANEL_DOCUMENT = 0,
    TEST_PANEL_EXPLORER,
    TEST_PANEL_OUTPUT,
    TEST_PANEL_STATS,
    TEST_PANEL_KINDS,
};

static const char* const g_test_panel_names[TEST_PANEL_KINDS] = { "document", "explorer", "output", "stats" };

static Dock g_dock;
static Dock g_dock_loaded;

// The default layout: explorer | documents.
static void test_dock_default(Dock* d, u32* explorer, u32* documents) {
    dock_init(d);
    *explorer = dock_panel_add(d, TEST_PANEL_EXPLORER, 0, 0);
    dock_place_edge(d, *explorer, 0, DOCK_LEFT, 0.25f);
    *documents = dock_document_group(d);
}

static void test_dock_layout_and_moves(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    CHECK(dock_validate(d) && dock_is_group(d, documents) && d->node_count == 3);
    CHECK(dock_panel_window(d, explorer) == 0 && dock_panel_shown(d, explorer));
    UiRect area = ui_rect(0.0f, 0.0f, 1000.0f, 600.0f);
    dock_layout(d, 0, area, 4.0f, 50.0f);
    UiRect er = d->node_rect[d->panel_node[explorer]];
    UiRect dr = d->node_rect[documents];
    CHECK(er.x0 == 0.0f && er.x1 == 249.0f && dr.x0 == 253.0f && dr.x1 == 1000.0f && dr.y1 == 600.0f);
    UiRect gap = dock_split_gap(d, d->window_root[0]);
    CHECK(gap.x0 == 249.0f && gap.x1 == 253.0f && gap.y0 == 0.0f && gap.y1 == 600.0f);
    // Children never get less than the minimum when there is room.
    d->node_ratio[d->window_root[0]] = 0.01f;
    dock_layout(d, 0, area, 4.0f, 50.0f);
    CHECK(ui_width(d->node_rect[d->panel_node[explorer]]) == 50.0f);
    d->node_ratio[d->window_root[0]] = 0.25f;

    // Documents open in the documents group; the active one is shown.
    u32 a = dock_panel_add(d, TEST_PANEL_DOCUMENT, 1, DOCK_PANEL_DOCUMENT);
    u32 b = dock_panel_add(d, TEST_PANEL_DOCUMENT, 2, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, a) && dock_place_document(d, b));
    CHECK(d->panel_node[a] == documents && dock_tab_count(d, documents) == 2 && dock_tab_index(d, b) == 1);
    CHECK(dock_panel_shown(d, b) && !dock_panel_shown(d, a) && d->active_document == b);
    CHECK(dock_find(d, TEST_PANEL_DOCUMENT, 2) == b && dock_find(d, TEST_PANEL_DOCUMENT, 3) == INVALID_INDEX);
    // Reordering tabs.
    CHECK(dock_place(d, b, documents, DOCK_CENTER, 0, 0.0f) && dock_tab_index(d, b) == 0 && dock_tab_index(d, a) == 1);
    // A new document group beside the first (like New Vertical Document Group).
    CHECK(dock_place(d, a, documents, DOCK_RIGHT, 0, 0.5f));
    u32 second = d->panel_node[a];
    CHECK(second != documents && dock_group_has_documents(d, second) && d->node_count == 5 && dock_validate(d));
    // New documents open next to the active document.
    u32 c = dock_panel_add(d, TEST_PANEL_DOCUMENT, 3, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, c) && d->panel_node[c] == second);
    // A group that empties disappears and its sibling takes the space.
    dock_panel_remove(d, a);
    dock_panel_remove(d, c);
    CHECK(d->node_count == 3 && dock_validate(d) && d->active_document == b);
    // The main window's last documents group stays when it empties.
    dock_panel_remove(d, b);
    CHECK(d->node_count == 3 && dock_is_group(d, documents) && dock_tab_count(d, documents) == 0);
    CHECK(d->active_document == INVALID_INDEX && dock_validate(d));

    // Any panel can go anywhere: the explorer below the documents...
    CHECK(dock_place(d, explorer, documents, DOCK_BOTTOM, 0, 0.3f));
    CHECK(d->window_root[0] == d->node_parent[documents] && d->node_vertical[d->window_root[0]] && dock_validate(d));
    dock_layout(d, 0, area, 4.0f, 50.0f);
    CHECK(d->node_rect[d->panel_node[explorer]].y0 > 400.0f);
    // ... into the documents group as a tab ...
    CHECK(dock_place(d, explorer, documents, DOCK_CENTER, INVALID_INDEX, 0.0f));
    CHECK(d->window_root[0] == documents && d->node_count == 1 && dock_validate(d));
    // ... and along a window edge.
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    CHECK(dock_place_edge(d, output, 0, DOCK_BOTTOM, 0.25f));
    CHECK(dock_place_edge(d, explorer, 0, DOCK_LEFT, 0.2f) && dock_validate(d) && d->node_count == 5);
    // Placing a panel beside its own single-tab group changes nothing.
    u32 output_group = d->panel_node[output];
    CHECK(dock_place(d, output, output_group, DOCK_TOP, 0, 0.5f) && d->panel_node[output] == output_group);
    CHECK(d->node_count == 5 && dock_validate(d));
}

// The mouse's back and forward buttons walk the tab history like a browser's.
static void test_dock_tab_history(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    CHECK(!dock_history_can_step(d, -1) && !dock_history_can_step(d, 1));
    CHECK(dock_history_step(d, -1) == INVALID_INDEX && dock_history_step(d, 1) == INVALID_INDEX);
    u32 a = dock_panel_add(d, TEST_PANEL_DOCUMENT, 1, DOCK_PANEL_DOCUMENT);
    u32 b = dock_panel_add(d, TEST_PANEL_DOCUMENT, 2, DOCK_PANEL_DOCUMENT);
    u32 c = dock_panel_add(d, TEST_PANEL_DOCUMENT, 3, DOCK_PANEL_DOCUMENT);
    // Opening documents and clicking tabs adds to the history.
    CHECK(dock_place_document(d, a) && dock_place_document(d, b) && dock_place_document(d, c));
    dock_activate(d, a);
    // Tool windows and activating the current document again add nothing.
    dock_activate(d, explorer);
    dock_activate(d, a);
    CHECK(d->history_count == 4 && dock_validate(d));
    // Back: c, b, a; then the history ends.
    CHECK(dock_history_step(d, -1) == c);
    dock_activate(d, c);
    CHECK(dock_history_step(d, -1) == b);
    dock_activate(d, b);
    CHECK(dock_history_step(d, -1) == a);
    dock_activate(d, a);
    CHECK(!dock_history_can_step(d, -1) && dock_history_step(d, -1) == INVALID_INDEX);
    CHECK(d->history_count == 4 && d->active_document == a && dock_validate(d));
    // Forward again.
    CHECK(dock_history_can_step(d, 1) && dock_history_step(d, 1) == b);
    dock_activate(d, b);
    CHECK(d->history_count == 4);
    // Activating another document drops the entries ahead: b, then c, is now
    // the end.
    dock_activate(d, c);
    CHECK(d->history_count == 3 && !dock_history_can_step(d, 1));
    CHECK(dock_history_step(d, -1) == b);
    dock_activate(d, b);

    // A closed document leaves the history, and neighbors left equal join.
    // History a b c with b current; closing b leaves a c.
    dock_panel_remove(d, b);
    CHECK(dock_validate(d) && d->history_count == 2);
    CHECK(d->history[d->history_position] == d->active_document);
    for (u32 i = 0; i < d->history_count; ++i) CHECK(d->history[i] != b);
    // A new document can reuse b's handle without inheriting its entries.
    u32 e = dock_panel_add(d, TEST_PANEL_DOCUMENT, 4, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, e) && d->history[d->history_position] == e && dock_validate(d));
    // a e a e: closing e joins the two a entries into one.
    dock_activate(d, a);
    dock_activate(d, e);
    dock_activate(d, a);
    dock_activate(d, e);
    dock_panel_remove(d, e);
    CHECK(dock_validate(d));
    CHECK(d->history[d->history_position] == d->active_document);
    // Closing every document empties it.
    dock_panel_remove(d, a);
    dock_panel_remove(d, c);
    CHECK(d->history_count == 0 && dock_validate(d) && !dock_history_can_step(d, -1));

    // Full is not fatal: the oldest entries go first.
    u32 x = dock_panel_add(d, TEST_PANEL_DOCUMENT, 5, DOCK_PANEL_DOCUMENT);
    u32 y = dock_panel_add(d, TEST_PANEL_DOCUMENT, 6, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, x) && dock_place_document(d, y));
    for (u32 i = 0; i < DOCK_HISTORY * 2; ++i) dock_activate(d, (i & 1) ? y : x);
    CHECK(d->history_count == DOCK_HISTORY && d->history_position == DOCK_HISTORY - 1 && dock_validate(d));
    CHECK(d->history[DOCK_HISTORY - 1] == y && d->history[0] == x);
    u32 steps = 0;
    while (dock_history_step(d, -1) != INVALID_INDEX) ++steps;
    CHECK(steps == DOCK_HISTORY - 1 && d->history_position == 0);
    CHECK(dock_history_step(d, DOCK_HISTORY) == INVALID_INDEX && dock_history_step(d, -1000000) == INVALID_INDEX);
}

// Ctrl+Tab goes back to the document used before, as in Visual Studio:
// each press while Ctrl is held goes one further back in the order the
// documents were last used, Ctrl+Shift+Tab goes the other way, and releasing
// Ctrl makes the document shown the most recent.
static void test_dock_recent_documents(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    // Nothing to switch to without two documents.
    CHECK(dock_recent_step(d, 1) == INVALID_INDEX && !d->recent_cycling);
    u32 a = dock_panel_add(d, TEST_PANEL_DOCUMENT, 1, DOCK_PANEL_DOCUMENT);
    u32 b = dock_panel_add(d, TEST_PANEL_DOCUMENT, 2, DOCK_PANEL_DOCUMENT);
    u32 c = dock_panel_add(d, TEST_PANEL_DOCUMENT, 3, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, a));
    dock_activate(d, a);
    CHECK(dock_recent_step(d, 1) == INVALID_INDEX && !d->recent_cycling);
    CHECK(dock_place_document(d, b) && dock_place_document(d, c));
    dock_activate(d, a);
    dock_activate(d, b);
    dock_activate(d, c);
    // Tool windows are not documents and change nothing.
    dock_activate(d, explorer);
    CHECK(d->recent_count == 3 && d->recent[0] == c && d->recent[1] == b && d->recent[2] == a);
    CHECK(dock_validate(d));

    // A quick Ctrl+Tab goes to the document used before, and another one
    // comes back: c, b, c, b.
    u32 panel = dock_recent_step(d, 1);
    CHECK(panel == b && d->recent_cycling);
    dock_activate(d, panel);
    CHECK(d->active_document == b && d->recent[0] == c && dock_validate(d));
    dock_recent_end(d);
    CHECK(!d->recent_cycling && d->recent[0] == b && d->recent[1] == c && d->recent[2] == a);
    CHECK(d->history[d->history_position] == b);
    panel = dock_recent_step(d, 1);
    dock_activate(d, panel);
    dock_recent_end(d);
    CHECK(panel == c && d->active_document == c && d->recent[0] == c && d->recent[1] == b);
    dock_recent_end(d);   // no cycle: nothing changes
    CHECK(d->recent[0] == c && d->recent[1] == b && d->recent[2] == a);

    // Holding Ctrl, each Tab goes one further back, wrapping around, without
    // reordering or adding to the tab history until Ctrl is released.
    u32 history_count = d->history_count;
    u32 history_position = d->history_position;
    panel = dock_recent_step(d, 1);
    dock_activate(d, panel);
    CHECK(panel == b);
    panel = dock_recent_step(d, 1);
    dock_activate(d, panel);
    CHECK(panel == a && d->active_document == a);
    CHECK(d->recent[0] == c && d->recent[1] == b && d->recent[2] == a && dock_validate(d));
    CHECK(d->history_count == history_count && d->history_position == history_position);
    panel = dock_recent_step(d, 1);
    CHECK(panel == c);
    // Ctrl+Shift+Tab goes the other way, wrapping around too.
    panel = dock_recent_step(d, -1);
    CHECK(panel == a);
    dock_activate(d, panel);
    dock_recent_end(d);
    CHECK(d->recent[0] == a && d->recent[1] == c && d->recent[2] == b && d->history[d->history_position] == a);
    CHECK(dock_validate(d));
    // Ctrl+Shift+Tab from the start goes to the least recent document.
    panel = dock_recent_step(d, -1);
    dock_activate(d, panel);
    dock_recent_end(d);
    CHECK(panel == b && d->recent[0] == b && d->recent[1] == a && d->recent[2] == c);

    // Clicking another tab during a cycle ends it: the document shown counts
    // as used, then the one clicked.
    panel = dock_recent_step(d, 1);
    dock_activate(d, panel);
    CHECK(panel == a);
    dock_activate(d, c);
    CHECK(!d->recent_cycling && d->recent[0] == c && d->recent[1] == a && d->recent[2] == b && dock_validate(d));

    // Closing a document takes it out, even in the middle of a cycle.
    panel = dock_recent_step(d, 1);
    dock_activate(d, panel);
    CHECK(panel == a);
    dock_panel_remove(d, a);
    CHECK(!d->recent_cycling && d->recent_count == 2 && dock_validate(d));
    for (u32 i = 0; i < d->recent_count; ++i) CHECK(d->recent[i] != a);
    CHECK(d->recent[0] == d->active_document);
    // A new document reusing the handle starts as the most recent.
    u32 e = dock_panel_add(d, TEST_PANEL_DOCUMENT, 4, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, e));
    dock_activate(d, e);
    CHECK(d->recent_count == 3 && d->recent[0] == e && dock_validate(d));
    // Closing every document empties it.
    dock_panel_remove(d, b);
    dock_panel_remove(d, c);
    dock_panel_remove(d, e);
    CHECK(d->recent_count == 0 && dock_recent_step(d, 1) == INVALID_INDEX && dock_validate(d));

    // Every document fits (one entry per panel): full is not fatal.
    u32 added = 0;
    for (u32 i = 0; i < DOCK_MAX_PANELS; ++i) {
        u32 p = dock_panel_add(d, TEST_PANEL_DOCUMENT, 100 + i, DOCK_PANEL_DOCUMENT);
        if (p == INVALID_INDEX) break;
        if (!dock_place_document(d, p)) {
            dock_panel_remove(d, p);
            break;
        }
        dock_activate(d, p);
        ++added;
    }
    CHECK(added > 2 && d->recent_count == added && dock_validate(d));
    for (u32 i = 0; i < added * 2; ++i) dock_activate(d, dock_recent_step(d, (i & 1) ? -1 : 1));
    dock_recent_end(d);
    CHECK(d->recent_count == added && dock_validate(d));
}

static void test_dock_hide_and_float(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    u32 output2 = dock_panel_add(d, TEST_PANEL_OUTPUT, 1, 0);
    CHECK(dock_place(d, output, documents, DOCK_BOTTOM, 0, 0.25f));
    CHECK(dock_place(d, output2, d->panel_node[output], DOCK_CENTER, INVALID_INDEX, 0.0f));
    dock_layout(d, 0, ui_rect(0.0f, 0.0f, 1000.0f, 800.0f), 4.0f, 50.0f);
    // Documents groups never auto-hide.
    CHECK(!dock_auto_hide(d, documents));
    // A group auto-hides on the side it is nearest to, as one hidden group.
    u32 group = d->panel_node[output];
    CHECK(dock_auto_hide(d, group) && dock_validate(d));
    CHECK(d->panel_hidden[output] == DOCK_BOTTOM + 1 && d->panel_hidden[output2] == DOCK_BOTTOM + 1);
    CHECK(d->window_hidden[0][DOCK_BOTTOM] == output && d->panel_next[output] == output2);
    CHECK(d->panel_hidden_size[output] > 0.2f && d->panel_hidden_size[output] < 0.3f);
    CHECK(!dock_panel_shown(d, output) && dock_panel_window(d, output) == 0);
    CHECK(!dock_is_group(d, group) || d->panel_node[output] == INVALID_INDEX);
    // Activating a hidden panel slides it out; activating another hides it.
    dock_activate(d, output2);
    CHECK(d->flyout == output2 && dock_panel_shown(d, output2) && !dock_panel_shown(d, output));
    // Restoring docks the panels hidden together along their side.
    CHECK(dock_restore(d, output2) && dock_validate(d) && d->flyout == INVALID_INDEX);
    CHECK(d->panel_node[output] == d->panel_node[output2] && dock_panel_shown(d, output2));
    CHECK(d->window_hidden[0][DOCK_BOTTOM] == INVALID_INDEX);
    CHECK(d->node_parent[d->panel_node[output]] == d->window_root[0]);
    CHECK(d->node_vertical[d->window_root[0]] && d->node_child[d->window_root[0]][1] == d->panel_node[output]);

    // Floating: a panel gets its own window; floating it again moves it.
    u32 w = dock_float(d, output, 100, 200, 300, 400);
    CHECK(w == 1 && d->window_used[1] && d->window_root[1] == d->panel_node[output] && dock_validate(d));
    CHECK(dock_panel_window(d, output) == 1 && d->window_x[1] == 100 && d->window_h[1] == 400);
    CHECK(dock_float(d, output, 5, 6, 300, 400) == 1 && d->window_x[1] == 5 && dock_validate(d));
    u32 w2 = dock_float(d, output2, 0, 0, 200, 200);
    CHECK(w2 == 2 && dock_validate(d));
    // Docking a floating window's last panel elsewhere closes the window.
    CHECK(dock_place(d, output2, d->panel_node[output], DOCK_CENTER, INVALID_INDEX, 0.0f));
    CHECK(!d->window_used[2] && d->window_root[2] == INVALID_INDEX && dock_validate(d));
    CHECK(dock_float(d, output2, 0, 0, 200, 200) == 2 && dock_validate(d));
    // Documents float into documents groups, and new documents still open in
    // the main window's group unless a floating document is active.
    u32 doc = dock_panel_add(d, TEST_PANEL_DOCUMENT, 9, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, doc) && d->panel_node[doc] == documents);
    u32 w3 = dock_float(d, doc, 0, 0, 100, 100);
    CHECK(w3 == 3 && dock_group_has_documents(d, d->panel_node[doc]) && dock_tab_count(d, documents) == 0);
    u32 doc2 = dock_panel_add(d, TEST_PANEL_DOCUMENT, 10, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, doc2) && d->panel_node[doc2] == d->panel_node[doc]);
    CHECK(dock_validate(d));
    // Hidden panels keep a floating window open.
    dock_layout(d, 1, ui_rect(0.0f, 0.0f, 300.0f, 400.0f), 4.0f, 50.0f);
    CHECK(dock_auto_hide(d, d->panel_node[output]) && d->window_used[1] && d->window_root[1] == INVALID_INDEX);
    CHECK(dock_validate(d));
    dock_panel_remove(d, output);
    CHECK(!d->window_used[1] && dock_validate(d));

    // Every panel can have a group of its own; the panel table is the limit.
    dock_init(d);
    u32 first = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    CHECK(dock_place_edge(d, first, 0, DOCK_LEFT, 0.5f));
    u32 placed = 1;
    for (u32 i = 1; i < DOCK_MAX_PANELS; ++i) {
        u32 p = dock_panel_add(d, TEST_PANEL_OUTPUT, i, 0);
        if (p == INVALID_INDEX || !dock_place(d, p, d->panel_node[first], DOCK_RIGHT, 0, 0.5f)) break;
        ++placed;
    }
    CHECK(placed == DOCK_MAX_PANELS && dock_validate(d) && d->node_count == 2 * DOCK_MAX_PANELS - 1);
    CHECK(dock_panel_add(d, TEST_PANEL_STATS, 0, 0) == INVALID_INDEX);
    dock_panel_remove(d, first);
    CHECK(dock_validate(d) && dock_panel_add(d, TEST_PANEL_STATS, 0, 0) == first);
}

static void test_dock_save_load(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    u32 explorer2 = dock_panel_add(d, TEST_PANEL_EXPLORER, 1, 0);
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    u32 stats = dock_panel_add(d, TEST_PANEL_STATS, 0, 0);
    u32 doc = dock_panel_add(d, TEST_PANEL_DOCUMENT, 0, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place(d, explorer2, d->panel_node[explorer], DOCK_CENTER, INVALID_INDEX, 0.0f));
    dock_activate(d, explorer);
    CHECK(dock_place_document(d, doc));
    CHECK(dock_place(d, output, documents, DOCK_BOTTOM, 0, 0.3f));
    dock_layout(d, 0, ui_rect(0.0f, 0.0f, 1000.0f, 800.0f), 4.0f, 50.0f);
    CHECK(dock_auto_hide(d, d->panel_node[output]));
    CHECK(dock_float(d, stats, -50, 60, 320, 240) == 1);
    static char text[4096];
    u32 length = dock_save(d, g_test_panel_names, TEST_PANEL_KINDS, text, sizeof(text));
    CHECK(length < sizeof(text) && length == (u32)strlen(text));
    CHECK(strstr(text, "panel document") == 0);
    Dock* l = &g_dock_loaded;
    CHECK(dock_load(l, str_make(text, length), g_test_panel_names, TEST_PANEL_KINDS) && dock_validate(l));
    // The same layout without the documents.
    u32 le = dock_find(l, TEST_PANEL_EXPLORER, 0);
    u32 le2 = dock_find(l, TEST_PANEL_EXPLORER, 1);
    u32 lo = dock_find(l, TEST_PANEL_OUTPUT, 0);
    u32 ls = dock_find(l, TEST_PANEL_STATS, 0);
    CHECK(le != INVALID_INDEX && le2 != INVALID_INDEX && lo != INVALID_INDEX && ls != INVALID_INDEX);
    CHECK(l->panel_node[le] == l->panel_node[le2] && dock_panel_shown(l, le) && dock_tab_index(l, le2) == 1);
    CHECK(l->panel_hidden[lo] == d->panel_hidden[output] && l->window_hidden[0][l->panel_hidden[lo] - 1] == lo);
    CHECK(dock_panel_window(l, ls) == 1 && l->window_x[1] == -50 && l->window_y[1] == 60 && l->window_w[1] == 320);
    u32 lg = dock_document_group(l);
    CHECK(dock_is_group(l, lg) && l->node_window[lg] == 0 && dock_tab_count(l, lg) == 0);
    CHECK(l->node_count == d->node_count);
    f32 ratio = l->node_ratio[l->window_root[0]];
    CHECK(ratio > d->node_ratio[d->window_root[0]] - 0.001f && ratio < d->node_ratio[d->window_root[0]] + 0.001f);
    // Saving the loaded layout gives the same text.
    static char again[4096];
    CHECK(dock_save(l, g_test_panel_names, TEST_PANEL_KINDS, again, sizeof(again)) == length && strcmp(text, again) == 0);
    // A short buffer reports the length needed.
    char small[16];
    CHECK(dock_save(d, g_test_panel_names, TEST_PANEL_KINDS, small, sizeof(small)) == length && strlen(small) < 16);

    // Unknown panel kinds are dropped with their groups.
    const char* names_without_stats[] = { "document", "explorer", "output" };
    CHECK(dock_load(l, str_make(text, length), names_without_stats, 3) && dock_validate(l));
    CHECK(!l->window_used[1] && dock_find(l, TEST_PANEL_EXPLORER, 1) != INVALID_INDEX);
    // Malformed layouts are refused and leave an empty layout.
    static const char* const bad[] = {
        "",
        "jooballin-layout 2\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nsplit 0 5000\ntabs 0 0 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\ntabs 0 0 2\npanel explorer 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nsplit 2 5000\ntabs 0 0 0\ntabs 0 0 0\nend\n",
        "jooballin-layout 1\nwindow 16 0 0 0 0\nempty\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nbogus\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nhidden 4 2500 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nwindow 0 0 0 0 0\nempty\nend\n",
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        CHECK(!dock_load(l, str_cstr(bad[i]), g_test_panel_names, TEST_PANEL_KINDS));
        CHECK(l->node_count == 0 && l->panel_count == 0 && dock_validate(l));
    }
    // Deep nesting is refused instead of recursing without bound.
    static char deep[16384];
    u32 used = (u32)snprintf(deep, sizeof(deep), "jooballin-layout 1\nwindow 0 0 0 0 0\n");
    for (u32 i = 0; i < 200; ++i) used += (u32)snprintf(deep + used, sizeof(deep) - used, "split 0 5000\n");
    CHECK(!dock_load(l, str_make(deep, used), g_test_panel_names, TEST_PANEL_KINDS));
    // Duplicate panels load once.
    const char dup[] = "jooballin-layout 1\nwindow 0 0 0 0 0\ntabs 0 1 2\npanel output 0\npanel output 0\nend\n";
    CHECK(dock_load(l, str_cstr(dup), g_test_panel_names, TEST_PANEL_KINDS) && l->panel_count == 1 && dock_validate(l));
}

// ---------------------------------------------------------------------------
// Building and running

// Gives `project` the configurations a loaded project file would declare.
static void build_test_declare(Solution* sol, u32 project, const char* const* configs, u32 count) {
    Project* p = &sol->projects[project];
    p->flags |= PROJECT_FLAG_LOADED;
    p->first_config = sol->project_config_count;
    p->config_count = count;
    for (u32 i = 0; i < count; ++i) {
        String text = str_cstr(configs[i]);
        u32 bar = str_find_char(text, '|', 0);
        ProjectConfig* c = &sol->project_configs[sol->project_config_count++];
        c->configuration = str_prefix(text, bar);
        c->platform = str_skip(text, bar + 1);
    }
}

static void check_project_config(Solution* sol, u32 project, const char* config, const char* expected, b32 build) {
    String text = str_cstr(config);
    u32 bar = str_find_char(text, '|', 0);
    u32 index = build_find_config(sol, str_prefix(text, bar), str_skip(text, bar + 1));
    CHECK(index != INVALID_INDEX);
    BuildProjectConfig pc;
    build_project_config(sol, project, index, &pc);
    char actual[256];
    snprintf(actual, sizeof(actual), "%.*s|%.*s", (int)pc.configuration.len, pc.configuration.data, (int)pc.platform.len,
             pc.platform.data);
    if (strcmp(actual, expected) != 0 || pc.build != build) {
        ++g_failures;
        printf("%s: project config is %s (build %d), expected %s (build %d)\n", config, actual, pc.build, expected, build);
    }
    ++g_checks;
}

// An Unreal Engine game solution as UnrealBuildTool writes it: solution
// configurations with spaces map to project configurations with
// underscores and to x64; the engine project is never built on its own.
static void test_build_configurations_sln_unreal(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    String text = STR(
        "Microsoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Engine\", \"Engine\", \"{E0}\"\r\n"
        "EndProject\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Games\", \"Games\", \"{G0}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"UE5\", \"Intermediate\\ProjectFiles\\UE5.vcxproj\", \"{A1}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Test\", \"Intermediate\\ProjectFiles\\Test.vcxproj\", \"{B2}\"\r\n"
        "EndProject\r\n"
        "Project(\"{FAE04EC0-301F-11D3-BF4B-00C04F79EFBC}\") = \"Tool\", \"Programs\\Tool\\Tool.csproj\", \"{C3}\"\r\n"
        "EndProject\r\n"
        "Global\r\n"
        "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\r\n"
        "\t\tDebugGame Editor|Win64 = DebugGame Editor|Win64\r\n"
        "\t\tDevelopment Editor|Win64 = Development Editor|Win64\r\n"
        "\t\tDevelopment|Win64 = Development|Win64\r\n"
        "\t\tDebug.Static|x64 = Debug.Static|x64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\r\n"
        "\t\t{A1}.DebugGame Editor|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{A1}.Development Editor|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{A1}.Development|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{b2}.DebugGame Editor|Win64.ActiveCfg = DebugGame_Editor|x64\r\n"   // GUIDs are case-insensitive
        "\t\t{B2}.DebugGame Editor|Win64.Build.0 = DebugGame_Editor|x64\r\n"
        "\t\t{B2}.Development Editor|Win64.ActiveCfg = Development_Editor|x64\r\n"
        "\t\t{B2}.Development Editor|Win64.Build.0 = Development_Editor|x64\r\n"
        "\t\t{B2}.Development|Win64.ActiveCfg = Development|x64\r\n"
        "\t\t{B2}.Development|Win64.Build.0 = Development|x64\r\n"
        "\t\t{B2}.Debug.Static|x64.ActiveCfg = Debug Static|x64\r\n"           // dots and spaces in names
        "\t\t{B2}.Debug.Static|x64.Build.0 = Debug Static|x64\r\n"
        "\t\t{C3}.Development Editor|Win64.ActiveCfg = Development|Any CPU\r\n"
        "\t\t{C3}.Development Editor|Win64.Build.0 = Development|Any CPU\r\n"
        "\t\t{UNKNOWN}.Development|Win64.ActiveCfg = Development|x64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(NestedProjects) = preSolution\r\n"
        "\t\t{A1} = {E0}\r\n"
        "\t\t{B2} = {G0}\r\n"
        "\tEndGlobalSection\r\n"
        "EndGlobal\r\n");
    solution_parse_sln(&f.sol, &f.memory, text);
    Solution* sol = &f.sol;
    CHECK(sol->format == SOLUTION_FORMAT_SLN && sol->config_count == 4 && !sol->truncated);
    // ActiveCfg and Build.0 of one configuration make one rule.
    CHECK(sol->config_rule_count == 8);
    u32 engine = find_project(sol, "UE5");
    u32 game = find_project(sol, "Test");
    u32 tool = find_project(sol, "Tool");
    CHECK(engine != INVALID_INDEX && game != INVALID_INDEX && tool != INVALID_INDEX);
    if (engine == INVALID_INDEX || game == INVALID_INDEX || tool == INVALID_INDEX) {
        memory_shutdown(&f.memory);
        return;
    }
    check_project_config(sol, game, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, game, "DebugGame Editor|Win64", "DebugGame_Editor|x64", 1);
    check_project_config(sol, game, "Debug.Static|x64", "Debug Static|x64", 1);
    check_project_config(sol, engine, "Development Editor|Win64", "BuiltWithUnrealBuildTool|Win64", 0);
    // MSBuild calls the solution platform "Any CPU" AnyCPU in projects.
    check_project_config(sol, tool, "Development Editor|Win64", "Development|AnyCPU", 1);
    // No mapping at all: not built, names as in the solution.
    check_project_config(sol, tool, "Development|Win64", "Development|Win64", 0);

    // The toolbar: names and platforms once each, in solution order.
    u32 names[8], platforms[8];
    CHECK(build_configuration_names(sol, names, 8) == 4 && build_platform_names(sol, platforms, 8) == 2);
    CHECK_STR(sol->configs[names[0]].configuration, "DebugGame Editor");
    CHECK_STR(sol->configs[platforms[1]].platform, "x64");
    // Choosing a name keeps the platform when the pair exists; otherwise the
    // first pair with the name is chosen.
    u32 development = build_find_config(sol, STR("Development"), STR("Win64"));
    CHECK(build_pick_configuration(sol, development, STR("development editor")) ==
          build_find_config(sol, STR("Development Editor"), STR("Win64")));
    CHECK(build_pick_configuration(sol, development, STR("Debug.Static")) == build_find_config(sol, STR("Debug.Static"), STR("x64")));
    CHECK(build_pick_platform(sol, development, STR("x64")) == build_find_config(sol, STR("Debug.Static"), STR("x64")));
    CHECK(build_pick_configuration(sol, development, STR("Missing")) == development);

    // Defaults: nothing is loaded, so nothing can be built.
    BuildSelection selection;
    build_selection_default(sol, &selection);
    CHECK(selection.project == INVALID_INDEX);
    CHECK(selection.config == build_find_config(sol, STR("Development Editor"), STR("Win64")));
    sol->projects[engine].flags |= PROJECT_FLAG_LOADED;
    sol->projects[game].flags |= PROJECT_FLAG_LOADED;
    sol->projects[tool].flags |= PROJECT_FLAG_LOADED;
    // The project named like the solution ("Test.sln") is the startup project.
    build_selection_default(sol, &selection);
    CHECK(selection.project == game);
    u32 sorted[8];
    CHECK(build_projects(sol, sorted, 8) == 3 && sorted[0] == game && sorted[1] == tool && sorted[2] == engine);
    memory_shutdown(&f.memory);
}

// A .slnx names only what differs from "same names, every project builds";
// the rest is matched against the configurations projects declare.
static void test_build_configurations_slnx(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    f.sol.path = STR("/base/Other.slnx");
    f.sol.name = STR("Other");
    String text = STR(
        "<Solution>\n"
        "  <Configurations>\n"
        "    <BuildType Name=\"Debug\" />\n"
        "    <BuildType Name=\"Development Editor\" />\n"
        "    <Platform Name=\"Win64\" />\n"
        "    <Platform Name=\"Any CPU\" />\n"
        "  </Configurations>\n"
        "  <Folder Name=\"/Engine/\">\n"
        "    <Project Path=\"Engine/UE5.vcxproj\">\n"
        "      <BuildType Project=\"BuiltWithUnrealBuildTool\" />\n"
        "      <Build Project=\"false\" />\n"
        "    </Project>\n"
        "  </Folder>\n"
        "  <Project Path=\"Game/Game.vcxproj\">\n"
        "    <BuildType Solution=\"Development Editor|*\" Project=\"Development_Editor\" />\n"
        "    <Platform Solution=\"*|Win64\" Project=\"x64\" />\n"
        "    <Build Solution=\"Debug|Any CPU\" Project=\"false\" />\n"
        "  </Project>\n"
        "  <Project Path=\"Plain/Plain.vcxproj\" />\n"
        "  <Project Path=\"App/App.csproj\" />\n"
        "</Solution>\n");
    solution_parse_slnx(&f.sol, &f.memory, text);
    Solution* sol = &f.sol;
    CHECK(sol->format == SOLUTION_FORMAT_SLNX && sol->project_count == 4 && sol->config_count == 4);
    CHECK(sol->config_rule_count == 5 && sol->diagnostic_count == 0);
    u32 engine = find_project(sol, "UE5"), game = find_project(sol, "Game");
    u32 plain = find_project(sol, "Plain"), app = find_project(sol, "App");
    CHECK(engine != INVALID_INDEX && game != INVALID_INDEX && plain != INVALID_INDEX && app != INVALID_INDEX);
    if (engine == INVALID_INDEX || game == INVALID_INDEX || plain == INVALID_INDEX || app == INVALID_INDEX) {
        memory_shutdown(&f.memory);
        return;
    }
    static const char* const native[] = { "Debug|x64", "Development_Editor|x64", "Debug|Win32" };
    static const char* const managed[] = { "Debug|AnyCPU", "Development|AnyCPU" };
    build_test_declare(sol, game, native, 2);
    build_test_declare(sol, plain, native, 3);
    build_test_declare(sol, app, managed, 2);
    check_project_config(sol, engine, "Debug|Win64", "BuiltWithUnrealBuildTool|Win64", 0);
    check_project_config(sol, game, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, game, "Debug|Win64", "Debug|x64", 1);
    // The C++ project has no Any CPU: its platform with the configuration is used.
    check_project_config(sol, game, "Debug|Any CPU", "Debug|x64", 0);
    // Defaults: Win64 is x64, a space is an underscore, Any CPU is AnyCPU.
    check_project_config(sol, plain, "Debug|Win64", "Debug|x64", 1);
    check_project_config(sol, plain, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, app, "Debug|Any CPU", "Debug|AnyCPU", 1);
    // A configuration the project only has on another platform.
    check_project_config(sol, app, "Debug|Win64", "Debug|AnyCPU", 1);
    BuildProjectConfig pc;
    build_project_config(sol, app, build_find_config(sol, STR("Development Editor"), STR("Win64")), &pc);
    CHECK(!pc.known);
    // No project is named like the solution: the first buildable one starts.
    BuildSelection selection;
    build_selection_default(sol, &selection);
    CHECK(selection.project == game && selection.config == build_find_config(sol, STR("Development Editor"), STR("Win64")));
    memory_shutdown(&f.memory);
}

static void test_build_selection_persists(void) {
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin build test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    snprintf(path, sizeof(path), "%s/Two.sln", dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) return;
    fputs("Microsoft Visual Studio Solution File, Format Version 12.00\n"
          "Project(\"{T}\") = \"Alpha\", \"Alpha.vcxproj\", \"{A}\"\nEndProject\n"
          "Project(\"{T}\") = \"Beta\", \"Beta.vcxproj\", \"{B}\"\nEndProject\n"
          "Global\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
          "Debug|x64 = Debug|x64\nRelease|x64 = Release|x64\nEndGlobalSection\nEndGlobal\n", file);
    CHECK(fclose(file) == 0);
    for (u32 i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/%s.vcxproj", dir, i ? "Beta" : "Alpha");
        file = fopen(path, "wb");
        CHECK(file != 0);
        if (!file) return;
        fputs("<Project><ItemGroup><ProjectConfiguration Include=\"Debug|x64\" />"
              "<ProjectConfiguration Include=\"Release|x64\" /></ItemGroup></Project>", file);
        CHECK(fclose(file) == 0);
    }
    snprintf(path, sizeof(path), "%s/Two.sln", dir);
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    Solution sol;
    CHECK(solution_load(&memory, solution_path, test_capacity(), &sol));
    BuildSelection selection;
    build_selection_load(&sol, &memory.scratch, &selection);
    CHECK(selection.project == 0 && selection.config == 0);   // Alpha, Debug|x64
    selection.project = 1;
    selection.config = 1;
    CHECK(build_selection_save(&sol, &memory.scratch, &selection));
    BuildSelection loaded;
    build_selection_load(&sol, &memory.scratch, &loaded);
    CHECK(loaded.project == 1 && loaded.config == 1);
    // Choices that no longer exist fall back to the defaults.
    String settings = build_settings_path(&memory.permanent, &sol);
    CHECK(str_ends_with_nocase(settings, STR(".jooballin" PATH_SEP_STR "Two.sln.build")));
    PlatformFile out;
    CHECK(platform_file_create(&memory.scratch, settings, &out));
    String stale = STR("project=Gone.vcxproj\nconfiguration=Release\nplatform=ARM64\n");
    CHECK(platform_file_write(&out, stale.data, stale.len));
    platform_file_close(&out);
    build_selection_load(&sol, &memory.scratch, &loaded);
    CHECK(loaded.project == 0 && loaded.config == 0);
    CHECK(platform_delete_file(&memory.scratch, settings));
    memory_shutdown(&memory);
    const char* generated[] = { "Two.sln", "Alpha.vcxproj", "Beta.vcxproj" };
    for (u32 i = 0; i < ARRAY_COUNT(generated); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, generated[i]);
        CHECK(remove(path) == 0);
    }
    snprintf(path, sizeof(path), "%s/.jooballin", dir);
    test_remove_directory(path);
    test_remove_directory(dir);
}

static void test_build_command_lines(void) {
    // Quoting as the platform's programs split their command lines.
    char line[256];
    u32 length = 0;
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("plain")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("two words")));
#if defined(_WIN32)
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("C:\\a b\\")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("say \"hi\"")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("")));
    CHECK(strcmp(line, "plain \"two words\" \"C:\\a b\\\\\" \"say \\\"hi\\\"\" \"\"") == 0);
#else
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("it's")));
    CHECK(strcmp(line, "'plain' 'two words' 'it'\\''s'") == 0);
#endif
    u32 before = length;
    char small[8];
    u32 small_length = 0;
    CHECK(!platform_append_argument(small, &small_length, sizeof(small), STR("much too long")) && small_length == 0);
    CHECK(length == before);

    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
#if defined(_WIN32)
    f.sol.path = STR("C:\\My Games\\Test.sln");
    f.sol.dir = STR("C:\\My Games");
#endif
    solution_parse_sln(&f.sol, &f.memory, STR(
        "Microsoft Visual Studio Solution File, Format Version 12.00\n"
        "Project(\"{T}\") = \"Test\", \"Game\\Test.vcxproj\", \"{A}\"\nEndProject\n"
        "Project(\"{T}\") = \"Items\", \"Shared\\Items.vcxitems\", \"{B}\"\nEndProject\n"
        "Global\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
        "Development Editor|Win64 = Development Editor|Win64\nEndGlobalSection\n"
        "GlobalSection(ProjectConfigurationPlatforms) = postSolution\n"
        "{A}.Development Editor|Win64.ActiveCfg = Development_Editor;100%|x64\n"
        "EndGlobalSection\nEndGlobal\n"));
    f.sol.projects[0].flags |= PROJECT_FLAG_LOADED;
    f.sol.projects[1].flags |= PROJECT_FLAG_LOADED;
    BuildRequest request;
    CHECK(!build_request_init(&request, &f.sol, 1, 0, BUILD_ACTION_BUILD));   // shared items do not build
    CHECK(build_request_init(&request, &f.sol, 0, 0, BUILD_ACTION_REBUILD));
    CHECK(strcmp(request.configuration, "Development_Editor;100%") == 0 && strcmp(request.platform, "x64") == 0);
    CHECK(strcmp(request.solution_configuration, "Development Editor") == 0);
    static char command[8192];
    length = 0;
    CHECK(build_msbuild_arguments(&request, 0, command, &length, sizeof(command)));
    String args = str_make(command, length);
#if defined(_WIN32)
    CHECK(str_starts_with(args, STR("\"C:\\My Games\\Game\\Test.vcxproj\" -nologo -nodeReuse:false")));
    CHECK(str_find(args, STR(" -t:Rebuild "), 0) != INVALID_INDEX);
    // Separators and expansions are escaped; the directory ends with a separator.
    CHECK(str_find(args, STR(" -p:Configuration=Development_Editor%3B100%25 "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" \"-p:SolutionDir=C:\\My Games\\\\\" "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" -p:SolutionExt=.sln"), 0) != INVALID_INDEX);
#else
    CHECK(str_starts_with(args, STR("'/base/Game/Test.vcxproj' '-nologo' '-nodeReuse:false'")));
    CHECK(str_find(args, STR(" '-t:Rebuild' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:Configuration=Development_Editor%3B100%25' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:SolutionDir=/base/' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:SolutionName=Test' "), 0) != INVALID_INDEX);
#endif
    CHECK(str_find(args, STR("getProperty"), 0) == INVALID_INDEX);
    length = 0;
    CHECK(build_msbuild_arguments(&request, 1, command, &length, sizeof(command)));
    args = str_make(command, length);
    CHECK(str_find(args, STR("-getProperty:LocalDebuggerCommand"), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR("-t:"), 0) == INVALID_INDEX);
    // Too small a buffer leaves the line as it was.
    length = 0;
    CHECK(!build_msbuild_arguments(&request, 0, command, &length, 64) && length == 0);
    memory_shutdown(&f.memory);

    u32 errors = 0, warnings = 0;
    build_count_line(STR("C:\\src\\a.cpp(12,5): error C2065: 'x': undeclared identifier [C:\\a.vcxproj]"), &errors, &warnings);
    build_count_line(STR("LINK : fatal error LNK1104: cannot open file 'a.exe'"), &errors, &warnings);
    build_count_line(STR("a.cpp(3): warning C4100: 'y': unreferenced parameter"), &errors, &warnings);
    build_count_line(STR("MSBUILD : error MSB1009: Project file does not exist."), &errors, &warnings);
    build_count_line(STR("  errors.cpp"), &errors, &warnings);
    CHECK(errors == 3 && warnings == 1);
}

// The Error List reads the errors and warnings of C++ (MSVC) and C# builds
// from MSBuild's output, and of CMake builds from Clang, GCC and CMake.
static void test_build_diagnostics(void) {
    BuildDiagnosticLine g;
    memset(&g, 0, sizeof(g));
    // MSVC, with a column and the project MSBuild appends.
    CHECK(build_parse_diagnostic(STR("  C:\\src\\a.cpp(12,5): error C2065: 'x': undeclared identifier [C:\\src\\a.vcxproj]\r"), &g));
    CHECK(g.severity == BUILD_SEVERITY_ERROR && g.file == STR("C:\\src\\a.cpp") && g.line == 12 && g.column == 5);
    CHECK(g.code == STR("C2065") && g.message == STR("'x': undeclared identifier"));
    CHECK(g.project == STR("C:\\src\\a.vcxproj"));
    // Without a column; a parallel build's node prefix.
    CHECK(build_parse_diagnostic(STR("3>a.cpp(3): warning C4100: 'y': unreferenced parameter"), &g));
    CHECK(g.severity == BUILD_SEVERITY_WARNING && g.file == STR("a.cpp") && g.line == 3 && g.column == 0);
    CHECK(g.code == STR("C4100") && g.project.len == 0);
    // C#, with a range.
    CHECK(build_parse_diagnostic(STR("C:\\p\\Program.cs(10,17,10,20): error CS1002: ; expected [C:\\p\\App.csproj]"), &g));
    CHECK(g.severity == BUILD_SEVERITY_ERROR && g.file == STR("C:\\p\\Program.cs") && g.line == 10 && g.column == 17);
    CHECK(g.code == STR("CS1002") && g.message == STR("; expected") && g.project == STR("C:\\p\\App.csproj"));
    CHECK(build_parse_diagnostic(STR("CSC : error CS5001: Program does not contain a static 'Main' method [C:\\p\\App.csproj]"), &g));
    CHECK(g.file == STR("CSC") && g.line == 0 && g.code == STR("CS5001"));
    // The linker, MSBuild and the compiler's command line: no location.
    CHECK(build_parse_diagnostic(STR("LINK : fatal error LNK1104: cannot open file 'a.exe'"), &g));
    CHECK(g.severity == BUILD_SEVERITY_ERROR && g.file == STR("LINK") && g.line == 0 && g.code == STR("LNK1104"));
    CHECK(build_parse_diagnostic(STR("a.obj : error LNK2019: unresolved external symbol f"), &g));
    CHECK(g.file == STR("a.obj") && g.line == 0 && g.code == STR("LNK2019"));
    CHECK(build_parse_diagnostic(STR("MSBUILD : error MSB1009: Project file does not exist."), &g));
    CHECK(g.code == STR("MSB1009") && g.message == STR("Project file does not exist."));
    CHECK(build_parse_diagnostic(STR("cl : Command line warning D9002 : ignoring unknown option '/foo'"), &g));
    CHECK(g.severity == BUILD_SEVERITY_WARNING && g.code == STR("D9002") && g.message == STR("ignoring unknown option '/foo'"));
    CHECK(build_parse_diagnostic(STR("C:\\g\\Game.vcxproj : warning : NMakeBuildCommandLine is not set."), &g));
    CHECK(g.severity == BUILD_SEVERITY_WARNING && g.code.len == 0 && g.file == STR("C:\\g\\Game.vcxproj"));
    CHECK(build_parse_diagnostic(STR("C:\\VS\\Microsoft.CppCommon.targets(254,5): error MSB8066: Custom build exited with code 1. [C:\\a.vcxproj]"), &g));
    CHECK(g.line == 254 && g.column == 5 && g.code == STR("MSB8066"));
    // Clang and GCC.
    CHECK(build_parse_diagnostic(STR("/src/a.c:3:9: error: use of undeclared identifier 'x'"), &g));
    CHECK(g.severity == BUILD_SEVERITY_ERROR && g.file == STR("/src/a.c") && g.line == 3 && g.column == 9);
    CHECK(g.code.len == 0 && g.message == STR("use of undeclared identifier 'x'"));
    CHECK(build_parse_diagnostic(STR("C:\\src\\a.c:7: warning: unused variable 'y' [-Wunused-variable]"), &g));
    CHECK(g.file == STR("C:\\src\\a.c") && g.line == 7 && g.column == 0);
    // CMake.
    CHECK(build_parse_diagnostic(STR("CMake Error at CMakeLists.txt:3 (add_executable):"), &g));
    CHECK(g.severity == BUILD_SEVERITY_ERROR && g.file == STR("CMakeLists.txt") && g.line == 3);
    CHECK(build_parse_diagnostic(STR("CMake Warning (dev) at sub/CMakeLists.txt:5 (project):"), &g));
    CHECK(g.severity == BUILD_SEVERITY_WARNING && g.file == STR("sub/CMakeLists.txt") && g.line == 5);
    // Not diagnostics: notes, ordinary output and the IDE's own lines.
    CHECK(!build_parse_diagnostic(STR("C:\\src\\a.cpp(4): note: see declaration of 'x'"), &g));
    CHECK(!build_parse_diagnostic(STR("  Game.vcxproj -> C:\\out\\Game.exe"), &g));
    CHECK(!build_parse_diagnostic(STR("------ Build started: Project: Game, Configuration: Debug x64 ------"), &g));
    CHECK(!build_parse_diagnostic(STR("========== Build failed: 1 error, 0 warnings (0.1 s) =========="), &g));
    CHECK(!build_parse_diagnostic(STR("arg: -p:Configuration=Debug"), &g));
    CHECK(!build_parse_diagnostic(STR("Time Elapsed 00:00:01.23"), &g));
    CHECK(!build_parse_diagnostic(STR(""), &g));
    CHECK(!build_parse_diagnostic(STR(": : : error"), &g));
    CHECK(!build_parse_diagnostic(STR("a.cpp(99999999999999): error C1: x"), &g) || g.line == 0);
    CHECK(!build_parse_diagnostic(STR("x: error x y z: w"), &g));

    // The table keeps each diagnostic once, in order; relative files are
    // relative to the folder the build ran in.
    static u8 block[MB(2)];
    Arena arena, scratch;
    arena_init(&arena, block, MB(1) + KB(512), "diagnostics");
    arena_init(&scratch, block + MB(1) + KB(512), KB(512), "diagnostics scratch");
    CHECK(build_diagnostics_memory_required() <= MB(1) + KB(512));
    static BuildDiagnostics d;
    CHECK(build_diagnostics_init(&d, &arena));
    String base = STR("C:\\src\\Game");
    CHECK(build_parse_diagnostic(STR("..\\Engine\\b.h(7): warning C4244: conversion [C:\\src\\Game\\Game.vcxproj]"), &g));
    CHECK(build_diagnostics_add(&d, &scratch, &g, base));
    CHECK(!build_diagnostics_add(&d, &scratch, &g, base));   // the header again, from the next source file
    CHECK(build_parse_diagnostic(STR("LINK : fatal error LNK1104: cannot open file 'a.exe'"), &g));
    CHECK(build_diagnostics_add(&d, &scratch, &g, base));
    CHECK(build_diagnostics_count(&d) == 2);
    CHECK(path_eq(build_diagnostic_file(&d, &d.items[0]), STR("C:\\src\\Engine\\b.h")));
    CHECK(build_diagnostic_project(&d, &d.items[0]) == STR("C:\\src\\Game\\Game.vcxproj"));
    CHECK(build_diagnostic_file(&d, &d.items[1]) == STR("LINK"));   // no location: as written
    // Full is not fatal: what does not fit is counted.
    char text[64];
    for (u32 i = 0; i < BUILD_DIAGNOSTICS_CAPACITY + 10; ++i) {
        int n = snprintf(text, sizeof(text), "a.cpp(%u): error C1: e", i + 1);
        CHECK(build_parse_diagnostic(str_make(text, (u32)n), &g));
        build_diagnostics_add(&d, &scratch, &g, base);
    }
    CHECK(build_diagnostics_count(&d) == BUILD_DIAGNOSTICS_CAPACITY && d.dropped == 12);
    build_diagnostics_clear(&d);
    CHECK(build_diagnostics_count(&d) == 0 && d.dropped == 0);
    CHECK(build_parse_diagnostic(STR("a.cpp(1): error C1: e"), &g) && build_diagnostics_add(&d, &scratch, &g, base));

    // The Output panel's double click.
    String file = str_make("", 0);
    u32 line = 0, column = 0;
    CHECK(build_diagnostic_location(&scratch, STR("1>..\\a.cpp(5,2): error C2143: syntax error"), base, &file, &line, &column));
    CHECK(path_eq(file, STR("C:\\src\\a.cpp")) && line == 5 && column == 2);
    CHECK(!build_diagnostic_location(&scratch, STR("LINK : fatal error LNK1104: x"), base, &file, &line, &column));
    CHECK(!build_diagnostic_location(&scratch, STR("Build succeeded."), base, &file, &line, &column));
}

// Like Visual Studio, projects that need a NuGet restore get one before
// they build (an SDK-style project without obj/project.assets.json fails
// with NETSDK1004); other projects do not pay for it.
static u32 test_find_project(const Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static b32 test_build_restores(const Solution* sol, u32 project, u32 action, b32 query) {
    BuildRequest request;
    if (!build_request_init(&request, sol, project, 0, action)) return 0;
    static char command[8192];
    u32 length = 0;
    if (!build_msbuild_arguments(&request, query, command, &length, sizeof(command))) return 0;
    return str_find(str_make(command, length), STR("-restore"), 0) != INVALID_INDEX;
}

static void test_build_restores_nuget_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Solution sol;
    CHECK(solution_load(&memory, data_path(&memory.permanent, "Sample/Sample.sln"), test_capacity(), &sol));
    u32 app = test_find_project(&sol, "App");         // SDK-style
    u32 legacy = test_find_project(&sol, "Legacy");   // .NET Framework style, no packages
    u32 engine = test_find_project(&sol, "Engine");   // C++
    CHECK(app != INVALID_INDEX && legacy != INVALID_INDEX && engine != INVALID_INDEX && sol.config_count > 0);
    if (app != INVALID_INDEX && legacy != INVALID_INDEX && engine != INVALID_INDEX) {
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_BUILD, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_REBUILD, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_CLEAN, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_RUN, 0));
        // Asking for the run properties only evaluates the project.
        CHECK(!test_build_restores(&sol, app, BUILD_ACTION_RUN, 1));
        CHECK(!test_build_restores(&sol, legacy, BUILD_ACTION_BUILD, 0));
        CHECK(!test_build_restores(&sol, engine, BUILD_ACTION_BUILD, 0));
    }
    memory_reset_solution(&memory);

    // A project that is not SDK-style restores when it has PackageReference items.
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_restore_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    CHECK(write_test_file(dir, "Old.sln",
                          "Microsoft Visual Studio Solution File, Format Version 12.00\n"
                          "Project(\"{FAE04EC0-301F-11D3-BF4B-00C04F79EFBC}\") = \"Old\", \"Old.csproj\", \"{A}\"\n"
                          "EndProject\nGlobal\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
                          "Debug|Any CPU = Debug|Any CPU\nEndGlobalSection\nEndGlobal\n"));
    CHECK(write_test_file(dir, "Old.csproj",
                          "<Project ToolsVersion=\"15.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
                          "  <ItemGroup>\n    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\n"
                          "  </ItemGroup>\n</Project>\n"));
    char path[256];
    snprintf(path, sizeof(path), "%s/Old.sln", dir);
    String sln = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    CHECK(solution_load(&memory, sln, test_capacity(), &sol));
    u32 old = test_find_project(&sol, "Old");
    CHECK(old != INVALID_INDEX && !(sol.projects[old].flags & PROJECT_FLAG_SDK_STYLE));
    if (old != INVALID_INDEX) CHECK(test_build_restores(&sol, old, BUILD_ACTION_BUILD, 0));
    remove_test_file(dir, "Old.sln");
    remove_test_file(dir, "Old.csproj");
    test_remove_directory(dir);
    memory_shutdown(&memory);
}

static void test_build_choose_launch(void) {
    Arena arena;
    static u8 buffer[KB(64)];
    arena_init(&arena, buffer, sizeof(buffer), "launch");
    BuildRequest request;
    memset(&request, 0, sizeof(request));
    request.kind = PROJECT_KIND_CPP;
    strcpy(request.project_name, "Game");
#if defined(_WIN32)
    strcpy(request.project_path, "C:\\Work\\Game\\Intermediate\\Game.vcxproj");
    const char* json =
        "{\n  \"Properties\": {\n"
        "    \"LocalDebuggerCommand\": \"$(TargetPath)\",\n"
        "    \"LocalDebuggerCommandArguments\": \"\\\"C:\\\\Work\\\\Game\\\\Game.uproject\\\" -skipcompile\",\n"
        "    \"NMakeOutput\": \"..\\\\Binaries\\\\Win64\\\\GameEditor.exe\",\n"
        "    \"TargetPath\": \"C:\\\\Work\\\\Game\\\\Intermediate\\\\Game.exe\",\n"
        "    \"ConfigurationType\": \"Makefile\",\n"
        "    \"ProjectDir\": \"C:\\\\Work\\\\Game\\\\Intermediate\\\\\",\n"
        "    \"Unrelated\": \"\\u00e9\\ud83d\\ude00\",\n"
        "    \"Count\": 3\n"
        "  }\n}\n";
    const char* program = "C:\\Work\\Game\\Binaries\\Win64\\GameEditor.exe";
    const char* dir = "C:\\Work\\Game\\Intermediate";
#else
    strcpy(request.project_path, "/work/Game/Intermediate/Game.vcxproj");
    const char* json =
        "MSBUILD : warning MSB4011: noise before the JSON\n"
        "{\n  \"Properties\": {\n"
        "    \"LocalDebuggerCommand\": \"$(TargetPath)\",\n"
        "    \"LocalDebuggerCommandArguments\": \"\\\"/work/Game/Game.uproject\\\" -skipcompile\",\n"
        "    \"NMakeOutput\": \"../Binaries/Win64/GameEditor.exe\",\n"
        "    \"TargetPath\": \"/work/Game/Intermediate/Game.exe\",\n"
        "    \"ConfigurationType\": \"Makefile\",\n"
        "    \"ProjectDir\": \"/work/Game/Intermediate/\",\n"
        "    \"Unrelated\": \"\\u00e9\\ud83d\\ude00\",\n"
        "    \"Count\": 3\n"
        "  }\n}\n";
    const char* program = "/work/Game/Binaries/Win64/GameEditor.exe";
    const char* dir = "/work/Game/Intermediate";
#endif
    BuildRunProperties p;
    CHECK(build_parse_properties(&arena, str_cstr(json), &p));
    CHECK(p.values[BUILD_PROP_CONFIGURATION_TYPE] == STR("Makefile"));
    CHECK(p.values[BUILD_PROP_RUN_COMMAND].len == 0);
    BuildLaunch launch;
    String error;
    // An unexpanded command falls back to the NMake output (relative to the
    // project directory); the working directory defaults to the project's.
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == str_cstr(program));
    CHECK(str_ends_with_nocase(launch.arguments, STR("Game.uproject\" -skipcompile")));
    CHECK(launch.working_dir == str_cstr(dir));
    // An explicit command and directory win.
#if defined(_WIN32)
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("C:\\Engine\\UnrealEditor.exe");
    p.values[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY] = STR("C:\\Engine\\");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("C:\\Engine\\UnrealEditor.exe") && launch.working_dir == STR("C:\\Engine"));
#else
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("/engine/UnrealEditor.exe");
    p.values[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY] = STR("/engine/");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("/engine/UnrealEditor.exe") && launch.working_dir == STR("/engine"));
#endif
    // Libraries are not programs.
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("");
    p.values[BUILD_PROP_NMAKE_OUTPUT] = STR("");
    p.values[BUILD_PROP_CONFIGURATION_TYPE] = STR("StaticLibrary");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("static library"), 0) != INVALID_INDEX);
    p.values[BUILD_PROP_CONFIGURATION_TYPE] = STR("Application");
    p.values[BUILD_PROP_TARGET_PATH] = STR("out/Game.lib");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("Game.lib"), 0) != INVALID_INDEX);

    // .NET: StartProgram (StartAction Program), then RunCommand, then the target.
    request.kind = PROJECT_KIND_CSHARP;
    memset(&p, 0, sizeof(p));
    p.values[BUILD_PROP_RUN_COMMAND] = STR("dotnet");
    p.values[BUILD_PROP_RUN_ARGUMENTS] = STR("exec \"bin/App.dll\"");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("dotnet") && launch.arguments == STR("exec \"bin/App.dll\""));
    p.values[BUILD_PROP_START_ACTION] = STR("Program");
    p.values[BUILD_PROP_START_PROGRAM] = STR("tools/host.exe");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error) && str_ends_with_nocase(launch.program, STR("host.exe")));
    CHECK(path_is_absolute(launch.program) && path_is_absolute(launch.working_dir));
    memset(&p, 0, sizeof(p));
    p.values[BUILD_PROP_OUTPUT_TYPE] = STR("Library");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("class library"), 0) != INVALID_INDEX);
    memset(&p, 0, sizeof(p));
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && error.len);
    // Not the JSON MSBuild prints for -getProperty.
    CHECK(!build_parse_properties(&arena, STR("MSBUILD : error MSB1001: Unknown switch."), &p));
    CHECK(!build_parse_properties(&arena, STR("{\"Properties\": {\"TargetPath\": \"unterminated"), &p));

    // Console programs are told apart by the PE header's subsystem.
    static u8 pe[512];
    memset(pe, 0, sizeof(pe));
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3C] = 0x80;
    memcpy(pe + 0x80, "PE\0\0", 4);
    pe[0x80 + 4 + 20 + 68] = 3;
    CHECK(build_is_console_program(str_make((const char*)pe, sizeof(pe))));
    pe[0x80 + 4 + 20 + 68] = 2;   // Windows GUI
    CHECK(!build_is_console_program(str_make((const char*)pe, sizeof(pe))));
    CHECK(!build_is_console_program(str_make((const char*)pe, 0x90)));
    CHECK(!build_is_console_program(STR("#!/bin/sh\n")));
}

// The test executable stands in for MSBuild (and for the program it builds),
// so the runner's processes, output and results are tested for real.
static String g_self;

static void fake_json_string(FILE* out, const char* text) {
    fputc('"', out);
    for (const char* c = text; *c; ++c) {
        if (*c == '"' || *c == '\\') fputc('\\', out);
        fputc(*c, out);
    }
    fputc('"', out);
}

static int fake_msbuild(int argc, char** argv) {
    const char* configuration = "";
    b32 query = 0;
    for (int i = 2; i < argc; ++i) {
        if (strncmp(argv[i], "-p:Configuration=", 17) == 0) configuration = argv[i] + 17;
        if (strncmp(argv[i], "-getProperty:", 13) == 0) query = 1;
    }
    if (query) {
        // What to start: this executable again, writing the marker file.
        char arguments[1024];
        snprintf(arguments, sizeof(arguments), "--fake-program \"%s.ran\"", argv[2]);
        printf("{\n  \"Properties\": {\n    \"LocalDebuggerCommand\": ");
        fake_json_string(stdout, argv[0]);
        printf(",\n    \"LocalDebuggerCommandArguments\": ");
        fake_json_string(stdout, arguments);
        printf(",\n    \"TargetPath\": \"\"\n  }\n}\n");
        return 0;
    }
    for (int i = 2; i < argc; ++i) printf("arg: %s\n", argv[i]);
    fflush(stdout);
    if (strcmp(configuration, "Slow") == 0) {
        for (u32 i = 0; i < 600; ++i) platform_sleep_ms(100);
        return 0;
    }
    if (strcmp(configuration, "Broken") == 0) {
        printf("C:\\src\\a.cpp(3): error C2065: 'y': undeclared identifier\r\n");
        fprintf(stderr, "a.cpp(9): warning C4100: unreferenced parameter\n");
        return 1;
    }
    printf("  Test.vcxproj -> built\r\n");
    return 0;
}

// An NMake command line: "--fake-nmake ACTION CONFIGURATION".
static int fake_nmake(int argc, char** argv) {
    if (argc < 4) return 2;
    printf("nmake: %s %s\n", argv[2], argv[3]);
    if (strcmp(argv[3], "Broken") == 0) {
        // An error fails the build even when the exit code says success.
        printf("Game.cpp(3): error C2065: 'y': undeclared identifier\n");
        return 0;
    }
    return strcmp(argv[3], "Exit") == 0 ? 3 : 0;
}

// Stands in for raddbg: `--auto_run program arguments...` runs the
// program's fake_program in-process, then stays up like a debugger would.
static int fake_program(int argc, char** argv);
static int fake_raddbg(int argc, char** argv) {
    if (argc < 4 || strcmp(argv[2], "--auto_run") != 0) return 4;
    int code = fake_program(argc - 3, argv + 3);
    if (code != 0) return code;
    for (u32 i = 0; i < 300; ++i) platform_sleep_ms(100);
    return 0;
}

static int fake_program(int argc, char** argv) {
    if (argc < 3) return 2;
    FILE* file = fopen(argv[2], "wb");
    if (!file) return 3;
    fputs("ran", file);
    fclose(file);
    return 0;
}

struct RunnerOutput {
    char text[KB(64)];
    u32  length;
};

// Waits (draining the output) until the runner finishes.
static b32 runner_wait(BuildRunner* r, RunnerOutput* out) {
    for (u32 i = 0; i < 3000; ++i) {
        b32 busy = build_runner_busy(r);
        u32 room = (u32)sizeof(out->text) - 1 - out->length;
        out->length += build_runner_read(r, out->text + out->length, room);
        out->text[out->length] = 0;
        if (!busy) {
            out->length += build_runner_read(r, out->text + out->length, (u32)sizeof(out->text) - 1 - out->length);
            out->text[out->length] = 0;
            return 1;
        }
        platform_sleep_ms(10);
    }
    return 0;
}

static volatile u32 g_runner_notifications;

static void runner_notified(void* user) {
    (void)user;
    atomic_add_u32(&g_runner_notifications, 1);
}

static void test_build_runner(void) {
    if (g_self.len == 0) return;
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin runner test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    snprintf(path, sizeof(path), "%s/Test.vcxproj", dir);
    String project_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Test.sln", dir);
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));

    static BuildRunner runner;
    static u8 block[MB(40)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    CHECK(build_runner_memory_required() <= sizeof(block));
    char override_command[1024];
    u32 length = 0;
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), g_self));
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), STR("--fake-msbuild")));
    if (!build_runner_init(&runner, &arena, str_make(override_command, length), STR(""), runner_notified, 0)) {
        CHECK(!"runner init");
        memory_shutdown(&memory);
        return;
    }
    static BuildRequest request;
    memset(&request, 0, sizeof(request));
    request.action = BUILD_ACTION_BUILD;
    request.kind = PROJECT_KIND_CPP;
    strcpy(request.project_name, "Test");
    memcpy(request.project_path, project_path.data, project_path.len);
    memcpy(request.solution_path, solution_path.data, solution_path.len);
    strcpy(request.configuration, "Debug Editor");
    strcpy(request.platform, "x64");

    static RunnerOutput out;
    // A build: MSBuild gets the arguments intact (spaces and all).
    out.length = 0;
    u32 notified = atomic_load_u32(&g_runner_notifications);
    CHECK(build_runner_start(&runner, &request));
    CHECK(!build_runner_start(&runner, &request));   // one at a time
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.errors == 0);
    CHECK(atomic_load_u32(&g_runner_notifications) > notified);
    String text = str_make(out.text, out.length);
    CHECK(str_starts_with(text, STR("------ Build started: Project: Test, Configuration: Debug Editor x64 ------")));
    CHECK(str_find(text, STR("arg: -p:Configuration=Debug Editor"), 0) != INVALID_INDEX);
    CHECK(str_find(text, project_path, 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("Test.vcxproj -> built"), 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("========== Build succeeded"), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build succeeded")));

    // A failed build counts errors and warnings from both streams.
    strcpy(request.configuration, "Broken");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 1 && runner.warnings == 1);
    CHECK(str_find(str_make(out.text, out.length), STR("error C2065"), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build failed: 1 error, 1 warning")));
    // The Error List gets both (the streams arrive in either order); a
    // relative file is relative to the project's folder.
    {
        BuildDiagnostics* d = &runner.diagnostics;
        CHECK(build_diagnostics_count(d) == 2 && d->dropped == 0);
        if (build_diagnostics_count(d) == 2) {
            u32 first_error = d->items[0].severity == BUILD_SEVERITY_ERROR ? 0u : 1u;
            const BuildDiagnostic* e = &d->items[first_error];
            const BuildDiagnostic* w = &d->items[1 - first_error];
            CHECK(e->severity == BUILD_SEVERITY_ERROR && e->line == 3 && e->column == 0);
            CHECK(build_diagnostic_code(d, e) == STR("C2065"));
            CHECK(build_diagnostic_message(d, e) == STR("'y': undeclared identifier"));
            CHECK(build_diagnostic_file(d, e) == STR("C:\\src\\a.cpp"));
            CHECK(w->severity == BUILD_SEVERITY_WARNING && w->line == 9);
            String expected = path_join_normalize(&memory.permanent, path_directory(project_path), STR("a.cpp"), PATH_SEP);
            CHECK(path_eq(build_diagnostic_file(d, w), expected));
        }
    }

    // Cancelling ends MSBuild (and what it started) at once.
    strcpy(request.configuration, "Slow");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    for (u32 i = 0; i < 500 && str_find(str_make(out.text, out.length), STR("arg: -p:Configuration=Slow"), 0) == INVALID_INDEX; ++i) {
        out.length += build_runner_read(&runner, out.text + out.length, (u32)sizeof(out.text) - 1 - out.length);
        platform_sleep_ms(10);
    }
    CHECK(build_runner_busy(&runner));
    u64 cancel_start = platform_ticks();
    build_runner_cancel(&runner);
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_CANCELLED);
    CHECK(platform_ticks_to_ms(platform_ticks() - cancel_start) < 5000.0);

    // Start: build, ask MSBuild what to run and run it.
    request.action = BUILD_ACTION_RUN;
    strcpy(request.configuration, "Debug");
    char marker[BUILD_PATH_CAPACITY + 8];
    snprintf(marker, sizeof(marker), "%s.ran", request.project_path);
    platform_delete_file(&memory.scratch, str_cstr(marker));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("Starting "), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Started ")));
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    // The program (a console program waits for a key on Windows) stops on request.
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_program_running(&runner));
    CHECK(!build_runner_debugger_running(&runner));   // Start runs the program itself
    platform_delete_file(&memory.scratch, str_cstr(marker));

    // Start Debugging: the debugger runs the program (see fake_raddbg).
    request.action = BUILD_ACTION_DEBUG;
    length = 0;
    CHECK(platform_append_argument(request.debugger, &length, sizeof(request.debugger), g_self));
    CHECK(platform_append_argument(request.debugger, &length, sizeof(request.debugger), STR("--fake-raddbg")));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("--fake-raddbg"), 0) != INVALID_INDEX);
    CHECK(str_find(str_make(out.text, out.length), STR("--auto_run"), 0) != INVALID_INDEX);
    CHECK(str_find(str_cstr(runner.message), STR(" in raddbg"), 0) != INVALID_INDEX);
    ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    CHECK(build_runner_debugger_running(&runner));
    // Stop ends the debugger and the program with it.
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_debugger_running(&runner));
    platform_delete_file(&memory.scratch, str_cstr(marker));

    build_runner_shutdown(&runner);
    memory_shutdown(&memory);
    test_remove_directory(dir);
}

// raddbg's text commands, and the framing its later builds put around them.
static void test_debugger_packets(void) {
    char text[DEBUGGER_TEXT_CAPACITY];
    u32 size = debugger_location_text(text, sizeof(text), STR("find_code_location"),
                                      STR("C:\\Game Dir\\Source\\Main.cpp"), 42, 7);
    CHECK(str_make(text, size) == STR("find_code_location C:\\Game Dir\\Source\\Main.cpp:42:7"));
    // Breakpoints take a line without a column; lines are 1-based.
    size = debugger_location_text(text, sizeof(text), STR("toggle_breakpoint"), STR("/src/a.c"), 9, 0);
    CHECK(str_make(text, size) == STR("toggle_breakpoint /src/a.c:9"));
    size = debugger_location_text(text, sizeof(text), STR("find_code_location"), STR("/src/a.c"), 0, 1);
    CHECK(str_make(text, size) == STR("find_code_location /src/a.c:1:1"));
    // raddbg splits commands at ';' and words at spaces: such paths are not sent.
    String verb = STR("find_code_location");
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a;b\\c.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a  b\\c.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a\nb.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR(" C:\\a.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR(""), 1, 1) == 0);
    CHECK(debugger_location_text(text, 24, verb, STR("C:\\a.cpp"), 1, 1) == 0);   // does not fit

    char packet[DEBUGGER_PACKET_CAPACITY];
    String command = STR("find_code_location C:\\a.cpp:3:1");
    size = debugger_packet(packet, sizeof(packet), command);
    CHECK(size == DEBUGGER_IPC_HEADER + command.len);
    static const u8 header[] = { 0x00, 0x63, 0x72, 0x72 };   // 0x72726300, little endian
    CHECK(memcmp(packet, header, 4) == 0);
    u64 length = 0;
    CHECK(debugger_packet_header(packet, size, &length) && length == command.len);
    CHECK(str_make(packet + DEBUGGER_IPC_HEADER, size - DEBUGGER_IPC_HEADER) == command);
    CHECK(debugger_packet(packet, 20, command) == 0);
    CHECK(!debugger_packet_header("find_code_location C:", 21, &length));   // bare text is not framed
    CHECK(!debugger_packet_header(packet, 11, &length));

    // raddbg's own sender: `debugger --ipc <text>`, the text one argument.
    char line[512], expected[512];
    u32 n = 0, e = 0;
    CHECK(debugger_ipc_command_line(line, &n, sizeof(line), STR("raddbg"), STR("toggle_breakpoint C:\\a b\\c.cpp:4")));
    strcpy(expected, "raddbg");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--ipc")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("toggle_breakpoint C:\\a b\\c.cpp:4")));
    CHECK(str_make(line, n) == str_make(expected, e));
    CHECK(!debugger_ipc_command_line(line, &n, 16, STR("raddbg"), STR("toggle_breakpoint C:\\a.cpp:4")));

    // The debugger's command line: the prefix as given, --auto_run, the
    // program (quoted as the platform quotes) and its arguments as given.
    n = 0;
    CHECK(debugger_command_line(line, &n, sizeof(line), STR("\"C:\\Tools\\raddbg.exe\""), STR("C:\\Game Dir\\Game.exe"),
                                STR("-log \"a b\"")));
    strcpy(expected, "\"C:\\Tools\\raddbg.exe\"");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--auto_run")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("C:\\Game Dir\\Game.exe")));
    CHECK(str_starts_with(str_make(line, n), str_make(expected, e)) &&
          str_make(line + e, n - e) == STR(" -log \"a b\""));
    n = 0;
    CHECK(debugger_command_line(line, &n, sizeof(line), STR("raddbg"), STR("Game.exe"), STR("")));
    strcpy(expected, "raddbg");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--auto_run")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("Game.exe")));
    CHECK(str_make(line, n) == str_make(expected, e));   // no arguments, nothing after the program
    CHECK(!debugger_command_line(line, &n, 24, STR("raddbg"), STR("Game.exe"), STR("arguments")));
}

static b32 test_write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

// ---------------------------------------------------------------------------
// Rename.

static b32 test_offsets_are(const u32* offsets, u32 count, const u32* expected, u32 expected_count) {
    if (count != expected_count) return 0;
    for (u32 i = 0; i < count; ++i) {
        if (offsets[i] != expected[i]) return 0;
    }
    return 1;
}

static void test_rename_finds_only_references(void) {
    u32 offsets[16];
    b32 truncated = 1;
    // Comments, strings, #include lines and longer identifiers are not references.
    const char* cpp = "#include \"foo.h\"\n"
                      "int foo = 1; // foo\n"
                      "/* foo */ const char* s = \"foo\";\n"
                      "int foobar = foo + Foo + a.foo;\n"
                      "#define BAR foo\n";
    String text = str_cstr(cpp);
    u32 n = symbols_find_identifier(text, SOURCE_C_FAMILY, STR("foo"), offsets, ARRAY_COUNT(offsets), &truncated);
    u32 a = (u32)(strstr(cpp, "int foo") - cpp) + 4;
    u32 b = (u32)(strstr(cpp, "= foo +") - cpp) + 2;
    u32 c = (u32)(strstr(cpp, "a.foo") - cpp) + 2;
    u32 d = (u32)(strstr(cpp, "BAR foo") - cpp) + 4;
    u32 expected[] = { a, b, c, d };
    CHECK(!truncated && test_offsets_are(offsets, n, expected, ARRAY_COUNT(expected)));
    // Every reference the reference scanner reports for the name is found.
    u16 key[64];
    u32 check[64], pos[64];
    u32 refs = symbols_scan_references(text, SOURCE_C_FAMILY, key, check, pos, 64, &truncated);
    u64 h = symbols_identifier_hash("foo", 3);
    u32 same = 0;
    for (u32 i = 0; i < refs; ++i) same += key[i] == reference_key(h) && check[i] == reference_check(h) ? 1u : 0u;
    CHECK(same == n);

    // C#: "@foo" is "foo"; the offset is after the '@'. Interpolation holes are code.
    const char* cs = "var @foo = 1; var s = $\"{foo} foo\"; // foo\n";
    n = symbols_find_identifier(str_cstr(cs), SOURCE_CSHARP, STR("foo"), offsets, ARRAY_COUNT(offsets), &truncated);
    u32 cs_expected[] = { (u32)(strstr(cs, "@foo") - cs) + 1, (u32)(strstr(cs, "{foo}") - cs) + 1 };
    CHECK(test_offsets_are(offsets, n, cs_expected, ARRAY_COUNT(cs_expected)));
    // A keyword is only a reference as a verbatim identifier.
    const char* kw = "class @class { int x = @class.y; }";
    n = symbols_find_identifier(str_cstr(kw), SOURCE_CSHARP, STR("class"), offsets, ARRAY_COUNT(offsets), &truncated);
    CHECK(n == 2 && offsets[0] == 7);
    CHECK(symbols_find_identifier(str_cstr(kw), SOURCE_CSHARP, STR("@class"), offsets, 16, &truncated) == 2);

    // Capacity: the rest is reported as truncated, never written.
    const char* many = "x x x x x";
    offsets[2] = 12345;
    CHECK(symbols_find_identifier(str_cstr(many), SOURCE_C_FAMILY, STR("x"), offsets, 2, &truncated) == 2);
    CHECK(truncated && offsets[2] == 12345);
    // Nothing to find in empty text, with an empty name or no language.
    CHECK(symbols_find_identifier(str_make("", 0), SOURCE_C_FAMILY, STR("x"), offsets, 16, &truncated) == 0);
    CHECK(symbols_find_identifier(str_cstr(many), SOURCE_C_FAMILY, str_make("", 0), offsets, 16, &truncated) == 0);
    CHECK(symbols_find_identifier(str_cstr(many), SOURCE_NONE, STR("x"), offsets, 16, &truncated) == 0);
    // Unterminated comments and literals end the scan without reading past the text.
    const char* broken[] = { "foo /* foo", "foo \"foo", "foo R\"x(foo", "foo '\\", "foo\n#define foo \\" };
    for (u32 i = 0; i < ARRAY_COUNT(broken); ++i) {
        String t = str_cstr(broken[i]);
        CHECK(symbols_find_identifier(t, SOURCE_C_FAMILY, STR("foo"), offsets, 16, &truncated) >= 1);
        CHECK(offsets[0] == 0);
    }
}

static void test_rename_new_names(void) {
    CHECK(rename_name_valid(STR("value"), SOURCE_C_FAMILY));
    CHECK(rename_name_valid(STR("_Value2"), SOURCE_C_FAMILY));
    CHECK(rename_name_valid(STR("na\xC3\xAFve"), SOURCE_C_FAMILY));      // UTF-8 letters
    CHECK(!rename_name_valid(STR("na\xC3"), SOURCE_C_FAMILY));           // broken UTF-8
    CHECK(!rename_name_valid(STR("2value"), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(STR("my value"), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(STR("a-b"), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(str_make("", 0), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(STR("class"), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(STR("foreach"), SOURCE_CSHARP));
    CHECK(rename_name_valid(STR("foreach"), SOURCE_C_FAMILY));            // not a C++ keyword
    char longest[RENAME_MAX_NAME + 2];
    memset(longest, 'a', sizeof(longest));
    CHECK(rename_name_valid(str_make(longest, RENAME_MAX_NAME), SOURCE_C_FAMILY));
    CHECK(!rename_name_valid(str_make(longest, RENAME_MAX_NAME + 1), SOURCE_C_FAMILY));
}

static void test_rename_text(void) {
    u32 offsets[8];
    char out[128];
    u32 length = 0, count = 0;
    String text = STR("int count = 0; // count\ncount++; recount(count);\n");
    CHECK(rename_text(text, SOURCE_C_FAMILY, STR("count"), STR("total"), offsets, 8, out, sizeof(out), &length,
                      &count) == RENAME_OK);
    CHECK(count == 3 && str_make(out, length) == STR("int total = 0; // count\ntotal++; recount(total);\n"));
    // Longer and shorter names.
    CHECK(rename_text(text, SOURCE_C_FAMILY, STR("count"), STR("n"), offsets, 8, out, sizeof(out), &length, &count) ==
          RENAME_OK);
    CHECK(str_make(out, length) == STR("int n = 0; // count\nn++; recount(n);\n"));
    // No reference: nothing written.
    CHECK(rename_text(text, SOURCE_C_FAMILY, STR("missing"), STR("x"), offsets, 8, out, sizeof(out), &length,
                      &count) == RENAME_NONE);
    CHECK(length == 0 && count == 0);
    // Out of room: refused whole.
    CHECK(rename_text(text, SOURCE_C_FAMILY, STR("count"), STR("total"), offsets, 2, out, sizeof(out), &length,
                      &count) == RENAME_TOO_MANY);
    CHECK(rename_text(text, SOURCE_C_FAMILY, STR("count"), STR("a_much_longer_name_than_before"), offsets, 8, out,
                      text.len + 10, &length, &count) == RENAME_TOO_LARGE);
    CHECK(length == 0 && count == 0);
}

static void test_rename_edits_documents_as_one_undo(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "rename editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 256, 32, 64, 4096));
    CHECK(editor_set_text(&e, STR("int foo;\nfoo = foo + 1;\n")));
    editor_set_caret(&e, 11, 11);   // inside the second "foo"
    u32 offsets[8];
    b32 truncated = 0;
    u32 n = symbols_find_identifier(editor_text(&e), SOURCE_C_FAMILY, STR("foo"), offsets, 8, &truncated);
    CHECK(n == 3);
    CHECK(editor_replace_ranges(&e, offsets, n, 3, STR("value")));
    CHECK(editor_is(&e, "int value;\nvalue = value + 1;\n") && editor_lines_ok(&e) && editor_dirty(&e));
    CHECK(e.caret_count == 1 && e.carets[0].head == 16);   // after the renamed reference
    // One undo step restores everything.
    CHECK(editor_undo(&e) && editor_is(&e, "int foo;\nfoo = foo + 1;\n") && !editor_dirty(&e));
    CHECK(editor_redo(&e) && editor_is(&e, "int value;\nvalue = value + 1;\n"));
    CHECK(editor_undo(&e));
    // Overlapping, unsorted or out of range ranges are refused, changing nothing.
    u32 bad_order[] = { 9, 4 };
    u32 overlap[] = { 4, 5 };
    u32 outside[] = { 4, 30 };
    CHECK(!editor_replace_ranges(&e, bad_order, 2, 3, STR("x")));
    CHECK(!editor_replace_ranges(&e, overlap, 2, 3, STR("x")));
    CHECK(!editor_replace_ranges(&e, outside, 2, 3, STR("x")));
    CHECK(editor_is(&e, "int foo;\nfoo = foo + 1;\n") && !editor_dirty(&e));
    // A result that does not fit is refused whole.
    char huge[200];
    memset(huge, 'a', sizeof(huge));
    CHECK(!editor_replace_ranges(&e, offsets, n, 3, str_make(huge, sizeof(huge))));
    CHECK(editor_is(&e, "int foo;\nfoo = foo + 1;\n") && e.overflowed);
    CHECK(editor_replace_ranges(&e, offsets, 0, 3, STR("x")));   // nothing to do
    // A change the undo log cannot hold is refused whole: it could not be put back.
    EditorBuffer few;
    CHECK(editor_init(&few, &arena, 256, 32, 2, 4096));   // 2 records, 3 references
    CHECK(editor_set_text(&few, STR("int foo;\nfoo = foo + 1;\n")));
    CHECK(!editor_replace_ranges(&few, offsets, n, 3, STR("value")));
    CHECK(editor_is(&few, "int foo;\nfoo = foo + 1;\n") && !editor_dirty(&few));
    EditorBuffer small;
    CHECK(editor_init(&small, &arena, 256, 32, 64, 16));   // 3 * (3 + 5) bytes do not fit 16
    CHECK(editor_set_text(&small, STR("int foo;\nfoo = foo + 1;\n")));
    CHECK(!editor_replace_ranges(&small, offsets, n, 3, STR("value")));
    CHECK(editor_is(&small, "int foo;\nfoo = foo + 1;\n") && !editor_dirty(&small));
    CHECK(editor_replace_ranges(&small, offsets, 1, 3, STR("value")) && editor_undo(&small));   // one fits
    CHECK(editor_is(&small, "int foo;\nfoo = foo + 1;\n") && !editor_dirty(&small));
    free(block);
}

static String test_read_text(Arena* arena, Arena* scratch, String path) {
    String contents = str_make("", 0);
    if (!platform_read_file(arena, scratch, path, &contents)) return str_make("", 0);
    return contents;
}

static void test_rename_rewrites_files_on_disk(void) {
    u64 size = renamer_memory_required() + MB(4);
    u8* block = (u8*)malloc(size);
    Arena arena;
    arena_init(&arena, block, size, "renamer");
    u8* scratch_block = (u8*)malloc(MB(1));
    Arena scratch;
    arena_init(&scratch, scratch_block, MB(1), "renamer scratch");
    Renamer* r = (Renamer*)malloc(sizeof(Renamer));
    CHECK(renamer_init(r, &arena, 0, 0));

    char dir[128], path[256];
    snprintf(dir, sizeof(dir), "jooballin_rename_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    const char* names[] = { "a.cpp", "b.h", "c.cs", "none.cpp", "bom.cpp", "utf16.cpp" };
    const char* texts[] = {
        "int widget = 0; // widget\nvoid f() { widget++; }\n",
        "extern int widget;\r\n",
        "class C { int widget; string s = \"widget\"; }\n",
        "int other;\n",
        "\xEF\xBB\xBFwidget = 1;\n",
        "\xFF\xFEw\0i\0",
    };
    String full[ARRAY_COUNT(names)] = {};
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (i == 5) {
            FILE* f = fopen(path, "wb");
            CHECK(f != 0);
            if (f) {
                fwrite(texts[i], 1, 6, f);
                fclose(f);
            }
        } else {
            CHECK(test_write_file(path, texts[i]));
        }
        full[i] = platform_absolute_path(&arena, &scratch, str_cstr(path));
    }
    // One file at a time.
    u32 references = 0;
    b32 renamed = 0;
    CHECK(renamer_rename_file(r, full[0], STR("widget"), STR("gadget"), &references, &renamed) == RENAMER_FAILED_NONE);
    CHECK(renamed && references == 2);
    CHECK(test_read_text(&arena, &scratch, full[0]) == STR("int gadget = 0; // widget\nvoid f() { gadget++; }\n"));
    CHECK(renamer_rename_file(r, full[3], STR("widget"), STR("gadget"), &references, &renamed) == RENAMER_FAILED_NONE);
    CHECK(!renamed && references == 0 && test_read_text(&arena, &scratch, full[3]) == STR("int other;\n"));
    CHECK(renamer_rename_file(r, full[5], STR("widget"), STR("gadget"), &references, &renamed) == RENAMER_FAILED_TEXT);
    // A file several times the staging buffer: every reference across the
    // pieces it is written in is renamed, and the text between them is kept.
    {
        const u32 lines = 20000;
        char* big = (char*)malloc((u64)lines * 24 + 1);
        char* want = (char*)malloc((u64)lines * 32 + 1);
        u32 big_len = 0, want_len = 0;
        for (u32 i = 0; i < lines; ++i) {
            big_len += (u32)snprintf(big + big_len, 24, "x%u = widget;\n", i);
            want_len += (u32)snprintf(want + want_len, 32, "x%u = gadgetry;\n", i);
        }
        snprintf(path, sizeof(path), "%s/big.cpp", dir);
        CHECK(test_write_file(path, big));
        String big_path = platform_absolute_path(&arena, &scratch, str_cstr(path));
        CHECK(big_len > 3 * RENAMER_STAGE_BYTES);
        CHECK(renamer_rename_file(r, big_path, STR("widget"), STR("gadgetry"), &references, &renamed) ==
              RENAMER_FAILED_NONE);
        CHECK(renamed && references == lines);
        CHECK(test_read_text(&arena, &scratch, big_path) == str_make(want, want_len));
        CHECK(platform_delete_file(&scratch, big_path));
        free(big);
        free(want);
    }
    snprintf(path, sizeof(path), "%s/missing.cpp", dir);
    String missing = platform_absolute_path(&arena, &scratch, str_cstr(path));
    CHECK(renamer_rename_file(r, missing, STR("widget"), STR("gadget"), &references, &renamed) == RENAMER_FAILED_READ);

    // A job on the renamer's thread: line breaks and the byte order mark stay.
    CHECK(renamer_begin(r, STR("widget"), STR("gizmo")));
    for (u32 i = 1; i < ARRAY_COUNT(names); ++i) CHECK(renamer_add(r, full[i]));
    CHECK(renamer_add(r, missing));
    renamer_submit(r);
    RenamerReport report;
    memset(&report, 0, sizeof(report));
    u64 start = platform_ticks();
    for (;;) {
        renamer_report(r, &report);
        if (!report.running || platform_ticks_to_ms(platform_ticks() - start) > 10000) break;
        platform_sleep_ms(1);
    }
    CHECK(!report.running && report.job != 0 && report.files == 6 && report.files_done == 6);
    CHECK(report.files_renamed == 3 && report.references == 3 && report.files_unchanged == 1);
    CHECK(report.files_failed == 2 && report.failure == RENAMER_FAILED_TEXT);
    CHECK(str_cstr(report.failed_path) == full[5]);
    CHECK(str_cstr(report.from) == STR("widget") && str_cstr(report.to) == STR("gizmo"));
    CHECK(test_read_text(&arena, &scratch, full[1]) == STR("extern int gizmo;\r\n"));
    CHECK(test_read_text(&arena, &scratch, full[2]) == STR("class C { int gizmo; string s = \"widget\"; }\n"));
    CHECK(test_read_text(&arena, &scratch, full[4]) == STR("\xEF\xBB\xBFgizmo = 1;\n"));
    // A second job may start once the first ended; bad names are refused.
    CHECK(!renamer_begin(r, STR("gizmo"), str_make("", 0)));
    CHECK(renamer_begin(r, STR("gizmo"), STR("thing")));
    renamer_submit(r);   // no files: ends at once
    renamer_report(r, &report);
    CHECK(!report.running && report.files == 0);
    renamer_shutdown(r);

    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        CHECK(remove(path) == 0);
    }
    test_remove_directory(dir);
    free(r);
    free(scratch_block);
    free(block);
}

// The indexed file `rel` (relative to `dir`), or INVALID_INDEX.
static u32 test_indexed_file(SearchIndex* index, Arena* scratch, String dir, const char* rel) {
    ArenaMark mark = arena_mark(scratch);
    u32 found = strmap_get(&index->file_map, path_join_normalize(scratch, dir, str_cstr(rel), PATH_SEP));
    arena_restore(mark);
    return found;
}

// The indexed file Toggle Header/Source goes to from the file `rel`.
static u32 test_counterpart(SearchIndex* index, Arena* scratch, String dir, const char* rel) {
    ArenaMark mark = arena_mark(scratch);
    u32 found = search_find_counterpart(index, path_join_normalize(scratch, dir, str_cstr(rel), PATH_SEP));
    arena_restore(mark);
    return found;
}

// Toggle Header/Source (Alt+O) goes from a C/C++ source file to its header
// and back: the solution's file of the same name in the same folder first,
// then the nearest one (Unreal's Public/Private folders), whatever the
// solution's size, without the UI thread scanning the solution.
static void test_toggle_header_source_in_solution(void) {
    // Only .h pairs with .cpp and .c.
    CHECK(tree_counterpart_kind(STR("a/b/Widget.h")) == COUNTERPART_HEADER);
    CHECK(tree_counterpart_kind(STR("Widget.H")) == COUNTERPART_HEADER);
    CHECK(tree_counterpart_kind(STR("Widget.cpp")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.CPP")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.c")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.C")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.hpp")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.hh")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.hxx")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.inl")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cc")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cxx")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cs")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("notes.txt")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Makefile")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR(".h")) == COUNTERPART_NONE);

    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    SearchIndex index;
    CHECK(search_init(&index, &f.memory.search, test_search_config()));
    u32 p = solution_add_project(&f.sol, &f.memory, STR("Mod"), STR("Mod.vcxproj"), STR(""), STR(""), INVALID_INDEX);
    String mod = STR("/base/Mod");
    f.sol.projects[p].dir = mod;
    project_parse(&f.sol, &f.memory, p, STR(
        "<Project><ItemGroup>"
        "<ClInclude Include='Public/Widget.h'/><ClCompile Include='Private/Widget.cpp'/>"
        "<ClCompile Include='../Other/Widget.cpp'/>"
        "<ClInclude Include='Foo.h'/><ClCompile Include='Foo.c'/><ClCompile Include='Foo.cpp'/>"
        "<ClInclude Include='Foo.hpp'/><ClCompile Include='FooBar.cpp'/>"
        "<ClInclude Include='Bar.hpp'/><ClCompile Include='Detail/Bar.cpp'/>"
        "<ClInclude Include='Baz.h'/><ClCompile Include='Baz.cc'/>"
        "<ClInclude Include='Plain.h'/><ClCompile Include='Plain.c'/>"
        "<ClInclude Include='MIXED.H'/><ClCompile Include='mixed.CPP'/>"
        "<ClInclude Include='Same/Thing.h'/><ClCompile Include='Same/Deeper/Thing.cpp'/>"
        "<ClCompile Include='Same/Thing.cpp'/><ClCompile Include='Thing.cpp'/>"
        "<ClCompile Include='Tie/Right/Gadget.cpp'/><ClCompile Include='Tie/Left/Gadget.cpp'/>"
        "<ClCompile Include='Lonely.cpp'/><None Include='Notes.txt'/><None Include='Notes.h.txt'/>"
        "</ItemGroup></Project>"));
    CHECK(f.sol.projects[p].load_error.len == 0);
    Tree tree;
    CHECK(tree_build(&tree, &f.sol, &f.memory));
    Arena* scratch = &f.memory.scratch;
#define FILE_OF(rel) test_indexed_file(&index, scratch, mod, rel)
#define PAIR(rel) test_counterpart(&index, scratch, mod, rel)
    // Nothing is known before the solution's files are indexed.
    CHECK(PAIR("Foo.h") == INVALID_INDEX);
    search_index_begin(&index, &tree, &f.sol, STR(""));
    search_index_wait(&index);
    CHECK(FILE_OF("Foo.cpp") != INVALID_INDEX && FILE_OF("Public/Widget.h") != INVALID_INDEX);
    // Both ways, in the same folder; .cpp before .c.
    CHECK(PAIR("Foo.h") == FILE_OF("Foo.cpp"));
    CHECK(PAIR("Foo.cpp") == FILE_OF("Foo.h"));
    CHECK(PAIR("Foo.c") == FILE_OF("Foo.h"));
    CHECK(PAIR("Plain.h") == FILE_OF("Plain.c"));
    CHECK(PAIR("Plain.c") == FILE_OF("Plain.h"));
    // Other extensions do not pair, either way.
    CHECK(PAIR("Foo.hpp") == INVALID_INDEX);
    CHECK(PAIR("Bar.hpp") == INVALID_INDEX);
    CHECK(PAIR("Detail/Bar.cpp") == INVALID_INDEX);
    CHECK(PAIR("Baz.h") == INVALID_INDEX);
    CHECK(PAIR("Baz.cc") == INVALID_INDEX);
    CHECK(PAIR("FooBar.cpp") == INVALID_INDEX);   // the whole name pairs, not a prefix
    // Public/Private: the sibling folder beats another module's file.
    CHECK(PAIR("Public/Widget.h") == FILE_OF("Private/Widget.cpp"));
    CHECK(PAIR("Private/Widget.cpp") == FILE_OF("Public/Widget.h"));
    CHECK(PAIR("../Other/Widget.cpp") == FILE_OF("Public/Widget.h"));
    // Names and extensions ignore case.
    CHECK(PAIR("MIXED.H") == FILE_OF("mixed.CPP"));
    CHECK(PAIR("mixed.CPP") == FILE_OF("MIXED.H"));
    // The same folder beats one below it and one above it.
    CHECK(PAIR("Same/Thing.h") == FILE_OF("Same/Thing.cpp"));
    CHECK(PAIR("Same/Deeper/Thing.cpp") == FILE_OF("Same/Thing.h"));
    CHECK(PAIR("Thing.cpp") == FILE_OF("Same/Thing.h"));
    // Equally near files: solution order decides.
    u32 right = FILE_OF("Tie/Right/Gadget.cpp"), left = FILE_OF("Tie/Left/Gadget.cpp");
    CHECK(right != INVALID_INDEX && left != INVALID_INDEX && PAIR("Tie/Gadget.h") == MIN(right, left));
    CHECK(PAIR("Lonely.cpp") == INVALID_INDEX);
    CHECK(PAIR("Notes.txt") == INVALID_INDEX);
    CHECK(PAIR("Notes.h") == INVALID_INDEX);
    // A file outside the solution still finds its counterpart in it.
    CHECK(PAIR("Unlisted/Foo.h") == FILE_OF("Foo.cpp"));
    // The files are gone with the solution.
    search_index_clear(&index);
    CHECK(PAIR("Foo.h") == INVALID_INDEX);
#undef PAIR
#undef FILE_OF
    search_shutdown(&index);
    memory_shutdown(&f.memory);
}

static u32 g_counterpart_notified;

static void test_counterpart_notify(void* user) {
    atomic_add_u32((volatile u32*)user, 1);
}

// Waits (up to 5 s) for the answer to `request`.
static b32 test_counterpart_answer(CounterpartFinder* finder, u32 request, char* out, u32 capacity, u32* length) {
    for (u32 i = 0; i < 5000; ++i) {
        if (counterpart_finder_answer(finder, request, out, capacity, length)) return 1;
        platform_sleep_ms(1);
    }
    return 0;
}

// Toggle Header/Source also finds the counterpart next to the file on disk,
// on a thread of its own so the UI thread never waits on the disk.
static void test_toggle_header_source_on_disk(void) {
    char root[160], path[260], expected[260];
    snprintf(root, sizeof(root), "jooballin_counterpart_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(root));
    const char* disk_files[] = { "a.h", "a.hpp", "a.cpp", "b.cpp", "b.hpp", "c.H", "d.c", "d.h", "e.h", "e.cc" };
    for (u32 i = 0; i < ARRAY_COUNT(disk_files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, disk_files[i]);
        CHECK(test_write_file(path, "// test\n"));
    }
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arena = &memory.scratch;
    String out;
    snprintf(path, sizeof(path), "%s/a.h", root);
    snprintf(expected, sizeof(expected), "%s/a.cpp", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    snprintf(expected, sizeof(expected), "%s/a.h", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/d.h", root);
    snprintf(expected, sizeof(expected), "%s/d.c", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/d.c", root);
    snprintf(expected, sizeof(expected), "%s/d.h", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    // Other extensions do not pair: b.hpp is no header, e.cc no source file.
    snprintf(path, sizeof(path), "%s/b.cpp", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out.len == 0);
    snprintf(path, sizeof(path), "%s/a.hpp", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));
    snprintf(path, sizeof(path), "%s/e.h", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));
    snprintf(path, sizeof(path), "%s/notes.txt", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));

    // The thread: post, then read the answer once it is in.
    CounterpartFinder finder;
    memset(&finder, 0, sizeof(finder));
    CHECK(counterpart_finder_post(&finder, STR("x.h")) == 0);   // not started
    CHECK(counterpart_finder_init(&finder, test_counterpart_notify, &g_counterpart_notified));
    char answer[COUNTERPART_PATH_CAPACITY];
    u32 length = 0;
    snprintf(path, sizeof(path), "%s/a.h", root);
    snprintf(expected, sizeof(expected), "%s/a.cpp", root);
    u32 request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(request != 0);
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length));
    CHECK(str_make(answer, length) == str_cstr(expected) && answer[length] == 0);
    CHECK(atomic_load_u32(&g_counterpart_notified) >= 1);
    // Nothing pairs with it: answered, empty.
    snprintf(path, sizeof(path), "%s/b.cpp", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length) && length == 0);
    // A newer request replaces the one in flight: only its answer is given.
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    snprintf(expected, sizeof(expected), "%s/a.h", root);
    u32 older = counterpart_finder_post(&finder, str_cstr(path));
    snprintf(path, sizeof(path), "%s/c.cpp", root);
    snprintf(expected, sizeof(expected), "%s/c.H", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(older != request);
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length));
#if defined(_WIN32)
    CHECK(str_eq_nocase(str_make(answer, length), str_cstr(expected)));   // the disk ignores case
#else
    CHECK(length == 0);   // c.h is not c.H on a case-sensitive disk
#endif
    CHECK(!counterpart_finder_answer(&finder, older, answer, sizeof(answer), &length));
    // An answer is only copied where it fits.
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length) && length > 0);
    CHECK(!counterpart_finder_answer(&finder, request, answer, length, &length));
    // Paths that cannot be posted.
    CHECK(counterpart_finder_post(&finder, STR("")) == 0);
    static char long_path[COUNTERPART_PATH_CAPACITY + 2];
    memset(long_path, 'a', sizeof(long_path));
    CHECK(counterpart_finder_post(&finder, str_make(long_path, sizeof(long_path))) == 0);
    counterpart_finder_shutdown(&finder);
    CHECK(counterpart_finder_post(&finder, STR("x.h")) == 0);
    memory_shutdown(&memory);

    for (u32 i = 0; i < ARRAY_COUNT(disk_files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, disk_files[i]);
        CHECK(remove(path) == 0);
    }
    test_remove_directory(root);
}

// ---------------------------------------------------------------------------
// Open tabs kept with the solution (session.h).

#if defined(_WIN32)
#define TEST_SESSION_DIR "C:\\work\\Game"
#define TEST_SESSION_SEP "\\"
#define TEST_SESSION_OTHER "D:\\notes\\todo.txt"
#else
#define TEST_SESSION_DIR "/work/Game"
#define TEST_SESSION_SEP "/"
#define TEST_SESSION_OTHER "/notes/todo.txt"
#endif

// The list written for a solution reads back as the same tabs, with paths in
// the solution's folder kept relative, and what cannot be written is left out.
static void test_session_tabs_round_trip(void) {
    static u8 block[KB(512)];
    static char text[SESSION_TEXT_CAPACITY];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "session");
    String sln = STR(TEST_SESSION_DIR TEST_SESSION_SEP "Game.sln");
    CHECK(session_file_path(&arena, sln) == STR(TEST_SESSION_DIR TEST_SESSION_SEP ".jooballin" TEST_SESSION_SEP "Game.sln.tabs"));
    CHECK(session_file_path(&arena, STR("Game.sln")).len == 0);   // no folder to keep it in

    static SessionTabs tabs, read;
    memset(&tabs, 0, sizeof(tabs));
    tabs.tabs[0].path = STR(TEST_SESSION_DIR TEST_SESSION_SEP "Game.cpp");
    tabs.tabs[0].line = 120;
    tabs.tabs[0].column = 4;
    tabs.tabs[0].top = 100;
    tabs.tabs[1].path = STR(TEST_SESSION_DIR TEST_SESSION_SEP "src" TEST_SESSION_SEP "Widget Parts.h");
    tabs.tabs[1].line = 4000000000u;
    tabs.tabs[2].path = STR(TEST_SESSION_OTHER);
    tabs.count = 3;
    tabs.active = 1;
    u32 length = session_format(sln, &tabs, text, sizeof(text));
    String written = str_make(text, length);
    CHECK(length > 0);
    CHECK(str_starts_with(written, STR("JooballinTabs 1\n")));
    CHECK(str_find(written, STR("active 1\n"), 0) != INVALID_INDEX);
    CHECK(str_find(written, STR("tab 120 4 100 Game.cpp\n"), 0) != INVALID_INDEX);
    CHECK(str_find(written, STR("tab 4000000000 0 0 src" TEST_SESSION_SEP "Widget Parts.h\n"), 0) != INVALID_INDEX);
    CHECK(str_find(written, STR("tab 0 0 0 " TEST_SESSION_OTHER "\n"), 0) != INVALID_INDEX);
    CHECK(session_parse(&arena, sln, written, &read));
    CHECK(read.count == 3 && read.active == 1);
    for (u32 i = 0; i < 3 && read.count == 3; ++i) {
        CHECK(read.tabs[i].path == tabs.tabs[i].path);
        CHECK(read.tabs[i].line == tabs.tabs[i].line && read.tabs[i].column == tabs.tabs[i].column &&
              read.tabs[i].top == tabs.tabs[i].top);
    }
    // The folder moved: the tabs in it move with it.
    String moved = STR(TEST_SESSION_DIR "2" TEST_SESSION_SEP "Game.sln");
    CHECK(session_parse(&arena, moved, written, &read) && read.count == 3);
    CHECK(read.tabs[0].path == STR(TEST_SESSION_DIR "2" TEST_SESSION_SEP "Game.cpp"));
    CHECK(read.tabs[2].path == STR(TEST_SESSION_OTHER));

    // Paths that cannot be written on a line are left out; the active index
    // follows the tabs written.
    tabs.tabs[0].path = STR("bad\npath");
    tabs.tabs[1].path = STR("");
    tabs.active = 2;
    length = session_format(sln, &tabs, text, sizeof(text));
    CHECK(session_parse(&arena, sln, str_make(text, length), &read) && read.count == 1 && read.active == 0);
    CHECK(read.count == 1 && read.tabs[0].path == STR(TEST_SESSION_OTHER));
    // No active tab, no tabs.
    tabs.active = INVALID_INDEX;
    length = session_format(sln, &tabs, text, sizeof(text));
    CHECK(session_parse(&arena, sln, str_make(text, length), &read) && read.count == 1 &&
          read.active == INVALID_INDEX);
    tabs.count = 0;
    length = session_format(sln, &tabs, text, sizeof(text));
    CHECK(str_make(text, length) == STR("JooballinTabs 1\n"));
    CHECK(session_parse(&arena, sln, str_make(text, length), &read) && read.count == 0);
    // What does not fit is not written.
    tabs.tabs[0].path = STR(TEST_SESSION_OTHER);
    tabs.count = 1;
    CHECK(session_format(sln, &tabs, text, 20) == 0);
}

// The list may be damaged or hostile: what does not parse is skipped, never
// read past, and never more than SESSION_MAX_TABS tabs come back.
static void test_session_tabs_survive_damage(void) {
    static u8 block[MB(1)];
    static char text[SESSION_TEXT_CAPACITY];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "session");
    String sln = STR(TEST_SESSION_DIR TEST_SESSION_SEP "Game.sln");
    static SessionTabs read;
    CHECK(!session_parse(&arena, sln, STR(""), &read) && read.count == 0);
    CHECK(!session_parse(&arena, sln, STR("JooballinTabs 2\ntab 0 0 0 a.cpp\n"), &read) && read.count == 0);
    CHECK(!session_parse(&arena, sln, STR("not a list"), &read) && read.count == 0);
    CHECK(!session_parse(&arena, sln, STR("JooballinTabs 1\ntab 0 0 0 \xff\xfe.cpp\n"), &read) && read.count == 0);
    const char* damaged =
        "JooballinTabs 1\r\n"
        "active 9\r\n"
        "tab 1 2\r\n"                       // no path
        "tab 99999999999 0 0 big.cpp\r\n"   // overflows
        "tab -1 0 0 minus.cpp\r\n"
        "tab 1 2 3  space.cpp\r\n"          // a path never starts with a space
        "tab 1x 2 3 x.cpp\r\n"
        "tab 1 2 3 \r\n"
        "tab\r\n"
        "something else\r\n"
        "tab 4 5 6 ok.cpp\r\n"
        "tab 7 8 9 last.cpp";                // no line break at the end
    CHECK(session_parse(&arena, sln, str_cstr(damaged), &read));
    CHECK(read.count == 2 && read.active == INVALID_INDEX);
    if (read.count == 2) {
        CHECK(read.tabs[0].path == STR(TEST_SESSION_DIR TEST_SESSION_SEP "ok.cpp"));
        CHECK(read.tabs[0].line == 4 && read.tabs[0].column == 5 && read.tabs[0].top == 6);
        CHECK(read.tabs[1].path == STR(TEST_SESSION_DIR TEST_SESSION_SEP "last.cpp") && read.tabs[1].top == 9);
    }
    // A solution with no folder cannot make relative paths absolute.
    CHECK(session_parse(&arena, STR("Game.sln"), STR("JooballinTabs 1\ntab 0 0 0 a.cpp\n"), &read) && read.count == 0);
    // More tabs than fit: the first ones are kept.
    u32 length = (u32)snprintf(text, sizeof(text), "JooballinTabs 1\nactive 70\n");
    for (u32 i = 0; i < SESSION_MAX_TABS + 10; ++i) {
        length += (u32)snprintf(text + length, sizeof(text) - length, "tab %u 0 0 f%u.cpp\n", i, i);
    }
    CHECK(session_parse(&arena, sln, str_make(text, length), &read));
    CHECK(read.count == SESSION_MAX_TABS && read.active == INVALID_INDEX && read.tabs[SESSION_MAX_TABS - 1].line == SESSION_MAX_TABS - 1);
    // Random damage after the header never reads out of bounds or makes an
    // empty path.
    u32 seed = 12345;
    for (u32 round = 0; round < 200; ++round) {
        arena_reset(&arena);
        length = (u32)snprintf(text, sizeof(text), "JooballinTabs 1\n");
        u32 extra = 1 + round * 7 % 900;
        for (u32 i = 0; i < extra; ++i) {
            seed = seed * 1664525u + 1013904223u;
            static const char alphabet[] = "tab active 0123456789 \n\r./\\x\t";
            text[length++] = (seed >> 24) % 5 == 0 ? (char)(seed >> 16) : alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
        }
        session_parse(&arena, sln, str_make(text, length), &read);
        CHECK(read.count <= SESSION_MAX_TABS && (read.active == INVALID_INDEX || read.active < read.count));
        for (u32 i = 0; i < read.count; ++i) CHECK(read.tabs[i].path.len > 0);
    }
}

static u32 g_session_notified;

static void test_session_notify(void* user) {
    atomic_add_u32((volatile u32*)user, 1);
}

// Waits (up to 5 s) for the next answer to `request`.
static u32 test_session_take(SessionWorker* w, u32 request, SessionTab* tab, String* text, b32* active) {
    for (u32 i = 0; i < 5000; ++i) {
        u32 result = session_worker_take(w, request, tab, text, active);
        if (result != SESSION_WAIT) return result;
        platform_sleep_ms(1);
    }
    return SESSION_WAIT;
}

static b32 test_session_saved(SessionWorker* w, u32 save) {
    for (u32 i = 0; i < 5000; ++i) {
        if (session_worker_saved(w, save)) return 1;
        platform_sleep_ms(1);
    }
    return 0;
}

// The tabs of a solution are written next to it and read back by a thread
// of their own, one tab at a time; files that can no longer be opened are
// skipped, and a newer restore replaces the one in flight.
static void test_session_worker_saves_and_restores_tabs(void) {
    char root[160], path[260];
    snprintf(root, sizeof(root), "jooballin_session_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(root));
    static u8 block[MB(2)], scratch_block[KB(64)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "session");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String dir = platform_absolute_path(&arena, &scratch, str_cstr(root));
    CHECK(dir.len > 0);
    String sln = str_concat(&arena, dir, STR(PATH_SEP_STR "Game.sln"));
    const char* names[] = { "a.cpp", "b.h", "binary.dat", "big.txt" };
    const char* texts[] = { "int a;\nint b;\n", "struct B;\n", "a\0b", "0123456789012345678901234567890123456789" };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, names[i]);
        FILE* f = fopen(path, "wb");
        CHECK(f != 0);
        if (f) {
            fwrite(texts[i], 1, i == 2 ? 3 : strlen(texts[i]), f);
            fclose(f);
        }
    }

    SessionWorker w;
    memset(&w, 0, sizeof(w));
    CHECK(session_worker_save(&w, sln, STR("x")) == 0);   // not started
    CHECK(session_worker_restore(&w, sln) == 0);
    const u64 max_bytes = 32;   // big.txt is larger
    CHECK(session_worker_memory_required(max_bytes) <= arena_remaining(&arena));
    CHECK(session_worker_init(&w, &arena, max_bytes, test_session_notify, &g_session_notified));

    // Nothing saved yet: no tabs.
    SessionTab tab;
    String text;
    b32 active = 0;
    u32 request = session_worker_restore(&w, sln);
    CHECK(request != 0);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // Save: a.cpp, a missing file, binary data, a file too large, b.h (the
    // active one) and a.cpp again.
    static SessionTabs tabs;
    memset(&tabs, 0, sizeof(tabs));
    const char* tab_names[] = { "a.cpp", "missing.cpp", "binary.dat", "big.txt", "b.h", "a.cpp" };
    for (u32 i = 0; i < ARRAY_COUNT(tab_names); ++i) {
        tabs.tabs[i].path = str_concat3(&arena, dir, STR(PATH_SEP_STR), str_cstr(tab_names[i]));
        tabs.tabs[i].line = i;
        tabs.tabs[i].column = 2 * i;
        tabs.tabs[i].top = 3 * i;
    }
    tabs.count = ARRAY_COUNT(tab_names);
    tabs.active = 4;
    static char list[SESSION_TEXT_CAPACITY];
    u32 length = session_format(sln, &tabs, list, sizeof(list));
    u32 save = session_worker_save(&w, sln, str_make(list, length));
    CHECK(save != 0 && test_session_saved(&w, save));
    String file = session_file_path(&arena, sln);
    CHECK(platform_file_exists(&scratch, file));
    CHECK(atomic_load_u32(&g_session_notified) >= 1);

    // Restore: the tabs that can be opened, in order, one at a time.
    request = session_worker_restore(&w, sln);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_TAB);
    CHECK(tab.path == tabs.tabs[0].path && text == STR("int a;\nint b;\n") && !active);
    CHECK(tab.line == 0 && tab.column == 0 && tab.top == 0);
    // Taken again before asking for the next: the same tab.
    CHECK(session_worker_take(&w, request, &tab, &text, &active) == SESSION_TAB && tab.path == tabs.tabs[0].path);
    session_worker_next(&w);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_TAB);
    CHECK(tab.path == tabs.tabs[4].path && text == STR("struct B;\n") && active);
    CHECK(tab.line == 4 && tab.column == 8 && tab.top == 12);
    session_worker_next(&w);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);
    session_worker_next(&w);
    CHECK(session_worker_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // A newer restore replaces the one in flight: only its tabs are given.
    u32 older = session_worker_restore(&w, sln);
    request = session_worker_restore(&w, sln);
    CHECK(older != request);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_TAB && tab.path == tabs.tabs[0].path);
    CHECK(session_worker_take(&w, older, &tab, &text, &active) == SESSION_WAIT);
    // A cancel drops it.
    session_worker_cancel(&w);
    CHECK(session_worker_take(&w, request, &tab, &text, &active) == SESSION_WAIT);
    platform_sleep_ms(20);
    CHECK(session_worker_take(&w, request, &tab, &text, &active) == SESSION_WAIT);

    // Saves made one after another: the newest is the one on disk.
    tabs.count = 1;
    length = session_format(sln, &tabs, list, sizeof(list));
    session_worker_save(&w, sln, STR("JooballinTabs 1\n"));
    save = session_worker_save(&w, sln, str_make(list, length));
    CHECK(test_session_saved(&w, save));
    request = session_worker_restore(&w, sln);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_TAB && tab.path == tabs.tabs[0].path);
    session_worker_next(&w);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // Many saves in a row, the UI filling slots while the thread writes:
    // the newest is the one on disk.
    for (u32 i = 0; i < 200; ++i) {
        save = session_worker_save(&w, sln, i % 2 ? str_make(list, length) : STR("JooballinTabs 1\n"));
        CHECK(save != 0);
    }
    CHECK(test_session_saved(&w, save));
    request = session_worker_restore(&w, sln);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_TAB && tab.path == tabs.tabs[0].path);
    session_worker_next(&w);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // A save with no tabs deletes the list.
    save = session_worker_save(&w, sln, STR(""));
    CHECK(test_session_saved(&w, save));
    CHECK(!platform_file_exists(&scratch, file));
    request = session_worker_restore(&w, sln);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // A damaged list restores nothing, without failing.
    snprintf(path, sizeof(path), "%s/.jooballin/Game.sln.tabs", root);
    CHECK(test_write_file(path, "JooballinTabs 1\ntab 1 2 3 \n\n\ntab x\n"));
    request = session_worker_restore(&w, sln);
    CHECK(test_session_take(&w, request, &tab, &text, &active) == SESSION_DONE);

    // Paths that cannot be posted.
    static char long_path[SESSION_PATH_CAPACITY + 2];
    memset(long_path, 'a', sizeof(long_path));
    CHECK(session_worker_save(&w, str_make(long_path, sizeof(long_path)), STR("")) == 0);
    CHECK(session_worker_restore(&w, str_make(long_path, sizeof(long_path))) == 0);
    CHECK(session_worker_restore(&w, STR("")) == 0);
    session_worker_shutdown(&w);
    CHECK(session_worker_save(&w, sln, STR("")) == 0);

    CHECK(remove(path) == 0);
    snprintf(path, sizeof(path), "%s/.jooballin", root);
    test_remove_directory(path);
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, names[i]);
        CHECK(remove(path) == 0);
    }
    test_remove_directory(root);
}

// raddbg is looked for next to the IDE, then on PATH.
static void test_debugger_find(void) {
    char root[160], a[200], b[200], exe_a[260], exe_b[260];
    snprintf(root, sizeof(root), "jooballin debugger test %llu", (unsigned long long)platform_ticks());
    snprintf(a, sizeof(a), "%s/ide", root);
    snprintf(b, sizeof(b), "%s/tools dir", root);
    CHECK(test_make_directory(root) && test_make_directory(a) && test_make_directory(b));
    String name = debugger_executable_name();
    snprintf(exe_a, sizeof(exe_a), "%s/%.*s", a, (int)name.len, name.data);
    snprintf(exe_b, sizeof(exe_b), "%s/%.*s", b, (int)name.len, name.data);
    static u8 block[KB(64)], scratch_block[KB(64)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "find");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String abs_a = platform_absolute_path(&arena, &scratch, str_cstr(a));
    String abs_b = platform_absolute_path(&arena, &scratch, str_cstr(b));
#if defined(_WIN32)
    const char* sep = ";";
#else
    const char* sep = ":";
#endif
    // A PATH with an empty entry, a missing directory and a quoted one.
    char path_list[1200];
    snprintf(path_list, sizeof(path_list), "%s%snowhere%s\"%.*s\"", sep, sep, sep, (int)abs_b.len, abs_b.data);
    String found = str_make("", 0);
    CHECK(!debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(test_write_file(exe_b, "x"));
    CHECK(debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(str_starts_with(found, abs_b) && str_ends_with_nocase(found, name));
    // Next to the IDE wins over PATH.
    CHECK(test_write_file(exe_a, "x"));
    CHECK(debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(str_starts_with(found, abs_a) && str_ends_with_nocase(found, name));
    CHECK(remove(exe_a) == 0 && remove(exe_b) == 0);
    test_remove_directory(a);
    test_remove_directory(b);
    test_remove_directory(root);
}

// Takes one command from a connection like a raddbg would: v0.9.29
// (`framed` 0) runs the bare text and answers "done"; later builds
// (`framed` 1) run only a framed packet and answer framed, dropping bare
// text. Returns 1 with the command run (empty when it was dropped). The
// connection stays open: raddbg never closes it.
static b32 test_raddbg_serve(PlatformSocket* c, b32 framed, char* text, u32 capacity, u32* length) {
    *length = 0;
    char data[DEBUGGER_PACKET_CAPACITY];
    u32 got = 0;
    for (u32 i = 0; i < 100 && got < sizeof(data); ++i) {
        b32 closed = 0;
        u32 n = platform_socket_receive(c, data + got, (u32)sizeof(data) - got, 50, &closed);
        got += n;
        u64 size = 0;
        if (debugger_packet_header(data, got, &size) && got >= DEBUGGER_IPC_HEADER + size) break;
        if (closed) return 0;
        if (got && n == 0) break;
    }
    if (!got) return 0;
    u64 size = 0;
    b32 is_framed = debugger_packet_header(data, got, &size);
    String command = str_make("", 0);
    if (is_framed && framed) command = str_make(data + DEBUGGER_IPC_HEADER, (u32)MIN(size, (u64)got - DEBUGGER_IPC_HEADER));
    if (!is_framed && !framed) command = str_make(data, got);
    *length = MIN(command.len, capacity - 1);
    memcpy(text, command.data, *length);
    text[*length] = 0;
    if (framed) {
        char reply[DEBUGGER_PACKET_CAPACITY];
        u32 n = debugger_packet(reply, sizeof(reply), str_make("", 0));
        platform_socket_send(c, reply, n);
    } else {
        platform_socket_send(c, "done", 4);
    }
    return 1;
}

// raddbg runs nothing sent after a connection to it closed, so a session
// must not open another one: none is waiting.
static b32 test_raddbg_no_new_connection(PlatformSocket* listener) {
    PlatformSocket extra;
    if (!platform_socket_accept(listener, &extra, 100)) return 1;
    platform_socket_close(&extra);
    return 0;
}

// Waits for the sync to close the session's connection.
static b32 test_raddbg_hung_up(PlatformSocket* c) {
    for (u32 i = 0; i < 100; ++i) {
        char data[64];
        b32 closed = 0;
        platform_socket_receive(c, data, sizeof(data), 50, &closed);
        if (closed) return 1;
    }
    return 0;
}

static void test_sync_wait(DebuggerSync* sync) {
    for (u32 i = 0; i < 500; ++i) {
        if (atomic_load_u32(&sync->delivered) == atomic_load_u32(&sync->posted) &&
            atomic_load_u32(&sync->toggles_delivered) == atomic_load_u32(&sync->toggles_posted)) {
            return;
        }
        platform_sleep_ms(10);
    }
    CHECK(!"sync delivered");
}

// Stands in for `raddbg --ipc`: `--fake-raddbg-sender LOG --ipc TEXT...`
// appends the text to LOG.
static int fake_raddbg_sender(int argc, char** argv) {
    if (argc < 5 || strcmp(argv[3], "--ipc") != 0) return 4;
    FILE* f = fopen(argv[2], "ab");
    if (!f) return 3;
    for (int i = 4; i < argc; ++i) fprintf(f, i > 4 ? " %s" : "%s", argv[i]);
    fputc('\n', f);
    fclose(f);
    return 0;
}

// The sync thread delivers the newest location and every breakpoint toggle
// in whatever way the running raddbg takes them.
static void test_debugger_sync(void) {
    PlatformSocket listener;
    u16 port = 0;
    if (!platform_socket_listen_local(&listener, 0, &port)) {
        CHECK(!"listen");
        return;
    }
    static DebuggerSync sync;
    if (!debugger_sync_init(&sync, port)) {
        CHECK(!"sync init");
        platform_socket_close(&listener);
        return;
    }
    char text[DEBUGGER_PACKET_CAPACITY];
    u32 length = 0;
    PlatformSocket c;
    // Nothing is sent before a debugger runs.
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(!debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 3));

    // raddbg v0.9.29 takes bare text, every command of the session over one
    // connection.
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:3:1"));
    test_sync_wait(&sync);
    CHECK(sync.transport == DEBUGGER_TRANSPORT_TEXT);
    // The same location again is not sent; a toggle goes before a newer location.
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 12));
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\b.cpp"), 7));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 90, 1));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:12"));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\b.cpp:7"));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:90:1"));
    test_sync_wait(&sync);
    CHECK(test_raddbg_no_new_connection(&listener));
    CHECK(atomic_load_u32(&sync.connections) == 1);
    // The connection ends with the session.
    debugger_sync_enable(&sync, 0, STR(""));
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\b.cpp"), 1, 1));
    CHECK(test_raddbg_hung_up(&c));
    platform_socket_close(&c);

    // A later raddbg drops bare text and answers framed: the session sends
    // framed packets from then on (on the same connection), and shows the
    // current location again.
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(sync.transport == DEBUGGER_TRANSPORT_UNKNOWN);
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 90, 1));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(length == 0);   // the bare text, dropped
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:90:1"));
    test_sync_wait(&sync);
    CHECK(sync.transport == DEBUGGER_TRANSPORT_FRAMED);
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 90));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:90"));
    test_sync_wait(&sync);
    CHECK(test_raddbg_no_new_connection(&listener));
    CHECK(atomic_load_u32(&sync.connections) == 2);
    // A raddbg that closed the connection (it went away) gets a new one,
    // and the command is not lost.
    platform_socket_close(&c);
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 91));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:91"));
    test_sync_wait(&sync);
    debugger_sync_enable(&sync, 0, STR(""));
    debugger_sync_shutdown(&sync);
    platform_socket_close(&c);
    platform_socket_close(&listener);

    // Without a debugger listening the location is retried, not lost...
    PlatformSocket probe;
    CHECK(platform_socket_listen_local(&probe, 0, &port));
    platform_socket_close(&probe);   // a free port nothing listens on
    CHECK(debugger_sync_init(&sync, port));
    sync.sender_after_ms = 60000;
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\c.cpp"), 5, 2));
    for (u32 i = 0; i < 500 && atomic_load_u32(&sync.failures) == 0; ++i) platform_sleep_ms(10);
    CHECK(atomic_load_u32(&sync.failures) > 0 && atomic_load_u32(&sync.delivered) == 0);
    // ...until raddbg starts listening.
    CHECK(platform_socket_listen_local(&listener, port, 0));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\c.cpp:5:2"));
    test_sync_wait(&sync);
    debugger_sync_enable(&sync, 0, STR(""));
    platform_socket_close(&c);
    platform_socket_close(&listener);

    // A raddbg without the port (v0.9.28 and older) gets the commands
    // through its own `raddbg --ipc`.
    if (g_self.len) {
        char log[128];
        snprintf(log, sizeof(log), "jooballin ipc log %llu.txt", (unsigned long long)platform_ticks());
        char prefix[1024];
        u32 n = 0;
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), g_self));
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), STR("--fake-raddbg-sender")));
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), str_cstr(log)));
        sync.sender_after_ms = 0;
        debugger_sync_enable(&sync, 1, str_make(prefix, n));
        CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\my src\\d.cpp"), 8));
        CHECK(debugger_sync_post(&sync, STR("C:\\my src\\d.cpp"), 8, 3));
        test_sync_wait(&sync);
        CHECK(sync.transport == DEBUGGER_TRANSPORT_SENDER);
        static u8 block[KB(16)], scratch_block[KB(16)];
        Arena arena, scratch;
        arena_init(&arena, block, sizeof(block), "log");
        arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
        String contents = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, str_cstr(log), &contents));
        CHECK(contents == STR("toggle_breakpoint C:\\my src\\d.cpp:8\nfind_code_location C:\\my src\\d.cpp:8:3\n"));
        platform_delete_file(&scratch, str_cstr(log));
        debugger_sync_enable(&sync, 0, STR(""));
    }
    debugger_sync_shutdown(&sync);
}

// A missing MSBuild is an error the user can act on, not a hang.
static void test_build_runner_without_msbuild(void) {
    static BuildRunner runner;
    static u8 block[MB(40)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    if (!build_runner_init(&runner, &arena, STR(""), STR(""), 0, 0)) {
        CHECK(!"runner init");
        return;
    }
    static BuildRequest request;
    memset(&request, 0, sizeof(request));
    strcpy(request.project_name, "Test");
    strcpy(request.project_path, "Test.vcxproj");
    strcpy(request.solution_path, "Test.sln");
    static RunnerOutput out;
    out.length = 0;
    // MSBuild is looked for at start-up first.
    CHECK(runner_wait(&runner, &out) && runner.phase == BUILD_PHASE_IDLE);
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
#if !defined(_WIN32)
    CHECK(runner.result == BUILD_RESULT_ERROR && str_find(str_cstr(runner.message), STR("MSBuild was not found"), 0) == 0);
#else
    // A Windows test machine normally has Visual Studio, so only the outcome is checked.
    CHECK(runner.result != BUILD_RESULT_NONE);
#endif
    build_runner_shutdown(&runner);
}

static void test_set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// One arena may hold both the value and the conversion: the value stays.
static void test_platform_environment_one_arena(void) {
    test_set_environment("JOOBALLIN_TEST_VALUE", "C:\\Program Files (x86)");
    static u8 block[KB(4)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "environment");
    String first = str_make("", 0), second = str_make("", 0);
    CHECK(platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &first));
    CHECK(platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &second));
    String joined = str_concat(&arena, first, STR("\\vswhere.exe"));
    CHECK(first == STR("C:\\Program Files (x86)") && second == first);
    CHECK(joined == STR("C:\\Program Files (x86)\\vswhere.exe"));
    test_set_environment("JOOBALLIN_TEST_VALUE", 0);
    CHECK(!platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &first));
}

// A fake Program Files folder with Visual Studio installs in it.
struct TestInstalls {
    char dirs[64][512];   // made, in order
    u32  dir_count;
};

static void test_installs_directory(TestInstalls* t, const char* path) {
    if (test_make_directory(path) && t->dir_count < ARRAY_COUNT(t->dirs)) {
        snprintf(t->dirs[t->dir_count++], sizeof(t->dirs[0]), "%s", path);
    }
}

// Makes <root>/Microsoft Visual Studio/<version>/<edition>, with
// MSBuild/Current/Bin/MSBuild.exe in it when `msbuild` is set. `out` gets
// the absolute path of MSBuild.exe as the search reports it.
static void test_install(TestInstalls* t, String abs_root, const char* root, const char* version,
                         const char* edition, b32 msbuild, char* out, u32 capacity) {
    static const char* const parts[] = { "Microsoft Visual Studio", 0, 0, "MSBuild", "Current", "Bin" };
    char path[512];
    snprintf(path, sizeof(path), "%s", root);
    test_installs_directory(t, path);
    u32 count = msbuild ? ARRAY_COUNT(parts) : 3;
    for (u32 i = 0; i < count; ++i) {
        const char* part = i == 1 ? version : i == 2 ? edition : parts[i];
        size_t used = strlen(path);
        snprintf(path + used, sizeof(path) - used, "/%s", part);
        test_installs_directory(t, path);
    }
    if (!msbuild) return;
    size_t used = strlen(path);
    snprintf(path + used, sizeof(path) - used, "/MSBuild.exe");
    CHECK(test_write_file(path, "x"));
    if (out) {
        snprintf(out, capacity, "%.*s" PATH_SEP_STR "Microsoft Visual Studio" PATH_SEP_STR "%s" PATH_SEP_STR "%s"
                 PATH_SEP_STR "MSBuild" PATH_SEP_STR "Current" PATH_SEP_STR "Bin" PATH_SEP_STR "MSBuild.exe",
                 (int)abs_root.len, abs_root.data, version, edition);
    }
}

static void test_installs_remove(TestInstalls* t) {
    for (u32 i = t->dir_count; i > 0; --i) {
        char file[600];
        snprintf(file, sizeof(file), "%s/MSBuild.exe", t->dirs[i - 1]);
        remove(file);
        test_remove_directory(t->dirs[i - 1]);
    }
    t->dir_count = 0;
}

// Visual Studio's default folders: Visual Studio 2026 ("18") is newer than
// 2022, and a full edition wins over Build Tools and previews.
static void test_find_msbuild_folders(void) {
    static TestInstalls t;
    t.dir_count = 0;
    char dir[160], programs[200], x86[200];
    snprintf(dir, sizeof(dir), "jooballin msbuild test %llu", (unsigned long long)platform_ticks());
    snprintf(programs, sizeof(programs), "%s/Program Files", dir);
    snprintf(x86, sizeof(x86), "%s/Program Files (x86)", dir);
    test_installs_directory(&t, dir);
    static u8 block[KB(64)], scratch_block[KB(256)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "find");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    test_installs_directory(&t, programs);
    test_installs_directory(&t, x86);
    String roots[2] = { platform_absolute_path(&arena, &scratch, str_cstr(programs)),
                        platform_absolute_path(&arena, &scratch, str_cstr(x86)) };
    String found = str_make("", 0);
    CHECK(!build_find_msbuild_in(&arena, &scratch, roots, 2, &found));

    static char vs2022[600], community[600], insiders[600], build_tools[600];
    test_install(&t, roots[0], programs, "2022", "Enterprise", 1, vs2022, sizeof(vs2022));
    test_install(&t, roots[0], programs, "18", "Insiders", 1, insiders, sizeof(insiders));
    test_install(&t, roots[0], programs, "18", "Professional", 0, 0, 0);   // without MSBuild
    test_install(&t, roots[0], programs, "18", "Community", 1, community, sizeof(community));
    test_install(&t, roots[1], x86, "18", "BuildTools", 1, build_tools, sizeof(build_tools));
    test_install(&t, roots[0], programs, "Installer", "resources", 0, 0, 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(community));
    CHECK(remove(community) == 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(build_tools));
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 1, &found) && found == str_cstr(insiders));
    CHECK(remove(insiders) == 0 && remove(build_tools) == 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(vs2022));

    CHECK(build_toolchain_msbuild(build_toolchain_text(&arena, str_cstr(vs2022))) == str_cstr(vs2022));
    CHECK(build_toolchain_msbuild(STR("# msbuild=a\r\n\r\n MSBuild = C:\\VS\\MSBuild.exe \r\n")) ==
          STR("C:\\VS\\MSBuild.exe"));
    CHECK(build_toolchain_msbuild(STR("other=1\n")).len == 0);
    test_installs_remove(&t);
}

static b32 test_runner_located(BuildRunner* r) {
    static RunnerOutput out;
    out.length = 0;
    return runner_wait(r, &out) && atomic_load_u32(&r->phase) == BUILD_PHASE_IDLE;
}

static String test_quoted(Arena* arena, const char* path) {
    char line[1024];
    u32 length = 0;
    if (!platform_append_argument(line, &length, sizeof(line), str_cstr(path))) return str_make("", 0);
    return str_copy(arena, str_make(line, length));
}

// MSBuild is looked for at start-up and kept in the toolchain file; later
// starts use the one kept while it exists.
static void test_build_runner_finds_msbuild(void) {
    static TestInstalls t;
    t.dir_count = 0;
    char dir[160], programs[200], x86[200], toolchain[220];
    snprintf(dir, sizeof(dir), "jooballin toolchain test %llu", (unsigned long long)platform_ticks());
    snprintf(programs, sizeof(programs), "%s/Program Files", dir);
    snprintf(x86, sizeof(x86), "%s/Program Files (x86)", dir);
    snprintf(toolchain, sizeof(toolchain), "%s/toolchain.ini", dir);
    test_installs_directory(&t, dir);
    test_installs_directory(&t, programs);
    test_installs_directory(&t, x86);
    static u8 block[KB(64)], scratch_block[KB(64)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "toolchain");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String abs_programs = platform_absolute_path(&arena, &scratch, str_cstr(programs));
    String abs_x86 = platform_absolute_path(&arena, &scratch, str_cstr(x86));
    String toolchain_path = platform_absolute_path(&arena, &scratch, str_cstr(toolchain));

    // Visual Studio is found where the environment says Program Files is.
    static char saved_programs[1024], saved_x86[1024];
    const char* value = getenv("ProgramFiles");
    b32 had_programs = value != 0;
    snprintf(saved_programs, sizeof(saved_programs), "%s", value ? value : "");
    value = getenv("ProgramFiles(x86)");
    b32 had_x86 = value != 0;
    snprintf(saved_x86, sizeof(saved_x86), "%s", value ? value : "");
    char text[600];
    snprintf(text, sizeof(text), "%.*s", (int)abs_programs.len, abs_programs.data);
    test_set_environment("ProgramFiles", text);
    snprintf(text, sizeof(text), "%.*s", (int)abs_x86.len, abs_x86.data);
    test_set_environment("ProgramFiles(x86)", text);

    static BuildRunner runner;
    static u8 runner_block[MB(40)];
    Arena runner_arena;
    static char vs2022[600], vs2026[600];
    test_install(&t, abs_programs, programs, "2022", "Community", 1, vs2022, sizeof(vs2022));
    test_install(&t, abs_programs, programs, "18", "Community", 1, vs2026, sizeof(vs2026));

    // Found at start-up, newest first, and kept.
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, vs2026));
        String kept = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, toolchain_path, &kept));
        CHECK(build_toolchain_msbuild(kept) == str_cstr(vs2026));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    // The one kept (here chosen by hand) is used while it exists.
    String chosen = build_toolchain_text(&arena, str_cstr(vs2022));
    snprintf(text, sizeof(text), "%.*s", (int)chosen.len, chosen.data);
    CHECK(test_write_file(toolchain, text));
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, vs2022));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    // Gone, it is looked for again; with nothing installed, every build
    // looks again, so an install made meanwhile is used.
    CHECK(remove(vs2022) == 0 && remove(vs2026) == 0);
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(!runner.msbuild_found);
        static char build_tools[600];
        test_install(&t, abs_x86, x86, "18", "BuildTools", 1, build_tools, sizeof(build_tools));
        static BuildRequest request;
        memset(&request, 0, sizeof(request));
        strcpy(request.project_name, "Test");
        strcpy(request.project_path, "Test.vcxproj");
        strcpy(request.solution_path, "Test.sln");
        CHECK(build_runner_start(&runner, &request));
        static RunnerOutput out;
        out.length = 0;
        CHECK(runner_wait(&runner, &out) && runner.phase == BUILD_PHASE_DONE);
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, build_tools));
        String kept = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, toolchain_path, &kept));
        CHECK(build_toolchain_msbuild(kept) == str_cstr(build_tools));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    test_set_environment("ProgramFiles", had_programs ? saved_programs : 0);
    test_set_environment("ProgramFiles(x86)", had_x86 ? saved_x86 : 0);
    remove(toolchain);
    test_installs_remove(&t);
}

static b32 test_write_text(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (!file) return 0;
    b32 ok = fputs(text, file) >= 0;
    return fclose(file) == 0 && ok;
}

static void test_nmake_request(BuildRequest* request, String project, String solution, const char* configuration) {
    memset(request, 0, sizeof(*request));
    request->action = BUILD_ACTION_BUILD;
    request->kind = PROJECT_KIND_CPP;
    strcpy(request->project_name, "Game");
    memcpy(request->project_path, project.data, project.len);
    memcpy(request->solution_path, solution.data, solution.len);
    strcpy(request->configuration, configuration);
    strcpy(request->platform, "x64");
}

// Unreal Engine's projects are Makefile projects: what Build runs is the
// NMake command line of the configuration, found without MSBuild.
static void test_build_nmake_evaluation(void) {
    char dir[160], path[512];
    snprintf(dir, sizeof(dir), "jooballin nmake test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    snprintf(path, sizeof(path), "%s/Engine", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj", dir);
    CHECK(test_write_text(path,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<Project DefaultTargets=\"Build\" ToolsVersion=\"17.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
        "  <ItemGroup Label=\"ProjectConfigurations\">\n"
        "    <ProjectConfiguration Include=\"Development_Editor|x64\"><Configuration>Development_Editor</Configuration>"
        "<Platform>x64</Platform></ProjectConfiguration>\n"
        "  </ItemGroup>\n"
        "  <PropertyGroup Label=\"Globals\">\n"
        "    <Configuration>Ignored</Configuration>\n"
        "    <Flags>-a</Flags>\n"
        "    <Flags>$(Flags) -b</Flags>\n"
        "  </PropertyGroup>\n"
        "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.Default.props\" />\n"
        "  <PropertyGroup Condition=\"'$(Configuration)'=='Development_Editor' or '$(Configuration)'=='Unknown'\" "
        "Label=\"Configuration\">\n"
        "    <ConfigurationType>Makefile</ConfigurationType>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\" Label=\"Configuration\">\n"
        "    <ConfigurationType>Application</ConfigurationType>\n"
        "  </PropertyGroup>\n"
        "  <ImportGroup Label=\"PropertySheets\">\n"
        "    <Import Project=\"..\\..\\Engine\\Build.props\" Condition=\"Exists('..\\..\\Engine\\Build.props') and "
        "!Exists('Missing.props') And Exists('$(MSBuildThisFileDirectory)..')\" />\n"
        "    <Import Project=\"Missing.props\" />\n"
        "  </ImportGroup>\n"
        "  <Choose>\n"
        "    <When Condition=\"'$(Platform)'=='Win32'\"><PropertyGroup><Arch>x86</Arch></PropertyGroup></When>\n"
        "    <When Condition=\" '$(Platform)' == 'X64' \"><PropertyGroup><Arch>x64</Arch></PropertyGroup></When>\n"
        "    <When Condition=\"true\"><PropertyGroup><Arch>second</Arch></PropertyGroup></When>\n"
        "    <Otherwise><PropertyGroup><Arch>other</Arch></PropertyGroup></Otherwise>\n"
        "  </Choose>\n"
        "  <PropertyGroup Condition=\"'$(Undefined)'=='' and ('$(Tools)' &gt;= '17.0' or false)\"><Recent>yes</Recent>"
        "</PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Tools)' &lt; '17.2'\"><Recent>no</Recent></PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Development_Editor|x64'\">\n"
        "    <IncludePath />\n"
        "    <OutDir>$(ProjectDir)..\\..\\Binaries\\</OutDir>\n"
        "    <NMakeBuildCommandLine>$(BuildBatchScript) GameEditor Win64 Development "
        "-Project=&quot;$(SolutionDir)Game.uproject&quot; -architecture=$(Arch) $(Flags)</NMakeBuildCommandLine>\n"
        "    <NMakeCleanCommandLine>$(CleanBatchScript) GameEditor%3B100%25</NMakeCleanCommandLine>\n"
        "    <NMakeOutput>$(OutDir)GameEditor.exe</NMakeOutput>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\">\n"
        "    <NMakeBuildCommandLine>wrong</NMakeBuildCommandLine>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)'=='Unknown'\">\n"
        "    <NMakeBuildCommandLine>$(JooballinNotDefined)\\Build.bat</NMakeBuildCommandLine>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup>\n"
        "    <Unknown>$(JooballinNotDefined)\\x</Unknown>\n"
        "    <Function>$([System.IO.Path]::Combine('a', 'b'))</Function>\n"
        "    <FromEnvironment>$(PATH)</FromEnvironment>\n"
        "    <Unsupported Condition=\"$(Tools.StartsWith('17'))\">yes</Unsupported>\n"
        "    <Multiline>\n      first\n      second\n    </Multiline>\n"
        "  </PropertyGroup>\n"
        "  <ItemGroup><ClCompile Include=\"..\\..\\Source\\Game.cpp\" /></ItemGroup>\n"
        "  <Target Name=\"Build\"><PropertyGroup><NMakeBuildCommandLine>target</NMakeBuildCommandLine></PropertyGroup>"
        "</Target>\n"
        "</Project>\n"));
    snprintf(path, sizeof(path), "%s/Engine/Build.props", dir);
    CHECK(test_write_text(path,
        "<Project>\n  <PropertyGroup>\n    <Tools>17.10</Tools>\n"
        "    <BuildBatchScript>&quot;$(MSBuildThisFileDirectory)Build Scripts\\Build.bat&quot;</BuildBatchScript>\n"
        "    <CleanBatchScript>Clean.bat</CleanBatchScript>\n  </PropertyGroup>\n</Project>\n"));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj.user", dir);
    CHECK(test_write_text(path,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<Project ToolsVersion=\"Current\">\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Development_Editor|x64'\">\n"
        "    <LocalDebuggerCommand>$(TargetPath)</LocalDebuggerCommand>\n"
        "    <LocalDebuggerCommandArguments>&quot;$(SolutionDir)Game.uproject&quot; -skipcompile"
        "</LocalDebuggerCommandArguments>\n"
        "  </PropertyGroup>\n</Project>\n"));

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arena = &memory.files;
    snprintf(path, sizeof(path), "%s", dir);
    String base = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj", dir);
    String project = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Game.sln", dir);
    String solution = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    static BuildRequest request;
    test_nmake_request(&request, project, solution, "Development_Editor");

    static BuildEvaluation e;
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    CHECK(e.files == 3 && !e.truncated);   // the project, the import that exists and the .user file
    String unresolved;
    CHECK(build_evaluation_value(&e, STR("ConfigurationType"), &unresolved) == STR("Makefile") && unresolved.len == 0);
    // Global properties win; values build on earlier ones; the first When that holds is taken.
    CHECK(build_evaluation_value(&e, STR("configuration"), 0) == STR("Development_Editor"));
    CHECK(build_evaluation_value(&e, STR("Flags"), 0) == STR("-a -b"));
    CHECK(build_evaluation_value(&e, STR("Arch"), 0) == STR("x64"));
    CHECK(build_evaluation_value(&e, STR("Recent"), 0) == STR("yes"));   // versions compare by part
    CHECK(build_evaluation_value(&e, STR("IncludePath"), &unresolved).len == 0 && unresolved.len == 0);
    CHECK(build_evaluation_value(&e, STR("Multiline"), 0) == STR("first\n      second"));
    CHECK(build_evaluation_value(&e, STR("FromEnvironment"), &unresolved).len > 0 && unresolved.len == 0);
    // What only MSBuild knows stays, and is reported.
    CHECK(build_evaluation_value(&e, STR("Unknown"), &unresolved) == STR("$(JooballinNotDefined)\\x"));
    CHECK(unresolved == STR("$(JooballinNotDefined)"));
    build_evaluation_value(&e, STR("Function"), &unresolved);
    CHECK(unresolved == STR("$([System.IO.Path]::Combine('a', 'b'))"));
    CHECK(build_evaluation_value(&e, STR("Unsupported"), 0).len == 0);   // a condition not understood is false
    CHECK(build_evaluation_value(&e, STR("Missing"), &unresolved).len == 0 && unresolved.len == 0);

    char expected[2048];
    snprintf(expected, sizeof(expected),
             "\"%.*s" PATH_SEP_STR "Engine" PATH_SEP_STR "Build Scripts\\Build.bat\" GameEditor Win64 Development "
             "-Project=\"%.*s" PATH_SEP_STR "Game.uproject\" -architecture=x64 -a -b",
             (int)base.len, base.data, (int)base.len, base.data);
    BuildNmake nmake;
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(nmake.makefile && nmake.count == 1 && nmake.names[0] == STR("NMakeBuildCommandLine"));
    CHECK(nmake.commands[0] == str_cstr(expected) && nmake.unresolved.len == 0);
    if (nmake.commands[0] != str_cstr(expected)) printf("%.*s\n", (int)nmake.commands[0].len, nmake.commands[0].data);
    build_nmake_commands(&e, BUILD_ACTION_RUN, &nmake);
    CHECK(nmake.count == 1 && nmake.commands[0] == str_cstr(expected));
    build_nmake_commands(&e, BUILD_ACTION_CLEAN, &nmake);
    CHECK(nmake.count == 1 && nmake.commands[0] == STR("Clean.bat GameEditor;100%"));
    // Without its own command line, Rebuild is Clean then Build.
    build_nmake_commands(&e, BUILD_ACTION_REBUILD, &nmake);
    CHECK(nmake.count == 2 && nmake.names[0] == STR("NMakeCleanCommandLine") && nmake.names[1] == STR("NMakeBuildCommandLine"));

    // Start: the NMake output with the .user file's arguments, from the project directory.
    BuildRunProperties properties;
    CHECK(build_evaluation_run_properties(&e, &properties, &unresolved) && unresolved.len == 0);
    BuildLaunch launch;
    String error;
    CHECK(build_choose_launch(arena, &request, &properties, &launch, &error));
    snprintf(expected, sizeof(expected), "%.*s" PATH_SEP_STR "Binaries" PATH_SEP_STR "GameEditor.exe", (int)base.len, base.data);
    CHECK(launch.program == str_cstr(expected));
    snprintf(expected, sizeof(expected), "\"%.*s" PATH_SEP_STR "Game.uproject\" -skipcompile", (int)base.len, base.data);
    CHECK(launch.arguments == str_cstr(expected));
    CHECK(launch.working_dir == path_directory(project));

    // Another configuration of the same project is not a Makefile project.
    arena_reset(arena);
    test_nmake_request(&request, project, solution, "Debug");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(!nmake.makefile && nmake.count == 0);
    // A command line referring to what only MSBuild knows is reported.
    arena_reset(arena);
    test_nmake_request(&request, project, solution, "Unknown");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(nmake.makefile && nmake.unresolved == STR("$(JooballinNotDefined)"));
    CHECK(nmake.unresolved_in == STR("NMakeBuildCommandLine"));
    // A missing or broken project file cannot be evaluated.
    arena_reset(arena);
    snprintf(path, sizeof(path), "%s/Engine/Build.props", dir);
    String props = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    test_nmake_request(&request, props, solution, "Debug");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));   // any MSBuild file is a project
    test_nmake_request(&request, solution, solution, "Debug");
    CHECK(!build_evaluate(&e, arena, &memory.scratch, &request));

    memory_shutdown(&memory);
    const char* files[] = { "Intermediate/ProjectFiles/Game.vcxproj", "Intermediate/ProjectFiles/Game.vcxproj.user",
                            "Engine/Build.props" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        CHECK(remove(path) == 0);
    }
    const char* dirs[] = { "Intermediate/ProjectFiles", "Intermediate", "Engine", "" };
    for (u32 i = 0; i < ARRAY_COUNT(dirs); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, dirs[i]);
        test_remove_directory(path);
    }
}

static void test_build_nmake_scripts(void) {
    static u8 block[KB(16)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "scripts");
    char line[256];
    u32 length = 0;
#if defined(_WIN32)
    CHECK(build_script_text(&arena, STR("first\nsecond\r\nthird")) == STR("chcp 65001>nul\r\nfirst\r\nsecond\r\nthird\r\n"));
    CHECK(build_script_command(STR("C:\\Program Files (x86)\\a b\\s.cmd"), line, &length, sizeof(line)));
    CHECK(strcmp(line, "cmd.exe /Q /D /S /C \"\"C:\\Program Files (x86)\\a b\\s.cmd\"\"") == 0);
#else
    CHECK(build_script_text(&arena, STR("first\nsecond\r\nthird")) == STR("first\nsecond\nthird\n"));
    CHECK(build_script_command(STR("/a b/s.sh"), line, &length, sizeof(line)));
    CHECK(strcmp(line, "'/bin/sh' '/a b/s.sh'") == 0);
#endif
    // Too small a buffer leaves the line as it was.
    u32 before = length;
    CHECK(!build_script_command(STR("/a b/s.sh"), line, &length, 12) && length == before);
}

static void test_count_entry(void* user, String name, b32 is_directory) {
    (void)name;
    (void)is_directory;
    ++*(u32*)user;
}

// Building and starting an NMake project runs its command lines, not MSBuild.
static void test_build_runner_nmake(void) {
    if (g_self.len == 0) return;
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin nmake runner %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    String project = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Game.sln", dir);
    String solution = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    static char xml[8192];
    snprintf(xml, sizeof(xml),
             "<Project>\n  <PropertyGroup>\n    <ConfigurationType>Makefile</ConfigurationType>\n"
             "    <Self>%.*s</Self>\n"
             "    <NMakeBuildCommandLine>&quot;$(Self)&quot; --fake-nmake build $(Configuration)</NMakeBuildCommandLine>\n"
             "    <NMakeCleanCommandLine>&quot;$(Self)&quot; --fake-nmake clean $(Configuration)</NMakeCleanCommandLine>\n"
             "    <NMakeOutput>$(Self)</NMakeOutput>\n"
             "    <LocalDebuggerCommandArguments>--fake-program &quot;$(MSBuildProjectFullPath).ran&quot;"
             "</LocalDebuggerCommandArguments>\n  </PropertyGroup>\n"
             "  <PropertyGroup Condition=\"'$(Configuration)'=='NoClean'\"><NMakeCleanCommandLine /></PropertyGroup>\n"
             "  <PropertyGroup Condition=\"'$(Configuration)'=='Unknown'\">\n"
             "    <NMakeBuildCommandLine>$(JooballinNotDefined)</NMakeBuildCommandLine>\n  </PropertyGroup>\n"
             "</Project>\n",
             (int)g_self.len, g_self.data);
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    CHECK(test_write_text(path, xml));

    static BuildRunner runner;
    static u8 block[MB(40)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    // On Windows a stand-in MSBuild shows whether MSBuild ran; elsewhere there is none.
    char override_command[1024];
    u32 length = 0;
#if defined(_WIN32)
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), g_self));
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), STR("--fake-msbuild")));
#endif
    if (!build_runner_init(&runner, &arena, str_make(override_command, length), STR(""), 0, 0)) {
        CHECK(!"runner init");
        memory_shutdown(&memory);
        return;
    }
    static BuildRequest request;
    static RunnerOutput out;
    test_nmake_request(&request, project, solution, "Debug");
    out.length = 0;
    CHECK(runner_wait(&runner, &out));   // looking for MSBuild at start-up
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    String text = str_make(out.text, out.length);
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.errors == 0);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(text, STR("--fake-nmake build Debug\n"), 0) != INVALID_INDEX);   // the command line is shown
    CHECK(str_find(text, STR("nmake: build Debug"), 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("arg: "), 0) == INVALID_INDEX);   // MSBuild did not run
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build succeeded")));

    // Rebuild without its own command line: Clean, then Build.
    request.action = BUILD_ACTION_REBUILD;
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    text = str_make(out.text, out.length);
    u32 clean = str_find(text, STR("nmake: clean Debug"), 0);
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && clean != INVALID_INDEX);
    CHECK(str_find(text, STR("nmake: build Debug"), 0) != INVALID_INDEX && str_find(text, STR("nmake: build Debug"), 0) > clean);
    // An action without a command line is skipped with a warning.
    request.action = BUILD_ACTION_CLEAN;
    strcpy(request.configuration, "NoClean");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.warnings == 1);
    CHECK(str_find(str_make(out.text, out.length), STR("NMakeCleanCommandLine is not set for NoClean|x64"), 0) != INVALID_INDEX);
    // Errors fail the build even with a zero exit code; so does an exit code.
    request.action = BUILD_ACTION_BUILD;
    strcpy(request.configuration, "Broken");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 1);
    strcpy(request.configuration, "Exit");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 0);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build failed: 0 errors")));

    // Start runs the NMake output with the debugger arguments.
    request.action = BUILD_ACTION_RUN;
    strcpy(request.configuration, "Debug");
    char marker[BUILD_PATH_CAPACITY + 8];
    snprintf(marker, sizeof(marker), "%s.ran", request.project_path);
    platform_delete_file(&memory.scratch, str_cstr(marker));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("arg: "), 0) == INVALID_INDEX);
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_program_running(&runner));
    platform_delete_file(&memory.scratch, str_cstr(marker));

    // A command line that refers to what only MSBuild knows is built with MSBuild.
    request.action = BUILD_ACTION_BUILD;
    strcpy(request.configuration, "Unknown");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    text = str_make(out.text, out.length);
    CHECK(str_find(text, STR("NMakeBuildCommandLine refers to $(JooballinNotDefined), which only MSBuild can evaluate"), 0) !=
          INVALID_INDEX);
#if defined(_WIN32)
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && str_find(text, STR("arg: -t:Build"), 0) != INVALID_INDEX);
#else
    CHECK(runner.result == BUILD_RESULT_ERROR && str_find(str_cstr(runner.message), STR("MSBuild was not found"), 0) == 0);
#endif

    build_runner_shutdown(&runner);
    // The scripts are gone.
    snprintf(path, sizeof(path), "%s/.jooballin", dir);
    String scripts = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    u32 entries = 0;
    CHECK(platform_list_directory(&memory.scratch, scripts, test_count_entry, &entries) && entries == 0);
    memory_shutdown(&memory);
    test_remove_directory(path);
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    CHECK(remove(path) == 0);
    test_remove_directory(dir);
}

// ---------------------------------------------------------------------------
// C# projects: console apps, Program.cs, references and the namespaces
// `using` completes.

// A file under `root` at `relative` ('/' separated), with its folders.
static String test_put_file(Memory* m, String root, const char* relative, const void* data, u32 size) {
    char path[2048];
    int length = snprintf(path, sizeof(path), "%.*s%c%s", (int)root.len, root.data, PATH_SEP, relative);
    if (length <= 0 || (u32)length >= sizeof(path)) return str_make("", 0);
    for (int i = (int)root.len + 1; i < length; ++i) {
        if (path[i] != '/') continue;
        path[i] = PATH_SEP;
        platform_create_directory(&m->scratch, str_make(path, (u32)i), 0);
    }
    String result = str_copy(&m->permanent, str_make(path, (u32)length));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    if (!platform_file_create(&m->scratch, result, &file)) return str_make("", 0);
    b32 ok = platform_file_write(&file, data, size);
    platform_file_close(&file);
    return ok ? result : str_make("", 0);
}

struct TestTree {
    char names[64][128];
    b32  dirs[64];
    u32  count;
};

static void test_tree_entry(void* user, String name, b32 is_directory) {
    TestTree* t = (TestTree*)user;
    if (t->count >= 64 || name.len >= 128) return;
    memcpy(t->names[t->count], name.data, name.len);
    t->names[t->count][name.len] = 0;
    t->dirs[t->count++] = is_directory;
}

// Deletes `dir` and everything in it.
static void test_remove_tree(Arena* scratch, String dir) {
    TestTree* t = (TestTree*)malloc(sizeof(TestTree));
    if (!t) return;
    t->count = 0;
    platform_list_directory(scratch, dir, test_tree_entry, t);
    for (u32 i = 0; i < t->count; ++i) {
        ArenaMark mark = arena_mark(scratch);
        String path = str_concat3(scratch, dir, STR(PATH_SEP_STR), str_cstr(t->names[i]));
        if (t->dirs[i]) test_remove_tree(scratch, path);
        else platform_delete_file(scratch, path);
        arena_restore(mark);
    }
    free(t);
    char path[2048];
    snprintf(path, sizeof(path), "%.*s", (int)dir.len, dir.data);
#if defined(_WIN32)
    _rmdir(path);
#else
    rmdir(path);
#endif
}

static void tw16(u8* p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void tw32(u8* p, u32 v) {
    tw16(p, v & 0xFFFF);
    tw16(p + 2, v >> 16);
}

static u32 test_image(u8* out, u32 capacity, const u8* tables, u32 t, const u8* strings, u32 slen,
                      const u8* blob = 0, u32 blen = 0);

// A minimal .NET assembly: one PE32 section with a CLI header and metadata
// whose TypeDef table has a public type in each namespace of `defined` and
// an internal one in "Hidden", and whose ExportedType table forwards a type
// in each namespace of `forwarded`. Returns its size.
static u32 test_assembly(u8* out, u32 capacity, const char* const* defined, u32 defined_count,
                         const char* const* forwarded, u32 forwarded_count) {
    if (capacity < 4096 || defined_count + forwarded_count > 16) return 0;
    memset(out, 0, capacity);
    // #Strings.
    u8 strings[1024];
    memset(strings, 0, sizeof(strings));
    u32 slen = 1;
    u32 type_name = slen;
    memcpy(strings + slen, "T", 2);
    slen += 2;
    u32 hidden = slen;
    memcpy(strings + slen, "Hidden", 7);
    slen += 7;
    u32 names[32];
    for (u32 i = 0; i < defined_count + forwarded_count; ++i) {
        const char* ns = i < defined_count ? defined[i] : forwarded[i - defined_count];
        names[i] = slen;
        u32 n = (u32)strlen(ns) + 1;
        memcpy(strings + slen, ns, n);
        slen += n;
    }
    slen = (slen + 3) & ~3u;
    // #~: Module, TypeDef and (with forwarded types) ExportedType.
    u8 tables[2048];
    memset(tables, 0, sizeof(tables));
    tables[4] = 2;    // major version
    tables[7] = 1;
    u64 valid = 1ull | (1ull << 2) | (forwarded_count ? 1ull << 0x27 : 0);
    tw32(tables + 8, (u32)valid);
    tw32(tables + 12, (u32)(valid >> 32));
    u32 t = 24;
    tw32(tables + t, 1);
    t += 4;
    tw32(tables + t, defined_count + 1);
    t += 4;
    if (forwarded_count) {
        tw32(tables + t, forwarded_count);
        t += 4;
    }
    tw16(tables + t + 2, type_name);  // Module: Generation, Name, Mvid, EncId, EncBaseId
    t += 10;
    for (u32 i = 0; i <= defined_count; ++i) {
        // TypeDef: Flags, TypeName, TypeNamespace, Extends, FieldList, MethodList
        tw32(tables + t, i < defined_count ? 1u : 0u);
        tw16(tables + t + 4, type_name);
        tw16(tables + t + 6, i < defined_count ? names[i] : hidden);
        tw16(tables + t + 10, 1);
        tw16(tables + t + 12, 1);
        t += 14;
    }
    for (u32 i = 0; i < forwarded_count; ++i) {
        // ExportedType: Flags (a forwarder), TypeDefId, TypeName, TypeNamespace, Implementation
        tw32(tables + t, 0x00200000u);
        tw16(tables + t + 8, type_name);
        tw16(tables + t + 10, names[defined_count + i]);
        t += 14;
    }
    return test_image(out, capacity, tables, t, strings, slen);
}

// An assembly image around a #~ stream and a #Strings heap (and a #Blob
// heap when `blob` is given).
static u32 test_image(u8* out, u32 capacity, const u8* tables, u32 t, const u8* strings, u32 slen,
                      const u8* blob, u32 blen) {
    memset(out, 0, capacity);
    t = (t + 3) & ~3u;
    slen = (slen + 3) & ~3u;
    u32 blob_bytes = blob ? blen : 0;
    blen = blob ? (blen + 3) & ~3u : 0;
    // The metadata root and its streams.
    const u32 header = blob ? 80 : 64;
    u32 md_size = header + t + slen + blen;
    const u32 raw = 0x200, rva = 0x2000, md_at = 0x248;
    u32 total = md_at + md_size;
    if (total > capacity) return 0;
    u8* md = out + md_at;
    tw32(md, 0x424A5342u);
    tw16(md + 4, 1);
    tw16(md + 6, 1);
    tw32(md + 12, 12);
    memcpy(md + 16, "v4.0.30319", 10);
    tw16(md + 30, blob ? 3 : 2);
    tw32(md + 32, header);
    tw32(md + 36, t);
    memcpy(md + 40, "#~", 2);
    tw32(md + 44, header + t);
    tw32(md + 48, slen);
    memcpy(md + 52, "#Strings", 8);
    if (blob) {
        tw32(md + 64, header + t + slen);
        tw32(md + 68, blen);
        memcpy(md + 72, "#Blob", 5);
        memcpy(md + header + t + slen, blob, blob_bytes);
    }
    memcpy(md + header, tables, t);
    memcpy(md + header + t, strings, slen);
    // DOS header, PE signature, COFF header, PE32 optional header.
    out[0] = 'M';
    out[1] = 'Z';
    tw32(out + 0x3C, 0x80);
    memcpy(out + 0x80, "PE\0\0", 4);
    tw16(out + 0x84, 0x14C);
    tw16(out + 0x86, 1);
    tw16(out + 0x94, 224);
    tw16(out + 0x96, 0x2102);
    tw16(out + 0x98, 0x10B);
    tw32(out + 0x98 + 92, 16);
    tw32(out + 0x98 + 96 + 14 * 8, rva);
    tw32(out + 0x98 + 96 + 14 * 8 + 4, 72);
    // The section, then the CLI header at its start.
    u8* section = out + 0x98 + 224;
    memcpy(section, ".text", 5);
    tw32(section + 8, total - raw);
    tw32(section + 12, rva);
    tw32(section + 16, total - raw);
    tw32(section + 20, raw);
    tw32(out + raw, 72);
    tw16(out + raw + 4, 2);
    tw16(out + raw + 6, 5);
    tw32(out + raw + 8, rva + (md_at - raw));
    tw32(out + raw + 12, md_size);
    return total;
}

static void test_dotnet_namespaces(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    DotnetNamespaces ns;
    CHECK(dotnet_namespaces_init(&ns, &memory.permanent));
    // A namespace brings its parents.
    CHECK(dotnet_namespaces_add(&ns, STR("System.Collections.Generic")));
    CHECK(ns.count == 3 && dotnet_namespaces_has(&ns, STR("System")) &&
          dotnet_namespaces_has(&ns, STR("System.Collections")) && !dotnet_namespaces_has(&ns, STR("Collections")));
    CHECK(dotnet_namespace(&ns, 0) == STR("System") && ns.parent_len[0] == 0);
    CHECK(dotnet_namespace(&ns, 2) == STR("System.Collections.Generic") && ns.parent_len[2] == 18);
    CHECK(dotnet_namespaces_add(&ns, STR("System.IO")) && ns.count == 4);
    CHECK(dotnet_namespaces_add(&ns, STR("System.IO")) && ns.count == 4);   // once
    // What is not a namespace is ignored.
    static const char* const ignored[] = { "", ".A", "A.", "A..B", "<Module>", "1A", "A B", "A-B" };
    for (u32 i = 0; i < ARRAY_COUNT(ignored); ++i) CHECK(dotnet_namespaces_add(&ns, str_cstr(ignored[i])));
    CHECK(ns.count == 4 && !ns.truncated);
    // Full is not fatal: what does not fit is dropped, and says so.
    char name[32];
    for (u32 i = 0; i < DOTNET_MAX_NAMESPACES + 10; ++i) {
        snprintf(name, sizeof(name), "N%u", i);
        dotnet_namespaces_add(&ns, str_cstr(name));
    }
    CHECK(ns.count == DOTNET_MAX_NAMESPACES && ns.truncated && dotnet_namespaces_has(&ns, STR("System.IO")));
    dotnet_namespaces_clear(&ns);
    CHECK(ns.count == 0 && !ns.truncated && !dotnet_namespaces_has(&ns, STR("System")));
    memory_shutdown(&memory);
}

// Adds a zero terminated string to a #Strings heap; returns its index.
static u32 test_heap_string(u8* heap, u32* used, const char* text) {
    u32 at = *used;
    u32 n = (u32)strlen(text) + 1;
    memcpy(heap + at, text, n);
    *used += n;
    return at;
}

// The Sorted mask of the #~ stream as Roslyn writes it (Anthropic.dll and
// System.Runtime.dll have exactly this): MethodSemantics (0x18), NestedClass
// and GenericParam are in it, but PropertyMap (0x15) and EventMap (0x12) are
// not, although Roslyn writes them in TypeDef order.
#define TEST_ROSLYN_SORTED 0x16003301FA00ull

// A class library as a C# compiler writes one (namespace Acme.Widgets, or
// `space`), with `extra` naming one more public class (a rebuilt library):
//   public class Gadget { public static Gadget Default; int secret;
//       public void Spin(); public void Spin(int); public static Gadget Create();
//       public int Size { get; } void Hidden(); public Gadget(); }
//   public class FancyGadget : Gadget { public void Polish(); }
//   public enum Color { Red, Blue }
//   class Internal { }
//   public interface IThing { void Touch(); }
static u32 test_library(u8* out, u32 capacity, const char* space, const char* extra) {
    if (capacity < 4096) return 0;
    u8 strings[1024];
    memset(strings, 0, sizeof(strings));
    u32 used = 1;
    u32 s_module = test_heap_string(strings, &used, "<Module>");
    u32 s_object = test_heap_string(strings, &used, "Object");
    u32 s_system = test_heap_string(strings, &used, "System");
    u32 s_enum = test_heap_string(strings, &used, "Enum");
    u32 s_space = test_heap_string(strings, &used, space);
    u32 s_gadget = test_heap_string(strings, &used, "Gadget");
    u32 s_fancy = test_heap_string(strings, &used, "FancyGadget");
    u32 s_color = test_heap_string(strings, &used, "Color");
    u32 s_internal = test_heap_string(strings, &used, "Internal");
    u32 s_thing = test_heap_string(strings, &used, "IThing");
    u32 s_extra = test_heap_string(strings, &used, extra ? extra : "Unused");
    static const char* const field_names[] = { "Default", "secret", "value__", "Red", "Blue" };
    static const u32 field_flags[] = { 0x16, 0x01, 0x0606, 0x8056, 0x8056 };
    static const char* const method_names[] = { "Spin", "Spin", "Create", "get_Size", "Hidden", ".ctor", "Polish",
                                                "Touch" };
    static const u32 method_flags[] = { 0x06, 0x06, 0x16, 0x0806, 0x01, 0x1806, 0x06, 0x05C6 };
    u32 s_fields[5], s_methods[8];
    for (u32 i = 0; i < 5; ++i) s_fields[i] = test_heap_string(strings, &used, field_names[i]);
    for (u32 i = 0; i < 8; ++i) s_methods[i] = test_heap_string(strings, &used, method_names[i]);
    u32 s_size = test_heap_string(strings, &used, "Size");

    // #~: Module, TypeRef, TypeDef, Field, MethodDef, PropertyMap, Property,
    // MethodSemantics; every index two bytes.
    u8 tables[2048];
    memset(tables, 0, sizeof(tables));
    tables[4] = 2;
    tables[7] = 1;
    static const u32 present[] = { 0x00, 0x01, 0x02, 0x04, 0x06, 0x15, 0x17, 0x18 };
    u32 type_rows = extra ? 7 : 6;
    const u32 rows[] = { 1, 2, type_rows, 5, 8, 1, 1, 1 };
    u64 valid = 0;
    for (u32 i = 0; i < ARRAY_COUNT(present); ++i) valid |= 1ull << present[i];
    u64 sorted = TEST_ROSLYN_SORTED;
    tw32(tables + 8, (u32)valid);
    tw32(tables + 12, (u32)(valid >> 32));
    tw32(tables + 16, (u32)sorted);
    tw32(tables + 20, (u32)(sorted >> 32));
    u32 t = 24;
    for (u32 i = 0; i < ARRAY_COUNT(rows); ++i, t += 4) tw32(tables + t, rows[i]);
    tw16(tables + t + 2, s_module);   // Module
    t += 10;
    // TypeRef: ResolutionScope, Name, Namespace.
    tw16(tables + t + 2, s_object);
    tw16(tables + t + 4, s_system);
    tw16(tables + t + 8, s_enum);
    tw16(tables + t + 10, s_system);
    t += 12;
    // TypeDef: Flags, Name, Namespace, Extends (TypeDefOrRef), FieldList, MethodList.
    struct Row { u32 flags, name, space, extends, fields, methods; };
    const Row types[] = {
        { 0, s_module, 0, 0, 1, 1 },
        { 0x100001, s_gadget, s_space, (1 << 2) | 1, 1, 1 },
        { 0x100001, s_fancy, s_space, (2 << 2) | 0, 3, 7 },
        { 0x101, s_color, s_space, (2 << 2) | 1, 3, 8 },
        { 0x100000, s_internal, s_space, (1 << 2) | 1, 6, 8 },
        { 0xA1, s_thing, s_space, 0, 6, 8 },
        { 0x100001, s_extra, s_space, (1 << 2) | 1, 6, 9 },
    };
    for (u32 i = 0; i < type_rows; ++i, t += 14) {
        tw32(tables + t, types[i].flags);
        tw16(tables + t + 4, types[i].name);
        tw16(tables + t + 6, types[i].space);
        tw16(tables + t + 8, types[i].extends);
        tw16(tables + t + 10, types[i].fields);
        tw16(tables + t + 12, types[i].methods);
    }
    for (u32 i = 0; i < 5; ++i, t += 6) {   // Field: Flags, Name, Signature
        tw16(tables + t, field_flags[i]);
        tw16(tables + t + 2, s_fields[i]);
    }
    for (u32 i = 0; i < 8; ++i, t += 14) {   // MethodDef: RVA, ImplFlags, Flags, Name, Signature, ParamList
        tw16(tables + t + 6, method_flags[i]);
        tw16(tables + t + 8, s_methods[i]);
        tw16(tables + t + 12, 1);
    }
    tw16(tables + t, 2);   // PropertyMap: Gadget's properties start at 1
    tw16(tables + t + 2, 1);
    t += 4;
    tw16(tables + t + 2, s_size);   // Property: Flags, Name, Type
    t += 6;
    tw16(tables + t, 2);   // MethodSemantics: a getter, get_Size, of property 1
    tw16(tables + t + 2, 4);
    tw16(tables + t + 4, (1 << 1) | 1);
    t += 6;
    return test_image(out, capacity, tables, t, strings, used);
}

static void test_dotnet_reads_assemblies(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    DotnetNamespaces ns;
    CHECK(dotnet_namespaces_init(&ns, &memory.permanent));
    static u8 image[8192];
    static const char* const defined[] = { "Demo.Core", "Demo.Core.Io", "Other" };
    static const char* const forwarded[] = { "Fwd.Types" };
    u32 size = test_assembly(image, sizeof(image), defined, 3, forwarded, 1);
    CHECK(size > 0x248);
    // Public types and forwarded types name namespaces; internal ones do not.
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &ns, 0));
    CHECK(dotnet_namespaces_has(&ns, STR("Demo")) && dotnet_namespaces_has(&ns, STR("Demo.Core")) &&
          dotnet_namespaces_has(&ns, STR("Demo.Core.Io")) && dotnet_namespaces_has(&ns, STR("Other")) &&
          dotnet_namespaces_has(&ns, STR("Fwd")) && dotnet_namespaces_has(&ns, STR("Fwd.Types")));
    CHECK(!dotnet_namespaces_has(&ns, STR("Hidden")) && ns.count == 6);
    // Without an ExportedType table too.
    dotnet_namespaces_clear(&ns);
    size = test_assembly(image, sizeof(image), defined, 1, 0, 0);
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &ns, 0) && ns.count == 2);
    // Not assemblies: nothing.
    dotnet_namespaces_clear(&ns);
    CHECK(!dotnet_read_assembly(STR(""), &ns, 0) && !dotnet_read_assembly(STR("MZ"), &ns, 0));
    CHECK(!dotnet_read_assembly(STR("not an assembly at all, just some text that is long enough to have a header"),
                                &ns, 0));
    // Every input is hostile: every cut and thousands of damaged copies are
    // read or refused, never read past.
    size = test_assembly(image, sizeof(image), defined, 3, forwarded, 1);
    static u8 copy[8192];
    for (u32 cut = 0; cut < size; ++cut) {
        memcpy(copy, image, cut);
        dotnet_read_assembly(str_make((const char*)copy, cut), &ns, 0);
    }
    u32 seed = 12345;
    for (u32 round = 0; round < 4000; ++round) {
        memcpy(copy, image, size);
        for (u32 k = 0; k < 4; ++k) {
            seed = seed * 1103515245u + 12345u;
            u32 at = (seed >> 8) % size;
            seed = seed * 1103515245u + 12345u;
            copy[at] = (u8)(seed >> 16);
        }
        dotnet_read_assembly(str_make((const char*)copy, size), &ns, 0);
    }
    CHECK(ns.count <= DOTNET_MAX_NAMESPACES);
    memory_shutdown(&memory);
}

// A class library's public types and their public members are read by
// name; what is private, compiler made or special (accessors, constructors,
// an enum's value__) is not.
static void test_dotnet_reads_types(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(24);   // the types
    CHECK(memory_init(&memory, budget));
    DotnetNamespaces ns = {};
    DotnetTypes types = {};
    CHECK(dotnet_namespaces_init(&ns, &memory.permanent) && dotnet_types_init(&types, &memory.permanent));
    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", 0);
    CHECK(size && dotnet_read_assembly(str_make((const char*)image, size), &ns, &types));
    u32 space = dotnet_namespaces_find(&ns, STR("Acme.Widgets"));
    CHECK(space != INVALID_INDEX && types.type_count == 4 && !types.truncated);
    u32 gadget = dotnet_types_find(&types, space, STR("Gadget"));
    u32 fancy = dotnet_types_find(&types, space, STR("FancyGadget"));
    u32 color = dotnet_types_find(&types, space, STR("Color"));
    u32 thing = dotnet_types_find(&types, space, STR("IThing"));
    CHECK(gadget != INVALID_INDEX && fancy != INVALID_INDEX && color != INVALID_INDEX && thing != INVALID_INDEX);
    CHECK(dotnet_types_find(&types, space, STR("Internal")) == INVALID_INDEX &&
          dotnet_types_find(&types, space, STR("<Module>")) == INVALID_INDEX);
    if (gadget == INVALID_INDEX || fancy == INVALID_INDEX || color == INVALID_INDEX || thing == INVALID_INDEX) {
        memory_shutdown(&memory);
        return;
    }
    CHECK(types.type_kind[gadget] == SYMBOL_CLASS && types.type_kind[color] == SYMBOL_ENUM &&
          types.type_kind[thing] == SYMBOL_INTERFACE);
    // Bases by name: FancyGadget's is Gadget, Gadget's System.Object.
    CHECK(dotnet_name(&types, types.type_base_name[fancy]) == STR("Gadget") &&
          dotnet_name(&types, types.type_base_namespace[fancy]) == STR("Acme.Widgets"));
    CHECK(dotnet_name(&types, types.type_base_name[gadget]) == STR("Object") &&
          dotnet_name(&types, types.type_base_namespace[gadget]) == STR("System"));
    CHECK(types.type_base_name[thing] == INVALID_INDEX);
    struct Expected {
        u32 type;
        const char* name;
        u8 kind;
        u8 flags;
    };
    const Expected members[] = {
        { gadget, "Default", SYMBOL_VARIABLE, DOTNET_MEMBER_STATIC },
        { gadget, "Spin", SYMBOL_FUNCTION, 0 },
        { gadget, "Create", SYMBOL_FUNCTION, DOTNET_MEMBER_STATIC },
        { gadget, "Size", SYMBOL_PROPERTY, 0 },
        { fancy, "Polish", SYMBOL_FUNCTION, 0 },
        { color, "Red", SYMBOL_ENUMERATOR, DOTNET_MEMBER_STATIC },
        { color, "Blue", SYMBOL_ENUMERATOR, DOTNET_MEMBER_STATIC },
        { thing, "Touch", SYMBOL_FUNCTION, 0 },
    };
    CHECK(types.member_count == ARRAY_COUNT(members));   // Spin once; no secret, Hidden, get_Size, .ctor, value__
    for (u32 i = 0; i < ARRAY_COUNT(members) && i < types.member_count; ++i) {
        const Expected* e = &members[i];
        u32 first = types.type_first[e->type];
        b32 found = 0;
        for (u32 m = first; m < first + types.type_member_count[e->type]; ++m) {
            if (dotnet_name(&types, types.member_name[m]) != str_cstr(e->name)) continue;
            found = types.member_kind[m] == e->kind && types.member_flags[m] == e->flags;
        }
        CHECK(found);
    }
    // The first assembly's type wins; clearing empties.
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &ns, &types) && types.type_count == 4 &&
          types.member_count == ARRAY_COUNT(members));
    dotnet_types_clear(&types);
    CHECK(types.type_count == 0 && types.member_count == 0 &&
          dotnet_types_find(&types, space, STR("Gadget")) == INVALID_INDEX);
    // Every input is hostile: every cut and thousands of damaged copies are
    // read or refused, never read past, and what is read stays in bounds.
    static u8 copy[8192];
    for (u32 cut = 0; cut < size; cut += 7) {
        dotnet_namespaces_clear(&ns);
        dotnet_types_clear(&types);
        memcpy(copy, image, cut);
        dotnet_read_assembly(str_make((const char*)copy, cut), &ns, &types);
    }
    u32 seed = 12345;
    for (u32 round = 0; round < 4000; ++round) {
        memcpy(copy, image, size);
        for (u32 k = 0; k < 4; ++k) {
            seed = seed * 1103515245u + 12345u;
            u32 at = 0x248 + (seed >> 8) % (size - 0x248);
            seed = seed * 1103515245u + 12345u;
            copy[at] = (u8)(seed >> 16);
        }
        dotnet_namespaces_clear(&ns);
        dotnet_types_clear(&types);
        dotnet_read_assembly(str_make((const char*)copy, size), &ns, &types);
        for (u32 i = 0; i < types.type_count; ++i) {
            CHECK(types.type_namespace[i] < ns.count && types.type_name[i] < types.name_count &&
                  types.type_first[i] + types.type_member_count[i] <= types.member_count);
        }
        for (u32 m = 0; m < types.member_count; ++m) CHECK(types.member_name[m] < types.name_count);
    }
    memory_shutdown(&memory);
}

// Metadata tables written row by row (every index two bytes), then laid
// out as a #~ stream in table order.
struct TestTables {
    u8  data[48][512];
    u32 used[48];
    u32 rows[48];
};

// A row of `table`: `widths` has a digit (2 or 4) per column.
static void tt_row(TestTables* tt, u32 table, const char* widths, ...) {
    va_list args;
    va_start(args, widths);
    for (const char* w = widths; *w; ++w) {
        u32 v = va_arg(args, u32);
        u8* p = tt->data[table] + tt->used[table];
        if (*w == '4') tw32(p, v);
        else tw16(p, v);
        tt->used[table] += (u32)(*w - '0');
    }
    va_end(args);
    ++tt->rows[table];
}

static u32 tt_build(const TestTables* tt, u64 sorted, u8* out, u32 capacity) {
    memset(out, 0, capacity);
    out[4] = 2;
    out[7] = 1;
    u64 valid = 0;
    for (u32 i = 0; i < 48; ++i) valid |= tt->rows[i] ? 1ull << i : 0;
    tw32(out + 8, (u32)valid);
    tw32(out + 12, (u32)(valid >> 32));
    tw32(out + 16, (u32)sorted);
    tw32(out + 20, (u32)(sorted >> 32));
    u32 t = 24;
    for (u32 i = 0; i < 48; ++i) {
        if (tt->rows[i]) {
            tw32(out + t, tt->rows[i]);
            t += 4;
        }
    }
    for (u32 i = 0; i < 48; ++i) {
        if (t + tt->used[i] > capacity) return 0;
        memcpy(out + t, tt->data[i], tt->used[i]);
        t += tt->used[i];
    }
    return t;
}

// Adds a blob (its length first); returns its index.
static u32 test_blob(u8* heap, u32* used, const u8* bytes, u32 n) {
    u32 at = *used;
    heap[at] = (u8)n;
    memcpy(heap + at + 1, bytes, n);
    *used += n + 1;
    return at;
}

// A blob from a string literal of its bytes.
#define TEST_BLOB(heap, used, bytes) test_blob(heap, used, (const u8*)bytes, (u32)sizeof(bytes) - 1)

// A class library with real signatures (assembly Acme.Shapes 1.2.3.4):
//   namespace Acme.Shapes {
//   public class Box<T> : IComparable<Box<T>> where T : class, new() {
//       public const int Max = 16;  public static readonly string Name;
//       public Box(int capacity);   public int Count { get; protected set; }
//       public T this[int index] { get; }   public event EventHandler Changed;
//       public virtual bool TryGet(int index, out T value);
//       public static Box<T> Create(params T[] items);
//       public static Box<T> operator +(Box<T> a, Box<T> b); }
//   public enum Mode : byte { Off, On }
//   public delegate void Notify(string message); }
static u32 test_shapes_library(u8* out, u32 capacity) {
    static TestTables tt;
    memset(&tt, 0, sizeof(tt));
    u8 strings[1024];
    memset(strings, 0, sizeof(strings));
    u32 used = 1;
    u8 blob[512];
    memset(blob, 0, sizeof(blob));
    u32 bused = 1;
    u32 s_module = test_heap_string(strings, &used, "<Module>");
    u32 s_ns = test_heap_string(strings, &used, "Acme.Shapes");
    u32 s_system = test_heap_string(strings, &used, "System");
    static const char* const refs[] = { "Object", "Enum", "MulticastDelegate", "IComparable`1", "EventHandler",
                                        "ParamArrayAttribute" };
    for (u32 i = 0; i < ARRAY_COUNT(refs); ++i) {
        // TypeRef: ResolutionScope, Name, Namespace.
        tt_row(&tt, 0x01, "222", 0u, test_heap_string(strings, &used, refs[i]), s_system);
    }
    tt_row(&tt, 0x00, "22222", 0u, s_module, 0u, 0u, 0u);   // Module
    // TypeDef: Flags, Name, Namespace, Extends, FieldList, MethodList.
    tt_row(&tt, 0x02, "422222", 0u, s_module, 0u, 0u, 1u, 1u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "Box`1"), s_ns, (1u << 2) | 1, 1u, 1u);
    tt_row(&tt, 0x02, "422222", 0x101u, test_heap_string(strings, &used, "Mode"), s_ns, (2u << 2) | 1, 3u, 9u);
    tt_row(&tt, 0x02, "422222", 0x101u, test_heap_string(strings, &used, "Notify"), s_ns, (3u << 2) | 1, 6u, 9u);
    // Field: Flags, Name, Signature.
    tt_row(&tt, 0x04, "222", 0x8056u, test_heap_string(strings, &used, "Max"), TEST_BLOB(blob, &bused, "\x06\x08"));
    tt_row(&tt, 0x04, "222", 0x0036u, test_heap_string(strings, &used, "Name"), TEST_BLOB(blob, &bused, "\x06\x0E"));
    tt_row(&tt, 0x04, "222", 0x0606u, test_heap_string(strings, &used, "value__"), TEST_BLOB(blob, &bused, "\x06\x05"));
    u32 mode_sig = TEST_BLOB(blob, &bused, "\x06\x11\x0C");
    tt_row(&tt, 0x04, "222", 0x8056u, test_heap_string(strings, &used, "Off"), mode_sig);
    tt_row(&tt, 0x04, "222", 0x8056u, test_heap_string(strings, &used, "On"), mode_sig);
    // MethodDef: RVA, ImplFlags, Flags, Name, Signature, ParamList.
    u32 s_ctor = test_heap_string(strings, &used, ".ctor");
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x1886u, s_ctor, TEST_BLOB(blob, &bused, "\x20\x01\x01\x08"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Count"),
           TEST_BLOB(blob, &bused, "\x20\x00\x08"), 2u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0884u, test_heap_string(strings, &used, "set_Count"),
           TEST_BLOB(blob, &bused, "\x20\x01\x01\x08"), 2u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Item"),
           TEST_BLOB(blob, &bused, "\x20\x01\x13\x00\x08"), 3u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "add_Changed"),
           TEST_BLOB(blob, &bused, "\x20\x01\x01\x12\x15"), 4u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x01C6u, test_heap_string(strings, &used, "TryGet"),
           TEST_BLOB(blob, &bused, "\x20\x02\x02\x08\x10\x13\x00"), 5u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0096u, test_heap_string(strings, &used, "Create"),
           TEST_BLOB(blob, &bused, "\x00\x01\x15\x12\x08\x01\x13\x00\x1D\x13\x00"), 7u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0896u, test_heap_string(strings, &used, "op_Addition"),
           TEST_BLOB(blob, &bused, "\x00\x02\x15\x12\x08\x01\x13\x00\x15\x12\x08\x01\x13\x00\x15\x12\x08\x01\x13\x00"),
           8u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x1886u, s_ctor, TEST_BLOB(blob, &bused, "\x20\x00\x01"), 10u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x01C6u, test_heap_string(strings, &used, "Invoke"),
           TEST_BLOB(blob, &bused, "\x20\x01\x01\x0E"), 10u);
    // Param: Flags, Sequence, Name.
    static const char* const params[] = { "capacity", "value", "index", "value", "index", "value", "items", "a", "b",
                                          "message" };
    static const u32 sequences[] = { 1, 1, 1, 1, 1, 2, 1, 1, 2, 1 };
    for (u32 i = 0; i < ARRAY_COUNT(params); ++i) {
        tt_row(&tt, 0x08, "222", i == 5 ? 2u : 0u, sequences[i], test_heap_string(strings, &used, params[i]));
    }
    // InterfaceImpl: Box implements TypeSpec 1, IComparable<Box<T>>.
    tt_row(&tt, 0x09, "22", 2u, (1u << 2) | 2);
    tt_row(&tt, 0x1B, "2", TEST_BLOB(blob, &bused, "\x15\x12\x11\x01\x15\x12\x08\x01\x13\x00"));
    // MemberRef: ParamArrayAttribute's constructor.
    tt_row(&tt, 0x0A, "222", (6u << 3) | 1, s_ctor, TEST_BLOB(blob, &bused, "\x20\x00\x01"));
    // Constant: Type, Parent (a field), Value.
    tt_row(&tt, 0x0B, "222", 0x08u, 1u << 2, TEST_BLOB(blob, &bused, "\x10\x00\x00\x00"));
    tt_row(&tt, 0x0B, "222", 0x05u, 4u << 2, TEST_BLOB(blob, &bused, "\x00"));
    tt_row(&tt, 0x0B, "222", 0x05u, 5u << 2, TEST_BLOB(blob, &bused, "\x01"));
    // CustomAttribute: Create's `items` is a ParamArray.
    tt_row(&tt, 0x0C, "222", (7u << 5) | 4, (1u << 3) | 3, TEST_BLOB(blob, &bused, "\x01\x00\x00\x00"));
    // Events, properties and their accessors.
    tt_row(&tt, 0x12, "22", 2u, 1u);
    tt_row(&tt, 0x14, "222", 0u, test_heap_string(strings, &used, "Changed"), (5u << 2) | 1);
    tt_row(&tt, 0x15, "22", 2u, 1u);
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Count"), TEST_BLOB(blob, &bused, "\x28\x00\x08"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Item"),
           TEST_BLOB(blob, &bused, "\x28\x01\x13\x00\x08"));
    tt_row(&tt, 0x18, "222", 8u, 5u, (1u << 1) | 0);   // add_Changed of event 1
    tt_row(&tt, 0x18, "222", 2u, 2u, (1u << 1) | 1);   // get_Count
    tt_row(&tt, 0x18, "222", 1u, 3u, (1u << 1) | 1);   // set_Count
    tt_row(&tt, 0x18, "222", 2u, 4u, (2u << 1) | 1);   // get_Item
    // Assembly: HashAlgId, version, Flags, PublicKey, Name, Culture.
    tt_row(&tt, 0x20, "422242222", 0x8004u, 1u, 2u, 3u, 4u, 0u, 0u, s_ns, 0u);
    // GenericParam: Number, Flags (class, new()), Owner (Box), Name.
    tt_row(&tt, 0x2A, "2222", 0u, 0x14u, 2u << 1, test_heap_string(strings, &used, "T"));
    u64 sorted = TEST_ROSLYN_SORTED;
    static u8 tables[8192];
    u32 t = tt_build(&tt, sorted, tables, sizeof(tables));
    return t ? test_image(out, capacity, tables, t, strings, used, blob, bused) : 0;
}

// A library shaped like the Anthropic SDK, with real signatures:
//   namespace Anthropic { public class AnthropicClient { public IMessageService Messages { get; } }
//       public class Box<T> { public T Value; public IReadOnlyList<T> Items { get; } } }
//   namespace Anthropic.Services { public interface IMessageService {
//       Task<Message> Create(MessageCreateParams p, CancellationToken c); } }
//   namespace Anthropic.Models.Messages {
//       public class Message { public IReadOnlyList<ContentBlock> Content { get; }
//           public Usage Usage { get; }  public Box<TextBlock> Boxed { get; } }
//       public class ContentBlock { public bool TryPickText(out TextBlock value); }
//       public class TextBlock { public string Text { get; } }
//       public class Usage { public long InputTokens { get; } }
//       public class MessageCreateParams { } }
static u32 test_sdk_library(u8* out, u32 capacity) {
    static TestTables tt;
    memset(&tt, 0, sizeof(tt));
    u8 strings[1024];
    memset(strings, 0, sizeof(strings));
    u32 used = 1;
    u8 blob[512];
    memset(blob, 0, sizeof(blob));
    u32 bused = 1;
    u32 s_module = test_heap_string(strings, &used, "<Module>");
    u32 s_anthropic = test_heap_string(strings, &used, "Anthropic");
    u32 s_services = test_heap_string(strings, &used, "Anthropic.Services");
    u32 s_messages = test_heap_string(strings, &used, "Anthropic.Models.Messages");
    // TypeRef: ResolutionScope, Name, Namespace. 1 Object, 2 Task`1, 3 IReadOnlyList`1, 4 CancellationToken.
    tt_row(&tt, 0x01, "222", 0u, test_heap_string(strings, &used, "Object"), test_heap_string(strings, &used, "System"));
    tt_row(&tt, 0x01, "222", 0u, test_heap_string(strings, &used, "Task`1"),
           test_heap_string(strings, &used, "System.Threading.Tasks"));
    tt_row(&tt, 0x01, "222", 0u, test_heap_string(strings, &used, "IReadOnlyList`1"),
           test_heap_string(strings, &used, "System.Collections.Generic"));
    tt_row(&tt, 0x01, "222", 0u, test_heap_string(strings, &used, "CancellationToken"),
           test_heap_string(strings, &used, "System.Threading"));
    tt_row(&tt, 0x00, "22222", 0u, s_module, 0u, 0u, 0u);   // Module
    // TypeDef: Flags, Name, Namespace, Extends, FieldList, MethodList. Rows:
    // 2 AnthropicClient, 3 IMessageService, 4 Message, 5 ContentBlock,
    // 6 TextBlock, 7 Usage, 8 MessageCreateParams, 9 Box`1.
    const u32 object = (1u << 2) | 1;
    tt_row(&tt, 0x02, "422222", 0u, s_module, 0u, 0u, 1u, 1u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "AnthropicClient"), s_anthropic, object, 1u, 1u);
    tt_row(&tt, 0x02, "422222", 0xA1u, test_heap_string(strings, &used, "IMessageService"), s_services, 0u, 1u, 2u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "Message"), s_messages, object, 1u, 3u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "ContentBlock"), s_messages, object, 1u, 6u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "TextBlock"), s_messages, object, 1u, 7u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "Usage"), s_messages, object, 1u, 8u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "MessageCreateParams"), s_messages, object,
           1u, 9u);
    tt_row(&tt, 0x02, "422222", 0x100001u, test_heap_string(strings, &used, "Box`1"), s_anthropic, object, 1u, 9u);
    // Field: Flags, Name, Signature. Box<T>.Value is a T.
    tt_row(&tt, 0x04, "222", 0x06u, test_heap_string(strings, &used, "Value"), TEST_BLOB(blob, &bused, "\x06\x13\x00"));
    // MethodDef: RVA, ImplFlags, Flags, Name, Signature, ParamList. Coded
    // TypeDefOrRef: TypeDef n is n << 2, TypeRef n is n << 2 | 1.
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Messages"),
           TEST_BLOB(blob, &bused, "\x20\x00\x12\x0C"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x05C6u, test_heap_string(strings, &used, "Create"),
           TEST_BLOB(blob, &bused, "\x20\x02\x15\x12\x09\x01\x12\x10\x12\x20\x11\x11"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Content"),
           TEST_BLOB(blob, &bused, "\x20\x00\x15\x12\x0D\x01\x12\x14"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Usage"),
           TEST_BLOB(blob, &bused, "\x20\x00\x12\x1C"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Boxed"),
           TEST_BLOB(blob, &bused, "\x20\x00\x15\x12\x24\x01\x12\x18"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0086u, test_heap_string(strings, &used, "TryPickText"),
           TEST_BLOB(blob, &bused, "\x20\x01\x02\x10\x12\x18"), 1u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Text"),
           TEST_BLOB(blob, &bused, "\x20\x00\x0E"), 2u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_InputTokens"),
           TEST_BLOB(blob, &bused, "\x20\x00\x0A"), 2u);
    tt_row(&tt, 0x06, "422222", 0u, 0u, 0x0886u, test_heap_string(strings, &used, "get_Items"),
           TEST_BLOB(blob, &bused, "\x20\x00\x15\x12\x0D\x01\x13\x00"), 2u);
    // Param: Flags, Sequence, Name. TryPickText's `out TextBlock value`.
    tt_row(&tt, 0x08, "222", 0x0002u, 1u, test_heap_string(strings, &used, "value"));
    // PropertyMap: Parent, PropertyList; Property: Flags, Name, Type.
    tt_row(&tt, 0x15, "22", 2u, 1u);
    tt_row(&tt, 0x15, "22", 4u, 2u);
    tt_row(&tt, 0x15, "22", 6u, 5u);
    tt_row(&tt, 0x15, "22", 7u, 6u);
    tt_row(&tt, 0x15, "22", 9u, 7u);
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Messages"), TEST_BLOB(blob, &bused, "\x28\x00\x12\x0C"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Content"),
           TEST_BLOB(blob, &bused, "\x28\x00\x15\x12\x0D\x01\x12\x14"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Usage"), TEST_BLOB(blob, &bused, "\x28\x00\x12\x1C"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Boxed"),
           TEST_BLOB(blob, &bused, "\x28\x00\x15\x12\x24\x01\x12\x18"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Text"), TEST_BLOB(blob, &bused, "\x28\x00\x0E"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "InputTokens"), TEST_BLOB(blob, &bused, "\x28\x00\x0A"));
    tt_row(&tt, 0x17, "222", 0u, test_heap_string(strings, &used, "Items"),
           TEST_BLOB(blob, &bused, "\x28\x00\x15\x12\x0D\x01\x13\x00"));
    // MethodSemantics: Semantics (getter), Method, Association (property n is n << 1 | 1).
    static const u32 getters[][2] = { { 1, 1 }, { 3, 2 }, { 4, 3 }, { 5, 4 }, { 7, 5 }, { 8, 6 }, { 9, 7 } };
    for (u32 i = 0; i < ARRAY_COUNT(getters); ++i) tt_row(&tt, 0x18, "222", 2u, getters[i][0], (getters[i][1] << 1) | 1);
    u64 sorted = TEST_ROSLYN_SORTED;
    static u8 tables[8192];
    u32 t = tt_build(&tt, sorted, tables, sizeof(tables));
    return t ? test_image(out, capacity, tables, t, strings, used, blob, bused) : 0;
}

// The line of `text` that holds `needle`, as dotnet_type_source counts.
static b32 source_has_line(String text, const char* line) {
    u32 len = (u32)strlen(line);
    for (u32 at = 0; at < text.len;) {
        u32 end = str_find_char(text, '\n', at);
        if (end == INVALID_INDEX) end = text.len;
        String l = str_trim(str_make(text.data + at, end - at));
        if (l == str_make(line, len)) return 1;
        at = end + 1;
    }
    return 0;
}

// Go To Definition on an assembly type shows its metadata as C#, the way
// Visual Studio does, with the caret on the member asked for.
static void test_dotnet_type_source(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    static u8 image[16384];
    u32 size = test_shapes_library(image, sizeof(image));
    CHECK(size > 0);
    u32 cli = 0, at = 0, md = 0;
    CHECK(dotnet_assembly_cli(str_make((const char*)image, size), size, &cli));
    CHECK(dotnet_assembly_metadata(str_make((const char*)image, size), str_make((const char*)image + cli, DOTNET_CLI_BYTES),
                                   size, &at, &md));
    String metadata = str_make((const char*)image + at, md);
    static char text[DOTNET_SOURCE_BYTES];
    DotnetSource out;
    memset(&out, 0, sizeof(out));
    out.text = text;
    out.capacity = sizeof(text);
    String path = STR("C:\\libs\\Acme.Shapes.dll");
    CHECK(dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Box"), STR("TryGet"), &memory.scratch, &out));
    String src = str_make(out.text, out.length);
    CHECK(!out.truncated);
    static const char* const box[] = {
        "#region Assembly Acme.Shapes, Version=1.2.3.4",
        "// C:\\libs\\Acme.Shapes.dll",
        "#endregion",
        "using System;",
        "namespace Acme.Shapes",
        "public class Box<T> : IComparable<Box<T>> where T : class, new()",
        "public const int Max = 16;",
        "public static readonly string Name;",
        "public Box(int capacity);",
        "public int Count { get; protected set; }",
        "public T this[int index] { get; }",
        "public event EventHandler Changed;",
        "public virtual bool TryGet(int index, out T value);",
        "public static Box<T> Create(params T[] items);",
        "public static Box<T> operator +(Box<T> a, Box<T> b);",
    };
    for (u32 i = 0; i < ARRAY_COUNT(box); ++i) {
        CHECK(source_has_line(src, box[i]));
        if (!source_has_line(src, box[i])) printf("missing: %s\n%.*s\n", box[i], (int)src.len, src.data);
    }
    // The members' order: fields, constructors, properties, events, methods, operators.
    CHECK(str_find(src, STR("Max ="), 0) < str_find(src, STR("Box(int"), 0) &&
          str_find(src, STR("Box(int"), 0) < str_find(src, STR("Count {"), 0) &&
          str_find(src, STR("Changed;"), 0) < str_find(src, STR("TryGet("), 0) &&
          str_find(src, STR("Create("), 0) < str_find(src, STR("operator +"), 0));
    // The caret goes to the member's name.
    u32 name_at = str_find(src, STR("TryGet("), 0);
    u32 line_start = 0, line = 1;
    for (u32 i = 0; i < name_at; ++i) {
        if (src.data[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    CHECK(out.line == line && out.column == name_at - line_start);
    // Without a member (or one it does not have), the type's name.
    CHECK(dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Box"), STR(""), &memory.scratch, &out));
    src = str_make(out.text, out.length);
    String type_line = STR("    public class Box<T>");
    u32 type_at = str_find(src, type_line, 0);
    CHECK(type_at != INVALID_INDEX && out.column == 17);
    CHECK(dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Box"), STR("Nope"), &memory.scratch, &out) &&
          out.column == 17);
    // The constructor is found by the type's name, an operator by its metadata name.
    CHECK(dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Box"), STR("op_Addition"), &memory.scratch,
                             &out));
    src = str_make(out.text, out.length);
    CHECK(out.column == 29 && str_starts_with(str_skip(src, str_find(src, STR("operator +"), 0)), STR("operator +")));
    // An enum with its underlying type, and a delegate.
    CHECK(dotnet_type_source(metadata, path, 3, STR("Acme.Shapes"), STR("Mode"), STR("On"), &memory.scratch, &out));
    src = str_make(out.text, out.length);
    CHECK(source_has_line(src, "public enum Mode : byte") && source_has_line(src, "Off = 0,") &&
          source_has_line(src, "On = 1"));
    CHECK(dotnet_type_source(metadata, path, 4, STR("Acme.Shapes"), STR("Notify"), STR(""), &memory.scratch, &out));
    src = str_make(out.text, out.length);
    CHECK(source_has_line(src, "public delegate void Notify(string message);") && out.column == 25);
    // A stale row (the assembly was rebuilt) finds the type by name; a type
    // it does not have is refused.
    CHECK(dotnet_type_source(metadata, path, 3, STR("Acme.Shapes"), STR("Box"), STR(""), &memory.scratch, &out) &&
          source_has_line(str_make(out.text, out.length), "public class Box<T> : IComparable<Box<T>> where T : class, new()"));
    CHECK(!dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Missing"), STR(""), &memory.scratch, &out));
    CHECK(!dotnet_type_source(STR("not metadata"), path, 2, STR("Acme.Shapes"), STR("Box"), STR(""), &memory.scratch,
                              &out));
    // Full is not fatal: what does not fit is left out and said, and the text still closes.
    static char small[1100];
    DotnetSource cut;
    memset(&cut, 0, sizeof(cut));
    cut.text = small;
    cut.capacity = sizeof(small);
    CHECK(dotnet_type_source(metadata, path, 2, STR("Acme.Shapes"), STR("Box"), STR("operator"), &memory.scratch, &cut));
    String part = str_make(cut.text, cut.length);
    CHECK(cut.truncated && cut.length <= cut.capacity && str_find(part, STR("more members did not fit."), 0) != INVALID_INDEX &&
          source_has_line(part, "public class Box<T> : IComparable<Box<T>> where T : class, new()") &&
          str_ends_with_nocase(part, STR("    }\n}\n")));
    // Every input is hostile: every cut and thousands of damaged copies are
    // shown as far as they read or refused, never read past.
    static u8 copy[16384];
    for (u32 c = 0; c < size; c += 3) {
        memcpy(copy, image, c);
        u32 cut_md = c > at ? MIN(md, c - at) : 0;
        dotnet_type_source(str_make((const char*)copy + at, cut_md), path, 2, STR("Acme.Shapes"), STR("Box"),
                           STR("TryGet"), &memory.scratch, &out);
        CHECK(out.length <= out.capacity);
    }
    u32 seed = 777;
    for (u32 round = 0; round < 4000; ++round) {
        memcpy(copy, image, size);
        for (u32 k = 0; k < 4; ++k) {
            seed = seed * 1103515245u + 12345u;
            u32 pos = at + (seed >> 8) % md;
            seed = seed * 1103515245u + 12345u;
            copy[pos] = (u8)(seed >> 16);
        }
        for (u32 row = 2; row <= 4; ++row) {
            static const char* const names[] = { "Box", "Mode", "Notify" };
            dotnet_type_source(str_make((const char*)copy + at, md), path, row, STR("Acme.Shapes"),
                               str_cstr(names[row - 2]), STR("Count"), &memory.scratch, &out);
            CHECK(out.length <= out.capacity && (!out.length || out.line >= 1));
        }
    }
    CHECK(memory.scratch.used == 0);
    memory_shutdown(&memory);
}

// The metadata source of `type` read from its assembly at `path` (a file of `assemblies`).
static b32 sdk_type_source(Memory* memory, String path, const DotnetNamespaces* ns, const DotnetTypes* types, u32 type,
                           const char* member, DotnetSource* out) {
    String image;
    ArenaMark mark = arena_mark(&memory->files);
    b32 ok = platform_read_file(&memory->files, &memory->scratch, path, &image);
    u32 cli = 0, at = 0, size = 0;
    ok = ok && dotnet_assembly_cli(image, image.len, &cli) &&
         dotnet_assembly_metadata(image, str_make(image.data + cli, DOTNET_CLI_BYTES), image.len, &at, &size) &&
         dotnet_type_source(str_make(image.data + at, size), path, types->type_row[type],
                            dotnet_namespace(ns, types->type_namespace[type]), dotnet_name(types, types->type_name[type]),
                            str_cstr(member), &memory->scratch, out);
    arena_restore(mark);
    return ok;
}

// Whether line `line` (1-based) of `text` has `needle` at byte `column`.
static b32 source_line_at(String text, u32 line, u32 column, const char* needle) {
    u32 at = 0;
    for (u32 l = 1; l < line && at < text.len; ++l) {
        u32 nl = str_find_char(text, '\n', at);
        if (nl == INVALID_INDEX) return 0;
        at = nl + 1;
    }
    return at + column <= text.len && str_starts_with(str_skip(text, at + column), str_cstr(needle));
}

// On a machine with the .NET SDK, the real reference assemblies read as
// Visual Studio shows them: List<T> of System.Collections and String of
// System.Runtime. Skipped without the SDK.
static void test_dotnet_type_source_sdk(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(48);   // the types and their names
    budget.files = MB(64);       // an assembly at a time
    CHECK(memory_init(&memory, budget));
    DotnetRoots roots;
    memset(&roots, 0, sizeof(roots));
    dotnet_default_roots(&memory.permanent, &memory.scratch, &roots);
    DotnetAssemblies found;
    memset(&found, 0, sizeof(found));
    static const char* const frameworks[] = { "F net10.0\n", "F net9.0\n", "F net8.0\n" };
    for (u32 i = 0; i < ARRAY_COUNT(frameworks) && !found.count && roots.sdk.len; ++i) {
        dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(frameworks[i]), &roots, &found);
    }
    String collections = str_make("", 0), runtime = str_make("", 0);
    for (u32 i = 0; i < found.count; ++i) {
        if (str_eq_nocase(path_file_name(found.paths[i]), STR("System.Collections.dll"))) collections = found.paths[i];
        if (str_eq_nocase(path_file_name(found.paths[i]), STR("System.Runtime.dll"))) runtime = found.paths[i];
    }
    if (!collections.len || !runtime.len) {
        printf("dotnet: no .NET reference pack here; real assemblies not checked\n");
        memory_shutdown(&memory);
        return;
    }
    DotnetNamespaces ns = {};
    DotnetTypes types = {};
    CHECK(dotnet_namespaces_init(&ns, &memory.permanent) && dotnet_types_init(&types, &memory.permanent));
    String paths[2] = { collections, runtime };
    for (u32 i = 0; i < 2; ++i) {
        String image;
        ArenaMark mark = arena_mark(&memory.files);
        CHECK(platform_read_file(&memory.files, &memory.scratch, paths[i], &image));
        types.assembly = i;
        CHECK(dotnet_read_assembly(image, &ns, &types));
        arena_restore(mark);
    }
    static char text[DOTNET_SOURCE_BYTES];
    DotnetSource out;
    memset(&out, 0, sizeof(out));
    out.text = text;
    out.capacity = sizeof(text);
    u32 list = dotnet_types_find(&types, dotnet_namespaces_find(&ns, STR("System.Collections.Generic")), STR("List"));
    CHECK(list != INVALID_INDEX && types.type_assembly[list] == 0);
    if (list != INVALID_INDEX) {
        CHECK(sdk_type_source(&memory, collections, &ns, &types, list, "Add", &out));
        String src = str_make(out.text, out.length);
        u32 head = str_find(src, STR("    public class List<T> : "), 0);
        CHECK(head != INVALID_INDEX && str_find(src, STR("IList<T>"), head) != INVALID_INDEX);
        CHECK(source_has_line(src, "namespace System.Collections.Generic") && source_has_line(src, "public List();") &&
              source_has_line(src, "public int Count { get; }") &&
              source_has_line(src, "public T this[int index] { get; set; }") &&
              source_has_line(src, "public void Add(T item);"));
        CHECK(!out.truncated && source_line_at(src, out.line, out.column, "Add(T item)"));
    }
    u32 string_type = dotnet_types_find(&types, dotnet_namespaces_find(&ns, STR("System")), STR("String"));
    CHECK(string_type != INVALID_INDEX && types.type_assembly[string_type] == 1);
    if (string_type != INVALID_INDEX) {
        CHECK(sdk_type_source(&memory, runtime, &ns, &types, string_type, "Length", &out));
        String src = str_make(out.text, out.length);
        CHECK(str_find(src, STR("    public sealed class String : "), 0) != INVALID_INDEX);
        CHECK(source_has_line(src, "public static readonly string Empty;") &&
              source_has_line(src, "public int Length { get; }") &&
              source_has_line(src, "public char this[int index] { get; }") &&
              source_has_line(src, "public int IndexOf(char value);"));
        CHECK(source_line_at(src, out.line, out.column, "Length { get; }"));
    }
    memory_shutdown(&memory);
}

static b32 test_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The kind of the `nth` (0-based) whole-word occurrence of `word` in `text`.
static u8 kind_of_nth(const char* text, const u8* kinds, const char* word, u32 nth) {
    size_t n = strlen(word);
    for (const char* at = strstr(text, word); at; at = strstr(at + 1, word)) {
        b32 starts = at == text || !test_word_char(at[-1]);
        b32 ends = !test_word_char(at[n]);
        if (!starts || !ends) continue;
        if (nth-- == 0) return kinds[at - text];
    }
    return 0xFF;
}

// Classifies C# `text` and colors its locals and parameters, as the editor
// does after the type passes.
static void color_csharp_locals(const char* text, u8* kinds) {
    static wchar_t wide[4096];
    static u8 wide_kinds[4096];
    u32 length = (u32)strlen(text);
    if (length > 4096) return;
    syntax_classify_utf8(text, length, SYNTAX_LANG_CSHARP, wide, wide_kinds, kinds);
    symbol_colors_apply_locals(text, length, kinds);
}

// C# colors its locals and parameters, where they are declared and where
// they are used in their scope, as Visual Studio does; members, types and
// names out of scope keep their colors.
static void test_csharp_locals(void) {
    static u8 kinds[4096];
    // Top-level statements (the user's Program.cs).
    const char* program =
        "using Microsoft.Extensions.AI;\n"
        "using OllamaSharp;\n"
        "\n"
        "IChatClient chatClient = new OllamaApiClient(uriString: \"http://localhost:11434\", defaultModel: \"x\");\n"
        "\n"
        "int count = 0;\n"
        "List<ChatMessage> messages = [];\n"
        "while (count < 10)\n"
        "{\n"
        "    Console.Write(\"\\n(\" + (count + 1) + \") User Input: \");\n"
        "    string? userInput = Console.ReadLine();\n"
        "    if (userInput == null) continue;\n"
        "    messages.Add(new ChatMessage(Microsoft.Extensions.AI.ChatRole.User, userInput));\n"
        "    ChatOptions options = new ChatOptions()\n"
        "    {\n"
        "        Temperature = 0.7f,\n"
        "    };\n"
        "    ChatResponse response = await chatClient.GetResponseAsync(messages);\n"
        "    Console.WriteLine(\"Assistant: \" + response.Text);\n"
        "    ++count;\n"
        "}\n";
    color_csharp_locals(program, kinds);
    static const char* const locals[] = { "chatClient", "count", "messages", "userInput", "options", "response" };
    for (u32 i = 0; i < ARRAY_COUNT(locals); ++i) {
        for (u32 n = 0; kind_of_nth(program, kinds, locals[i], n) != 0xFF; ++n) {
            CHECK(kind_of_nth(program, kinds, locals[i], n) == SYNTAX_VARIABLE);
        }
        CHECK(kind_of_nth(program, kinds, locals[i], 0) == SYNTAX_VARIABLE);
    }
    CHECK(kind_of(program, kinds, "IChatClient") == SYNTAX_TEXT && kind_of(program, kinds, "ChatOptions") == SYNTAX_TEXT);
    CHECK(kind_of(program, kinds, "Temperature") == SYNTAX_TEXT);   // a member it initializes
    CHECK(kind_of(program, kinds, "Text") == SYNTAX_TEXT);          // response.Text
    CHECK(kind_of(program, kinds, "uriString") == SYNTAX_TEXT && kind_of(program, kinds, "User,") == SYNTAX_TEXT);
    CHECK(kind_of(program, kinds, "GetResponseAsync") == SYNTAX_FUNCTION);
    CHECK(kind_of(program, kinds, "Console") == SYNTAX_TEXT && kind_of(program, kinds, "int") == SYNTAX_TYPE);

    // Members are not locals; parameters are, in their method only; a
    // block's locals end with it.
    const char* members =
        "namespace N;\n"
        "class C<T> where T : class {\n"
        "    int field = 1;\n"
        "    string Name => field.ToString();\n"
        "    public C(int size, string[] args) { field = size; var copy = args; }\n"
        "    void M(List<int> items, out int found, int start = 0) {\n"
        "        found = 0;\n"
        "        for (int i = start; i < items.Count; i++) { found += i; }\n"
        "        i = 2; size = 3;\n"
        "        foreach (var item in items) found += item;\n"
        "        item = 1;\n"
        "        if (int.TryParse(\"1\", out var parsed)) { }\n"
        "        parsed = 2;\n"
        "        if (o is string text && text.Length > 0) { }\n"
        "        try { } catch (Exception e) { Log(e); }\n"
        "        e = null;\n"
        "        int a = 1, b = a;\n"
        "        var squares = items.Select(x => x * x).Where((v, k) => v > k);\n"
        "        var q = from row in items let half = row / 2 select half;\n"
        "        var (lo, hi) = (1, 2); lo = hi;\n"
        "        { int inner = 1; }\n"
        "        inner = 2;\n"
        "        this.found = a + b;\n"
        "    }\n"
        "    int Other() => size;\n"
        "}\n";
    color_csharp_locals(members, kinds);
    CHECK(kind_of_nth(members, kinds, "field", 0) == SYNTAX_TEXT && kind_of_nth(members, kinds, "field", 1) == SYNTAX_TEXT &&
          kind_of_nth(members, kinds, "field", 2) == SYNTAX_TEXT);
    CHECK(kind_of(members, kinds, "Name") == SYNTAX_TEXT);
    CHECK(kind_of_nth(members, kinds, "size", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "size", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "size", 2) == SYNTAX_TEXT && kind_of_nth(members, kinds, "size", 3) == SYNTAX_TEXT);
    CHECK(kind_of_nth(members, kinds, "args", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "copy", 0) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "items", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "items", 3) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "start", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "start", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "found", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "found", 3) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "found", 4) == SYNTAX_TEXT);    // this.found
    CHECK(kind_of_nth(members, kinds, "i", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "i", 3) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "i", 4) == SYNTAX_TEXT);        // after its loop
    CHECK(kind_of_nth(members, kinds, "item", 1) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "item", 2) == SYNTAX_TEXT);
    CHECK(kind_of_nth(members, kinds, "parsed", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "parsed", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "text", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "text", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "Length", 0) == SYNTAX_TEXT);
    CHECK(kind_of_nth(members, kinds, "e", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "e", 1) == SYNTAX_VARIABLE &&
          kind_of_nth(members, kinds, "e", 2) == SYNTAX_TEXT);
    CHECK(kind_of_nth(members, kinds, "a", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "b", 0) == SYNTAX_VARIABLE &&
          kind_of_nth(members, kinds, "a", 1) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "b", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "x", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "x", 2) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "v", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "k", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "row", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "half", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "lo", 1) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "hi", 1) == SYNTAX_VARIABLE);
    CHECK(kind_of_nth(members, kinds, "inner", 0) == SYNTAX_VARIABLE && kind_of_nth(members, kinds, "inner", 1) == SYNTAX_TEXT);
    CHECK(kind_of(members, kinds, "Select") == SYNTAX_FUNCTION && kind_of(members, kinds, "Count") == SYNTAX_TEXT);

    // Every input is hostile: unbalanced and cut-off text colors what it
    // can, and the same text colors the same way every time.
    static const char* const broken[] = { "}}}} int a = 1; a", "void F(int a", "List<List<int x = 1;", "(((((x =>",
                                          "int a = 1, ", "for (int i", "x => => =>", "" };
    for (u32 i = 0; i < ARRAY_COUNT(broken); ++i) color_csharp_locals(broken[i], kinds);
    color_csharp_locals(broken[0], kinds);
    CHECK(kind_of_nth(broken[0], kinds, "a", 0) == SYNTAX_VARIABLE && kind_of_nth(broken[0], kinds, "a", 1) == SYNTAX_VARIABLE);
    symbol_colors_apply_locals(0, 5, kinds);
    symbol_colors_apply_locals(program, 5, 0);
    static u8 again[4096];
    color_csharp_locals(members, kinds);
    color_csharp_locals(members, again);
    CHECK(memcmp(kinds, again, strlen(members)) == 0);

    // Full is not fatal: names beyond the capacity color where declared.
    static char many[64 * 1024];
    u32 n = 0;
    for (u32 i = 0; i < 600 && n + 64 < sizeof(many); ++i) n += (u32)snprintf(many + n, sizeof(many) - n, "int v%u = 0;\n", i);
    n += (u32)snprintf(many + n, sizeof(many) - n, "v0 = v599;\n");
    static wchar_t wide[sizeof(many)];
    static u8 wide_kinds[sizeof(many)];
    static u8 many_kinds[sizeof(many)];
    syntax_classify_utf8(many, n, SYNTAX_LANG_CSHARP, wide, wide_kinds, many_kinds);
    symbol_colors_apply_locals(many, n, many_kinds);
    const char* last = strstr(many, "v0 = v599");
    CHECK(last && many_kinds[last - many] == SYNTAX_VARIABLE);
    const char* decl = strstr(many, "int v599");
    CHECK(decl && many_kinds[decl - many + 4] == SYNTAX_VARIABLE);
}

// Classifies C# `text` and colors it with the assemblies' types, as the
// editor does.
static void color_csharp(const DotnetColors* colors, const char* text, u8* kinds) {
    static wchar_t wide[4096];
    static u8 wide_kinds[4096];
    u32 length = (u32)strlen(text);
    if (length > 4096) return;
    syntax_classify_utf8(text, length, SYNTAX_LANG_CSHARP, wide, wide_kinds, kinds);
    symbol_colors_apply_dotnet(colors, text, length, kinds);
}

// C# colors the types of its reference assemblies where the document can
// see them, as Visual Studio does, and the values of their enums.
static void test_dotnet_colors(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(32);   // the types and their colors
    CHECK(memory_init(&memory, budget));
    DotnetNamespaces ns = {};
    DotnetTypes types = {};
    static DotnetColors colors;
    memset(&colors, 0, sizeof(colors));
    u32* scratch = (u32*)arena_push(&memory.permanent, DOTNET_COLOR_SCRATCH, 64);
    CHECK(dotnet_namespaces_init(&ns, &memory.permanent) && dotnet_types_init(&types, &memory.permanent) &&
          dotnet_colors_init(&colors, &memory.permanent) && scratch);
    if (!scratch || !colors.chars) {
        memory_shutdown(&memory);
        return;
    }
    // Nothing read: nothing colors, nothing breaks.
    dotnet_colors_build(&colors, &ns, &types, scratch);
    static u8 kinds[4096];
    const char* plain = "using Acme.Widgets; class C { Gadget g; }";
    color_csharp(&colors, plain, kinds);
    CHECK(kind_of(plain, kinds, "Gadget") == SYNTAX_TEXT);
    color_csharp(0, plain, kinds);
    CHECK(kind_of(plain, kinds, "Gadget") == SYNTAX_TEXT);

    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", "SprocketAttribute");
    CHECK(size && dotnet_read_assembly(str_make((const char*)image, size), &ns, &types));
    dotnet_colors_build(&colors, &ns, &types, scratch);
    CHECK(colors.type_count == types.type_count && colors.type_count == 5 && colors.value_count == 2 &&
          !colors.truncated);
    u32 acme = dotnet_colors_namespace(&colors, DOTNET_COLOR_ROOT, STR("Acme"));
    u32 widgets = dotnet_colors_namespace_named(&colors, STR("Acme.Widgets"));
    CHECK(acme != INVALID_INDEX && widgets != INVALID_INDEX &&
          dotnet_colors_namespace(&colors, acme, STR("Widgets")) == widgets);
    CHECK(dotnet_colors_namespace(&colors, DOTNET_COLOR_ROOT, STR("Widgets")) == INVALID_INDEX &&
          dotnet_colors_namespace_named(&colors, STR("Acme.Nope")) == INVALID_INDEX &&
          dotnet_colors_namespace_named(&colors, STR("Acme.")) == INVALID_INDEX &&
          dotnet_colors_namespace_named(&colors, STR("")) == INVALID_INDEX);
    u32 color = dotnet_colors_type_in(&colors, widgets, STR("Color"));
    u32 gadget = dotnet_colors_type_in(&colors, widgets, STR("Gadget"));
    CHECK(color != INVALID_INDEX && gadget != INVALID_INDEX && colors.type_kind[color] == SYMBOL_ENUM &&
          colors.type_kind[gadget] == SYMBOL_CLASS);
    CHECK(dotnet_colors_type_in(&colors, acme, STR("Gadget")) == INVALID_INDEX &&
          dotnet_colors_type_in(&colors, widgets, STR("Internal")) == INVALID_INDEX);
    CHECK(dotnet_colors_value(&colors, color, STR("Red")) && dotnet_colors_value(&colors, color, STR("Blue")) &&
          !dotnet_colors_value(&colors, color, STR("Green")) &&
          !dotnet_colors_value(&colors, gadget, STR("Default")));

    // Imported: types, a base, an interface, `new T()`, enum values.
    const char* doc =
        "using Acme.Widgets;\n"
        "// Gadget in a comment\n"
        "class C : FancyGadget {\n"
        "    Gadget g = new Gadget();\n"
        "    IThing t;\n"
        "    Color c = Color.Red, d = Color.Green;\n"
        "    string s = \"Gadget\";\n"
        "    void M() { g.Gadget(); this.IThing = 1; g.Spin(); Gadget.Create(); Widget w; }\n"
        "}\n";
    color_csharp(&colors, doc, kinds);
    CHECK(kind_of(doc, kinds, "using") == SYNTAX_KEYWORD);
    CHECK(kind_of(doc, kinds, "Acme") == SYNTAX_TEXT && kind_of(doc, kinds, "Widgets;") == SYNTAX_TEXT);
    CHECK(kind_of(doc, kinds, "Gadget in") == SYNTAX_COMMENT && kind_of(doc, kinds, "\"Gadget") == SYNTAX_STRING);
    CHECK(kind_of(doc, kinds, "FancyGadget") == SYNTAX_TYPE && kind_of(doc, kinds, "Gadget g") == SYNTAX_TYPE);
    CHECK(kind_of(doc, kinds, "Gadget()") == SYNTAX_TYPE);           // constructed, not called
    // Interfaces and enums in Visual Studio's color of theirs.
    CHECK(kind_of(doc, kinds, "IThing t") == SYNTAX_INTERFACE && kind_of(doc, kinds, "Color c") == SYNTAX_INTERFACE);
    CHECK(kind_of(doc, kinds, "Color.Red") == SYNTAX_INTERFACE && kind_of(doc, kinds, "Red") == SYNTAX_ENUMERATOR);
    CHECK(kind_of(doc, kinds, "Green") == SYNTAX_TEXT);              // not one of its values
    CHECK(kind_of(doc, kinds, "Gadget(); this") == SYNTAX_FUNCTION); // g.Gadget(): a member
    CHECK(kind_of(doc, kinds, "IThing =") == SYNTAX_TEXT);           // this.IThing
    CHECK(kind_of(doc, kinds, "Spin") == SYNTAX_FUNCTION && kind_of(doc, kinds, "Create") == SYNTAX_FUNCTION);
    CHECK(kind_of(doc, kinds, "Gadget.Create") == SYNTAX_TYPE && kind_of(doc, kinds, "Widget w") == SYNTAX_TEXT);

    // Not imported: only qualified names color.
    const char* qualified =
        "class C { Gadget a; Acme.Widgets.Gadget b; global::Acme.Widgets.IThing c; Acme.Gadget d;\n"
        "  object e = new Acme.Widgets.FancyGadget(); Acme.Widgets.Color f = Acme.Widgets.Color.Blue; }";
    color_csharp(&colors, qualified, kinds);
    CHECK(kind_of(qualified, kinds, "Gadget a") == SYNTAX_TEXT);
    CHECK(kind_of(qualified, kinds, "Gadget b") == SYNTAX_TYPE && kind_of(qualified, kinds, "IThing") == SYNTAX_INTERFACE);
    CHECK(kind_of(qualified, kinds, "Acme") == SYNTAX_TEXT && kind_of(qualified, kinds, "Widgets") == SYNTAX_TEXT);
    CHECK(kind_of(qualified, kinds, "Gadget d") == SYNTAX_TEXT);     // not in Acme
    CHECK(kind_of(qualified, kinds, "FancyGadget") == SYNTAX_TYPE && kind_of(qualified, kinds, "Color f") == SYNTAX_INTERFACE);
    CHECK(kind_of(qualified, kinds, "Blue") == SYNTAX_ENUMERATOR);

    // A namespace the document declares sees its types and its parents';
    // `using static`, aliases and using statements import nothing.
    const char* declared = "namespace Acme.Widgets.Tests { class T { Gadget g; } }";
    color_csharp(&colors, declared, kinds);
    CHECK(kind_of(declared, kinds, "Gadget") == SYNTAX_TYPE);
    const char* scoped = "namespace Acme.Widgets;\nclass T { Gadget g; }";
    color_csharp(&colors, scoped, kinds);
    CHECK(kind_of(scoped, kinds, "Gadget") == SYNTAX_TYPE);
    const char* other =
        "using static Acme.Widgets.Gadget;\nusing W = Acme.Widgets;\nclass T { void M() { using (Acme.Widgets x) { }\n"
        "  using var y = 1; Gadget g; W.Gadget h; } }";
    color_csharp(&colors, other, kinds);
    CHECK(kind_of(other, kinds, "Gadget g") == SYNTAX_TEXT && kind_of(other, kinds, "Gadget;") == SYNTAX_TYPE);
    const char* global = "global using Acme.Widgets;\nclass T { Gadget g; }";
    color_csharp(&colors, global, kinds);
    CHECK(kind_of(global, kinds, "Gadget") == SYNTAX_TYPE);

    // Implicit usings: System's types color without a directive.
    static u8 system[8192];
    u32 system_size = test_library(system, sizeof(system), "System", "Console");
    CHECK(system_size && dotnet_read_assembly(str_make((const char*)system, system_size), &ns, &types));
    dotnet_colors_build(&colors, &ns, &types, scratch);
    CHECK(colors.type_count == 10 && colors.value_count == 4 && !colors.truncated);
    const char* implicit = "class P { static void Main() { Console.WriteLine(); System.Gadget g; } }";
    color_csharp(&colors, implicit, kinds);
    CHECK(kind_of(implicit, kinds, "Console") == SYNTAX_TYPE && kind_of(implicit, kinds, "WriteLine") == SYNTAX_FUNCTION);
    CHECK(kind_of(implicit, kinds, "System") == SYNTAX_TEXT && kind_of(implicit, kinds, "Gadget") == SYNTAX_TYPE);

    // Attributes name XAttribute; preprocessor lines are not code.
    const char* attributes =
        "using Acme.Widgets;\n[Sprocket] class A { }\n[Serializable, Sprocket(1)] class B { }\n"
        "#region Gadget\n[return: Sprocket] int M() => x[Sprocket];\n";
    color_csharp(&colors, attributes, kinds);
    CHECK(kind_of(attributes, kinds, "Sprocket]") == SYNTAX_TYPE && kind_of(attributes, kinds, "Sprocket(") == SYNTAX_TYPE);
    CHECK(kind_of(attributes, kinds, "Gadget") == SYNTAX_TEXT && kind_of(attributes, kinds, "Sprocket] int") == SYNTAX_TYPE);
    CHECK(kind_of(attributes, kinds, "Sprocket];") == SYNTAX_TYPE);   // x[Sprocket] is lexically the same

    // Deterministic: the same text colors the same way every time.
    static u8 again[4096];
    color_csharp(&colors, doc, again);
    color_csharp(&colors, doc, kinds);
    CHECK(memcmp(kinds, again, strlen(doc)) == 0);

    // Full is not fatal: enum values beyond the capacity are dropped, and
    // the colors say so.
    dotnet_namespaces_clear(&ns);
    dotnet_types_clear(&types);
    CHECK(dotnet_namespaces_add(&ns, STR("Big.Space")));
    const u32 values = DOTNET_COLOR_VALUES + 4464;
    memcpy(types.chars, "Big", 3);
    types.name_start[0] = 0;
    types.name_len[0] = 3;
    types.chars_used = 3;
    for (u32 i = 0; i < values; ++i) {
        char name[16];
        u32 n = (u32)snprintf(name, sizeof(name), "V%05u", i);
        memcpy(types.chars + types.chars_used, name, n);
        types.name_start[i + 1] = types.chars_used;
        types.name_len[i + 1] = (u8)n;
        types.chars_used += n;
        types.member_name[i] = i + 1;
        types.member_kind[i] = SYMBOL_ENUMERATOR;
        types.member_flags[i] = DOTNET_MEMBER_STATIC;
    }
    types.name_count = values + 1;
    types.member_count = values;
    types.type_count = 1;
    types.type_name[0] = 0;
    types.type_namespace[0] = (u16)dotnet_namespaces_find(&ns, STR("Big.Space"));
    types.type_kind[0] = SYMBOL_ENUM;
    types.type_first[0] = 0;
    types.type_member_count[0] = values;
    dotnet_colors_build(&colors, &ns, &types, scratch);
    CHECK(colors.truncated && colors.value_count == DOTNET_COLOR_VALUES && colors.type_count == 1);
    const char* big = "using Big.Space; class C { Big a = Big.V00001; Big b = Big.V69999; }";
    color_csharp(&colors, big, kinds);
    CHECK(kind_of(big, kinds, "Big a") == SYNTAX_INTERFACE && kind_of(big, kinds, "V00001") == SYNTAX_ENUMERATOR);
    CHECK(kind_of(big, kinds, "V69999") == SYNTAX_TEXT);
    // A damaged DotnetTypes (indices out of range) builds what is valid.
    types.type_member_count[0] = 0xFFFFFFFFu;
    types.member_name[1] = 0xFFFFFFF0u;
    types.type_count = 2;
    types.type_name[1] = 0xFFFFFFF0u;
    types.type_namespace[1] = 0xFFF0;
    dotnet_colors_build(&colors, &ns, &types, scratch);
    CHECK(colors.type_count == 1 && colors.value_count == DOTNET_COLOR_VALUES);

    // Every input is hostile: damaged assemblies build colors that stay in
    // bounds, and any text colors without reading past it.
    static u8 copy[8192];
    u32 seed = 777;
    for (u32 round = 0; round < 2000; ++round) {
        memcpy(copy, image, size);
        for (u32 k = 0; k < 4; ++k) {
            seed = seed * 1103515245u + 12345u;
            u32 at = 0x248 + (seed >> 8) % (size - 0x248);
            seed = seed * 1103515245u + 12345u;
            copy[at] = (u8)(seed >> 16);
        }
        dotnet_namespaces_clear(&ns);
        dotnet_types_clear(&types);
        dotnet_read_assembly(str_make((const char*)copy, size), &ns, &types);
        dotnet_colors_build(&colors, &ns, &types, scratch);
        CHECK(colors.type_count <= types.type_count && colors.ns_count == ns.count);
        for (u32 i = 0; i < colors.type_count; ++i) {
            CHECK(colors.type_namespace[i] < colors.ns_count &&
                  colors.type_start[i] + colors.type_len[i] <= colors.chars_used);
        }
        for (u32 i = 0; i < colors.value_count; ++i) CHECK(colors.value_type[i] < colors.type_count);
        color_csharp(&colors, doc, kinds);
    }
    static char garbage[1024];
    for (u32 round = 0; round < 500; ++round) {
        for (u32 i = 0; i + 1 < sizeof(garbage); ++i) {
            seed = seed * 1103515245u + 12345u;
            static const char alphabet[] = "Gadget.Color Red:[](),;{}\"/*#\n@global using namespace new \xC3\xA9";
            garbage[i] = alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
        }
        garbage[sizeof(garbage) - 1] = 0;
        color_csharp(&colors, garbage, kinds);
    }
    memory_shutdown(&memory);
}

static void test_dotnet_versions(void) {
    CHECK(dotnet_version_compare(STR("10.0.2"), STR("9.0.11")) > 0);
    CHECK(dotnet_version_compare(STR("9.0.11"), STR("9.0.2")) > 0);
    CHECK(dotnet_version_compare(STR("1.2"), STR("1.2.0")) == 0);
    CHECK(dotnet_version_compare(STR("1.2.0-rc.1"), STR("1.2.0")) < 0);
    CHECK(dotnet_version_compare(STR("1.2.0-beta"), STR("1.2.0-alpha")) > 0);
    CHECK(dotnet_version_compare(STR("13.0.3"), STR("13.0.3")) == 0);
    CHECK(dotnet_version_compare(STR(""), STR("0")) == 0);
}

// What the C# projects compile against, and where those assemblies are.
static void test_dotnet_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_dotnet_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    const char* slnx = "<Solution>\n  <Project Path=\"App/App.csproj\" />\n  <Project Path=\"Old/Old.csproj\" />\n"
                       "  <Project Path=\"Native/Native.vcxproj\" />\n</Solution>\n";
    const char* app = "<Project Sdk=\"Microsoft.NET.Sdk.Web\">\n  <PropertyGroup>\n"
                      "    <TargetFrameworks>net10.0;net8.0</TargetFrameworks>\n    <UseWPF>true</UseWPF>\n"
                      "  </PropertyGroup>\n  <ItemGroup>\n    <PackageReference Include=\"Anthropic\" Version=\"1.2.0\" />\n"
                      "    <PackageReference Include=\"Newtonsoft.Json\" />\n"
                      "    <Reference Include=\"Lib\"><HintPath>..\\libs\\Lib.dll</HintPath></Reference>\n"
                      "    <FrameworkReference Include=\"Microsoft.AspNetCore.App\" />\n  </ItemGroup>\n</Project>\n";
    const char* old = "<Project ToolsVersion=\"15.0\">\n  <PropertyGroup>\n"
                      "    <TargetFrameworkVersion>v4.7.2</TargetFrameworkVersion>\n  </PropertyGroup>\n"
                      "  <ItemGroup>\n    <PackageReference Include=\"Anthropic\" Version=\"1.2.0\" />\n"
                      "  </ItemGroup>\n</Project>\n";
    String sol_path = test_put_file(&memory, root, "Game.slnx", slnx, (u32)strlen(slnx));
    CHECK(test_put_file(&memory, root, "App/App.csproj", app, (u32)strlen(app)).len);
    CHECK(test_put_file(&memory, root, "Old/Old.csproj", old, (u32)strlen(old)).len);
    CHECK(test_put_file(&memory, root, "Native/Native.vcxproj", "<Project />", 11).len);
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    static char spec[DOTNET_SPEC_CAPACITY];
    b32 truncated = 1;
    u32 length = dotnet_solution_spec(&sol, &memory.scratch, spec, sizeof(spec), &truncated);
    String s = str_make(spec, length);
    String lib = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "libs" PATH_SEP_STR "Lib.dll"));
    String lib_line = str_concat3(&memory.permanent, STR("A "), lib, STR("\n"));
    CHECK(!truncated && length == strlen(spec));
    CHECK(str_find(s, STR("F net10.0\nF net8.0\n"), 0) != INVALID_INDEX);
    CHECK(str_find(s, STR("R Microsoft.AspNetCore.App\n"), 0) != INVALID_INDEX);
    CHECK(str_find(s, STR("R Microsoft.WindowsDesktop.App\n"), 0) != INVALID_INDEX);
    CHECK(str_find(s, STR("P Anthropic 1.2.0\n"), 0) != INVALID_INDEX);
    CHECK(str_find(s, STR("P Newtonsoft.Json\n"), 0) != INVALID_INDEX);
    CHECK(str_find(s, lib_line, 0) != INVALID_INDEX);
    CHECK(str_find(s, STR("F net472\n"), 0) != INVALID_INDEX);
    // Once each, though two projects (and the Web SDK) name them.
    u32 first = str_find(s, STR("P Anthropic"), 0);
    CHECK(first != INVALID_INDEX && str_find(s, STR("P Anthropic"), first + 1) == INVALID_INDEX);
    first = str_find(s, STR("R Microsoft.AspNetCore.App"), 0);
    CHECK(first != INVALID_INDEX && str_find(s, STR("R Microsoft.AspNetCore.App"), first + 1) == INVALID_INDEX);
    // Full is not fatal: what does not fit is left out whole.
    static char small[40];
    u32 small_length = dotnet_solution_spec(&sol, &memory.scratch, small, sizeof(small), &truncated);
    CHECK(truncated && small_length < sizeof(small) && small[small_length] == 0 &&
          (small_length == 0 || small[small_length - 1] == '\n'));
    memory_reset_solution(&memory);

    // The SDK's targeting packs, the global packages folder and assembly
    // files, laid out like the real ones.
    static const char* const files[] = {
        "sdk/packs/Microsoft.NETCore.App.Ref/9.0.5/ref/net9.0/Old.dll",
        "sdk/packs/Microsoft.NETCore.App.Ref/10.0.2/ref/net10.0/System.Runtime.dll",
        "sdk/packs/Microsoft.NETCore.App.Ref/10.0.2/ref/net10.0/System.Runtime.xml",
        "sdk/packs/Microsoft.NETCore.App.Ref/10.0.3-rc.1/ref/net10.0/Preview.dll",
        "sdk/packs/Microsoft.AspNetCore.App.Ref/10.0.2/ref/net10.0/Web.dll",
        "pkgs/anthropic/1.2.0/lib/net8.0/Anthropic.dll",
        "pkgs/anthropic/1.2.0/lib/netstandard2.0/Anthropic.Old.dll",
        "pkgs/anthropic/1.2.0/lib/net11.0/Anthropic.Future.dll",
        "pkgs/anthropic/1.2.0/lib/net8.0-android/Anthropic.Android.dll",
        "pkgs/newtonsoft.json/13.0.1/lib/netstandard2.0/Old.Json.dll",
        "pkgs/newtonsoft.json/13.0.3/lib/netstandard2.0/Newtonsoft.Json.dll",
        "pkgs/newtonsoft.json/14.0.0-beta/lib/netstandard2.0/Beta.Json.dll",
        "pkgs/refs/2.0.0/ref/net6.0/Refs.dll",
        "pkgs/refs/2.0.0/lib/net6.0/Refs.Impl.dll",
        "libs/Lib.dll",
    };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) CHECK(test_put_file(&memory, root, files[i], "x", 1).len);
    char text[4096];
    snprintf(text, sizeof(text),
             "S %.*s%csdk\nN %.*s%cpkgs\nF net10.0\nF netstandard2.0\nR Microsoft.AspNetCore.App\n"
             "P Anthropic 1.2.0\nP Newtonsoft.Json\nP Refs [2.0,3.0)\nP Missing 1.0.0\nA %.*s\nA %.*s%cnone.dll\n",
             (int)root.len, root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP, (int)lib.len, lib.data,
             (int)root.len, root.data, PATH_SEP);
    DotnetRoots roots;
    memset(&roots, 0, sizeof(roots));
    DotnetAssemblies found;
    ArenaMark mark = arena_mark(&memory.permanent);
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &found);
    CHECK(memory.scratch.used == 0 && !found.truncated);
    static const char* const expected[] = { "System.Runtime.dll", "Web.dll", "Anthropic.dll", "Newtonsoft.Json.dll",
                                            "Refs.dll", "Lib.dll" };
    CHECK(found.count == ARRAY_COUNT(expected));
    for (u32 i = 0; i < ARRAY_COUNT(expected) && i < found.count; ++i) {
        CHECK(path_file_name(found.paths[i]) == str_cstr(expected[i]));
    }
    // The newest stable pack of the targeted .NET wins.
    if (found.count) CHECK(str_find(found.paths[0], STR("10.0.2"), 0) != INVALID_INDEX);
    // The same files hash the same.
    DotnetAssemblies again;
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &again);
    CHECK(again.count == found.count && again.hash == found.hash);
    // Missing roots and names add nothing.
    dotnet_resolve(&memory.permanent, &memory.scratch, STR("F net10.0\nP Anthropic 1.2.0\nA relative.dll\nQ\n"),
                   &roots, &again);
    CHECK(again.count == 0 && again.hash != found.hash);
    // A project file's package id or shared framework is a name, never a
    // path: one that climbs out of the packages or packs folder adds nothing.
    CHECK(test_put_file(&memory, root, "outside/1.0.0/lib/net8.0/Outside.dll", "x", 1).len);
    CHECK(test_put_file(&memory, root, "outside.Ref/10.0.2/ref/net10.0/Outside.Ref.dll", "x", 1).len);
    snprintf(text, sizeof(text),
             "S %.*s%csdk\nN %.*s%cpkgs\nF net10.0\nP ..%coutside 1.0.0\nP ../outside\nP %.*s%coutside\n"
             "P a..b\nP C:x\nP .hidden\nR ..%c..%coutside\n",
             (int)root.len, root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP, PATH_SEP, (int)root.len,
             root.data, PATH_SEP, PATH_SEP, PATH_SEP);
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &again);
    CHECK(again.count == 1 && !again.truncated);
    for (u32 i = 0; i < again.count; ++i) {
        CHECK(str_find(again.paths[i], STR("Outside"), 0) == INVALID_INDEX);
    }
    // Full is not fatal: paths that do not fit are left out, and it says so.
    static u8 tight[(u64)DOTNET_MAX_ASSEMBLIES * sizeof(String) + 64];
    Arena small_arena;
    arena_init(&small_arena, tight, sizeof(tight), "tight");
    snprintf(text, sizeof(text), "S %.*s%csdk\nN %.*s%cpkgs\nF net10.0\nP Anthropic 1.2.0\n", (int)root.len, root.data,
             PATH_SEP, (int)root.len, root.data, PATH_SEP);
    dotnet_resolve(&small_arena, &memory.scratch, str_cstr(text), &roots, &again);
    CHECK(again.truncated && again.count < 2 && memory.scratch.used == 0);

    // The packages a package depends on come too, as its .nuspec lists them
    // for the nearest framework: OllamaSharp brings Microsoft.Extensions.AI's
    // IChatClient, which the project never names.
    static const char* const deps[][2] = {
        { "pkgs/ollamasharp/5.5.0/lib/net8.0/OllamaSharp.dll", "x" },
        { "pkgs/ollamasharp/5.5.0/ollamasharp.nuspec",
          "<?xml version=\"1.0\"?>\n<package xmlns=\"http://schemas.microsoft.com/packaging/2013/05/nuspec.xsd\">"
          "<metadata><id>OllamaSharp</id><version>5.5.0</version><description>Long &amp; winding</description>"
          "<dependencies>"
          "<group targetFramework=\".NETStandard2.0\"><dependency id=\"Legacy.Only\" version=\"1.0.0\" /></group>"
          "<group targetFramework=\"net8.0\">"
          "<dependency id=\"Microsoft.Extensions.AI.Abstractions\" version=\"[10.8.0, )\" exclude=\"Build,Analyzers\" />"
          "<dependency id=\"Compile.Excluded\" version=\"1.0.0\" exclude=\"Compile\" />"
          "</group>"
          "<group targetFramework=\"net11.0\"><dependency id=\"Future.Only\" version=\"1.0.0\" /></group>"
          "</dependencies></metadata></package>" },
        // Anthropic asks for an older Abstractions: the highest asked for wins.
        { "pkgs/anthropic/1.2.0/anthropic.nuspec",
          "<package><metadata><dependencies><group targetFramework=\"net8.0\">"
          "<dependency id=\"microsoft.extensions.ai.abstractions\" version=\"10.5.1\" />"
          "</group></dependencies></metadata></package>" },
        { "pkgs/microsoft.extensions.ai.abstractions/10.5.1/lib/net8.0/Abstractions.Old.dll", "x" },
        { "pkgs/microsoft.extensions.ai.abstractions/10.8.0/lib/net8.0/Microsoft.Extensions.AI.Abstractions.dll", "x" },
        { "pkgs/microsoft.extensions.ai.abstractions/10.9.0/lib/net8.0/Abstractions.Newest.dll", "x" },
        // An old .nuspec without groups, and a cycle back to OllamaSharp.
        { "pkgs/microsoft.extensions.ai.abstractions/10.8.0/microsoft.extensions.ai.abstractions.nuspec",
          "<package><metadata><dependencies>"
          "<dependency id=\"Microsoft.Extensions.Primitives\" version=\"[10.0.10, )\" />"
          "<dependency id=\"OllamaSharp\" version=\"5.5.0\" />"
          "</dependencies></metadata></package>" },
        // No version asked for is there: the newest stable one is read.
        { "pkgs/microsoft.extensions.primitives/10.0.9/lib/netstandard2.0/Primitives.Old.dll", "x" },
        { "pkgs/microsoft.extensions.primitives/10.0.11/lib/netstandard2.0/Microsoft.Extensions.Primitives.dll", "x" },
        // A damaged .nuspec adds nothing more.
        { "pkgs/microsoft.extensions.primitives/10.0.11/microsoft.extensions.primitives.nuspec",
          "<package><metadata><dependencies><group targetFramework=\"net8.0\"><dependency id=\"..\\..\\outside\" "
          "version=\"1.0.0\"/><dependency id=" },
        { "pkgs/legacy.only/1.0.0/lib/netstandard2.0/Legacy.Only.dll", "x" },
        { "pkgs/future.only/1.0.0/lib/net8.0/Future.Only.dll", "x" },
        { "pkgs/compile.excluded/1.0.0/lib/net8.0/Compile.Excluded.dll", "x" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(deps); ++i) {
        CHECK(test_put_file(&memory, root, deps[i][0], deps[i][1], (u32)strlen(deps[i][1])).len);
    }
    snprintf(text, sizeof(text), "N %.*s%cpkgs\nF net10.0\nP Anthropic 1.2.0\nP OllamaSharp 5.5.0\n", (int)root.len,
             root.data, PATH_SEP);
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &again);
    CHECK(memory.scratch.used == 0 && !again.truncated);
    static const char* const transitive[] = { "Anthropic.dll", "OllamaSharp.dll", "Microsoft.Extensions.AI.Abstractions.dll",
                                              "Microsoft.Extensions.Primitives.dll" };
    CHECK(again.count == ARRAY_COUNT(transitive));
    for (u32 i = 0; i < ARRAY_COUNT(transitive) && i < again.count; ++i) {
        CHECK(path_file_name(again.paths[i]) == str_cstr(transitive[i]));
    }
    // The packages they depend on change what is read: the hash says so.
    DotnetAssemblies direct_only;
    snprintf(text, sizeof(text), "N %.*s%cpkgs\nF net10.0\nP Anthropic 1.2.0\n", (int)root.len, root.data, PATH_SEP);
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &direct_only);
    CHECK(direct_only.count == 2 && direct_only.hash != again.hash);
    if (direct_only.count == 2) CHECK(path_file_name(direct_only.paths[1]) == STR("Abstractions.Old.dll"));
    // A .NET Standard project reads the .NET Standard group.
    snprintf(text, sizeof(text), "N %.*s%cpkgs\nF netstandard2.0\nP OllamaSharp 5.5.0\n", (int)root.len, root.data,
             PATH_SEP);
    dotnet_resolve(&memory.permanent, &memory.scratch, str_cstr(text), &roots, &again);
    CHECK(again.count == 1 && again.count && path_file_name(again.paths[0]) == STR("Legacy.Only.dll"));
    arena_restore(mark);
    // The default roots name the usual folders.
    DotnetRoots defaults;
    dotnet_default_roots(&memory.permanent, &memory.scratch, &defaults);
#if defined(_WIN32)
    CHECK(str_ends_with_nocase(defaults.sdk, STR("dotnet")) && str_ends_with_nocase(defaults.packages, STR("packages")));
#endif
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

static void test_scaffold_csharp_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    // New C# projects are console applications, like Visual Studio's.
    String csproj = scaffold_csproj_text(a);
    CHECK(str_find(csproj, STR("    <OutputType>Exe</OutputType>\r\n    <TargetFramework>net10.0</TargetFramework>"), 0) !=
          INVALID_INDEX);
    CHECK_STR(scaffold_program_text(a), "// See https://aka.ms/new-console-template for more information\r\n"
                                        "Console.WriteLine(\"Hello, World!\");\r\n");
    // The NuGet.Config written with a project is recognized, however its
    // line endings and byte order mark went; one with nuget.org is not.
    String offline = scaffold_nuget_config_text(a);
    CHECK(scaffold_is_offline_nuget_config(offline));
    static char lf[1024];
    u32 n = 0;
    for (u32 i = 0; i < offline.len && n + 4 < sizeof(lf); ++i) {
        if (offline.data[i] != '\r') lf[n++] = offline.data[i];
    }
    CHECK(scaffold_is_offline_nuget_config(str_make(lf, n)));
    String bom = str_concat(a, STR("\xEF\xBB\xBF"), offline);
    CHECK(scaffold_is_offline_nuget_config(bom));
    CHECK(!scaffold_is_offline_nuget_config(str_make(lf, n - 2)));
    CHECK(!scaffold_is_offline_nuget_config(STR("")));
    String online = scaffold_nuget_online_text(a);
    CHECK(!scaffold_is_offline_nuget_config(online));
    CHECK(str_find(online, STR("<clear />\r\n    <add key=\"nuget.org\" value=\"https://api.nuget.org/v3/index.json\""),
                   0) != INVALID_INDEX);

    // Package ids, versions and assembly paths.
    CHECK(!scaffold_check_package(STR("Anthropic")) && !scaffold_check_package(STR("Microsoft.Extensions.AI_1-x")));
    CHECK(scaffold_check_package(STR("")) && scaffold_check_package(STR("a b")) && scaffold_check_package(STR(".a")) &&
          scaffold_check_package(STR("a-")) && scaffold_check_package(STR("a\"b")));
    static const char* const versions[] = { "", "1.2.3", "1.2.3-beta.1", "1.*", "*", "[1.0,2.0)", "(,1.0]" };
    for (u32 i = 0; i < ARRAY_COUNT(versions); ++i) CHECK(!scaffold_check_package_version(str_cstr(versions[i])));
    static const char* const bad_versions[] = { "v1", "1.0;x", "[1.0", "1.0\"", "latest", "1.0$(X)" };
    for (u32 i = 0; i < ARRAY_COUNT(bad_versions); ++i) CHECK(scaffold_check_package_version(str_cstr(bad_versions[i])));
    CHECK(scaffold_check_package_version(str_make("1\0", 2)));
#if defined(_WIN32)
    CHECK(!scaffold_check_assembly(STR("C:\\Libraries\\Lib.dll")));
    CHECK(scaffold_check_assembly(STR("C:\\Libraries\\Lib.txt")) && scaffold_check_assembly(STR("C:\\a|b.dll")));
#endif
    CHECK(scaffold_check_assembly(STR("")) && scaffold_check_assembly(STR("Lib.dll")));

    // References go in an <ItemGroup> of their own, as Visual Studio writes them.
    String out = str_make("", 0);
    const char* error = 0;
    CHECK(scaffold_add_reference(a, csproj, SCAFFOLD_PACKAGE_REFERENCE, STR("Anthropic"), STR("1.*"), &out, &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />"
                                        "\r\n  </ItemGroup>\r\n</Project>\r\n")));
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_PACKAGE_REFERENCE, STR("anthropic")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Anthropic")));
    CHECK(scaffold_add_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib"), STR("..\\libs\\Lib.dll"), &out,
                                 &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <Reference Include=\"Lib\">\r\n"
                                        "      <HintPath>..\\libs\\Lib.dll</HintPath>\r\n    </Reference>\r\n"
                                        "  </ItemGroup>\r\n</Project>\r\n")));
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("LIB")));
    CHECK(scaffold_has_reference(a, STR("<Project><ItemGroup><Reference Include=\"Lib, Version=1.0.0.0\" />"
                                        "</ItemGroup></Project>"),
                                 SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib")));
    CHECK(!scaffold_add_reference(a, STR("<Solution />"), SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR("1"), &out,
                                  &error) && error);
    CHECK(!scaffold_add_reference(a, csproj, SCAFFOLD_ITEM, STR("A"), STR("1"), &out, &error) && error);
    memory_shutdown(&f.memory);
}

// Removing a reference takes its item (and lines) out of the project and
// leaves the rest of the text as it was.
static void test_scaffold_removes_references(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    String out = str_make("", 0);
    const char* error = 0;
    String project = STR("<Project Sdk=\"Microsoft.NET.Sdk\">\r\n"
                         "  <ItemGroup>\r\n"
                         "    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />\r\n"
                         "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                         "  </ItemGroup>\r\n"
                         "  <ItemGroup>\r\n"
                         "    <Reference Include=\"Lib, Version=1.0.0.0, Culture=neutral\">\r\n"
                         "      <HintPath>..\\libs\\Lib.dll</HintPath>\r\n"
                         "    </Reference>\r\n"
                         "  </ItemGroup>\r\n"
                         "  <ItemGroup>\r\n"
                         "    <!-- the engine -->\r\n"
                         "    <ProjectReference Include=\"..\\Core\\Core.csproj\" />\r\n"
                         "  </ItemGroup>\r\n"
                         "</Project>\r\n");
    // A package among others: its line goes, the group stays.
    CHECK(scaffold_remove_reference(a, project, STR("PackageReference"), STR("anthropic"), &out, &error));
    CHECK(error == 0 && str_find(out, STR("Anthropic"), 0) == INVALID_INDEX);
    CHECK(str_starts_with(out, STR("<Project Sdk=\"Microsoft.NET.Sdk\">\r\n  <ItemGroup>\r\n"
                                   "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                                   "  </ItemGroup>\r\n  <ItemGroup>\r\n    <Reference")));
    CHECK(out.len == project.len - (u32)strlen("    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />\r\n"));
    // The last item of a group: the group goes too. An assembly is named
    // without its version.
    String no_lib = str_make("", 0);
    CHECK(scaffold_remove_reference(a, out, STR("Reference"), STR("lib"), &no_lib, &error));
    CHECK_STR(no_lib, "<Project Sdk=\"Microsoft.NET.Sdk\">\r\n"
                      "  <ItemGroup>\r\n"
                      "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                      "  </ItemGroup>\r\n"
                      "  <ItemGroup>\r\n"
                      "    <!-- the engine -->\r\n"
                      "    <ProjectReference Include=\"..\\Core\\Core.csproj\" />\r\n"
                      "  </ItemGroup>\r\n"
                      "</Project>\r\n");
    // A project by its path (any separator and case), or its file name; a
    // group with a comment in it stays.
    CHECK(scaffold_remove_reference(a, no_lib, STR("ProjectReference"), STR("../core/CORE.csproj"), &out, &error));
    CHECK(str_find(out, STR("ProjectReference"), 0) == INVALID_INDEX &&
          str_find(out, STR("  <ItemGroup>\r\n    <!-- the engine -->\r\n  </ItemGroup>\r\n"), 0) != INVALID_INDEX);
    CHECK(scaffold_remove_reference(a, no_lib, STR("ProjectReference"), STR("C:\\elsewhere\\Core.csproj"), &out,
                                    &error));
    // Line feeds and items on one line are kept as they are.
    CHECK(scaffold_remove_reference(a, STR("<Project>\n<ItemGroup><PackageReference Include=\"A\" />"
                                           "<PackageReference Include=\"B\"/></ItemGroup>\n</Project>\n"),
                                    STR("PackageReference"), STR("B"), &out, &error));
    CHECK_STR(out, "<Project>\n<ItemGroup><PackageReference Include=\"A\" /></ItemGroup>\n</Project>\n");
    CHECK(scaffold_remove_reference(a, STR("<Project>\n  <ItemGroup>\n    <PackageReference Include=\"A\" />\n"
                                           "  </ItemGroup>\n</Project>\n"),
                                    STR("PackageReference"), STR("A"), &out, &error));
    CHECK_STR(out, "<Project>\n</Project>\n");
    // Refused, saying why: not listed (another kind, or imported), listed
    // with others in one item, not a project, no name.
    CHECK(!scaffold_remove_reference(a, project, STR("Reference"), STR("Anthropic"), &out, &error) && error &&
          strstr(error, "does not list"));
    CHECK(!scaffold_remove_reference(a, STR("<Project><ItemGroup><PackageReference Include=\"A;B\" /></ItemGroup>"
                                            "</Project>"),
                                     STR("PackageReference"), STR("B"), &out, &error) &&
          error && strstr(error, "together"));
    CHECK(!scaffold_remove_reference(a, STR("<Solution><ItemGroup><PackageReference Include=\"A\" /></ItemGroup>"
                                            "</Solution>"),
                                     STR("PackageReference"), STR("A"), &out, &error) && error);
    CHECK(!scaffold_remove_reference(a, project, STR("PackageReference"), STR(" "), &out, &error) && error);
    // Damaged text never reads out of bounds.
    for (u32 cut = 0; cut < project.len; cut += 7) {
        scaffold_remove_reference(a, str_prefix(project, cut), STR("PackageReference"), STR("Anthropic"), &out,
                                  &error);
    }
    memory_shutdown(&f.memory);
}

static void test_scaffold_creates_csharp_programs_and_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_reference_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));

    // A C# project with its Program.cs.
    String tools = scaffold_path(&memory.permanent, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, SCAFFOLD_PROGRAM, 2, error,
                          sizeof(error)));
    String program = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE));
    String text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, program, &text) &&
          str_find(text, STR("Console.WriteLine(\"Hello, World!\");"), 0) != INVALID_INDEX);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<OutputType>Exe</OutputType>"), 0) != INVALID_INDEX);
    // A C++ project never gets one; without the flag a C# project does not.
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String bare = scaffold_path(&memory.permanent, sol_dir, STR("Bare"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, SCAFFOLD_PROGRAM, 3, error,
                          sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, bare, 0, 4, error, sizeof(error)));
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(core),
                                                     STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE))));
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(bare),
                                                     STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE))));
    // A Program.cs that exists is never overwritten: nothing is created.
    CHECK(test_put_file(&memory, sol_dir, "Taken/Program.cs", "// mine", 7).len);
    String taken = scaffold_path(&memory.permanent, sol_dir, STR("Taken"), SCAFFOLD_CSHARP_PROJECT, 1);
    String before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &before));
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, taken, SCAFFOLD_PROGRAM, 5, error,
                           sizeof(error)) &&
          strstr(error, "already exists"));
    CHECK(!platform_file_exists(scratch, taken) && platform_read_file(&memory.permanent, scratch, sol_path, &text) &&
          text == before);
    CHECK(files->used == 0 && scratch->used == 0);

    // A package: latest when no version is typed, and the NuGet.Config
    // written with the project now has nuget.org.
    CHECK(scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("Anthropic"), STR(""), error,
                                    sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<PackageReference Include=\"Anthropic\" Version=\"*\" />"), 0) != INVALID_INDEX);
    String nuget = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR "NuGet.Config"));
    CHECK(platform_read_file(&memory.permanent, scratch, nuget, &text) &&
          str_find(text, STR("api.nuget.org"), 0) != INVALID_INDEX);
    // The same package again (in any case) is refused and changes nothing.
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &before));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("anthropic"), STR("2.0"),
                                     error, sizeof(error)) &&
          strstr(error, "already references"));
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) && text == before);
    // Another package with a version; the user's own NuGet.Config is kept.
    String own_config = str_concat(&memory.permanent, path_directory(bare), STR(PATH_SEP_STR "NuGet.Config"));
    CHECK(platform_delete_file(scratch, own_config));
    CHECK(test_put_file(&memory, path_directory(bare), "NuGet.Config", "<configuration />", 17).len);
    CHECK(scaffold_create_reference(files, scratch, bare, SCAFFOLD_PACKAGE_REFERENCE, STR("Newtonsoft.Json"),
                                    STR(" 13.0.3 "), error, sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, bare, &text) &&
          str_find(text, STR("<PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />"), 0) !=
              INVALID_INDEX);
    CHECK(platform_read_file(&memory.permanent, scratch, own_config, &text) && text == STR("<configuration />"));
    // An assembly file: by its name, with a HintPath relative to the project.
    String lib = test_put_file(&memory, root, "libs/Lib.dll", "x", 1);
    CHECK(scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, lib, STR(""), error,
                                    sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<Reference Include=\"Lib\">\r\n      <HintPath>..\\..\\libs\\Lib.dll</HintPath>"), 0) !=
              INVALID_INDEX);
    // Refused: the same assembly, one that is missing, bad input, a C++
    // project, a project that is missing.
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, lib, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "already references"));
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.dll"));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, missing, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "does not exist"));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib.dll"), STR(""),
                                     error, sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("A B"), STR(""), error,
                                     sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR("1;2"), error,
                                     sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, core, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Only C# projects"));
    String lost = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Lost.csproj"));
    CHECK(!scaffold_create_reference(files, scratch, lost, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR(""), error,
                                     sizeof(error)));
    CHECK(files->used == 0 && scratch->used == 0);

    // The solution loads with the references.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 3);
    u32 references = 0;
    for (u32 i = 0; i < sol.reference_count; ++i) {
        const ProjectReference* r = &sol.references[i];
        if ((r->kind == REFERENCE_PACKAGE && r->name == STR("Anthropic") && r->detail == STR("*")) ||
            (r->kind == REFERENCE_ASSEMBLY && r->name == STR("Lib"))) {
            ++references;
        }
    }
    CHECK(references == 2);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// A C++ project references another C++ project of the solution the way
// Visual Studio's Add Reference writes it, so MSBuild builds that project
// first and links its .lib; the reference shows in the Solution Explorer and
// can be removed again.
static void test_scaffold_cpp_project_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* a = &memory.scratch;

    // The text: an <ItemGroup> of its own with the referenced project's GUID.
    String vcxproj = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1), 0);
    String out = str_make("", 0);
    const char* why = 0;
    CHECK(scaffold_add_reference(a, vcxproj, SCAFFOLD_PROJECT_REFERENCE, STR("..\\Engine\\Engine.vcxproj"),
                                 STR("{0a1b2c3d-0000-4000-8000-00000000abcd}"), &out, &why));
    CHECK(str_find(out, STR("  <ItemGroup>\r\n    <ProjectReference Include=\"..\\Engine\\Engine.vcxproj\">\r\n"
                            "      <Project>{0a1b2c3d-0000-4000-8000-00000000abcd}</Project>\r\n"
                            "    </ProjectReference>\r\n  </ItemGroup>\r\n"
                            "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />"),
                   0) != INVALID_INDEX);
    // Found by its path, ignoring case; not by its file name alone (another
    // folder may have a project of that name), nor as another kind.
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_PROJECT_REFERENCE, STR("..\\ENGINE\\engine.vcxproj")));
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_PROJECT_REFERENCE, STR("../Engine/Engine.vcxproj")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_PROJECT_REFERENCE, STR("Engine.vcxproj")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_PROJECT_REFERENCE, STR("..\\Other\\Engine.vcxproj")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_PROJECT_REFERENCE, STR("..\\Other\\Other.vcxproj")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Engine")));
    CHECK(!scaffold_has_reference(a, vcxproj, SCAFFOLD_PROJECT_REFERENCE, STR("..\\Engine\\Engine.vcxproj")));
    // Without a GUID the item has no <Project>.
    CHECK(scaffold_add_reference(a, vcxproj, SCAFFOLD_PROJECT_REFERENCE, STR("Lib.vcxproj"), STR(""), &out, &why));
    CHECK(str_find(out, STR("    <ProjectReference Include=\"Lib.vcxproj\" />\r\n"), 0) != INVALID_INDEX);

    // The folder a reference adds to the include directories.
    CHECK_STR(scaffold_include_directory(a, STR("..\\Engine\\Engine.vcxproj")), "..\\Engine");
    CHECK_STR(scaffold_include_directory(a, STR(" Libs/Core/Core.vcxproj ")), "Libs/Core");
    CHECK_STR(scaffold_include_directory(a, STR("Lib.vcxproj")), ".");
    // It goes in an unconditional item definition after the
    // configurations' ones, adding to what they set.
    String included = str_make("", 0);
    CHECK(scaffold_add_include_directory(a, vcxproj, STR("..\\Engine"), &included, &why));
    CHECK(str_find(included, STR("  </ItemDefinitionGroup>\r\n  <ItemDefinitionGroup>\r\n    <ClCompile>\r\n"
                                 "      <AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)"
                                 "</AdditionalIncludeDirectories>\r\n    </ClCompile>\r\n  </ItemDefinitionGroup>\r\n"
                                 "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />"),
                   0) != INVALID_INDEX);
    CHECK(scaffold_lists_include_directory(a, included, STR("..\\Engine")));
    CHECK(scaffold_lists_include_directory(a, included, STR("../engine/")));
    CHECK(!scaffold_lists_include_directory(a, included, STR("..\\Other")));
    CHECK(!scaffold_lists_include_directory(a, vcxproj, STR("..\\Engine")));
    // A folder listed already (by hand, with a trailing separator, for one
    // configuration) is not added again.
    String listed = str_make("", 0);
    CHECK(scaffold_add_include_directory(a, included, STR("..\\Engine\\"), &listed, &why) && listed == included);
    String by_hand = STR("<Project>\n  <ItemDefinitionGroup Condition=\"'$(Configuration)'=='Debug'\">\n    <ClCompile>\n"
                         "      <AdditionalIncludeDirectories>inc;..\\Engine\\;%(AdditionalIncludeDirectories)"
                         "</AdditionalIncludeDirectories>\n    </ClCompile>\n  </ItemDefinitionGroup>\n</Project>\n");
    CHECK(scaffold_add_include_directory(a, by_hand, STR("..\\Engine"), &listed, &why) && listed == by_hand);
    // Another folder goes in a group of its own.
    String both = str_make("", 0);
    CHECK(scaffold_add_include_directory(a, included, STR("Libs\\Core"), &both, &why));
    CHECK(test_count(both, "<AdditionalIncludeDirectories>") == 2);
    // Removing takes out exactly the group written for that folder, with
    // its lines; the rest of the text stays as it was.
    String removed = str_make("", 0);
    CHECK(scaffold_remove_include_directory(a, both, STR("Libs\\Core"), &removed, &why) && removed == included);
    CHECK(scaffold_remove_include_directory(a, included, STR("..\\Engine\\"), &removed, &why) && removed == vcxproj);
    // A group that was not written here, or was edited since, is left alone.
    CHECK(scaffold_remove_include_directory(a, vcxproj, STR("..\\Engine"), &removed, &why) && removed == vcxproj);
    CHECK(scaffold_remove_include_directory(a, by_hand, STR("..\\Engine"), &removed, &why) && removed == by_hand);
    String edited_group = STR("<Project>\n  <ItemDefinitionGroup>\n    <ClCompile>\n      <AdditionalIncludeDirectories>"
                              "..\\Engine;%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>\n"
                              "      <WarningLevel>Level4</WarningLevel>\n    </ClCompile>\n  </ItemDefinitionGroup>\n"
                              "</Project>\n");
    CHECK(scaffold_remove_include_directory(a, edited_group, STR("..\\Engine"), &removed, &why) &&
          removed == edited_group);
    String conditional = STR("<Project>\n  <ItemDefinitionGroup Condition=\"true\">\n    <ClCompile>\n"
                             "      <AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)"
                             "</AdditionalIncludeDirectories>\n    </ClCompile>\n  </ItemDefinitionGroup>\n</Project>\n");
    CHECK(scaffold_remove_include_directory(a, conditional, STR("..\\Engine"), &removed, &why) &&
          removed == conditional);
    // Not a project, or nothing to add: refused.
    CHECK(!scaffold_add_include_directory(a, STR("<Solution />"), STR("inc"), &removed, &why) && why);
    CHECK(!scaffold_add_include_directory(a, vcxproj, STR(" "), &removed, &why) && why);
    CHECK(!scaffold_remove_include_directory(a, STR("<Solution />"), STR("inc"), &removed, &why) && why);
    CHECK(!scaffold_remove_include_directory(a, STR("<Project><ItemDefinitionGroup>"), STR("inc"), &removed, &why) &&
          why);

    // The GUID a project declares, in lower case with braces; anything that
    // is not a GUID gives none.
    char guid[39];
    scaffold_guid_format(scaffold_guid(7), 0, 1, guid);
    String library = scaffold_vcxproj_text(a, STR("Engine"), scaffold_guid(7), SCAFFOLD_STATIC_LIBRARY);
    String found = scaffold_project_guid(a, library);
    CHECK(found.len == 38 && str_eq_nocase(found, str_cstr(guid)));
    for (u32 i = 0; i < found.len; ++i) CHECK(!(found.data[i] >= 'A' && found.data[i] <= 'F'));
    CHECK_STR(scaffold_project_guid(a, STR("<Project><PropertyGroup><ProjectGuid>0A1B2C3D-0000-4000-8000-00000000ABCD"
                                           "</ProjectGuid></PropertyGroup></Project>")),
              "{0a1b2c3d-0000-4000-8000-00000000abcd}");
    CHECK(!scaffold_project_guid(a, STR("<Project><PropertyGroup><ProjectGuid>{not-a-guid}</ProjectGuid>"
                                        "</PropertyGroup></Project>")).len);
    CHECK(!scaffold_project_guid(a, STR("<Project><ItemGroup><ProjectGuid>{0a1b2c3d-0000-4000-8000-00000000abcd}"
                                        "</ProjectGuid></ItemGroup></Project>")).len);
    CHECK(!scaffold_project_guid(a, STR("<Project><PropertyGroup><ProjectGuid>{0a1b2c3d-0000-4000-8000-00000000abcd"
                                        "</ProjectGuid></PropertyGroup></Project>")).len);
    CHECK(!scaffold_project_guid(a, STR("<Solution />")).len && !scaffold_project_guid(a, STR("")).len);
    CHECK(!scaffold_project_guid(a, STR("<Project><PropertyGroup><ProjectGuid>")).len);
    arena_reset(a);

    // On disk: an application, the static library it references, and a C#
    // project a C++ project cannot reference.
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_cpp_reference_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Studio"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    String game = scaffold_path(&memory.permanent, sol_dir, STR("Game"), SCAFFOLD_CPP_PROJECT, 1);
    String engine = scaffold_path(&memory.permanent, sol_dir, STR("Engine"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(&memory.permanent, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, game, 0, 2, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, engine, SCAFFOLD_STATIC_LIBRARY, 3, error,
                          sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 4, error, sizeof(error)));
    String engine_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_text));
    String engine_guid = scaffold_project_guid(&memory.permanent, engine_text);
    CHECK(engine_guid.len == 38);

    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""), error,
                                    sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    String game_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text));
    String expected = str_concat3(&memory.permanent,
                                  STR("    <ProjectReference Include=\"..\\Engine\\Engine.vcxproj\">\r\n"
                                      "      <Project>"),
                                  engine_guid, STR("</Project>\r\n    </ProjectReference>\r\n"));
    CHECK(str_find(game_text, expected, 0) != INVALID_INDEX);
    // The library's folder is an include directory of the project now.
    CHECK(scaffold_lists_include_directory(&memory.permanent, game_text, STR("..\\Engine")));
    CHECK(test_count(game_text, "<AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)"
                                "</AdditionalIncludeDirectories>") == 1);
    // Refused, leaving the project as it was: the same reference again, the
    // project itself, a C# project, a project that is not there, and a C#
    // project as the one that references.
    String before = game_text;
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "already references Engine"));
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, game, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "itself"));
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, tools, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "another C++ project"));
    String missing = str_concat(&memory.permanent, sol_dir, STR(PATH_SEP_STR "Lost" PATH_SEP_STR "Lost.vcxproj"));
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, missing, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Unable to read"));
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, STR("Engine.vcxproj"), STR(""),
                                     error, sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Only C++ projects"));
    // A C++ project still takes no packages or assemblies.
    CHECK(!scaffold_create_reference(files, scratch, game, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Only C# projects"));
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text) && game_text == before);
    CHECK(files->used == 0 && scratch->used == 0);

    // The solution loads with the reference, shown under the project's
    // References with the referenced project's name.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 3 && sol.diagnostic_count == 0);
    u32 project_references = 0;
    for (u32 i = 0; i < sol.reference_count; ++i) {
        const ProjectReference* r = &sol.references[i];
        if (r->kind == REFERENCE_PROJECT) {
            ++project_references;
            CHECK(r->name == STR("Engine") && r->detail == STR("..\\Engine\\Engine.vcxproj"));
        }
    }
    CHECK(project_references == 1);
    if (sol.project_count == 3) {
        CHECK(sol.projects[0].name == STR("Game") && sol.projects[0].reference_count == 1);
        CHECK(sol.projects[1].name == STR("Engine") && sol.projects[1].reference_count == 0);
    }
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    u32 reference_node = INVALID_INDEX;
    for (u32 i = 0; i < tree.count; ++i) {
        if (tree.nodes[i].kind == NODE_REFERENCE && tree.nodes[i].label == STR("Engine")) reference_node = i;
    }
    CHECK(reference_node != INVALID_INDEX);
    if (reference_node != INVALID_INDEX) {
        u32 group = tree.nodes[reference_node].parent;
        CHECK(group < tree.count && tree.nodes[group].label == STR("References"));
        if (group < tree.count) CHECK(tree.nodes[tree.nodes[group].parent].label == STR("Game"));
    }
    memory_reset_solution(&memory);

    // Removing it by the path it was written with gives back the project
    // as it was before, include directory and all.
    CHECK(scaffold_delete_reference(files, scratch, game, STR("ProjectReference"), STR("..\\Engine\\Engine.vcxproj"),
                                    error, sizeof(error)));
    String original = scaffold_vcxproj_text(&memory.permanent, STR("Game"), scaffold_guid(2), 0);
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text) && game_text == original);

    // Two projects in one folder share its include directory: it is added
    // once and stays until the last of them is removed. A project of the
    // same file name in another folder is a project of its own.
    String extra = str_concat(&memory.permanent, path_directory(engine), STR(PATH_SEP_STR "Extra.vcxproj"));
    String other_engine = str_concat(&memory.permanent, sol_dir,
                                     STR(PATH_SEP_STR "Other" PATH_SEP_STR "Engine.vcxproj"));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, extra, SCAFFOLD_STATIC_LIBRARY, 7, error,
                          sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, other_engine, SCAFFOLD_STATIC_LIBRARY, 8,
                          error, sizeof(error)));
    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""), error,
                                    sizeof(error)));
    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, extra, STR(""), error,
                                    sizeof(error)));
    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, other_engine, STR(""), error,
                                    sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text));
    CHECK(test_count(game_text, "<ProjectReference ") == 3);
    CHECK(test_count(game_text, "<AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)") == 1);
    CHECK(test_count(game_text, "<AdditionalIncludeDirectories>..\\Other;%(AdditionalIncludeDirectories)") == 1);
    CHECK(scaffold_delete_reference(files, scratch, game, STR("ProjectReference"), STR("..\\Engine\\Engine.vcxproj"),
                                    error, sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text));
    CHECK(test_count(game_text, "<AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)") == 1);
    CHECK(scaffold_delete_reference(files, scratch, game, STR("ProjectReference"), STR("..\\Engine\\Extra.vcxproj"),
                                    error, sizeof(error)));
    CHECK(scaffold_delete_reference(files, scratch, game, STR("ProjectReference"), STR("..\\Other\\Engine.vcxproj"),
                                    error, sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, game, &game_text) && game_text == original);
    CHECK(files->used == 0 && scratch->used == 0);

    // A reference that would make a cycle is refused, like Visual Studio
    // refuses it: directly, and through another project.
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, SCAFFOLD_STATIC_LIBRARY, 5, error,
                          sizeof(error)));
    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""), error,
                                    sizeof(error)));
    String engine_before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_before));
    CHECK(!scaffold_create_reference(files, scratch, engine, SCAFFOLD_PROJECT_REFERENCE, game, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Game already builds on this project") && strstr(error, "cycle"));
    CHECK(platform_read_file(&memory.permanent, scratch, engine, &engine_text) && engine_text == engine_before);
    CHECK(scaffold_create_reference(files, scratch, engine, SCAFFOLD_PROJECT_REFERENCE, core, STR(""), error,
                                    sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, core, SCAFFOLD_PROJECT_REFERENCE, game, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "cycle"));
    // Two projects building on the same library is no cycle.
    CHECK(scaffold_create_reference(files, scratch, game, SCAFFOLD_PROJECT_REFERENCE, core, STR(""), error,
                                    sizeof(error)));
    // Every project of an Include list is followed, past one that is not
    // there; one named through an MSBuild property is not.
    String core_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, core, &core_text));
    u32 targets = str_find(core_text, STR("  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\""), 0);
    CHECK(targets != INVALID_INDEX);
    if (targets == INVALID_INDEX) targets = 0;
    String odd = str_concat3(&memory.permanent, str_prefix(core_text, targets),
                             STR("  <ItemGroup>\r\n    <ProjectReference Include=\"$(SolutionDir)Game\\Game.vcxproj;"
                                 "..\\Lost\\Lost.vcxproj;..\\Tests\\Tests.vcxproj\" />\r\n  </ItemGroup>\r\n"),
                             str_skip(core_text, targets));
    PlatformFile odd_file;
    memset(&odd_file, 0, sizeof(odd_file));
    CHECK(platform_delete_file(scratch, core) && platform_file_create(scratch, core, &odd_file));
    CHECK(platform_file_write(&odd_file, odd.data, odd.len));
    platform_file_close(&odd_file);
    String tests_project = scaffold_path(&memory.permanent, sol_dir, STR("Tests"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, tests_project, 0, 6, error,
                          sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tests_project, SCAFFOLD_PROJECT_REFERENCE, core, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Core already builds on this project"));
    // Engine builds on Core, so on Tests too.
    CHECK(!scaffold_create_reference(files, scratch, tests_project, SCAFFOLD_PROJECT_REFERENCE, engine, STR(""),
                                     error, sizeof(error)) &&
          strstr(error, "Engine already builds on this project"));
    // A project file that is there but does not fit cannot be checked: the
    // reference is refused, never written unchecked.
    String tests_before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tests_project, &tests_before));
    Arena tiny;
    static char tiny_block[2048];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_create_reference(files, &tiny, tests_project, SCAFFOLD_PROJECT_REFERENCE, game, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Not enough memory to check the references"));
    String tests_after = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tests_project, &tests_after) && tests_after == tests_before);
    CHECK(files->used == 0 && scratch->used == 0);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// Add Reference on a C++ project: the solution loads again with it.
static void test_workspace_creates_cpp_project_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, 0, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_cpp_ref_ws_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    u32 kind = 0;
    const char* error = 0;
    u32 node = 0;
    String sol = scaffold_path(&memory.permanent, root, STR("Studio"), SCAFFOLD_SOLUTION, 1);
    String game = scaffold_path(&memory.permanent, path_directory(sol), STR("Game"), SCAFFOLD_CPP_PROJECT, 1);
    String engine = scaffold_path(&memory.permanent, path_directory(sol), STR("Engine"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && error == 0);
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, game, STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && error == 0);
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, engine, STR(""), SCAFFOLD_STATIC_LIBRARY, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && error == 0);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 2);

    char status[256];
    CHECK(workspace_create(&ws, SCAFFOLD_PROJECT_REFERENCE, sol, game, engine, 0, STR("")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Adding the reference...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_PROJECT_REFERENCE && error == 0);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 2);
    b32 referenced = 0;
    for (u32 i = 0; i < ws.sol.reference_count; ++i) {
        if (ws.sol.references[i].kind == REFERENCE_PROJECT && ws.sol.references[i].name == STR("Engine")) referenced = 1;
    }
    CHECK(referenced);
    // Refused once it is there; the solution stays loaded.
    CHECK(workspace_create(&ws, SCAFFOLD_PROJECT_REFERENCE, sol, game, engine, 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_creation(&ws, &kind, &error, &node) && error &&
          strstr(error, "already references"));
    // Removing it, like the Solution Explorer's Remove: by the written path.
    CHECK(workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, game, STR("..\\Engine\\Engine.vcxproj"),
                           REFERENCE_PROJECT, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_REMOVE_REFERENCE && error == 0);
    referenced = 0;
    for (u32 i = 0; i < ws.sol.reference_count; ++i) {
        if (ws.sol.references[i].kind == REFERENCE_PROJECT) referenced = 1;
    }
    CHECK(workspace_ready(&ws) && !referenced);
    CHECK(!workspace_create(&ws, SCAFFOLD_PROJECT_REFERENCE, sol, game, STR(""), 0, STR("")));
    workspace_shutdown(&ws);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// Add New Project's Program.cs opens; Add Reference reloads with it.
static void test_workspace_creates_programs_and_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, 0, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_program_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    u32 kind = 0;
    const char* error = 0;
    u32 node = 0;
    String sol = scaffold_path(&memory.permanent, root, STR("Apps"), SCAFFOLD_SOLUTION, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && error == 0);
    // The new project's Program.cs is the node shown (and opened).
    String hello = scaffold_path(&memory.permanent, path_directory(sol), STR("Hello"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, hello, STR(""), SCAFFOLD_PROGRAM, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CSHARP_PROJECT && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].kind == NODE_FILE &&
          ws.tree.nodes[node].label == STR(SCAFFOLD_PROGRAM_FILE));
    // C# completion learns what the project compiles against.
    String spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\n"));
    // A package reference: the solution loads again with it.
    char status[256];
    CHECK(workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("Anthropic"), 0, STR("1.2.0")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Adding the reference...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_PACKAGE_REFERENCE && error == 0 &&
          node == INVALID_INDEX);
    spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\nP Anthropic 1.2.0\n"));
    // Refused once it is there; the solution stays loaded.
    CHECK(workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("Anthropic"), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_creation(&ws, &kind, &error, &node) && error &&
          strstr(error, "already references"));
    // Removing it, keeping the user's place: the project stays expanded and
    // the open Program.cs is found in the new tree.
    u32 project_node = INVALID_INDEX;
    for (u32 i = 0; i < ws.tree.count; ++i) {
        if (ws.tree.nodes[i].kind == NODE_PROJECT) project_node = i;
    }
    CHECK(project_node != INVALID_INDEX);
    explorer_set_expanded(&ws.explorer, project_node, 1);
    String program = str_concat(&memory.permanent, path_directory(hello), STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE));
    workspace_keep(&ws, program);
    CHECK(workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR("anthropic"), REFERENCE_PACKAGE, STR("")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Removing the reference...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_REMOVE_REFERENCE && error == 0);
    spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\n"));
    u32 kept = INVALID_INDEX;
    CHECK(workspace_take_kept(&ws, &kept) && !workspace_take_kept(&ws, &kept));
    CHECK(kept < ws.tree.count && ws.tree.nodes[kept].kind == NODE_FILE &&
          ws.tree.nodes[kept].label == STR(SCAFFOLD_PROGRAM_FILE));
    project_node = INVALID_INDEX;
    for (u32 i = 0; i < ws.tree.count; ++i) {
        if (ws.tree.nodes[i].kind == NODE_PROJECT) project_node = i;
    }
    CHECK(project_node != INVALID_INDEX && explorer_is_expanded(&ws.explorer, project_node));
    CHECK(explorer_row(&ws.explorer, kept) != INVALID_INDEX);
    // A reload asked for while another runs keeps what that one kept.
    atomic_store_u32(&probe.hold, 1);
    workspace_keep(&ws, program);
    CHECK(workspace_reload(&ws, 0));
    workspace_keep(&ws, program);
    CHECK(workspace_reload(&ws, 0) && ws.pending);
    atomic_store_u32(&probe.hold, 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_kept(&ws, &kept));
    CHECK(kept < ws.tree.count && ws.tree.nodes[kept].label == STR(SCAFFOLD_PROGRAM_FILE));
    CHECK(explorer_row(&ws.explorer, kept) != INVALID_INDEX);
    // Gone: removing it again says so and the solution stays loaded. A
    // load that was not asked to keep anything keeps nothing.
    CHECK(workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR("Anthropic"), REFERENCE_PACKAGE, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_creation(&ws, &kind, &error, &node) && error &&
          strstr(error, "does not list") && !workspace_take_kept(&ws, &kept));
    // A reload of another solution does not keep the place asked for.
    workspace_keep(&ws, program);
    CHECK(workspace_open(&ws, str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Other.slnx"))));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_FAILED && !workspace_take_kept(&ws, &kept));
    CHECK(workspace_open(&ws, sol));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && !workspace_take_kept(&ws, &kept));
    // Bad requests are refused.
    CHECK(!workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR(""), REFERENCE_PACKAGE, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR(""), 0, STR("")));
    char long_version[WORKSPACE_VERSION_CAPACITY + 8];
    memset(long_version, '1', sizeof(long_version));
    CHECK(!workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("A"), 0,
                            str_make(long_version, sizeof(long_version))));
    workspace_shutdown(&ws);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

static void test_watch_notify(void* user) {
    atomic_add_u32((volatile u32*)user, 1);
}

// Waits (up to a few seconds) for the watcher to report a change.
static b32 test_watch_wait(SolutionWatcher* w) {
    for (u32 i = 0; i < 500; ++i) {
        if (watch_take_change(w)) return 1;
        platform_sleep_ms(10);
    }
    return 0;
}

// Waits (up to a few seconds) for the watcher to record the newest list, so
// a change made after it counts. A fixed sleep is not enough: a busy machine
// (or a virus scanner holding the new files) can delay the thread past it,
// and a change made before the files are recorded is part of the list.
static b32 test_watch_recorded(SolutionWatcher* w) {
    for (u32 i = 0; i < 500 && !watch_recorded(w); ++i) platform_sleep_ms(10);
    return watch_recorded(w);
}

// Waits (up to a few seconds) for `notify` to have run `count` times. The
// thread calls it after the change can be taken, so it may run just after.
static b32 test_watch_notified(volatile u32* notified, u32 count) {
    for (u32 i = 0; i < 500 && atomic_load_u32(notified) < count; ++i) platform_sleep_ms(10);
    return atomic_load_u32(notified) >= count;
}

// Another program changing the solution's files is noticed once they stop
// changing; the IDE's own loads and the background are not.
static void test_watch_notices_changed_project_files(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_watch_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    const char* slnx = "<Solution><Project Path=\"App/App.csproj\" /><Project Path=\"Core/Core.vcxproj\" /></Solution>";
    const char* csproj = "<Project Sdk=\"Microsoft.NET.Sdk\" />";
    const char* vcxproj = "<Project><ItemGroup><ClCompile Include=\"a.cpp\" /></ItemGroup></Project>";
    String sln_path = test_put_file(&memory, root, "Watch.slnx", slnx, (u32)strlen(slnx));
    String app = test_put_file(&memory, root, "App/App.csproj", csproj, (u32)strlen(csproj));
    String core = test_put_file(&memory, root, "Core/Core.vcxproj", vcxproj, (u32)strlen(vcxproj));
    CHECK(sln_path.len && app.len && core.len);
    Solution sol;
    CHECK(solution_load(&memory, sln_path, test_capacity(), &sol) && sol.project_count == 2);

    u64 block_size = MB(4);
    void* block = malloc(block_size);
    Arena arena;
    arena_init(&arena, block, block_size, "watch");
    SolutionWatcher w;
    volatile u32 notified = 0;
    CHECK(watch_init(&w, &arena, 10, test_watch_notify, (void*)&notified));
    // Nothing is watched yet; then the solution, its projects and the C++
    // project's .filters (missing for now).
    CHECK(!watch_take_change(&w));
    CHECK(watch_solution(&w, &sol) == 4);
    CHECK(test_watch_recorded(&w));
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w) && notified == 0);
    // A project file changes: reported once.
    const char* edited = "<Project Sdk=\"Microsoft.NET.Sdk\"><ItemGroup /></Project>";
    CHECK(test_put_file(&memory, root, "App/App.csproj", edited, (u32)strlen(edited)).len);
    CHECK(test_watch_wait(&w));
    CHECK(test_watch_notified(&notified, 1));
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // A .filters file that appears counts too, and so does the solution.
    CHECK(test_put_file(&memory, root, "Core/Core.vcxproj.filters", "<Project />", 11).len);
    CHECK(test_watch_wait(&w));
    CHECK(test_put_file(&memory, root, "Watch.slnx", "<Solution />", 12).len);
    CHECK(test_watch_wait(&w));
    // While a load runs nothing is watched: its own writes are not news.
    watch_clear(&w);
    CHECK(test_put_file(&memory, root, "App/App.csproj", csproj, (u32)strlen(csproj)).len);
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // A new list starts from the files as they are now.
    CHECK(watch_solution(&w, &sol) == 4);
    CHECK(test_watch_recorded(&w));
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // In the background nothing is checked; coming back checks at once.
    watch_set_active(&w, 0);
    platform_sleep_ms(30);
    CHECK(test_put_file(&memory, root, "App/App.csproj", edited, (u32)strlen(edited)).len);
    platform_sleep_ms(80);
    CHECK(!watch_take_change(&w));
    watch_set_active(&w, 1);
    CHECK(test_watch_wait(&w));
    // A deleted project file is a change.
    CHECK(platform_delete_file(&memory.scratch, core));
    CHECK(test_watch_wait(&w));
    watch_shutdown(&w);
    watch_shutdown(&w);
    // Without the thread nothing is watched or reported.
    CHECK(watch_solution(&w, &sol) == 0 && !watch_take_change(&w) && !watch_recorded(&w));
    free(block);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

static DotnetNamespaces g_using_namespaces;

static CompletionSession* complete_using(const char* marked, SourceLanguage language = SOURCE_CSHARP) {
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.text = g_completion_text;
    src.length = (u32)strlen(g_completion_text);
    src.language = language;
    src.file = INVALID_INDEX;
    src.namespaces = &g_using_namespaces;
    completion_begin(&g_completion, 0, &src);
    return &g_completion;
}

// `using ` completes namespaces, as Visual Studio does.
static void test_completion_using_namespaces(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    CHECK(dotnet_namespaces_init(&g_using_namespaces, &memory.permanent));
    static const char* const names[] = { "System.Collections.Generic", "System.IO", "System.Text.Json", "Anthropic",
                                         "Anthropic.Models", "Microsoft.Win32" };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) dotnet_namespaces_add(&g_using_namespaces, str_cstr(names[i]));

    CompletionSession* s = complete_using("using Sy|");
    CHECK(s->using_namespace && first_item(s) == STR("System") && !has_item(s, "Collections") &&
          !has_item(s, "Microsoft"));
    const CompletionItem* it = completion_item(s, 0);
    CHECK(it && it->kind == SYMBOL_NAMESPACE && str_make(it->detail, it->detail_len) == STR("namespace"));
    // After a '.', the namespaces under the one typed; the list opens.
    s = complete_using("using System.|");
    CHECK(s->using_namespace && s->resolved && s->access == COMPLETION_ACCESS_MEMBER);
    CHECK(s->count == 3 && has_item(s, "Collections") && has_item(s, "IO") && has_item(s, "Text") &&
          !has_item(s, "Generic") && !has_item(s, "System"));
    s = complete_using("using System.Collections.G|;");
    CHECK(s->count == 1 && first_item(s) == STR("Generic"));
    s = complete_using("using An|");
    CHECK(first_item(s) == STR("Anthropic"));
    s = complete_using("using Anthropic.|");
    CHECK(s->count == 1 && first_item(s) == STR("Models"));
    // Typing on keeps the namespaces.
    CompletionSource more = s->source;
    caret_text("using Anthropic.M|", g_completion_text, sizeof(g_completion_text));
    more.length = (u32)strlen(g_completion_text);
    more.caret = more.length;
    CHECK(completion_refine(s, 0, &more) && s->using_namespace && s->count == 1 && first_item(s) == STR("Models"));
    // global using, using static, an alias, after other directives and comments.
    struct UsingCase {
        const char* marked;
        const char* item;
    };
    static const UsingCase directives[] = {
        { "global using S|", "System" },
        { "using static System.|", "IO" },
        { "using IO = System.|", "IO" },
        { "using Json=System.Text.|", "Json" },
        { "// Tools\nusing S|", "System" },
        { "using System;\nusing System.Collections;\n\nusing S|", "System" },
        { "using A; using S|", "System" },
        { "namespace Game\n{\n    using S|", "System" },
        { "  \t using   System .  |", "IO" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(directives); ++i) {
        s = complete_using(directives[i].marked);
        CHECK(s->using_namespace && has_item(s, directives[i].item));
    }
    // `static` can follow `using` alone.
    s = complete_using("using |");
    CHECK(s->using_namespace && has_item(s, "static") && has_item(s, "System") && has_item(s, "Anthropic"));
    s = complete_using("using static |");
    CHECK(s->using_namespace && !has_item(s, "static") && has_item(s, "System"));
    // Not a using directive: a using statement or declaration, a member
    // access, a string, a comment, C++.
    static const char* const others[] = {
        "class C { void M() { using var|",
        "class C { void M() { using (var x = Unknown.|",
        "using (S|",
        "x.using S|",
        "var s = \"using S|",
        "// using S|",
    };
    for (u32 i = 0; i < ARRAY_COUNT(others); ++i) {
        s = complete_using(others[i]);
        CHECK(!s->using_namespace || !s->active);
    }
    s = complete_using("using S|", SOURCE_C_FAMILY);
    CHECK(!s->using_namespace);
    // Without namespaces nothing breaks.
    dotnet_namespaces_clear(&g_using_namespaces);
    s = complete_using("using System.|");
    CHECK(s->using_namespace && s->count == 0);
    memory_shutdown(&memory);
}

static DotnetTypes g_using_types;

static CompletionSession* complete_types(const char* marked) {
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.text = g_completion_text;
    src.length = (u32)strlen(g_completion_text);
    src.language = SOURCE_CSHARP;
    src.file = INVALID_INDEX;
    src.namespaces = &g_using_namespaces;
    src.types = &g_using_types;
    completion_begin(&g_completion, 0, &src);
    return &g_completion;
}

// A referenced assembly's types complete where their namespace is
// imported, and their members after `Type.` and `value.`, as in Visual
// Studio.
static void test_completion_assembly_types(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(24);   // the types
    CHECK(memory_init(&memory, budget));
    CHECK(dotnet_namespaces_init(&g_using_namespaces, &memory.permanent) &&
          dotnet_types_init(&g_using_types, &memory.permanent));
    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", 0);
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &g_using_namespaces, &g_using_types));

    // Types: in the namespaces the document imports or declares.
    CompletionSession* s = complete_types("using Acme.Widgets;\nclass C { void M() { Gad| } }");
    CHECK(first_item(s) == STR("Gadget") && has_item(s, "FancyGadget") && !has_item(s, "Internal"));
    const CompletionItem* it = completion_item(s, 0);
    CHECK(it && it->kind == SYMBOL_CLASS && str_make(it->detail, it->detail_len) == STR("Acme.Widgets"));
    s = complete_types("class C { void M() { Gad| } }");
    CHECK(!has_item(s, "Gadget"));
    s = complete_types("namespace Acme.Widgets;\nclass C { void M() { Gad| } }");
    CHECK(has_item(s, "Gadget"));
    s = complete_types("namespace Acme.Widgets.Tests\n{\n    class C { void M() { Col| } }\n}");
    CHECK(has_item(s, "Color"));
    s = complete_types("global using Acme.Widgets;\nclass C { void M() { ITh| } }");
    CHECK(has_item(s, "IThing"));
    s = complete_types("using W = Acme.Widgets;\nclass C { void M() { Gad| } }");
    CHECK(!has_item(s, "Gadget"));   // an alias imports nothing
    s = complete_types("class C { void M() { Acm| } }");
    CHECK(has_item(s, "Acme"));
    // `Ns.`: its namespaces and types; the list opens.
    s = complete_types("class C { void M() { var x = Acme.|");
    CHECK(s->resolved && has_item(s, "Widgets"));
    s = complete_types("class C { void M() { var x = Acme.Widgets.|");
    CHECK(s->resolved && has_item(s, "Gadget") && has_item(s, "Color") && has_item(s, "IThing") &&
          !has_item(s, "Internal"));
    s = complete_types("using static Acme.Widgets.|");
    CHECK(s->using_namespace && has_item(s, "Gadget"));
    // `Type.`: its static members.
    s = complete_types("using Acme.Widgets;\nclass C { void M() { Gadget.|");
    CHECK(s->resolved && has_item(s, "Default") && has_item(s, "Create") && !has_item(s, "Spin") &&
          !has_item(s, "Size") && !has_item(s, "secret") && !has_item(s, "get_Size"));
    s = complete_types("class C { void M() { Acme.Widgets.Color.|");
    CHECK(s->resolved && s->count == 2 && has_item(s, "Red") && has_item(s, "Blue"));
    // `value.`: its instance members, and its bases'.
    s = complete_types("using Acme.Widgets;\nclass C { void M() { Gadget g = Gadget.Create(); g.|");
    CHECK(s->resolved && has_item(s, "Spin") && has_item(s, "Size") && !has_item(s, "Create"));
    s = complete_types("using Acme.Widgets;\nclass C { void M() { var g = new FancyGadget(); g.|");
    CHECK(s->resolved && has_item(s, "Polish") && has_item(s, "Spin"));
    s = complete_types("using Acme.Widgets;\nclass C { void M(Gadget Gadget) { Gadget.|");
    CHECK(has_item(s, "Spin") && !has_item(s, "Create"));   // a parameter named like its type
    // Unqualified: the members of an assembly base, and of `using static` types.
    s = complete_types("using Acme.Widgets;\nclass C : FancyGadget { void M() { Sp| } }");
    CHECK(has_item(s, "Spin"));
    s = complete_types("using static Acme.Widgets.Gadget;\nclass C { void M() { Cre| } }");
    CHECK(has_item(s, "Create"));
    // Without types nothing breaks.
    dotnet_types_clear(&g_using_types);
    s = complete_types("using Acme.Widgets;\nclass C { void M() { Gadget g; g.|");
    CHECK(!has_item(s, "Spin"));
    memory_shutdown(&memory);
}

static CompletionDefinition g_definition;
static ScannedSymbol g_definition_symbols[COMPLETION_DEFINITION_SYMBOLS];

// Go To Definition at `|` in `marked` (a document of the fixture's file
// `file`, or of none); `f` null: without a solution.
static const CompletionDefinition* define(CompletionFixture* f, const char* file, const char* marked,
                                          SourceLanguage language = SOURCE_C_FAMILY) {
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.text = g_completion_text;
    src.length = (u32)strlen(g_completion_text);
    src.language = language;
    src.file = f && file ? completion_file(f, file) : INVALID_INDEX;
    src.files = f ? &f->files : 0;
    src.namespaces = &g_using_namespaces;
    src.types = &g_using_types;
    completion_definition(&g_completion, f ? &f->s.index : 0, &src, g_definition_symbols, &g_definition);
    return &g_definition;
}

// The answer is line `line` of the fixture's file `name`, the caret's name at `column`.
static b32 defined_in(CompletionFixture* f, const CompletionDefinition* d, const char* name, u32 line, u32 column) {
    return d->kind == COMPLETION_DEFINITION_FILE && d->file < f->s.index.file_count &&
           search_file_name(&f->s.index, d->file) == str_cstr(name) && d->line == line && d->column == column;
}

// The answer is the `nth` (0-based) occurrence of `needle` in the document.
static b32 defined_here(const CompletionDefinition* d, const char* needle, u32 nth = 0) {
    const char* at = g_completion_text;
    for (u32 i = 0; at && i <= nth; ++i) {
        at = strstr(i ? at + 1 : at, needle);
    }
    return at && d->kind == COMPLETION_DEFINITION_DOCUMENT && d->offset == (u32)(at - g_completion_text);
}

// Go To Definition goes where the name at the caret is declared, the way
// completion reads the code there: locals, members of the type an access
// resolves to, the enclosing class, then the solution; definitions before
// declarations, and again toggles between them.
static void test_go_to_definition(void) {
    // No reference assemblies here (an earlier test's are gone with its memory).
    memset(&g_using_namespaces, 0, sizeof(g_using_namespaces));
    memset(&g_using_types, 0, sizeof(g_using_types));
    CompletionFixture f;
    CHECK(completion_fixture_create(&f));
    if (f.s.ok) {
        const CompletionDefinition* d;
        // Locals and parameters: in the document.
        d = define(&f, 0, "void f(int param_b) {\n    int count_local = 0;\n    count_lo|cal += param_b;\n}");
        CHECK(defined_here(d, "count_local") && str_cstr(d->name) == STR("count_local"));
        d = define(&f, 0, "void f(int param_b) {\n    int count_local = 0;\n    count_local += param_|b;\n}");
        CHECK(defined_here(d, "param_b"));
        // The caret at a name's end counts as on it.
        d = define(&f, 0, "void f(int param_b) {\n    return param_b|;\n}");
        CHECK(defined_here(d, "param_b"));
        // A member of the type a member access resolves to, and of its bases.
        d = define(&f, 0, "void f() {\n    geo::Circle c(1);\n    c.rad|ius = 2;\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 16, 10));
        d = define(&f, 0, "void f() {\n    geo::Circle c(1);\n    c.col|or = geo::COLOR_RED;\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 10, 10));
        // In a member function, its class's members first.
        d = define(&f, "Shapes.cpp", "void geo::Circle::resize(float factor) {\n    radi|us = factor;\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 16, 10));
        // A member function defined out of line: its definition, then
        // (going again from there) its declaration.
        d = define(&f, 0, "void f() {\n    geo::Circle c(1);\n    float a = c.ar|ea();\n}");
        CHECK(defined_in(&f, d, "Shapes.cpp", 4, 19));
        char marked[1024];
        snprintf(marked, sizeof(marked), "%s", g_shapes_cpp);
        char* area = strstr(marked, "area() const {");
        CHECK(area != 0);
        if (area) {
            memmove(area + 3, area + 2, strlen(area + 2) + 1);
            area[2] = '|';
            d = define(&f, "Shapes.cpp", marked);
            CHECK(defined_in(&f, d, "Shapes.h", 17, 10));
        }
        // A free function: its definition in the source file, then its declaration.
        d = define(&f, 0, "void g() {\n    float t = compute_to|tal(1, 2.0f);\n}");
        CHECK(defined_in(&f, d, "Shapes.cpp", 3, 6));
        snprintf(marked, sizeof(marked), "%s", g_shapes_cpp);
        char* total = strstr(marked, "compute_total(int");
        if (total) {
            memmove(total + 1, total, strlen(total) + 1);
            *total = '|';
            d = define(&f, "Shapes.cpp", marked);
            CHECK(defined_in(&f, d, "Shapes.h", 25, 6));
        }
        // Types, typedefs, enumerators and macros.
        d = define(&f, 0, "void g() {\n    geo::Cir|cle c(1);\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 13, 6));
        d = define(&f, 0, "void g() {\n    geo::Rou|nd r(1);\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 22, 15));
        d = define(&f, 0, "void g() {\n    geo::Color c = geo::COLOR_GRE|EN;\n}");
        CHECK(defined_in(&f, d, "Shapes.h", 4, 24));
        d = define(&f, 0, "int a[SHAPE_|MAX];");
        CHECK(defined_in(&f, d, "Shapes.h", 2, 8));
        // The document's own declarations are as it is now, unsaved or not.
        d = define(&f, "Shapes.cpp", "struct Fresh { int zap; };\nvoid g() {\n    Fre|sh x;\n}");
        CHECK(defined_here(d, "Fresh"));
        // Nowhere to go: comments, strings, keywords, numbers, unknown names.
        CHECK(define(&f, 0, "// compute_to|tal")->kind == COMPLETION_DEFINITION_NONE);
        CHECK(define(&f, 0, "const char* s = \"compute_to|tal\";")->kind == COMPLETION_DEFINITION_NONE);
        CHECK(define(&f, 0, "void g() { whi|le (1) {} }")->kind == COMPLETION_DEFINITION_NONE);
        CHECK(define(&f, 0, "int x = 12|34;")->kind == COMPLETION_DEFINITION_NONE);
        CHECK(define(&f, 0, "void g() { no_such_na|me(); }")->kind == COMPLETION_DEFINITION_NONE);
        CHECK(define(&f, 0, "void g() { |  }")->kind == COMPLETION_DEFINITION_NONE);
        // C# solution types.
        d = define(&f, 0, "using Tools;\nclass C { void M() { var r = Runner.Ma|ke(); } }", SOURCE_CSHARP);
        CHECK(defined_in(&f, d, "Tools.cs", 3, 63));
        d = define(&f, 0, "using Tools;\nclass C { void M(Runner r) { r.Current.Sta|rt(1); } }", SOURCE_CSHARP);
        CHECK(defined_in(&f, d, "Tools.cs", 2, 59));
        // Every caret of hostile text gives an answer or none, in bounds.
        static const char* const garbage[] = {
            "}}}}{{{(((;;; a", "struct { { ( [ < > ] ) } } ::: -> . . b", "#define", "\"x", "a::b::c::d::",
            "x->y->z.w::v", "template <class T> struct X<T>::Y : Z<int, (1 > 2)> { Y(); }; X<T>::Y::Y() {}",
        };
        for (u32 i = 0; i < ARRAY_COUNT(garbage); ++i) {
            u32 len = (u32)strlen(garbage[i]);
            for (u32 caret = 0; caret <= len; ++caret) {
                char text[256];
                memcpy(text, garbage[i], caret);
                text[caret] = '|';
                memcpy(text + caret + 1, garbage[i] + caret, len - caret + 1);
                for (u32 lang = SOURCE_C_FAMILY; lang <= SOURCE_CSHARP; ++lang) {
                    d = define(&f, "Shapes.cpp", text, (SourceLanguage)lang);
                    CHECK(d->kind != COMPLETION_DEFINITION_DOCUMENT || d->offset < len);
                    CHECK(d->kind != COMPLETION_DEFINITION_FILE || d->file < f.s.index.file_count);
                }
            }
        }
    }
    completion_fixture_destroy(&f);
    // Without a solution: the document's own declarations, a function's
    // definition before its declaration, and back.
    const CompletionDefinition* d = define(0, 0, "int helper();\nvoid f() { help|er(); }\nint helper() { return 1; }");
    CHECK(defined_here(d, "helper", 2));
    d = define(0, 0, "int helper();\nvoid f() { helper(); }\nint help|er() { return 1; }");
    CHECK(defined_here(d, "helper", 0));
    d = define(0, 0, "struct S { void run(); };\nvoid S::run() {}\nvoid f(S s) { s.ru|n(); }");
    CHECK(defined_here(d, "run", 1));
    d = define(0, 0, "struct S { void run(); };\nvoid S::ru|n() {}\nvoid f(S s) { s.run(); }");
    CHECK(defined_here(d, "run", 0));
    CHECK(define(0, 0, "int x = undefined_na|me;")->kind == COMPLETION_DEFINITION_NONE);
}

// In C# the reference assemblies' types and members are definitions too:
// what the document imports, `Ns.Type`, `Type.Member`, `value.Member`
// (and its bases'), `using static` members and the assembly bases of the
// enclosing class. The solution's own declarations come first.
static void test_go_to_definition_assemblies(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(24);   // the types
    CHECK(memory_init(&memory, budget));
    CHECK(dotnet_namespaces_init(&g_using_namespaces, &memory.permanent) &&
          dotnet_types_init(&g_using_types, &memory.permanent));
    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", 0);
    g_using_types.assembly = 7;
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &g_using_namespaces, &g_using_types));
    u32 space = dotnet_namespaces_find(&g_using_namespaces, STR("Acme.Widgets"));
    u32 gadget = dotnet_types_find(&g_using_types, space, STR("Gadget"));
    u32 fancy = dotnet_types_find(&g_using_types, space, STR("FancyGadget"));
    u32 color = dotnet_types_find(&g_using_types, space, STR("Color"));
    CHECK(gadget != INVALID_INDEX && fancy != INVALID_INDEX && color != INVALID_INDEX);
    // Types remember where they were read from.
    CHECK(gadget != INVALID_INDEX && g_using_types.type_assembly[gadget] == 7 && g_using_types.type_row[gadget] == 2);
    const CompletionDefinition* d;
    d = define(0, 0, "using Acme.Widgets;\nclass C { void M() { Gad|get g = null; } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == gadget && !d->dotnet_member);
    d = define(0, 0, "using Acme.Widgets;\nclass C { void M() { var g = Gadget.Cre|ate(); } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == gadget && d->dotnet_member &&
          str_cstr(d->name) == STR("Create"));
    d = define(0, 0, "using Acme.Widgets;\nclass C { void M() { var g = new FancyGadget(); g.Sp|in(); } }",
               SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == gadget && d->dotnet_member);
    d = define(0, 0, "using Acme.Widgets;\nclass C { void M() { var g = new FancyGadget(); g.Pol|ish(); } }",
               SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == fancy && d->dotnet_member);
    d = define(0, 0, "class C { void M() { var c = Acme.Widgets.Co|lor.Red; } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == color && !d->dotnet_member);
    d = define(0, 0, "class C { void M() { var c = Acme.Widgets.Color.Re|d; } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == color && d->dotnet_member);
    d = define(0, 0, "using Acme.Widgets;\nclass C : FancyGadget { void M() { Sp|in(); } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == gadget && d->dotnet_member);
    d = define(0, 0, "using static Acme.Widgets.Gadget;\nclass C { void M() { Cre|ate(); } }", SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == gadget && d->dotnet_member);
    // Not imported: not that type. A namespace has no definition.
    CHECK(define(0, 0, "class C { void M() { Gad|get g = null; } }", SOURCE_CSHARP)->kind ==
          COMPLETION_DEFINITION_NONE);
    CHECK(define(0, 0, "class C { void M() { var c = Ac|me.Widgets.Color.Red; } }", SOURCE_CSHARP)->kind ==
          COMPLETION_DEFINITION_NONE);
    // The document's own declarations first: a local named like a type, a
    // class of its own.
    d = define(0, 0, "using Acme.Widgets;\nclass C { void M(int Gadget) { var x = Gad|get; } }", SOURCE_CSHARP);
    CHECK(defined_here(d, "Gadget", 0));
    d = define(0, 0, "using Acme.Widgets;\nclass Gadget { }\nclass C { void M() { Gad|get g = null; } }",
               SOURCE_CSHARP);
    CHECK(defined_here(d, "Gadget", 0));
    memory_shutdown(&memory);
    memset(&g_using_namespaces, 0, sizeof(g_using_namespaces));
    memset(&g_using_types, 0, sizeof(g_using_types));
}

// The signature of a call around the caret `marked` (C#, with the
// reference assemblies' types), finished from the source of the type it
// names as the completion worker does (`metadata` holds the assemblies',
// by the number they were read with). 0 when there is none.
static b32 signature_from_assembly(const char* marked, const String* metadata, CompletionSignature* sig) {
    static char source_text[DOTNET_SOURCE_BYTES];
    static char lines[COMPLETION_METADATA_LINES];
    CompletionSource src;
    memset(&src, 0, sizeof(src));
    src.caret = caret_text(marked, g_completion_text, sizeof(g_completion_text));
    src.text = g_completion_text;
    src.length = (u32)strlen(g_completion_text);
    src.language = SOURCE_CSHARP;
    src.file = INVALID_INDEX;
    src.namespaces = &g_using_namespaces;
    src.types = &g_using_types;
    if (completion_signature(0, &src, &g_context, sig) || !sig->dotnet_type) return 0;
    const DotnetTypes* t = &g_using_types;
    u32 type = sig->dotnet_type - 1;
    Memory memory;
    if (!memory_init(&memory, test_budget())) return 0;
    DotnetSource out;
    memset(&out, 0, sizeof(out));
    out.text = source_text;
    out.capacity = sizeof(source_text);
    b32 ok = dotnet_type_source(metadata[t->type_assembly[type]], STR("C:\\libs\\Acme.dll"), t->type_row[type],
                                dotnet_namespace(&g_using_namespaces, t->type_namespace[type]),
                                dotnet_name(t, t->type_name[type]), str_make(sig->dotnet_name, sig->dotnet_name_len),
                                &memory.scratch, &out);
    memory_shutdown(&memory);
    return ok && completion_signature_metadata(sig, str_make(out.text, out.length), lines);
}

static String signature_param(const CompletionSignature* sig) {
    return str_make(sig->text + sig->param_start, sig->param_end - sig->param_start);
}

// Ctrl+Shift+Space in C# on a method of a referenced assembly (the .NET
// libraries, NuGet packages): its overloads come from the assembly, shown
// as Visual Studio shows them, with the argument at the caret marked.
static void test_parameter_info_assemblies(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(24);   // the types
    CHECK(memory_init(&memory, budget));
    CHECK(dotnet_namespaces_init(&g_using_namespaces, &memory.permanent) &&
          dotnet_types_init(&g_using_types, &memory.permanent));
    static u8 shapes[16384];
    static u8 widgets[8192];
    String metadata[2] = {};
    u8* images[2] = { shapes, widgets };
    u32 sizes[2] = { test_shapes_library(shapes, sizeof(shapes)),
                     test_library(widgets, sizeof(widgets), "Acme.Widgets", 0) };
    for (u32 i = 0; i < 2; ++i) {
        String image = str_make((const char*)images[i], sizes[i]);
        g_using_types.assembly = i;
        CHECK(sizes[i] && dotnet_read_assembly(image, &g_using_namespaces, &g_using_types));
        u32 cli = 0, at = 0, md = 0;
        CHECK(dotnet_assembly_cli(image, sizes[i], &cli));
        CHECK(dotnet_assembly_metadata(image, str_make(image.data + cli, DOTNET_CLI_BYTES), sizes[i], &at, &md));
        metadata[i] = str_make(image.data + at, md);
    }
    u32 box = dotnet_types_find(&g_using_types, dotnet_namespaces_find(&g_using_namespaces, STR("Acme.Shapes")),
                                STR("Box"));
    u32 gadget = dotnet_types_find(&g_using_types, dotnet_namespaces_find(&g_using_namespaces, STR("Acme.Widgets")),
                                   STR("Gadget"));
    CHECK(box != INVALID_INDEX && gadget != INVALID_INDEX);
    static CompletionSignature sig;
    // A method of a value whose type is an assembly's.
    CHECK(signature_from_assembly("using Acme.Shapes;\nclass C { void M(Box<string> b) { b.TryGet(|", metadata,
                                  &sig));
    CHECK(sig.dotnet_type == box + 1 && str_cstr(sig.text) == STR("bool TryGet(int index, out T value)"));
    CHECK(signature_param(&sig) == STR("int index"));
    CHECK(signature_from_assembly("using Acme.Shapes;\nclass C { void M(Box<string> b) { b.TryGet(1, |", metadata,
                                  &sig));
    CHECK(signature_param(&sig) == STR("out T value"));
    // A constructor.
    CHECK(signature_from_assembly("using Acme.Shapes;\nclass C { void M() { var b = new Box<string>(|", metadata,
                                  &sig));
    CHECK(str_cstr(sig.text) == STR("Box(int capacity)") && signature_param(&sig) == STR("int capacity"));
    // A static method, and a base's overloads (Up and Down choose among them).
    CHECK(signature_from_assembly("using Acme.Widgets;\nclass C { void M() { Gadget.Create(|", metadata, &sig));
    CHECK(sig.dotnet_type == gadget + 1 && str_find(str_cstr(sig.text), STR(" Create()"), 0) != INVALID_INDEX);
    CHECK(signature_from_assembly("using Acme.Widgets;\nclass C { void M() { var g = new FancyGadget(); g.Spin(1|",
                                  metadata, &sig));
    CHECK(sig.dotnet_type == gadget + 1 && sig.overloads == 2 &&
          str_find(str_cstr(sig.text), STR(" Spin("), 0) != INVALID_INDEX);
    u32 shown = sig.overload;
    completion_signature_select(0, 0, &sig, 1);
    CHECK(sig.overload == (shown + 1) % 2 && str_find(str_cstr(sig.text), STR(" Spin("), 0) != INVALID_INDEX);
    // Not a method of it, or not an assembly's: nothing.
    CHECK(!signature_from_assembly("using Acme.Shapes;\nclass C { void M(Box<string> b) { b.Count(|", metadata,
                                   &sig));
    CHECK(!signature_from_assembly("using Acme.Shapes;\nclass C { void M(Box<string> b) { b.Nope(|", metadata,
                                   &sig));
    CHECK(!signature_from_assembly("class C { void M(Box<string> b) { b.TryGet(|", metadata, &sig));
    // A class of the document's own named like an assembly's is not the assembly's.
    CompletionSource own;
    memset(&own, 0, sizeof(own));
    own.caret = caret_text("using Acme.Widgets;\nclass Gadget { public static int Create(int n) { return n; } }\n"
                           "class C { void M() { Gadget.Create(|",
                           g_completion_text, sizeof(g_completion_text));
    own.text = g_completion_text;
    own.length = (u32)strlen(g_completion_text);
    own.language = SOURCE_CSHARP;
    own.file = INVALID_INDEX;
    own.namespaces = &g_using_namespaces;
    own.types = &g_using_types;
    completion_signature(0, &own, &g_context, &sig);
    CHECK(!sig.dotnet_type);

    // Overloads, in the order the assembly declares them; the first with a
    // parameter for the argument shows. A nested type's methods, fields,
    // delegates and operators are not overloads of it.
    static char lines[COMPLETION_METADATA_LINES];
    const char* console =
        "#region Assembly System.Console, Version=10.0.0.0\n"
        "#endregion\n"
        "\n"
        "namespace System\n"
        "{\n"
        "    public static class Console\n"
        "    {\n"
        "        public static Func<int> WriteLine;\n"
        "        public static void WriteLine();\n"
        "        public static void WriteLine(string? value);\n"
        "        public static void WriteLine(string format, params object?[]? arg);\n"
        "        public static T Read<T>(string prompt = \")\", int tries = 1) where T : class, new();\n"
        "        public static Console operator +(Console a, Console b);\n"
        "        public delegate void WriteLine(int x);\n"
        "        public class Nested\n"
        "        {\n"
        "            public void WriteLine(int x);\n"
        "        }\n"
        "    }\n"
        "}\n";
    memset(&sig, 0, sizeof(sig));
    sig.dotnet_type = 1;
    memcpy(sig.dotnet_name, "WriteLine", 9);
    sig.dotnet_name_len = 9;
    CHECK(completion_signature_metadata(&sig, str_cstr(console), lines));
    CHECK(sig.overloads == 3 && sig.overload == 1 && str_cstr(sig.text) == STR("void WriteLine(string? value)"));
    completion_signature_select(0, 0, &sig, 1);
    CHECK(sig.overload == 2 &&
          str_cstr(sig.text) == STR("void WriteLine(string format, params object?[]? arg)"));
    completion_signature_select(0, 0, &sig, 1);
    CHECK(sig.overload == 0 && str_cstr(sig.text) == STR("void WriteLine()") && sig.param_start == sig.param_end);
    sig.argument = 4;
    memset(sig.text, 0, sizeof(sig.text));
    CHECK(completion_signature_lines(&sig, lines, sig.overloads) && sig.overload == 2 &&
          signature_param(&sig) == STR("params object?[]? arg"));
    // Constraints are left out, defaults are kept whole.
    memset(&sig, 0, sizeof(sig));
    sig.dotnet_type = 1;
    memcpy(sig.dotnet_name, "Read", 4);
    sig.dotnet_name_len = 4;
    CHECK(completion_signature_metadata(&sig, str_cstr(console), lines) && sig.overloads == 1);
    CHECK(str_cstr(sig.text) == STR("T Read<T>(string prompt = \")\", int tries = 1)") &&
          signature_param(&sig) == STR("string prompt = \")\""));
    // Every input is hostile: damaged or long lines never read or write past their ends.
    static char hostile[8192];
    u32 n = (u32)snprintf(hostile, sizeof(hostile), "namespace X\n{\n        public void Read(");
    for (u32 i = 0; i < 300; ++i) n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "int a%u, ", i);
    n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "int z);\n        Read(;\n        )Read(\";\n");
    for (u32 i = 0; i < 40; ++i) n += (u32)snprintf(hostile + n, sizeof(hostile) - n, "        void Read(int x);\n");
    memset(&sig, 0, sizeof(sig));
    sig.dotnet_type = 1;
    memcpy(sig.dotnet_name, "Read", 4);
    sig.dotnet_name_len = 4;
    CHECK(completion_signature_metadata(&sig, str_make(hostile, n), lines));
    CHECK(sig.overloads == COMPLETION_MAX_OVERLOADS && sig.length < sizeof(sig.text));
    for (s32 i = 0; i < (s32)COMPLETION_MAX_OVERLOADS; ++i) {
        completion_signature_select(0, 0, &sig, 1);
        CHECK(sig.length < sizeof(sig.text) && sig.param_start <= sig.param_end && sig.param_end <= sig.length);
    }
    for (u32 cut = 0; cut < (u32)strlen(console); ++cut) {
        memset(&sig, 0, sizeof(sig));
        sig.dotnet_type = 1;
        memcpy(sig.dotnet_name, "WriteLine", 9);
        sig.dotnet_name_len = 9;
        completion_signature_metadata(&sig, str_make(console, cut), lines);
        CHECK(sig.length < sizeof(sig.text) && sig.param_end <= sig.length);
    }
    memory_shutdown(&memory);
    memset(&g_using_namespaces, 0, sizeof(g_using_namespaces));
    memset(&g_using_types, 0, sizeof(g_using_types));
}

// Runs `fn` on a thread with a stack the size of a worker's
// (platform_thread_start's on Windows; 128 KB elsewhere), and waits.
#if !defined(_WIN32)
#include <pthread.h>
static void* deep_thread_main(void* data) {
    PlatformThread* t = (PlatformThread*)data;
    t->fn(t->data);
    return 0;
}
#endif

static void deep_run(PlatformThreadFn fn, void* data) {
#if defined(_WIN32)
    PlatformThread thread;
    memset(&thread, 0, sizeof(thread));
    if (platform_thread_start(&thread, fn, data)) platform_thread_join(&thread);
#else
    PlatformThread thread;
    memset(&thread, 0, sizeof(thread));
    thread.fn = fn;
    thread.data = data;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, KB(128));
    pthread_t handle;
    if (pthread_create(&handle, &attr, deep_thread_main, &thread) == 0) pthread_join(handle, 0);
    pthread_attr_destroy(&attr);
#endif
}

static volatile u32 g_deep_ok;

// Resolutions as deep as the document makes them, on a worker-sized stack.
static void deep_chain_job(void*) {
    static char program[4096];
    u32 n = (u32)snprintf(program, sizeof(program), "using Anthropic;\nAnthropicClient a0 = new();\n");
    for (u32 i = 1; i <= 60 && n < sizeof(program) - 256; ++i) {
        n += (u32)snprintf(program + n, sizeof(program) - n, "var a%u = a%u;\n", i, i - 1);
    }
    // A few hops resolve; sixty stop cleanly.
    static char marked[8192];
    snprintf(marked, sizeof(marked), "%svar near = a3.Mess|ages;\n", program);
    const CompletionDefinition* d = define(0, 0, marked, SOURCE_CSHARP);
    if (d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_member) ++g_deep_ok;
    snprintf(marked, sizeof(marked), "%svar far = a60.Messages.Cre|ate(null);\n", program);
    d = define(0, 0, marked, SOURCE_CSHARP);
    if (d->kind == COMPLETION_DEFINITION_NONE) ++g_deep_ok;
    // Locals that name themselves and each other, and a long chain.
    static const char* const cycle_body =
        "using Anthropic;\nclass C { void M() {\n    var x = y.Messages;\n    var y = x.Messages;\n"
        "    var z = z.z.z.z.z.z.z.z.z.z.z.z.z.z.z.z.z.z.z.z;\n    ";
    snprintf(marked, sizeof(marked), "%s%s", cycle_body, "x.Messages.Cre|ate(null); } }");
    d = define(0, 0, marked, SOURCE_CSHARP);
    b32 cycle = d->kind == COMPLETION_DEFINITION_NONE;
    snprintf(marked, sizeof(marked), "%s%s", cycle_body, "z.Mess|ages; } }");
    d = define(0, 0, marked, SOURCE_CSHARP);
    if (cycle && d->kind == COMPLETION_DEFINITION_NONE) ++g_deep_ok;
}

// Go To Definition follows an expression through the reference assemblies'
// signatures: a member's type, a method's return type, `await`, foreach
// and `out var`, so every member of a chain like
// `(await client.Messages.Create(p)).Content` goes to its declaration, as
// in Visual Studio, even when its namespace is not imported.
static void test_go_to_definition_through_assemblies(void) {
    Memory memory;
    MemoryBudget budget = test_budget();
    budget.permanent = MB(24);   // the types
    CHECK(memory_init(&memory, budget));
    CHECK(dotnet_namespaces_init(&g_using_namespaces, &memory.permanent) &&
          dotnet_types_init(&g_using_types, &memory.permanent));
    static u8 image[16384];
    u32 size = test_sdk_library(image, sizeof(image));
    CHECK(size && dotnet_read_assembly(str_make((const char*)image, size), &g_using_namespaces, &g_using_types));
    const DotnetTypes* types = &g_using_types;
    u32 anthropic = dotnet_namespaces_find(&g_using_namespaces, STR("Anthropic"));
    u32 messages = dotnet_namespaces_find(&g_using_namespaces, STR("Anthropic.Models.Messages"));
    u32 client = dotnet_types_find(types, anthropic, STR("AnthropicClient"));
    u32 service = dotnet_types_find(types, dotnet_namespaces_find(&g_using_namespaces, STR("Anthropic.Services")),
                                    STR("IMessageService"));
    u32 message = dotnet_types_find(types, messages, STR("Message"));
    u32 block = dotnet_types_find(types, messages, STR("ContentBlock"));
    u32 text_block = dotnet_types_find(types, messages, STR("TextBlock"));
    u32 usage = dotnet_types_find(types, messages, STR("Usage"));
    u32 box = dotnet_types_find(types, anthropic, STR("Box"));
    CHECK(client != INVALID_INDEX && service != INVALID_INDEX && message != INVALID_INDEX && block != INVALID_INDEX &&
          text_block != INVALID_INDEX && usage != INVALID_INDEX && box != INVALID_INDEX && !types->truncated);
    if (client == INVALID_INDEX || service == INVALID_INDEX || message == INVALID_INDEX || box == INVALID_INDEX) {
        memory_shutdown(&memory);
        return;
    }
    // Members keep their types, spelled as C# writes them.
    struct Typed {
        u32 type;
        const char* member;
        const char* spelled;
        b32 out;
    };
    const Typed typed[] = {
        { client, "Messages", "IMessageService", 0 },
        { service, "Create", "Task<Message>", 0 },
        { message, "Content", "IReadOnlyList<ContentBlock>", 0 },
        { message, "Boxed", "Box<TextBlock>", 0 },
        { block, "TryPickText", "bool", 0 },
        { block, "TryPickText", "TextBlock", 1 },
        { text_block, "Text", "string", 0 },
        { usage, "InputTokens", "long", 0 },
        { box, "Value", "T", 0 },
        { box, "Items", "IReadOnlyList<T>", 0 },
    };
    for (u32 i = 0; i < ARRAY_COUNT(typed); ++i) {
        const Typed* e = &typed[i];
        char spelled[128];
        spelled[0] = 0;
        u32 first = types->type_first[e->type];
        for (u32 m = first; m < first + types->type_member_count[e->type]; ++m) {
            if (dotnet_name(types, types->member_name[m]) != str_cstr(e->member)) continue;
            dotnet_ref_spell(types, e->out ? types->member_out[m] : types->member_type[m], 0, 0, spelled,
                             sizeof(spelled));
        }
        CHECK(str_cstr(spelled) == str_cstr(e->spelled));
        if (str_cstr(spelled) != str_cstr(e->spelled)) printf("  %s: \"%s\"\n", e->member, spelled);
    }
    char tiny[4];
    CHECK(dotnet_ref_spell(types, 0, 0, 0, tiny, sizeof(tiny)) == 0 || strlen(tiny) < sizeof(tiny));
    // Use Explicit Type writes what an assembly member's signature says.
    struct Explicit {
        const char* marked;
        const char* type;
    };
    const Explicit explicit_cases[] = {
        { "using Anthropic;\nvar c = new AnthropicClient();\n|var s = c.Messages;", "IMessageService" },
        { "using Anthropic;\nAnthropicClient c = new();\n|var m = c.Messages.Create(null);", "Task<Message>" },
        { "using Anthropic;\nAnthropicClient c = new();\nvar m = await c.Messages.Create(null);\n|var u = m.Usage;",
          "Usage" },
        { "using Anthropic;\nvar c = new AnthropicClient();\n|var s = c.Nothing;", "" },
        // The screenshot's program: the awaited message, its content blocks
        // and the out variable of TryPickText.
        { "using Anthropic;\nAnthropicClient c = new();\n|var m = await c.Messages.Create(null);", "Message" },
        { "using Anthropic;\nAnthropicClient c = new();\nvar m = await c.Messages.Create(null);\n"
          "foreach (|var block in m.Content) { }", "ContentBlock" },
        { "using Anthropic;\nAnthropicClient c = new();\nvar m = await c.Messages.Create(null);\n"
          "foreach (var block in m.Content) { if (block.TryPickText(out |var tb)) { } }", "TextBlock" },
        { "using Anthropic.Models.Messages;\nclass C { void M(ContentBlock b) {\n"
          "    if (b.TryPickText(out va|r tb)) { } } }", "TextBlock" },
        { "using Anthropic.Models.Messages;\nclass C { void M(ContentBlock b) {\n"
          "    F(b.TryPickText(out |var tb), 1); } }", "TextBlock" },
        // Not an out parameter the signature has: not known.
        { "using Anthropic.Models.Messages;\nclass C { void M(ContentBlock b) {\n"
          "    if (b.Nothing(out |var tb)) { } } }", "" },
        { "using Anthropic.Models.Messages;\nclass C { void M(ContentBlock b) {\n"
          "    if (b.TryPickText(ref |var tb)) { } } }", "" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(explicit_cases); ++i) {
        const char* got = explicit_type(explicit_cases[i].marked, 0, INVALID_INDEX, 0, &g_using_namespaces, types);
        CHECK(strcmp(got, explicit_cases[i].type) == 0);
        if (strcmp(got, explicit_cases[i].type) != 0) printf("  explicit `%s`: `%s`\n", explicit_cases[i].marked, got);
    }

    // The program Visual Studio users write against the SDK.
    static const char* const program =
        "using Anthropic;\n"
        "using Anthropic.Models.Messages;\n"
        "\n"
        "AnthropicClient client = new();\n"
        "List<MessageParam> messages = [];\n"
        "int messageCount = 0;\n"
        "while (messageCount < 10)\n"
        "{\n"
        "    MessageCreateParams createParams = new()\n"
        "    {\n"
        "        MaxTokens = 1024,\n"
        "        Messages = messages.AsReadOnly(),\n"
        "    };\n"
        "\n"
        "    var message = await client.Mess@ages.Cre@ate(createParams);\n"
        "\n"
        "    string messageResponseText = \"\";\n"
        "    foreach (var block in message.Con@tent)\n"
        "    {\n"
        "        if (block.TryPick@Text(out var textBlock))\n"
        "        {\n"
        "            messageResponseText += textBlock.Te@xt;\n"
        "        }\n"
        "    }\n"
        "    Console.WriteLine(message.Us@age.Input@Tokens);\n"
        "    foreach (var boxed in message.Boxed.It@ems) { var n = boxed.Te@xt; }\n"
        "    var first = message.Content[0].TryPick@Text(out TextBlock typed);\n"
        "    var value = message.Boxed.Va@lue.Te@xt;\n"
        "    ++messageCount;\n"
        "}\n";
    struct Expect {
        u32 type;
        const char* name;
    };
    const Expect expected[] = {
        { client, "Messages" }, { service, "Create" }, { message, "Content" }, { block, "TryPickText" },
        { text_block, "Text" }, { message, "Usage" },  { usage, "InputTokens" }, { box, "Items" },
        { text_block, "Text" }, { block, "TryPickText" }, { box, "Value" }, { text_block, "Text" },
    };
    // Each `@` in turn is the caret.
    u32 marks = 0;
    for (const char* p = program; *p; ++p) marks += *p == '@';
    CHECK(marks == ARRAY_COUNT(expected));
    static char marked[4096];
    for (u32 k = 0; k < marks && k < ARRAY_COUNT(expected); ++k) {
        u32 n = 0, seen = 0;
        for (const char* p = program; *p && n + 1 < sizeof(marked); ++p) {
            if (*p != '@') marked[n++] = *p;
            else if (seen++ == k) marked[n++] = '|';
        }
        marked[n] = 0;
        const CompletionDefinition* d = define(0, 0, marked, SOURCE_CSHARP);
        b32 ok = d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == expected[k].type && d->dotnet_member &&
                 str_cstr(d->name) == str_cstr(expected[k].name);
        CHECK(ok);
        if (!ok) printf("  mark %u (%s): kind %u type %u\n", k, expected[k].name, d->kind, d->dotnet_type);
    }
    // The out variable is a local of the statement's scope.
    const CompletionDefinition* d =
        define(0, 0, "using Anthropic.Models.Messages;\nclass C { void M(ContentBlock b) {\n"
                     "    if (b.TryPickText(out var tb)) { var s = t|b.Text; } } }", SOURCE_CSHARP);
    CHECK(defined_here(d, "tb"));
    // Completion lists the members of what an assembly member returns.
    CompletionSession* s = complete_types("using Anthropic;\nAnthropicClient c = new();\nc.Messages.|");
    CHECK(s->resolved && has_item(s, "Create"));
    s = complete_types("using Anthropic;\nAnthropicClient c = new();\nvar m = await c.Messages.Create(null);\nm.|");
    CHECK(s->resolved && has_item(s, "Content") && has_item(s, "Usage") && !has_item(s, "Create"));
    // Nothing more is guessed: a Task not awaited has no Content, a member
    // that is not there resolves nothing.
    s = complete_types("using Anthropic;\nAnthropicClient c = new();\nvar m = c.Messages.Create(null);\nm.|");
    CHECK(!has_item(s, "Content"));
    CHECK(define(0, 0, "using Anthropic;\nclass C { void M(AnthropicClient c) { c.Messages.Nothing.Cre|ate(); } }",
                 SOURCE_CSHARP)->kind == COMPLETION_DEFINITION_NONE);
    CHECK(define(0, 0, "using Anthropic;\nclass C { void M(AnthropicClient c) { var m = c.Messages.Create(null);\n"
                       "    m.Con|tent; } }", SOURCE_CSHARP)->kind == COMPLETION_DEFINITION_NONE);

    // A long chain of locals, each naming the one before, and locals that
    // name themselves: resolution stops cleanly, on a stack the size of a
    // worker's.
    g_deep_ok = 0;
    deep_run(deep_chain_job, 0);
    CHECK(g_deep_ok == 3);

    // Full is not fatal: with room for only a few refs, every type is still
    // read, the members whose types did not fit have none, and Go To
    // Definition still finds the members it can reach.
    dotnet_namespaces_clear(&g_using_namespaces);
    dotnet_types_clear(&g_using_types);
    g_using_types.ref_capacity = 3;
    CHECK(dotnet_read_assembly(str_make((const char*)image, size), &g_using_namespaces, &g_using_types));
    CHECK(types->truncated && types->ref_count == 3 && types->type_count == 8);
    u32 untyped = 0;
    for (u32 m = 0; m < types->member_count; ++m) {
        CHECK(types->member_type[m] == INVALID_INDEX || types->member_type[m] < 3);
        untyped += types->member_type[m] == INVALID_INDEX;
    }
    CHECK(untyped > 0 && types->member_count == 10);
    client = dotnet_types_find(types, dotnet_namespaces_find(&g_using_namespaces, STR("Anthropic")),
                               STR("AnthropicClient"));
    d = define(0, 0, "using Anthropic;\nclass C { void M(AnthropicClient c) { c.Mess|ages.Create(null); } }",
               SOURCE_CSHARP);
    CHECK(d->kind == COMPLETION_DEFINITION_METADATA && d->dotnet_type == client && d->dotnet_member);
    define(0, 0, marked, SOURCE_CSHARP);   // whatever resolves, nothing breaks
    g_using_types.ref_capacity = DOTNET_MAX_REFS;

    // Every input is hostile: damaged copies are read or refused, and every
    // ref and member type stays in bounds.
    static u8 copy[16384];
    u32 seed = 777;
    for (u32 round = 0; round < 3000; ++round) {
        memcpy(copy, image, size);
        for (u32 k = 0; k < 4; ++k) {
            seed = seed * 1103515245u + 12345u;
            u32 at = 0x248 + (seed >> 8) % (size - 0x248);
            seed = seed * 1103515245u + 12345u;
            copy[at] = (u8)(seed >> 16);
        }
        dotnet_namespaces_clear(&g_using_namespaces);
        dotnet_types_clear(&g_using_types);
        dotnet_read_assembly(str_make((const char*)copy, size), &g_using_namespaces, &g_using_types);
        for (u32 m = 0; m < types->member_count; ++m) {
            CHECK((types->member_type[m] == INVALID_INDEX || types->member_type[m] < types->ref_count) &&
                  (types->member_out[m] == INVALID_INDEX || types->member_out[m] < types->ref_count));
        }
        for (u32 r = 0; r < types->ref_count; ++r) {
            char spelled[64];
            dotnet_ref_spell(types, r, 0, 0, spelled, sizeof(spelled));
            CHECK(strlen(spelled) < sizeof(spelled));
        }
        if (round % 100 == 0) define(0, 0, marked, SOURCE_CSHARP);
    }
    memory_shutdown(&memory);
    memset(&g_using_namespaces, 0, sizeof(g_using_namespaces));
    memset(&g_using_types, 0, sizeof(g_using_types));
}

static u32 worker_post_text(CompletionWorker* w, const char* marked, u32 language,
                            u32 flags = COMPLETION_REQUEST_LIST) {
    CompletionRequest* r = completion_worker_request(w);
    char text[256];
    r->caret = caret_text(marked, text, sizeof(text));
    r->length = (u32)strlen(text);
    memcpy(r->text, text, r->length);
    r->language = language;
    r->file = INVALID_INDEX;
    r->flags = flags;
    r->refine_base = 0;
    return completion_worker_post(w);
}

static b32 result_has(const CompletionResult* r, const char* name) {
    for (u32 i = 0; r && i < r->count; ++i) {
        if (result_item(r, i) == str_cstr(name)) return 1;
    }
    return 0;
}

// A project's own assembly reference (Reference with a HintPath): its types
// complete once read, and after the library is rebuilt the next Reload or
// Rebuild Index (the same references posted again) reads it again.
static void test_completion_worker_assembly_reference(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_reference_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", 0);
    String path = test_put_file(&memory, root, "libs/Acme.dll", image, size);
    CHECK(path.len);
    char spec[1024];
    snprintf(spec, sizeof(spec), "S %.*s%cnone\nN %.*s%cnone\nX %.*s%cnone\nF net10.0\nA %.*s\n", (int)root.len,
             root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP,
             (int)path.len, path.data);

    static CompletionWorker worker;
    CompletionWorker* w = &worker;
    u64 bytes = completion_worker_memory_required(4096);
    void* block = malloc(bytes);
    Arena arena;
    arena_init(&arena, block, bytes, "worker");
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, 0, 0, 0));
    completion_worker_references(w, str_cstr(spec), 0);
    // Go To Definition before the assemblies are read: the answer waits for
    // them, then shows the type's metadata with the caret on the member.
    u32 seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Gadget.Cre|ate(); } }", SOURCE_CSHARP,
                               COMPLETION_REQUEST_DEFINITION);
    const CompletionResult* result = worker_result(w, 0);
    const CompletionDefinition* d = result ? &result->definition : 0;
    CHECK(result && result->definition_seq == seq && result->list_seq == 0 && d->kind == COMPLETION_DEFINITION_METADATA &&
          str_make(d->full_name, d->full_len) == STR("Acme.Widgets.Gadget") && d->namespace_len == 12 && d->text &&
          d->dotnet_member);
    if (d && d->text) {
        String source = str_make(d->text, d->text_len);
        CHECK(str_find(source, STR("public class Gadget"), 0) != INVALID_INDEX &&
              str_find(source, path, 0) != INVALID_INDEX);
        u32 at = 0;
        for (u32 line = 1; line < d->line && at < source.len; ++line) at = str_find_char(source, '\n', at) + 1;
        CHECK(d->line > 1 && str_starts_with(str_skip(source, at + d->column), STR("Create(")));
    }
    // A name it does not know: answered (nothing), once the assemblies are read.
    seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Nothing|Here(); } }", SOURCE_CSHARP,
                           COMPLETION_REQUEST_DEFINITION);
    result = worker_result(w, result);
    CHECK(result && result->definition_seq == seq && result->definition.kind == COMPLETION_DEFINITION_NONE);
    seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Gad| } }", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result_has(result, "Gadget") && !result_has(result, "Sprocket"));
    seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Gadget.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result->resolved && result_has(result, "Create"));
    seq = worker_post_text(w, "using |", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result_has(result, "Acme"));
    // The library is rebuilt with a new class; Rebuild Index posts the same
    // references again.
    size = test_library(image, sizeof(image), "Acme.Widgets", "Sprocket");
    CHECK(test_put_file(&memory, root, "libs/Acme.dll", image, size).len);
    completion_worker_references(w, str_cstr(spec), 0);
    seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Spr| } }", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result_has(result, "Sprocket") && result->note_len == 0);
    // Full is not fatal: a list says when types did not fit.
    w->types.truncated = 1;
    seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Gad| } }", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result_has(result, "Gadget") &&
          str_starts_with(str_make(result->note, result->note_len), STR("Some .NET types and members are missing")));
    completion_worker_shutdown(w);
    free(block);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// An assembly of test_assembly in `image`, its metadata stretched to the
// end of the image's `size` bytes (the rest of it unused).
static void test_assembly_stretch(u8* image, u32 size) {
    tw32(image + 0x178 + 8, size - 0x200);
    tw32(image + 0x178 + 16, size - 0x200);
    tw32(image + 0x200 + 12, size - 0x248);
}

// The worker reads the solution's assemblies once C# asks, and a using
// directive's list gets their namespaces.
static void test_completion_worker_namespaces(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_namespaces_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    static u8 image[8192];
    static const char* const defined[] = { "Demo.Core", "Demo.Net" };
    u32 size = test_assembly(image, sizeof(image), defined, 2, 0, 0);
    CHECK(test_put_file(&memory, root, "sdk/packs/Microsoft.NETCore.App.Ref/10.0.1/ref/net10.0/Demo.dll", image, size)
              .len);
    CHECK(test_put_file(&memory, root, "sdk/packs/Microsoft.NETCore.App.Ref/10.0.1/ref/net10.0/Broken.dll", "MZ", 2)
              .len);
    char spec[1024];
    snprintf(spec, sizeof(spec), "S %.*s%csdk\nN %.*s%cnone\nX %.*s%cnone\nF net10.0\n", (int)root.len, root.data,
             PATH_SEP, (int)root.len, root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP);

    static CompletionWorker worker;
    CompletionWorker* w = &worker;
    u64 bytes = completion_worker_memory_required(4096);
    void* block = malloc(bytes);
    Arena arena;
    arena_init(&arena, block, bytes, "worker");
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, 0, 0, 0));
    completion_worker_references(w, str_cstr(spec), 0);
    // Nothing is read before C# is edited.
    worker_post_text(w, "using |", SOURCE_C_FAMILY);
    const CompletionResult* result = worker_result(w, 0);
    CHECK(!w->dotnet_wanted && w->assemblies.count == 0);
    // A C# using directive: the list has the assemblies' namespaces once
    // they are read.
    u32 seq = worker_post_text(w, "using Demo.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result->active && result->resolved && !result->searching);
    CHECK(result && result->count == 2 && result_item(result, 0) == STR("Core") && result_item(result, 1) == STR("Net"));
    CHECK(w->assemblies.count == 2 && w->assemblies_read == 1 && w->assemblies_skipped == 1);
    // A damaged file has no namespaces to miss.
    CHECK(result && result->note_len == 0);
    // Full is not fatal: when references did not fit, or an assembly is too
    // large to read, the list says its namespaces are incomplete.
    completion_worker_references(w, str_cstr(spec), 1);
    seq = worker_post_text(w, "using Demo.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    String note = result ? str_make(result->note, result->note_len) : str_make("", 0);
    CHECK(result && result->list_seq == seq && result->count == 2);
    CHECK(str_starts_with(note, STR("Some namespaces are missing:")) &&
          str_find(note, STR("more references than fit"), 0) != INVALID_INDEX);
    // Large libraries are read: NuGet packages such as Anthropic's have
    // several MB of metadata.
    static u8 wide[0x248 + MB(8)];
    static const char* const wide_defined[] = { "Wide.Client" };
    CHECK(test_assembly(wide, (u32)sizeof(wide), wide_defined, 1, 0, 0));
    test_assembly_stretch(wide, (u32)sizeof(wide));
    CHECK(test_put_file(&memory, root, "sdk/packs/Microsoft.NETCore.App.Ref/10.0.1/ref/net10.0/Wide.dll", wide,
                        (u32)sizeof(wide))
              .len);
    completion_worker_references(w, str_cstr(spec), 0);
    seq = worker_post_text(w, "using Wide.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result->count == 1 && result_item(result, 0) == STR("Client"));
    CHECK(w->assemblies_read == 2 && w->assemblies_too_large == 0 && result && result->note_len == 0);
    static u8 large[0x248 + DOTNET_METADATA_BYTES + 64];
    u32 large_size = (u32)sizeof(large);
    CHECK(test_assembly(large, large_size, defined, 1, 0, 0));
    // Its metadata now runs to the end of a file just over the limit.
    test_assembly_stretch(large, large_size);
    CHECK(test_put_file(&memory, root, "sdk/packs/Microsoft.NETCore.App.Ref/10.0.1/ref/net10.0/Large.dll", large,
                        large_size)
              .len);
    completion_worker_references(w, str_cstr(spec), 0);
    seq = worker_post_text(w, "using Demo.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    note = result ? str_make(result->note, result->note_len) : str_make("", 0);
    CHECK(result && result->list_seq == seq && result->count == 2 && w->assemblies_too_large == 1);
    CHECK(str_find(note, STR("1 assembly too large to read"), 0) != INVALID_INDEX &&
          str_find(note, STR("references"), 0) == INVALID_INDEX);
    // Elsewhere in C# the list says the assembly's types are missing too.
    seq = worker_post_text(w, "class C { D|", SOURCE_CSHARP);
    result = worker_result(w, result);
    note = result ? str_make(result->note, result->note_len) : str_make("", 0);
    CHECK(result && result->list_seq == seq &&
          note == STR("Some .NET types and members are missing: 1 assembly too large to read"));
    // Another spec replaces it: no assemblies, no namespaces.
    snprintf(spec, sizeof(spec), "S %.*s%cnone\nF net10.0\n", (int)root.len, root.data, PATH_SEP);
    completion_worker_references(w, str_cstr(spec), 0);
    seq = worker_post_text(w, "using Demo.|", SOURCE_CSHARP);
    result = worker_result(w, result);
    CHECK(result && result->list_seq == seq && result->count == 0 && w->namespaces.count == 0);
    completion_worker_shutdown(w);
    free(block);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

static volatile u32 g_colors_notified;

static void count_colors(void* user) {
    (void)user;
    atomic_add_u32(&g_colors_notified, 1);
}

// A C# document shown has the assemblies read; the editor gets their
// colors as a finished snapshot (and a call to say so), keeps the one it
// has while a newer one is built, and gets nothing new when nothing changed.
static void test_completion_worker_colors(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_colors_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    static u8 image[8192];
    u32 size = test_library(image, sizeof(image), "Acme.Widgets", 0);
    String path = test_put_file(&memory, root, "libs/Acme.dll", image, size);
    CHECK(path.len);
    char spec[1024];
    snprintf(spec, sizeof(spec), "S %.*s%cnone\nN %.*s%cnone\nX %.*s%cnone\nF net10.0\nA %.*s\n", (int)root.len,
             root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP, (int)root.len, root.data, PATH_SEP,
             (int)path.len, path.data);

    static CompletionWorker worker;
    CompletionWorker* w = &worker;
    u64 bytes = completion_worker_memory_required(4096);
    void* block = malloc(bytes);
    Arena arena;
    arena_init(&arena, block, bytes, "worker");
    g_colors_notified = 0;
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, count_colors, 0, 0));
    completion_worker_references(w, str_cstr(spec), 0);
    completion_worker_wait(w);
    // Nothing is read before C# is shown.
    CHECK(!completion_worker_colors(w) && w->assemblies.count == 0 && g_colors_notified == 0);
    completion_worker_want_dotnet(w);
    completion_worker_want_dotnet(w);   // cheap to repeat
    completion_worker_wait(w);
    const DotnetColors* colors = completion_worker_colors(w);
    CHECK(colors && colors->type_count == 4 && g_colors_notified == 1 && w->colors_published == 1);
    static u8 kinds[4096];
    const char* doc = "using Acme.Widgets;\nclass C { Gadget g; Sprocket s; Color c = Color.Red; }";
    color_csharp(colors, doc, kinds);
    CHECK(kind_of(doc, kinds, "Gadget") == SYNTAX_TYPE && kind_of(doc, kinds, "Red") == SYNTAX_ENUMERATOR);
    CHECK(kind_of(doc, kinds, "Sprocket") == SYNTAX_TEXT);
    CHECK(!completion_worker_colors(w));   // taken
    // Full is not fatal: when enum values did not fit the colors, a C# list says some are missing.
    w->colors_truncated = 1;
    worker_post_text(w, "class C { D|", SOURCE_CSHARP);
    const CompletionResult* result = worker_result(w, 0);
    CHECK(result && str_make(result->note, result->note_len) == STR("Some .NET types and members are missing: more than fit"));
    w->colors_truncated = 0;
    // The same references again (Reload, Rebuild Index): nothing changed,
    // nothing to color again.
    completion_worker_references(w, str_cstr(spec), 0);
    completion_worker_wait(w);
    CHECK(!completion_worker_colors(w) && g_colors_notified == 1);
    // The library is rebuilt with a new class: while the worker reads it the
    // editor keeps coloring with what it has; then it takes the new colors.
    size = test_library(image, sizeof(image), "Acme.Widgets", "Sprocket");
    CHECK(test_put_file(&memory, root, "libs/Acme.dll", image, size).len);
    completion_worker_references(w, str_cstr(spec), 0);
    completion_worker_wait(w);
    CHECK(g_colors_notified == 2 && colors->type_count == 4);
    color_csharp(colors, doc, kinds);
    CHECK(kind_of(doc, kinds, "Gadget") == SYNTAX_TYPE && kind_of(doc, kinds, "Sprocket") == SYNTAX_TEXT);
    const DotnetColors* rebuilt = completion_worker_colors(w);
    CHECK(rebuilt && rebuilt != colors && rebuilt->type_count == 5);
    color_csharp(rebuilt, doc, kinds);
    CHECK(kind_of(doc, kinds, "Gadget") == SYNTAX_TYPE && kind_of(doc, kinds, "Sprocket") == SYNTAX_TYPE);
    // The solution is closed: its types no longer color.
    completion_worker_references(w, STR(""), 0);
    completion_worker_wait(w);
    const DotnetColors* closed = completion_worker_colors(w);
    CHECK(closed && closed->type_count == 0);
    color_csharp(closed, doc, kinds);
    CHECK(kind_of(doc, kinds, "Gadget") == SYNTAX_TEXT);
    completion_worker_shutdown(w);
    free(block);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// ---------------------------------------------------------------------------
// The terminal.

// The text of screen row `row` (trailing spaces dropped).
static String test_row(const TerminalScreen* s, u32 row, char* buffer, u32 capacity) {
    u32 n = terminal_line_text(s, terminal_scrollback_count(s) + row, 0, s->columns, buffer, capacity);
    while (n && buffer[n - 1] == ' ') --n;
    return str_make(buffer, n);
}

static void test_feed(TerminalScreen* s, const char* text) {
    terminal_screen_feed(s, text, (u32)strlen(text));
}

static b32 test_screen_valid(const TerminalScreen* s) {
    return s->columns >= 1 && s->columns <= s->max_columns && s->rows >= 1 && s->rows <= s->max_rows &&
           s->cursor.x < s->columns && s->cursor.y < s->rows && s->line_count >= s->rows &&
           s->line_count <= s->line_capacity && s->line_first < s->line_capacity && s->scroll_top <= s->scroll_bottom &&
           s->scroll_bottom < s->rows && s->answer_length <= TERMINAL_ANSWER_CAPACITY;
}

static void test_terminal_screen_text(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    CHECK(s.columns == 20 && s.rows == 5 && terminal_scrollback_count(&s) == 0);
    char line[256];
    // Text, carriage returns and line feeds.
    test_feed(&s, "hello\r\nworld");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "hello");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "world");
    CHECK(s.cursor.x == 5 && s.cursor.y == 1);
    // Backspace and tabs.
    test_feed(&s, "\b\bLD\r\n\tx");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "worLD");
    CHECK(s.cursor.x == 9 && s.cursor.y == 2);
    // Lines wrap at the right edge; the wrapped line says so.
    test_feed(&s, "\r\n0123456789abcdefghijKL");
    u8 flags = 0;
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "0123456789abcdefghij");
    CHECK(terminal_line(&s, 3, &flags) && (flags & TERMINAL_LINE_WRAPPED));
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "KL");
    // The screen scrolls; lines leaving the top go to the scrollback.
    test_feed(&s, "\r\nnext");
    CHECK(terminal_scrollback_count(&s) == 1 && s.lines_pushed == 1);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "worLD");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "next");
    u32 n = terminal_line_text(&s, 0, 0, 5, line, sizeof(line));
    CHECK(str_make(line, n) == STR("hello"));
    // The scrollback keeps its newest lines: the oldest go when it is full.
    for (u32 i = 0; i < 30; ++i) test_feed(&s, "\r\nmore");
    CHECK(terminal_scrollback_count(&s) == 8 + 10 - 5 && s.lines_dropped > 0 && test_screen_valid(&s));
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "more");
    // Without autowrap the last column is overwritten.
    terminal_screen_reset(&s);
    test_feed(&s, "\x1b[?7l0123456789abcdefghijKL");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "0123456789abcdefghiL");
    CHECK(s.cursor.y == 0 && terminal_scrollback_count(&s) == 0);
    // Titles and other strings are skipped, with either terminator.
    terminal_screen_reset(&s);
    test_feed(&s, "\x1b]0;a title\x07one\x1b]2;another\x1b\\two\x1bP1$r\x1b\\");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "onetwo");
}

static void test_terminal_screen_editing(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 10, 5));
    char line[256];
    for (u32 i = 0; i < 5; ++i) {
        char text[32];
        snprintf(text, sizeof(text), "%sline%u", i ? "\r\n" : "", i);
        test_feed(&s, text);
    }
    // Cursor positions are 1-based and clamped to the screen.
    test_feed(&s, "\x1b[2;3H");
    CHECK(s.cursor.x == 2 && s.cursor.y == 1);
    test_feed(&s, "\x1b[999;999H");
    CHECK(s.cursor.x == 9 && s.cursor.y == 4);
    test_feed(&s, "\x1b[H\x1b[2B\x1b[3C");
    CHECK(s.cursor.x == 3 && s.cursor.y == 2);
    test_feed(&s, "\x1b[9A\x1b[99D");
    CHECK(s.cursor.x == 0 && s.cursor.y == 0);
    test_feed(&s, "\x1b[5G\x1b[3d");
    CHECK(s.cursor.x == 4 && s.cursor.y == 2);
    // Erasing in the line: to the end, to the start, characters.
    test_feed(&s, "\x1b[3;3H\x1b[K");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "li");
    test_feed(&s, "\x1b[2;3H\x1b[1K");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "   e1");
    test_feed(&s, "\x1b[4;1H\x1b[2X");
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "  ne3");
    // Deleting and inserting characters.
    test_feed(&s, "\x1b[5;1H\x1b[2P");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "ne4");
    test_feed(&s, "\x1b[2@XY");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "XYne4");
    // Inserting and deleting lines.
    test_feed(&s, "\x1b[1;1H\x1b[L");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "line0");
    test_feed(&s, "\x1b[M");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "line0");
    CHECK(terminal_scrollback_count(&s) == 0);
    // Erasing the display below the cursor, then all of it.
    test_feed(&s, "\x1b[3;1H\x1b[J");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "   e1");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "");
    test_feed(&s, "\x1b[2J");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    // A scroll region scrolls only its rows and keeps nothing.
    terminal_screen_reset(&s);
    test_feed(&s, "top\r\na\r\nb\r\nc\r\nbottom\x1b[2;4r\x1b[4;1H\nd");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "top");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "b");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "c");
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "d");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "bottom");
    CHECK(terminal_scrollback_count(&s) == 0);
    // Reverse index at the top of the region scrolls it down.
    test_feed(&s, "\x1b[2;1H\x1bM");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "b");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "bottom");
    // Saving and restoring the cursor.
    test_feed(&s, "\x1b[r\x1b[3;4H\x1b" "7\x1b[H\x1b" "8");
    CHECK(s.cursor.x == 3 && s.cursor.y == 2);
    test_feed(&s, "\x1b[5;2H\x1b[s\x1b[H\x1b[u");
    CHECK(s.cursor.x == 1 && s.cursor.y == 4);
    // Erasing the scrollback.
    for (u32 i = 0; i < 7; ++i) test_feed(&s, "\r\nx");
    CHECK(terminal_scrollback_count(&s) > 0);
    test_feed(&s, "\x1b[3J");
    CHECK(terminal_scrollback_count(&s) == 0 && test_screen_valid(&s));
}

static void test_terminal_screen_colors_and_text(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    // SGR: 16 colors, attributes, reset.
    test_feed(&s, "\x1b[31;1mR\x1b[0mD\x1b[4;7;94;42mU\x1b[22;24;27;39;49mN");
    const TerminalCell* row = terminal_row(&s, 0);
    CHECK((row[0].ch & TERMINAL_CODE_POINT_MASK) == 'R' && row[0].fg == 1 + 1 && (row[0].ch & TERMINAL_BOLD));
    CHECK(row[1].fg == TERMINAL_COLOR_DEFAULT && !(row[1].ch & TERMINAL_ATTRIBUTE_MASK));
    CHECK(row[2].fg == 1 + 12 && row[2].bg == 1 + 2 && (row[2].ch & TERMINAL_UNDERLINE) && (row[2].ch & TERMINAL_INVERSE));
    CHECK(row[3].fg == TERMINAL_COLOR_DEFAULT && row[3].bg == TERMINAL_COLOR_DEFAULT && !(row[3].ch & TERMINAL_ATTRIBUTE_MASK));
    // 256 colors and 24-bit colors (with ';' or ':').
    test_feed(&s, "\x1b[38;5;200mA\x1b[48;2;255;0;128mB\x1b[38:2:10:20:30mC\x1b[m");
    CHECK(row[4].fg == 1 + 200);
    u32 palette[16];
    for (u32 i = 0; i < 16; ++i) palette[i] = i;
    u32 rgba = terminal_color_rgba(row[5].bg, palette);
    CHECK((rgba & 0xFF) == 255 && ((rgba >> 8) & 0xFF) == 0 && ((rgba >> 16) & 0xFF) >= 120 && ((rgba >> 16) & 0xFF) <= 135);
    CHECK((row[6].fg & TERMINAL_COLOR_RGB) != 0);
    CHECK(terminal_color_rgba(1 + 3, palette) == 3 && terminal_color_rgba(1 + 16, palette) == DRAW_RGBA(0, 0, 0, 255));
    CHECK(terminal_color_rgba(1 + 231, palette) == DRAW_RGBA(255, 255, 255, 255));
    CHECK(terminal_color_rgba(1 + 232, palette) == DRAW_RGBA(8, 8, 8, 255));
    // Erasing fills with the current background.
    test_feed(&s, "\r\n\x1b[44m\x1b[K\x1b[m");
    CHECK(terminal_row(&s, 1)[10].bg == 1 + 4);
    // UTF-8, also split between feeds; invalid bytes show U+FFFD.
    terminal_screen_reset(&s);
    test_feed(&s, "caf\xC3");
    test_feed(&s, "\xA9 \xFF!");
    char line[256];
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "caf\xC3\xA9 \xEF\xBF\xBD!");
    // Overlong forms and surrogates are invalid too.
    test_feed(&s, "\r\n\xC0\xAF\xE0\x80\xAF\xED\xA0\x80.");
    String bad = test_row(&s, 1, line, sizeof(line));
    CHECK(bad.len > 0 && bad.data[bad.len - 1] == '.' && str_find(bad, STR("/"), 0) == INVALID_INDEX);
    // Wide characters take two cells; combining marks none.
    terminal_screen_reset(&s);
    test_feed(&s, "a\xE4\xB8\xAD" "b" "e\xCC\x81");
    row = terminal_row(&s, 0);
    CHECK((row[1].ch & TERMINAL_WIDE) && (row[2].ch & TERMINAL_WIDE_TAIL) && (row[3].ch & TERMINAL_CODE_POINT_MASK) == 'b');
    CHECK(s.cursor.x == 5);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "a\xE4\xB8\xAD" "be");
    CHECK(terminal_char_width('a') == 1 && terminal_char_width(0x4E2D) == 2 && terminal_char_width(0x301) == 0 &&
          terminal_char_width(0x1F600) == 2 && terminal_char_width(0xE9) == 1);
    // Overwriting half of a wide character clears the other half.
    test_feed(&s, "\x1b[1;3Hx");
    CHECK((terminal_row(&s, 0)[1].ch & TERMINAL_CODE_POINT_MASK) == 0 && (terminal_row(&s, 0)[2].ch & TERMINAL_CODE_POINT_MASK) == 'x');
    // A wide character that does not fit the line wraps whole.
    test_feed(&s, "\x1b[1;20H\xE4\xB8\xAD");
    CHECK((terminal_row(&s, 1)[0].ch & TERMINAL_WIDE) && s.cursor.y == 1 && s.cursor.x == 2);
}

static void test_terminal_screen_modes(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    char line[256];
    // The alternate screen: cleared, without scrollback, and the main
    // screen and its cursor come back.
    test_feed(&s, "main\r\nscreen");
    test_feed(&s, "\x1b[?1049h");
    CHECK(s.alternate && terminal_scrollback_count(&s) == 0);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    test_feed(&s, "\x1b[Halt\r\n\r\n\r\n\r\n\r\n\r\n");
    CHECK(terminal_scrollback_count(&s) == 0);
    test_feed(&s, "\x1b[?1049l");
    CHECK(!s.alternate && s.cursor.x == 6 && s.cursor.y == 1);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "main");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "screen");
    // Private modes.
    test_feed(&s, "\x1b[?25l\x1b[?1h\x1b[?2004h");
    CHECK((s.modes & TERMINAL_MODE_HIDE_CURSOR) && (s.modes & TERMINAL_MODE_CURSOR_KEYS) &&
          (s.modes & TERMINAL_MODE_BRACKETED_PASTE));
    test_feed(&s, "\x1b[?25h\x1b[?1l\x1b[?2004l");
    CHECK(!(s.modes & (TERMINAL_MODE_HIDE_CURSOR | TERMINAL_MODE_CURSOR_KEYS | TERMINAL_MODE_BRACKETED_PASTE)));
    // Queries are answered for the program.
    test_feed(&s, "\x1b[2;3H\x1b[6n\x1b[5n\x1b[c");
    CHECK(str_make(s.answer, s.answer_length) == STR("\x1b[2;3R\x1b[0n\x1b[?1;2c"));
    s.answer_length = 0;
    // Answers that do not fit are dropped, not overflowed.
    for (u32 i = 0; i < 100; ++i) test_feed(&s, "\x1b[6n");
    CHECK(s.answer_length <= TERMINAL_ANSWER_CAPACITY && s.answer_length > 0);
    s.answer_length = 0;
    // A full reset.
    test_feed(&s, "\x1b" "c");
    CHECK(s.cursor.x == 0 && s.cursor.y == 0 && s.modes == 0);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
}

static void test_terminal_screen_resize(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 6));
    char line[256];
    test_feed(&s, "one\r\ntwo\r\nthree\r\nfour");
    // Lower: lines below the cursor go first, then lines above it move into
    // the scrollback; the cursor stays on its line.
    terminal_screen_resize(&s, 20, 4);
    CHECK(s.rows == 4 && s.cursor.y == 3 && terminal_scrollback_count(&s) == 0);
    terminal_screen_resize(&s, 20, 2);
    CHECK(s.cursor.y == 1 && terminal_scrollback_count(&s) == 2 && s.lines_pushed == 2);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "three");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "four");
    // Higher: blank rows below.
    terminal_screen_resize(&s, 20, 5);
    CHECK(s.cursor.y == 1 && terminal_scrollback_count(&s) == 2);
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "four");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "");
    // Narrower keeps the cells; the cursor stays on the screen.
    test_feed(&s, "\x1b[2;1H0123456789abcdefghij");
    terminal_screen_resize(&s, 8, 5);
    CHECK(s.columns == 8 && s.cursor.x == 7 && test_screen_valid(&s));
    terminal_screen_resize(&s, 20, 5);
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "0123456789abcdefghij");
    // Sizes are clamped to the capacity, and to at least one cell.
    terminal_screen_resize(&s, 1000, 1000);
    CHECK(s.columns == 40 && s.rows == 10 && test_screen_valid(&s));
    terminal_screen_resize(&s, 0, 0);
    CHECK(s.columns == 1 && s.rows == 1 && test_screen_valid(&s));
    // Resizing on the alternate screen keeps the main screen's cursor in range.
    terminal_screen_resize(&s, 20, 6);
    test_feed(&s, "\x1b[6;1Hbottom\x1b[?1049h");
    terminal_screen_resize(&s, 20, 3);
    test_feed(&s, "\x1b[?1049l");
    CHECK(!s.alternate && s.cursor.y < 3 && test_screen_valid(&s));
    CHECK_STR(test_row(&s, s.cursor.y, line, sizeof(line)), "bottom");
}

// Random bytes, escape sequences and resizes: the screen stays valid and
// nothing is read or written out of bounds.
static void test_terminal_screen_survives_garbage(void) {
    static u8 block[MB(2)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 64, 16, 32, 30, 10));
    static const char* const pieces[] = {
        "\x1b[", "\x1b]", "\x1bP", "\x1b[?", "\x1b[>", ";", ":", "9999999999", "m", "H", "J", "K", "L", "M", "P",
        "@", "X", "r", "S", "T", "h", "l", "1049", "47", "1047", "25", "6", "7", "\x1b" "7", "\x1b" "8", "\x1b" "c",
        "\x1bM", "\x1b" "D", "\r", "\n", "\b", "\t", "\x07", "\x18", "\xE4\xB8\xAD", "\xC3", "\xF0\x9F\x98\x80",
        "\xFF", "text", "38;2;", "48;5;", "n", "c", "6n", "\x1b\\",
    };
    u32 seed = 12345;
    b32 valid = 1;
    char chunk[64];
    for (u32 i = 0; i < 200000 && valid; ++i) {
        seed = seed * 1103515245u + 12345u;
        u32 pick = (seed >> 8) % (ARRAY_COUNT(pieces) + 8);
        if (pick < ARRAY_COUNT(pieces)) {
            test_feed(&s, pieces[pick]);
        } else {
            u32 n = 1 + (seed >> 20) % sizeof(chunk);
            for (u32 k = 0; k < n; ++k) {
                seed = seed * 1103515245u + 12345u;
                chunk[k] = (char)(seed >> 16);
            }
            terminal_screen_feed(&s, chunk, n);
        }
        if (i % 997 == 0) terminal_screen_resize(&s, 1 + (seed >> 4) % 80, 1 + (seed >> 12) % 20);
        s.answer_length = 0;
        valid = test_screen_valid(&s);
    }
    CHECK(valid);
    // Every line can be read back.
    char line[64 * 4];
    u32 total = terminal_scrollback_count(&s) + s.rows;
    for (u32 i = 0; i < total; ++i) terminal_line_text(&s, i, 0, s.max_columns, line, sizeof(line));
    CHECK(!terminal_line(&s, total, 0));
}

static void test_terminal_shell_command(void) {
    static u8 scratch_block[KB(64)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    char dir[160], file[220];
    snprintf(dir, sizeof(dir), "jooballin terminal test %llu", (unsigned long long)platform_ticks());
    CHECK(platform_create_directory(&scratch, str_cstr(dir), 0));
    String absolute = platform_absolute_path(&scratch, &scratch, str_cstr(dir));
    char command[1024];
#if defined(_WIN32)
    snprintf(file, sizeof(file), "%s\\pwsh.exe", dir);
    CHECK(terminal_shell_command(&scratch, STR("C:\\nowhere"), STR("D:\\Windows\\"), command, sizeof(command)));
    CHECK(strcmp(command, "D:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe -NoLogo") == 0);
    char list[600];
    snprintf(list, sizeof(list), "C:\\nowhere;\"%.*s\";C:\\other", (int)absolute.len, absolute.data);
#else
    snprintf(file, sizeof(file), "%s/pwsh", dir);
    CHECK(terminal_shell_command(&scratch, STR("/nowhere"), STR(""), command, sizeof(command)));
    CHECK(strcmp(command, "/bin/sh") == 0 || strcmp(command, "'/bin/sh'") == 0);
    char list[600];
    snprintf(list, sizeof(list), "/nowhere:%.*s:/other", (int)absolute.len, absolute.data);
#endif
    // PowerShell 7 on PATH comes first (quoted, since the folder has spaces).
    FILE* f = fopen(file, "wb");
    CHECK(f != 0);
    if (f) fclose(f);
    CHECK(terminal_shell_command(&scratch, str_cstr(list), STR(""), command, sizeof(command)));
    CHECK((command[0] == '"' || command[0] == '\'') && str_find(str_cstr(command), STR("pwsh"), 0) != INVALID_INDEX &&
          str_find(str_cstr(command), STR("terminal test"), 0) != INVALID_INDEX &&
          str_find(str_cstr(command), STR("-NoLogo"), 0) != INVALID_INDEX);
    // A command line that does not fit is refused.
    CHECK(!terminal_shell_command(&scratch, str_cstr(list), STR(""), command, 8));
    remove(file);
#if defined(_WIN32)
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}

// Stands in for the shell: says where it runs, then answers each line typed
// ("size" prints the terminal's size, "exit" ends it with code 7).
static int fake_shell(void) {
    char dir[2048];
#if defined(_WIN32)
    if (!_getcwd(dir, sizeof(dir))) dir[0] = 0;
#else
    if (!getcwd(dir, sizeof(dir))) dir[0] = 0;
#endif
    printf("fake shell in %s\n", dir);
    fflush(stdout);
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (strcmp(line, "exit") == 0) return 7;
        if (strcmp(line, "size") == 0) {
#if defined(_WIN32)
            printf("size ?\n");
#else
            struct winsize size;
            memset(&size, 0, sizeof(size));
            ioctl(0, TIOCGWINSZ, &size);
            printf("size %ux%u\n", (unsigned)size.ws_col, (unsigned)size.ws_row);
#endif
        } else {
            printf("you typed: %s\n", line);
        }
        fflush(stdout);
    }
    return 1;
}

struct TestTerminal {
    TerminalRunner runner;
    TerminalScreen screen;
    u32 session;
    u32 restarts;
    char chunk[KB(16)];
};

// Whether `text` is on the screen or its scrollback. A line and the next are
// searched together, so text that wrapped (a long path) is found too.
static b32 test_terminal_shows(const TerminalScreen* s, const char* text) {
    char lines[2048];
    u32 total = terminal_scrollback_count(s) + s->rows;
    for (u32 i = 0; i < total; ++i) {
        u32 n = terminal_line_text(s, i, 0, s->columns, lines, sizeof(lines) / 2);
        if (i + 1 < total) n += terminal_line_text(s, i + 1, 0, s->columns, lines + n, sizeof(lines) / 2);
        if (str_find(str_make(lines, n), str_cstr(text), 0) != INVALID_INDEX) return 1;
    }
    return 0;
}

static void test_terminal_drain(TestTerminal* t) {
    for (;;) {
        b32 restarted = 0;
        u32 n = terminal_runner_read(&t->runner, t->chunk, sizeof(t->chunk), &t->session, &restarted);
        if (restarted) {
            terminal_screen_reset(&t->screen);
            ++t->restarts;
        }
        if (n == 0) break;
        terminal_screen_feed(&t->screen, t->chunk, n);
        if (t->screen.answer_length) terminal_runner_write(&t->runner, t->screen.answer, t->screen.answer_length);
        t->screen.answer_length = 0;
    }
}

// Drains output until `text` shows (or 15 seconds pass).
static b32 test_terminal_wait(TestTerminal* t, const char* text) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (test_terminal_shows(&t->screen, text)) return 1;
        platform_sleep_ms(5);
    }
    return 0;
}

// Drains output until session number `restarts` shows (or 15 seconds pass).
static b32 test_terminal_wait_restart(TestTerminal* t, u32 restarts) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (t->restarts >= restarts) return t->restarts == restarts;
        platform_sleep_ms(5);
    }
    return 0;
}

static b32 test_terminal_wait_state(TestTerminal* t, u32 state) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (terminal_runner_state(&t->runner) == state) return 1;
        platform_sleep_ms(5);
    }
    return 0;
}

static volatile u32 g_terminal_notified;

static void test_terminal_notify(void* user) {
    (void)user;
    atomic_add_u32(&g_terminal_notified, 1);
}

// The shell runs on a real pseudo terminal (ConPTY on Windows): it starts in
// the folder asked for, gets what is typed, sees the size, and its end, a
// restart and a failed start all show.
static void test_terminal_runner(void) {
    static TestTerminal t;
    static u8 block[MB(4)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal runner");
    if (!terminal_runner_init(&t.runner, &arena, test_terminal_notify, 0) ||
        !terminal_screen_init(&t.screen, &arena, 120, 40, 100, 80, 24)) {
        CHECK(!"terminal init");
        return;
    }
    CHECK(terminal_runner_state(&t.runner) == TERMINAL_IDLE);
    static u8 scratch_block[KB(64)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    char command[4096];
    u32 length = 0;
    command[0] = 0;
    CHECK(platform_append_argument(command, &length, sizeof(command), g_self));
    CHECK(platform_append_argument(command, &length, sizeof(command), STR("--fake-shell")));
    String data = data_path(&scratch, "Sample");
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), data, 80, 24));
    CHECK(test_terminal_wait(&t, "fake shell in") && test_terminal_shows(&t.screen, "Sample"));
    CHECK(t.restarts == 1 && terminal_runner_state(&t.runner) == TERMINAL_RUNNING && g_terminal_notified > 0);
    // Typed input arrives as lines (the terminal echoes them).
    CHECK(terminal_runner_write(&t.runner, "hello\r", 6));
    CHECK(test_terminal_wait(&t, "you typed: hello"));
#if !defined(_WIN32)
    terminal_runner_resize(&t.runner, 100, 30);
    CHECK(terminal_runner_write(&t.runner, "size\r", 5));
    CHECK(test_terminal_wait(&t, "size 100x30"));
#endif
    // Input that does not fit what waits is refused whole.
    static char big[TERMINAL_INPUT_RING + 1];
    CHECK(!terminal_runner_write(&t.runner, big, sizeof(big)));
    // The shell's end shows with its exit code.
    CHECK(terminal_runner_write(&t.runner, "exit\r", 5));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 7);
    // Starting again gives a new session on a clean screen, in the IDE's
    // folder when none is given.
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 2) && !test_terminal_shows(&t.screen, "you typed"));
    CHECK(test_terminal_wait(&t, "fake shell in"));
    CHECK(test_terminal_wait_state(&t, TERMINAL_RUNNING));
    // Starting while one runs ends that one first.
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), data, 80, 24));
    CHECK(test_terminal_wait_restart(&t, 3) && test_terminal_wait(&t, "fake shell in"));
    CHECK(test_terminal_wait_state(&t, TERMINAL_RUNNING));
    CHECK(terminal_runner_write(&t.runner, "again\r", 6));
    CHECK(test_terminal_wait(&t, "you typed: again"));
    CHECK(terminal_runner_write(&t.runner, "exit\r", 5));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 7);
#if defined(_WIN32)
    // A program that cannot start says so.
    CHECK(terminal_runner_start(&t.runner, STR("C:\\definitely\\missing\\shell.exe"), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 4));
    CHECK(test_terminal_wait_state(&t, TERMINAL_FAILED) && test_terminal_wait(&t, "Unable to start"));
#else
    // The shell that runs the command line reports what is missing.
    CHECK(terminal_runner_start(&t.runner, STR("/definitely/missing/shell"), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 4));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 127);
#endif
    // A command line too long for the runner is refused.
    static char long_command[TERMINAL_COMMAND_CAPACITY + 1];
    memset(long_command, 'x', TERMINAL_COMMAND_CAPACITY);
    CHECK(!terminal_runner_start(&t.runner, str_make(long_command, TERMINAL_COMMAND_CAPACITY), STR(""), 80, 24));
}

// Open Containing Folder: File Explorer selects the file, a terminal opens in
// its folder (Windows Terminal, else cmd.exe), and a path that could escape
// its quotes is never run.
static void test_reveal_commands(void) {
    char line[REVEAL_COMMAND_CAPACITY];
    u32 length = 0;
    String dir;
    memset(&dir, 0, sizeof(dir));
    u32 flags = 0;
    String file = STR("C:\\Code\\My Game\\Source\\main.cpp");
    CHECK(reveal_command(REVEAL_EXPLORER, 0, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"C:\\Code\\My Game\\Source\\main.cpp\"");
    CHECK(line[length] == 0 && dir.len == 0);
    CHECK(flags == PLATFORM_PROCESS_GUI);   // no console flashes up
    CHECK(!reveal_command(REVEAL_EXPLORER, 1, file, line, &length, sizeof(line), &dir, &flags) && length == 0);

    CHECK(reveal_command(REVEAL_TERMINAL, 0, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "wt.exe -d .");
    CHECK(flags == PLATFORM_PROCESS_GUI);
    CHECK_STR(dir, "C:\\Code\\My Game\\Source");
    CHECK(reveal_command(REVEAL_TERMINAL, 1, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "cmd.exe");
    CHECK(flags == 0);                      // a console of its own
    CHECK_STR(dir, "C:\\Code\\My Game\\Source");
    CHECK(!reveal_command(REVEAL_TERMINAL, 2, file, line, &length, sizeof(line), &dir, &flags));
    // A file at the root of a drive opens the drive's root, not its current folder.
    CHECK(reveal_command(REVEAL_TERMINAL, 0, STR("D:\\a.sln"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(dir, "D:\\");
    // Network shares work too.
    CHECK(reveal_command(REVEAL_EXPLORER, 0, STR("\\\\server\\share\\a.vcxproj"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"\\\\server\\share\\a.vcxproj\"");

    CHECK(reveal_command(REVEAL_EXPLORER, 0, STR("C:/Code/a b.h"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"C:\\Code\\a b.h\"");

    // Hostile or unusable paths give no command.
    const char* bad[] = {
        "", "a.cpp", "Source\\a.cpp", "C:", "C:a.cpp",
        "C:\\x\" & calc & \".cpp", "C:\\x\\a\nb.cpp", "C:\\x\\a\tb.cpp",
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        for (u32 kind = 0; kind < REVEAL_KIND_COUNT; ++kind) {
            CHECK(!reveal_command(kind, 0, str_cstr(bad[i]), line, &length, sizeof(line), &dir, &flags));
            CHECK(length == 0 && line[0] == 0 && flags == 0);
        }
        CHECK(!reveal_path_usable(str_cstr(bad[i])));
    }
    CHECK(!reveal_command(REVEAL_KIND_COUNT, 0, file, line, &length, sizeof(line), &dir, &flags));
    // Too long for the request buffer, or for the line: refused whole.
    static char long_path[REVEAL_PATH_CAPACITY + 8];
    memcpy(long_path, "C:\\", 3);
    memset(long_path + 3, 'a', sizeof(long_path) - 4);
    long_path[sizeof(long_path) - 1] = 0;
    CHECK(!reveal_path_usable(str_cstr(long_path)));
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, str_cstr(long_path), line, &length, sizeof(line), &dir, &flags));
    char small[16];
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, file, small, &length, sizeof(small), &dir, &flags));
    CHECK(length == 0 && small[0] == 0);
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, file, small, &length, 0, &dir, &flags));

    // The thread refuses what it cannot run before it ever starts a process.
    Revealer revealer;
    memset(&revealer, 0, sizeof(revealer));
    CHECK(!revealer_post(&revealer, REVEAL_EXPLORER, file));   // not started
    CHECK(revealer_init(&revealer, 0, 0));
    CHECK(!revealer_post(&revealer, REVEAL_EXPLORER, STR("C:\\x\"y.cpp")));
    CHECK(!revealer_post(&revealer, REVEAL_KIND_COUNT, file));
    u32 kind = 0;
    CHECK(!revealer_take_failure(&revealer, &kind));
    revealer_shutdown(&revealer);
}

// The taskbar's Jump List: the helper is given the recent solutions, newest
// first, one usable path per line, and what it says the user removed leaves
// the recent list, except the solution open now.
static void test_jump_list_protocol(void) {
    CHECK(jump_list_path_usable(STR("C:\\Code\\Game\\Game.slnx")));
    CHECK(jump_list_path_usable(STR("\\\\server\\share\\Game.sln")));
    CHECK(jump_list_path_usable(STR("D:/Code/a b.sln")));
    const char* bad[] = { "", "Game.sln", "Code\\Game.sln", "C:", "C:Game.sln", "C:\\x\" --warp \".sln",
                          "C:\\a\nb.sln", "C:\\a\rb.sln", "C:\\a\tb.sln" };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) CHECK(!jump_list_path_usable(str_cstr(bad[i])));
    static char long_path[JUMP_LIST_PATH_MAX + 2];
    memcpy(long_path, "C:\\", 3);
    memset(long_path + 3, 'a', JUMP_LIST_PATH_MAX - 3);
    CHECK(jump_list_path_usable(str_make(long_path, JUMP_LIST_PATH_MAX)));
    long_path[JUMP_LIST_PATH_MAX] = 'a';
    CHECK(!jump_list_path_usable(str_make(long_path, JUMP_LIST_PATH_MAX + 1)));

    // Lines: '\r\n' or '\n', empty ones skipped, an unterminated tail ignored.
    String text = STR("C:\\a.sln\r\n\nC:\\b.sln\nC:\\c.sln");
    u32 offset = 0;
    String line;
    CHECK(jump_list_next_line(text, &offset, &line));
    CHECK_STR(line, "C:\\a.sln");
    CHECK(jump_list_next_line(text, &offset, &line));
    CHECK_STR(line, "C:\\b.sln");
    CHECK(!jump_list_next_line(text, &offset, &line) && line.len == 0);
    CHECK(!jump_list_next_line(text, &offset, &line));
    CHECK(jump_list_has_line(text, STR("C:\\b.sln")) && !jump_list_has_line(text, STR("C:\\c.sln")));
    CHECK(!jump_list_has_line(text, STR("C:\\a")) && !jump_list_has_line(STR(""), STR("C:\\a.sln")));

    // The helper's input: usable paths, newest first, each once.
    String paths[] = { STR("C:\\Code\\New.slnx"), STR("relative.sln"), STR("C:\\Code\\Old.sln"),
                       STR("C:\\x\"y.sln"), STR("C:\\Code\\New.slnx") };
    char out[JUMP_LIST_TEXT_CAPACITY];
    u32 length = jump_list_format(paths, ARRAY_COUNT(paths), out, sizeof(out));
    CHECK_STR(str_make(out, length), "C:\\Code\\New.slnx\nC:\\Code\\Old.sln\n");
    // What does not fit is left out whole; at most JUMP_LIST_MAX_ITEMS go.
    length = jump_list_format(paths, ARRAY_COUNT(paths), out, 20);
    CHECK_STR(str_make(out, length), "C:\\Code\\New.slnx\n");
    CHECK(jump_list_format(paths, ARRAY_COUNT(paths), out, 0) == 0);
    static char many_text[JUMP_LIST_MAX_ITEMS + 4][16];
    String many[JUMP_LIST_MAX_ITEMS + 4];
    for (u32 i = 0; i < ARRAY_COUNT(many); ++i) {
        int n = snprintf(many_text[i], sizeof(many_text[i]), "C:\\%u.sln", i);
        many[i] = str_make(many_text[i], (u32)n);
    }
    length = jump_list_format(many, ARRAY_COUNT(many), out, sizeof(out));
    u32 lines = 0;
    offset = 0;
    while (jump_list_next_line(str_make(out, length), &offset, &line)) ++lines;
    CHECK(lines == JUMP_LIST_MAX_ITEMS);

    // Removed ones leave the recent list; others, unknown and hostile lines
    // change nothing; the open solution stays.
    static u8 block[(u64)WORKSPACE_RECENT_CAPACITY * WORKSPACE_PATH_CAPACITY + KB(4)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "recent");
    RecentList recent;
    CHECK(recent_init(&recent, &arena));
    recent_add(&recent, STR("C:\\Code\\A.sln"));
    recent_add(&recent, STR("C:\\Code\\B.sln"));
    recent_add(&recent, STR("C:\\Code\\C.slnx"));
    recent_add(&recent, STR("C:\\Code\\D.sln"));
    b32 kept = 1;
    CHECK(jump_list_apply_removed(&recent, STR("C:\\Code\\B.sln\r\nC:\\Code\\Missing.sln\nGame.sln\nC:\\Code\\A.sln"),
                                  STR(""), &kept) == 1);
    CHECK(!kept && recent.count == 3);
    CHECK_STR(recent_get(&recent, 0), "C:\\Code\\D.sln");
    CHECK_STR(recent_get(&recent, 1), "C:\\Code\\C.slnx");
    CHECK_STR(recent_get(&recent, 2), "C:\\Code\\A.sln");
    CHECK(jump_list_apply_removed(&recent, STR("c:\\code\\a.sln\nC:\\Code\\A.sln \n"), STR(""), &kept) == 0);
    CHECK(recent.count == 3);
    CHECK(jump_list_apply_removed(&recent, STR("C:\\Code\\D.sln\nC:\\Code\\A.sln\n"), STR("C:\\Code\\D.sln"), &kept) == 1);
    CHECK(kept && recent.count == 2);
    CHECK_STR(recent_get(&recent, 0), "C:\\Code\\D.sln");
    CHECK_STR(recent_get(&recent, 1), "C:\\Code\\C.slnx");
    CHECK(jump_list_apply_removed(&recent, STR("\x01\x02\n\n\n\xff\xfe"), STR(""), &kept) == 0 && !kept);
    CHECK(recent.count == 2);
}

// Waits until the worker has finished `runs` helper runs.
static b32 test_jump_list_wait(JumpListWorker* w, u32 runs) {
    u64 start = platform_ticks();
    while (jump_list_worker_runs(w) < runs) {
        if (platform_ticks_to_ms(platform_ticks() - start) > 20000) return 0;
        platform_sleep_ms(5);
    }
    return 1;
}

static volatile u32 g_jump_list_notified;

static void test_jump_list_notify(void* user) {
    (void)user;
    atomic_add_u32(&g_jump_list_notified, 1);
}

static b32 fake_read_file(const char* path, char* out, u32 capacity, u32* length);

// The fake helper's command line (see fake_helper).
static u32 test_jump_list_command(char* command, u32 capacity, const char* log, const char* code,
                                  const char* const* removed, u32 count) {
    u32 length = 0;
    command[0] = 0;
    b32 ok = platform_append_argument(command, &length, capacity, g_self) &&
             platform_append_argument(command, &length, capacity, STR("--fake-helper")) &&
             platform_append_argument(command, &length, capacity, STR("--jump-list")) &&
             platform_append_argument(command, &length, capacity, str_cstr(log)) &&
             platform_append_argument(command, &length, capacity, str_cstr(code));
    for (u32 i = 0; ok && i < count; ++i) ok = platform_append_argument(command, &length, capacity, str_cstr(removed[i]));
    CHECK(ok);
    return ok ? length : 0;
}

// The worker runs the helper off the caller's thread with the newest list
// and keeps what it says was removed until it is taken.
static void test_jump_list_worker(void) {
    static JumpListWorker w;
    CHECK(!jump_list_worker_post(&w, 0, 0));    // never started
    CHECK(jump_list_worker_take_removed(&w, 0, 0) == 0);
    CHECK(!jump_list_worker_init(&w, STR(""), 0, 0));
    if (g_self.len == 0) return;
    char log[256];
    snprintf(log, sizeof(log), "jooballin_jump_list_%llu.txt", (unsigned long long)platform_ticks());
    char command[4096];
    const char* const reported[] = { "C:\\Code\\Old.sln", "not a path", "C:\\Code\\Old.sln" };
    u32 length = test_jump_list_command(command, sizeof(command), log, "0", reported, ARRAY_COUNT(reported));
    g_jump_list_notified = 0;
    CHECK(jump_list_worker_init(&w, str_make(command, length), test_jump_list_notify, 0));
    String paths[] = { STR("C:\\Code\\New.slnx"), STR("C:\\Code\\Old.sln") };
    CHECK(jump_list_worker_post(&w, paths, ARRAY_COUNT(paths)));
    CHECK(test_jump_list_wait(&w, 1));
    static char text[JUMP_LIST_TEXT_CAPACITY];
    u32 got = 0;
    CHECK(fake_read_file(log, text, sizeof(text), &got));
    CHECK_STR(str_make(text, got), "C:\\Code\\New.slnx\nC:\\Code\\Old.sln\n");
    // Only usable paths, each once; an unfinished line is not one.
    CHECK(atomic_load_u32(&g_jump_list_notified) == 1);
    char removed[JUMP_LIST_TEXT_CAPACITY];
    got = jump_list_worker_take_removed(&w, removed, sizeof(removed));
    CHECK_STR(str_make(removed, got), "C:\\Code\\Old.sln\n");
    CHECK(jump_list_worker_take_removed(&w, removed, sizeof(removed)) == 0);   // taken once
    jump_list_worker_shutdown(&w);

    // A helper that fails reports nothing, and an empty list is still written.
    length = test_jump_list_command(command, sizeof(command), log, "1", reported, 1);
    g_jump_list_notified = 0;
    CHECK(jump_list_worker_init(&w, str_make(command, length), test_jump_list_notify, 0));
    CHECK(jump_list_worker_post(&w, 0, 0));
    CHECK(test_jump_list_wait(&w, 1));
    CHECK(fake_read_file(log, text, sizeof(text), &got) && got == 0);
    CHECK(jump_list_worker_take_removed(&w, removed, sizeof(removed)) == 0);
    CHECK(atomic_load_u32(&g_jump_list_notified) == 0);
    jump_list_worker_shutdown(&w);
    remove(log);
}

// ---------------------------------------------------------------------------
// Git

static void test_git_parsers(void) {
    static GitState s;
    memset(&s, 0, sizeof(s));
    git_parse_head(STR("ref: refs/heads/feature/login\n"), &s);
    CHECK_STR(str_make(s.head, s.head_len), "feature/login");
    CHECK(!s.detached && s.head_commit_len == 0);
    git_parse_head(STR("0123456789abcdef0123456789abcdef01234567\n"), &s);
    CHECK(s.detached);
    CHECK_STR(str_make(s.head, s.head_len), "0123456");
    CHECK_STR(str_make(s.head_commit, s.head_commit_len), "0123456789abcdef0123456789abcdef01234567");
    // Garbage and hostile names give no branch, never a crash.
    const char* bad_heads[] = { "", "ref:", "ref: refs/heads/-x", "ref: refs/heads/a..b", "xyz", "\x01\x02",
                                "ref: refs/heads/a b", "0123" };
    for (u32 i = 0; i < ARRAY_COUNT(bad_heads); ++i) {
        git_parse_head(str_cstr(bad_heads[i]), &s);
        CHECK(s.head_len == 0);
    }

    git_parse_head(STR("ref: refs/heads/main"), &s);
    git_parse_config(STR("[core]\n\tbare = false\n"
                         "[remote \"upstream\"]\n\turl = https://example.com/x.git\n"
                         "[remote \"origin\"]\n\turl = \"git@github.com:octo/game.git\" ; comment\n"
                         "\tfetch = +refs/heads/*:refs/remotes/origin/*\n"
                         "[branch \"other\"]\n\tremote = upstream\n\tmerge = refs/heads/other\n"
                         "[branch \"main\"]\n\tRemote = origin\n\tmerge = refs/heads/main\n"),
                     &s);
    CHECK_STR(str_make(s.upstream_remote, s.upstream_remote_len), "origin");
    CHECK_STR(str_make(s.upstream_branch, s.upstream_branch_len), "main");
    CHECK_STR(str_make(s.push_remote, s.push_remote_len), "origin");
    CHECK_STR(str_make(s.remote_url, s.remote_url_len), "git@github.com:octo/game.git");
    CHECK(s.github);
    // Without origin the first remote is the push remote; no upstream.
    git_parse_head(STR("ref: refs/heads/topic"), &s);
    git_parse_config(STR("[remote \"fork\"]\nurl = https://gitlab.com/a/b\n[branch \"main\"]\nremote = origin\n"), &s);
    CHECK(s.upstream_remote_len == 0 && s.upstream_branch_len == 0);
    CHECK_STR(str_make(s.push_remote, s.push_remote_len), "fork");
    CHECK(!s.github);
    git_parse_config(STR("[[[\n=\n[remote \"\x01\"]\nurl=\n[branch \"topic\"\nmerge = refs/heads/-bad\n"), &s);
    CHECK(s.upstream_remote_len == 0 && s.push_remote_len == 0 && s.remote_url_len == 0);

    CHECK(git_url_is_github(STR("https://github.com/octo/game.git")));
    CHECK(git_url_is_github(STR("https://user:token@GitHub.com/octo/game")));
    CHECK(git_url_is_github(STR("ssh://git@ssh.github.com:443/octo/game.git")));
    CHECK(git_url_is_github(STR("git@github.com:octo/game.git")));
    CHECK(!git_url_is_github(STR("https://github.com.evil.example/octo/game")));
    CHECK(!git_url_is_github(STR("https://gitlab.com/github.com/x")));
    CHECK(!git_url_is_github(STR("C:\\repos\\game")));
    CHECK(!git_url_is_github(STR("")));

    const char* good[] = { "main", "feature/login", "release-1.2", "user@x", "a.b" };
    for (u32 i = 0; i < ARRAY_COUNT(good); ++i) CHECK(git_branch_name_usable(str_cstr(good[i])));
    const char* bad[] = { "", "-f", "--force", "a b", "a..b", "a~1", "a^", "a:b", "a?", "a*", "a[b", "a\\b",
                          "/a", "a/", "a//b", "a.lock", "a/b.lock/c", ".a", "a/.b", "a.", "@", "a@{1}", "HEAD",
                          "a\"b", "a\nb" };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) CHECK(!git_branch_name_usable(str_cstr(bad[i])));

    git_status_begin(&s);
    git_status_line(STR("# branch.oid 0123456789abcdef0123456789abcdef01234567"), &s);
    git_status_line(STR("# branch.head main"), &s);
    git_status_line(STR("# branch.upstream origin/main"), &s);
    git_status_line(STR("# branch.ab +3 -12"), &s);
    git_status_line(STR("1 .M N... 100644 100644 100644 abc abc src/main.cpp"), &s);
    git_status_line(STR("2 R. N... 100644 100644 100644 abc abc R100 b.cpp\ta.cpp"), &s);
    git_status_line(STR(""), &s);
    CHECK(s.status_known && s.ahead == 3 && s.behind == 12 && s.changes == 2);
    git_status_line(STR("# branch.ab +99999999999999 -x"), &s);   // garbage counts stay bounded
    CHECK(s.changes == 2);

    char accounts[GIT_MAX_ACCOUNTS][GIT_NAME_CAPACITY];
    u32 n = git_parse_accounts(STR("octocat\r\nmona-lisa\nwarning: something odd\noctocat\n-bad\n\n"), accounts,
                               GIT_MAX_ACCOUNTS);
    CHECK(n == 2);
    CHECK_STR(str_cstr(accounts[0]), "octocat");
    CHECK_STR(str_cstr(accounts[1]), "mona-lisa");
    CHECK(git_parse_accounts(STR("a\nb\nc\n"), accounts, 2) == 2);
}

static b32 test_git_write(Arena* scratch, String root, const char* rel, const char* text) {
    ArenaMark mark = arena_mark(scratch);
    String path = path_join_normalize(scratch, root, str_cstr(rel), PATH_SEP);
    // Make the folders on the way.
    for (u32 i = root.len + 1; i < path.len; ++i) {
        if (path.data[i] != PATH_SEP) continue;
        char dir[1024];
        snprintf(dir, sizeof(dir), "%.*s", (int)i, path.data);
        test_make_directory(dir);
    }
    b32 ok = test_write_file(path.data, text);
    arena_restore(mark);
    return ok;
}

#define TEST_OID_A "1111111111111111111111111111111111111111"
#define TEST_OID_B "2222222222222222222222222222222222222222"
#define TEST_OID_C "3333333333333333333333333333333333333333"

static void test_git_reads_repository_files(void) {
    // The worker's sizes.
    static u8 arena_block[GIT_ARENA_SIZE];
    static u8 scratch_block[GIT_SCRATCH_SIZE];
    Arena arena, scratch;
    arena_init(&arena, arena_block, sizeof(arena_block), "git");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    char name[128];
    snprintf(name, sizeof(name), "jooballin_git_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(name));
    static u8 root_block[KB(16)];
    Arena root_arena;
    arena_init(&root_arena, root_block, sizeof(root_block), "root");
    String root = platform_absolute_path(&root_arena, &scratch, str_cstr(name));
    String repo_dir = path_join_normalize(&root_arena, root, STR("Game"), PATH_SEP);

    CHECK(test_git_write(&scratch, root, "Game/.git/HEAD", "ref: refs/heads/main\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/config",
                         "[core]\n\trepositoryformatversion = 0\n"
                         "[remote \"origin\"]\n\turl = https://github.com/octo/game.git\n"
                         "[branch \"main\"]\n\tremote = origin\n\tmerge = refs/heads/main\n"));
    // packed-refs: an older main (the loose ref wins), a packed-only remote
    // branch, tags (ignored), damaged lines and an overlong one.
    {
        ArenaMark mark = arena_mark(&scratch);
        String path = path_join_normalize(&scratch, root, STR("Game/.git/packed-refs"), PATH_SEP);
        FILE* f = fopen(path.data, "wb");
        CHECK(f != 0);
        if (f) {
            fputs("# pack-refs with: peeled fully-peeled sorted \n", f);
            fputs(TEST_OID_C " refs/heads/main\n", f);
            fputs(TEST_OID_C " refs/remotes/origin/old-release\n", f);
            for (u32 i = 0; i < 20000; ++i) fprintf(f, TEST_OID_C " refs/tags/v%u\n^" TEST_OID_A "\n", i);
            fputs("garbage line\nzz refs/heads/bad\n" TEST_OID_C " refs/heads/a..b\n", f);
            for (u32 i = 0; i < 70000; ++i) fputc('x', f);
            fputs("\n" TEST_OID_C " refs/heads/zz-last", f);   // no final line break
            fclose(f);
        }
        arena_restore(mark);
    }
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/heads/main", TEST_OID_A "\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/heads/feature/Login", TEST_OID_B "\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/heads/broken", "not an object name\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/remotes/origin/HEAD", "ref: refs/remotes/origin/main\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/remotes/origin/main", TEST_OID_A "\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/refs/remotes/origin/dev", TEST_OID_B "\n"));
    CHECK(test_git_write(&scratch, root, "Game/Source/Engine/main.cpp", "int main() {}\n"));

    // Found from a folder deep inside the work tree.
    static GitRepository repo;
    String deep = path_join_normalize(&root_arena, root, STR("Game/Source/Engine"), PATH_SEP);
    CHECK(git_find_repository(&scratch, deep, &repo));
    CHECK(str_make(repo.work_tree, repo.work_tree_len) == repo_dir);
    String git_dir = path_join_normalize(&root_arena, repo_dir, STR(".git"), PATH_SEP);
    CHECK(str_make(repo.git_dir, repo.git_dir_len) == git_dir);
    CHECK(str_make(repo.common_dir, repo.common_dir_len) == git_dir);
    CHECK(scratch.used == 0);
    CHECK(!git_find_repository(&scratch, STR("relative/path"), &repo));
    CHECK(!git_find_repository(&scratch, STR(""), &repo));

    CHECK(git_find_repository(&scratch, repo_dir, &repo));
    static GitState s;
    memset(&s, 0, sizeof(s));
    CHECK(git_read_state(&arena, &scratch, &repo, &s));
    CHECK(arena.used == 0 && scratch.used == 0);
    CHECK(s.found && !s.detached);
    CHECK_STR(str_make(s.head, s.head_len), "main");
    CHECK_STR(str_make(s.head_commit, s.head_commit_len), TEST_OID_A);   // the loose ref, not the packed one
    CHECK_STR(str_make(s.upstream_remote, s.upstream_remote_len), "origin");
    CHECK_STR(str_make(s.upstream_branch, s.upstream_branch_len), "main");
    CHECK(s.github && !s.status_known);
    CHECK_STR(str_make(s.upstream_commit, s.upstream_commit_len), TEST_OID_A);   // origin/main
    // Local branches first, then remote ones, each in name order; remote
    // HEAD, tags, damaged refs and hostile names are not branches.
    const char* expected[] = { "feature/Login", "main", "zz-last", "origin/dev", "origin/main", "origin/old-release" };
    CHECK(s.branch_count == ARRAY_COUNT(expected));
    for (u32 i = 0; i < ARRAY_COUNT(expected) && i < s.branch_count; ++i) {
        CHECK(git_branch_name(&s, i) == str_cstr(expected[i]));
        CHECK(((s.branch_flags[i] & GIT_BRANCH_REMOTE) != 0) == (i >= 3));
        CHECK(((s.branch_flags[i] & GIT_BRANCH_CURRENT) != 0) == (i == 1));
    }
    CHECK(git_find_branch(&s, STR("origin/dev")) == 3);
    CHECK(git_find_branch(&s, STR("nope")) == INVALID_INDEX);
    CHECK(git_branch_name(&s, 99).len == 0);

    // A linked worktree: a .git file names its git dir, whose commondir
    // holds the refs and config.
    CHECK(test_git_write(&scratch, root, "Game/.git/worktrees/wt/HEAD", "ref: refs/heads/feature/Login\n"));
    CHECK(test_git_write(&scratch, root, "Game/.git/worktrees/wt/commondir", "../..\n"));
    CHECK(test_git_write(&scratch, root, "Linked/.git", "gitdir: ../Game/.git/worktrees/wt\n"));
    String linked = path_join_normalize(&root_arena, root, STR("Linked"), PATH_SEP);
    CHECK(git_find_repository(&scratch, linked, &repo));
    CHECK(str_make(repo.work_tree, repo.work_tree_len) == linked);
    CHECK(str_make(repo.common_dir, repo.common_dir_len) == git_dir);
    CHECK(git_read_state(&arena, &scratch, &repo, &s));
    CHECK_STR(str_make(s.head, s.head_len), "feature/Login");
    CHECK_STR(str_make(s.head_commit, s.head_commit_len), TEST_OID_B);
    CHECK(s.upstream_remote_len == 0);   // feature/Login has no upstream
    CHECK_STR(str_make(s.push_remote, s.push_remote_len), "origin");
    CHECK((s.branch_flags[0] & GIT_BRANCH_CURRENT) != 0);

    // A .git file that names nothing is not a repository; HEAD gone is not
    // one either.
    CHECK(test_git_write(&scratch, root, "Broken/.git", "gitdir:\n"));
    String broken = path_join_normalize(&root_arena, root, STR("Broken"), PATH_SEP);
    CHECK(!git_find_repository(&scratch, broken, &repo) || !path_eq(str_make(repo.work_tree, repo.work_tree_len), broken));
    CHECK(test_git_write(&scratch, root, "Headless/.git/config", "[core]\n"));
    String headless = path_join_normalize(&root_arena, root, STR("Headless"), PATH_SEP);
    CHECK(!git_find_repository(&scratch, headless, &repo) ||
          !path_eq(str_make(repo.work_tree, repo.work_tree_len), headless));
    CHECK(scratch.used == 0);

    // More branches than fit: what fits shows and the rest is counted.
    for (u32 i = 0; i < GIT_MAX_BRANCHES + 10; ++i) {
        char rel[128];
        snprintf(rel, sizeof(rel), "Game/.git/refs/heads/many/b%04u", i);
        test_git_write(&scratch, root, rel, TEST_OID_A "\n");
    }
    CHECK(git_find_repository(&scratch, repo_dir, &repo));
    CHECK(git_read_state(&arena, &scratch, &repo, &s));
    CHECK(s.branch_count == GIT_MAX_BRANCHES && s.dropped >= 10);
    CHECK(arena.used == 0 && scratch.used == 0);
    // test_remove_tree lists 64 entries a folder.
    for (u32 i = 0; i < GIT_MAX_BRANCHES + 10; ++i) {
        char rel[128];
        snprintf(rel, sizeof(rel), "Game/.git/refs/heads/many/b%04u", i);
        ArenaMark mark = arena_mark(&scratch);
        platform_delete_file(&scratch, path_join_normalize(&scratch, root, str_cstr(rel), PATH_SEP));
        arena_restore(mark);
    }
    test_remove_tree(&scratch, root);
}

static void test_git_command_lines(void) {
    static GitState s;
    memset(&s, 0, sizeof(s));
    String args[GIT_MAX_ARGUMENTS];
    CHECK(git_op_check(GIT_OP_FETCH, &s, STR("")) != 0);   // no repository
    CHECK(git_op_check(GIT_OP_REFRESH, &s, STR("")) == 0);
    CHECK(git_op_check(GIT_OP_SIGN_IN, &s, STR("")) == 0);  // GitHub sign-in needs no repository
    CHECK(git_op_arguments(GIT_OP_SIGN_IN, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 3);
    CHECK_STR(args[0], "credential-manager");
    CHECK_STR(args[1], "github");
    CHECK_STR(args[2], "login");
    CHECK(git_op_arguments(GIT_OP_SIGN_IN, 1, &s, STR(""), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_op_arguments(GIT_OP_SIGN_OUT, 0, &s, STR("octocat"), args, ARRAY_COUNT(args)) == 4);
    CHECK_STR(args[3], "octocat");
    CHECK(git_op_check(GIT_OP_SIGN_OUT, &s, STR("--all")) != 0);
    CHECK(git_op_arguments(GIT_OP_SIGN_OUT, 0, &s, STR("--all"), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_op_check(GIT_OP_NONE, &s, STR("")) != 0 && git_op_check(GIT_OP_COUNT, &s, STR("")) != 0);

    s.found = 1;
    git_parse_head(STR("ref: refs/heads/topic"), &s);
    // No remotes at all.
    git_parse_config(STR(""), &s);
    CHECK(git_op_check(GIT_OP_FETCH, &s, STR("")) != 0);
    CHECK(git_op_check(GIT_OP_PUSH, &s, STR("")) != 0);
    CHECK(git_op_check(GIT_OP_SYNC, &s, STR("")) != 0);
    CHECK(git_op_check(GIT_OP_PULL, &s, STR("")) != 0);
    // A remote but no upstream: Push and Sync publish the branch, Pull cannot.
    git_parse_config(STR("[remote \"origin\"]\nurl = https://github.com/o/r\n"), &s);
    CHECK(git_op_arguments(GIT_OP_FETCH, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 3);
    CHECK_STR(args[0], "fetch");
    CHECK_STR(args[1], "--all");
    CHECK_STR(args[2], "--prune");
    CHECK(git_op_check(GIT_OP_PULL, &s, STR("")) != 0);
    CHECK(git_op_arguments(GIT_OP_PUSH, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 4);
    CHECK_STR(args[0], "push");
    CHECK_STR(args[1], "--set-upstream");
    CHECK_STR(args[2], "origin");
    CHECK_STR(args[3], "topic");
    CHECK(git_op_arguments(GIT_OP_SYNC, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 4);
    CHECK_STR(args[1], "--set-upstream");
    CHECK(git_op_arguments(GIT_OP_SYNC, 1, &s, STR(""), args, ARRAY_COUNT(args)) == 0);
    // With an upstream: Sync pulls, then pushes.
    git_parse_config(STR("[remote \"origin\"]\nurl = https://github.com/o/r\n"
                         "[branch \"topic\"]\nremote = origin\nmerge = refs/heads/topic\n"),
                     &s);
    CHECK(git_op_arguments(GIT_OP_PULL, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 2);
    CHECK_STR(args[0], "pull");
    CHECK_STR(args[1], "--no-edit");   // a merge never waits for an editor
    CHECK(git_op_arguments(GIT_OP_SYNC, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 2);
    CHECK_STR(args[0], "pull");
    CHECK(git_op_arguments(GIT_OP_SYNC, 1, &s, STR(""), args, ARRAY_COUNT(args)) == 1);
    CHECK_STR(args[0], "push");
    CHECK(git_op_arguments(GIT_OP_SYNC, 2, &s, STR(""), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_op_arguments(GIT_OP_PULL, 0, &s, STR(""), args, 2) == 0);   // too little room

    // Switching: local branches by name, remote ones track (or use the
    // local branch of that name).
    const char* names[] = { "main", "topic", "origin/main", "origin/new-ui" };
    u8 flags[] = { 0, GIT_BRANCH_CURRENT, GIT_BRANCH_REMOTE, GIT_BRANCH_REMOTE };
    s.branch_count = 0;
    s.names_used = 0;
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        u32 len = (u32)strlen(names[i]);
        s.branch_start[i] = s.names_used;
        s.branch_len[i] = (u16)len;
        s.branch_flags[i] = flags[i];
        memcpy(s.names + s.names_used, names[i], len);
        s.names_used += len;
        ++s.branch_count;
    }
    CHECK(git_op_arguments(GIT_OP_SWITCH, 0, &s, STR("main"), args, ARRAY_COUNT(args)) == 2);
    CHECK_STR(args[0], "switch");
    CHECK_STR(args[1], "main");
    CHECK(git_op_arguments(GIT_OP_SWITCH, 0, &s, STR("origin/main"), args, ARRAY_COUNT(args)) == 2);
    CHECK_STR(args[1], "main");
    CHECK(git_op_arguments(GIT_OP_SWITCH, 0, &s, STR("origin/new-ui"), args, ARRAY_COUNT(args)) == 3);
    CHECK_STR(args[1], "--track");
    CHECK_STR(args[2], "origin/new-ui");
    CHECK(git_op_check(GIT_OP_SWITCH, &s, STR("topic")) != 0);   // already checked out
    CHECK(git_op_check(GIT_OP_SWITCH, &s, STR("gone")) != 0);    // not a branch (any more)
    CHECK(git_op_check(GIT_OP_SWITCH, &s, STR("-f")) != 0);
    CHECK(git_op_arguments(GIT_OP_SWITCH, 0, &s, STR("gone"), args, ARRAY_COUNT(args)) == 0);
    // A detached HEAD has nothing to pull or push.
    git_parse_head(STR(TEST_OID_A), &s);
    CHECK(git_op_check(GIT_OP_PULL, &s, STR("")) != 0);
    CHECK(git_op_check(GIT_OP_PUSH, &s, STR("")) != 0);
    CHECK(git_op_check(GIT_OP_SWITCH, &s, STR("topic")) == 0);

    CHECK(git_status_arguments(args, ARRAY_COUNT(args)) == 5);
    CHECK_STR(args[0], "--no-optional-locks");
    CHECK_STR(args[1], "status");
    CHECK(git_accounts_arguments(args, ARRAY_COUNT(args)) == 3);
    CHECK_STR(args[2], "list");
    for (u32 op = GIT_OP_REFRESH; op < GIT_OP_COUNT; ++op) CHECK(git_op_progress(op)[0] != 0);
    CHECK(git_op_check(GIT_OP_STATUS, &s, STR("")) == 0);
}

// Clone Repository: what the user types becomes the URL Git is given (or is
// refused with a reason), the folder it goes into by default is the
// repository's name, and the command line never lets the URL be an option.
static void test_git_clone_lines(void) {
    char url[GIT_URL_CAPACITY];
    // URLs Git knows are kept as typed (trimmed).
    CHECK(git_clone_url(STR("  https://github.com/octo/Game.git "), url, sizeof(url)) == 32);
    CHECK_STR(str_cstr(url), "https://github.com/octo/Game.git");
    CHECK(git_clone_url(STR("HTTPS://github.com/octo/Game"), url, sizeof(url)) != 0);
    CHECK(git_clone_url(STR("http://example.com/r.git"), url, sizeof(url)) != 0);
    CHECK(git_clone_url(STR("ssh://git@github.com/octo/Game.git"), url, sizeof(url)) != 0);
    CHECK(git_clone_url(STR("git://example.com/r"), url, sizeof(url)) != 0);
    CHECK(git_clone_url(STR("file:///C:/src/Game"), url, sizeof(url)) != 0);
    CHECK(git_clone_url(STR("git@github.com:octo/Game.git"), url, sizeof(url)) != 0);
    CHECK_STR(str_cstr(url), "git@github.com:octo/Game.git");
    // GitHub's short forms.
    CHECK(git_clone_url(STR("octo/Game"), url, sizeof(url)) != 0);
    CHECK_STR(str_cstr(url), "https://github.com/octo/Game");
    CHECK(git_clone_url(STR("github.com/octo/Game.git"), url, sizeof(url)) != 0);
    CHECK_STR(str_cstr(url), "https://github.com/octo/Game.git");
    CHECK(git_clone_url(STR("my-org/my_repo.js"), url, sizeof(url)) != 0);
    // Refused: options, spaces, quotes, control characters, other transports,
    // local paths, half a URL, and what does not fit.
    CHECK(git_clone_url(STR(""), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("   "), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("--upload-pack=calc"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("-u/x"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("https://github.com/octo/My Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("https://github.com/octo/\"Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("https://github.com/octo/\x01Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("ext::sh -c calc"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("ext::sh"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("C:\\src\\Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("C:/src/Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("https://"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("Game"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("a/b/c"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("octo/.."), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("@host:path"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("user@host:"), url, sizeof(url)) == 0);
    CHECK(git_clone_url(STR("octo/Game"), url, 10) == 0);                 // https://github.com/ does not fit
    CHECK(git_clone_url(STR("https://a/b"), url, 11) == 0);               // no room for the terminator
    CHECK(git_clone_url(STR("https://a/b"), url, 12) == 11);

    // The default folder: the last part of the path, without .git.
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/Game.git")), "Game");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/Game/")), "Game");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/Game.GIT/")), "Game");
    CHECK_STR(git_clone_folder_name(STR("git@github.com:octo/engine.git")), "engine");
    CHECK_STR(git_clone_folder_name(STR("git@example.com:engine.git")), "engine");
    CHECK_STR(git_clone_folder_name(STR("octo/UnrealEngine")), "UnrealEngine");
    CHECK_STR(git_clone_folder_name(STR("")), "");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/")), "github.com");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/..")), "");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/.git")), "octo");   // as Git names it
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/a*b")), "");
    CHECK_STR(git_clone_folder_name(STR("https://github.com/octo/name.")), "");

    // What the dialog says is wrong.
#ifdef _WIN32
    String target = STR("C:\\src\\Game");
#else
    String target = STR("/src/Game");
#endif
    CHECK(git_clone_check(STR("octo/Game"), target) == 0);
    CHECK(git_clone_check(STR(""), target) != 0);
    CHECK(git_clone_check(STR("not a url"), target) != 0);
    CHECK(git_clone_check(STR("octo/Game"), STR("")) != 0);
    CHECK(git_clone_check(STR("octo/Game"), STR("relative\\Game")) != 0);
    char long_path[GIT_PATH_CAPACITY + 8];
    memset(long_path, 'a', sizeof(long_path));
    memcpy(long_path, target.data, target.len);
    CHECK(git_clone_check(STR("octo/Game"), str_make(long_path, sizeof(long_path))) != 0);

    // The command line: the URL and the folder come after "--".
    String args[GIT_MAX_ARGUMENTS];
    u32 n = git_clone_arguments(STR("https://github.com/octo/Game"), target, args, ARRAY_COUNT(args));
    CHECK(n == 6);
    CHECK_STR(args[0], "clone");
    CHECK_STR(args[1], "--progress");
    CHECK_STR(args[2], "--recurse-submodules");
    CHECK_STR(args[3], "--");
    CHECK_STR(args[4], "https://github.com/octo/Game");
    CHECK(args[5] == target);
    CHECK(git_clone_arguments(STR("--help"), target, args, ARRAY_COUNT(args)) == 0);
    CHECK(git_clone_arguments(STR("octo/Game"), STR(""), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_clone_arguments(STR("https://github.com/octo/Game"), target, args, 2) == 0);   // too little room

    // As an op: it needs no repository, only a URL, and git_op_arguments
    // leaves it to git_clone_arguments.
    static GitState s;
    memset(&s, 0, sizeof(s));
    CHECK(git_op_check(GIT_OP_CLONE, &s, STR("octo/Game")) == 0);
    CHECK(git_op_check(GIT_OP_CLONE, &s, STR("-x")) != 0);
    CHECK(git_op_arguments(GIT_OP_CLONE, 0, &s, STR("octo/Game"), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_op_progress(GIT_OP_CLONE)[0] != 0);
}

static void test_git_diff(void) {
    // Colors: added lines green (COMMENT), removed red (STRING), hunk
    // headers PREPROCESSOR, file headers KEYWORD; "---"/"+++" inside a hunk
    // are lines too.
    const wchar_t* text = L"diff --git a/x b/x\n--- a/x\n+++ b/x\n@@ -1 +1 @@\n-old\n+new\n same\n---- gone\n";
    u32 length = (u32)wcslen(text);
    u8 kinds[128];
    syntax_classify(text, length, SYNTAX_LANG_DIFF, kinds);
    CHECK(kinds[0] == SYNTAX_KEYWORD);
    CHECK(kinds[20] == SYNTAX_KEYWORD && kinds[28] == SYNTAX_KEYWORD);   // --- and +++ headers
    CHECK(kinds[36] == SYNTAX_PREPROCESSOR);
    u32 old_at = (u32)(wcsstr(text, L"-old") - text);
    u32 new_at = (u32)(wcsstr(text, L"+new") - text);
    u32 same_at = (u32)(wcsstr(text, L" same") - text);
    u32 gone_at = (u32)(wcsstr(text, L"---- gone") - text);
    CHECK(kinds[old_at] == SYNTAX_STRING && kinds[old_at + 3] == SYNTAX_STRING);
    CHECK(kinds[new_at] == SYNTAX_COMMENT && kinds[new_at + 3] == SYNTAX_COMMENT);
    CHECK(kinds[same_at + 1] == SYNTAX_TEXT);
    CHECK(kinds[gone_at] == SYNTAX_STRING);
    CHECK(syntax_language_from_path(STR("C:\\x\\fix.patch")) == SYNTAX_LANG_DIFF);
    CHECK(syntax_language_from_path(STR("a.DIFF")) == SYNTAX_LANG_DIFF);

    static GitDiffList d;
    memset(&d, 0, sizeof(d));
    String diff = STR("warning: before any file\n"
                      "diff --git a/src/main.cpp b/src/main.cpp\n"
                      "index 1111111..2222222 100644\n"
                      "--- a/src/main.cpp\n"
                      "+++ b/src/main.cpp\n"
                      "@@ -1,3 +1,3 @@\n"
                      " int main() {\n"
                      "-    return 0;\n"
                      "+    return 1;\n"
                      "+    // more\n"
                      "--- not a header inside a hunk\n"
                      "diff --git a/new file.txt b/new file.txt\r\n"
                      "new file mode 100644\r\n"
                      "--- /dev/null\r\n"
                      "+++ b/new file.txt\r\n"
                      "@@ -0,0 +1 @@\r\n"
                      "+hello\r\n"
                      "diff --git a/old.h b/old.h\n"
                      "deleted file mode 100644\n"
                      "--- a/old.h\n"
                      "+++ /dev/null\n"
                      "@@ -1,2 +0,0 @@\n"
                      "-a\n"
                      "-b\n"
                      "diff --git a/a b/x b/a b/x\n"
                      "similarity index 90%\n"
                      "rename from a b/x\n"
                      "rename to a b/x\n"
                      "diff --git a/logo.png b/logo.png\n"
                      "Binary files a/logo.png and b/logo.png differ\n");
    git_diff_parse(diff, 0, &d);
    CHECK(d.file_count == 5 && d.dropped == 0 && !d.truncated);
    CHECK_STR(git_diff_path(&d, 0), "src/main.cpp");
    CHECK(d.adds[0] == 2 && d.dels[0] == 2 && d.flags[0] == 0);   // "--- not a header" is a removed line
    CHECK(str_starts_with(str_make(diff.data + d.text_start[0], d.text_len[0]), STR("diff --git a/src/main.cpp")));
    CHECK(str_make(diff.data + d.text_start[0], d.text_len[0]).data[d.text_len[0] - 1] == '\n');
    CHECK_STR(git_diff_path(&d, 1), "new file.txt");
    CHECK(d.flags[1] == GIT_DIFF_ADDED && d.adds[1] == 1);
    CHECK_STR(git_diff_path(&d, 2), "old.h");
    CHECK(d.flags[2] == GIT_DIFF_DELETED && d.dels[2] == 2);
    CHECK_STR(git_diff_path(&d, 3), "a b/x");   // " b/" in the path: "rename to" is exact
    CHECK(d.flags[3] == GIT_DIFF_RENAMED);
    CHECK_STR(git_diff_path(&d, 4), "logo.png");
    CHECK(d.flags[4] == GIT_DIFF_BINARY);
    CHECK(d.total_adds == 3 && d.total_dels == 4);
    CHECK(git_diff_path(&d, 5).len == 0);
    // The text cut short marks its last file.
    git_diff_parse(str_prefix(diff, d.text_start[1] + 30), 1, &d);
    CHECK(d.file_count == 2 && d.truncated && (d.flags[1] & GIT_DIFF_CUT) && !(d.flags[0] & GIT_DIFF_CUT));
    // Garbage gives no files and no crash.
    const char* garbage[] = { "", "diff --git", "diff --git \n", "@@\n+x\n", "\n\n\n", "diff --git a/\"\n" };
    for (u32 i = 0; i < ARRAY_COUNT(garbage); ++i) {
        git_diff_parse(str_cstr(garbage[i]), 0, &d);
        CHECK(d.file_count <= 1 && d.total_adds == 0);
    }
    // More files than fit: what fits is listed and the rest counted.
    static char many[(GIT_DIFF_MAX_FILES + 10) * 40];
    u32 used = 0;
    for (u32 i = 0; i < GIT_DIFF_MAX_FILES + 10; ++i) {
        used += (u32)snprintf(many + used, sizeof(many) - used, "diff --git a/f%u b/f%u\n@@ @@\n+x\n", i, i);
    }
    git_diff_parse(str_make(many, used), 0, &d);
    CHECK(d.file_count == GIT_DIFF_MAX_FILES && d.dropped == 10 && d.total_adds == GIT_DIFF_MAX_FILES);

    // The remote branch compared with: the upstream, else the branch's name
    // on the push remote; never a local branch.
    static GitState s;
    memset(&s, 0, sizeof(s));
    s.found = 1;
    const char* names[] = { "main", "topic", "origin/main", "origin/topic" };
    u8 flags[] = { GIT_BRANCH_CURRENT, 0, GIT_BRANCH_REMOTE, GIT_BRANCH_REMOTE };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        u32 len = (u32)strlen(names[i]);
        s.branch_start[i] = s.names_used;
        s.branch_len[i] = (u16)len;
        s.branch_flags[i] = flags[i];
        memcpy(s.names + s.names_used, names[i], len);
        s.names_used += len;
        ++s.branch_count;
    }
    git_parse_head(STR("ref: refs/heads/main"), &s);
    git_parse_config(STR("[remote \"origin\"]\nurl = x\n[branch \"main\"]\nremote = origin\nmerge = refs/heads/topic\n"), &s);
    CHECK(git_diff_base(&s) == 3);   // origin/topic, the upstream
    git_parse_config(STR("[remote \"origin\"]\nurl = x\n"), &s);
    CHECK(git_diff_base(&s) == 2);   // origin/main, by name
    git_parse_head(STR("ref: refs/heads/unpublished"), &s);
    CHECK(git_diff_base(&s) == INVALID_INDEX);
    CHECK(git_op_check(GIT_OP_DIFF, &s, STR("")) != 0);
    git_parse_head(STR("ref: refs/heads/topic"), &s);
    String args[GIT_MAX_ARGUMENTS];
    u32 n = git_op_arguments(GIT_OP_DIFF, 0, &s, STR(""), args, ARRAY_COUNT(args));
    CHECK(n == 11);
    CHECK_STR(args[4], "diff");
    CHECK(str_find(args[1], STR("quotepath"), 0) != INVALID_INDEX);
    CHECK_STR(args[6], "--no-ext-diff");   // no program a repository names runs
    CHECK_STR(args[7], "--no-textconv");
    CHECK_STR(args[9], "origin/topic");
    CHECK_STR(args[10], "--");
    CHECK(git_op_arguments(GIT_OP_DIFF, 1, &s, STR(""), args, ARRAY_COUNT(args)) == 0);
    s.found = 0;
    CHECK(git_diff_base(&s) == INVALID_INDEX);
}

struct TestGitVisit {
    u32  count;
    char first[32];
};

static void test_git_visit(void* user, String path) {
    TestGitVisit* v = (TestGitVisit*)user;
    if (!v->count++) snprintf(v->first, sizeof(v->first), "%.*s", (int)path.len, path.data);
}

// Git Changes: the list is made from git status and git diff HEAD; what Git
// is asked to do with a file names it as a literal path after "--".
static void test_git_changes(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "git changes");
    static GitDiffList d;
    memset(&d, 0, sizeof(d));
    // Status: a staged and changed file, a deletion in the working tree, a
    // staged rename, an untracked file, a conflict, garbage, and an entry
    // cut short at the end.
    static const char status_bytes[] = "MM src/main.cpp\0"
                                       " D old.h\0"
                                       "R  docs/new name.md\0docs/old.md\0"
                                       "?? notes.txt\0"
                                       "UU merge.cpp\0"
                                       "x\0"
                                       "A  half";
    String status = str_make(status_bytes, sizeof(status_bytes) - 1);
    char diff_text[4096];
    u32 used = (u32)snprintf(diff_text, sizeof(diff_text), "%s",
                             "diff --git a/docs/old.md b/docs/new name.md\n"
                             "similarity index 100%\n"
                             "rename from docs/old.md\n"
                             "rename to docs/new name.md\n"
                             "diff --git a/old.h b/old.h\n"
                             "deleted file mode 100644\n"
                             "--- a/old.h\n"
                             "+++ /dev/null\n"
                             "@@ -1 +0,0 @@\n"
                             "-x\n"
                             "diff --git a/src/main.cpp b/src/main.cpp\n"
                             "--- a/src/main.cpp\n"
                             "+++ b/src/main.cpp\n"
                             "@@ -1 +1,2 @@\n"
                             " a\n"
                             "+b\n");
    // The untracked file's text joins the diff as all added.
    u32 n = git_untracked_diff(STR("notes.txt"), STR("one\ntwo"), 1, diff_text + used, sizeof(diff_text) - used);
    CHECK(n > 0);
    String untracked_text = str_make(diff_text + used, n);
    CHECK(str_find(untracked_text, STR("new file mode"), 0) != INVALID_INDEX);
    CHECK(str_find(untracked_text, STR("@@ -0,0 +1,2 @@\n+one\n+two\n\\ No newline at end of file\n"), 0) != INVALID_INDEX);
    used += n;
    git_changes_make(&arena, status, 0, str_make(diff_text, used), 0, &d);
    CHECK(arena.used == 0);   // the table is given back
    CHECK(d.file_count == 5 && d.dropped == 0 && !d.truncated);
    CHECK_STR(git_diff_path(&d, 0), "docs/new name.md");
    CHECK(d.flags[0] == (GIT_DIFF_RENAMED | GIT_DIFF_STAGED));
    CHECK_STR(git_diff_orig_path(&d, 0), "docs/old.md");
    CHECK_STR(git_diff_path(&d, 1), "old.h");
    CHECK(d.flags[1] == (GIT_DIFF_DELETED | GIT_DIFF_UNSTAGED) && d.dels[1] == 1);
    CHECK_STR(git_diff_path(&d, 2), "src/main.cpp");
    CHECK(d.flags[2] == (GIT_DIFF_STAGED | GIT_DIFF_UNSTAGED) && d.adds[2] == 1);
    CHECK(git_diff_orig_path(&d, 2).len == 0);
    CHECK_STR(git_diff_path(&d, 3), "notes.txt");
    CHECK(d.flags[3] == (GIT_DIFF_UNTRACKED | GIT_DIFF_UNSTAGED | GIT_DIFF_ADDED) && d.adds[3] == 2);
    // In the status, not in the diff: listed after, with no text.
    CHECK_STR(git_diff_path(&d, 4), "merge.cpp");
    CHECK((d.flags[4] & GIT_DIFF_CONFLICT) && d.text_len[4] == 0);
    CHECK(git_diff_path(&d, 5).len == 0);   // garbage and the entry cut short are not listed
    CHECK(git_changes_any_staged(&d));
    // Arguments for a file: its path, and a rename's old path.
    char arg[GIT_ARG_CAPACITY];
    CHECK(git_change_arg(&d, 0, arg, sizeof(arg)) > 0);
    CHECK_STR(str_cstr(arg), "T docs/new name.md\nT docs/old.md");
    CHECK(git_change_arg(&d, 3, arg, sizeof(arg)) > 0);
    CHECK_STR(str_cstr(arg), "U notes.txt");
    CHECK(git_change_arg(&d, 99, arg, sizeof(arg)) == 0);
    CHECK(git_change_arg(&d, 0, arg, 10) == 0);   // does not fit
    // The untracked files, in order.
    TestGitVisit visit;
    memset(&visit, 0, sizeof(visit));
    git_status_untracked(status, test_git_visit, &visit);
    CHECK(visit.count == 1 && strcmp(visit.first, "notes.txt") == 0);
    // Binary, empty and too large untracked files.
    char small[256];
    n = git_untracked_diff(STR("logo.png"), STR(""), 0, small, sizeof(small));
    CHECK(str_find(str_make(small, n), STR("Binary files /dev/null and b/logo.png differ"), 0) != INVALID_INDEX);
    n = git_untracked_diff(STR("empty.txt"), STR(""), 1, small, sizeof(small));
    CHECK(n > 0 && str_find(str_make(small, n), STR("@@"), 0) == INVALID_INDEX);
    CHECK(git_untracked_diff(STR("a.txt"), STR("line\n"), 1, small, 20) == 0);
    CHECK(git_untracked_diff(STR(""), STR("x"), 1, small, sizeof(small)) == 0);
    // A path with a space ends its "+++" line with a tab, which is not part of it.
    git_changes_make(&arena, STR(""), 0, STR("diff --git a/a b.txt b/a b.txt\n--- a/a b.txt\t\n+++ b/a b.txt\t\n@@ -1 +1 @@\n-a\n+b\n"), 0,
                     &d);
    CHECK(d.file_count == 1);
    CHECK_STR(git_diff_path(&d, 0), "a b.txt");
    // Garbage and cut status output never read outside it.
    const char* garbage[] = { "", "\0\0\0", "R  a", "R  a\0", "?? ", "MM\0", "?? x\0R  y\0" };
    for (u32 i = 0; i < ARRAY_COUNT(garbage); ++i) {
        git_changes_make(&arena, str_cstr(garbage[i]), 1, STR(""), 0, &d);
        CHECK(d.file_count <= 1 && d.truncated);
    }

    // The command lines.
    static GitState s;
    memset(&s, 0, sizeof(s));
    String args[GIT_MAX_ARGUMENTS];
    CHECK(git_op_check(GIT_OP_CHANGES, &s, STR("")) != 0);   // no repository
    s.found = 1;
    git_parse_head(STR("ref: refs/heads/main"), &s);
    CHECK(git_op_check(GIT_OP_CHANGES, &s, STR("")) == 0);
    n = git_op_arguments(GIT_OP_CHANGES, 0, &s, STR(""), args, ARRAY_COUNT(args));
    CHECK(n == 7);
    CHECK_STR(args[3], "status");
    CHECK_STR(args[5], "-z");
    CHECK_STR(args[6], "--untracked-files=all");
    CHECK(git_op_arguments(GIT_OP_CHANGES, 1, &s, STR(""), args, ARRAY_COUNT(args)) == 0);   // no commit yet: no diff
    memcpy(s.head_commit, TEST_OID_A, 40);
    s.head_commit_len = 40;
    n = git_op_arguments(GIT_OP_CHANGES, 1, &s, STR(""), args, ARRAY_COUNT(args));
    CHECK(n == 11);
    CHECK_STR(args[4], "diff");
    CHECK_STR(args[6], "--no-ext-diff");
    CHECK_STR(args[9], "HEAD");
    CHECK_STR(args[10], "--");
    CHECK(git_op_arguments(GIT_OP_CHANGES, 2, &s, STR(""), args, ARRAY_COUNT(args)) == 0);
    // Stage: one file (both paths of a rename) or every file.
    n = git_op_arguments(GIT_OP_STAGE, 0, &s, STR("T -rf\nT :(glob)*"), args, ARRAY_COUNT(args));
    CHECK(n == 6);
    CHECK_STR(args[0], "--literal-pathspecs");
    CHECK_STR(args[1], "add");
    CHECK_STR(args[3], "--");
    CHECK_STR(args[4], "-rf");
    CHECK_STR(args[5], ":(glob)*");
    CHECK(git_op_arguments(GIT_OP_STAGE, 1, &s, STR("T a"), args, ARRAY_COUNT(args)) == 0);
    CHECK(git_op_arguments(GIT_OP_STAGE, 0, &s, STR(""), args, ARRAY_COUNT(args)) == 4);
    n = git_op_arguments(GIT_OP_UNSTAGE, 0, &s, STR("T a.cpp"), args, ARRAY_COUNT(args));
    CHECK(n == 5);
    CHECK_STR(args[1], "reset");
    CHECK_STR(args[4], "a.cpp");
    // What is not a file's argument is refused.
    const char* bad[] = { "a.cpp", "X a.cpp", "T ", "T a\n\nT b", "T a\rb", "T a\nT b\nT c\nT d\nT e" };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        CHECK(git_op_check(GIT_OP_STAGE, &s, str_cstr(bad[i])) != 0);
        CHECK(git_op_arguments(GIT_OP_UNDO, 0, &s, str_cstr(bad[i]), args, ARRAY_COUNT(args)) == 0);
    }
    // Undo: tracked files back to HEAD, then untracked ones deleted.
    CHECK(git_op_check(GIT_OP_UNDO, &s, STR("")) != 0);   // needs a file
    n = git_op_arguments(GIT_OP_UNDO, 0, &s, STR("T a.cpp\nU b.txt"), args, ARRAY_COUNT(args));
    CHECK(n == 7);
    CHECK_STR(args[1], "restore");
    CHECK_STR(args[2], "--source=HEAD");
    CHECK_STR(args[5], "--");
    CHECK_STR(args[6], "a.cpp");
    n = git_op_arguments(GIT_OP_UNDO, 1, &s, STR("T a.cpp\nU b.txt"), args, ARRAY_COUNT(args));
    CHECK(n == 6);
    CHECK_STR(args[1], "clean");
    CHECK_STR(args[4], "--");
    CHECK_STR(args[5], "b.txt");
    CHECK(git_op_arguments(GIT_OP_UNDO, 2, &s, STR("T a.cpp\nU b.txt"), args, ARRAY_COUNT(args)) == 0);
    n = git_op_arguments(GIT_OP_UNDO, 0, &s, STR("U b.txt"), args, ARRAY_COUNT(args));
    CHECK(n == 6 && args[1] == STR("clean"));
    CHECK(git_op_arguments(GIT_OP_UNDO, 1, &s, STR("U b.txt"), args, ARRAY_COUNT(args)) == 0);
    // Commits need a message; Commit All stages every change first.
    CHECK(git_op_check(GIT_OP_COMMIT, &s, STR("  ")) != 0);
    static char long_message[GIT_COMMIT_MESSAGE_CAPACITY + 1];
    memset(long_message, 'a', sizeof(long_message) - 1);
    CHECK(git_op_check(GIT_OP_COMMIT, &s, str_cstr(long_message)) != 0);
    n = git_op_arguments(GIT_OP_COMMIT, 0, &s, STR("-Fix \"quotes\""), args, ARRAY_COUNT(args));
    CHECK(n == 3);
    CHECK_STR(args[0], "commit");
    CHECK_STR(args[1], "-m");
    CHECK_STR(args[2], "-Fix \"quotes\"");
    CHECK(git_op_arguments(GIT_OP_COMMIT, 1, &s, STR("x"), args, ARRAY_COUNT(args)) == 0);
    n = git_op_arguments(GIT_OP_COMMIT_ALL, 0, &s, STR("x"), args, ARRAY_COUNT(args));
    CHECK(n == 2 && args[0] == STR("add") && args[1] == STR("--all"));
    n = git_op_arguments(GIT_OP_COMMIT_ALL, 1, &s, STR("x"), args, ARRAY_COUNT(args));
    CHECK(n == 3 && args[0] == STR("commit"));
    CHECK(git_op_arguments(GIT_OP_COMMIT_ALL, 2, &s, STR("x"), args, ARRAY_COUNT(args)) == 0);
    // A branch with no commit cannot go back to one.
    s.head_commit_len = 0;
    CHECK(git_op_check(GIT_OP_UNDO, &s, STR("T a.cpp")) != 0);
    CHECK(git_op_check(GIT_OP_UNDO, &s, STR("U a.cpp")) == 0);
    for (u32 op = GIT_OP_CHANGES; op < GIT_OP_COUNT; ++op) CHECK(git_op_progress(op)[0] != 0);
}

static volatile u32 g_git_notified = 0;

static void test_git_notify(void* user) {
    (void)user;
    atomic_add_u32(&g_git_notified, 1);
}

static b32 test_git_wait(GitWorker* w) {
    for (u32 i = 0; i < 6000; ++i) {
        if (!git_worker_busy(w)) return 1;
        platform_sleep_ms(10);
    }
    return 0;
}

// Runs a git command line in `dir` for the test's setup. Returns 0 when Git
// cannot be started or fails.
static b32 test_git_run(Arena* scratch, String dir, const char* const* args, u32 count) {
    char line[1024];
    u32 length = 0;
    memcpy(line, "git", 4);
    length = 3;
    for (u32 i = 0; i < count; ++i) {
        if (!platform_append_argument(line, &length, sizeof(line), str_cstr(args[i]))) return 0;
    }
    PlatformProcess p;
    memset(&p, 0, sizeof(p));
    if (!platform_process_start(&p, scratch, str_make(line, length), dir, PLATFORM_PROCESS_CAPTURE)) return 0;
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        platform_process_read(&p, buffer, sizeof(buffer), 100, &finished);
        if (finished) break;
    }
    s32 code = 1;
    platform_process_wait(&p, 0xFFFFFFFFu, &code);
    platform_process_close(&p);
    return code == 0;
}

struct TestGitRead {
    char text[64];
    u32  length;
    b32  ok;
    b32  called;
};

struct TestGitText {
    char text[256];
    u32  length;
};

static void test_git_take_text(void* user, String text) {
    TestGitText* t = (TestGitText*)user;
    t->length = MIN(text.len, (u32)sizeof(t->text));
    memcpy(t->text, text.data, t->length);
}

static void test_git_take_read(void* user, String text, b32 ok) {
    TestGitRead* r = (TestGitRead*)user;
    r->called = 1;
    r->ok = ok;
    r->length = MIN(text.len, (u32)sizeof(r->text));
    memcpy(r->text, text.data, r->length);
}

static void test_git_worker(void) {
    static u8 block[GIT_WORKER_MEMORY + KB(64)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "git worker");
    static u8 scratch_block[KB(256)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    static GitWorker w;
    CHECK(git_worker_init(&w, &arena, STR(""), STR(""), test_git_notify, 0));
    static GitState state;
    static GitReport report;
    u32 version = 0;

    // Without a folder there is no repository, and the UI hears so.
    CHECK(git_worker_post(&w, GIT_OP_REFRESH, STR(""), STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && !state.found);
    CHECK(!git_worker_take(&w, &version, &state, &report));   // nothing new
    CHECK(!git_worker_post(&w, GIT_OP_NONE, STR(""), STR("")));

    char name[128];
    snprintf(name, sizeof(name), "jooballin_git_worker_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(name));
    static u8 root_block[KB(16)];
    Arena root_arena;
    arena_init(&root_arena, root_block, sizeof(root_block), "root");
    String root = platform_absolute_path(&root_arena, &scratch, str_cstr(name));

    const char* init[] = { "-c", "init.defaultBranch=main", "init", "-q" };
    if (!test_git_run(&scratch, root, init, ARRAY_COUNT(init))) {
        printf("git is not installed: the Git worker test only checks what needs no Git\n");
        git_worker_shutdown(&w);
        test_remove_tree(&scratch, root);
        return;
    }
    const char* commit[] = { "-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false",
                             "commit", "-q", "--allow-empty", "-m", "first" };
    const char* branch[] = { "branch", "feature/login" };
    CHECK(test_git_write(&scratch, root, "Game.sln", "\n"));
    CHECK(test_git_run(&scratch, root, commit, ARRAY_COUNT(commit)));
    CHECK(test_git_run(&scratch, root, branch, ARRAY_COUNT(branch)));
    CHECK(test_git_write(&scratch, root, "Source/a.cpp", "int a;\n"));

    String folder = path_join_normalize(&root_arena, root, STR("Source"), PATH_SEP);
    u32 before = atomic_load_u32(&g_git_notified);
    CHECK(git_worker_post(&w, GIT_OP_REFRESH, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(atomic_load_u32(&g_git_notified) > before);
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(state.found && !state.status_known);   // a refresh runs no Git
    CHECK(str_make(state.repo.work_tree, state.repo.work_tree_len) == root);
    CHECK_STR(str_make(state.head, state.head_len), "main");
    CHECK(state.branch_count == 2 && state.head_commit_len == 40);
    CHECK(git_find_branch(&state, STR("feature/login")) != INVALID_INDEX);
    CHECK(report.code == GIT_RESULT_OK);
    u32 tree_changes = report.tree_changes;
    // Refresh (the menu's) runs git status; refreshes that follow keep what
    // it said while nothing moved.
    CHECK(git_worker_post(&w, GIT_OP_STATUS, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && state.status_known);
    CHECK(state.ahead == 0 && state.behind == 0);
    CHECK(git_worker_post(&w, GIT_OP_REFRESH, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && state.status_known);

    // Switching branches runs git switch, shows it in the output, and says
    // the working tree changed.
    CHECK(git_worker_post(&w, GIT_OP_SWITCH, folder, STR("feature/login")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_SWITCH && report.code == GIT_RESULT_OK);
    CHECK_STR(str_make(state.head, state.head_len), "feature/login");
    CHECK(state.status_known);   // commands run git status after them
    CHECK(report.tree_changes == tree_changes + 1);
    char output[GIT_OUTPUT_CAPACITY];
    u32 dropped = 0;
    u32 got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(dropped == 0 && str_find(str_make(output, got), STR("> git switch feature/login"), 0) != INVALID_INDEX);
    CHECK(git_worker_take_output(&w, output, sizeof(output), &dropped) == 0);

    // What cannot run is refused with a reason, without running Git.
    CHECK(git_worker_post(&w, GIT_OP_PULL, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_REFUSED && report.message[0]);
    CHECK(git_worker_post(&w, GIT_OP_SYNC, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_REFUSED);
    CHECK(git_worker_post(&w, GIT_OP_SWITCH, folder, STR("does-not-exist")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_REFUSED);
    CHECK(report.tree_changes == tree_changes + 1);
    CHECK_STR(str_make(state.head, state.head_len), "feature/login");

    // Another program moving HEAD is noticed by the next refresh.
    const char* back[] = { "switch", "-q", "main" };
    CHECK(test_git_run(&scratch, root, back, ARRAY_COUNT(back)));
    CHECK(git_worker_post(&w, GIT_OP_REFRESH, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK_STR(str_make(state.head, state.head_len), "main");
    CHECK(report.tree_changes == tree_changes + 2);

    // Files are read for the UI on the worker's thread.
    String file = path_join_normalize(&root_arena, root, STR("Source/a.cpp"), PATH_SEP);
    u32 request = git_worker_post_read(&w, file);
    CHECK(request != 0);
    TestGitRead read;
    memset(&read, 0, sizeof(read));
    for (u32 i = 0; i < 3000 && !git_worker_take_read(&w, request, test_git_take_read, &read); ++i) platform_sleep_ms(10);
    CHECK(read.called && read.ok);
    CHECK_STR(str_make(read.text, read.length), "int a;\n");
    CHECK(!git_worker_take_read(&w, request, test_git_take_read, &read));   // once
    request = git_worker_post_read(&w, path_join_normalize(&root_arena, root, STR("missing.cpp"), PATH_SEP));
    memset(&read, 0, sizeof(read));
    for (u32 i = 0; i < 3000 && !git_worker_take_read(&w, request, test_git_take_read, &read); ++i) platform_sleep_ms(10);
    CHECK(read.called && !read.ok);

    // Compare with Remote: nothing to compare with until the branch has a
    // remote branch; then the working tree's changes against it.
    CHECK(git_worker_post(&w, GIT_OP_DIFF, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_REFUSED);
    const char* add[] = { "add", "Game.sln", "Source/a.cpp" };
    const char* commit_files[] = { "-c", "user.name=Test", "-c", "user.email=test@example.com", "-c",
                                   "commit.gpgsign=false", "commit", "-q", "-m", "files" };
    const char* remote_ref[] = { "update-ref", "refs/remotes/origin/main", "HEAD" };
    const char* upstream_remote[] = { "config", "branch.main.remote", "origin" };
    const char* upstream_merge[] = { "config", "branch.main.merge", "refs/heads/main" };
    CHECK(test_git_run(&scratch, root, add, ARRAY_COUNT(add)));
    CHECK(test_git_run(&scratch, root, commit_files, ARRAY_COUNT(commit_files)));
    CHECK(test_git_run(&scratch, root, remote_ref, ARRAY_COUNT(remote_ref)));
    CHECK(test_git_run(&scratch, root, upstream_remote, ARRAY_COUNT(upstream_remote)));
    CHECK(test_git_run(&scratch, root, upstream_merge, ARRAY_COUNT(upstream_merge)));
    CHECK(test_git_write(&scratch, root, "Source/a.cpp", "int a;\nint b;\n"));
    {
        ArenaMark mark = arena_mark(&scratch);
        platform_delete_file(&scratch, path_join_normalize(&scratch, root, STR("Game.sln"), PATH_SEP));
        arena_restore(mark);
    }
    static GitDiffList diff;
    u32 diff_version = 0;
    CHECK(!git_worker_take_diff(&w, GIT_DIFF_REMOTE, &diff_version, &diff));   // none yet
    CHECK(git_worker_post(&w, GIT_OP_DIFF, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.op == GIT_OP_DIFF && report.code == GIT_RESULT_OK);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_REMOTE, &diff_version, &diff) && diff_version != 0);
    CHECK(!git_worker_take_diff(&w, GIT_DIFF_REMOTE, &diff_version, &diff));   // once
    CHECK_STR(str_make(diff.base, diff.base_len), "origin/main");
    CHECK(diff.file_count == 2 && !diff.truncated && diff.dropped == 0);
    CHECK_STR(git_diff_path(&diff, 0), "Game.sln");
    CHECK(diff.flags[0] & GIT_DIFF_DELETED);
    CHECK_STR(git_diff_path(&diff, 1), "Source/a.cpp");
    CHECK(diff.adds[1] == 1 && diff.dels[1] == 0 && diff.flags[1] == 0);
    TestGitText text;
    memset(&text, 0, sizeof(text));
    CHECK(git_worker_diff_text(&w, GIT_DIFF_REMOTE, diff_version, 1, test_git_take_text, &text));
    CHECK(str_find(str_make(text.text, text.length), STR("+int b;"), 0) != INVALID_INDEX);
    CHECK(!git_worker_diff_text(&w, GIT_DIFF_REMOTE, diff_version, 2, test_git_take_text, &text));   // no such file
    CHECK(!git_worker_diff_text(&w, GIT_DIFF_REMOTE, diff_version + 1, 0, test_git_take_text, &text));   // no such diff
    // The diff shows nothing in the Output panel.
    got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(str_find(str_make(output, got), STR("> git diff"), 0) == INVALID_INDEX);

    // Git Changes: what differs from HEAD, staged or not, and untracked
    // files with their text.
    const char* identity[][3] = { { "config", "user.name", "Test" }, { "config", "user.email", "test@example.com" },
                                  { "config", "commit.gpgsign", "false" } };
    for (u32 i = 0; i < ARRAY_COUNT(identity); ++i) CHECK(test_git_run(&scratch, root, identity[i], 3));
    CHECK(test_git_write(&scratch, root, "Source/new file.txt", "hello\nworld"));
    static GitDiffList changes;
    u32 changes_version = 0;
    CHECK(!git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes));   // none yet
    CHECK(git_worker_post(&w, GIT_OP_CHANGES, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.op == GIT_OP_CHANGES && report.code == GIT_RESULT_OK);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes));
    CHECK(changes.file_count == 3 && !changes.truncated && changes.dropped == 0);
    CHECK_STR(git_diff_path(&changes, 0), "Game.sln");
    CHECK(changes.flags[0] == (GIT_DIFF_DELETED | GIT_DIFF_UNSTAGED));
    CHECK_STR(git_diff_path(&changes, 1), "Source/a.cpp");
    CHECK(changes.flags[1] == GIT_DIFF_UNSTAGED && changes.adds[1] == 1);
    CHECK_STR(git_diff_path(&changes, 2), "Source/new file.txt");
    CHECK(changes.flags[2] == (GIT_DIFF_UNTRACKED | GIT_DIFF_UNSTAGED | GIT_DIFF_ADDED) && changes.adds[2] == 2);
    CHECK(!git_changes_any_staged(&changes));
    memset(&text, 0, sizeof(text));
    CHECK(git_worker_diff_text(&w, GIT_DIFF_CHANGES, changes_version, 2, test_git_take_text, &text));
    CHECK(str_find(str_make(text.text, text.length), STR("+world"), 0) != INVALID_INDEX);
    CHECK(state.changes == 2);   // the tracked ones
    got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(str_find(str_make(output, got), STR("> git"), 0) == INVALID_INDEX);   // listing shows nothing
    // Stage one file, then unstage every file: the list comes again each time.
    char change_arg[GIT_ARG_CAPACITY];
    CHECK(git_change_arg(&changes, 1, change_arg, sizeof(change_arg)));
    CHECK(git_worker_post(&w, GIT_OP_STAGE, folder, str_cstr(change_arg)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.op == GIT_OP_STAGE && report.code == GIT_RESULT_OK);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes));
    CHECK(changes.file_count == 3 && changes.flags[1] == GIT_DIFF_STAGED && git_changes_any_staged(&changes));
    CHECK(git_worker_post(&w, GIT_OP_UNSTAGE, folder, STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_OK);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes));
    CHECK(changes.flags[1] == GIT_DIFF_UNSTAGED && !git_changes_any_staged(&changes));
    // Undo: an untracked file is deleted; a deleted one comes back, and the
    // UI hears the working tree changed.
    tree_changes = report.tree_changes;
    CHECK(git_change_arg(&changes, 2, change_arg, sizeof(change_arg)));
    CHECK(git_worker_post(&w, GIT_OP_UNDO, folder, str_cstr(change_arg)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.op == GIT_OP_UNDO && report.code == GIT_RESULT_OK);
    CHECK(report.tree_changes == tree_changes + 1);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes) && changes.file_count == 2);
    CHECK(git_change_arg(&changes, 0, change_arg, sizeof(change_arg)));
    CHECK(git_worker_post(&w, GIT_OP_UNDO, folder, str_cstr(change_arg)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_OK);
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes) && changes.file_count == 1);
    CHECK_STR(git_diff_path(&changes, 0), "Source/a.cpp");
    {
        ArenaMark mark = arena_mark(&scratch);
        CHECK(platform_file_exists(&scratch, path_join_normalize(&scratch, root, STR("Game.sln"), PATH_SEP)));
        CHECK(!platform_file_exists(&scratch, path_join_normalize(&scratch, root, STR("Source/new file.txt"), PATH_SEP)));
        arena_restore(mark);
    }
    // Commit: a message is needed, and something staged; Commit All stages
    // every change and commits it.
    CHECK(git_worker_post(&w, GIT_OP_COMMIT, folder, STR(" ")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_REFUSED && report.message[0]);
    CHECK(git_worker_post(&w, GIT_OP_COMMIT, folder, STR("Nothing staged")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.code == GIT_RESULT_FAILED);
    String before_commit = str_make(state.head_commit, state.head_commit_len);
    char before_commit_text[GIT_OID_CAPACITY];
    memcpy(before_commit_text, before_commit.data, before_commit.len);
    CHECK(git_worker_post(&w, GIT_OP_COMMIT_ALL, folder, STR("Add b \"quoted\"")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report) && report.op == GIT_OP_COMMIT_ALL &&
          report.code == GIT_RESULT_OK);
    CHECK(str_make(state.head_commit, state.head_commit_len) != str_make(before_commit_text, before_commit.len));
    CHECK(git_worker_take_diff(&w, GIT_DIFF_CHANGES, &changes_version, &changes) && changes.file_count == 0);
    CHECK(state.status_known && state.changes == 0);
    got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(str_find(str_make(output, got), STR("> git commit -m Add b \"quoted\""), 0) != INVALID_INDEX);

    // Clone Repository: the repository (by a file:// URL) into a folder that
    // does not exist yet, below one that does not either. The repository the
    // solution is in stays the one followed.
    CHECK(!git_worker_post(&w, GIT_OP_CLONE, folder, STR("octo/Game")));   // only with a folder
    char url[GIT_URL_CAPACITY];
    u32 url_len = 0;
    {
        int k = snprintf(url, sizeof(url), "file://%s%.*s", root.len && root.data[0] == '/' ? "" : "/", (int)root.len,
                         root.data);
        CHECK(k > 0 && k < (int)sizeof(url));
        url_len = (u32)MAX(k, 0);
        for (u32 i = 0; i < url_len; ++i) {
            if (url[i] == '\\') url[i] = '/';
        }
    }
    String target = path_join_normalize(&root_arena, root, STR("Clones/Copy"), PATH_SEP);
    u32 clones = report.clones;
    git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(git_worker_post_clone(&w, folder, str_make(url, url_len), target));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_CLONE && report.code == GIT_RESULT_OK);
    CHECK(report.clones == clones + 1 && str_cstr(report.cloned) == target);
    CHECK(state.found && str_make(state.repo.work_tree, state.repo.work_tree_len) == root);
    {
        ArenaMark mark = arena_mark(&scratch);
        static GitRepository cloned;
        CHECK(git_find_repository(&scratch, target, &cloned));
        CHECK(str_make(cloned.work_tree, cloned.work_tree_len) == target);
        CHECK(platform_file_exists(&scratch, path_join_normalize(&scratch, target, STR("Source/a.cpp"), PATH_SEP)));
        arena_restore(mark);
    }
    got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    CHECK(str_find(str_make(output, got), STR("> git clone --progress"), 0) != INVALID_INDEX);
    CHECK(str_find(str_make(output, got), STR("\r"), 0) == INVALID_INDEX);   // progress is not shown
    char progress[GIT_PROGRESS_CAPACITY];
    CHECK(git_worker_take_progress(&w, progress, sizeof(progress)) == 0);   // none once it is done
    // Into a folder that is not empty: Git refuses, and says why.
    CHECK(git_worker_post_clone(&w, folder, str_make(url, url_len), target));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_CLONE && report.code == GIT_RESULT_FAILED && report.clones == clones + 1);
    CHECK(str_starts_with(str_cstr(report.message), STR("Git failed: ")));
    // What is not a URL is refused without running Git.
    CHECK(git_worker_post_clone(&w, folder, STR("not a url"), target));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_CLONE && report.code == GIT_RESULT_REFUSED && report.message[0]);

    git_worker_shutdown(&w);

    // A missing Git fails with a reason instead of waiting; the branches
    // still come from the repository's files.
    static GitWorker missing;
    arena_init(&arena, block, sizeof(block), "git worker 2");
    CHECK(git_worker_init(&missing, &arena, STR("jooballin-no-such-git-program"), STR(""), 0, 0));
    CHECK(git_worker_post(&missing, GIT_OP_SWITCH, folder, STR("feature/login")));
    CHECK(test_git_wait(&missing));
    u32 missing_version = 0;
    CHECK(git_worker_take(&missing, &missing_version, &state, &report));
    CHECK(state.found && !state.status_known && state.branch_count == 3);   // main, feature/login, origin/main
    CHECK(report.code == GIT_RESULT_NO_GIT || report.code == GIT_RESULT_FAILED);   // the shell starts on POSIX
    CHECK(report.message[0] != 0);
    CHECK_STR(str_make(state.head, state.head_len), "main");
    git_worker_shutdown(&missing);

    test_remove_tree(&scratch, root);
}

// Stands in for a slow Git: `--fake-git ...` waits two seconds.
static int fake_git(void) {
    platform_sleep_ms(2000);
    return 0;
}

// Cancel ends the op that runs at once and drops the one waiting (which
// never starts); ops posted afterwards run.
static void test_git_worker_cancel(void) {
    if (g_self.len == 0) return;
    static u8 block[GIT_WORKER_MEMORY + KB(64)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "git cancel");
    char git[1024];
    u32 length = 0;
    git[0] = 0;
    CHECK(platform_append_argument(git, &length, sizeof(git), g_self));
    CHECK(platform_append_argument(git, &length, sizeof(git), STR("--fake-git")));
    static GitWorker w;
    CHECK(git_worker_init(&w, &arena, str_make(git, length), STR(""), 0, 0));
    CHECK(!git_worker_busy(&w));
    CHECK(git_worker_post(&w, GIT_OP_SIGN_IN, STR(""), STR("")));
    for (u32 i = 0; i < 1000 && !atomic_load_u32(&w.process_live); ++i) platform_sleep_ms(5);
    CHECK(atomic_load_u32(&w.process_live) && atomic_load_u32(&w.running_op) == GIT_OP_SIGN_IN);
    CHECK(git_worker_post(&w, GIT_OP_SIGN_OUT, STR(""), STR("octocat")));   // waits
    CHECK(git_worker_busy(&w));
    // Listing Git Changes (posted when a document is saved) or a refresh
    // never replaces the command waiting.
    CHECK(git_worker_post(&w, GIT_OP_CHANGES, STR(""), STR("")));
    CHECK(git_worker_post(&w, GIT_OP_REFRESH, STR(""), STR("")));
    CHECK(w.request_op == GIT_OP_SIGN_OUT);
    u64 start = platform_ticks();
    git_worker_cancel(&w);
    CHECK(test_git_wait(&w));
    CHECK(platform_ticks_to_ms(platform_ticks() - start) < 1500.0);   // the slow Git was ended, not waited for
    static GitState state;
    static GitReport report;
    u32 version = 0;
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_SIGN_OUT && report.code == GIT_RESULT_CANCELLED);
    char output[GIT_OUTPUT_CAPACITY];
    u32 dropped = 0;
    String shown = str_make(output, git_worker_take_output(&w, output, sizeof(output), &dropped));
    CHECK(str_find(shown, STR("login"), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("logout"), 0) == INVALID_INDEX);   // never started
    // A later op runs to its end.
    CHECK(git_worker_post(&w, GIT_OP_SIGN_IN, STR(""), STR("")));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version, &state, &report));
    CHECK(report.op == GIT_OP_SIGN_IN && report.code == GIT_RESULT_OK);
    git_worker_shutdown(&w);
}

// ---------------------------------------------------------------------------
// Create Git Repository (git_publish.h).

static void test_git_publish_fields(void) {
    // The request survives the trip to the worker; anything else is refused.
    GitPublish p;
    memset(&p, 0, sizeof(p));
    p.is_private = 1;
    memcpy(p.account, "octo", 4);
    p.account_len = 4;
    memcpy(p.name, "Game", 4);
    p.name_len = 4;
    const char* description = "A game \"with\" quotes \\ and UTF-8 \xC3\xA9";
    p.description_len = (u32)strlen(description);
    memcpy(p.description, description, p.description_len);
    char arg[GIT_ARG_CAPACITY];
    u32 arg_len = git_publish_format(&p, arg, sizeof(arg));
    CHECK(arg_len > 0);
    static GitPublish back;
    CHECK(git_publish_parse(str_make(arg, arg_len), &back));
    CHECK(back.is_private && str_make(back.account, back.account_len) == STR("octo"));
    CHECK(str_make(back.name, back.name_len) == STR("Game"));
    CHECK(str_make(back.description, back.description_len) == str_cstr(description));
    CHECK(git_publish_parse(STR("public\n\nGame\n"), &back) && !back.is_private && back.account_len == 0 &&
          back.description_len == 0);
    CHECK(!git_publish_parse(STR("public\n\nGame"), &back));             // a line missing
    CHECK(!git_publish_parse(STR("secret\n\nGame\n"), &back));           // not public or private
    CHECK(!git_publish_parse(STR("public\n\nmy game\n"), &back));        // GitHub allows no spaces
    CHECK(!git_publish_parse(STR("public\n\nGame\nline\nbreak"), &back)); // one line of description
    CHECK(!git_publish_parse(STR("public\n-octo\nGame\n"), &back));      // not a login
    CHECK(!git_publish_parse(str_make("", 0), &back));
    CHECK(back.name_len == 0);   // a refused request leaves nothing

    CHECK(git_publish_fields_check(STR(""), STR("Game.Core_2-x"), STR("")) == 0);
    CHECK(git_publish_fields_check(STR(""), STR(""), STR("")) != 0);
    CHECK(git_publish_fields_check(STR(""), STR("."), STR("")) != 0);
    CHECK(git_publish_fields_check(STR(""), STR(".."), STR("")) != 0);
    CHECK(git_publish_fields_check(STR(""), STR("a/b"), STR("")) != 0);
    CHECK(git_publish_fields_check(STR("not a login"), STR("Game"), STR("")) != 0);
    char long_name[101];
    memset(long_name, 'a', sizeof(long_name));
    CHECK(git_publish_fields_check(STR(""), str_make(long_name, 100), STR("")) == 0);
    CHECK(git_publish_fields_check(STR(""), str_make(long_name, 101), STR("")) != 0);
    static char long_description[400];
    memset(long_description, 'd', sizeof(long_description));
    CHECK(git_publish_fields_check(STR(""), STR("Game"), str_make(long_description, 350)) == 0);
    CHECK(git_publish_fields_check(STR(""), STR("Game"), str_make(long_description, 351)) != 0);
    CHECK(git_publish_fields_check(STR(""), STR("Game"), STR("tab\there")) != 0);

    // The default name is the solution's, as GitHub would make it.
    char name[GIT_PUBLISH_NAME_CAPACITY];
    CHECK(git_publish_default_name(STR("Game"), name, sizeof(name)) == 4 && str_cstr(name) == STR("Game"));
    CHECK(git_publish_default_name(STR("My Cool  Game!"), name, sizeof(name)) && str_cstr(name) == STR("My-Cool-Game"));
    CHECK(git_publish_default_name(STR("  (Engine) "), name, sizeof(name)) && str_cstr(name) == STR("Engine"));
    CHECK(git_publish_default_name(STR("\xE6\xB8\xB8\xE6\x88\x8F"), name, sizeof(name)) == 0 && name[0] == 0);
    CHECK(git_publish_default_name(STR(".."), name, sizeof(name)) == 0);
    CHECK(git_publish_default_name(str_make(long_name, 101), name, sizeof(name)) == 100);
    CHECK(git_publish_default_name(STR("Game"), name, 3) == 2 && str_cstr(name) == STR("Ga"));

    // Visual Studio's .gitignore and .gitattributes.
    String ignore = git_publish_gitignore();
    CHECK(str_find(ignore, STR("\n.vs/\n"), 0) != INVALID_INDEX);
    CHECK(str_find(ignore, STR("\n.jooballin/\n"), 0) != INVALID_INDEX);   // this IDE's caches
    CHECK(str_find(ignore, STR("\n[Dd]ebug/\n"), 0) != INVALID_INDEX);
    CHECK(str_find(ignore, STR("\n[Rr]elease/\n"), 0) != INVALID_INDEX);
    CHECK(str_find(ignore, STR("\n*.user\n"), 0) != INVALID_INDEX);
    CHECK(str_find(ignore, STR("\nipch/\n"), 0) != INVALID_INDEX);
    CHECK(ignore.len > 4000 && ignore.data[ignore.len - 1] == '\n');
    CHECK(str_find(git_publish_gitattributes(), STR("* text=auto\n"), 0) != INVALID_INDEX);
}

static void test_git_publish_credentials_and_api(void) {
    char text[512];
    u32 n = git_publish_credential_input(STR("octo"), text, sizeof(text));
    CHECK(str_make(text, n) == STR("protocol=https\nhost=github.com\nusername=octo\n\n"));
    n = git_publish_credential_input(STR(""), text, sizeof(text));
    CHECK(str_make(text, n) == STR("protocol=https\nhost=github.com\n\n"));
    CHECK(git_publish_credential_input(STR("evil\nhost=x"), text, sizeof(text)) == 0);
    CHECK(git_publish_credential_input(STR("octo"), text, 8) == 0);

    char token[GIT_PUBLISH_TOKEN_CAPACITY];
    n = git_publish_credential_token(STR("protocol=https\r\nhost=github.com\r\nusername=octo\r\npassword=gho_Abc_123\r\n"),
                                     token, sizeof(token));
    CHECK(str_make(token, n) == STR("gho_Abc_123"));
    CHECK(git_publish_credential_token(STR("username=octo\n"), token, sizeof(token)) == 0);
    CHECK(git_publish_credential_token(STR("password=\n"), token, sizeof(token)) == 0);
    CHECK(git_publish_credential_token(STR("password=a b\n"), token, sizeof(token)) == 0);   // not a token
    CHECK(git_publish_credential_token(STR("password=abc\n"), token, 3) == 0);               // does not fit
    CHECK(git_publish_credential_token(str_make("", 0), token, sizeof(token)) == 0 && token[0] == 0);

    GitPublish p;
    memset(&p, 0, sizeof(p));
    memcpy(p.name, "Game", 4);
    p.name_len = 4;
    memcpy(p.description, "say \"hi\" \\o/", 12);
    p.description_len = 12;
    char json[1024];
    n = git_publish_json(&p, json, sizeof(json));
    CHECK(str_make(json, n) == STR("{\"name\":\"Game\",\"description\":\"say \\\"hi\\\" \\\\o/\",\"private\":false}"));
    p.is_private = 1;
    n = git_publish_json(&p, json, sizeof(json));
    CHECK(str_find(str_make(json, n), STR(",\"private\":true}"), 0) != INVALID_INDEX);
    CHECK(git_publish_json(&p, json, 20) == 0 && json[0] == 0);
    n = git_publish_json(&p, json, sizeof(json));

    // curl gets the body as it is, as JSON.
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = STR("https://api.github.com/user/repos");
    r.token = STR("gho_abc");
    r.github_api = 1;
    r.json = str_make(json, n);
    char config[UPDATE_CONFIG_CAPACITY];
    u32 length = 0;
    CHECK(update_curl_config(&r, config, sizeof(config), &length));
    String c = str_make(config, length);
    CHECK(str_find(c, STR("header = \"Content-Type: application/json\"\n"), 0) != INVALID_INDEX);
    CHECK(str_find(c, STR("data-raw = \"{\\\"name\\\":\\\"Game\\\""), 0) != INVALID_INDEX);
    CHECK(str_find(c, STR("header = \"Authorization: Bearer gho_abc\"\n"), 0) != INVALID_INDEX);
    r.form = STR("a=b");   // one body only
    CHECK(!update_curl_config(&r, config, sizeof(config), &length) && length == 0);

    // GitHub's answers.
    static u8 arena_block[KB(64)];
    Arena arena;
    arena_init(&arena, arena_block, sizeof(arena_block), "publish");
    char url[GIT_URL_CAPACITY], web[GIT_URL_CAPACITY], message[GIT_MESSAGE_CAPACITY];
    CHECK(git_publish_response(&arena, 201,
                               STR("{\"id\":1,\"html_url\":\"https://github.com/octo/Game\",\"clone_url\":"
                                   "\"https://github.com/octo/Game.git\",\"private\":true}"),
                               url, sizeof(url), web, sizeof(web), message, sizeof(message)));
    CHECK(str_cstr(url) == STR("https://github.com/octo/Game.git") && str_cstr(web) == STR("https://github.com/octo/Game"));
    CHECK(arena.used == 0);   // restored
    // A clone URL anywhere but github.com over https is not given to Git.
    CHECK(!git_publish_response(&arena, 201, STR("{\"clone_url\":\"https://evil.example/octo/Game.git\"}"), url,
                                sizeof(url), web, sizeof(web), message, sizeof(message)));
    CHECK(url[0] == 0 && message[0] != 0);
    CHECK(!git_publish_response(&arena, 201, STR("{\"clone_url\":\"https://github.com/a b.git\"}"), url, sizeof(url), web,
                                sizeof(web), message, sizeof(message)));
    CHECK(!git_publish_response(&arena, 201, STR("{\"clone_url\":\"--upload-pack=x.git\"}"), url, sizeof(url), web,
                                sizeof(web), message, sizeof(message)));
    CHECK(!git_publish_response(&arena, 201, STR("{\"clone_url"), url, sizeof(url), web, sizeof(web), message,
                                sizeof(message)));
    CHECK(!git_publish_response(&arena, 422,
                                STR("{\"message\":\"Repository creation failed.\",\"errors\":[{\"resource\":"
                                    "\"Repository\",\"code\":\"custom\",\"field\":\"name\",\"message\":\"name already "
                                    "exists on this account\"}]}"),
                                url, sizeof(url), web, sizeof(web), message, sizeof(message)));
    CHECK(str_find(str_cstr(message), STR("name already exists on this account"), 0) != INVALID_INDEX);
    CHECK(!git_publish_response(&arena, 401, STR("{\"message\":\"Bad credentials\"}"), url, sizeof(url), web, sizeof(web),
                                message, sizeof(message)));
    CHECK(str_find(str_cstr(message), STR("sign in"), 0) != INVALID_INDEX);
    CHECK(!git_publish_response(&arena, 0, str_make("", 0), url, sizeof(url), web, sizeof(web), message, sizeof(message)));
    CHECK(message[0] != 0);
    // GitHub's words never bring control characters along.
    CHECK(!git_publish_response(&arena, 500, STR("{\"message\":\"bad\\nline\\u0007\"}"), url, sizeof(url), web,
                                sizeof(web), message, sizeof(message)));
    for (const char* m = message; *m; ++m) CHECK((u8)*m >= 0x20);
    CHECK(arena.used == 0);

    // When it can run: no repository yet, or one without an origin remote.
    static GitState s;
    memset(&s, 0, sizeof(s));
    String arg = STR("private\n\nGame\n");
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, arg) == 0);
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, STR("private\n\nmy game\n")) != 0);
    CHECK(git_op_progress(GIT_OP_PUBLISH)[0] != 0);
    String args[GIT_MAX_ARGUMENTS];
    CHECK(git_op_arguments(GIT_OP_PUBLISH, 0, &s, arg, args, ARRAY_COUNT(args)) == 0);   // the worker's own steps
    s.found = 1;
    memcpy(s.head, "main", 5);
    s.head_len = 4;
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, arg) == 0);
    memcpy(s.push_remote, "upstream", 9);
    s.push_remote_len = 8;
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, arg) == 0);   // origin is free
    memcpy(s.push_remote, "origin", 7);
    s.push_remote_len = 6;
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, arg) != 0);
    s.push_remote_len = 0;
    s.detached = 1;
    CHECK(git_op_check(GIT_OP_PUBLISH, &s, arg) != 0);
}

static void fake_binary_stdio(void);

// Stands in for Git with GitHub behind it: `--fake-github-git ARGS` answers
// git credential fill with a token, Git Credential Manager's account list
// with "octo" and push with a line; everything else runs the real Git
// (with an identity to commit with).
static int fake_github_git(int argc, char** argv) {
    fake_binary_stdio();
    b32 credential = 0, fill = 0;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "credential") == 0) credential = 1;
        if (credential && strcmp(argv[i], "fill") == 0) fill = 1;
    }
    if (fill) {
        static char input[4096];
        u32 got = (u32)fread(input, 1, sizeof(input) - 1, stdin);
        input[got] = 0;
        if (!strstr(input, "host=github.com\n")) return 1;
        fputs("protocol=https\nhost=github.com\nusername=octo\npassword=gho_faketoken42\n", stdout);
        return 0;
    }
    if (argc > 2 && strcmp(argv[2], "credential-manager") == 0) {
        fputs("octo\n", stdout);
        return 0;
    }
    if (argc > 2 && strcmp(argv[2], "push") == 0) {
        fputs("fake push to GitHub\n", stdout);
        return 0;
    }
    static char line[8192];
    u32 length = 0;
    memcpy(line, "git", 4);
    length = 3;
    const char* identity[] = { "-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false" };
    for (u32 i = 0; i < ARRAY_COUNT(identity); ++i) {
        if (!platform_append_argument(line, &length, sizeof(line), str_cstr(identity[i]))) return 2;
    }
    for (int i = 2; i < argc; ++i) {
        if (!platform_append_argument(line, &length, sizeof(line), str_cstr(argv[i]))) return 2;
    }
    static u8 scratch_block[KB(256)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "fake git");
    PlatformProcess p;
    memset(&p, 0, sizeof(p));
    if (!platform_process_start(&p, &scratch, str_make(line, length), str_make("", 0), PLATFORM_PROCESS_CAPTURE)) return 3;
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        u32 got = platform_process_read(&p, buffer, sizeof(buffer), 100, &finished);
        if (got) fwrite(buffer, 1, got, stdout);
        if (finished) break;
    }
    s32 code = 1;
    platform_process_wait(&p, 0xFFFFFFFFu, &code);
    platform_process_close(&p);
    fflush(stdout);
    return code;
}

// Create Git Repository from a folder with a solution and no repository:
// the repository is made with Visual Studio's .gitignore and committed,
// GitHub is asked (curl gets the token on its input), then origin is added
// and pushed. A name GitHub refuses leaves the commit, so trying again
// with another name only asks GitHub again.
static void test_git_publish_worker(void) {
    if (g_self.len == 0) return;
    static u8 scratch_block[KB(256)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    static u8 root_block[KB(16)];
    Arena root_arena;
    arena_init(&root_arena, root_block, sizeof(root_block), "root");
    // The solution must be in no repository (the test runs inside this
    // one's checkout): the system's temporary folder.
    const char* temp = getenv("TEMP");
    if (!temp || !temp[0]) temp = getenv("TMPDIR");
#if !defined(_WIN32)
    if (!temp || !temp[0]) temp = "/tmp";
#endif
    if (!temp || !temp[0]) temp = ".";
    char name[1024];
    snprintf(name, sizeof(name), "%s%sjooballin_git_publish_%llu", temp, PATH_SEP_STR,
             (unsigned long long)platform_ticks());
    CHECK(test_make_directory(name));
    String root = platform_absolute_path(&root_arena, &scratch, str_cstr(name));
    const char* version[] = { "--version" };
    if (!test_git_run(&scratch, root, version, ARRAY_COUNT(version))) {
        printf("git is not installed: the Create Git Repository worker test is skipped\n");
        test_remove_tree(&scratch, root);
        return;
    }
    {
        static GitRepository above;
        ArenaMark mark = arena_mark(&scratch);
        b32 inside = git_find_repository(&scratch, root, &above);
        arena_restore(mark);
        if (inside) {
            printf("the temporary folder is in a Git repository: the Create Git Repository worker test is skipped\n");
            test_remove_tree(&scratch, root);
            return;
        }
    }
    String solution = path_join_normalize(&root_arena, root, STR("Game"), PATH_SEP);
    String api = path_join_normalize(&root_arena, root, STR("api"), PATH_SEP);
    CHECK(test_make_directory(solution.data) && test_make_directory(api.data));
    CHECK(test_git_write(&scratch, solution, "Game.sln", "\n"));
    CHECK(test_git_write(&scratch, solution, "Source/main.cpp", "int main() { return 0; }\n"));
    CHECK(test_git_write(&scratch, solution, "x64/Debug/main.obj", "built\n"));
    CHECK(test_git_write(&scratch, solution, ".vs/Game/state.bin", "ide\n"));
    CHECK(test_git_write(&scratch, solution, ".jooballin/Game.symbols", "cache\n"));
    CHECK(test_git_write(&scratch, api, "api_github_com_user_repos.txt",
                         "HTTP/1.1 422 Unprocessable Entity\r\nContent-Type: application/json\r\n\r\n"
                         "{\"message\":\"Repository creation failed.\",\"errors\":[{\"resource\":\"Repository\","
                         "\"code\":\"custom\",\"field\":\"name\",\"message\":\"name already exists on this account\"}]}"));

    char git[2048], curl[2048];
    u32 git_len = 0, curl_len = 0;
    git[0] = curl[0] = 0;
    CHECK(platform_append_argument(git, &git_len, sizeof(git), g_self));
    CHECK(platform_append_argument(git, &git_len, sizeof(git), STR("--fake-github-git")));
    CHECK(platform_append_argument(curl, &curl_len, sizeof(curl), g_self));
    CHECK(platform_append_argument(curl, &curl_len, sizeof(curl), STR("--fake-curl")));
    CHECK(platform_append_argument(curl, &curl_len, sizeof(curl), api));
    static u8 block[GIT_WORKER_MEMORY + KB(64)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "git publish");
    static GitWorker w;
    CHECK(git_worker_init(&w, &arena, str_make(git, git_len), str_make(curl, curl_len), 0, 0));
    static GitState state;
    static GitReport report;
    u32 version_seen = 0;
    char output[GIT_OUTPUT_CAPACITY];
    u32 dropped = 0;

    // GitHub refuses the name: the repository and its first commit stay.
    GitPublish p;
    memset(&p, 0, sizeof(p));
    p.is_private = 1;
    memcpy(p.name, "Game", 4);
    p.name_len = 4;
    char arg[GIT_ARG_CAPACITY];
    u32 arg_len = git_publish_format(&p, arg, sizeof(arg));
    CHECK(arg_len > 0);
    CHECK(git_worker_post(&w, GIT_OP_PUBLISH, solution, str_make(arg, arg_len)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version_seen, &state, &report));
    CHECK(report.op == GIT_OP_PUBLISH && report.code == GIT_RESULT_REFUSED);
    CHECK(str_find(str_cstr(report.message), STR("name already exists on this account"), 0) != INVALID_INDEX);
    CHECK(report.publishes == 0);
    CHECK(state.found && str_make(state.repo.work_tree, state.repo.work_tree_len) == solution);
    CHECK_STR(str_make(state.head, state.head_len), "main");
    CHECK(state.head_commit_len > 0);
    {
        ArenaMark mark = arena_mark(&scratch);
        static u8 read_block[KB(64)];
        Arena read_arena;
        arena_init(&read_arena, read_block, sizeof(read_block), "read");
        String text = str_make("", 0);
        CHECK(platform_read_file(&read_arena, &scratch, path_join_normalize(&scratch, solution, STR(".gitignore"), PATH_SEP),
                                 &text));
        CHECK(text == git_publish_gitignore());
        arena_restore(mark);
    }
    const char* tracked_sln[] = { "ls-files", "--error-unmatch", "Game.sln" };
    const char* tracked_cpp[] = { "ls-files", "--error-unmatch", "Source/main.cpp" };
    const char* tracked_ignore[] = { "ls-files", "--error-unmatch", ".gitignore" };
    const char* tracked_obj[] = { "ls-files", "--error-unmatch", "x64/Debug/main.obj" };
    const char* tracked_vs[] = { "ls-files", "--error-unmatch", ".vs/Game/state.bin" };
    const char* tracked_cache[] = { "ls-files", "--error-unmatch", ".jooballin/Game.symbols" };
    CHECK(test_git_run(&scratch, solution, tracked_sln, ARRAY_COUNT(tracked_sln)));
    CHECK(test_git_run(&scratch, solution, tracked_cpp, ARRAY_COUNT(tracked_cpp)));
    CHECK(test_git_run(&scratch, solution, tracked_ignore, ARRAY_COUNT(tracked_ignore)));
    CHECK(!test_git_run(&scratch, solution, tracked_obj, ARRAY_COUNT(tracked_obj)));   // build output is ignored
    CHECK(!test_git_run(&scratch, solution, tracked_vs, ARRAY_COUNT(tracked_vs)));     // so is .vs
    CHECK(!test_git_run(&scratch, solution, tracked_cache, ARRAY_COUNT(tracked_cache)));   // and the IDE's cache
    char first_commit[GIT_OID_CAPACITY];
    memcpy(first_commit, state.head_commit, sizeof(first_commit));
    u32 got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    String shown = str_make(output, got);
    CHECK(str_find(shown, STR("> git -c init.defaultBranch=main init"), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("> git commit -m Add project files."), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("gho_faketoken42"), 0) == INVALID_INDEX);   // the token is never shown

    // GitHub makes it: origin is added and the branch pushed, without
    // another commit.
    CHECK(test_git_write(&scratch, api, "api_github_com_user_repos.txt",
                         "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\n\r\n"
                         "{\"full_name\":\"octo/Game\",\"html_url\":\"https://github.com/octo/Game\","
                         "\"clone_url\":\"https://github.com/octo/Game.git\",\"private\":true}"));
    CHECK(git_worker_post(&w, GIT_OP_PUBLISH, solution, str_make(arg, arg_len)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version_seen, &state, &report));
    CHECK(report.op == GIT_OP_PUBLISH && report.code == GIT_RESULT_OK);
    CHECK(report.publishes == 1 && str_cstr(report.published) == STR("https://github.com/octo/Game"));
    CHECK(str_find(str_cstr(report.message), STR("https://github.com/octo/Game"), 0) != INVALID_INDEX);
    CHECK_STR(str_make(state.push_remote, state.push_remote_len), "origin");
    CHECK_STR(str_make(state.remote_url, state.remote_url_len), "https://github.com/octo/Game.git");
    CHECK(state.github);
    CHECK(str_cstr(state.head_commit) == str_cstr(first_commit));
    got = git_worker_take_output(&w, output, sizeof(output), &dropped);
    shown = str_make(output, got);
    CHECK(str_find(shown, STR("> git remote add origin https://github.com/octo/Game.git"), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("> git push --set-upstream origin main"), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("fake push to GitHub"), 0) != INVALID_INDEX);
    CHECK(str_find(shown, STR("gho_faketoken42"), 0) == INVALID_INDEX);
    CHECK(str_find(shown, STR("> git commit"), 0) == INVALID_INDEX);
    {
        // curl got the token, the URL and the body on its input.
        char log[16384];
        u32 log_len = 0;
        char log_path[4096];
        snprintf(log_path, sizeof(log_path), "%.*s/log.txt", (int)api.len, api.data);
        CHECK(fake_read_file(log_path, log, sizeof(log), &log_len));
        String text = str_make(log, log_len);
        CHECK(str_find(text, STR("url = \"https://api.github.com/user/repos\""), 0) != INVALID_INDEX);
        CHECK(str_find(text, STR("header = \"Authorization: Bearer gho_faketoken42\""), 0) != INVALID_INDEX);
        CHECK(str_find(text, STR("data-raw = \"{\\\"name\\\":\\\"Game\\\",\\\"description\\\":\\\"\\\",\\\"private\\\":true}\""),
                       0) != INVALID_INDEX);
    }

    // Now it has origin: Push is the way, and it says so without running anything.
    CHECK(git_worker_post(&w, GIT_OP_PUBLISH, solution, str_make(arg, arg_len)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version_seen, &state, &report));
    CHECK(report.code == GIT_RESULT_REFUSED && report.publishes == 1);
    CHECK(str_find(str_cstr(report.message), STR("origin"), 0) != INVALID_INDEX);

    // Without a solution there is no folder to make a repository of.
    CHECK(git_worker_post(&w, GIT_OP_PUBLISH, STR(""), str_make(arg, arg_len)));
    CHECK(test_git_wait(&w));
    CHECK(git_worker_take(&w, &version_seen, &state, &report));
    CHECK(report.code == GIT_RESULT_REFUSED && report.message[0]);

    git_worker_shutdown(&w);
    test_remove_tree(&scratch, root);
}

// ---------------------------------------------------------------------------
// Updates (update.h).

static void test_sha256_hex_is(const void* data, u64 size, const char* expected) {
    Sha256 s;
    sha256_begin(&s);
    sha256_feed(&s, data, size);
    u8 digest[SHA256_DIGEST_SIZE];
    sha256_end(&s, digest);
    char hex[SHA256_HEX_SIZE];
    sha256_hex(digest, hex);
    CHECK(memcmp(hex, expected, SHA256_HEX_SIZE) == 0);
}

// FIPS 180-4's examples, and a hash fed in odd pieces equals one fed whole.
static void test_sha256(void) {
    test_sha256_hex_is("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    test_sha256_hex_is("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    test_sha256_hex_is("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
                       "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    test_sha256_hex_is(million, sizeof(million), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    Sha256 s;
    sha256_begin(&s);
    for (u64 at = 0, step = 1; at < sizeof(million); at += step, step = step * 3 % 1031 + 1) {
        sha256_feed(&s, million + at, MIN(step, (u64)sizeof(million) - at));
    }
    u8 digest[SHA256_DIGEST_SIZE];
    sha256_end(&s, digest);
    char hex[SHA256_HEX_SIZE];
    sha256_hex(digest, hex);
    CHECK(memcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", SHA256_HEX_SIZE) == 0);
}

static void test_update_manifest(void) {
    UpdateManifest m;
    const char* good = "version 42\r\ncommit 0123abcd\r\nsize 1234\r\n"
                       "sha256 BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD\r\nfuture-key yes\r\n";
    CHECK(update_parse_manifest(str_cstr(good), &m));
    CHECK(m.version == 42 && m.size == 1234 && m.sha256[0] == 0xBA && m.sha256[31] == 0xAD);
    CHECK_STR(str_make(m.commit, m.commit_len), "0123abcd");
    // Every field matters; nothing out of range is taken.
    CHECK(!update_parse_manifest(STR("version 42\nsize 1234\n"), &m) && m.version == 0);
    CHECK(!update_parse_manifest(STR("version 0\nsize 1\nsha256 "
                                     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n"), &m));
    CHECK(!update_parse_manifest(STR("version 1\nsize 999999999999\nsha256 "
                                     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n"), &m));
    CHECK(!update_parse_manifest(STR("version 1\nsize 5\nsha256 "
                                     "zz7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n"), &m));
    CHECK(!update_parse_manifest(STR("version 1\nsize 5\nsha256 ba78\n"), &m));
    CHECK(!update_parse_manifest(STR("version -1\nsize 5\n"), &m));
    CHECK(!update_parse_manifest(STR("version 99999999999\nsize 5\n"), &m));
    CHECK(!update_parse_manifest(str_make("", 0), &m));
}

static const char g_test_release[] =
    "{\"url\":\"https://api.github.com/x\",\"tag_name\":\"v57\",\"name\":\"Build 57\",\"draft\":false,"
    "\"author\":{\"id\":7,\"login\":\"bot\"},"
    "\"assets\":[{\"id\":1001,\"name\":\"JooballinIDE.exe\",\"size\":4096,\"uploader\":{\"id\":99,\"name\":\"latest.txt\"}},"
    "{\"id\":1002,\"name\":\"latest.txt\",\"size\":150,\"uploader\":{\"id\":98}}],"
    "\"body\":\"line \\\"quoted\\\" \\\\ \\u00e9 end\",\"count\":-1.5e3,\"list\":[1,[2,[3]],null,true]}";

static void test_update_json(void) {
    UpdateRelease r;
    CHECK(update_parse_release(str_cstr(g_test_release), STR("JooballinIDE.exe"), &r));
    CHECK(r.version == 57 && r.exe_asset == 1001 && r.exe_size == 4096 && r.manifest_asset == 1002);
    // A nested object's members never pass for an asset's.
    CHECK(update_parse_release(STR("{\"tag_name\":\"v3\",\"assets\":[{\"uploader\":{\"id\":5,\"name\":\"latest.txt\"}}]}"),
                               STR("JooballinIDE.exe"), &r));
    CHECK(r.version == 3 && r.manifest_asset == 0 && r.exe_asset == 0);
    CHECK(!update_parse_release(STR("{\"tag_name\":\"nightly\"}"), STR("JooballinIDE.exe"), &r));
    CHECK(!update_parse_release(STR("{\"tag_name\":\"v12\""), STR("JooballinIDE.exe"), &r));   // cut short
    CHECK(!update_parse_release(STR("{\"tag_name\":\"v12\"} trailing"), STR("JooballinIDE.exe"), &r));
    // Members of the root only; strings with escapes are not taken.
    char text[64];
    u32 length = 0;
    u64 n = 0;
    String token = STR("{\"x\":{\"access_token\":\"inner\"},\"access_token\":\"ghu_1\",\"interval\":5,\"esc\":\"a\\\"b\"}");
    CHECK(update_json_string(token, STR("access_token"), text, sizeof(text), &length));
    CHECK_STR(str_make(text, length), "ghu_1");
    CHECK(update_json_number(token, STR("interval"), &n) && n == 5);
    CHECK(!update_json_string(token, STR("esc"), text, sizeof(text), &length));
    CHECK(!update_json_string(token, STR("missing"), text, sizeof(text), &length));
    CHECK(!update_json_string(token, STR("access_token"), text, 4, &length));   // does not fit
    // Too deep is refused (no unbounded recursion).
    char deep[256];
    u32 d = 0;
    deep[d++] = '{';
    deep[d++] = '"';
    deep[d++] = 'a';
    deep[d++] = '"';
    deep[d++] = ':';
    for (u32 i = 0; i < 40; ++i) deep[d++] = '[';
    for (u32 i = 0; i < 40; ++i) deep[d++] = ']';
    deep[d++] = '}';
    CHECK(!update_json_string(str_make(deep, d), STR("a"), text, sizeof(text), &length));
}

static void test_update_http(void) {
    UpdateHttp h;
    CHECK(update_parse_http(STR("HTTP/2 200\r\netag: W/\"abc\"\r\ncontent-type: x\r\n\r\n{\"a\":1}"), &h));
    CHECK(h.status == 200 && h.etag == STR("W/\"abc\"") && h.body == STR("{\"a\":1}"));
    // A proxy's CONNECT answer and redirects come first; the last block counts.
    CHECK(update_parse_http(STR("HTTP/1.1 200 Connection established\r\n\r\nHTTP/1.1 302 Found\r\nLocation: x\r\n"
                                "ETag: \"old\"\r\n\r\nHTTP/2 200\r\n\r\nversion 1\n"), &h));
    CHECK(h.status == 200 && h.etag.len == 0 && h.body == STR("version 1\n"));
    CHECK(update_parse_http(STR("HTTP/1.1 304 Not Modified\r\n\r\n"), &h) && h.status == 304 && h.body.len == 0);
    CHECK(!update_parse_http(STR("HTTP/1.1 200 OK\r\nno end of headers"), &h));
    CHECK(!update_parse_http(STR("garbage"), &h));
    CHECK(!update_parse_http(STR("HTTP/1.1 2\r\n\r\n"), &h));
    CHECK(!update_parse_http(str_make("", 0), &h));
}

static void test_update_curl_config(void) {
    char out[UPDATE_CONFIG_CAPACITY];
    u32 length = 0;
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = STR("https://api.github.com/repos/o/r/releases/latest");
    r.token = STR("ghp_abc123");
    r.github_api = 1;
    r.etag = STR("W/\"tag\\x\"");
    CHECK(update_curl_config(&r, out, sizeof(out), &length));
    String config = str_make(out, length);
    CHECK(str_find(config, STR("url = \"https://api.github.com/repos/o/r/releases/latest\"\n"), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("header = \"Authorization: Bearer ghp_abc123\"\n"), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("header = \"If-None-Match: W/\\\"tag\\\\x\\\"\"\n"), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("proto = \"=https\""), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("include\n"), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("location-trusted"), 0) == INVALID_INDEX);
    CHECK(str_find(config, STR("location\n"), 0) == INVALID_INDEX);   // only when asked
    // Downloads follow redirects on https only and print just the status.
    r.follow = 1;
    r.output = STR("C:\\Users\\me\\JooballinIDE.exe.new");
    r.max_size = 4096;
    r.etag = str_make("", 0);
    CHECK(update_curl_config(&r, out, sizeof(out), &length));
    config = str_make(out, length);
    CHECK(str_find(config, STR("output = \"C:\\\\Users\\\\me\\\\JooballinIDE.exe.new\"\n"), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("proto-redir = \"=https\""), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("max-filesize = \"4096\""), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("write-out = \"%{http_code}\""), 0) != INVALID_INDEX);
    CHECK(str_find(config, STR("include\n"), 0) == INVALID_INDEX);
    // Nothing can add a line (a header or an option); refused requests
    // leave nothing behind.
    r.etag = STR("x\nheader = \"Evil: 1\"");
    CHECK(!update_curl_config(&r, out, sizeof(out), &length) && length == 0 && out[0] == 0);
    r.etag = str_make("", 0);
    r.token = STR("ghp_abc\nurl");
    CHECK(!update_curl_config(&r, out, sizeof(out), &length));
    r.token = STR("ghp_abc");
    r.url = STR("http://api.github.com/");
    CHECK(!update_curl_config(&r, out, sizeof(out), &length));
    r.url = STR("https://api.github.com/");
    CHECK(!update_curl_config(&r, out, 64, &length) && length == 0);   // does not fit
    CHECK(update_token_usable(STR("github_pat_11ABC_def")) && !update_token_usable(STR("a b")) &&
          !update_token_usable(str_make("", 0)));
    CHECK(update_repository_usable(STR("EricLeeFriedman/JooballinIDE")) && !update_repository_usable(STR("a/..")) &&
          !update_repository_usable(STR("a/b/c")) && !update_repository_usable(STR("/b")));
    CHECK(update_client_id_usable(STR("Iv23liAbC.def")) && !update_client_id_usable(STR("a&b")));
}

static void test_update_token_and_settings(void) {
    UpdateToken t;
    CHECK(update_token_parse(STR("token ghu_1\nrefresh ghr_2\nlogin octo-cat\njunk\n"), &t));
    CHECK_STR(str_make(t.token, t.token_len), "ghu_1");
    CHECK_STR(str_make(t.refresh, t.refresh_len), "ghr_2");
    CHECK_STR(str_make(t.login, t.login_len), "octo-cat");
    char text[1024];
    u32 n = update_token_format(&t, text, sizeof(text));
    UpdateToken back;
    CHECK(n && update_token_parse(str_make(text, n), &back) && memcmp(&back, &t, sizeof(t)) == 0);
    // A damaged token file is no token.
    CHECK(!update_token_parse(STR("token bad token\nlogin x\n"), &t) && t.token_len == 0 && t.login_len == 0);
    CHECK(!update_token_parse(STR("\x01\x02\xff"), &t));

    UpdateSettings s;
    update_settings_parse(str_make("", 0), &s);
    CHECK(s.frequency == UPDATE_FREQUENCY_HOURLY && s.trial == 0 && s.bad == 0 && !s.install_declined);
    update_settings_parse(STR("frequency minute\ntrial 7\nbad 6\ninstall-declined 1\n"), &s);
    CHECK(s.frequency == UPDATE_FREQUENCY_MINUTE && s.trial == 7 && s.bad == 6 && s.install_declined);
    n = update_settings_format(&s, text, sizeof(text));
    UpdateSettings again;
    update_settings_parse(str_make(text, n), &again);
    CHECK(n && memcmp(&again, &s, sizeof(s)) == 0);
    update_settings_parse(STR("frequency sometimes\ntrial x\n"), &s);
    CHECK(s.frequency == UPDATE_FREQUENCY_HOURLY && s.trial == 0);
    CHECK(update_frequency_interval_ms(UPDATE_FREQUENCY_MINUTE) == 60000 &&
          update_frequency_interval_ms(UPDATE_FREQUENCY_LAUNCH) == 0 && !update_frequency_on_launch(UPDATE_FREQUENCY_MANUAL));

    // The launch decision.
    update_settings_default(&s);
    CHECK(update_launch_action(5, &s, 0) == UPDATE_LAUNCH_NONE);
    CHECK(update_launch_action(5, &s, 1) == UPDATE_LAUNCH_TRIAL);
    s.trial = 5;
    CHECK(update_launch_action(5, &s, 1) == UPDATE_LAUNCH_ROLL_BACK);
    CHECK(update_launch_action(6, &s, 1) == UPDATE_LAUNCH_TRIAL);
    CHECK(update_launch_action(0, &s, 1) == UPDATE_LAUNCH_NONE);   // local builds never roll back
}

// Garbage through every parser: no crash, no read outside the text (the
// sanitizers check the second).
static void test_update_parsers_survive_garbage(void) {
    static char text[4096];
    u32 seed = 12345;
    static const char alphabet[] = "{}[]\":,\\ 0123456789-.eEtruefalsnHTP/\r\nvsizha256 abc";
    for (u32 round = 0; round < 2000; ++round) {
        u32 len = round % sizeof(text);
        for (u32 i = 0; i < len; ++i) {
            seed = seed * 1664525u + 1013904223u;
            text[i] = (round & 1) ? (char)(seed >> 24) : alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
        }
        String s = str_make(text, len);
        UpdateManifest m;
        UpdateRelease r;
        UpdateHttp h;
        UpdateToken t;
        UpdateSettings st;
        char out[64];
        u32 out_len = 0;
        u64 n = 0;
        update_parse_manifest(s, &m);
        update_parse_release(s, STR("JooballinIDE.exe"), &r);
        update_parse_http(s, &h);
        update_token_parse(s, &t);
        update_settings_parse(s, &st);
        update_json_string(s, STR("a"), out, sizeof(out), &out_len);
        update_json_number(s, STR("a"), &n);
    }
    CHECK(1);
}

// Stands in for curl: `--fake-curl DIR -q -K -` reads its configuration from
// standard input, appends it to DIR/log.txt and answers from files named by
// the url (without https://, every character but letters and digits as '_'):
//   KEY.txt   the whole answer (headers, then body)
//   KEY.304   with If-None-Match: "304 Not Modified" instead
//   KEY.body  for an `output` request: copied there, "200" printed
// A request whose bearer token is DIR/revoked's text gets a 401.
static String fake_curl_value(String line, String key) {
    if (!str_starts_with(line, key) || !str_starts_with(str_skip(line, key.len), STR(" = \""))) return str_make("", 0);
    String rest = str_skip(line, key.len + 4);
    return rest.len && rest.data[rest.len - 1] == '"' ? str_prefix(rest, rest.len - 1) : str_make("", 0);
}

static void fake_curl_unescape(String value, char* out, u32 capacity) {
    u32 n = 0;
    for (u32 i = 0; i < value.len && n + 1 < capacity; ++i) {
        if (value.data[i] == '\\' && i + 1 < value.len) ++i;
        out[n++] = value.data[i];
    }
    out[n] = 0;
}

static b32 fake_read_file(const char* path, char* out, u32 capacity, u32* length) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    *length = (u32)fread(out, 1, capacity, f);
    fclose(f);
    return 1;
}

static void fake_binary_stdio(void) {
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
}

static int fake_curl(int argc, char** argv) {
    if (argc < 6 || strcmp(argv[3], "-q") != 0 || strcmp(argv[4], "-K") != 0 || strcmp(argv[5], "-") != 0) return 2;
    fake_binary_stdio();
    static char config[65536];
    u32 got = (u32)fread(config, 1, sizeof(config) - 1, stdin);
    config[got] = 0;
    char path[4096];
    snprintf(path, sizeof(path), "%s/log.txt", argv[2]);
    FILE* log = fopen(path, "ab");
    if (log) {
        fwrite(config, 1, got, log);
        fputs("----\n", log);
        fclose(log);
    }
    char url[2048] = "", output[4096] = "", bearer[512] = "";
    b32 conditional = 0;
    String rest = str_make(config, got), line;
    while (str_next_token(&rest, '\n', &line)) {
        String v = fake_curl_value(line, STR("url"));
        if (v.len) fake_curl_unescape(v, url, sizeof(url));
        v = fake_curl_value(line, STR("output"));
        if (v.len) fake_curl_unescape(v, output, sizeof(output));
        v = fake_curl_value(line, STR("header"));
        if (str_starts_with(v, STR("If-None-Match:"))) conditional = 1;
        if (str_starts_with(v, STR("Authorization: Bearer "))) fake_curl_unescape(str_skip(v, 22), bearer, sizeof(bearer));
    }
    if (strncmp(url, "https://", 8) != 0) return 3;
    char key[2048];
    u32 k = 0;
    for (const char* c = url + 8; *c && k + 1 < sizeof(key); ++c) {
        b32 keep = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9');
        key[k++] = keep ? *c : '_';
    }
    key[k] = 0;
    static char answer[MB(1)];
    u32 length = 0;
    snprintf(path, sizeof(path), "%s/revoked", argv[2]);
    char revoked[512];
    u32 revoked_len = 0;
    if (bearer[0] && fake_read_file(path, revoked, sizeof(revoked), &revoked_len) &&
        str_make(bearer, (u32)strlen(bearer)) == str_trim(str_make(revoked, revoked_len))) {
        fputs(output[0] ? "401" : "HTTP/1.1 401 Unauthorized\r\n\r\n{}", stdout);
        return 0;
    }
    if (output[0]) {
        snprintf(path, sizeof(path), "%s/%s.body", argv[2], key);
        if (!fake_read_file(path, answer, sizeof(answer), &length)) {
            fputs("404", stdout);
            return 0;
        }
        FILE* out = fopen(output, "wb");
        if (!out) return 23;
        fwrite(answer, 1, length, out);
        fclose(out);
        fputs("200", stdout);
        return 0;
    }
    snprintf(path, sizeof(path), "%s/%s.304", argv[2], key);
    if (conditional && fake_read_file(path, answer, sizeof(answer), &length)) {
        fputs("HTTP/1.1 304 Not Modified\r\n\r\n", stdout);
        return 0;
    }
    snprintf(path, sizeof(path), "%s/%s.txt", argv[2], key);
    if (!fake_read_file(path, answer, sizeof(answer), &length)) {
        fputs("HTTP/1.1 404 Not Found\r\n\r\n{\"message\":\"Not Found\"}", stdout);
        return 0;
    }
    fwrite(answer, 1, length, stdout);
    return 0;
}

// Stands in for the IDE's token and shortcut helper (no encryption):
// `--fake-helper --token-read PATH`, `--token-write PATH` (the text on
// standard input) and `--shortcut TARGET LINK`.
static int fake_helper(int argc, char** argv) {
    fake_binary_stdio();
    static char text[65536];
    u32 length = 0;
    if (argc >= 4 && strcmp(argv[2], "--token-read") == 0) {
        if (!fake_read_file(argv[3], text, sizeof(text), &length)) return 2;
        if (length < 5 || memcmp(text, "FAKE\n", 5) != 0) return 1;
        fwrite(text + 5, 1, length - 5, stdout);
        return 0;
    }
    if (argc >= 4 && strcmp(argv[2], "--token-write") == 0) {
        length = (u32)fread(text, 1, sizeof(text), stdin);
        FILE* f = fopen(argv[3], "wb");
        if (!f) return 1;
        fputs("FAKE\n", f);
        fwrite(text, 1, length, f);
        fclose(f);
        return 0;
    }
    // The Jump List: `--jump-list LOG CODE REMOVED...` keeps its input in
    // LOG, prints each REMOVED as a line and exits with CODE.
    if (argc >= 5 && strcmp(argv[2], "--jump-list") == 0) {
        length = (u32)fread(text, 1, sizeof(text), stdin);
        FILE* f = fopen(argv[3], "wb");
        if (!f) return 1;
        fwrite(text, 1, length, f);
        fclose(f);
        for (int i = 5; i < argc; ++i) printf("%s\n", argv[i]);
        // A line without its end is not one.
        fputs("C:\\Unfinished.sln", stdout);
        fflush(stdout);
        return atoi(argv[4]);
    }
    if (argc >= 5 && strcmp(argv[2], "--shortcut") == 0) {
        FILE* f = fopen(argv[4], "wb");
        if (!f) return 1;
        fputs(argv[3], f);
        fclose(f);
        return 0;
    }
    return 4;
}

struct TestUpdate {
    char   root[1024];
    char   responses[1024];
    char   data[1024];
    char   exe[1024];
    char   install[1024];
    char   shortcut[1024];
    char   curl[4096];
    char   helper[4096];
    UpdateWorker worker;
    UpdateReport report;
    u32    version;
};

static void test_update_path(char* out, u32 capacity, const char* dir, const char* name) {
    snprintf(out, capacity, "%s%c%s", dir, PATH_SEP, name);
}

static b32 test_update_write(const char* dir, const char* name, const char* text, u32 length) {
    char path[2048];
    test_update_path(path, sizeof(path), dir, name);
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(text, 1, length, f);
    fclose(f);
    return 1;
}

static String test_update_read(Arena* arena, const char* path) {
    static char text[KB(64)];
    u32 length = 0;
    if (!fake_read_file(path, text, sizeof(text), &length)) return str_make("", 0);
    return str_copy(arena, str_make(text, length));
}

// Starts a worker (its memory is reused by the next one).
static b32 test_update_start(TestUpdate* t, Arena* arena, u32 version, const char* client_id) {
    arena_reset(arena);
    UpdateConfig c;
    memset(&c, 0, sizeof(c));
    c.version = version;
    c.repository = STR("octo/ide");
    c.client_id = str_cstr(client_id);
    c.curl = str_cstr(t->curl);
    c.helper = str_cstr(t->helper);
    c.exe = str_cstr(t->exe);
    c.exe_name = STR("JooballinIDE.exe");
    c.data_dir = str_cstr(t->data);
    c.install_dir = str_cstr(t->install);
    c.shortcut = str_cstr(t->shortcut);
    c.api = STR("https://api.test");
    c.web = STR("https://web.test");
    t->version = 0;
    memset(&t->report, 0, sizeof(t->report));
    if (!update_worker_init(&t->worker, arena, &c, 0, 0)) return 0;
    // The settings and the token are read first.
    for (u32 i = 0; i < 3000; ++i) {
        update_worker_take(&t->worker, &t->version, &t->report);
        if (t->report.status != UPDATE_STATUS_STARTING) return 1;
        platform_sleep_ms(10);
    }
    return 0;
}

// Waits until `ops` ops have finished (and the report says so).
static b32 test_update_ops(TestUpdate* t, u32 ops) {
    for (u32 i = 0; i < 3000; ++i) {
        update_worker_take(&t->worker, &t->version, &t->report);
        if (t->report.op_count >= ops) return 1;
        platform_sleep_ms(10);
    }
    return 0;
}

static String test_update_file(Arena* arena, const char* dir, const char* name) {
    char path[2048];
    test_update_path(path, sizeof(path), dir, name);
    return test_update_read(arena, path);
}

static void test_update_worker(void) {
    if (g_self.len == 0) return;
    static u8 scratch_block[KB(256)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    static u8 block[MB(2)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "update test");
    static u8 worker_block[KB(512)];
    Arena workers;
    arena_init(&workers, worker_block, sizeof(worker_block), "update worker");
    static TestUpdate t;
    memset(&t, 0, sizeof(t));
    char name[128];
    snprintf(name, sizeof(name), "jooballin_update_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(name));
    String root = platform_absolute_path(&arena, &scratch, str_cstr(name));
    snprintf(t.root, sizeof(t.root), "%.*s", (int)root.len, root.data);
    test_update_path(t.responses, sizeof(t.responses), t.root, "responses");
    test_update_path(t.data, sizeof(t.data), t.root, "data");
    char app[1024];
    test_update_path(app, sizeof(app), t.root, "app");
    test_update_path(t.exe, sizeof(t.exe), app, "JooballinIDE.exe");
    char programs[1024];
    test_update_path(programs, sizeof(programs), t.root, "Programs");
    test_update_path(t.install, sizeof(t.install), programs, "JooballinIDE");
    test_update_path(t.shortcut, sizeof(t.shortcut), t.root, "Jooballin IDE.lnk");
    CHECK(test_make_directory(t.responses) && test_make_directory(t.data) && test_make_directory(app));
    u32 length = 0;
    CHECK(platform_append_argument(t.curl, &length, sizeof(t.curl), g_self));
    CHECK(platform_append_argument(t.curl, &length, sizeof(t.curl), STR("--fake-curl")));
    CHECK(platform_append_argument(t.curl, &length, sizeof(t.curl), str_cstr(t.responses)));
    length = 0;
    CHECK(platform_append_argument(t.helper, &length, sizeof(t.helper), g_self));
    CHECK(platform_append_argument(t.helper, &length, sizeof(t.helper), STR("--fake-helper")));

    // Release 5: the exe, its latest.txt (behind a redirect, as GitHub does).
    const char* old_build = "old build 3\n";
    const char* new_build = "new build 5: 0123456789abcdef\n";
    CHECK(test_update_write(app, "JooballinIDE.exe", old_build, (u32)strlen(old_build)));
    u8 digest[SHA256_DIGEST_SIZE];
    Sha256 sha;
    sha256_begin(&sha);
    sha256_feed(&sha, new_build, strlen(new_build));
    sha256_end(&sha, digest);
    char hex[SHA256_HEX_SIZE + 1];
    sha256_hex(digest, hex);
    hex[SHA256_HEX_SIZE] = 0;
    char text[4096];
    int n = snprintf(text, sizeof(text), "HTTP/1.1 200 OK\r\nETag: W/\"r5\"\r\n\r\n{\"tag_name\":\"v5\",\"assets\":["
                     "{\"id\":11,\"name\":\"JooballinIDE.exe\",\"size\":%u,\"uploader\":{\"id\":1}},"
                     "{\"id\":12,\"name\":\"latest.txt\",\"size\":100}],\"body\":\"\"}",
                     (unsigned)strlen(new_build));
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_latest.txt", text, (u32)n));
    n = snprintf(text, sizeof(text), "HTTP/1.1 302 Found\r\nLocation: https://objects.test/x\r\n\r\nHTTP/2 200\r\n\r\n"
                 "version 5\ncommit abcdef\nsize %u\nsha256 %s\n", (unsigned)strlen(new_build), hex);
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_assets_12.txt", text, (u32)n));
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_assets_11.body", new_build,
                            (u32)strlen(new_build)));
    const char* user = "HTTP/2 200\r\n\r\n{\"login\":\"octo\",\"id\":1}";
    CHECK(test_update_write(t.responses, "api_test_user.txt", user, (u32)strlen(user)));

    // Signed out at first: nothing is checked.
    CHECK(test_update_start(&t, &workers, 3, ""));
    CHECK(t.report.status == UPDATE_STATUS_SIGNED_OUT && !t.report.signed_in && !t.report.device_flow);
    CHECK(t.report.offer_install && !t.report.installed);
    CHECK(update_worker_post(&t.worker, UPDATE_OP_SET_TOKEN, STR("not a token!")));
    CHECK(test_update_ops(&t, 1) && !t.report.signed_in && t.report.message[0]);

    // Signing in with a token checks it, keeps it (through the helper) and
    // updates: the new build is in place, the old one is .old.
    CHECK(update_worker_post(&t.worker, UPDATE_OP_SET_TOKEN, STR("ghp_TestToken123")));
    CHECK(test_update_ops(&t, 2));
    CHECK(t.report.signed_in && str_cstr(t.report.login) == STR("octo"));
    CHECK(t.report.status == UPDATE_STATUS_READY && t.report.ready == 5 && t.report.latest == 5);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe") == str_cstr(new_build));
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.old") == str_cstr(old_build));
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.new").len == 0);
    String stored = test_update_file(&arena, t.data, "github-token.bin");
    CHECK(str_starts_with(stored, STR("FAKE\ntoken ghp_TestToken123\n")));
    CHECK(str_find(stored, STR("login octo"), 0) != INVALID_INDEX);
    String log = test_update_file(&arena, t.responses, "log.txt");
    CHECK(str_find(log, STR("header = \"Authorization: Bearer ghp_TestToken123\""), 0) != INVALID_INDEX);
    CHECK(str_find(log, STR("max-filesize"), 0) != INVALID_INDEX);

    // Checking again sends the ETag; "304 Not Modified" changes nothing.
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_latest.304", "", 0));
    CHECK(update_worker_post(&t.worker, UPDATE_OP_CHECK, str_make("", 0)));
    CHECK(test_update_ops(&t, 3) && t.report.status == UPDATE_STATUS_READY && t.report.ready == 5);
    log = test_update_file(&arena, t.responses, "log.txt");
    CHECK(str_find(log, STR("header = \"If-None-Match: W/\\\"r5\\\"\""), 0) != INVALID_INDEX);
    CHECK(update_worker_post(&t.worker, UPDATE_OP_FREQUENCY, STR("1")));
    CHECK(test_update_ops(&t, 4) && t.report.frequency == UPDATE_FREQUENCY_LAUNCH);
    CHECK(str_find(test_update_file(&arena, t.data, "update.txt"), STR("frequency launch"), 0) != INVALID_INDEX);
    CHECK(!update_worker_post(&t.worker, UPDATE_OP_FREQUENCY, STR("9")));
    update_worker_shutdown(&t.worker);

    // Version 5's first launch is a trial. A launch that finds its own trial
    // (it never drew a frame) puts version 3 back and never takes 5 again.
    CHECK(update_launch(&scratch, str_cstr(t.exe), str_cstr(t.data), 5) == UPDATE_LAUNCH_TRIAL);
    UpdateSettings settings;
    update_settings_load(&scratch, str_cstr(t.data), &settings);
    CHECK(settings.trial == 5);
    CHECK(update_launch(&scratch, str_cstr(t.exe), str_cstr(t.data), 5) == UPDATE_LAUNCH_ROLL_BACK);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe") == str_cstr(old_build));
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.bad") == str_cstr(new_build));
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.old").len == 0);
    update_settings_load(&scratch, str_cstr(t.data), &settings);
    CHECK(settings.trial == 0 && settings.bad == 5 && settings.frequency == UPDATE_FREQUENCY_LAUNCH);
    CHECK(update_launch(&scratch, str_cstr(t.exe), str_cstr(t.data), 3) == UPDATE_LAUNCH_NONE);

    // Back on 3: the token is read at start, the launch check finds 5,
    // which did not start, and leaves it.
    char not_modified[2048];
    test_update_path(not_modified, sizeof(not_modified), t.responses, "api_test_repos_octo_ide_releases_latest.304");
    platform_delete_file(&scratch, str_cstr(not_modified));
    CHECK(test_update_start(&t, &workers, 3, ""));
    CHECK(t.report.signed_in && str_cstr(t.report.login) == STR("octo"));
    for (u32 i = 0; i < 3000 && t.report.latest != 5; ++i) {
        platform_sleep_ms(10);
        update_worker_take(&t.worker, &t.version, &t.report);
    }
    CHECK(t.report.latest == 5 && t.report.status == UPDATE_STATUS_IDLE && t.report.ready == 0);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe") == str_cstr(old_build));

    // A download that does not match latest.txt is deleted, never applied.
    settings.bad = 0;
    CHECK(update_settings_save(&scratch, str_cstr(t.data), &settings));
    update_worker_shutdown(&t.worker);
    const char* tampered = "new build 5: 0123456789abcdeX\n";
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_assets_11.body", tampered,
                            (u32)strlen(tampered)));
    CHECK(test_update_start(&t, &workers, 3, ""));
    for (u32 i = 0; i < 3000 && t.report.status != UPDATE_STATUS_FAILED; ++i) {
        platform_sleep_ms(10);
        update_worker_take(&t.worker, &t.version, &t.report);
    }
    CHECK(t.report.status == UPDATE_STATUS_FAILED && t.report.ready == 0);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe") == str_cstr(old_build));
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.new").len == 0);

    // Installing copies the running exe to the install folder and makes
    // the Start menu shortcut; restart then runs the installed copy.
    CHECK(update_worker_post(&t.worker, UPDATE_OP_INSTALL, str_make("", 0)));
    CHECK(test_update_ops(&t, 1));
    CHECK(t.report.install_done && !t.report.offer_install);
    CHECK(test_update_file(&arena, t.install, "JooballinIDE.exe") == str_cstr(old_build));
    char installed[2048];
    test_update_path(installed, sizeof(installed), t.install, "JooballinIDE.exe");
    CHECK(test_update_read(&arena, t.shortcut) == str_cstr(installed));
    CHECK(update_worker_post(&t.worker, UPDATE_OP_DECLINE_INSTALL, str_make("", 0)));
    CHECK(test_update_ops(&t, 2));
    CHECK(str_find(test_update_file(&arena, t.data, "update.txt"), STR("install-declined 1"), 0) != INVALID_INDEX);

    // Signing out forgets the token and its file.
    CHECK(update_worker_post(&t.worker, UPDATE_OP_SIGN_OUT, str_make("", 0)));
    CHECK(test_update_ops(&t, 3) && !t.report.signed_in && t.report.status == UPDATE_STATUS_SIGNED_OUT);
    CHECK(test_update_file(&arena, t.data, "github-token.bin").len == 0);
    update_worker_shutdown(&t.worker);

    // The device flow: the code to enter is shown, then the token GitHub
    // grants (with its refresh token) is kept.
    CHECK(test_update_write(t.responses, "api_test_repos_octo_ide_releases_assets_11.body", new_build,
                            (u32)strlen(new_build)));
    const char* device = "HTTP/2 200\r\n\r\n{\"device_code\":\"dc_123\",\"user_code\":\"ABCD-1234\","
                         "\"verification_uri\":\"https://github.com/login/device\",\"expires_in\":900,\"interval\":1}";
    CHECK(test_update_write(t.responses, "web_test_login_device_code.txt", device, (u32)strlen(device)));
    const char* granted = "HTTP/2 200\r\n\r\n{\"access_token\":\"ghu_granted\",\"token_type\":\"bearer\","
                          "\"refresh_token\":\"ghr_refresh\",\"expires_in\":28800}";
    CHECK(test_update_write(t.responses, "web_test_login_oauth_access_token.txt", granted, (u32)strlen(granted)));
    CHECK(test_update_start(&t, &workers, 0, "Iv1.test"));   // a local build: signs in, never downloads
    CHECK(t.report.device_flow && !t.report.signed_in && !t.report.offer_install);
    CHECK(update_worker_post(&t.worker, UPDATE_OP_DEVICE_START, str_make("", 0)));
    CHECK(test_update_ops(&t, 1));
    CHECK(t.report.status == UPDATE_STATUS_SIGNING_IN && str_cstr(t.report.user_code) == STR("ABCD-1234"));
    for (u32 i = 0; i < 3000 && !t.report.signed_in; ++i) {
        platform_sleep_ms(10);
        update_worker_take(&t.worker, &t.version, &t.report);
    }
    CHECK(t.report.signed_in && !t.report.user_code[0]);
    for (u32 i = 0; i < 3000 && t.report.latest != 5; ++i) {
        platform_sleep_ms(10);
        update_worker_take(&t.worker, &t.version, &t.report);
    }
    CHECK(t.report.latest == 5 && t.report.ready == 0 && t.report.status == UPDATE_STATUS_IDLE);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe") == str_cstr(old_build));
    stored = test_update_file(&arena, t.data, "github-token.bin");
    CHECK(str_find(stored, STR("token ghu_granted\nrefresh ghr_refresh\n"), 0) != INVALID_INDEX);
    log = test_update_file(&arena, t.responses, "log.txt");
    CHECK(str_find(log, STR("data = \"client_id=Iv1.test&device_code=dc_123&grant_type="), 0) != INVALID_INDEX);

    // An expired token is refreshed once on a 401, and the new one kept.
    const char* refreshed = "HTTP/2 200\r\n\r\n{\"access_token\":\"ghu_fresh\",\"refresh_token\":\"ghr_fresh\"}";
    CHECK(test_update_write(t.responses, "web_test_login_oauth_access_token.txt", refreshed, (u32)strlen(refreshed)));
    CHECK(test_update_write(t.responses, "revoked", "ghu_granted", 11));
    CHECK(update_worker_post(&t.worker, UPDATE_OP_CHECK, str_make("", 0)));
    CHECK(test_update_ops(&t, 2) && t.report.signed_in && t.report.latest == 5);
    stored = test_update_file(&arena, t.data, "github-token.bin");
    CHECK(str_find(stored, STR("token ghu_fresh\nrefresh ghr_fresh\n"), 0) != INVALID_INDEX);
    // When that fails too, the user is asked to sign in again.
    CHECK(test_update_write(t.responses, "revoked", "ghu_fresh", 9));
    const char* refused = "HTTP/2 200\r\n\r\n{\"error\":\"bad_refresh_token\"}";
    CHECK(test_update_write(t.responses, "web_test_login_oauth_access_token.txt", refused, (u32)strlen(refused)));
    CHECK(update_worker_post(&t.worker, UPDATE_OP_CHECK, str_make("", 0)));
    CHECK(test_update_ops(&t, 3) && !t.report.signed_in && t.report.status == UPDATE_STATUS_SIGNED_OUT);
    update_worker_shutdown(&t.worker);

    // A build that started deletes what the previous update left.
    CHECK(test_update_write(app, "JooballinIDE.exe.old", old_build, (u32)strlen(old_build)));
    settings.trial = 7;
    CHECK(update_settings_save(&scratch, str_cstr(t.data), &settings));
    CHECK(test_update_start(&t, &workers, 7, ""));
    CHECK(update_worker_post(&t.worker, UPDATE_OP_STARTED, str_make("", 0)));
    CHECK(test_update_ops(&t, 1));
    update_settings_load(&scratch, str_cstr(t.data), &settings);
    CHECK(settings.trial == 0);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.old").len == 0);
    CHECK(test_update_file(&arena, app, "JooballinIDE.exe.bad").len == 0);
    update_worker_shutdown(&t.worker);

    test_remove_tree(&scratch, root);
}

// ---------------------------------------------------------------------------
// Opened folders (Visual Studio's Open Folder) and their CMake targets.

// Makes `dir`/`rel` and the folders above it inside `dir`.
static void folder_test_dirs(const char* dir, const char* rel) {
    char path[512];
    test_make_directory(dir);
    int n = snprintf(path, sizeof(path), "%s/%s", dir, rel);
    if (n <= 0 || (u32)n >= sizeof(path)) return;
    for (u32 i = (u32)strlen(dir) + 1; i <= (u32)n; ++i) {
        if (path[i] != '/' && path[i] != 0) continue;
        char keep = path[i];
        path[i] = 0;
        test_make_directory(path);
        path[i] = keep;
    }
}

static u32 folder_test_child(Tree* tree, u32 parent, const char* label) {
    return tree_find_child(tree, parent, str_cstr(label));
}

// A folder opens like a solution: its directories and files make the tree,
// hidden entries and CMake build trees are left out, and its path keeps a
// trailing separator so everything kept by path knows it is a folder.
static void test_folder_view(void) {
    char dir[160];
    snprintf(dir, sizeof(dir), "jooballin folder test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    folder_test_dirs(dir, "src/core");
    folder_test_dirs(dir, "docs");
    folder_test_dirs(dir, "empty");
    folder_test_dirs(dir, ".git");
    folder_test_dirs(dir, "out/build/x64-Debug/CMakeFiles");
    CHECK(write_test_file(dir, "README.md", "# Game\n"));
    CHECK(write_test_file(dir, "file10.txt", "x"));
    CHECK(write_test_file(dir, "file2.txt", "x"));
    CHECK(write_test_file(dir, ".clang-format", "x"));
    CHECK(write_test_file(dir, ".git/HEAD", "ref: refs/heads/main\n"));
    CHECK(write_test_file(dir, "src/main.cpp", "int main() { return 0; }\n"));
    CHECK(write_test_file(dir, "src/core/widget.h", "struct Widget {};\n"));
    CHECK(write_test_file(dir, "docs/guide.md", "guide\n"));
    CHECK(write_test_file(dir, "out/build/x64-Debug/CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Debug\n"));
    CHECK(write_test_file(dir, "out/build/x64-Debug/build.ninja", "rule cc\n"));

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char path[256];
    for (u32 pass = 0; pass < 2; ++pass) {
        // With and without the trailing separator.
        snprintf(path, sizeof(path), pass == 0 ? "%s" PATH_SEP_STR : "%s", dir);
        memory_reset_solution(&memory);
        static Solution sol;
        CHECK(solution_load(&memory, str_cstr(path), test_capacity(), &sol));
        CHECK(sol.format == SOLUTION_FORMAT_FOLDER);
        CHECK(solution_path_is_folder(sol.path));
        CHECK(sol.name == str_cstr(dir));
        CHECK(!solution_path_is_folder(sol.dir) && path_file_name(sol.dir) == str_cstr(dir));
        CHECK(sol.project_count == 1 && sol.projects[0].kind == PROJECT_KIND_FOLDER);
        CHECK(sol.config_count == 0 && !sol.truncated);
        // No CMakeLists.txt: nothing to build.
        BuildSelection selection = {};
        build_selection_default(&sol, &selection);
        CHECK(selection.project == INVALID_INDEX && !build_project_buildable(&sol, 0));

        static Tree tree;
        CHECK(tree_build(&tree, &sol, &memory));
        CHECK(tree.count > 0 && tree.nodes[0].kind == NODE_SOLUTION && tree.nodes[0].label == str_cstr(dir));
        // The root stands for the folder itself, not a file.
        CHECK(tree_node_path(&tree, &sol, 0) == sol.dir);
        u32 src = folder_test_child(&tree, 0, "src");
        u32 core = src != INVALID_INDEX ? folder_test_child(&tree, src, "core") : INVALID_INDEX;
        u32 widget = core != INVALID_INDEX ? folder_test_child(&tree, core, "widget.h") : INVALID_INDEX;
        CHECK(src != INVALID_INDEX && tree.nodes[src].kind == NODE_FOLDER);
        CHECK(widget != INVALID_INDEX && tree.nodes[widget].kind == NODE_FILE);
        if (widget != INVALID_INDEX) {
            String file = tree_node_path(&tree, &sol, widget);
            CHECK(path_is_absolute(file) && str_ends_with_nocase(file, STR("core" PATH_SEP_STR "widget.h")));
            PlatformFileInfo info;
            memset(&info, 0, sizeof(info));
            CHECK(platform_file_info(&memory.scratch, file, &info) && info.size == 18);
            CHECK(sol.items[tree.nodes[widget].ref].item_type == STR("ClInclude"));
        }
        u32 main_cpp = src != INVALID_INDEX ? folder_test_child(&tree, src, "main.cpp") : INVALID_INDEX;
        CHECK(main_cpp != INVALID_INDEX && sol.items[tree.nodes[main_cpp].ref].item_type == STR("ClCompile"));
        // Empty folders show too.
        u32 empty = folder_test_child(&tree, 0, "empty");
        CHECK(empty != INVALID_INDEX && tree.nodes[empty].child_count == 0);
        // Hidden entries and CMake build trees are not listed.
        CHECK(folder_test_child(&tree, 0, ".git") == INVALID_INDEX);
        CHECK(folder_test_child(&tree, 0, ".clang-format") == INVALID_INDEX);
        u32 out = folder_test_child(&tree, 0, "out");
        u32 build = out != INVALID_INDEX ? folder_test_child(&tree, out, "build") : INVALID_INDEX;
        CHECK(build != INVALID_INDEX && tree.nodes[build].child_count == 0);
        // Sorted like the Solution Explorer: folders first, then files in
        // natural order.
        u32 first = tree.nodes[0].first_child;
        CHECK(first != INVALID_INDEX && tree.nodes[first].kind == NODE_FOLDER);
        u32 f2 = folder_test_child(&tree, 0, "file2.txt"), f10 = folder_test_child(&tree, 0, "file10.txt");
        CHECK(f2 != INVALID_INDEX && f10 != INVALID_INDEX && tree.nodes[f2].next_sibling == f10);
        CHECK(tree.file_count == 6);

        // Its own files live in the folder's .jooballin.
        String settings = build_settings_path(&memory.scratch, &sol);
        String expected = str_concat3(&memory.scratch, sol.dir, STR(PATH_SEP_STR ".jooballin" PATH_SEP_STR),
                                      str_cstr(dir));
        CHECK(settings == str_concat(&memory.scratch, expected, STR(".build")));
        CHECK(session_file_path(&memory.scratch, sol.path) == str_concat(&memory.scratch, expected, STR(".tabs")));
    }

    // A folder that does not exist does not load.
    snprintf(path, sizeof(path), "%s" PATH_SEP_STR "missing" PATH_SEP_STR, dir);
    memory_reset_solution(&memory);
    static Solution missing;
    CHECK(!solution_load(&memory, str_cstr(path), test_capacity(), &missing));

    // A folder with more files than fit shows what fit and says so.
    memory_reset_solution(&memory);
    SolutionCapacity small = test_capacity();
    small.items = 3;
    static Solution partial;
    CHECK(solution_load(&memory, str_cstr(dir), small, &partial));
    CHECK(partial.truncated && partial.item_count == 3 && partial.diagnostic_count > 0);

    test_remove_tree(&memory.scratch, str_cstr(dir));
    memory_shutdown(&memory);
}

static u32 cmake_test_target(const Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].kind == PROJECT_KIND_CMAKE && sol->projects[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

// A CMakeLists.txt in the folder gives the toolbar its targets and CMake's
// configurations; Build runs CMake on them.
static void test_folder_cmake_targets(void) {
    char dir[160];
    snprintf(dir, sizeof(dir), "jooballin cmake test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    folder_test_dirs(dir, "engine");
    folder_test_dirs(dir, "tools/packer");
    CHECK(write_test_file(dir, "CMakeLists.txt",
                          "cmake_minimum_required(VERSION 3.20)\n"
                          "#[[ a bracket comment: add_executable(not_a_target x.c) ]]\n"
                          "project(Game LANGUAGES CXX)  # the game\n"
                          "set(ENGINE engine_core)\n"
                          "set(SUFFIX \"_tests\")\n"
                          "add_subdirectory(engine)\n"
                          "add_subdirectory(tools/packer)\n"
                          "add_subdirectory(missing)\n"
                          "function(add_tool name)\n"
                          "  add_executable(${name} tool.cpp)\n"
                          "endfunction()\n"
                          "if(WIN32)\n"
                          "  add_executable(${PROJECT_NAME} WIN32 main.cpp)\n"
                          "else()\n"
                          "  add_executable(${PROJECT_NAME} main.cpp)\n"
                          "endif()\n"
                          "add_executable(${PROJECT_NAME}${SUFFIX} tests.cpp)\n"
                          "add_executable(${UNKNOWN_NAME} x.cpp)\n"
                          "add_executable(Game::alias ALIAS ${PROJECT_NAME})\n"
                          "add_library(imported SHARED IMPORTED)\n"
                          "add_library(headers INTERFACE)\n"
                          "add_custom_target(shaders COMMAND echo \"(not a target)\")\n"
                          "add_executable([[bracketed]] b.cpp)\n"));
    CHECK(write_test_file(dir, "engine/CMakeLists.txt",
                          "add_library(${ENGINE} STATIC\n    renderer.cpp\n    audio.cpp)\n"
                          "set(ENGINE changed_in_engine)\n"));
    CHECK(write_test_file(dir, "tools/packer/CMakeLists.txt",
                          "project(Packer)\nadd_executable(${PROJECT_NAME} packer.cpp)\n"
                          "add_library(${ENGINE}_extra ${CMAKE_CURRENT_SOURCE_DIR}/extra.cpp)\n"));

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    static Solution sol;
    CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
    CHECK(sol.format == SOLUTION_FORMAT_FOLDER && sol.projects[0].kind == PROJECT_KIND_FOLDER);
    u32 game = cmake_test_target(&sol, "Game");
    u32 tests = cmake_test_target(&sol, "Game_tests");
    u32 engine = cmake_test_target(&sol, "engine_core");
    u32 packer = cmake_test_target(&sol, "Packer");
    u32 extra = cmake_test_target(&sol, "engine_core_extra");   // the parent's ENGINE, not the sibling's
    u32 shaders = cmake_test_target(&sol, "shaders");
    u32 bracketed = cmake_test_target(&sol, "bracketed");
    CHECK(game != INVALID_INDEX && tests != INVALID_INDEX && engine != INVALID_INDEX && packer != INVALID_INDEX &&
          extra != INVALID_INDEX && shaders != INVALID_INDEX && bracketed != INVALID_INDEX);
    // Declared in both branches of an if: one target. Functions, unknown
    // names, aliases, imported and interface libraries are not targets.
    u32 cmake_targets = 0;
    for (u32 i = 0; i < sol.project_count; ++i) cmake_targets += sol.projects[i].kind == PROJECT_KIND_CMAKE ? 1 : 0;
    CHECK(cmake_targets == 7 && sol.cmake_target_count == 7);
    CHECK(cmake_test_target(&sol, "not_a_target") == INVALID_INDEX);
    CHECK(cmake_test_target(&sol, "changed_in_engine") == INVALID_INDEX);
    if (game != INVALID_INDEX && engine != INVALID_INDEX && packer != INVALID_INDEX) {
        CHECK((sol.projects[game].flags & PROJECT_FLAG_PROGRAM) && !(sol.projects[engine].flags & PROJECT_FLAG_PROGRAM));
        CHECK(build_project_buildable(&sol, game) && build_project_buildable(&sol, engine));
        CHECK(path_file_name(sol.projects[packer].abs_path) == STR("CMakeLists.txt"));
        CHECK(path_file_name(sol.projects[packer].dir) == STR("packer"));
    }
    CHECK(!build_project_buildable(&sol, 0));   // the folder itself
    // The missing subdirectory is a warning, not a failure.
    CHECK(sol.diagnostic_count >= 1);
    // CMake's configurations, on x64.
    CHECK(sol.config_count == 4 && sol.configs[0].configuration == STR("Debug") &&
          sol.configs[1].configuration == STR("Release") && sol.configs[0].platform == STR("x64"));

    // The startup item: the target named like the folder, else the first
    // program the top CMakeLists.txt declares (not Packer, in a
    // subdirectory, declared before it); Debug.
    BuildSelection selection = {};
    build_selection_default(&sol, &selection);
    CHECK(selection.project == game);
    CHECK(selection.config == build_find_config(&sol, STR("Debug"), STR("x64")));
    // The toolbar lists every target by name.
    u32 list[32];
    CHECK(build_projects(&sol, list, ARRAY_COUNT(list)) == 7);

    // Build: the target in its configuration's own build tree.
    static BuildRequest request;
    u32 release = build_find_config(&sol, STR("Release"), STR("x64"));
    CHECK(build_request_init(&request, &sol, packer, release, BUILD_ACTION_BUILD));
    CHECK(request.kind == PROJECT_KIND_CMAKE && str_cstr(request.project_name) == STR("Packer"));
    CHECK(str_cstr(request.source_dir) == sol.dir);
    String expected_tree = str_concat(&memory.scratch, sol.dir,
                                      STR(PATH_SEP_STR "out" PATH_SEP_STR "build" PATH_SEP_STR "jooballin-x64-Release"));
    CHECK(str_cstr(request.build_dir) == expected_tree);
    char line[4096];
    u32 length = 0;
    CHECK(build_cmake_arguments(&request, BUILD_CMAKE_BUILD, 0, line, &length, sizeof(line)));
    char expected[4096];
    u32 expected_length = 0;
    const char* build_args[] = { "--build", request.build_dir, "--config", "Release", "--target", "Packer", "--parallel" };
    for (u32 i = 0; i < ARRAY_COUNT(build_args); ++i) {
        CHECK(platform_append_argument(expected, &expected_length, sizeof(expected), str_cstr(build_args[i])));
    }
    CHECK(str_make(line, length) == str_make(expected, expected_length));
    length = 0;
    CHECK(build_cmake_arguments(&request, BUILD_CMAKE_CONFIGURE, 1, line, &length, sizeof(line)));
    expected_length = 0;
    const char* configure_args[] = { "-S", request.source_dir, "-B", request.build_dir, "-DCMAKE_BUILD_TYPE=Release",
                                     "-A", "x64" };
    for (u32 i = 0; i < ARRAY_COUNT(configure_args); ++i) {
        CHECK(platform_append_argument(expected, &expected_length, sizeof(expected), str_cstr(configure_args[i])));
    }
    CHECK(str_make(line, length) == str_make(expected, expected_length));
    // Without the platform switch (an existing build tree, CMAKE_GENERATOR).
    length = 0;
    CHECK(build_cmake_arguments(&request, BUILD_CMAKE_CONFIGURE, 0, line, &length, sizeof(line)));
    CHECK(str_find(str_make(line, length), STR("-A"), 0) == INVALID_INDEX);
    // Rebuild cleans first; Clean runs the clean target.
    request.action = BUILD_ACTION_REBUILD;
    length = 0;
    CHECK(build_cmake_arguments(&request, BUILD_CMAKE_BUILD, 0, line, &length, sizeof(line)));
    CHECK(str_find(str_make(line, length), STR("--clean-first"), 0) != INVALID_INDEX);
    request.action = BUILD_ACTION_CLEAN;
    length = 0;
    CHECK(build_cmake_arguments(&request, BUILD_CMAKE_BUILD, 0, line, &length, sizeof(line)));
    expected_length = 0;
    const char* clean_args[] = { "--build", request.build_dir, "--config", "Release", "--target", "clean" };
    for (u32 i = 0; i < ARRAY_COUNT(clean_args); ++i) {
        CHECK(platform_append_argument(expected, &expected_length, sizeof(expected), str_cstr(clean_args[i])));
    }
    CHECK(str_make(line, length) == str_make(expected, expected_length));
    length = 0;
    CHECK(!build_cmake_arguments(&request, BUILD_CMAKE_BUILD, 0, line, &length, 8));   // does not fit
    CHECK(length == 0);

    // The toolbar's choices are kept per folder.
    selection.project = packer;
    selection.config = release;
    CHECK(build_selection_save(&sol, &memory.scratch, &selection));
    BuildSelection loaded = {};
    build_selection_load(&sol, &memory.scratch, &loaded);
    CHECK(loaded.project == packer && loaded.config == release);

    // The tree is the folder view: the targets are the toolbar's.
    static Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    CHECK(folder_test_child(&tree, 0, "CMakeLists.txt") != INVALID_INDEX);
    for (u32 i = 0; i < tree.count; ++i) CHECK(tree.nodes[i].kind != NODE_PROJECT);

    test_remove_tree(&memory.scratch, str_cstr(dir));
    memory_shutdown(&memory);
}

// Damaged or hostile CMake files never crash the load or read out of bounds.
static void test_folder_cmake_hostile(void) {
    char dir[160];
    snprintf(dir, sizeof(dir), "jooballin cmake hostile %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    static const char* const texts[] = {
        "add_executable(",
        "add_executable(\"unterminated",
        "add_executable([==[ never closed",
        "#[[ never closed",
        "add_executable(${a${b${c${d${e${f${g${h${i${j}}}}}}}}}} x.c)",
        "set(a ${a}${a}${a}${a})\nset(a ${a}${a}${a}${a})\nadd_executable(${a} x.c)",
        "add_executable(${ x.c)",
        "add_executable(\\",
        "))))(((( add_library x",
        "add_subdirectory(.)\nadd_executable(loop x.c)",
        "function(f)\nfunction(g)\nendfunction()\nadd_executable(inside x.c)\nendfunction()\nadd_executable(after x.c)",
        ("\xEF\xBB\xBF" "add_executable(bom x.c)"),
        "add_executable(a;b x.c)",
    };
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    for (u32 t = 0; t < ARRAY_COUNT(texts); ++t) {
        CHECK(write_test_file(dir, "CMakeLists.txt", texts[t]));
        memory_reset_solution(&memory);
        static Solution sol;
        CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
        CHECK(sol.format == SOLUTION_FORMAT_FOLDER);
        static Tree tree;
        CHECK(tree_build(&tree, &sol, &memory));
        if (t == 9) CHECK(cmake_test_target(&sol, "loop") != INVALID_INDEX);   // the nesting limit ends the loop
        if (t == 10) {
            CHECK(cmake_test_target(&sol, "inside") == INVALID_INDEX);
            CHECK(cmake_test_target(&sol, "after") != INVALID_INDEX);
        }
        if (t == 11) CHECK(cmake_test_target(&sol, "bom") != INVALID_INDEX);
        if (t == 12) CHECK(cmake_test_target(&sol, "a") != INVALID_INDEX);
    }
    // Values that double with every set() would fill memory: past a length
    // (and a total) they are not known, the arena is never full and the
    // targets after them are still read.
    {
        static char chain[16384];
        u32 n = (u32)snprintf(chain, sizeof(chain), "set(V0 0123456789abcdef)\n");
        for (u32 i = 1; i <= 60 && n + 64 < sizeof(chain); ++i) {
            n += (u32)snprintf(chain + n, sizeof(chain) - n, "set(V%u \"${V%u}${V%u}\")\n", i, i - 1, i - 1);
        }
        for (u32 i = 0; i < 200 && n + 64 < sizeof(chain); ++i) {
            n += (u32)snprintf(chain + n, sizeof(chain) - n, "set(W%u \"${V12}\" ${V12} \"${V12}\")\n", i);
        }
        snprintf(chain + n, sizeof(chain) - n, "add_executable(${V60} y.c)\nadd_executable(after x.c)\n");
        CHECK(write_test_file(dir, "CMakeLists.txt", chain));
        memory_reset_solution(&memory);
        static Solution sol;
        CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
        CHECK(!memory.scratch.overflowed && !sol.truncated);
        CHECK(cmake_test_target(&sol, "after") != INVALID_INDEX && sol.cmake_target_count == 1);
        b32 said = 0;
        for (u32 i = 0; i < sol.diagnostic_count; ++i) {
            if (str_find(sol.diagnostics[i], STR("CMake"), 0) != INVALID_INDEX) said = 1;
        }
        CHECK(said);
    }
    // Many targets, each declared several times, are found once each.
    {
        static char many[64 * 1024];
        u32 n = 0;
        for (u32 round = 0; round < 3; ++round) {
            for (u32 i = 0; i < 200 && n + 64 < sizeof(many); ++i) {
                n += (u32)snprintf(many + n, sizeof(many) - n, "add_library(lib%u STATIC a.c)\n", i);
            }
        }
        // Names differing in case are different targets.
        snprintf(many + n, sizeof(many) - n, "add_executable(Tool t.c)\nadd_executable(tool t.c)\n");
        CHECK(write_test_file(dir, "CMakeLists.txt", many));
        memory_reset_solution(&memory);
        static Solution sol;
        CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
        CHECK(sol.cmake_target_count == 202 && sol.project_count == 203);
        CHECK(cmake_test_target(&sol, "lib199") != INVALID_INDEX && cmake_test_target(&sol, "Tool") != INVALID_INDEX &&
              cmake_test_target(&sol, "tool") != INVALID_INDEX);
    }
    // Random bytes.
    u64 seed = 0x9E3779B97F4A7C15ull;
    static char noise[4096];
    static const char alphabet[] = "add_executable(${}) \"#[=]\\;\n\tset project add_subdirectory(.)";
    for (u32 round = 0; round < 40; ++round) {
        u32 n = 0;
        for (; n + 1 < sizeof(noise); ++n) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            noise[n] = (round & 1) ? (char)(seed >> 56) : alphabet[(seed >> 33) % (sizeof(alphabet) - 1)];
            if (noise[n] == 0) noise[n] = ' ';
        }
        noise[n] = 0;
        CHECK(write_test_file(dir, "CMakeLists.txt", noise));
        memory_reset_solution(&memory);
        static Solution sol;
        CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
    }
    test_remove_tree(&memory.scratch, str_cstr(dir));
    memory_shutdown(&memory);
}

// Reading JSON in place, including text that is cut off or malformed.
static void test_json_reader(void) {
    static u8 block[KB(16)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "json");
    JsonValue root = {}, value = {}, element = {};
    String text = STR(" { \"name\": \"a\\\"b\\u00e9\", \"list\": [1, \"two\", {\"x\": [ ]}, true, null], "
                      "\"empty\": [], \"nested\": {\"name\": \"inner\"}, \"n\": -1.5e3 } ");
    CHECK(json_parse(text, &root) && root.kind == JSON_OBJECT);
    String s = str_make("", 0);
    CHECK(json_member(root, STR("name"), &value) && json_string(&arena, value, &s) && s == STR("a\"b\xC3\xA9"));
    CHECK(json_member(root, STR("nested"), &value) && json_member(value, STR("name"), &value) &&
          json_string(&arena, value, &s) && s == STR("inner"));
    CHECK(json_member(root, STR("n"), &value) && value.kind == JSON_NUMBER && value.text == STR("-1.5e3"));
    CHECK(!json_member(root, STR("missing"), &value) && value.kind == JSON_NONE);
    CHECK(json_member(root, STR("list"), &value) && value.kind == JSON_ARRAY);
    u32 cursor = 0, kinds[8], count = 0;
    while (count < 8 && json_next(value, &cursor, &element)) kinds[count++] = element.kind;
    CHECK(count == 5 && kinds[0] == JSON_NUMBER && kinds[1] == JSON_STRING && kinds[2] == JSON_OBJECT &&
          kinds[3] == JSON_TRUE && kinds[4] == JSON_NULL);
    CHECK(json_member(root, STR("empty"), &value));
    cursor = 0;
    CHECK(!json_next(value, &cursor, &element));
    CHECK(!json_string(&arena, root, &s));   // not a string
    // Cut off, unbalanced or not JSON at all: no value.
    static const char* const bad[] = { "", "{", "{\"a\": [1, 2}", "[\"unterminated]", "}", "nope", "\"" };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) CHECK(!json_parse(str_cstr(bad[i]), &root) && root.kind == JSON_NONE);
    CHECK(json_parse(STR("{\"a\" 1}"), &root) && !json_member(root, STR("a"), &value));
    // Deep nesting is skipped without recursion.
    static char deep[200001];
    for (u32 i = 0; i < 100000; ++i) {
        deep[i] = '[';
        deep[200000 - 1 - i] = ']';
    }
    deep[200000] = 0;
    CHECK(json_parse(str_make(deep, 200000), &root) && root.kind == JSON_ARRAY && root.text.len == 200000);
    CHECK(!json_parse(str_make(deep, 199999), &root));
}

// Writes a file API reply the way CMake does: an index, the code model and
// one file per target.
static void cmake_test_reply(const char* build, const char* configuration, const char* program_path) {
    char reply[512];
    snprintf(reply, sizeof(reply), "%s/.cmake/api/v1/reply", build);
    folder_test_dirs(build, ".cmake/api/v1/reply");
    // An older index first: the newest (largest name) is read.
    CHECK(write_test_file(reply, "index-2020-01-01T00-00-00-0000.json", "{ \"reply\": {} }"));
    CHECK(write_test_file(reply, "index-2026-11-04T10-00-00-0000.json",
                          "{ \"cmake\": {}, \"reply\": { \"codemodel-v2\": { \"kind\": \"codemodel\", "
                          "\"jsonFile\": \"codemodel-v2-1.json\" } } }"));
    char codemodel[1024];
    snprintf(codemodel, sizeof(codemodel),
             "{ \"configurations\": [ { \"name\": \"Other\", \"targets\": [] }, { \"name\": \"%s\", \"targets\": [ "
             "{ \"name\": \"greet\", \"jsonFile\": \"target-greet.json\" }, "
             "{ \"name\": \"hello\", \"jsonFile\": \"target-hello.json\" }, "
             "{ \"name\": \"escape\", \"jsonFile\": \"../../../../escape.json\" } ] } ] }",
             configuration);
    CHECK(write_test_file(reply, "codemodel-v2-1.json", codemodel));
    CHECK(write_test_file(reply, "target-greet.json",
                          "{ \"name\": \"greet\", \"type\": \"STATIC_LIBRARY\", \"artifacts\": [ { \"path\": "
                          "\"greet.lib\" } ] }"));
    FILE* file = 0;
    char path[1024];
    snprintf(path, sizeof(path), "%s/target-hello.json", reply);
    file = fopen(path, "wb");
    CHECK(file != 0);
    if (file) {
        fputs("{ \"name\": \"hello\", \"type\": \"EXECUTABLE\", \"nameOnDisk\": ", file);
        fake_json_string(file, path_file_name(str_cstr(program_path)).data);
        fputs(", \"artifacts\": [ { \"path\": \"bin/hello.pdb\" }, { \"path\": ", file);
        fake_json_string(file, program_path);
        fputs(" } ] }", file);
        fclose(file);
    }
}

// What a CMake target builds comes from CMake's file API replies.
static void test_cmake_file_api(void) {
    char dir[160];
    snprintf(dir, sizeof(dir), "jooballin cmake reply %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    static u8 block[MB(2)], scratch_block[KB(256)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "reply");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String build = platform_absolute_path(&arena, &scratch, str_cstr(dir));
    String program = str_make("", 0), error = str_make("", 0);
    // No reply yet.
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("hello"), &program, &error));
    CHECK(error.len && str_find(error, STR("file API"), 0) != INVALID_INDEX);

    cmake_test_reply(dir, "Debug", "bin/hello.exe");
    CHECK(build_cmake_program(&arena, &scratch, build, STR("debug"), STR("hello"), &program, &error));
    CHECK(program == path_join_normalize(&arena, build, STR("bin/hello.exe"), PATH_SEP));
    // A library is not a program; an unknown target is not known.
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("greet"), &program, &error));
    CHECK(str_find(error, STR("static library"), 0) != INVALID_INDEX);
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("nope"), &program, &error));
    CHECK(str_find(error, STR("nope"), 0) != INVALID_INDEX);
    // A reply never names a file outside the reply folder.
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("escape"), &program, &error));
    // Another configuration than the build tree's (two in the reply): not described.
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Release"), STR("hello"), &program, &error));

    // An absolute artifact stays as it is.
    char absolute[512];
    snprintf(absolute, sizeof(absolute), "%.*s" PATH_SEP_STR "elsewhere" PATH_SEP_STR "hello", (int)build.len, build.data);
    cmake_test_reply(dir, "Debug", absolute);
    CHECK(build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("hello"), &program, &error));
    CHECK(program == str_cstr(absolute));

    // Garbage replies are ignored.
    char reply[512];
    snprintf(reply, sizeof(reply), "%s/.cmake/api/v1/reply", dir);
    CHECK(write_test_file(reply, "codemodel-v2-1.json", "{ \"configurations\": [ { \"name\": \"Debug\", \"targets\": [ {"));
    CHECK(!build_cmake_program(&arena, &scratch, build, STR("Debug"), STR("hello"), &program, &error));

    // Visual Studio's own CMake, found next to its MSBuild.
    CHECK(build_cmake_bundled(&arena, STR("C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\MSBuild\\Current"
                                          "\\Bin\\amd64\\MSBuild.exe")) ==
          STR("C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\Common7\\IDE\\CommonExtensions\\Microsoft"
              "\\CMake\\CMake\\bin\\cmake.exe"));
    CHECK(build_cmake_bundled(&arena, STR("C:\\tools\\msbuild.exe")).len == 0);
    CHECK(build_cmake_bundled(&arena, STR("")).len == 0);

    test_remove_tree(&scratch, str_cstr(dir));
}

// Stands in for CMake: configuring writes a cache and, when the file API
// query is there, a reply naming this executable as the program `hello`
// builds; building prints its arguments (the target "broken" fails).
static int fake_cmake(int argc, char** argv) {
    const char* build = 0;
    const char* configuration = "";
    const char* target = "";
    b32 configure = 0;
    for (int i = 2; i < argc; ++i) {
        printf("arg: %s\n", argv[i]);
        if (strcmp(argv[i], "-S") == 0) configure = 1;
        if ((strcmp(argv[i], "-B") == 0 || strcmp(argv[i], "--build") == 0) && i + 1 < argc) build = argv[i + 1];
        if (strncmp(argv[i], "-DCMAKE_BUILD_TYPE=", 19) == 0) configuration = argv[i] + 19;
        if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) target = argv[i + 1];
    }
    fflush(stdout);
    if (!build) return 2;
    if (configure) {
        printf("-- Configuring done\n");
        if (!write_test_file(build, "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Debug\n")) return 3;
        char query[1024];
        snprintf(query, sizeof(query), "%s/.cmake/api/v1/query/codemodel-v2", build);
        FILE* f = fopen(query, "rb");
        if (f) {
            fclose(f);
            char reply[1024];
            snprintf(reply, sizeof(reply), "%s/.cmake/api/v1/reply", build);
            test_make_directory(reply);
            cmake_test_reply(build, configuration, argv[0]);
        }
        return 0;
    }
    if (strcmp(target, "broken") == 0) {
        printf("C:\\src\\broken.cpp(3): error C2065: 'y': undeclared identifier\n");
        printf("CMake Error at CMakeLists.txt:3 (add_executable):\n");
        return 1;
    }
    printf("  %s.vcxproj -> built\n", target);
    return 0;
}

// The program a CMake target builds, standing in: writes the marker file
// JOOBALLIN_FAKE_CMAKE_PROGRAM names (in its working directory) when it is
// started without arguments.
static int fake_cmake_program(const char* marker) {
    FILE* file = fopen(marker, "wb");
    if (!file) return 3;
    fputs("ran", file);
    fclose(file);
    return 0;
}

// Build, Rebuild, Clean and Start of a folder's CMake target, with the test
// executable standing in for CMake and for the program.
static void test_build_runner_cmake(void) {
    if (g_self.len == 0) return;
    char dir[160];
    snprintf(dir, sizeof(dir), "jooballin cmake runner %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    CHECK(write_test_file(dir, "CMakeLists.txt", "project(hello)\nadd_executable(hello main.cpp)\n"
                                                 "add_executable(broken broken.cpp)\n"));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    static Solution sol;
    CHECK(solution_load(&memory, str_cstr(dir), test_capacity(), &sol));
    u32 hello = cmake_test_target(&sol, "hello");
    u32 broken = cmake_test_target(&sol, "broken");
    u32 debug = build_find_config(&sol, STR("Debug"), STR("x64"));
    CHECK(hello != INVALID_INDEX && broken != INVALID_INDEX && debug != INVALID_INDEX);

    static BuildRunner runner;
    static u8 block[MB(40)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    char cmake[1024];
    u32 length = 0;
    CHECK(platform_append_argument(cmake, &length, sizeof(cmake), g_self));
    CHECK(platform_append_argument(cmake, &length, sizeof(cmake), STR("--fake-cmake")));
    // MSBuild is not needed (nor looked for) by CMake targets.
    if (!build_runner_init(&runner, &arena, STR("unused-msbuild"), STR(""), 0, 0) || hello == INVALID_INDEX) {
        CHECK(!"runner init");
        test_remove_tree(&memory.scratch, str_cstr(dir));
        memory_shutdown(&memory);
        return;
    }
    build_runner_set_cmake(&runner, str_make(cmake, length));
    static BuildRequest request;
    static RunnerOutput out;

    // The first build configures the build tree (with the file API query),
    // then builds the target.
    CHECK(build_request_init(&request, &sol, hello, debug, BUILD_ACTION_BUILD));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    String text = str_make(out.text, out.length);
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_starts_with(text, STR("------ Build started: Project: hello, Configuration: Debug x64 ------")));
    CHECK(str_find(text, STR("-- Configuring done"), 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("arg: -DCMAKE_BUILD_TYPE=Debug"), 0) != INVALID_INDEX);
    // The target follows --target (lines end with "\r\n" on Windows).
    u32 target_at = str_find(text, STR("arg: --target"), 0);
    CHECK(target_at != INVALID_INDEX && str_find(text, STR("arg: hello"), target_at) != INVALID_INDEX);
    CHECK(str_find(text, STR("hello.vcxproj -> built"), 0) != INVALID_INDEX);
    String query = build_cmake_query_path(&memory.scratch, str_cstr(request.build_dir));
    CHECK(platform_file_exists(&memory.scratch, query));

    // Configured once: the next build only builds.
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    CHECK(str_find(str_make(out.text, out.length), STR("Configuring"), 0) == INVALID_INDEX);

    // A failing target counts the compiler's and CMake's errors.
    CHECK(build_request_init(&request, &sol, broken, debug, BUILD_ACTION_REBUILD));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 2);
    CHECK(str_find(str_make(out.text, out.length), STR("arg: --clean-first"), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Rebuild failed: 2 errors")));

    // Clean of a configuration never configured has nothing to do.
    u32 release = build_find_config(&sol, STR("Release"), STR("x64"));
    CHECK(build_request_init(&request, &sol, hello, release, BUILD_ACTION_CLEAN));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    CHECK(str_find(str_make(out.text, out.length), STR("Nothing to clean"), 0) != INVALID_INDEX);
    CHECK(str_find(str_make(out.text, out.length), STR("arg:"), 0) == INVALID_INDEX);

    // Start: build, then run the program the file API names, in its folder.
    char marker[64];
    snprintf(marker, sizeof(marker), "cmake-ran-%llu.txt", (unsigned long long)platform_ticks());
    test_set_environment("JOOBALLIN_FAKE_CMAKE_PROGRAM", marker);
    CHECK(build_request_init(&request, &sol, hello, debug, BUILD_ACTION_RUN));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Started ")));
    String marker_path = str_concat3(&memory.scratch, path_directory(g_self), STR(PATH_SEP_STR), str_cstr(marker));
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, marker_path);
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    platform_delete_file(&memory.scratch, marker_path);
    test_set_environment("JOOBALLIN_FAKE_CMAKE_PROGRAM", 0);

    // Start of a target that is not a program says so.
    CHECK(build_request_init(&request, &sol, broken, debug, BUILD_ACTION_RUN));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED);

    // A CMake that cannot be started is an error that says what to install.
    build_runner_set_cmake(&runner, STR("jooballin-no-such-cmake-command"));
    CHECK(build_request_init(&request, &sol, hello, debug, BUILD_ACTION_BUILD));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_ERROR || runner.result == BUILD_RESULT_FAILED);

    build_runner_shutdown(&runner);
    test_remove_tree(&memory.scratch, str_cstr(dir));
    memory_shutdown(&memory);
}


// ---------------------------------------------------------------------------
// External Dependencies: system headers the solution includes

// Files made under a test folder, removed in reverse.
struct HeaderTree {
    char dirs[96][512];
    u32  dir_count;
    char files[96][512];
    u32  file_count;
};

// Writes `rel` under `root`, making its folders.
static void header_tree_file(HeaderTree* t, const char* root, const char* rel, const char* text) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    for (char* p = path + strlen(root) + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        if (test_make_directory(path) && t->dir_count < ARRAY_COUNT(t->dirs)) {
            snprintf(t->dirs[t->dir_count++], sizeof(t->dirs[0]), "%s", path);
        }
        *p = '/';
    }
    CHECK(test_write_file(path, text));
    if (t->file_count < ARRAY_COUNT(t->files)) snprintf(t->files[t->file_count++], sizeof(t->files[0]), "%s", path);
}

static void header_tree_remove(HeaderTree* t) {
    for (u32 i = t->file_count; i > 0; --i) remove(t->files[i - 1]);
    for (u32 i = t->dir_count; i > 0; --i) test_remove_directory(t->dirs[i - 1]);
    t->file_count = 0;
    t->dir_count = 0;
}

// Visual Studio's include folders: the newest Visual Studio (2026 is "18"),
// its fullest edition and its newest toolset, then the newest Windows SDK
// that has Windows.h.
static void test_system_header_folders(void) {
    static HeaderTree t;
    memset(&t, 0, sizeof(t));
    char root[160];
    snprintf(root, sizeof(root), "jooballin_sdk_find_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(root));
    static u8 block[KB(64)], scratch_block[KB(512)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "find");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    header_tree_file(&t, root, "pf/Microsoft Visual Studio/2022/Enterprise/VC/Tools/MSVC/14.44.1/include/vector", "");
    header_tree_file(&t, root, "pf/Microsoft Visual Studio/18/Professional/VC/Tools/MSVC/14.9.0/include/vector", "");
    header_tree_file(&t, root, "pf/Microsoft Visual Studio/18/Professional/VC/Tools/MSVC/14.50.2/include/vector", "");
    header_tree_file(&t, root, "pf/Microsoft Visual Studio/18/Professional/VC/Tools/MSVC/14.50.2/atlmfc/include/atlbase.h", "");
    header_tree_file(&t, root, "pf/Microsoft Visual Studio/18/Professional/VC/Tools/MSVC/14.60.0/lib/x.lib", "");   // no include
    header_tree_file(&t, root, "x86/Microsoft Visual Studio/18/BuildTools/VC/Tools/MSVC/14.70.0/include/vector", "");
    header_tree_file(&t, root, "x86/Windows Kits/10/Include/10.0.19041.0/um/Windows.h", "");
    header_tree_file(&t, root, "x86/Windows Kits/10/Include/10.0.22621.0/um/Windows.h", "");
    header_tree_file(&t, root, "x86/Windows Kits/10/Include/10.0.22621.0/ucrt/stdio.h", "");
    header_tree_file(&t, root, "x86/Windows Kits/10/Include/10.0.22621.0/shared/windef.h", "");
    header_tree_file(&t, root, "x86/Windows Kits/10/Include/10.0.26100.0/ucrt/stdio.h", "");   // no Windows.h
    String base = platform_absolute_path(&arena, &scratch, str_cstr(root));
    String roots[2] = { str_concat(&arena, base, STR(PATH_SEP_STR "pf")), str_concat(&arena, base, STR(PATH_SEP_STR "x86")) };
    String dirs[SYSTEM_HEADER_MAX_DIRS];
    u32 n = system_headers_find_dirs(&arena, &scratch, roots, 2, dirs, SYSTEM_HEADER_MAX_DIRS);
    char want[5][600];
    const char* msvc = PATH_SEP_STR "pf" PATH_SEP_STR "Microsoft Visual Studio" PATH_SEP_STR "18" PATH_SEP_STR
                       "Professional" PATH_SEP_STR "VC" PATH_SEP_STR "Tools" PATH_SEP_STR "MSVC" PATH_SEP_STR "14.50.2";
    const char* sdk = PATH_SEP_STR "x86" PATH_SEP_STR "Windows Kits" PATH_SEP_STR "10" PATH_SEP_STR "Include" PATH_SEP_STR
                      "10.0.22621.0" PATH_SEP_STR;
    snprintf(want[0], sizeof(want[0]), "%.*s%s" PATH_SEP_STR "include", (int)base.len, base.data, msvc);
    snprintf(want[1], sizeof(want[1]), "%.*s%s" PATH_SEP_STR "atlmfc" PATH_SEP_STR "include", (int)base.len, base.data, msvc);
    snprintf(want[2], sizeof(want[2]), "%.*s%sucrt", (int)base.len, base.data, sdk);
    snprintf(want[3], sizeof(want[3]), "%.*s%sum", (int)base.len, base.data, sdk);
    snprintf(want[4], sizeof(want[4]), "%.*s%sshared", (int)base.len, base.data, sdk);
    CHECK(n == 5);
    for (u32 i = 0; i < 5 && i < n; ++i) CHECK(dirs[i] == str_cstr(want[i]));
    // Nothing installed: no folders.
    String nowhere = str_concat(&arena, base, STR(PATH_SEP_STR "missing"));
    CHECK(system_headers_find_dirs(&arena, &scratch, &nowhere, 1, dirs, SYSTEM_HEADER_MAX_DIRS) == 0);
    header_tree_remove(&t);
    test_remove_directory(root);
}

// The header table: what an #include names, as a compiler searches.
static void test_system_header_table(void) {
    static HeaderTree t;
    memset(&t, 0, sizeof(t));
    char root[160];
    snprintf(root, sizeof(root), "jooballin_sdk_table_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(root));
    header_tree_file(&t, root, "msvc/vector", "");
    header_tree_file(&t, root, "msvc/foo.h", "");
    header_tree_file(&t, root, "msvc/sys/stat.h", "");
    header_tree_file(&t, root, "um/Windows.h", "");
    header_tree_file(&t, root, "um/foo.h", "");                // the first folder's wins
    header_tree_file(&t, root, "um/sub/inner.h", "");
    header_tree_file(&t, root, "um/sub/sibling.h", "");
    header_tree_file(&t, root, "um/sibling.h", "");
    static u8 block[MB(16)];
    static u8 scratch_block[KB(512)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "table");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    CHECK(system_headers_memory_required() <= sizeof(block));
    static SystemHeaders h;
    CHECK(system_headers_init(&h, &arena));
    String base = platform_absolute_path(&arena, &scratch, str_cstr(root));
    String dirs[3] = { str_concat(&arena, base, STR(PATH_SEP_STR "msvc")),
                       str_concat(&arena, base, STR(PATH_SEP_STR "um" PATH_SEP_STR)),   // a trailing separator is fine
                       str_concat(&arena, base, STR(PATH_SEP_STR "absent")) };
    system_headers_scan(&h, &scratch, dirs, 3);
    CHECK(h.count == 7 && h.dir_count == 3 && !h.truncated);
    char path[1024];
    u32 windows = system_headers_find(&h, STR("windows.h"), 0, INVALID_INDEX);   // case does not matter
    CHECK(windows != INVALID_INDEX && system_headers_path(&h, windows, path, sizeof(path)) &&
          path_file_name(str_cstr(path)) == STR("Windows.h"));
    CHECK(system_headers_at_path(&h, str_cstr(path)) == windows);
    u32 foo = system_headers_find(&h, STR("foo.h"), 1, INVALID_INDEX);
    CHECK(foo != INVALID_INDEX && h.dir[foo] == 0);
    CHECK(system_headers_find(&h, STR("vector"), 0, INVALID_INDEX) != INVALID_INDEX);
    CHECK(system_headers_find(&h, STR("sys\\stat.h"), 0, INVALID_INDEX) == system_headers_find(&h, STR("sys/stat.h"), 0, INVALID_INDEX));
    CHECK(system_headers_find(&h, STR("sys/stat.h"), 0, INVALID_INDEX) != INVALID_INDEX);
    CHECK(system_headers_find(&h, STR("./sub/../sub/inner.h"), 0, INVALID_INDEX) != INVALID_INDEX);
    CHECK(system_headers_find(&h, STR("../um/foo.h"), 0, INVALID_INDEX) == INVALID_INDEX);   // out of its folder
    CHECK(system_headers_find(&h, STR("/usr/include/stdio.h"), 0, INVALID_INDEX) == INVALID_INDEX);
    CHECK(system_headers_find(&h, STR("C:\\stdio.h"), 0, INVALID_INDEX) == INVALID_INDEX);
    CHECK(system_headers_find(&h, STR("missing.h"), 0, INVALID_INDEX) == INVALID_INDEX);
    CHECK(system_headers_find(&h, STR(""), 0, INVALID_INDEX) == INVALID_INDEX);
    // "sibling.h" from sub/inner.h is the one next to it; <sibling.h> is not.
    u32 inner = system_headers_find(&h, STR("sub/inner.h"), 0, INVALID_INDEX);
    u32 beside = system_headers_find(&h, STR("sibling.h"), 1, inner);
    u32 elsewhere = system_headers_find(&h, STR("sibling.h"), 0, inner);
    CHECK(beside != INVALID_INDEX && elsewhere != INVALID_INDEX && beside != elsewhere);
    CHECK(system_headers_path(&h, beside, path, sizeof(path)) &&
          str_find(str_cstr(path), STR("sub" PATH_SEP_STR "sibling.h"), 0) != INVALID_INDEX);
    CHECK(system_headers_path(&h, beside, path, 8) == 0);   // does not fit
    CHECK(system_headers_find(&h, STR("../sibling.h"), 1, inner) == elsewhere);
    // Hostile names never read outside the table.
    char junk[300];
    for (u32 i = 0; i < 2000; ++i) {
        u32 len = (i * 7919u) % (u32)sizeof(junk);
        for (u32 k = 0; k < len; ++k) junk[k] = "./\\.a:"[(i + k * 31u) % 6];
        system_headers_find(&h, str_make(junk, len), i & 1, i % 3 ? inner : INVALID_INDEX);
    }
    system_headers_clear(&h);
    CHECK(system_headers_find(&h, STR("vector"), 0, INVALID_INDEX) == INVALID_INDEX);
    header_tree_remove(&t);
    test_remove_directory(root);
}

static void test_include_scanner(void) {
    const char* text =
        "#include <windows.h>\n"
        "  #  include \"local.h\"  // comment\n"
        "#if 0\n#include <inactive_too.h>\n#endif\n"
        "#include_next <next.h>\r\n"
        "#import \"objc.h\"\n"
        "int x; // #include <not_a_line_start.h>\n"
        "#include <unterminated.h\n"
        "#include MACRO_NAME\n"
        "#includes <word.h>\n"
        "#include <>\n"
        "#define X 1\n"
        "#include <last.h>";
    ScannedInclude out[16];
    b32 truncated = 0;
    String s = str_cstr(text);
    u32 n = symbols_scan_includes(s, out, ARRAY_COUNT(out), &truncated);
    const char* want[] = { "windows.h", "local.h", "inactive_too.h", "next.h", "objc.h", "last.h" };
    CHECK(n == ARRAY_COUNT(want) && !truncated);
    for (u32 i = 0; i < n && i < ARRAY_COUNT(want); ++i) {
        CHECK(str_make(text + out[i].start, out[i].len) == str_cstr(want[i]));
    }
    CHECK(n >= 2 && !out[0].quoted && out[1].quoted);
    truncated = 0;
    CHECK(symbols_scan_includes(s, out, 2, &truncated) == 2 && truncated);
    truncated = 0;
    CHECK(symbols_scan_includes(str_make("", 0), out, 2, &truncated) == 0 && !truncated);
    CHECK(symbols_scan_includes(STR("#"), out, 2, &truncated) == 0);
    CHECK(symbols_scan_includes(STR("#include"), out, 2, &truncated) == 0);
    CHECK(symbols_scan_includes(STR("#include \""), out, 2, &truncated) == 0);
    // Garbage never reads outside the text.
    char junk[512];
    for (u32 i = 0; i < 3000; ++i) {
        u32 len = (i * 104729u) % (u32)sizeof(junk);
        for (u32 k = 0; k < len; ++k) junk[k] = "#include <>\"\n x"[(i * 13u + k * 7u) % 16];
        truncated = 0;
        u32 got = symbols_scan_includes(str_make(junk, len), out, ARRAY_COUNT(out), &truncated);
        for (u32 k = 0; k < got; ++k) CHECK(out[k].start + out[k].len <= len);
    }
}

static const char g_test_winuser_h[] =
    "#ifndef _WINUSER_\n#define _WINUSER_\n#pragma once\n"
    "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
    "typedef LRESULT (CALLBACK* WNDPROC)(HWND, UINT, WPARAM, LPARAM);\n"
    "typedef struct tagWNDCLASSA {\n    UINT style;\n    WNDPROC lpfnWndProc;\n    LPCSTR lpszClassName;\n"
    "} WNDCLASSA, *PWNDCLASSA, NEAR *NPWNDCLASSA, FAR *LPWNDCLASSA;\n"
    "typedef struct tagWNDCLASSW {\n    UINT style;\n    WNDPROC lpfnWndProc;\n    int cbClsExtra;\n"
    "    HINSTANCE hInstance;\n    LPCWSTR lpszClassName;\n"
    "} WNDCLASSW, *PWNDCLASSW, NEAR *NPWNDCLASSW, FAR *LPWNDCLASSW;\n"
    "#ifdef UNICODE\ntypedef WNDCLASSW WNDCLASS;\ntypedef LPWNDCLASSW LPWNDCLASS;\n"
    "#else\ntypedef WNDCLASSA WNDCLASS;\ntypedef LPWNDCLASSA LPWNDCLASS;\n#endif // UNICODE\n"
    "WINUSERAPI\nATOM\nWINAPI\nRegisterClassW(\n    _In_ CONST WNDCLASSW *lpWndClass);\n"
    "#ifdef UNICODE\n#define RegisterClass  RegisterClassW\n#else\n#define RegisterClass  RegisterClassA\n#endif\n"
    "typedef struct { int left; int right; } SPAN_TEST;\n"
    "#ifdef __cplusplus\n}\n#endif\n#endif\n";

// `#include <Windows.h>` in a solution file indexes Windows.h and the
// headers it includes, so their types, members and functions complete; they
// stay out of file search and Find All References, come back from the cache
// without being read, and an edit that adds an include brings its header in.
static void test_external_dependencies(void) {
    static HeaderTree t;
    memset(&t, 0, sizeof(t));
    SearchFixture fx;
    snprintf(fx.dir, sizeof(fx.dir), "jooballin_external_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(fx.dir));
    snprintf(fx.sln, sizeof(fx.sln), "%s/App.slnx", fx.dir);
    snprintf(fx.cache, sizeof(fx.cache), "%s/.jooballin/App.slnx.index", fx.dir);
    header_tree_file(&t, fx.dir, "App.slnx", "<Solution><Project Path=\"app/App.vcxproj\" /></Solution>");
    header_tree_file(&t, fx.dir, "app/App.vcxproj",
                   "<Project><ItemGroup><ClCompile Include=\"main.cpp\" /><ClInclude Include=\"local.h\" />"
                   "</ItemGroup></Project>");
    const char* main_text = "#include <Windows.h>\n#include \"local.h\"\nint main() { return 0; }\n";
    header_tree_file(&t, fx.dir, "app/main.cpp", main_text);
    header_tree_file(&t, fx.dir, "app/local.h", "int app_local_value;\n");
    header_tree_file(&t, fx.dir, "sdk/um/Windows.h", "#pragma once\n#include <winuser.h>\n#include \"windef.h\"\n");
    header_tree_file(&t, fx.dir, "sdk/um/winuser.h", g_test_winuser_h);
    header_tree_file(&t, fx.dir, "sdk/um/local.h", "int sdk_local_not_included;\n");      // the solution's local.h wins
    header_tree_file(&t, fx.dir, "sdk/um/later.h", "int later_included_value;\n");
    header_tree_file(&t, fx.dir, "sdk/shared/windef.h",
                   "#include <missing_header.h>\ntypedef struct tagPOINT { long x; long y; } POINT, *PPOINT;\n");
    header_tree_file(&t, fx.dir, "sdk/shared/unused.h", "int never_included_value;\n");

    SearchSession s;
    search_session_open(&s, &fx);
    static u8 files_block[MB(8)];
    CHECK(completion_files_memory_required() <= sizeof(files_block));
    Arena files_arena;
    arena_init(&files_arena, files_block, sizeof(files_block), "completion files");
    static CompletionFiles files;
    CHECK(completion_files_init(&files, &files_arena));
    if (s.ok) {
        SearchIndex* x = &s.index;
        String um = platform_absolute_path(&s.memory.permanent, &s.memory.scratch, str_cstr(fx.dir));
        String dirs[2] = { str_concat(&s.memory.permanent, um, STR(PATH_SEP_STR "sdk" PATH_SEP_STR "um")),
                           str_concat(&s.memory.permanent, um, STR(PATH_SEP_STR "sdk" PATH_SEP_STR "shared")) };
        search_set_include_dirs(x, dirs, 2);
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        SearchProgress p;
        search_progress(x, &p);
        CHECK(p.state == SEARCH_STATE_READY && p.external_files == 3 && p.system_headers == 6);
        CHECK(p.files_done == p.source_files && p.source_files == 5 && p.files_parsed == 5 && !p.truncated);
        CHECK(live_has_symbol(x, "WNDCLASSW") && live_has_symbol(x, "RegisterClassW") && live_has_symbol(x, "POINT"));
        CHECK(live_has_symbol(x, "app_local_value"));
        CHECK(!live_has_symbol(x, "sdk_local_not_included") && !live_has_symbol(x, "never_included_value") &&
              !live_has_symbol(x, "later_included_value"));
        u32 externals = 0;
        for (u32 f = 0; f < x->file_count; ++f) {
            if (!search_file_external(x, f)) continue;
            ++externals;
            CHECK(x->file_node[f] == INVALID_INDEX && search_file_project(x, f) == STR("External Dependencies"));
        }
        CHECK(externals == 3);
        // Not opened by name, not referenced.
        SearchResult r[SEARCH_MAX_RESULTS];
        CHECK(search_now(x, SEARCH_FILES, "winuser", r, ARRAY_COUNT(r)) == 0);
        CHECK(search_now(x, SEARCH_FILES, "main", r, ARRAY_COUNT(r)) == 1);
        CHECK(references_now(x, "lpfnWndProc", 0) == 0);

        // Completion: the struct behind each typedef, its members, the functions.
        u32 main_file = INVALID_INDEX;
        for (u32 f = 0; f < x->file_count; ++f) {
            if (search_file_name(x, f) == STR("main.cpp")) main_file = f;
        }
        CHECK(main_file != INVALID_INDEX);
        const char* cases[][2] = {
            { "#include <Windows.h>\nvoid f() {\n    WNDCLASS wc = {};\n    wc.|", "lpfnWndProc" },
            { "#include <Windows.h>\nvoid f() {\n    WNDCLASSW wc = {};\n    wc.|", "hInstance" },
            { "#include <Windows.h>\nvoid f(LPWNDCLASS wc) {\n    wc->|", "cbClsExtra" },
            { "#include <Windows.h>\nvoid f() {\n    POINT pt;\n    pt.|", "y" },
            { "#include <Windows.h>\nvoid f() {\n    SPAN_TEST s;\n    s.|", "right" },
            { "#include <Windows.h>\nvoid f() {\n    WNDC|", "WNDCLASS" },
            { "#include <Windows.h>\nvoid f() {\n    RegisterCl|", "RegisterClassW" },
            { "#include <Windows.h>\nvoid f() {\n    RegisterCl|", "RegisterClass" },
        };
        for (u32 c = 0; c < ARRAY_COUNT(cases); ++c) {
            CompletionSource src;
            memset(&src, 0, sizeof(src));
            src.caret = caret_text(cases[c][0], g_completion_text, sizeof(g_completion_text));
            src.text = g_completion_text;
            src.length = (u32)strlen(g_completion_text);
            src.language = SOURCE_C_FAMILY;
            src.file = main_file;
            src.files = &files;
            completion_begin(&g_completion, x, &src);
            while (!completion_step(&g_completion, 1 << 20)) {}
            CHECK(has_item(&g_completion, cases[c][1]));
        }
        CompletionSource src;
        memset(&src, 0, sizeof(src));
        src.caret = caret_text("void f() {\n    WNDCLASSW wc;\n    wc.|", g_completion_text, sizeof(g_completion_text));
        src.text = g_completion_text;
        src.length = (u32)strlen(g_completion_text);
        src.language = SOURCE_C_FAMILY;
        src.file = main_file;
        src.files = &files;
        completion_begin(&g_completion, x, &src);
        while (!completion_step(&g_completion, 1 << 20)) {}
        CHECK(g_completion.resolved && g_completion.count == 5 && !has_item(&g_completion, "lpszClassNameA"));

        // Loaded again: the headers come back from the cache, none read.
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_progress(x, &p);
        CHECK(p.cache_loaded && p.external_files == 3 && p.files_reused == 5 && p.files_parsed == 0);
        CHECK(live_has_symbol(x, "WNDCLASSW") && live_has_symbol(x, "POINT"));

        // Typing an #include brings its header in.
        char path[600];
        snprintf(path, sizeof(path), "%s/app/main.cpp", fx.dir);
        String main_path = platform_absolute_path(&s.memory.permanent, &s.memory.scratch, str_cstr(path));
        CHECK(search_live_text(x, main_path, STR("#include <Windows.h>\n#include <later.h>\nint main() {}\n")));
        search_live_wait(x);
        search_progress(x, &p);
        CHECK(p.external_files == 4 && live_has_symbol(x, "later_included_value"));

        // A new SDK: main.cpp is unchanged (kept from the cache), yet its
        // #include <Windows.h> finds the new SDK's Windows.h; the old SDK's
        // headers are gone, from the index and then from the cache.
        CHECK(search_live_close(x, main_path));
        search_live_wait(x);
        header_tree_file(&t, fx.dir, "sdk2/um/Windows.h", "#include <winuser.h>\nint new_sdk_value;\n");
        header_tree_file(&t, fx.dir, "sdk2/um/winuser.h", g_test_winuser_h);
        String sdk2 = str_concat(&s.memory.permanent, um, STR(PATH_SEP_STR "sdk2" PATH_SEP_STR "um"));
        search_set_include_dirs(x, &sdk2, 1);
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_progress(x, &p);
        CHECK(p.cache_loaded && p.external_files == 2 && p.files_reused == 2 && p.files_parsed == 2);
        CHECK(live_has_symbol(x, "new_sdk_value") && live_has_symbol(x, "WNDCLASSW") && !live_has_symbol(x, "POINT"));
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_progress(x, &p);
        CHECK(p.external_files == 2 && p.files_reused == 4 && p.files_parsed == 0);

        // A header nothing includes any more leaves the cache.
        header_tree_file(&t, fx.dir, "app/main.cpp", "int main() { return 0; }\n");
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_index_begin(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_progress(x, &p);
        CHECK(p.external_files == 0 && !live_has_symbol(x, "new_sdk_value") && live_has_symbol(x, "app_local_value"));

        // Without include directories there are none.
        search_set_include_dirs(x, 0, 0);
        search_index_rebuild(x, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(x);
        search_progress(x, &p);
        CHECK(p.external_files == 0 && p.system_headers == 0 && p.source_files == 2);
        CHECK(!live_has_symbol(x, "WNDCLASSW") && live_has_symbol(x, "app_local_value"));
    }
    search_session_close(&s);
    remove(fx.cache);
    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.jooballin", fx.dir);
    header_tree_remove(&t);
    test_remove_directory(cache_dir);
    test_remove_directory(fx.dir);
}

// The files and symbols External Dependencies add are the same, in the same
// order, whatever the number of index threads (axiom 9).
static void test_external_dependencies_deterministic(void) {
    static HeaderTree t;
    memset(&t, 0, sizeof(t));
    SearchFixture fx;
    snprintf(fx.dir, sizeof(fx.dir), "jooballin_external_order_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(fx.dir));
    snprintf(fx.sln, sizeof(fx.sln), "%s/App.slnx", fx.dir);
    fx.cache[0] = 0;
    header_tree_file(&t, fx.dir, "App.slnx", "<Solution><Project Path=\"App.vcxproj\" /></Solution>");
    char project[2048] = "<Project><ItemGroup>";
    char text[512];
    for (u32 i = 0; i < 12; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "src%u.cpp", i);
        size_t used = strlen(project);
        snprintf(project + used, sizeof(project) - used, "<ClCompile Include=\"%s\" />", name);
        // Each file includes a different mix, in a different order.
        snprintf(text, sizeof(text), "#include <h%u.h>\n#include <h%u.h>\n#include <h%u.h>\nint src_value_%u;\n",
                 (i * 7u) % 16u, (i * 3u + 5u) % 16u, (11u - i % 11u) % 16u, i);
        header_tree_file(&t, fx.dir, name, text);
    }
    size_t used = strlen(project);
    snprintf(project + used, sizeof(project) - used, "</ItemGroup></Project>");
    header_tree_file(&t, fx.dir, "App.vcxproj", project);
    for (u32 i = 0; i < 24; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "sdk/h%u.h", i);
        snprintf(text, sizeof(text), "#include <h%u.h>\n#include \"h%u.h\"\nstruct header_type_%u { int a; };\n",
                 (i * 5u + 16u) % 24u, (i + 17u) % 24u, i);
        header_tree_file(&t, fx.dir, name, text);
    }
    static char order[2][16384];
    for (u32 run = 0; run < 2; ++run) {
        SearchConfig config = test_search_config();
        config.threads = run == 0 ? 1 : 4;
        SearchSession s;
        search_session_open_with(&s, &fx, config);
        if (!s.ok) {
            search_session_close(&s);
            continue;
        }
        SearchIndex* x = &s.index;
        String root = platform_absolute_path(&s.memory.permanent, &s.memory.scratch, str_cstr(fx.dir));
        String sdk = str_concat(&s.memory.permanent, root, STR(PATH_SEP_STR "sdk"));
        search_set_include_dirs(x, &sdk, 1);
        search_index_begin(x, &s.tree, &s.sol, str_make("", 0));
        search_index_wait(x);
        SearchProgress p;
        search_progress(x, &p);
        CHECK(p.external_files == 24);
        u32 at = 0;
        for (u32 f = 0; f < x->file_count; ++f) {
            String name = search_file_name(x, f);
            at += (u32)snprintf(order[run] + at, sizeof(order[run]) - at, "%.*s;", (int)name.len, name.data);
        }
        // Symbol indices follow publishing order, which varies with thread
        // timing (search ranks ties by file), so compare each file's symbols.
        for (u32 f = 0; f < x->file_count; ++f) {
            for (u32 i = 0; i < x->symbol_count && at < sizeof(order[run]) - 64; ++i) {
                if (x->symbol_file[i] != f) continue;
                String name = search_symbol_name(x, i);
                at += (u32)snprintf(order[run] + at, sizeof(order[run]) - at, "%.*s@%u;", (int)name.len, name.data, f);
            }
        }
        search_session_close(&s);
    }
    CHECK(order[0][0] && strcmp(order[0], order[1]) == 0);
    header_tree_remove(&t);
    test_remove_directory(fx.dir);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--fake-msbuild") == 0) return fake_msbuild(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-cmake") == 0) return fake_cmake(argc, argv);
    if (argc == 1 && getenv("JOOBALLIN_FAKE_CMAKE_PROGRAM")) return fake_cmake_program(getenv("JOOBALLIN_FAKE_CMAKE_PROGRAM"));
    if (argc > 1 && strcmp(argv[1], "--fake-program") == 0) return fake_program(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-raddbg") == 0) return fake_raddbg(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-raddbg-sender") == 0) return fake_raddbg_sender(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-nmake") == 0) return fake_nmake(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-shell") == 0) return fake_shell();
    if (argc > 1 && strcmp(argv[1], "--fake-git") == 0) return fake_git();
    if (argc > 1 && strcmp(argv[1], "--fake-github-git") == 0) return fake_github_git(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-curl") == 0) return fake_curl(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-helper") == 0) return fake_helper(argc, argv);
    test_syntax_large_identifier_buffer();
    test_syntax_editable_file_languages();
    test_syntax_json();
    test_syntax_python_and_scripts();
    test_syntax_markup();
    test_syntax_language_accuracy();
    test_syntax_comments_strings_and_recovery();
    test_syntax_raw_and_verbatim_strings();
    test_syntax_numbers_functions_and_directives();
    test_syntax_bounds_and_plain_text();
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
    test_symbol_scanner_cpp();
    test_symbol_scanner_csharp();
    test_symbol_scanner_survives_garbage();
    test_reference_scanner_cpp();
    test_reference_scanner_csharp();
    test_reference_scanner_survives_garbage();
    test_search_score_ranks_like_a_fuzzy_finder();
    test_search_default_config_fits_default_budget();
    test_search_index_rebuild_discards_the_cache();
    test_search_symbol_ties_follow_solution_order();
    test_platform_delete_file();
    test_platform_cpu_usage();
    test_exclusion_roots();
    test_exclusion_offer_needs_evidence();
    test_search_index_finds_files_and_symbols();
    test_find_all_prioritizes_code();
    test_search_source_previews();
    test_content_search_streams_cancels_and_reuses_workers();
    test_search_index_cache_is_reused_and_invalidated();
    test_search_live_updates_follow_edits_and_the_disk();
    test_search_live_updates_start_over_when_full();
    test_source_watch_covers_folders_with_few_trees();
    test_source_watch_posts_changed_files();
    test_search_index_cache_is_not_rewritten_without_changes();
    test_find_all_references();
    test_find_all_references_when_full();
    test_find_all_references_at_scale();
    test_explorer_rows();
    test_explorer_keeps_expansion();
    test_workspace_loading();
    test_workspace_text_files();
    test_workspace_creates_solutions_and_projects();
    test_scaffold_names_and_paths();
    test_scaffold_edits_solution_files();
    test_scaffold_creates_solutions_and_projects();
    test_scaffold_windows_app_text();
    test_scaffold_creates_windows_apps();
    test_scaffold_item_text();
    test_scaffold_creates_items();
    test_scaffold_rename_text();
    test_scaffold_renames_files();
    test_scaffold_delete_text();
    test_scaffold_deletes_files();
    test_scaffold_csharp_text();
    test_scaffold_removes_references();
    test_scaffold_creates_csharp_programs_and_references();
    test_workspace_creates_programs_and_references();
    test_scaffold_cpp_project_references();
    test_workspace_creates_cpp_project_references();
    test_watch_notices_changed_project_files();
    test_dotnet_namespaces();
    test_dotnet_reads_assemblies();
    test_dotnet_reads_types();
    test_dotnet_type_source();
    test_dotnet_type_source_sdk();
    test_dotnet_colors();
    test_csharp_locals();
    test_dotnet_versions();
    test_dotnet_references();
    test_recent_list();
    test_finder();
    test_editor_basics();
    test_rename_finds_only_references();
    test_rename_new_names();
    test_rename_text();
    test_rename_edits_documents_as_one_undo();
    test_rename_rewrites_files_on_disk();
    test_editor_multi_caret();
    test_editor_lines_cut_indent();
    test_editor_indent_many_lines();
    test_editor_braces();
    test_editor_bracket_budget();
    test_editor_undo_limits();
    test_editor_append_log();
    test_syntax_utf8();
    test_symbol_colors();
    test_symbol_colors_large_solution();
    test_completion_match();
    test_completion_analyze();
    test_completion_ranks_members_and_locals();
    test_completion_member_lists();
    test_include_scanner();
    test_system_header_folders();
    test_system_header_table();
    test_external_dependencies();
    test_external_dependencies_deterministic();
    test_completion_parameter_info();
    test_completion_explicit_type();
    test_completion_document_classes();
    test_completion_survives_every_caret();
    test_completion_worker();
    test_completion_using_namespaces();
    test_completion_assembly_types();
    test_go_to_definition();
    test_go_to_definition_assemblies();
    test_parameter_info_assemblies();
    test_go_to_definition_through_assemblies();
    test_completion_worker_namespaces();
    test_completion_worker_colors();
    test_completion_worker_assembly_reference();
    test_dock_layout_and_moves();
    test_dock_tab_history();
    test_dock_recent_documents();
    test_dock_hide_and_float();
    test_dock_save_load();
    test_build_configurations_sln_unreal();
    test_build_configurations_slnx();
    test_build_selection_persists();
    test_build_command_lines();
    test_build_restores_nuget_projects();
    test_build_diagnostics();
    test_build_choose_launch();
    test_folder_view();
    test_folder_cmake_targets();
    test_folder_cmake_hostile();
    test_json_reader();
    test_cmake_file_api();
    test_reveal_commands();
    test_jump_list_protocol();
    test_git_parsers();
    test_git_reads_repository_files();
    test_git_command_lines();
    test_git_clone_lines();
    test_git_diff();
    test_sha256();
    test_update_manifest();
    test_update_json();
    test_update_http();
    test_update_curl_config();
    test_git_publish_fields();
    test_git_publish_credentials_and_api();
    test_update_token_and_settings();
    test_update_parsers_survive_garbage();
    test_git_changes();
    test_git_worker();
    {
        static u8 self[4096];
        Arena arena;
        arena_init(&arena, self, sizeof(self), "self");
        static u8 scratch_block[KB(64)];
        Arena scratch;
        arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
        g_self = argc > 0 ? platform_absolute_path(&arena, &scratch, str_cstr(argv[0])) : str_make("", 0);
    }
    test_build_runner();
    test_build_runner_cmake();
    test_build_runner_without_msbuild();
    test_git_worker_cancel();
    test_git_publish_worker();
    test_update_worker();
    test_jump_list_worker();
    test_platform_environment_one_arena();
    test_find_msbuild_folders();
    test_build_runner_finds_msbuild();
    test_debugger_packets();
    test_toggle_header_source_in_solution();
    test_toggle_header_source_on_disk();
    test_session_tabs_round_trip();
    test_session_tabs_survive_damage();
    test_session_worker_saves_and_restores_tabs();
    test_debugger_find();
    test_debugger_sync();
    test_build_nmake_evaluation();
    test_build_nmake_scripts();
    test_build_runner_nmake();
    test_terminal_screen_text();
    test_terminal_screen_editing();
    test_terminal_screen_colors_and_text();
    test_terminal_screen_modes();
    test_terminal_screen_resize();
    test_terminal_screen_survives_garbage();
    test_terminal_shell_command();
    test_terminal_runner();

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
