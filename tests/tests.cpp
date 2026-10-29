// tests.cpp - unit and integration tests for the JooballinIDE core: main()
// and the helpers more than one area of tests uses (see tests.h).
#include "tests.h"

int g_checks = 0;

int g_failures = 0;

MemoryBudget test_budget(void) {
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

SolutionCapacity test_capacity(void) {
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

String data_path(Arena* arena, const char* rel) {
    return path_join_normalize(arena, str_cstr(JOOBALLIN_TEST_DATA_DIR), str_cstr(rel), PATH_SEP);
}

// ---------------------------------------------------------------------------
// Solution parsing from memory

b32 fixture_begin(Fixture* f, SolutionCapacity capacity) {
    if (!memory_init(&f->memory, test_budget())) return 0;
    if (!solution_init(&f->sol, &f->memory.model, capacity)) return 0;
    f->sol.dir = STR("/base");
    f->sol.path = STR("/base/Test.sln");
    f->sol.name = STR("Test");
    return 1;
}

u32 find_project(Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

b32 test_make_directory(const char* path) {
#if defined(_WIN32)
    return _mkdir(path) == 0;
#else
    return mkdir(path, 0700) == 0;
#endif
}

void test_remove_directory(const char* path) {
#if defined(_WIN32)
    CHECK(_rmdir(path) == 0);
#else
    CHECK(rmdir(path) == 0);
#endif
}

b32 write_test_file(const char* dir, const char* rel, const char* text) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    FILE* file = fopen(path, "wb");
    if (!file) return 0;
    fputs(text, file);
    return fclose(file) == 0;
}

void remove_test_file(const char* dir, const char* rel) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    remove(path);
}

static const char* const k_search_fixture_files[] = { "Game.vcxproj", "Game.slnx", "Widget.h", "Widget.cpp",
                                                      "WidgetManager.h", "notes.txt", "Tools.cs", "Large.txt" };

b32 search_fixture_create(SearchFixture* fx) {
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

void search_fixture_destroy(SearchFixture* fx) {
    for (u32 i = 0; i < ARRAY_COUNT(k_search_fixture_files); ++i) remove_test_file(fx->dir, k_search_fixture_files[i]);
    remove(fx->cache);
    char path[512];
    snprintf(path, sizeof(path), "%s/.jooballin", fx->dir);
    test_remove_directory(path);
    test_remove_directory(fx->dir);
}

SearchConfig test_search_config(void) {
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

void search_session_open_with(SearchSession* s, SearchFixture* fx, SearchConfig config) {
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

void search_session_open(SearchSession* s, SearchFixture* fx) {
    search_session_open_with(s, fx, test_search_config());
}

void search_session_close(SearchSession* s) {
    search_shutdown(&s->index);
    memory_shutdown(&s->memory);
}

u8 kind_of(const char* text, const u8* kinds, const char* word) {
    const char* at = strstr(text, word);
    return at ? kinds[at - text] : 0xFF;
}

String first_item(CompletionSession* s) {
    const CompletionItem* it = completion_item(s, 0);
    return it ? str_make(it->name, it->name_len) : str_make("", 0);
}

String g_self;

b32 test_write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

// ---------------------------------------------------------------------------
// C# projects: console apps, Program.cs, references and the namespaces
// `using` completes.

String test_put_file(Memory* m, String root, const char* relative, const void* data, u32 size) {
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

static void test_tree_entry(void* user, String name, b32 is_directory) {
    TestTree* t = (TestTree*)user;
    if (t->count >= 64 || name.len >= 128) return;
    memcpy(t->names[t->count], name.data, name.len);
    t->names[t->count][name.len] = 0;
    t->dirs[t->count++] = is_directory;
}

void test_remove_tree(Arena* scratch, String dir) {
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

void tw32(u8* p, u32 v) {
    tw16(p, v & 0xFFFF);
    tw16(p + 2, v >> 16);
}

static u32 test_image(u8* out, u32 capacity, const u8* tables, u32 t, const u8* strings, u32 slen);

u32 test_assembly(u8* out, u32 capacity, const char* const* defined, u32 defined_count,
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

// An assembly image around a #~ stream and a #Strings heap.
static u32 test_image(u8* out, u32 capacity, const u8* tables, u32 t, const u8* strings, u32 slen) {
    memset(out, 0, capacity);
    t = (t + 3) & ~3u;
    slen = (slen + 3) & ~3u;
    // The metadata root and its two streams.
    const u32 header = 64;
    u32 md_size = header + t + slen;
    const u32 raw = 0x200, rva = 0x2000, md_at = 0x248;
    u32 total = md_at + md_size;
    if (total > capacity) return 0;
    u8* md = out + md_at;
    tw32(md, 0x424A5342u);
    tw16(md + 4, 1);
    tw16(md + 6, 1);
    tw32(md + 12, 12);
    memcpy(md + 16, "v4.0.30319", 10);
    tw16(md + 30, 2);
    tw32(md + 32, header);
    tw32(md + 36, t);
    memcpy(md + 40, "#~", 2);
    tw32(md + 44, header + t);
    tw32(md + 48, slen);
    memcpy(md + 52, "#Strings", 8);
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

// Adds a zero terminated string to a #Strings heap; returns its index.
static u32 test_heap_string(u8* heap, u32* used, const char* text) {
    u32 at = *used;
    u32 n = (u32)strlen(text) + 1;
    memcpy(heap + at, text, n);
    *used += n;
    return at;
}

u32 test_library(u8* out, u32 capacity, const char* space, const char* extra) {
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
    u64 sorted = (1ull << 0x15) | (1ull << 0x18);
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

void color_csharp(const DotnetColors* colors, const char* text, u8* kinds) {
    static wchar_t wide[4096];
    static u8 wide_kinds[4096];
    u32 length = (u32)strlen(text);
    if (length > 4096) return;
    syntax_classify_utf8(text, length, SYNTAX_LANG_CSHARP, wide, wide_kinds, kinds);
    symbol_colors_apply_dotnet(colors, text, length, kinds);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--fake-msbuild") == 0) return fake_msbuild(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-program") == 0) return fake_program(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-raddbg") == 0) return fake_raddbg(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-raddbg-sender") == 0) return fake_raddbg_sender(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-nmake") == 0) return fake_nmake(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-shell") == 0) return fake_shell();
    // Tests that start processes run this executable as a stand-in.
    {
        static u8 self[4096];
        Arena arena;
        arena_init(&arena, self, sizeof(self), "self");
        static u8 scratch_block[KB(64)];
        Arena scratch;
        arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
        g_self = argc > 0 ? platform_absolute_path(&arena, &scratch, str_cstr(argv[0])) : str_make("", 0);
    }
    run_symbols_tests();
    run_base_tests();
    run_solution_tests();
    run_search_tests();
    run_workspace_tests();
    run_scaffold_tests();
    run_dotnet_tests();
    run_editor_tests();
    run_completion_tests();
    run_dock_tests();
    run_build_tests();
    run_debugger_tests();
    run_terminal_tests();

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
