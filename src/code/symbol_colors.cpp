// symbol_colors.cpp - recolors identifiers the search index declares, and in
// C# the types of the reference assemblies.
#include "code/symbol_colors.h"
#include "code/syntax.h"

static u8 symbol_colors_kind(u32 kind) {
    switch (kind) {
    case SYMBOL_CLASS: case SYMBOL_STRUCT: case SYMBOL_UNION:
    case SYMBOL_INTERFACE: case SYMBOL_ENUM: case SYMBOL_TYPEDEF: return SYNTAX_TYPE;
    case SYMBOL_FUNCTION: return SYNTAX_FUNCTION;
    case SYMBOL_MACRO: return SYNTAX_PREPROCESSOR;
    case SYMBOL_ENUMERATOR: return SYNTAX_ENUMERATOR;
    default: return SYNTAX_TEXT;
    }
}

static b32 symbol_colors_start(char c) {
    u8 b = (u8)c;
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_' || b >= 0x80;
}

static b32 symbol_colors_continue(char c) {
    return symbol_colors_start(c) || (c >= '0' && c <= '9');
}

void symbol_colors_apply(SearchIndex* index, const char* text, u32 length, u8* kinds) {
    if (!index->initialized || atomic_load_u32(&index->symbol_count) == 0) return;
    for (u32 at = 0; at < length;) {
        if (kinds[at] != SYNTAX_TEXT || !symbol_colors_start(text[at]) ||
            (at > 0 && symbol_colors_continue(text[at - 1]) && kinds[at - 1] == SYNTAX_TEXT)) {
            ++at;
            continue;
        }
        u32 start = at++;
        while (at < length && kinds[at] == SYNTAX_TEXT && symbol_colors_continue(text[at])) ++at;
        u32 symbol = search_declared_name(index, text + start, at - start);
        if (symbol != INVALID_INDEX) memset(kinds + start, symbol_colors_kind(index->symbol_kind[symbol]), at - start);
    }
}

// ---------------------------------------------------------------------------
// C#: the reference assemblies' types.

enum ScToken {
    SC_END = 0,
    SC_IDENT,
    SC_PUNCT,
    SC_OTHER,    // a string or number
};

struct ScTok {
    u32  type;   // ScToken
    u32  start;
    u32  len;
    u8   kind;   // SyntaxKind of an identifier
    char c;      // the punctuation
};

static b32 sc_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

// The next token from `at`: comments and preprocessor lines are skipped.
static u32 sc_next(const char* text, u32 length, const u8* kinds, u32 at, ScTok* t) {
    while (at < length) {
        u8 k = kinds[at];
        char ch = text[at];
        if (k == SYNTAX_COMMENT) {
            ++at;
        } else if (k == SYNTAX_PREPROCESSOR) {
            // `#region Name`, `#if DEBUG`: the line is not code.
            while (at < length && text[at] != '\n' && kinds[at] != SYNTAX_COMMENT) ++at;
        } else if (sc_space(ch)) {
            ++at;
        } else {
            t->start = at;
            t->kind = k;
            t->c = 0;
            if (k == SYNTAX_STRING || k == SYNTAX_NUMBER) {
                while (at < length && kinds[at] == k) ++at;
                t->type = SC_OTHER;
            } else if (symbol_colors_start(ch)) {
                ++at;
                while (at < length && kinds[at] == k && symbol_colors_continue(text[at])) ++at;
                t->type = SC_IDENT;
            } else {
                ++at;
                t->type = SC_PUNCT;
                t->c = ch;
            }
            t->len = at - t->start;
            return at;
        }
    }
    t->type = SC_END;
    t->start = length;
    t->len = 0;
    return at;
}

static String sc_text(const char* text, const ScTok* t) {
    return str_make(text + t->start, t->len);
}

static b32 sc_keyword(const char* text, const ScTok* t, const char* word) {
    return t->type == SC_IDENT && t->kind == SYNTAX_KEYWORD && sc_text(text, t) == str_cstr(word);
}

static b32 sc_punct(const ScTok* t, char c) {
    return t->type == SC_PUNCT && t->c == c;
}

static void sc_see(u64* visible, u32 ns) {
    if (ns < DOTNET_MAX_NAMESPACES) visible[ns >> 6] |= 1ull << (ns & 63);
}

// The namespaces whose types the document sees unqualified: the implicit
// usings, its using directives and the namespaces it declares (with their
// parents).
static void sc_visible(const DotnetColors* c, const char* text, u32 length, const u8* kinds, u64* visible) {
    for (u32 i = 0; i < DOTNET_IMPLICIT_USINGS; ++i) {
        sc_see(visible, dotnet_colors_namespace_named(c, str_cstr(dotnet_implicit_usings[i])));
    }
    ScTok t;
    memset(&t, 0, sizeof(t));
    b32 starts = 1;   // a directive can start here
    for (u32 at = sc_next(text, length, kinds, 0, &t); t.type != SC_END; at = sc_next(text, length, kinds, at, &t)) {
        b32 is_namespace = sc_keyword(text, &t, "namespace");
        if (sc_keyword(text, &t, "global")) continue;   // `global using`
        if (!is_namespace && !(starts && sc_keyword(text, &t, "using"))) {
            starts = sc_punct(&t, ';') || sc_punct(&t, '{') || sc_punct(&t, '}') || sc_punct(&t, ']');
            continue;
        }
        // `using A.B;` (not `using static`, an alias, `using (...)` or
        // `using var`), `namespace A.B`.
        at = sc_next(text, length, kinds, at, &t);
        u32 ns = DOTNET_COLOR_ROOT;
        while (t.type == SC_IDENT && t.kind != SYNTAX_KEYWORD) {
            if (ns != INVALID_INDEX) ns = dotnet_colors_namespace(c, ns, sc_text(text, &t));
            if (is_namespace) sc_see(visible, ns);
            at = sc_next(text, length, kinds, at, &t);
            if (!sc_punct(&t, '.')) break;
            at = sc_next(text, length, kinds, at, &t);
        }
        if (!is_namespace && sc_punct(&t, ';')) sc_see(visible, ns);
        starts = sc_punct(&t, ';') || sc_punct(&t, '{');
        if (t.type == SC_END) break;
    }
}

// The type `name` names: of namespace `ns`, else of a visible namespace;
// in an attribute also `nameAttribute`.
static u32 sc_type(const DotnetColors* c, String name, u32 ns, const u64* visible, b32 attribute) {
    u32 type = ns != INVALID_INDEX ? dotnet_colors_type_in(c, ns, name) : dotnet_colors_type(c, name, visible);
    if (type != INVALID_INDEX || !attribute) return type;
    char full[256];
    String suffix = STR("Attribute");
    if (name.len + suffix.len > sizeof(full)) return INVALID_INDEX;
    memcpy(full, name.data, name.len);
    memcpy(full + name.len, suffix.data, suffix.len);
    String n = str_make(full, name.len + suffix.len);
    return ns != INVALID_INDEX ? dotnet_colors_type_in(c, ns, n) : dotnet_colors_type(c, n, visible);
}

enum ScResolved {
    SC_NOTHING = 0,
    SC_NAMESPACE,
    SC_TYPE,
    SC_GLOBAL,   // `global::`
};

void symbol_colors_apply_dotnet(const DotnetColors* c, const char* text, u32 length, u8* kinds) {
    if (!c || !c->type_count || !text || !kinds) return;
    u64 visible[DOTNET_MAX_NAMESPACES / 64];
    memset(visible, 0, sizeof(visible));
    sc_visible(c, text, length, kinds, visible);
    // What the identifier before a '.' resolved to, left to right.
    u32 resolved = SC_NOTHING, resolved_index = 0;  // the previous identifier
    u32 qualifier = SC_NOTHING, qualifier_index = 0; // before the '.' (when `member`)
    b32 member = 0;      // the token before is '.' or `global::`
    b32 after_new = 0;   // ... `new`
    b32 attribute = 0;   // an attribute's name can come (after '[', ',' or ':' in one)
    b32 in_brackets = 0; // inside [...] outside its parentheses
    u32 parens = 0;
    ScTok t;
    memset(&t, 0, sizeof(t));
    for (u32 at = sc_next(text, length, kinds, 0, &t); t.type != SC_END; at = sc_next(text, length, kinds, at, &t)) {
        if (t.type == SC_IDENT && t.kind != SYNTAX_KEYWORD) {
            String name = sc_text(text, &t);
            u32 r = SC_NOTHING, index = 0;
            u8 color = SYNTAX_TEXT;
            b32 call = after_new || attribute;   // where a type looks like a call
            if (!member) {
                u32 type = sc_type(c, name, INVALID_INDEX, visible, attribute);
                u32 ns = type == INVALID_INDEX ? dotnet_colors_namespace(c, DOTNET_COLOR_ROOT, name) : INVALID_INDEX;
                if (type != INVALID_INDEX) {
                    r = SC_TYPE;
                    index = type;
                    color = SYNTAX_TYPE;
                } else if (ns != INVALID_INDEX) {
                    r = SC_NAMESPACE;
                    index = ns;
                }
            } else if (qualifier == SC_NAMESPACE || qualifier == SC_GLOBAL) {
                u32 parent = qualifier == SC_GLOBAL ? DOTNET_COLOR_ROOT : qualifier_index;
                u32 ns = dotnet_colors_namespace(c, parent, name);
                u32 type = ns == INVALID_INDEX && qualifier == SC_NAMESPACE
                               ? sc_type(c, name, qualifier_index, visible, attribute) : INVALID_INDEX;
                if (ns != INVALID_INDEX) {
                    r = SC_NAMESPACE;
                    index = ns;
                } else if (type != INVALID_INDEX) {
                    r = SC_TYPE;
                    index = type;
                    color = SYNTAX_TYPE;
                }
                call = 1;   // nothing but a type follows a namespace
            } else if (qualifier == SC_TYPE && c->type_kind[qualifier_index] == SYMBOL_ENUM &&
                       dotnet_colors_value(c, qualifier_index, name)) {
                color = SYNTAX_ENUMERATOR;
                call = 0;
            }
            b32 paint = t.kind == SYNTAX_TEXT || (t.kind == SYNTAX_FUNCTION && call && color == SYNTAX_TYPE);
            if (color != SYNTAX_TEXT && paint) memset(kinds + t.start, color, t.len);
            resolved = r;
            resolved_index = index;
            member = after_new = attribute = 0;
            continue;
        }
        if (sc_keyword(text, &t, "global")) {
            // `global::` starts from the top-level namespaces.
            u32 colons = at;
            while (colons < length && sc_space(text[colons])) ++colons;
            if (length - colons >= 2 && text[colons] == ':' && text[colons + 1] == ':') {
                at = colons + 2;
                member = 1;
                qualifier = SC_GLOBAL;
                after_new = attribute = 0;
                resolved = SC_NOTHING;
                continue;
            }
        }
        after_new = sc_keyword(text, &t, "new");
        if (sc_punct(&t, '.')) {
            member = 1;
            qualifier = resolved;
            qualifier_index = resolved_index;
        } else {
            member = 0;
        }
        if (sc_punct(&t, '[')) {
            in_brackets = 1;
            parens = 0;
        } else if (sc_punct(&t, ']')) {
            in_brackets = 0;
        } else if (in_brackets && sc_punct(&t, '(')) {
            ++parens;
        } else if (in_brackets && parens && sc_punct(&t, ')')) {
            --parens;
        }
        attribute = in_brackets && !parens && (sc_punct(&t, '[') || sc_punct(&t, ',') || sc_punct(&t, ':'));
        resolved = SC_NOTHING;
    }
}
