// tests_symbols.cpp - tests of the symbol and reference scanners, syntax coloring and symbol colors.
#include "tests.h"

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
    CHECK_SYMBOL(&r, "FileHandle", SYMBOL_TYPEDEF);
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
        symbol_colors_apply(&s.index, text, length, kinds);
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
        symbol_colors_apply(&s.index, renamed, length, kinds);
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
        symbol_colors_apply(&s.index, text, length, kinds);
        u32 colored = 0;
        for (u32 i = 0; i < types; ++i) {
            char name[16];
            u32 n = (u32)snprintf(name, sizeof(name), "Type%05u", i);
            u8 name_kinds[16];
            memset(name_kinds, SYNTAX_TEXT, n);
            symbol_colors_apply(&s.index, name, n, name_kinds);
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
        symbol_colors_apply(&s.index, text, length, kinds);
        CHECK(kind_of(text, kinds, "Type79999") == SYNTAX_TYPE && kind_of(text, kinds, "Gadget") == SYNTAX_TYPE);
        CHECK(kind_of(text, kinds, "MODE_SLOW") == SYNTAX_ENUMERATOR);
    }
    search_session_close(&s);
    remove_test_file(fx.dir, "Many.h");
    search_fixture_destroy(&fx);
}

void run_symbols_tests(void) {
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
    test_symbol_scanner_cpp();
    test_symbol_scanner_csharp();
    test_symbol_scanner_survives_garbage();
    test_reference_scanner_cpp();
    test_reference_scanner_csharp();
    test_reference_scanner_survives_garbage();
    test_syntax_utf8();
    test_symbol_colors();
    test_symbol_colors_large_solution();
}
