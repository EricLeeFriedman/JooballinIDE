// tests_dotnet.cpp - tests of .NET assembly metadata, the assemblies C# projects reference and their colors.
#include "tests.h"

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
    budget.permanent = MB(16);   // the types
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
    CHECK(kind_of(doc, kinds, "IThing t") == SYNTAX_TYPE && kind_of(doc, kinds, "Color c") == SYNTAX_TYPE);
    CHECK(kind_of(doc, kinds, "Color.Red") == SYNTAX_TYPE && kind_of(doc, kinds, "Red") == SYNTAX_ENUMERATOR);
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
    CHECK(kind_of(qualified, kinds, "Gadget b") == SYNTAX_TYPE && kind_of(qualified, kinds, "IThing") == SYNTAX_TYPE);
    CHECK(kind_of(qualified, kinds, "Acme") == SYNTAX_TEXT && kind_of(qualified, kinds, "Widgets") == SYNTAX_TEXT);
    CHECK(kind_of(qualified, kinds, "Gadget d") == SYNTAX_TEXT);     // not in Acme
    CHECK(kind_of(qualified, kinds, "FancyGadget") == SYNTAX_TYPE && kind_of(qualified, kinds, "Color f") == SYNTAX_TYPE);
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
    CHECK(kind_of(big, kinds, "Big a") == SYNTAX_TYPE && kind_of(big, kinds, "V00001") == SYNTAX_ENUMERATOR);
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

void run_dotnet_tests(void) {
    test_dotnet_namespaces();
    test_dotnet_reads_assemblies();
    test_dotnet_reads_types();
    test_dotnet_colors();
    test_dotnet_versions();
    test_dotnet_references();
}
