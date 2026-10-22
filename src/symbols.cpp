// symbols.cpp - lexical declaration scanner (see symbols.h).
#include "symbols.h"

enum TokenType : u8 {
    TOK_EOF = 0,
    TOK_IDENT,
    TOK_NUMBER,
    TOK_STRING,
    TOK_PUNCT,         // c holds the character; "::" is ':' with len 2
    TOK_GROUP_PAREN,   // a skipped (...) group
    TOK_GROUP_BRACKET, // a skipped [...] group
    TOK_GROUP_BRACE,   // a skipped {...} initializer
};

struct Token {
    u32  start;
    u32  len;
    u32  line;
    u32  inner_start; // "(*name)" declarator inside a paren group
    u32  inner_len;
    u32  inner_line;
    TokenType type;
    char c;
};

enum ScopeKind : u8 {
    SCOPE_DECL = 0, // file, namespace, extern "C"
    SCOPE_CLASS,
    SCOPE_ENUM,
};

struct Scope {
    u32 symbol;     // parent for symbols declared inside
    u32 name_start; // class name, for constructor detection
    u32 name_len;
    ScopeKind kind;
    u8  typedef_body; // "typedef struct { ... } Name;"
};

#define SCANNER_MAX_SCOPES 64
#define SCANNER_MAX_STATEMENT 96

struct Scanner {
    const char*    text;
    u32            len;
    u32            pos;
    u32            line;
    b32            at_line_start;
    SourceLanguage lang;
    b32            has_pending;
    Token          pending;

    ScannedSymbol* out;
    u32            count;
    u32            capacity;
    b32            truncated;

    Scope scopes[SCANNER_MAX_SCOPES];
    u32   depth;

    Token stmt[SCANNER_MAX_STATEMENT];
    u32   n;
    u32   equals_index;
    b32   has_equals;
    b32   saw_paren;
    b32   init_list;
    b32   in_operator;
    b32   after_type_body;
    b32   after_typedef_body;
    b32   enum_expect;
};

static inline b32 ident_start(char c) {
    u8 u = (u8)c;
    return (u8)((u | 32) - 'a') < 26 || c == '_' || u >= 0x80;
}

static inline b32 ident_char(char c) {
    return ident_start(c) || (u8)(c - '0') < 10;
}

static inline b32 hspace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

static b32 word_eq(const char* text, u32 start, u32 len, const char* word) {
    u32 i = 0;
    for (; i < len; ++i) {
        if (word[i] != text[start + i]) return 0;
    }
    return word[i] == 0;
}

static b32 tok_is(Scanner* sc, const Token* t, const char* word) {
    return t->type == TOK_IDENT && word_eq(sc->text, t->start, t->len, word);
}

static b32 tok_in(Scanner* sc, const Token* t, const char* const* words, u32 count) {
    if (t->type != TOK_IDENT) return 0;
    for (u32 i = 0; i < count; ++i) {
        if (word_eq(sc->text, t->start, t->len, words[i])) return 1;
    }
    return 0;
}

static inline b32 tok_punct(const Token* t, char c) {
    return t->type == TOK_PUNCT && t->len == 1 && t->c == c;
}

static inline b32 tok_scope_op(const Token* t) {
    return t->type == TOK_PUNCT && t->len == 2 && t->c == ':';
}

static u32 emit(Scanner* sc, u32 kind, u32 start, u32 end, u32 line) {
    if (end <= start) return INVALID_INDEX;
    if (sc->count >= sc->capacity) {
        sc->truncated = 1;
        return INVALID_INDEX;
    }
    ScannedSymbol* s = &sc->out[sc->count];
    s->name_start = start;
    s->name_len = end - start;
    s->line = line;
    s->parent = sc->scopes[sc->depth - 1].symbol;
    s->kind = (u8)kind;
    return sc->count++;
}

static u32 emit_token(Scanner* sc, u32 kind, const Token* t) {
    return emit(sc, kind, t->start, t->start + t->len, t->line);
}

// ---------------------------------------------------------------------------
// Lexer

static void skip_block_comment(Scanner* sc) {
    const char* s = sc->text;
    u32 n = sc->len;
    u32 p = sc->pos + 2;
    while (p < n) {
        if (s[p] == '*' && p + 1 < n && s[p + 1] == '/') {
            p += 2;
            sc->pos = p;
            return;
        }
        if (s[p] == '\n') ++sc->line;
        ++p;
    }
    sc->pos = n;
}

// Skips a '"' or '\'' literal on one line; unterminated literals end at the
// newline (which is not consumed).
static void skip_quoted(Scanner* sc, char quote) {
    const char* s = sc->text;
    u32 n = sc->len;
    u32 p = sc->pos + 1;
    while (p < n) {
        char c = s[p];
        if (c == '\\') {
            if (p + 1 < n && s[p + 1] == '\n') ++sc->line;
            p += 2;
            continue;
        }
        if (c == quote) {
            sc->pos = p + 1;
            return;
        }
        if (c == '\n') break;
        ++p;
    }
    sc->pos = p < n ? p : n;
}

// C++ R"delim( ... )delim" with pos at the opening quote.
static void skip_raw_string(Scanner* sc) {
    const char* s = sc->text;
    u32 n = sc->len;
    u32 p = sc->pos + 1;
    u32 delim_start = p;
    while (p < n && s[p] != '(' && p - delim_start < 16 && s[p] != '\n') ++p;
    if (p >= n || s[p] != '(') {
        skip_quoted(sc, '"');
        return;
    }
    u32 delim_len = p - delim_start;
    ++p;
    while (p < n) {
        if (s[p] == ')' && p + delim_len + 1 < n && memcmp(s + p + 1, s + delim_start, delim_len) == 0 &&
            s[p + 1 + delim_len] == '"') {
            sc->pos = p + delim_len + 2;
            return;
        }
        if (s[p] == '\n') ++sc->line;
        ++p;
    }
    sc->pos = n;
}

// C# @"..." with pos at the opening quote ("" escapes a quote).
static void skip_verbatim_string(Scanner* sc) {
    const char* s = sc->text;
    u32 n = sc->len;
    u32 p = sc->pos + 1;
    while (p < n) {
        if (s[p] == '"') {
            if (p + 1 < n && s[p + 1] == '"') {
                p += 2;
                continue;
            }
            sc->pos = p + 1;
            return;
        }
        if (s[p] == '\n') ++sc->line;
        ++p;
    }
    sc->pos = n;
}

// C# """raw""" with pos at the first of `quotes` (>= 3) quotes.
static void skip_csharp_raw_string(Scanner* sc, u32 quotes) {
    const char* s = sc->text;
    u32 n = sc->len;
    u32 p = sc->pos + quotes;
    while (p < n) {
        if (s[p] == '"') {
            u32 run = 0;
            while (p + run < n && s[p + run] == '"') ++run;
            if (run >= quotes) {
                sc->pos = p + run;
                return;
            }
            p += run;
            continue;
        }
        if (s[p] == '\n') ++sc->line;
        ++p;
    }
    sc->pos = n;
}

// Skips the rest of a preprocessor line, honoring line continuations and
// comments. Stops at (does not consume) the terminating newline.
static void skip_line_rest(Scanner* sc) {
    const char* s = sc->text;
    u32 n = sc->len;
    while (sc->pos < n) {
        char c = s[sc->pos];
        if (c == '\n') return;
        if (c == '\\') {
            u32 p = sc->pos + 1;
            if (p < n && s[p] == '\r') ++p;
            if (p < n && s[p] == '\n') {
                sc->pos = p + 1;
                ++sc->line;
                continue;
            }
        } else if (c == '/' && sc->pos + 1 < n && s[sc->pos + 1] == '*') {
            skip_block_comment(sc);
            continue;
        } else if (c == '/' && sc->pos + 1 < n && s[sc->pos + 1] == '/') {
            while (sc->pos < n && s[sc->pos] != '\n') ++sc->pos;
            return;
        } else if (c == '"' || c == '\'') {
            skip_quoted(sc, c);
            continue;
        }
        ++sc->pos;
    }
}

static void skip_hspace(Scanner* sc) {
    while (sc->pos < sc->len && hspace(sc->text[sc->pos])) ++sc->pos;
}

static String read_word(Scanner* sc) {
    u32 start = sc->pos;
    while (sc->pos < sc->len && ident_char(sc->text[sc->pos])) ++sc->pos;
    return str_make(sc->text + start, sc->pos - start);
}

static b32 is_if_directive(String word) {
    return word == STR("if") || word == STR("ifdef") || word == STR("ifndef");
}

static b32 is_else_directive(String word) {
    return word == STR("else") || word == STR("elif") || word == STR("elifdef") || word == STR("elifndef");
}

// Skips whole lines until the #endif closing the current conditional group or,
// when `stop_at_else`, an #else/#elif of the same group (whose branch is then
// active). Called with pos at the end of a directive line.
static void skip_conditional(Scanner* sc, b32 stop_at_else) {
    const char* s = sc->text;
    u32 nested = 0;
    while (sc->pos < sc->len) {
        if (s[sc->pos] == '\n') {
            ++sc->pos;
            ++sc->line;
        }
        skip_hspace(sc);
        if (sc->pos < sc->len && s[sc->pos] == '#') {
            ++sc->pos;
            skip_hspace(sc);
            String word = read_word(sc);
            if (is_if_directive(word)) {
                ++nested;
            } else if (word == STR("endif")) {
                if (nested == 0) {
                    skip_line_rest(sc);
                    return;
                }
                --nested;
            } else if (nested == 0 && stop_at_else && is_else_directive(word)) {
                skip_line_rest(sc);
                return;
            }
        }
        skip_line_rest(sc);
    }
}

// Handles a directive with pos at '#'. #define names become macro symbols;
// "#if 0" blocks and every #else/#elif alternative are skipped so that each
// conditional contributes one balanced branch.
static void preprocessor(Scanner* sc) {
    ++sc->pos;
    skip_hspace(sc);
    String word = read_word(sc);
    if (word == STR("define")) {
        skip_hspace(sc);
        u32 line = sc->line;
        u32 start = sc->pos;
        String name = read_word(sc);
        if (name.len && ident_start(name.data[0])) {
            u32 saved = sc->depth;
            sc->depth = 1; // macros are global
            emit(sc, SYMBOL_MACRO, start, start + name.len, line);
            sc->depth = saved;
        }
    } else if (word == STR("if")) {
        skip_hspace(sc);
        if (sc->pos < sc->len && sc->text[sc->pos] == '0' &&
            (sc->pos + 1 >= sc->len || !ident_char(sc->text[sc->pos + 1]))) {
            skip_line_rest(sc);
            skip_conditional(sc, 1);
            return;
        }
    } else if (is_else_directive(word)) {
        skip_line_rest(sc);
        skip_conditional(sc, 0);
        return;
    }
    skip_line_rest(sc);
}

static void lex_next(Scanner* sc, Token* t) {
    if (sc->has_pending) {
        *t = sc->pending;
        sc->has_pending = 0;
        return;
    }
    const char* s = sc->text;
    u32 n = sc->len;
    t->inner_len = 0;
    for (;;) {
        if (sc->pos >= n) {
            t->type = TOK_EOF;
            t->start = n;
            t->len = 0;
            t->line = sc->line;
            return;
        }
        char c = s[sc->pos];
        if (c == '\n') {
            ++sc->line;
            ++sc->pos;
            sc->at_line_start = 1;
            continue;
        }
        if (hspace(c)) {
            ++sc->pos;
            continue;
        }
        if (c == '/' && sc->pos + 1 < n) {
            if (s[sc->pos + 1] == '/') {
                while (sc->pos < n && s[sc->pos] != '\n') ++sc->pos;
                continue;
            }
            if (s[sc->pos + 1] == '*') {
                skip_block_comment(sc);
                continue;
            }
        }
        if (c == '#' && sc->at_line_start) {
            preprocessor(sc);
            continue;
        }
        if (c == '\\') {
            ++sc->pos;
            continue;
        }
        sc->at_line_start = 0;
        t->start = sc->pos;
        t->line = sc->line;
        b32 csharp = sc->lang == SOURCE_CSHARP;

        if (ident_start(c) || (csharp && c == '@' && sc->pos + 1 < n && ident_start(s[sc->pos + 1]))) {
            ++sc->pos;
            while (sc->pos < n && ident_char(s[sc->pos])) ++sc->pos;
            u32 len = sc->pos - t->start;
            if (!csharp && sc->pos < n && (s[sc->pos] == '"' || s[sc->pos] == '\'') && len <= 3) {
                const char* w = s + t->start;
                b32 raw = s[sc->pos] == '"' && w[len - 1] == 'R' &&
                          (len == 1 || (len == 2 && (w[0] == 'L' || w[0] == 'u' || w[0] == 'U')) ||
                           (len == 3 && w[0] == 'u' && w[1] == '8'));
                b32 prefix = (len == 1 && (w[0] == 'L' || w[0] == 'u' || w[0] == 'U')) ||
                             (len == 2 && w[0] == 'u' && w[1] == '8');
                if (raw) {
                    skip_raw_string(sc);
                    t->type = TOK_STRING;
                    t->len = sc->pos - t->start;
                    return;
                }
                if (prefix) {
                    skip_quoted(sc, s[sc->pos]);
                    t->type = TOK_STRING;
                    t->len = sc->pos - t->start;
                    return;
                }
            }
            t->type = TOK_IDENT;
            t->len = len;
            return;
        }
        if ((u8)(c - '0') < 10 || (c == '.' && sc->pos + 1 < n && (u8)(s[sc->pos + 1] - '0') < 10)) {
            ++sc->pos;
            while (sc->pos < n) {
                char d = s[sc->pos];
                if (ident_char(d) || d == '.') {
                    ++sc->pos;
                } else if (d == '\'' && !csharp && sc->pos + 1 < n && ident_char(s[sc->pos + 1])) {
                    ++sc->pos;
                } else if ((d == '+' || d == '-') && ((s[sc->pos - 1] | 32) == 'e' || (s[sc->pos - 1] | 32) == 'p')) {
                    ++sc->pos;
                } else {
                    break;
                }
            }
            t->type = TOK_NUMBER;
            t->len = sc->pos - t->start;
            return;
        }
        if (c == '"') {
            u32 run = 0;
            while (csharp && sc->pos + run < n && s[sc->pos + run] == '"') ++run;
            if (run >= 3) skip_csharp_raw_string(sc, run);
            else skip_quoted(sc, '"');
            t->type = TOK_STRING;
            t->len = sc->pos - t->start;
            return;
        }
        if (c == '\'') {
            skip_quoted(sc, '\'');
            t->type = TOK_STRING;
            t->len = sc->pos - t->start;
            return;
        }
        if (csharp && (c == '@' || c == '$')) {
            // @"..", $"..", $@"..", @$"..", $"""..""" and $$"""..."""
            u32 p = sc->pos;
            b32 verbatim = 0;
            while (p < n && (s[p] == '@' || s[p] == '$')) {
                verbatim |= s[p] == '@';
                ++p;
            }
            if (p < n && s[p] == '"') {
                sc->pos = p;
                u32 run = 0;
                while (sc->pos + run < n && s[sc->pos + run] == '"') ++run;
                if (run >= 3) skip_csharp_raw_string(sc, run);
                else if (verbatim) skip_verbatim_string(sc);
                else skip_quoted(sc, '"');
                t->type = TOK_STRING;
                t->len = sc->pos - t->start;
                return;
            }
        }
        if (c == ':' && sc->pos + 1 < n && s[sc->pos + 1] == ':') {
            sc->pos += 2;
            t->type = TOK_PUNCT;
            t->c = ':';
            t->len = 2;
            return;
        }
        ++sc->pos;
        t->type = TOK_PUNCT;
        t->c = c;
        t->len = 1;
        return;
    }
}

static void unget(Scanner* sc, Token* t) {
    sc->pending = *t;
    sc->has_pending = 1;
}

// Consumes through the '}' matching an already consumed '{'.
static void skip_braces(Scanner* sc) {
    u32 depth = 1;
    Token t;
    for (;;) {
        lex_next(sc, &t);
        if (t.type == TOK_EOF) return;
        if (t.type != TOK_PUNCT || t.len != 1) continue;
        if (t.c == '{') {
            ++depth;
        } else if (t.c == '}') {
            if (--depth == 0) return;
        }
    }
}

// Consumes through the closer matching an already consumed '(' or '[' and
// turns `group` into a group token covering it. Records the declarator name
// of "(*name)" style groups.
static void skip_group(Scanner* sc, Token* group, char open, char close) {
    group->type = open == '(' ? TOK_GROUP_PAREN : TOK_GROUP_BRACKET;
    group->inner_len = 0;
    u32 depth = 1;
    u32 braces = 0;
    u32 index = 0;     // token index at depth 1
    b32 pointer = 0;   // first token at depth 1 is * & ^
    b32 after_star = 0;
    Token t;
    for (;;) {
        lex_next(sc, &t);
        if (t.type == TOK_EOF) break;
        if (t.type == TOK_PUNCT && t.len == 1) {
            if (t.c == open) {
                ++depth;
            } else if (t.c == close) {
                if (--depth == 0) {
                    group->len = t.start + 1 - group->start;
                    return;
                }
            } else if (t.c == '{') {
                ++braces;
            } else if (t.c == '}') {
                if (braces == 0) {
                    // Unbalanced: let the caller see the brace.
                    unget(sc, &t);
                    break;
                }
                --braces;
            }
        }
        if (depth == 1 && braces == 0 && open == '(') {
            b32 star = t.type == TOK_PUNCT && t.len == 1 && (t.c == '*' || t.c == '&' || t.c == '^');
            if (index == 0) pointer = star;
            if (pointer && after_star && t.type == TOK_IDENT && !group->inner_len) {
                group->inner_start = t.start;
                group->inner_len = t.len;
                group->inner_line = t.line;
            }
            after_star = star;
            ++index;
        }
    }
    group->len = sc->pos - group->start;
}

// Consumes a template parameter list after an already consumed '<'.
static void skip_angles(Scanner* sc) {
    u32 depth = 1;
    Token t;
    for (;;) {
        lex_next(sc, &t);
        if (t.type == TOK_EOF) return;
        if (t.type != TOK_PUNCT || t.len != 1) continue;
        if (t.c == '<') {
            ++depth;
        } else if (t.c == '>') {
            if (--depth == 0) return;
        } else if (t.c == '(' || t.c == '[') {
            Token g = t;
            skip_group(sc, &g, t.c, t.c == '(' ? ')' : ']');
        } else if (t.c == ';' || t.c == '{' || t.c == '}') {
            unget(sc, &t);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Declarations

static const char* const k_access_words[] = {
    "public", "private", "protected", "slots", "signals", "Q_SLOTS", "Q_SIGNALS",
};

static const char* const k_postfix_words[] = {
    "const", "noexcept", "override", "final", "throw", "volatile", "mutable", "requires", "where", "sealed",
    "try", "default", "delete",
};

static const char* const k_not_function_names[] = {
    "if", "for", "while", "switch", "catch", "return", "sizeof", "alignof", "alignas", "decltype", "typeof",
    "__declspec", "__attribute__", "__attribute", "noexcept", "throw", "static_assert", "new", "delete", "typeid",
    "requires", "__pragma", "_Pragma", "nameof", "using", "default", "void", "int", "char", "bool", "short",
    "long", "float", "double", "signed", "unsigned", "auto", "const", "volatile", "case", "goto", "explicit",
    "_Alignas", "__declspec", "lock", "fixed", "checked", "unchecked", "base", "this", "where",
};

static const char* const k_not_variable_names[] = {
    "const", "volatile", "override", "final", "default", "delete", "public", "private", "protected", "internal",
    "static", "inline", "virtual", "explicit", "extern", "mutable", "constexpr", "consteval", "constinit",
    "return", "else", "noexcept", "true", "false", "nullptr", "null", "this", "int", "char", "void", "bool",
    "short", "long", "float", "double", "signed", "unsigned", "auto", "sealed", "abstract", "readonly", "unsafe",
    "new", "operator", "throw", "break", "continue", "do", "struct", "class", "union", "enum", "typename",
    "template", "friend", "typedef", "namespace", "register", "thread_local", "export", "async", "partial",
};

static const char* const k_skip_statement_words[] = {
    "friend", "static_assert", "return", "goto", "case", "if", "for", "while", "do", "switch", "else", "import",
    "module", "_Static_assert",
};

static b32 stmt_is_access_label(Scanner* sc) {
    if (sc->n == 0) return 0;
    for (u32 i = 0; i < sc->n; ++i) {
        if (!tok_in(sc, &sc->stmt[i], k_access_words, ARRAY_COUNT(k_access_words))) return 0;
    }
    return 1;
}

static void stmt_push(Scanner* sc, Token* t) {
    if (sc->n < SCANNER_MAX_STATEMENT) sc->stmt[sc->n++] = *t;
}

static void stmt_reset(Scanner* sc) {
    sc->n = 0;
    sc->has_equals = 0;
    sc->equals_index = 0;
    sc->saw_paren = 0;
    sc->init_list = 0;
    sc->in_operator = 0;
}

static void push_scope(Scanner* sc, ScopeKind kind, u32 symbol, u32 name_start, u32 name_len, b32 typedef_body) {
    if (sc->depth >= SCANNER_MAX_SCOPES) {
        skip_braces(sc);
        return;
    }
    Scope* scope = &sc->scopes[sc->depth++];
    scope->kind = kind;
    scope->symbol = symbol != INVALID_INDEX ? symbol : sc->scopes[sc->depth - 2].symbol;
    scope->name_start = name_start;
    scope->name_len = name_len;
    scope->typedef_body = (u8)typedef_body;
    if (kind == SCOPE_ENUM) sc->enum_expect = 1;
}

static void pop_scope(Scanner* sc) {
    if (sc->depth <= 1) return;
    Scope* scope = &sc->scopes[--sc->depth];
    if (scope->kind == SCOPE_CLASS || scope->kind == SCOPE_ENUM) {
        sc->after_type_body = 1;
        sc->after_typedef_body = scope->typedef_body;
    }
}

static u32 class_key_kind(Scanner* sc, const Token* t) {
    if (t->type != TOK_IDENT) return SYMBOL_KIND_COUNT;
    if (tok_is(sc, t, "class")) return SYMBOL_CLASS;
    if (tok_is(sc, t, "struct")) return SYMBOL_STRUCT;
    if (tok_is(sc, t, "union")) return SYMBOL_UNION;
    if (tok_is(sc, t, "enum")) return SYMBOL_ENUM;
    if (tok_is(sc, t, "__interface")) return SYMBOL_INTERFACE;
    if (sc->lang == SOURCE_CSHARP) {
        if (tok_is(sc, t, "interface")) return SYMBOL_INTERFACE;
        if (tok_is(sc, t, "record")) return SYMBOL_CLASS;
    }
    return SYMBOL_KIND_COUNT;
}

// Handles `class-key [attributes] Name [<...>] (: | { | final | where ...)`.
// Returns 1 when the statement was a class/enum head or forward declaration.
static b32 finish_class_like(Scanner* sc, u32 i, u32 end, char term, b32 typedef_stmt) {
    Token* s = sc->stmt;
    u32 n = sc->n;
    u32 key = INVALID_INDEX;
    u32 kind = SYMBOL_KIND_COUNT;
    for (u32 k = i; k < end; ++k) {
        if (tok_is(sc, &s[k], "where")) return 0; // C# generic constraint: "where T : class"
        kind = class_key_kind(sc, &s[k]);
        if (kind != SYMBOL_KIND_COUNT) {
            key = k;
            break;
        }
    }
    if (key == INVALID_INDEX) return 0;
    u32 j = key + 1;
    if (j < n && (tok_is(sc, &s[j], "class") || tok_is(sc, &s[j], "struct"))) {
        // "enum class", "enum struct", "record struct", "record class"
        if (tok_is(sc, &s[key], "record") && tok_is(sc, &s[j], "struct")) kind = SYMBOL_STRUCT;
        ++j;
    }
    u32 name = INVALID_INDEX;
    while (j < n) {
        Token* t = &s[j];
        if (t->type == TOK_IDENT) {
            if (tok_is(sc, t, "final") || tok_is(sc, t, "sealed") || tok_is(sc, t, "where")) break;
            name = j++;
        } else if (t->type == TOK_GROUP_BRACKET) {
            ++j;
        } else if (t->type == TOK_GROUP_PAREN && j + 1 < n && s[j + 1].type == TOK_IDENT && name == INVALID_INDEX) {
            ++j; // alignas(16), __declspec(...)
        } else if (tok_scope_op(t)) {
            ++j;
        } else {
            break;
        }
    }
    if (name != INVALID_INDEX && j < n && tok_punct(&s[j], '<')) {
        u32 depth = 0;
        for (; j < n; ++j) {
            if (tok_punct(&s[j], '<')) ++depth;
            else if (tok_punct(&s[j], '>') && --depth == 0) {
                ++j;
                break;
            }
        }
    }
    u32 idents = 0;
    for (u32 q = key + 1; q < j; ++q) idents += s[q].type == TOK_IDENT && !tok_scope_op(&s[q - 1]);
    if (term == ';' && j == n && idents > 1) return 0; // "struct stat st;"
    b32 head = j == n || tok_punct(&s[j], ':') || tok_is(sc, &s[j], "final") || tok_is(sc, &s[j], "sealed") ||
               tok_is(sc, &s[j], "where") ||
               (sc->lang == SOURCE_CSHARP && s[j].type == TOK_GROUP_PAREN);
    if (!head) return 0; // elaborated type in another declaration: "struct stat st;"
    if (term == '{') {
        u32 symbol = name != INVALID_INDEX ? emit_token(sc, kind, &s[name]) : INVALID_INDEX;
        stmt_reset(sc);
        push_scope(sc, kind == SYMBOL_ENUM ? SCOPE_ENUM : SCOPE_CLASS, symbol,
                   name != INVALID_INDEX ? s[name].start : 0, name != INVALID_INDEX ? s[name].len : 0,
                   typedef_stmt);
        return 1;
    }
    // ';': forward declarations are not symbols, except C# positional records.
    if (sc->lang == SOURCE_CSHARP && name != INVALID_INDEX && j < n && s[j].type == TOK_GROUP_PAREN) {
        emit_token(sc, kind, &s[name]);
    }
    return 1;
}

// Returns 1 when a function (or function-pointer declarator) was found.
static b32 finish_function(Scanner* sc, u32 i, u32 end, char term, b32 typedef_stmt) {
    Token* s = sc->stmt;
    u32 n = sc->n;
    for (u32 k = i; k < end; ++k) {
        if (s[k].type != TOK_GROUP_PAREN) continue;
        if (s[k].inner_len && k > i && k + 1 < n &&
            (s[k + 1].type == TOK_GROUP_PAREN || s[k + 1].type == TOK_GROUP_BRACKET)) {
            Token inner = s[k];
            inner.start = s[k].inner_start;
            inner.len = s[k].inner_len;
            inner.line = s[k].inner_line;
            emit_token(sc, typedef_stmt ? SYMBOL_TYPEDEF : SYMBOL_VARIABLE, &inner);
            return 1;
        }
        if (k == i) return 0;
        u32 p = k - 1;
        u32 op = INVALID_INDEX;
        for (u32 q = i; q < k; ++q) {
            if (tok_is(sc, &s[q], "operator")) {
                op = q;
                break;
            }
        }
        u32 start, stop, line;
        Token* name = 0;
        if (op != INVALID_INDEX) {
            // operator==, operator(), operator bool, ...
            start = s[op].start;
            stop = s[k - 1].start + s[k - 1].len;
            if (op + 1 == k && k + 1 < n && s[k + 1].type == TOK_GROUP_PAREN) stop = s[k].start + s[k].len;
            line = s[op].line;
            p = op;
        } else {
            if (tok_punct(&s[p], '>')) {
                // Generic method: Name<T>(...)
                u32 depth = 1;
                while (p > i && depth) {
                    --p;
                    if (tok_punct(&s[p], '>')) ++depth;
                    else if (tok_punct(&s[p], '<')) --depth;
                }
                if (depth || p == i) return 0;
                --p;
            }
            name = &s[p];
            if (name->type != TOK_IDENT) return 0;
            if (tok_in(sc, name, k_not_function_names, ARRAY_COUNT(k_not_function_names))) continue;
            start = name->start;
            stop = name->start + name->len;
            line = name->line;
        }
        if (p > i && tok_punct(&s[p - 1], '~')) {
            start = s[p - 1].start;
            --p;
        }
        b32 has_type = p > i || op != INVALID_INDEX;
        Scope* scope = &sc->scopes[sc->depth - 1];
        b32 constructor = name && scope->kind == SCOPE_CLASS && scope->name_len == name->len &&
                          memcmp(sc->text + scope->name_start, sc->text + name->start, name->len) == 0;
        if (!has_type && !constructor) return 0; // a macro invocation or call
        u32 kind = typedef_stmt ? SYMBOL_TYPEDEF : SYMBOL_FUNCTION;
        if (sc->lang == SOURCE_CSHARP) {
            for (u32 q = i; q < p; ++q) {
                if (tok_is(sc, &s[q], "delegate")) kind = SYMBOL_TYPEDEF;
            }
        }
        emit(sc, kind, start, stop, line);
        (void)term;
        return 1;
    }
    return 0;
}

// Variables, fields and properties ending in ';' (several declarators may be
// separated by commas).
static void finish_variables(Scanner* sc, u32 i, b32 typedef_stmt, b32 after_type, b32 after_typedef) {
    Token* s = sc->stmt;
    u32 n = sc->n;
    u32 seg = i;
    u32 angle = 0;
    b32 first = 1;
    for (u32 k = i; k <= n; ++k) {
        if (k < n && !tok_punct(&s[k], ',')) {
            if (tok_punct(&s[k], '<')) ++angle;
            else if (tok_punct(&s[k], '>') && angle) --angle;
            continue;
        }
        if (k < n && angle) continue;
        u32 stop = seg;
        while (stop < k && !tok_punct(&s[stop], '=') && !tok_punct(&s[stop], ':') &&
               s[stop].type != TOK_GROUP_BRACKET && s[stop].type != TOK_GROUP_BRACE) {
            ++stop;
        }
        if (stop > seg) {
            Token* name = &s[stop - 1];
            b32 has_type = stop - 1 > seg || !first || after_type;
            if (name->type == TOK_IDENT && has_type &&
                !tok_in(sc, name, k_not_variable_names, ARRAY_COUNT(k_not_variable_names))) {
                u32 kind = SYMBOL_VARIABLE;
                if (typedef_stmt || after_typedef) kind = SYMBOL_TYPEDEF;
                else if (sc->lang == SOURCE_CSHARP && stop + 1 < k && tok_punct(&s[stop], '=') &&
                         tok_punct(&s[stop + 1], '>')) kind = SYMBOL_PROPERTY;
                emit_token(sc, kind, name);
            }
        }
        first = 0;
        seg = k + 1;
    }
}

// A declaration statement ended with ';' or '{'. For '{' this also consumes
// the block unless it opens a namespace/class/enum scope.
static void finish_statement(Scanner* sc, char term) {
    Token* s = sc->stmt;
    u32 n = sc->n;
    b32 after_type = sc->after_type_body;
    b32 after_typedef = sc->after_typedef_body;
    sc->after_type_body = 0;
    sc->after_typedef_body = 0;
    u32 end = sc->has_equals ? sc->equals_index : n;
    b32 has_equals = sc->has_equals;
    u32 i = 0;

    // Leading attributes and annotation macros: [[nodiscard]], [Serializable],
    // UPROPERTY(...) int x;  GENERATED_BODY() public: ...
    for (;;) {
        if (i < n && s[i].type == TOK_GROUP_BRACKET) {
            ++i;
            continue;
        }
        if (i + 2 < n && s[i].type == TOK_IDENT && s[i + 1].type == TOK_GROUP_PAREN && s[i + 2].type == TOK_IDENT &&
            !tok_in(sc, &s[i + 2], k_postfix_words, ARRAY_COUNT(k_postfix_words))) {
            i += 2;
            continue;
        }
        break;
    }
    if (end < i) end = i;
    if (i >= n) {
        stmt_reset(sc);
        if (term == '{') skip_braces(sc);
        return;
    }

    b32 typedef_stmt = 0;
    if (i + 1 < n && tok_is(sc, &s[i], "inline") && tok_is(sc, &s[i + 1], "namespace")) ++i;
    Token* first = &s[i];
    if (first->type == TOK_IDENT) {
        if (tok_is(sc, first, "typedef")) {
            typedef_stmt = 1;
            ++i;
        } else if (tok_is(sc, first, "using")) {
            if (term == ';' && has_equals && i + 2 == sc->equals_index && s[i + 1].type == TOK_IDENT) {
                emit_token(sc, SYMBOL_TYPEDEF, &s[i + 1]);
            }
            stmt_reset(sc);
            if (term == '{') skip_braces(sc);
            return;
        } else if (tok_is(sc, first, "namespace")) {
            // namespace a::b, namespace std _GLIBCXX_VISIBILITY(default), namespace A.B
            u32 j = i + 1;
            while (j < n && s[j].type == TOK_IDENT) {
                ++j;
                if (j + 1 < n && (tok_scope_op(&s[j]) || tok_punct(&s[j], '.')) && s[j + 1].type == TOK_IDENT) j += 2;
                else break;
            }
            b32 alias = 0;
            for (u32 q = j; q < n; ++q) alias |= tok_punct(&s[q], '=');
            u32 symbol = INVALID_INDEX;
            if (j > i + 1 && !alias) {
                symbol = emit(sc, SYMBOL_NAMESPACE, s[i + 1].start, s[j - 1].start + s[j - 1].len, s[i + 1].line);
            }
            stmt_reset(sc);
            if (term == '{') {
                push_scope(sc, SCOPE_DECL, symbol, 0, 0, 0);
            } else if (symbol != INVALID_INDEX && sc->lang == SOURCE_CSHARP && sc->depth == 1) {
                sc->scopes[0].symbol = symbol; // file-scoped namespace
            }
            return;
        } else if (tok_is(sc, first, "extern") && i + 2 == n && s[i + 1].type == TOK_STRING && term == '{') {
            stmt_reset(sc);
            push_scope(sc, SCOPE_DECL, INVALID_INDEX, 0, 0, 0);
            return;
        } else if (tok_in(sc, first, k_skip_statement_words, ARRAY_COUNT(k_skip_statement_words))) {
            stmt_reset(sc);
            if (term == '{') skip_braces(sc);
            return;
        }
    }
    if (i >= n) {
        stmt_reset(sc);
        if (term == '{') skip_braces(sc);
        return;
    }

    if (finish_class_like(sc, i, end, term, typedef_stmt)) {
        stmt_reset(sc);
        return;
    }
    if (finish_function(sc, i, end, term, typedef_stmt)) {
        stmt_reset(sc);
        if (term == '{') skip_braces(sc);
        return;
    }
    if (term == '{') {
        // "int x{5};" or a C# property "int X { get; set; }"
        Token* last = &s[n - 1];
        if (!has_equals && last->type == TOK_IDENT && (n - 1 > i || after_type) &&
            !tok_in(sc, last, k_not_variable_names, ARRAY_COUNT(k_not_variable_names))) {
            emit_token(sc, sc->lang == SOURCE_CSHARP ? SYMBOL_PROPERTY : SYMBOL_VARIABLE, last);
        }
        stmt_reset(sc);
        skip_braces(sc);
        return;
    }
    finish_variables(sc, i, typedef_stmt, after_type, after_typedef);
    stmt_reset(sc);
}

static void enum_token(Scanner* sc, Token* t) {
    if (t->type == TOK_PUNCT && t->len == 1) {
        switch (t->c) {
            case '{': skip_braces(sc); break;
            case '(': { Token g = *t; skip_group(sc, &g, '(', ')'); break; }
            case '[': { Token g = *t; skip_group(sc, &g, '[', ']'); break; }
            case ',': sc->enum_expect = 1; break;
            case '=': sc->enum_expect = 0; break;
            case '}': pop_scope(sc); stmt_reset(sc); break;
            default: break;
        }
        return;
    }
    if (t->type == TOK_IDENT && sc->enum_expect) {
        emit_token(sc, SYMBOL_ENUMERATOR, t);
        sc->enum_expect = 0;
    }
}

u32 symbols_scan(String text, SourceLanguage language, ScannedSymbol* out, u32 capacity, b32* truncated) {
    // ~4 KB of state; lives on the stack of the scanning thread.
    Scanner sc;
    memset(&sc, 0, sizeof(sc));
    sc.text = text.data;
    sc.len = text.len;
    sc.line = 1;
    sc.at_line_start = 1;
    sc.lang = language;
    sc.out = out;
    sc.capacity = capacity;
    sc.depth = 1;
    sc.scopes[0].kind = SCOPE_DECL;
    sc.scopes[0].symbol = INVALID_INDEX;
    if (language != SOURCE_NONE && text.len) {
        Token t;
        for (;;) {
            lex_next(&sc, &t);
            if (t.type == TOK_EOF) break;
            if (sc.scopes[sc.depth - 1].kind == SCOPE_ENUM) {
                enum_token(&sc, &t);
                continue;
            }
            if (t.type == TOK_PUNCT && t.len == 1) {
                switch (t.c) {
                    case '(':
                    case '[': {
                        Token g = t;
                        skip_group(&sc, &g, t.c, t.c == '(' ? ')' : ']');
                        if (t.c == '(') {
                            sc.saw_paren = 1;
                            sc.in_operator = 0;
                        }
                        stmt_push(&sc, &g);
                        continue;
                    }
                    case ';':
                        finish_statement(&sc, ';');
                        continue;
                    case '{': {
                        Token* last = sc.n ? &sc.stmt[sc.n - 1] : 0;
                        b32 initializer = sc.has_equals ||
                                          (sc.init_list && last && (last->type == TOK_IDENT || tok_punct(last, '>')));
                        if (initializer) {
                            Token g = t;
                            skip_braces(&sc);
                            g.type = TOK_GROUP_BRACE;
                            g.len = sc.pos - g.start;
                            stmt_push(&sc, &g);
                        } else {
                            finish_statement(&sc, '{');
                        }
                        continue;
                    }
                    case '}':
                        stmt_reset(&sc);
                        sc.after_type_body = 0;
                        pop_scope(&sc);
                        continue;
                    case ':':
                        if (stmt_is_access_label(&sc) ||
                            (sc.n && sc.scopes[sc.depth - 1].kind == SCOPE_CLASS &&
                             tok_in(&sc, &sc.stmt[sc.n - 1], k_access_words, ARRAY_COUNT(k_access_words)))) {
                            stmt_reset(&sc);
                            continue;
                        }
                        // "Foo() : a(1), b{2} {": constructor initializer list.
                        if (sc.n && language == SOURCE_C_FAMILY &&
                            (sc.stmt[sc.n - 1].type == TOK_GROUP_PAREN ||
                             (tok_in(&sc, &sc.stmt[sc.n - 1], k_postfix_words, ARRAY_COUNT(k_postfix_words)) &&
                              !tok_is(&sc, &sc.stmt[sc.n - 1], "final")))) {
                            sc.init_list = 1;
                        }
                        break;
                    case '=':
                        if (!sc.in_operator && !sc.has_equals) {
                            sc.has_equals = 1;
                            sc.equals_index = sc.n;
                        }
                        break;
                    case '<':
                        if (sc.n == 1 && tok_is(&sc, &sc.stmt[0], "template")) {
                            sc.n = 0;
                            skip_angles(&sc);
                            continue;
                        }
                        break;
                    default:
                        break;
                }
            } else if (t.type == TOK_IDENT && tok_is(&sc, &t, "operator")) {
                sc.in_operator = 1;
            }
            stmt_push(&sc, &t);
        }
    }
    if (truncated) *truncated = sc.truncated;
    return sc.count;
}

SourceLanguage source_language_from_path(String path) {
    static const char* const c_family[] = {
        ".c", ".cc", ".cpp", ".cxx", ".c++", ".cp", ".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp", ".tpp",
        ".tcc", ".ixx", ".cppm", ".ccm", ".cxxm", ".m", ".mm", ".cu", ".cuh", ".hlsl", ".hlsli", ".usf", ".ush",
    };
    String ext = path_extension(path);
    if (ext.len < 2 || ext.len > 6) return SOURCE_NONE;
    if (str_eq_nocase(ext, STR(".cs"))) return SOURCE_CSHARP;
    for (u32 i = 0; i < ARRAY_COUNT(c_family); ++i) {
        if (str_eq_nocase(ext, str_cstr(c_family[i]))) return SOURCE_C_FAMILY;
    }
    return SOURCE_NONE;
}

const char* symbol_kind_name(u32 kind) {
    static const char* const names[SYMBOL_KIND_COUNT] = {
        "namespace", "class", "struct", "union", "interface", "enum", "enumerator", "function", "variable",
        "property", "macro", "typedef",
    };
    return kind < SYMBOL_KIND_COUNT ? names[kind] : "symbol";
}
