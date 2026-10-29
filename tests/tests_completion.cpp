// tests_completion.cpp - tests of IntelliSense: completion lists, member lists, parameter info and the completion worker.
#include "tests.h"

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
    CHECK(completion_match("gad", "gad", 3, "gpu_active_document", 19) > 0);
    CHECK(completion_match("gad", "gad", 3, "gpu_active_document", 19) <
          completion_match("gad", "gad", 3, "g_widget_count", 14) || completion_match("gad", "gad", 3, "g_widget_count", 14) < 0);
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
                                                   "ChainA.h", "ChainB.h", "ChainR.h" };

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
                          "<ClInclude Include=\"ChainB.h\" /><ClInclude Include=\"ChainR.h\" /></ItemGroup></Project>");
    // A member chain whose types are declared across three files.
    ok &= write_test_file(fx->dir, "ChainA.h", "auto g_obj = Handle::make().self;\n");
    ok &= write_test_file(fx->dir, "ChainB.h", "using Handle = Mid;\ntypedef Real Mid;\n");
    ok &= write_test_file(fx->dir, "ChainR.h", "struct Real { static Real* make(); Real* self; int zzzz; };\n");
    ok &= write_test_file(fx->dir, "Shapes.h", g_shapes_h);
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
        CHECK(block && completion_worker_init(&worker, &arena, &f.s.index, 4096, 0, 0));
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
    }
    completion_fixture_destroy(&f);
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
    budget.permanent = MB(16);   // the types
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

static u32 worker_post_text(CompletionWorker* w, const char* marked, u32 language) {
    CompletionRequest* r = completion_worker_request(w);
    char text[256];
    r->caret = caret_text(marked, text, sizeof(text));
    r->length = (u32)strlen(text);
    memcpy(r->text, text, r->length);
    r->language = language;
    r->file = INVALID_INDEX;
    r->flags = COMPLETION_REQUEST_LIST;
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
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, 0, 0));
    completion_worker_references(w, str_cstr(spec), 0);
    worker_post_text(w, "class C { }", SOURCE_CSHARP);   // C# asks for the assemblies
    const CompletionResult* result = worker_result(w, 0);
    u32 seq = worker_post_text(w, "using Acme.Widgets;\nclass C { void M() { Gad| } }", SOURCE_CSHARP);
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
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, 0, 0));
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
    CHECK(block && completion_worker_init(w, &arena, 0, 4096, count_colors, 0));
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

void run_completion_tests(void) {
    test_completion_match();
    test_completion_analyze();
    test_completion_ranks_members_and_locals();
    test_completion_member_lists();
    test_completion_parameter_info();
    test_completion_document_classes();
    test_completion_survives_every_caret();
    test_completion_worker();
    test_completion_using_namespaces();
    test_completion_assembly_types();
    test_completion_worker_namespaces();
    test_completion_worker_colors();
    test_completion_worker_assembly_reference();
}
