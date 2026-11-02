// symbol_colors.cpp - recolors identifiers the search index declares, and in
// C# the types of the reference assemblies.
#include "code/symbol_colors.h"
#include "code/syntax.h"

// C# types color as Visual Studio classifies them: interfaces and enums,
// structs, and the rest.
static u8 symbol_colors_csharp_type(u32 kind) {
    switch (kind) {
    case SYMBOL_INTERFACE: case SYMBOL_ENUM: return SYNTAX_INTERFACE;
    case SYMBOL_STRUCT: return SYNTAX_STRUCT;
    default: return SYNTAX_TYPE;
    }
}

static b32 symbol_colors_is_type(u8 color) {
    return color == SYNTAX_TYPE || color == SYNTAX_INTERFACE || color == SYNTAX_STRUCT;
}

static u8 symbol_colors_kind(u32 kind, b32 csharp) {
    if (csharp && (kind == SYMBOL_INTERFACE || kind == SYMBOL_ENUM || kind == SYMBOL_STRUCT)) {
        return symbol_colors_csharp_type(kind);
    }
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

void symbol_colors_apply(SearchIndex* index, const char* text, u32 length, u8* kinds, b32 csharp) {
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
        if (symbol != INVALID_INDEX) memset(kinds + start, symbol_colors_kind(index->symbol_kind[symbol], csharp), at - start);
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
                    color = symbol_colors_csharp_type(c->type_kind[type]);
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
                    color = symbol_colors_csharp_type(c->type_kind[type]);
                }
                call = 1;   // nothing but a type follows a namespace
            } else if (qualifier == SC_TYPE && c->type_kind[qualifier_index] == SYMBOL_ENUM &&
                       dotnet_colors_value(c, qualifier_index, name)) {
                color = SYNTAX_ENUMERATOR;
                call = 0;
            }
            b32 paint = t.kind == SYNTAX_TEXT || (t.kind == SYNTAX_FUNCTION && call && symbol_colors_is_type(color));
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

// ---------------------------------------------------------------------------
// C#: locals and parameters.

#define SC_MAX_LOCALS 512     // names in scope at once; more are not colored
#define SC_MAX_BLOCKS 256     // nested braces tracked; deeper ones count as code
#define SC_TYPE_TOKENS 64     // a type is at most this many tokens

struct ScLocal {
    u32 start;   // the declaring token, in the text
    u32 len;
    u32 depth;   // in scope while the brace depth is at least this
};

struct ScBlock {
    b32 type_body;   // a namespace's or type's body, where declarations are members
    u32 parens;      // the paren depth outside it
    b32 declaring;   // ... and whether a declaration statement was open there
};

struct ScLocals {
    ScLocal locals[SC_MAX_LOCALS];
    u32     count;
    ScBlock blocks[SC_MAX_BLOCKS];
};

// The keywords that stand where a local's type does: `var x`, and the
// range variables of a query (`from x in`, `let x =`, `join x in`).
static b32 sc_declarer(const char* text, const ScTok* t) {
    return sc_keyword(text, t, "var") || sc_keyword(text, t, "from") || sc_keyword(text, t, "let") ||
           sc_keyword(text, t, "join");
}

// An identifier a name can be: not a keyword, and not colored as a
// function (named before '(').
static b32 sc_name(const ScTok* t) {
    return t->type == SC_IDENT && (t->kind == SYNTAX_TEXT || t->kind == SYNTAX_VARIABLE);
}

// A token a type can start with: a name, a type the lexer or the passes
// before colored (`int`, `List`, `IChatClient`), or `var` and its kind.
static b32 sc_type_start(const char* text, const ScTok* t) {
    if (t->type != SC_IDENT) return 0;
    if (t->kind == SYNTAX_KEYWORD) return sc_declarer(text, t);
    return t->kind == SYNTAX_TEXT || symbol_colors_is_type(t->kind);
}

// Whether the type starting at token `first` (which ended at `at`) is
// followed by the name of a declaration: `Type name` and then what can
// follow one (below). *name gets the name.
static b32 sc_declaration(const char* text, u32 length, const u8* kinds, const ScTok* first, u32 at, ScTok* name) {
    ScTok t;
    memset(&t, 0, sizeof(t));
    b32 simple = sc_declarer(text, first);   // `var` takes no generic arguments
    at = sc_next(text, length, kinds, at, &t);
    for (u32 tokens = 0; tokens < SC_TYPE_TOKENS; ++tokens) {
        if (!simple && sc_punct(&t, '.')) {
            // A qualified name: Ns.Type.
            at = sc_next(text, length, kinds, at, &t);
            if (!sc_type_start(text, &t) || t.kind == SYNTAX_KEYWORD) return 0;
            at = sc_next(text, length, kinds, at, &t);
        } else if (!simple && sc_punct(&t, '<')) {
            // Generic arguments: names, types, '.', ',', '?', '[', ']' and
            // nested '<' '>' up to the matching '>'.
            u32 depth = 1;
            while (depth && tokens++ < SC_TYPE_TOKENS) {
                at = sc_next(text, length, kinds, at, &t);
                if (sc_punct(&t, '<')) ++depth;
                else if (sc_punct(&t, '>')) --depth;
                else if (!(sc_type_start(text, &t) && t.kind != SYNTAX_KEYWORD) && !sc_punct(&t, '.') &&
                         !sc_punct(&t, ',') && !sc_punct(&t, '?') && !sc_punct(&t, '[') && !sc_punct(&t, ']')) {
                    return 0;
                }
            }
            if (depth) return 0;
            at = sc_next(text, length, kinds, at, &t);
        } else if (!simple && (sc_punct(&t, '?') || sc_punct(&t, '*'))) {
            at = sc_next(text, length, kinds, at, &t);
        } else if (!simple && sc_punct(&t, '[')) {
            // An array: [], [,].
            at = sc_next(text, length, kinds, at, &t);
            while (sc_punct(&t, ',') && tokens++ < SC_TYPE_TOKENS) at = sc_next(text, length, kinds, at, &t);
            if (!sc_punct(&t, ']')) return 0;
            at = sc_next(text, length, kinds, at, &t);
        } else {
            break;
        }
    }
    if (!sc_name(&t)) return 0;
    *name = t;
    ScTok after;
    memset(&after, 0, sizeof(after));
    u32 end = sc_next(text, length, kinds, at, &after);
    if (sc_punct(&after, '=')) return end >= length || text[end] != '=';   // `=`, a pattern's `=>`
    // `;`, `,`, `)`, `foreach (T x in`, and patterns: `case T x:`,
    // `x is T y && ...`, `case T x when`.
    return sc_punct(&after, ';') || sc_punct(&after, ',') || sc_punct(&after, ')') || sc_punct(&after, ':') ||
           sc_punct(&after, '&') || sc_punct(&after, '|') || sc_keyword(text, &after, "in") ||
           sc_keyword(text, &after, "when");
}

static void sc_declare(ScLocals* l, u8* kinds, const ScTok* name, u32 depth) {
    memset(kinds + name->start, SYNTAX_VARIABLE, name->len);
    if (l->count >= SC_MAX_LOCALS) return;   // full: later uses stay uncolored
    ScLocal* local = &l->locals[l->count++];
    local->start = name->start;
    local->len = name->len;
    local->depth = depth;
}

static b32 sc_is_local(const ScLocals* l, const char* text, const ScTok* t) {
    for (u32 i = l->count; i-- > 0;) {
        const ScLocal* local = &l->locals[i];
        if (local->len == t->len && text[local->start] == text[t->start] &&
            memcmp(text + local->start, text + t->start, t->len) == 0) {
            return 1;
        }
    }
    return 0;
}

// Leaves the scopes deeper than `depth`.
static void sc_leave(ScLocals* l, u32 depth) {
    while (l->count && l->locals[l->count - 1].depth > depth) --l->count;
}

// Whether `class`, `struct`, `interface`, `enum`, `record` or `namespace`
// at `t` starts a declaration (it is followed by its name: not the `class`
// of a `where T : class` constraint).
static b32 sc_type_keyword(const char* text, u32 length, const u8* kinds, const ScTok* t, u32 at) {
    if (!(sc_keyword(text, t, "class") || sc_keyword(text, t, "struct") || sc_keyword(text, t, "interface") ||
          sc_keyword(text, t, "enum") || sc_keyword(text, t, "record") || sc_keyword(text, t, "namespace"))) {
        return 0;
    }
    ScTok next;
    memset(&next, 0, sizeof(next));
    sc_next(text, length, kinds, at, &next);
    return next.type == SC_IDENT && (next.kind != SYNTAX_KEYWORD || sc_keyword(text, &next, "class") ||
                                     sc_keyword(text, &next, "struct"));
}

void symbol_colors_apply_locals(const char* text, u32 length, u8* kinds) {
    if (!text || !kinds) return;
    ScLocals scopes;
    ScLocals* l = &scopes;
    l->count = 0;
    // The file's own scope is code: top-level statements.
    u32 depth = 0;
    l->blocks[0].type_body = 0;
    l->blocks[0].parens = 0;
    l->blocks[0].declaring = 0;
    u32 parens = 0;
    b32 type_ahead = 0;   // a type or namespace declaration started: its '{' is a type body
    b32 declaring = 0;    // a declaration statement is open at paren depth 0 (`int a = 1, b`)
    b32 member = 0;       // the token before is '.'
    ScTok prev;
    memset(&prev, 0, sizeof(prev));
    ScTok t;
    memset(&t, 0, sizeof(t));
    for (u32 at = sc_next(text, length, kinds, 0, &t); t.type != SC_END;
         prev = t, at = sc_next(text, length, kinds, at, &t)) {
        b32 body = depth < SC_MAX_BLOCKS && l->blocks[depth].type_body;
        b32 was_member = member;
        member = sc_punct(&t, '.');
        if (t.type == SC_IDENT) {
            if (sc_type_keyword(text, length, kinds, &t, at)) {
                type_ahead = 1;
                continue;
            }
            // A use: a name in scope, not a member (`x.name`).
            if (!was_member && sc_name(&t) && kinds[t.start] == SYNTAX_TEXT && sc_is_local(l, text, &t)) {
                memset(kinds + t.start, SYNTAX_VARIABLE, t.len);
            }
            // A declaration: a local in code, a parameter in parentheses
            // (members of a type body are not locals).
            ScTok name;
            memset(&name, 0, sizeof(name));
            b32 after_name = prev.type == SC_IDENT && prev.kind != SYNTAX_KEYWORD;
            b32 declarer = sc_declarer(text, &t);   // `let x` follows a query's last name
            if ((!body || parens) && !was_member && (!after_name || declarer) && sc_type_start(text, &t) &&
                sc_declaration(text, length, kinds, &t, at, &name)) {
                // Parentheses (parameters, `for`, `foreach`, `catch`,
                // `using`) scope to the block or statement after them; `out`
                // variables and patterns to the enclosing block, as in C#.
                b32 expression = sc_keyword(text, &prev, "out") || sc_keyword(text, &prev, "is");
                sc_declare(l, kinds, &name, parens && !expression ? depth + 1 : depth);
                if (!parens) declaring = 1;
            }
            // A lambda's parameter: `x =>` (not a property `T Name =>`).
            u32 arrow = at;
            while (arrow < length && sc_space(text[arrow])) ++arrow;
            b32 after_type = after_name || prev.kind == SYNTAX_TYPE || sc_punct(&prev, '>') || sc_punct(&prev, ']') ||
                             sc_punct(&prev, '?') || symbol_colors_is_type(prev.kind);
            if (sc_name(&t) && !was_member && !after_type && length - arrow >= 2 && text[arrow] == '=' &&
                text[arrow + 1] == '>') {
                sc_declare(l, kinds, &t, depth + 1);
            }
            continue;
        }
        if (sc_punct(&t, '(')) {
            ++parens;
            // `(a, b) =>`: a lambda's parameters without types; `var (a, b) =`:
            // a deconstruction's locals.
            u32 scan = at;
            ScTok p;
            memset(&p, 0, sizeof(p));
            u32 names = 0;
            b32 lambda = 0, deconstruct = 0;
            for (u32 n = 0; n < SC_TYPE_TOKENS; ++n) {
                scan = sc_next(text, length, kinds, scan, &p);
                if (sc_name(&p)) {
                    ++names;
                    scan = sc_next(text, length, kinds, scan, &p);
                }
                if (sc_punct(&p, ',')) continue;
                if (sc_punct(&p, ')')) {
                    while (scan < length && sc_space(text[scan])) ++scan;
                    lambda = names && length - scan >= 2 && text[scan] == '=' && text[scan + 1] == '>';
                    deconstruct = names && sc_keyword(text, &prev, "var") && scan < length && text[scan] == '=' &&
                                  (length - scan < 2 || text[scan + 1] != '=');
                }
                break;
            }
            if (lambda || deconstruct) {
                scan = at;
                for (u32 n = 0; n < names * 2; ++n) {
                    scan = sc_next(text, length, kinds, scan, &p);
                    if (sc_name(&p)) sc_declare(l, kinds, &p, lambda ? depth + 1 : depth);
                }
            }
        } else if (sc_punct(&t, ')')) {
            if (parens) --parens;
        } else if (sc_punct(&t, ',') && declaring && !parens) {
            // `int a = 1, b = 2;`: the next name is declared too.
            ScTok name, after;
            memset(&name, 0, sizeof(name));
            memset(&after, 0, sizeof(after));
            u32 end = sc_next(text, length, kinds, sc_next(text, length, kinds, at, &name), &after);
            b32 assigned = sc_punct(&after, '=') && (end >= length || (text[end] != '=' && text[end] != '>'));
            if (sc_name(&name) && (assigned || sc_punct(&after, ',') || sc_punct(&after, ';'))) {
                sc_declare(l, kinds, &name, depth);
            }
        } else if (sc_punct(&t, ';')) {
            // A statement ended: what its parentheses declared goes
            // (`for (...) x++;`, `void F(int a);`). A file-scoped namespace
            // makes the rest of the file a type body.
            if (!parens) {
                sc_leave(l, depth);
                declaring = 0;
                if (type_ahead && depth == 0) l->blocks[0].type_body = 1;
            }
            type_ahead = 0;
        } else if (sc_punct(&t, '{')) {
            if (depth + 1 < SC_MAX_BLOCKS) {
                ScBlock* b = &l->blocks[depth + 1];
                b->type_body = type_ahead;
                b->parens = parens;
                b->declaring = declaring;
            }
            ++depth;
            parens = 0;
            declaring = 0;
            type_ahead = 0;
        } else if (sc_punct(&t, '}')) {
            if (depth) {
                if (depth < SC_MAX_BLOCKS) {
                    parens = l->blocks[depth].parens;
                    declaring = l->blocks[depth].declaring;
                }
                --depth;
            }
            sc_leave(l, depth);
            type_ahead = 0;
        }
    }
}
