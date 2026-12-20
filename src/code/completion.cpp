// completion.cpp - code completion and parameter info (see completion.h).
#include "code/completion.h"
#include "base/platform.h"
#include "base/text.h"
#include <stddef.h>

// ---------------------------------------------------------------------------
// Lexer
//
// Tokenizes C, C++ and C# (and roughly anything with C-like comments) up to
// an end offset, skipping comments, string and character literals and
// preprocessor lines, and says what the end offset fell into.

enum CplTokType : u8 {
    CT_EOF = 0,
    CT_IDENT,
    CT_NUMBER,
    CT_STRING,
    CT_PUNCT,
};

#define CPL_SCOPE '\x01' // "::"
#define CPL_ARROW '\x02' // "->"

struct CplTok {
    u64  hash;           // identifiers: cpl_word_hash of the name
    u32  start;
    u32  len;
    u32  line;
    u8   type;
    char c;              // punctuation
};

enum CplInside {
    CPL_IN_CODE = 0,
    CPL_IN_COMMENT,
    CPL_IN_STRING,
    CPL_IN_DIRECTIVE,
};

struct CplLex {
    const char*    text;
    u32            end;           // lexing stops here
    u32            pos;
    u32            line;
    b32            line_start;    // only whitespace since the last line break
    SourceLanguage lang;
    u32            inside;        // CplInside: what `end` fell into
    // The directive `end` fell into.
    u32            directive_name_start;
    u32            directive_name_len;
    b32            directive_code; // `end` is in the code part of #if, #define, ...
};

static inline b32 cpl_ident_start(char c) {
    u8 u = (u8)c;
    return (u8)((u | 32) - 'a') < 26 || c == '_' || u >= 0x80;
}

static inline b32 cpl_ident_char(char c) {
    return cpl_ident_start(c) || (u8)(c - '0') < 10;
}

static inline b32 cpl_digit(char c) {
    return (u8)(c - '0') < 10;
}

static constexpr u64 cpl_word_hash(const char* text, u32 len) {
    u64 h = 14695981039346656037ull; // FNV-1a with a finalizer, as the reference scanner
    for (u32 i = 0; i < len; ++i) h = (h ^ (u8)text[i]) * 1099511628211ull;
    h ^= h >> 32;
    h *= 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
    return h;
}

#define CPL_WORD_SLOTS 256u

// A set of words built at compile time: open addressing over their hashes.
struct CplWordSet {
    u64 slot[CPL_WORD_SLOTS];
};

static constexpr CplWordSet cpl_word_set(const char* const* words, u32 count) {
    CplWordSet set = {};
    for (u32 i = 0; i < count; ++i) {
        u32 len = 0;
        while (words[i][len]) ++len;
        u64 h = cpl_word_hash(words[i], len);
        u32 at = (u32)h & (CPL_WORD_SLOTS - 1);
        while (set.slot[at]) at = (at + 1) & (CPL_WORD_SLOTS - 1);
        set.slot[at] = h;
    }
    return set;
}

static inline b32 cpl_set_has(const CplWordSet* set, u64 h) {
    u32 at = (u32)h & (CPL_WORD_SLOTS - 1);
    while (set->slot[at]) {
        if (set->slot[at] == h) return 1;
        at = (at + 1) & (CPL_WORD_SLOTS - 1);
    }
    return 0;
}

static void cpl_lex_init(CplLex* lx, const char* text, u32 start, u32 end, SourceLanguage lang) {
    memset(lx, 0, sizeof(*lx));
    lx->text = text;
    lx->pos = start;
    lx->end = end;
    lx->line = 1;
    lx->line_start = 1;
    lx->lang = lang;
}

static b32 cpl_word(const char* text, u32 start, u32 len, const char* word) {
    for (u32 i = 0; i < len; ++i) {
        if (word[i] != text[start + i]) return 0; // also stops at the word's end
    }
    return word[len] == 0;
}

static b32 cpl_tok_is(const CplLex* lx, const CplTok* t, const char* word) {
    return t->type == CT_IDENT && cpl_word(lx->text, t->start, t->len, word);
}

static inline b32 cpl_punct(const CplTok* t, char c) {
    return t->type == CT_PUNCT && t->c == c;
}

// Skips to the end of the line (a backslash continues it). Returns 0 when
// `end` was reached first.
static b32 cpl_skip_line(CplLex* lx) {
    while (lx->pos < lx->end) {
        char c = lx->text[lx->pos];
        if (c == '\n') return 1;
        if (c == '\\' && lx->pos + 1 < lx->end && lx->text[lx->pos + 1] == '\n') {
            lx->pos += 2;
            ++lx->line;
            continue;
        }
        if (c == '\\' && lx->pos + 2 < lx->end && lx->text[lx->pos + 1] == '\r' && lx->text[lx->pos + 2] == '\n') {
            lx->pos += 3;
            ++lx->line;
            continue;
        }
        ++lx->pos;
    }
    return 0;
}

static b32 cpl_skip_block_comment(CplLex* lx) {
    lx->pos += 2;
    while (lx->pos < lx->end) {
        char c = lx->text[lx->pos];
        if (c == '*' && lx->pos + 1 < lx->end && lx->text[lx->pos + 1] == '/') {
            lx->pos += 2;
            return 1;
        }
        if (c == '\n') ++lx->line;
        ++lx->pos;
    }
    // "*/" may straddle the end.
    return 0;
}

// A quoted literal with backslash escapes; stops at a line break.
static b32 cpl_skip_quoted(CplLex* lx, char quote) {
    ++lx->pos;
    while (lx->pos < lx->end) {
        char c = lx->text[lx->pos];
        if (c == '\\') {
            lx->pos += 2;
            continue;
        }
        if (c == '\n') return 1;
        ++lx->pos;
        if (c == quote) return 1;
    }
    lx->pos = lx->end;
    return 0;
}

// R"delim(...)delim" with lx->pos at the quote.
static b32 cpl_skip_raw(CplLex* lx) {
    u32 p = lx->pos + 1;
    u32 d0 = p;
    while (p < lx->end && lx->text[p] != '(' && lx->text[p] != '\n' && p - d0 < 16) ++p;
    if (p >= lx->end || lx->text[p] != '(') return cpl_skip_quoted(lx, '"');
    u32 dlen = p - d0;
    ++p;
    while (p < lx->end) {
        if (lx->text[p] == ')' && p + 1 + dlen < lx->end &&
            memcmp(lx->text + p + 1, lx->text + d0, dlen) == 0 && lx->text[p + 1 + dlen] == '"') {
            lx->pos = p + dlen + 2;
            return 1;
        }
        if (lx->text[p] == '\n') ++lx->line;
        ++p;
    }
    lx->pos = lx->end;
    return 0;
}

// C# @"..." ("" is a quote) with lx->pos at the quote.
static b32 cpl_skip_verbatim(CplLex* lx) {
    u32 p = lx->pos + 1;
    while (p < lx->end) {
        char c = lx->text[p];
        if (c == '"') {
            if (p + 1 < lx->end && lx->text[p + 1] == '"') {
                p += 2;
                continue;
            }
            lx->pos = p + 1;
            return 1;
        }
        if (c == '\n') ++lx->line;
        ++p;
    }
    lx->pos = lx->end;
    return 0;
}

// C# """raw""" with lx->pos at the first of `quotes` quotes.
static b32 cpl_skip_csharp_raw(CplLex* lx, u32 quotes) {
    u32 p = lx->pos + quotes;
    while (p < lx->end) {
        if (lx->text[p] == '"') {
            u32 n = 0;
            while (p + n < lx->end && lx->text[p + n] == '"') ++n;
            if (n >= quotes) {
                lx->pos = p + n;
                return 1;
            }
            p += n;
            continue;
        }
        if (lx->text[p] == '\n') ++lx->line;
        ++p;
    }
    lx->pos = lx->end;
    return 0;
}

static b32 cpl_directive_has_code(const char* text, u32 start, u32 len) {
    static const char* const k[] = { "if", "elif", "ifdef", "ifndef", "define", "undef", "elifdef", "elifndef" };
    for (u32 i = 0; i < ARRAY_COUNT(k); ++i) {
        if (cpl_word(text, start, len, k[i])) return 1;
    }
    return 0;
}

// A preprocessor line, lx->pos at '#'. Returns 0 when it holds `end`.
static b32 cpl_skip_directive(CplLex* lx) {
    u32 p = lx->pos + 1;
    while (p < lx->end && (lx->text[p] == ' ' || lx->text[p] == '\t')) ++p;
    u32 name = p;
    while (p < lx->end && cpl_ident_char(lx->text[p])) ++p;
    lx->directive_name_start = name;
    lx->directive_name_len = p - name;
    lx->pos = p;
    if (p < lx->end && cpl_skip_line(lx)) return 1;
    // `end` is on this line: in its code unless a comment or string holds it.
    lx->pos = lx->end;
    lx->inside = CPL_IN_DIRECTIVE;
    lx->directive_code = p < lx->end && cpl_directive_has_code(lx->text, name, lx->directive_name_len);
    for (u32 q = p; q < lx->end && lx->directive_code; ++q) {
        char c = lx->text[q];
        if (c == '/' && q + 1 < lx->end && (lx->text[q + 1] == '/' || lx->text[q + 1] == '*')) {
            lx->directive_code = 0;
        } else if (c == '"' || c == '\'') {
            u32 r = q + 1;
            while (r < lx->end && lx->text[r] != c) r += lx->text[r] == '\\' ? 2 : 1;
            if (r >= lx->end) lx->directive_code = 0;
            q = r;
        }
    }
    return 0;
}

// The next token before `end`, or CT_EOF.
static void cpl_next(CplLex* lx, CplTok* t) {
    const char* s = lx->text;
    for (;;) {
        t->type = CT_EOF;
        t->start = t->len = 0;
        t->hash = 0;
        t->c = 0;
        if (lx->pos >= lx->end) return;
        char c = s[lx->pos];
        if (c == '\n') {
            ++lx->line;
            lx->line_start = 1;
            ++lx->pos;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            ++lx->pos;
            continue;
        }
        if (c == '/' && lx->pos + 1 < lx->end && s[lx->pos + 1] == '/') {
            if (!cpl_skip_line(lx)) lx->inside = CPL_IN_COMMENT;
            continue;
        }
        if (c == '/' && lx->pos + 1 < lx->end && s[lx->pos + 1] == '*') {
            if (!cpl_skip_block_comment(lx)) {
                lx->inside = CPL_IN_COMMENT;
                lx->pos = lx->end;
            }
            continue;
        }
        b32 at_line_start = lx->line_start;
        lx->line_start = 0;
        if (c == '#' && at_line_start && lx->lang != SOURCE_NONE) {
            if (!cpl_skip_directive(lx)) return;
            continue;
        }
        t->start = lx->pos;
        t->line = lx->line;
        if (c == '"') {
            if (lx->lang == SOURCE_CSHARP && lx->pos + 2 < lx->end && s[lx->pos + 1] == '"' && s[lx->pos + 2] == '"') {
                u32 n = 0;
                while (lx->pos + n < lx->end && s[lx->pos + n] == '"') ++n;
                if (!cpl_skip_csharp_raw(lx, n)) lx->inside = CPL_IN_STRING;
            } else if (!cpl_skip_quoted(lx, '"')) {
                lx->inside = CPL_IN_STRING;
            }
            t->type = CT_STRING;
            t->len = lx->pos - t->start;
            return;
        }
        if (c == '\'') {
            if (!cpl_skip_quoted(lx, '\'')) lx->inside = CPL_IN_STRING;
            t->type = CT_STRING;
            t->len = lx->pos - t->start;
            return;
        }
        if (lx->lang == SOURCE_CSHARP && (c == '@' || c == '$')) {
            u32 p = lx->pos + 1;
            while (p < lx->end && (s[p] == '@' || s[p] == '$')) ++p;
            if (p < lx->end && s[p] == '"') {
                b32 verbatim = 0;
                for (u32 q = lx->pos; q < p; ++q) verbatim |= s[q] == '@';
                lx->pos = p;
                b32 closed;
                if (p + 2 < lx->end && s[p + 1] == '"' && s[p + 2] == '"') {
                    u32 n = 0;
                    while (p + n < lx->end && s[p + n] == '"') ++n;
                    closed = cpl_skip_csharp_raw(lx, n);
                } else {
                    closed = verbatim ? cpl_skip_verbatim(lx) : cpl_skip_quoted(lx, '"');
                }
                if (!closed) lx->inside = CPL_IN_STRING;
                t->type = CT_STRING;
                t->len = lx->pos - t->start;
                return;
            }
            if (c == '@' && p < lx->end && cpl_ident_start(s[p])) {
                // @name is the identifier "name".
                lx->pos = p;
                t->start = p;
                while (lx->pos < lx->end && cpl_ident_char(s[lx->pos])) ++lx->pos;
                t->type = CT_IDENT;
                t->len = lx->pos - t->start;
                t->hash = cpl_word_hash(s + t->start, t->len);
                return;
            }
        }
        if (cpl_ident_start(c)) {
            while (lx->pos < lx->end && cpl_ident_char(s[lx->pos])) ++lx->pos;
            t->len = lx->pos - t->start;
            if (lx->pos < lx->end && (s[lx->pos] == '"' || s[lx->pos] == '\'') && lx->lang == SOURCE_C_FAMILY) {
                // Encoding prefixes and raw strings: L"", u8"", R"(...)", LR"(...)".
                b32 raw = s[lx->pos - 1] == 'R' && s[lx->pos] == '"';
                b32 prefix = cpl_word(s, t->start, t->len, "L") || cpl_word(s, t->start, t->len, "u") ||
                             cpl_word(s, t->start, t->len, "U") || cpl_word(s, t->start, t->len, "u8");
                b32 raw_prefix = cpl_word(s, t->start, t->len, "R") || cpl_word(s, t->start, t->len, "LR") ||
                                 cpl_word(s, t->start, t->len, "uR") || cpl_word(s, t->start, t->len, "UR") ||
                                 cpl_word(s, t->start, t->len, "u8R");
                if (raw && raw_prefix) {
                    if (!cpl_skip_raw(lx)) lx->inside = CPL_IN_STRING;
                    t->type = CT_STRING;
                    t->len = lx->pos - t->start;
                    return;
                }
                if (prefix) {
                    if (!cpl_skip_quoted(lx, s[lx->pos])) lx->inside = CPL_IN_STRING;
                    t->type = CT_STRING;
                    t->len = lx->pos - t->start;
                    return;
                }
            }
            t->type = CT_IDENT;
            t->hash = cpl_word_hash(s + t->start, t->len);
            return;
        }
        if (cpl_digit(c) || (c == '.' && lx->pos + 1 < lx->end && cpl_digit(s[lx->pos + 1]))) {
            ++lx->pos;
            while (lx->pos < lx->end) {
                char d = s[lx->pos];
                if (cpl_ident_char(d) || d == '.') {
                    ++lx->pos;
                } else if ((d == '+' || d == '-') && (s[lx->pos - 1] == 'e' || s[lx->pos - 1] == 'E' ||
                                                      s[lx->pos - 1] == 'p' || s[lx->pos - 1] == 'P')) {
                    ++lx->pos;
                } else if (d == '\'' && lx->pos + 1 < lx->end && cpl_ident_char(s[lx->pos + 1])) {
                    lx->pos += 2; // digit separator
                } else {
                    break;
                }
            }
            t->type = CT_NUMBER;
            t->len = lx->pos - t->start;
            return;
        }
        t->type = CT_PUNCT;
        t->c = c;
        t->len = 1;
        ++lx->pos;
        if (c == ':' && lx->pos < lx->end && s[lx->pos] == ':') {
            t->c = CPL_SCOPE;
            t->len = 2;
            ++lx->pos;
        } else if (c == '-' && lx->pos < lx->end && s[lx->pos] == '>') {
            t->c = CPL_ARROW;
            t->len = 2;
            ++lx->pos;
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Words

static constexpr const char* const k_cpp_keywords[] = {
    "alignas", "alignof", "asm", "auto", "bool", "break", "case", "catch", "char", "char8_t", "char16_t",
    "char32_t", "class", "co_await", "co_return", "co_yield", "concept", "const", "consteval", "constexpr",
    "constinit", "const_cast", "continue", "decltype", "default", "delete", "do", "double", "dynamic_cast", "else",
    "enum", "explicit", "export", "extern", "false", "final", "float", "for", "friend", "goto", "if", "inline",
    "int", "long", "mutable", "namespace", "new", "noexcept", "nullptr", "operator", "override", "private",
    "protected", "public", "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof",
    "static", "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local", "throw",
    "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
    "wchar_t", "while",
};

static constexpr const char* const k_csharp_keywords[] = {
    "abstract", "as", "async", "await", "base", "bool", "break", "byte", "case", "catch", "char", "checked",
    "class", "const", "continue", "decimal", "default", "delegate", "do", "double", "dynamic", "else", "enum",
    "event", "explicit", "extern", "false", "finally", "fixed", "float", "for", "foreach", "get", "goto", "if",
    "implicit", "in", "init", "int", "interface", "internal", "is", "lock", "long", "nameof", "namespace", "new",
    "null", "object", "operator", "out", "override", "params", "partial", "private", "protected", "public",
    "readonly", "record", "ref", "return", "sbyte", "sealed", "set", "short", "sizeof", "stackalloc", "static",
    "string", "struct", "switch", "this", "throw", "true", "try", "typeof", "uint", "ulong", "unchecked",
    "unsafe", "ushort", "using", "value", "var", "virtual", "void", "volatile", "where", "while", "yield",
};

static constexpr const char* const k_directives[] = {
    "define", "elif", "else", "endif", "error", "if", "ifdef", "ifndef", "import", "include", "line", "pragma",
    "region", "endregion", "undef", "warning",
};

// Words that start statements or expressions, never declarations.
static constexpr const char* const k_not_types[] = {
    "return", "if", "else", "while", "for", "foreach", "do", "switch", "case", "default", "break", "continue",
    "goto", "throw", "delete", "new", "sizeof", "alignof", "typeid", "co_return", "co_await", "co_yield",
    "using", "typedef", "friend", "namespace", "operator", "this", "base", "true", "false", "nullptr", "null",
    "try", "catch", "finally", "lock", "await", "yield", "nameof", "typeof", "checked", "unchecked", "is", "as",
    "static_assert", "_Static_assert", "template", "public", "private", "protected", "internal", "where",
    "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast", "decltype", "requires", "concept", "export",
    "import", "module", "asm", "__asm", "void",
};

// Words before a declaration's type.
static constexpr const char* const k_qualifiers[] = {
    "const", "constexpr", "consteval", "constinit", "static", "inline", "extern", "volatile", "mutable",
    "register", "thread_local", "virtual", "explicit", "typename", "struct", "class", "union", "enum",
    "__forceinline", "__inline", "readonly", "sealed", "override", "abstract", "async", "unsafe", "partial",
    "ref", "out", "in", "params", "fixed", "required", "scoped", "public", "private", "protected", "internal",
    "new", "this", "__declspec",
};

// Words after a type and before the name.
static constexpr const char* const k_declarator_words[] = {
    "const", "volatile", "__restrict", "restrict", "__restrict__", "_Nonnull", "_Nullable",
};

static constexpr const char* const k_builtin_types[] = {
    "void", "bool", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "wchar_t",
    "char8_t", "char16_t", "char32_t", "byte", "sbyte", "ushort", "uint", "ulong", "decimal", "string", "object",
};

static constexpr const char* const k_control[] = {
    "for", "foreach", "if", "while", "using", "switch", "lock", "fixed",
};

#define CPL_SET(words) static constexpr CplWordSet words##_set = cpl_word_set(words, ARRAY_COUNT(words))
CPL_SET(k_cpp_keywords);
CPL_SET(k_csharp_keywords);
CPL_SET(k_not_types);
CPL_SET(k_qualifiers);
CPL_SET(k_declarator_words);
CPL_SET(k_builtin_types);
CPL_SET(k_control);

static b32 cpl_in(const char* text, u32 start, u32 len, const CplWordSet* set) {
    return cpl_set_has(set, cpl_word_hash(text + start, len));
}

static b32 cpl_tok_in(const CplTok* t, const CplWordSet* set) {
    return t->type == CT_IDENT && cpl_set_has(set, t->hash);
}

static b32 cpl_is_auto(const char* text, const CplTok* t) {
    return t->type == CT_IDENT && (cpl_word(text, t->start, t->len, "auto") || cpl_word(text, t->start, t->len, "var"));
}

static b32 cpl_tok_keyword(const CplTok* t, SourceLanguage lang) {
    return cpl_tok_in(t, lang == SOURCE_CSHARP ? &k_csharp_keywords_set : &k_cpp_keywords_set);
}

static u32 cpl_hash(const char* text, u32 len) {
    u32 hash = 2166136261u;
    for (u32 i = 0; i < len; ++i) hash = (hash ^ (u8)text[i]) * 16777619u;
    return hash | 1u; // 0 marks an empty slot
}

static u32 cpl_char_bit(char c) {
    c = char_lower(c);
    if (c >= 'a' && c <= 'z') return 1u << (c - 'a');
    if (c >= '0' && c <= '9') return 1u << 26;
    if (c == '_') return 1u << 27;
    if (c == '.') return 1u << 28;
    if (c == '/') return 1u << 29;
    if (c == ' ' || c == '\t') return 0;
    return 1u << 30;
}

static u32 cpl_mask(const char* text, u32 len) {
    u32 mask = 0;
    for (u32 i = 0; i < len; ++i) mask |= cpl_char_bit(text[i]);
    return mask;
}

static b32 cpl_plain_name(const char* text, u32 len) {
    if (!len || !cpl_ident_start(text[0])) return 0;
    for (u32 i = 1; i < len; ++i) {
        if (!cpl_ident_char(text[i])) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Matching

static b32 cpl_word_start(const char* c, u32 i) {
    if (i == 0) return 1;
    char p = c[i - 1];
    char x = c[i];
    if (!cpl_ident_char(p)) return 1;
    if (p == '_' && x != '_') return 1;
    if (p >= 'a' && p <= 'z' && x >= 'A' && x <= 'Z') return 1;
    if (!cpl_digit(p) && cpl_digit(x)) return 1;
    return 0;
}

s32 completion_match(const char* prefix, const char* lower, u32 n, const char* name, u32 len) {
    if (n == 0) return 500;
    if (n > len) return -1;
    if (memcmp(prefix, name, n) == 0) return n == len ? 1000 : 900;
    u32 k = 0;
    while (k < n && char_lower(name[k]) == lower[k]) ++k;
    if (k == n) return n == len ? 950 : 850;
    // Contiguous at a word start, or anywhere.
    u32 anywhere = INVALID_INDEX;
    for (u32 i = 1; i + n <= len; ++i) {
        if (char_lower(name[i]) != lower[0]) continue;
        u32 j = 1;
        while (j < n && char_lower(name[i + j]) == lower[j]) ++j;
        if (j < n) continue;
        if (cpl_word_start(name, i)) return 600;
        if (anywhere == INVALID_INDEX) anywhere = i;
    }
    // Initials: each character at the next word start ("aad" in app_active_document).
    if (char_lower(name[0]) == lower[0]) {
        u32 at = 1;
        u32 q = 1;
        while (q < n && at < len) {
            if (cpl_word_start(name, at) && char_lower(name[at]) == lower[q]) ++q;
            ++at;
        }
        if (q == n) return 550;
    }
    if (anywhere != INVALID_INDEX && n >= 2) return 300;
    return -1;
}

// ---------------------------------------------------------------------------
// Analysis

#define CPL_STMT_TOKENS 512
#define CPL_MAX_DEPTH 64
#define CPL_MAX_OPEN 64

enum CplScopeKind : u8 {
    SC_FILE = 0,
    SC_NAMESPACE,
    SC_CLASS,
    SC_ENUM,
    SC_FUNCTION,
    SC_BLOCK,     // code inside a function
    SC_INIT,      // a braced initializer outside functions
    SC_PROPERTY,  // a C# property's accessors
};

struct CplScope {
    u8  kind;
    u8  expression;    // opened inside a statement (lambda, initializer): restores it when closed
    u32 decl_mark;     // decls declared before it
    u32 stmt_base;     // where its statements start in the token buffer
    u32 open_base;
    u32 class_start, class_len;  // CLASS: its name; FUNCTION: the class of `Class::name`
    u32 function_start, function_len;
    u32 base_count;
    u32 base_start[COMPLETION_MAX_BASES];
    u32 base_len[COMPLETION_MAX_BASES];
};

struct CplOpen {
    u32 tok;       // index of the '(' or '[' token
    u32 commas;
    char c;
};

struct CplAnalyzer {
    CplLex lx;
    CompletionContext* out;
    CplScope scopes[CPL_MAX_DEPTH];
    u32 depth;            // scopes in use (scopes[0] is the file)
    u32 overflow;         // braces beyond CPL_MAX_DEPTH
    CplTok stmt[CPL_STMT_TOKENS];
    u32 n;
    b32 stmt_full;
    CplOpen open[CPL_MAX_OPEN];
    u32 open_n;
    u32 open_lost;        // parentheses beyond CPL_MAX_OPEN
};

static CplScope* cpl_top(CplAnalyzer* an) {
    return &an->scopes[an->depth - 1];
}

static b32 cpl_code_scope(u8 kind) {
    return kind == SC_FUNCTION || kind == SC_BLOCK;
}

static void cpl_stmt_reset(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    an->n = top->stmt_base;
    an->open_n = top->open_base;
    an->open_lost = 0;
    an->stmt_full = 0;
}

// Finds the token matching the bracket at `i` (forward) within [i, end).
static u32 cpl_match_forward(const CplTok* t, u32 i, u32 end, char open, char close) {
    u32 depth = 0;
    for (u32 k = i; k < end; ++k) {
        if (cpl_punct(&t[k], open)) ++depth;
        else if (cpl_punct(&t[k], close) && --depth == 0) return k;
    }
    return INVALID_INDEX;
}

static u32 cpl_match_backward(const CplTok* t, u32 i, u32 begin, char open, char close) {
    u32 depth = 0;
    for (u32 k = i + 1; k-- > begin;) {
        if (cpl_punct(&t[k], close)) ++depth;
        else if (cpl_punct(&t[k], open) && --depth == 0) return k;
        if (k == begin) break;
    }
    return INVALID_INDEX;
}

static void cpl_add_decl(CplAnalyzer* an, const CompletionDecl* d) {
    CompletionContext* out = an->out;
    if (out->decl_count >= COMPLETION_MAX_DECLS) {
        out->decls_truncated = 1;
        return;
    }
    out->decls[out->decl_count++] = *d;
}

// Parses one declaration (a statement segment or a parameter) in tokens
// [s, e). `previous` holds the type of the segment before a comma, for
// `int a, b;`. Returns 1 and fills *d when it declares a name.
static b32 cpl_parse_one(const CplLex* lx, const CplTok* t, u32 s, u32 e, b32 parameters,
                         const CompletionDecl* previous, CompletionDecl* d) {
    const char* text = lx->text;
    memset(d, 0, sizeof(*d));
    u32 i = s;
    b32 continued = previous && previous->name_len;
    if (!continued) {
        u32 first = s;
        for (u32 tries = 0; tries < 3; ++tries) {
            // Attributes, annotation macros and qualifiers.
            for (;;) {
                if (i < e && cpl_punct(&t[i], '[')) {
                    u32 close = cpl_match_forward(t, i, e, '[', ']');
                    if (close == INVALID_INDEX) return 0;
                    i = close + 1;
                    continue;
                }
                if (i + 1 < e && t[i].type == CT_IDENT && cpl_punct(&t[i + 1], '(') && i == s) {
                    // UPROPERTY(...) int x;  alignas(16) float v[4];
                    u32 close = cpl_match_forward(t, i + 1, e, '(', ')');
                    if (close == INVALID_INDEX || close + 1 >= e || t[close + 1].type != CT_IDENT) return 0;
                    i = close + 1;
                    s = first = i;
                    continue;
                }
                if (i < e && cpl_tok_in(&t[i], &k_qualifiers_set)) {
                    if (cpl_tok_is(lx, &t[i], "__declspec") && i + 1 < e && cpl_punct(&t[i + 1], '(')) {
                        u32 close = cpl_match_forward(t, i + 1, e, '(', ')');
                        if (close == INVALID_INDEX) return 0;
                        i = close + 1;
                        continue;
                    }
                    ++i;
                    continue;
                }
                if (i < e && cpl_tok_is(lx, &t[i], "template") && i + 1 < e && cpl_punct(&t[i + 1], '<')) {
                    u32 close = cpl_match_forward(t, i + 1, e, '<', '>');
                    if (close == INVALID_INDEX) return 0;
                    i = close + 1;
                    continue;
                }
                break;
            }
            if (i < e && t[i].type == CT_PUNCT && t[i].c == CPL_SCOPE) ++i; // ::Type
            if (i >= e || t[i].type != CT_IDENT) return 0;
            if (cpl_tok_in(&t[i], &k_not_types_set) &&
                !cpl_tok_is(lx, &t[i], "void")) {
                return 0;
            }
            d->decl_start = t[first].start;
            u32 full_first = i;
            u32 type = i++;
            // Qualified names, template arguments and multi-word builtin types.
            for (;;) {
                if (i + 1 < e && t[i].type == CT_PUNCT && t[i].c == CPL_SCOPE && t[i + 1].type == CT_IDENT) {
                    type = i + 1;
                    i += 2;
                    continue;
                }
                if (i < e && cpl_punct(&t[i], '<')) {
                    u32 close = cpl_match_forward(t, i, e, '<', '>');
                    if (close == INVALID_INDEX) return 0;
                    // The first argument's name (the last identifier before ',' or '>').
                    u32 depth = 0;
                    for (u32 k = i + 1; k < close; ++k) {
                        if (cpl_punct(&t[k], '<') || cpl_punct(&t[k], '(')) ++depth;
                        else if (cpl_punct(&t[k], '>') || cpl_punct(&t[k], ')')) --depth;
                        else if (depth == 0 && cpl_punct(&t[k], ',')) break;
                        else if (depth == 0 && t[k].type == CT_IDENT &&
                                 !cpl_tok_in(&t[k], &k_qualifiers_set) &&
                                 !cpl_tok_in(&t[k], &k_declarator_words_set)) {
                            d->arg_start = t[k].start;
                            d->arg_len = t[k].len;
                        }
                    }
                    i = close + 1;
                    continue;
                }
                if (i < e && cpl_tok_in(&t[type], &k_builtin_types_set) &&
                    cpl_tok_in(&t[i], &k_builtin_types_set)) {
                    type = i++;
                    continue;
                }
                break;
            }
            if (cpl_is_auto(text, &t[type])) {
                d->type_start = d->type_len = 0;
            } else {
                d->type_start = t[type].start;
                d->type_len = t[type].len;
            }
            // Declarators.
            while (i < e && (cpl_punct(&t[i], '*') || cpl_punct(&t[i], '&') || cpl_punct(&t[i], '^') ||
                             cpl_punct(&t[i], '?') ||
                             cpl_tok_in(&t[i], &k_declarator_words_set))) {
                ++i;
            }
            while (i + 1 < e && cpl_punct(&t[i], '[') && cpl_punct(&t[i + 1], ']')) i += 2; // C# int[]
            if (d->type_len) {
                d->full_start = t[full_first].start;
                d->full_len = t[i - 1].start + t[i - 1].len - d->full_start;
            }
            if (i < e && t[i].type == CT_IDENT && !cpl_tok_keyword(&t[i], lx->lang)) break;
            // `MACRO Type name`: try again after the first word.
            i = first = s + tries + 1;
            if (i >= e) return 0;
            memset(d, 0, sizeof(*d));
        }
    } else {
        d->type_start = previous->type_start;
        d->type_len = previous->type_len;
        d->arg_start = previous->arg_start;
        d->arg_len = previous->arg_len;
        d->decl_start = previous->decl_start;
        u32 declarators = i;
        while (i < e && (cpl_punct(&t[i], '*') || cpl_punct(&t[i], '&') || cpl_punct(&t[i], '^') ||
                         cpl_tok_in(&t[i], &k_declarator_words_set))) {
            ++i;
        }
        // `int a, b;`: b's type is a's. In C and C++ `int* a, b;` and
        // `int a, *b;` declare an int and a pointer; in C# `int[] a, b;` two arrays.
        char last = previous->full_len ? text[previous->full_start + previous->full_len - 1] : 0;
        if (i == declarators && (lx->lang == SOURCE_CSHARP || cpl_ident_char(last) || last == '>')) {
            d->full_start = previous->full_start;
            d->full_len = previous->full_len;
        }
    }
    if (i >= e || t[i].type != CT_IDENT || cpl_tok_keyword(&t[i], lx->lang)) return 0;
    u32 name = i++;
    if (i < e) {
        const CplTok* after = &t[i];
        b32 ok = cpl_punct(after, '=') || cpl_punct(after, ';') || cpl_punct(after, ',') || cpl_punct(after, '[') ||
                 cpl_punct(after, '(') || cpl_punct(after, '{') || cpl_punct(after, ':') || cpl_punct(after, ')') ||
                 cpl_tok_is(lx, after, "in");
        if (!ok) return 0;
        if (cpl_punct(after, '(')) {
            d->kind = SYMBOL_FUNCTION; // the caller decides what a name with parentheses is
        }
        if (cpl_punct(after, '=') && !(i + 1 < e && cpl_punct(&t[i + 1], '>'))) {
            if (i + 1 < e) {
                d->init_start = t[i + 1].start;
                d->init_len = t[e - 1].start + t[e - 1].len - d->init_start;
            }
        } else if ((cpl_punct(after, ':') && parameters) || cpl_tok_is(lx, after, "in")) {
            if (i + 1 < e) {
                d->init_start = t[i + 1].start;
                d->init_len = t[e - 1].start + t[e - 1].len - d->init_start;
                d->range_for = 1;
            }
        }
    }
    d->name_start = t[name].start;
    d->name_len = t[name].len;
    d->line = t[name].line;
    if (!d->decl_start) d->decl_start = t[s < e ? s : name].start;
    return 1;
}

// The end of the declaration segment starting at `s`: the next comma or
// semicolon outside brackets and template arguments, or `e`.
static u32 cpl_segment_end(const CplTok* t, u32 s, u32 e) {
    u32 nest = 0;
    u32 angle = 0;
    for (u32 k = s; k < e; ++k) {
        const CplTok* x = &t[k];
        if (cpl_punct(x, '(') || cpl_punct(x, '[') || cpl_punct(x, '{')) ++nest;
        else if ((cpl_punct(x, ')') || cpl_punct(x, ']') || cpl_punct(x, '}')) && nest) --nest;
        else if (cpl_punct(x, '<') && k > s && t[k - 1].type == CT_IDENT) ++angle;
        else if (cpl_punct(x, '>') && angle) --angle;
        else if (nest == 0 && angle == 0 && (cpl_punct(x, ',') || cpl_punct(x, ';'))) return k;
    }
    return e;
}

enum CplDeclMode {
    CPL_DECL_STATEMENT = 0,   // `int a = 1, *b;`
    CPL_DECL_PARAMETERS,      // `(int a, Foo& b)`, `for (int i = 0; ...)`, `catch (E& e)`
    CPL_DECL_CONDITION,       // `if (Foo* f = get())`: only names with initializers
};

// Adds the declarations of tokens [s, e).
static void cpl_parse_declarations(CplAnalyzer* an, u32 s, u32 e, u32 mode, u8 kind, u16 depth) {
    const CplTok* t = an->stmt;
    b32 parameters = mode != CPL_DECL_STATEMENT;
    CompletionDecl previous;
    memset(&previous, 0, sizeof(previous));
    for (u32 seg = s; seg < e;) {
        u32 k = cpl_segment_end(t, seg, e);
        if (k > seg) {
            CompletionDecl d;
            if (cpl_parse_one(&an->lx, t, seg, k, parameters, parameters ? 0 : &previous, &d) &&
                (mode != CPL_DECL_CONDITION || (d.init_len && !d.range_for))) {
                if (d.kind == SYMBOL_FUNCTION) {
                    // In code `Foo f(1);` constructs a variable; elsewhere it declares a function.
                    d.kind = cpl_code_scope(cpl_top(an)->kind) || parameters ? kind : (u8)SYMBOL_FUNCTION;
                } else {
                    d.kind = kind;
                }
                d.depth = depth;
                cpl_add_decl(an, &d);
                previous = d;
            } else if (!parameters) {
                if (seg == s) return; // not a declaration statement
                memset(&previous, 0, sizeof(previous));
            }
        }
        if (k < e && cpl_punct(&t[k], ';')) memset(&previous, 0, sizeof(previous));
        seg = k + 1;
    }
}

// How a control statement's group declares: `if (Foo* f = get())` only
// with an initializer, `for (int i = 0; ...)`, `catch (E& e)` always.
static u32 cpl_group_mode(const CplLex* lx, const CplTok* t, u32 open, u32 s) {
    if (open > s && (cpl_tok_is(lx, &t[open - 1], "if") || cpl_tok_is(lx, &t[open - 1], "while") ||
                     cpl_tok_is(lx, &t[open - 1], "switch"))) {
        return CPL_DECL_CONDITION;
    }
    return CPL_DECL_PARAMETERS;
}

// Declarations at file or namespace scope have depth 0 (globals of the file).
static u16 cpl_decl_depth(CplAnalyzer* an) {
    u8 kind = cpl_top(an)->kind;
    return (u16)(kind == SC_FILE || kind == SC_NAMESPACE ? 0u : an->depth);
}

// The class head `class-key [macros] Name [<...>] [final] [: bases]` in
// tokens [s, e): returns the name token and records the bases.
static u32 cpl_class_head(CplAnalyzer* an, u32 s, u32 e, CplScope* scope) {
    const CplTok* t = an->stmt;
    u32 key = INVALID_INDEX;
    for (u32 k = s; k < e; ++k) {
        if (cpl_tok_is(&an->lx, &t[k], "class") || cpl_tok_is(&an->lx, &t[k], "struct") ||
            cpl_tok_is(&an->lx, &t[k], "union") || cpl_tok_is(&an->lx, &t[k], "enum") ||
            cpl_tok_is(&an->lx, &t[k], "__interface") ||
            (an->lx.lang == SOURCE_CSHARP &&
             (cpl_tok_is(&an->lx, &t[k], "interface") || cpl_tok_is(&an->lx, &t[k], "record")))) {
            key = k;
            break;
        }
        if (cpl_punct(&t[k], '(') || cpl_punct(&t[k], '=')) return INVALID_INDEX;
    }
    if (key == INVALID_INDEX) return INVALID_INDEX;
    u32 j = key + 1;
    if (j < e && (cpl_tok_is(&an->lx, &t[j], "class") || cpl_tok_is(&an->lx, &t[j], "struct"))) ++j;
    u32 name = INVALID_INDEX;
    while (j < e) {
        if (t[j].type == CT_IDENT) {
            if (cpl_tok_is(&an->lx, &t[j], "final") || cpl_tok_is(&an->lx, &t[j], "sealed") ||
                cpl_tok_is(&an->lx, &t[j], "where")) {
                ++j;
                continue;
            }
            name = j++;
        } else if (cpl_punct(&t[j], '[')) {
            u32 close = cpl_match_forward(t, j, e, '[', ']');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (cpl_punct(&t[j], '(')) {
            if (name != INVALID_INDEX && an->lx.lang != SOURCE_CSHARP) return INVALID_INDEX; // struct Foo f() {
            u32 close = cpl_match_forward(t, j, e, '(', ')');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (cpl_punct(&t[j], '<')) {
            u32 close = cpl_match_forward(t, j, e, '<', '>');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (t[j].type == CT_PUNCT && t[j].c == CPL_SCOPE) {
            ++j;
        } else {
            break;
        }
    }
    if (name == INVALID_INDEX) return INVALID_INDEX;
    if (j < e && cpl_punct(&t[j], ':')) {
        // Bases: the last name of each, before its template arguments.
        u32 last = INVALID_INDEX;
        u32 angle = 0;
        for (u32 k = j + 1; k <= e; ++k) {
            b32 split = k == e || (angle == 0 && cpl_punct(&t[k], ','));
            if (k < e && cpl_punct(&t[k], '<')) ++angle;
            else if (k < e && cpl_punct(&t[k], '>') && angle) --angle;
            else if (k < e && angle == 0 && t[k].type == CT_IDENT && !cpl_tok_is(&an->lx, &t[k], "public") &&
                     !cpl_tok_is(&an->lx, &t[k], "protected") && !cpl_tok_is(&an->lx, &t[k], "private") &&
                     !cpl_tok_is(&an->lx, &t[k], "virtual") && !cpl_tok_is(&an->lx, &t[k], "where")) {
                last = k;
            }
            if (k < e && cpl_tok_is(&an->lx, &t[k], "where")) split = 1;
            if (split) {
                if (last != INVALID_INDEX && scope->base_count < COMPLETION_MAX_BASES) {
                    scope->base_start[scope->base_count] = t[last].start;
                    scope->base_len[scope->base_count] = t[last].len;
                    ++scope->base_count;
                }
                last = INVALID_INDEX;
                if (k < e && cpl_tok_is(&an->lx, &t[k], "where")) break;
            }
        }
    }
    return name;
}

static constexpr const char* const k_not_function_names[] = {
    "if", "for", "foreach", "while", "switch", "catch", "return", "sizeof", "alignof", "alignas", "decltype",
    "noexcept", "throw", "static_assert", "requires", "__declspec", "__attribute__", "__attribute", "typeof",
    "nameof", "using", "lock", "fixed", "checked", "unchecked", "new", "delete", "typeid", "co_await",
};
CPL_SET(k_not_function_names);

// The paren group of a function head in [s, e): its '(' or INVALID_INDEX.
static u32 cpl_function_group(CplAnalyzer* an, u32 s, u32 e) {
    const CplTok* t = an->stmt;
    for (u32 k = s; k < e; ++k) {
        if (cpl_punct(&t[k], '[')) {
            u32 close = cpl_match_forward(t, k, e, '[', ']');
            if (close == INVALID_INDEX) return INVALID_INDEX;
            k = close;
            continue;
        }
        if (!cpl_punct(&t[k], '(')) continue;
        u32 close = cpl_match_forward(t, k, e, '(', ')');
        if (close == INVALID_INDEX) return INVALID_INDEX;
        b32 name = k > s && (t[k - 1].type == CT_IDENT || cpl_punct(&t[k - 1], '>'));
        b32 annotation = k == s + 1 && close + 1 < e && t[close + 1].type == CT_IDENT;
        if (name && !annotation && !cpl_tok_in(&t[k - 1], &k_not_function_names_set)) {
            return k;
        }
        k = close;
    }
    return INVALID_INDEX;
}

static void cpl_push(CplAnalyzer* an, u8 kind, b32 expression) {
    if (an->depth >= CPL_MAX_DEPTH) {
        ++an->overflow;
        return;
    }
    CplScope* outer = cpl_top(an);
    CplScope* scope = &an->scopes[an->depth++];
    memset(scope, 0, sizeof(*scope));
    scope->kind = kind;
    scope->expression = (u8)expression;
    scope->decl_mark = an->out->decl_count;
    scope->stmt_base = expression ? an->n : outer->stmt_base;
    scope->open_base = expression ? an->open_n : outer->open_base;
    // Inner functions and blocks keep the class they belong to.
    if (kind != SC_CLASS && kind != SC_NAMESPACE) {
        scope->class_start = outer->class_start;
        scope->class_len = outer->class_len;
        scope->base_count = outer->base_count;
        memcpy(scope->base_start, outer->base_start, sizeof(scope->base_start));
        memcpy(scope->base_len, outer->base_len, sizeof(scope->base_len));
        scope->function_start = outer->function_start;
        scope->function_len = outer->function_len;
    }
}

// A '{': decides what it opens from the statement before it.
static void cpl_open_brace(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    const CplTok* t = an->stmt;
    u32 s = top->stmt_base;
    u32 e = an->n;
    u16 depth = (u16)an->depth;
    u16 decl_depth = cpl_decl_depth(an);
    b32 has_equals = 0;
    for (u32 k = s; k < e; ++k) {
        if (cpl_punct(&t[k], '=')) has_equals = 1;
    }
    b32 nested = an->open_n > top->open_base;
    b32 returning = e > s && cpl_tok_is(&an->lx, &t[s], "return");
    // C# top-level statements are code outside any function.
    b32 top_level_code = an->lx.lang == SOURCE_CSHARP && top->kind == SC_FILE;
    if (nested || has_equals || returning) {
        // A lambda body or an initializer inside an expression.
        b32 code = cpl_code_scope(top->kind) || top_level_code || (e > s && cpl_punct(&t[e - 1], ')'));
        cpl_push(an, code ? SC_BLOCK : SC_INIT, 1);
        if (code && e > s && cpl_punct(&t[e - 1], ')')) {
            u32 open = cpl_match_backward(t, e - 1, s, '(', ')');
            if (open != INVALID_INDEX) {
                cpl_parse_declarations(an, open + 1, e - 1, CPL_DECL_PARAMETERS, COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
            }
        }
        return;
    }
    // Namespaces and extern "C".
    u32 first = s;
    if (first + 1 < e && cpl_tok_is(&an->lx, &t[first], "inline") && cpl_tok_is(&an->lx, &t[first + 1], "namespace")) ++first;
    if ((first < e && cpl_tok_is(&an->lx, &t[first], "namespace")) ||
        (first + 1 < e && cpl_tok_is(&an->lx, &t[first], "extern") && t[first + 1].type == CT_STRING)) {
        cpl_stmt_reset(an);
        cpl_push(an, SC_NAMESPACE, 0);
        return;
    }
    // Classes and enums.
    CplScope head;
    memset(&head, 0, sizeof(head));
    u32 name = cpl_class_head(an, s, e, &head);
    if (name != INVALID_INDEX) {
        b32 is_enum = 0;
        for (u32 k = s; k < name; ++k) is_enum |= cpl_tok_is(&an->lx, &t[k], "enum");
        u32 name_start = t[name].start, name_len = t[name].len;
        cpl_stmt_reset(an);
        cpl_push(an, is_enum ? SC_ENUM : SC_CLASS, 0);
        CplScope* scope = cpl_top(an);
        if (!is_enum) {
            scope->class_start = name_start;
            scope->class_len = name_len;
            scope->base_count = head.base_count;
            memcpy(scope->base_start, head.base_start, sizeof(head.base_start));
            memcpy(scope->base_len, head.base_len, sizeof(head.base_len));
        }
        return;
    }
    b32 declaration_level = top->kind == SC_FILE || top->kind == SC_NAMESPACE || top->kind == SC_CLASS;
    u32 group = declaration_level ? cpl_function_group(an, s, e) : INVALID_INDEX;
    if (group != INVALID_INDEX) {
        // A function body: `Ret Class::name(params) qualifiers {` or inline in a class.
        u32 close = cpl_match_forward(t, group, e, '(', ')');
        u32 fn = group - 1;
        if (cpl_punct(&t[fn], '>')) {
            u32 open = cpl_match_backward(t, fn, s, '<', '>');
            fn = open != INVALID_INDEX && open > s ? open - 1 : fn;
        }
        u32 class_start = 0, class_len = 0;
        u32 q = fn;
        if (q > s && cpl_punct(&t[q - 1], '~')) --q;
        if (q >= s + 2 && t[q - 1].type == CT_PUNCT && t[q - 1].c == CPL_SCOPE) {
            u32 owner = q - 2;
            if (cpl_punct(&t[owner], '>')) {
                u32 open = cpl_match_backward(t, owner, s, '<', '>');
                owner = open != INVALID_INDEX && open > s ? open - 1 : owner;
            }
            if (t[owner].type == CT_IDENT) {
                class_start = t[owner].start;
                class_len = t[owner].len;
            }
        }
        u32 fn_start = t[fn].start, fn_len = t[fn].len;
        b32 member_in_body = top->kind == SC_CLASS;
        // Declare the function itself as a member of a class body.
        if (member_in_body && t[fn].type == CT_IDENT) {
            CompletionDecl d;
            if (cpl_parse_one(&an->lx, t, s, group + 1, 0, 0, &d)) {
                d.kind = SYMBOL_FUNCTION;
                d.depth = decl_depth;
                cpl_add_decl(an, &d);
            }
        }
        cpl_stmt_reset(an);
        cpl_push(an, SC_FUNCTION, 0);
        CplScope* scope = cpl_top(an);
        scope->function_start = fn_start;
        scope->function_len = fn_len;
        if (class_len) {
            scope->class_start = class_start;
            scope->class_len = class_len;
            scope->base_count = 0;
        }
        if (close != INVALID_INDEX) {
            cpl_parse_declarations(an, group + 1, close, CPL_DECL_PARAMETERS, COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
        }
        return;
    }
    if (cpl_code_scope(top->kind) || top_level_code) {
        // if/for/while/catch/using (...) {: the last group declares its variables.
        if (e > s && cpl_punct(&t[e - 1], ')')) {
            u32 open = cpl_match_backward(t, e - 1, s, '(', ')');
            cpl_push(an, SC_BLOCK, 0);
            if (open != INVALID_INDEX) {
                cpl_parse_declarations(an, open + 1, e - 1, cpl_group_mode(&an->lx, t, open, s),
                                       COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
            }
            an->n = cpl_top(an)->stmt_base;
            an->open_n = cpl_top(an)->open_base;
            return;
        }
        // `Foo f{...}` declares f; `do {`, `else {`, `try {` open blocks.
        if (e > s + 1) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, COMPLETION_KIND_LOCAL, depth);
        cpl_stmt_reset(an);
        cpl_push(an, SC_BLOCK, 0);
        return;
    }
    if (top->kind == SC_PROPERTY) {
        // get { ... }
        cpl_stmt_reset(an);
        cpl_push(an, SC_FUNCTION, 0);
        return;
    }
    if (top->kind == SC_CLASS && an->lx.lang == SOURCE_CSHARP && e > s) {
        // A property: `public int Count { get; set; }`.
        cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, SYMBOL_PROPERTY, depth);
        cpl_stmt_reset(an);
        cpl_push(an, SC_PROPERTY, 0);
        return;
    }
    // `int x{5};` and other initializers.
    if (e > s + 1) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, SYMBOL_VARIABLE, cpl_decl_depth(an));
    cpl_stmt_reset(an);
    cpl_push(an, SC_INIT, 0);
}

// A class body closes: its members are kept for later uses of the class.
static void cpl_record_class(CplAnalyzer* an, const CplScope* scope) {
    CompletionContext* out = an->out;
    if (out->class_count >= COMPLETION_MAX_CLASSES) return;
    CompletionClass* c = &out->classes[out->class_count];
    c->name_start = scope->class_start;
    c->name_len = scope->class_len;
    c->first = out->member_count;
    c->count = 0;
    c->base_count = scope->base_count;
    memcpy(c->base_start, scope->base_start, sizeof(c->base_start));
    memcpy(c->base_len, scope->base_len, sizeof(c->base_len));
    for (u32 i = scope->decl_mark; i < out->decl_count && out->member_count < COMPLETION_MAX_MEMBERS; ++i) {
        const CompletionDecl* d = &out->decls[i];
        if (d->depth != an->depth) continue; // nested classes record themselves
        out->members[out->member_count++] = *d;
        ++c->count;
    }
    ++out->class_count;
}

static void cpl_close_brace(CplAnalyzer* an) {
    if (an->overflow) {
        --an->overflow;
        return;
    }
    if (an->depth <= 1) {
        cpl_stmt_reset(an);
        return;
    }
    CplScope* scope = cpl_top(an);
    if (scope->kind == SC_CLASS && scope->class_len) cpl_record_class(an, scope);
    an->out->decl_count = MIN(an->out->decl_count, scope->decl_mark);
    b32 expression = scope->expression;
    u32 stmt_base = scope->stmt_base;
    u32 open_base = scope->open_base;
    --an->depth;
    if (expression) {
        // Back in the statement that opened it.
        an->n = stmt_base;
        an->open_n = open_base;
    } else {
        cpl_stmt_reset(an);
    }
}

// A ';' ends a statement: what it declares stays in scope.
static void cpl_semicolon(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    u32 s = top->stmt_base;
    u32 e = an->n;
    if (top->kind != SC_ENUM && top->kind != SC_INIT && e > s && !an->stmt_full) {
        u8 kind = cpl_code_scope(top->kind) ? (u8)COMPLETION_KIND_LOCAL
                  : top->kind == SC_PROPERTY ? (u8)SYMBOL_PROPERTY : (u8)SYMBOL_VARIABLE;
        if (top->kind != SC_PROPERTY) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, kind, cpl_decl_depth(an));
    }
    cpl_stmt_reset(an);
}

static void cpl_chain_backward(const CplLex* lx, const CplTok* t, u32 begin, u32 last, CompletionChain* chain);

// C#: `out var x` or `out Type x` just before a ')' or ',' of a call's
// arguments declares x in the statement's scope.
static void cpl_out_declaration(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    if (!cpl_code_scope(top->kind) && top->kind != SC_FILE) return;   // code, or top-level statements
    if (an->open_lost || an->open_n <= top->open_base || an->open[an->open_n - 1].c != '(') return;
    const CplTok* t = an->stmt;
    u32 n = an->n;
    u32 s = top->stmt_base;
    if (n < s + 3) return;
    u32 name = n - 1;
    u32 type = n - 2;
    if (cpl_punct(&t[type], '?') && type > s) --type;   // out Type? x
    if (type == 0 || type - 1 < s || t[name].type != CT_IDENT || t[type].type != CT_IDENT ||
        !cpl_tok_is(&an->lx, &t[type - 1], "out") || cpl_tok_keyword(&t[name], an->lx.lang)) {
        return;
    }
    u32 open = an->open[an->open_n - 1].tok;
    if (open <= s || open >= n) return;
    CompletionChain chain;
    cpl_chain_backward(&an->lx, t, s, open - 1, &chain);
    if (!chain.count) return;
    CompletionDecl d;
    memset(&d, 0, sizeof(d));
    d.name_start = t[name].start;
    d.name_len = t[name].len;
    if (!cpl_is_auto(an->lx.text, &t[type])) {
        d.type_start = t[type].start;
        d.type_len = t[type].len;
    }
    d.init_start = chain.start[0];
    d.init_len = t[open - 1].start + t[open - 1].len - chain.start[0];
    d.decl_start = t[type - 1].start;
    d.line = t[name].line;
    d.depth = cpl_decl_depth(an);
    d.kind = COMPLETION_KIND_LOCAL;
    d.out_param = 1;
    cpl_add_decl(an, &d);
}

static void cpl_feed(CplAnalyzer* an, const CplTok* t) {
    CplScope* top = cpl_top(an);
    if (t->type == CT_PUNCT) {
        char c = t->c;
        b32 top_level = an->open_n == top->open_base && !an->open_lost;
        if (c == '{') {
            cpl_open_brace(an);
            return;
        }
        if (c == '}') {
            cpl_close_brace(an);
            return;
        }
        if (c == ';' && top_level && !(top->kind == SC_ENUM)) {
            cpl_semicolon(an);
            return;
        }
        if (c == ':' && top_level && an->n > top->stmt_base) {
            // public:  case X:  default:
            const CplTok* first = &an->stmt[top->stmt_base];
            b32 label = cpl_tok_is(&an->lx, first, "case") || cpl_tok_is(&an->lx, first, "default");
            b32 access = 1;
            for (u32 k = top->stmt_base; k < an->n; ++k) {
                if (!cpl_tok_is(&an->lx, &an->stmt[k], "public") && !cpl_tok_is(&an->lx, &an->stmt[k], "private") &&
                    !cpl_tok_is(&an->lx, &an->stmt[k], "protected") && !cpl_tok_is(&an->lx, &an->stmt[k], "slots") &&
                    !cpl_tok_is(&an->lx, &an->stmt[k], "signals")) {
                    access = 0;
                }
            }
            if (label || access) {
                cpl_stmt_reset(an);
                return;
            }
        }
        if (c == ',' && top->kind == SC_ENUM && top_level) {
            cpl_stmt_reset(an);
            return;
        }
    }
    if (an->n >= CPL_STMT_TOKENS) {
        an->stmt_full = 1;
        return;
    }
    if (t->type == CT_PUNCT && (t->c == ')' || t->c == ',') && an->lx.lang == SOURCE_CSHARP) cpl_out_declaration(an);
    u32 index = an->n;
    an->stmt[an->n++] = *t;
    if (t->type == CT_PUNCT) {
        if (t->c == '(' || t->c == '[') {
            if (an->open_n < CPL_MAX_OPEN) {
                an->open[an->open_n].tok = index;
                an->open[an->open_n].commas = 0;
                an->open[an->open_n].c = t->c;
                ++an->open_n;
            } else {
                ++an->open_lost;
            }
        } else if (t->c == ')' || t->c == ']') {
            if (an->open_lost) --an->open_lost;
            else if (an->open_n > top->open_base) --an->open_n;
        } else if (t->c == ',' && an->open_n > top->open_base && !an->open_lost) {
            ++an->open[an->open_n - 1].commas;
        }
    }
}

// The postfix expression ending at token `last` (inclusive), parsed
// backwards: `a.b->c(...)[i]::d`.
static void cpl_chain_backward(const CplLex* lx, const CplTok* t, u32 begin, u32 last, CompletionChain* chain) {
    memset(chain, 0, sizeof(*chain));
    u32 names[COMPLETION_MAX_CHAIN];
    u8 flags[COMPLETION_MAX_CHAIN];
    u8 seps[COMPLETION_MAX_CHAIN];
    u8 arrows[COMPLETION_MAX_CHAIN];
    u32 args[COMPLETION_MAX_CHAIN];
    u32 n = 0;
    u32 k = last;
    u8 sep = COMPLETION_ACCESS_NONE;
    u8 arrow = 0;
    for (;;) {
        if (k == INVALID_INDEX || k < begin || n >= COMPLETION_MAX_CHAIN) break;
        u8 f = 0;
        u32 arg = INVALID_INDEX;
        // Calls and subscripts after the name.
        while (k != INVALID_INDEX && k > begin && (cpl_punct(&t[k], ')') || cpl_punct(&t[k], ']'))) {
            b32 call = cpl_punct(&t[k], ')');
            u32 open = call ? cpl_match_backward(t, k, begin, '(', ')') : cpl_match_backward(t, k, begin, '[', ']');
            if (open == INVALID_INDEX || open == begin) {
                k = INVALID_INDEX;
                break;
            }
            f = (u8)(f | (call ? COMPLETION_CHAIN_CALL : COMPLETION_CHAIN_INDEX));
            k = open - 1;
        }
        if (k == INVALID_INDEX) break;
        if (cpl_punct(&t[k], '>') && ((f & COMPLETION_CHAIN_CALL) || sep == COMPLETION_ACCESS_SCOPE)) {
            // Name<T>(...)
            u32 open = cpl_match_backward(t, k, begin, '<', '>');
            if (open == INVALID_INDEX || open == begin) break;
            for (u32 q = open + 1; q < k; ++q) {
                if (t[q].type == CT_IDENT && !cpl_tok_in(&t[q], &k_qualifiers_set)) {
                    arg = q;
                }
                if (cpl_punct(&t[q], ',')) break;
            }
            k = open - 1;
        }
        if (t[k].type != CT_IDENT) break;
        names[n] = k;
        flags[n] = f;
        seps[n] = sep;
        arrows[n] = arrow;
        args[n] = arg;
        ++n;
        if (k == begin) break;
        const CplTok* p = &t[k - 1];
        if (cpl_punct(p, '.') || (p->type == CT_PUNCT && p->c == CPL_ARROW)) {
            sep = COMPLETION_ACCESS_MEMBER;
            arrow = p->c == CPL_ARROW;
            if (k - 1 == begin) break;
            k -= 2;
            // a?.b
            if (k != INVALID_INDEX && k >= begin && cpl_punct(&t[k], '?') && k > begin) --k;
        } else if (p->type == CT_PUNCT && p->c == CPL_SCOPE) {
            sep = COMPLETION_ACCESS_SCOPE;
            arrow = 0;
            if (k - 1 == begin) break;
            k -= 2;
        } else {
            if (cpl_tok_is(lx, p, "new") && n) chain->constructed = 1;
            break;
        }
    }
    // Reverse into source order. Each component's sep is what follows it.
    chain->count = n;
    for (u32 i = 0; i < n; ++i) {
        u32 src = n - 1 - i;
        const CplTok* name = &t[names[src]];
        chain->start[i] = name->start;
        chain->len[i] = name->len;
        chain->flags[i] = flags[src];
        chain->sep[i] = seps[src];
        chain->arrow[i] = arrows[src];
        chain->arg_start[i] = args[src] != INVALID_INDEX ? t[args[src]].start : 0;
        chain->arg_len[i] = args[src] != INVALID_INDEX ? t[args[src]].len : 0;
    }
}

void completion_analyze(String text, u32 caret, SourceLanguage language, CompletionContext* out) {
    memset(out, 0, offsetof(CompletionContext, resolve_tokens));   // the scratch is not state
    caret = MIN(caret, text.len);
    out->caret = caret;
    out->word_start = caret;
    // Analyzer state lives on the stack (~20 KB).
    CplAnalyzer an;
    memset(&an, 0, sizeof(an));
    an.out = out;
    an.depth = 1;
    cpl_lex_init(&an.lx, text.data, 0, caret, language);
    CplTok t;
    CplTok last;
    memset(&last, 0, sizeof(last));
    for (;;) {
        cpl_next(&an.lx, &t);
        if (t.type == CT_EOF) break;
        last = t;
        cpl_feed(&an, &t);
    }
    // The identifier being typed ends at the caret.
    u32 w = caret;
    while (w > 0 && cpl_ident_char(text.data[w - 1])) --w;
    if (w < caret && cpl_digit(text.data[w])) w = caret; // a number
    if (an.lx.inside == CPL_IN_DIRECTIVE) {
        out->in_code = an.lx.directive_code;
        out->in_directive = an.lx.directive_code;
        if (!an.lx.directive_code && caret == an.lx.directive_name_start + an.lx.directive_name_len) {
            out->directive_name = 1;
            out->word_start = an.lx.directive_name_start;
            return;
        }
        out->word_start = w;
        return;
    }
    out->in_code = an.lx.inside == CPL_IN_CODE;
    if (!out->in_code) return;
    out->word_start = w;
    CplScope* top = cpl_top(&an);
    out->class_start = top->class_start;
    out->class_len = top->class_len;
    out->base_count = top->base_count;
    memcpy(out->base_start, top->base_start, sizeof(out->base_start));
    memcpy(out->base_len, top->base_len, sizeof(out->base_len));
    out->function_start = top->function_start;
    out->function_len = top->function_len;
    out->in_function = cpl_code_scope(top->kind);

    // Statement tokens before the word: a member access?
    u32 n = an.n;
    u32 begin = top->stmt_base;
    if (n > 0 && w < caret && an.stmt[n - 1].start == w) --n; // the word itself
    if (n > begin) {
        const CplTok* p = &an.stmt[n - 1];
        b32 dot = cpl_punct(p, '.') && !(n - 1 > begin && cpl_punct(&an.stmt[n - 2], '.'));
        if (dot || (p->type == CT_PUNCT && (p->c == CPL_ARROW || p->c == CPL_SCOPE))) {
            out->access = p->c == CPL_SCOPE ? COMPLETION_ACCESS_SCOPE : COMPLETION_ACCESS_MEMBER;
            out->access_pos = p->start;
            u32 end = n - 1;
            if (end > begin) {
                u32 q = end - 1;
                if (cpl_punct(&an.stmt[q], '?') && q > begin) --q; // a?.b
                cpl_chain_backward(&an.lx, an.stmt, begin, q, &out->access_chain);
                if (out->access_chain.count) {
                    u32 i = out->access_chain.count - 1;
                    out->access_chain.sep[i] = (u8)out->access;
                    out->access_chain.arrow[i] = p->c == CPL_ARROW;
                }
            }
            if (!out->access_chain.count && out->access == COMPLETION_ACCESS_SCOPE) {
                out->access = COMPLETION_ACCESS_NONE; // ::name is global
            }
        }
    }
    // `for (Foo x : xs) x.` without braces: the group declares x.
    u32 s = top->stmt_base;
    if (an.n > s + 1 && cpl_code_scope(top->kind) && an.stmt[s].type == CT_IDENT && cpl_punct(&an.stmt[s + 1], '(')) {
        u32 close = cpl_match_forward(an.stmt, s + 1, an.n, '(', ')');
        if (close != INVALID_INDEX && cpl_tok_in(&an.stmt[s], &k_control_set)) {
            cpl_parse_declarations(&an, s + 2, close, cpl_group_mode(&an.lx, an.stmt, s + 1, s),
                                   COMPLETION_KIND_PARAMETER, (u16)(an.depth + 1));
        }
    }
    // The innermost call around the caret.
    for (u32 o = an.open_n; o-- > top->open_base;) {
        const CplOpen* open = &an.open[o];
        if (open->c != '(' || open->tok <= top->stmt_base) continue;
        u32 k = open->tok - 1;
        u32 name = k;
        if (cpl_punct(&an.stmt[k], '>')) {
            u32 lt = cpl_match_backward(an.stmt, k, top->stmt_base, '<', '>');
            if (lt == INVALID_INDEX || lt == top->stmt_base) continue;
            name = lt - 1;
        }
        const CplTok* nt = &an.stmt[name];
        if (nt->type != CT_IDENT || cpl_tok_in(nt, &k_not_function_names_set)) {
            continue;
        }
        // `Type name(`: a variable constructed with arguments.
        if (name > top->stmt_base && an.stmt[name - 1].type == CT_IDENT &&
            !cpl_tok_keyword(&an.stmt[name - 1], language)) {
            --name;
            nt = &an.stmt[name];
            out->call_constructs = 1;
        }
        out->call_name_start = nt->start;
        out->call_name_len = nt->len;
        out->call_paren = an.stmt[open->tok].start;
        out->call_argument = open->commas;
        cpl_chain_backward(&an.lx, an.stmt, top->stmt_base, name, &out->call_chain);
        if (out->call_chain.constructed) out->call_constructs = 1;
        break;
    }
}

// ---------------------------------------------------------------------------
// The index

static inline String cpl_symbol_name(SearchIndex* x, u32 s) {
    return str_make(x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
}

static b32 cpl_type_kind(u32 kind) {
    return kind == SYMBOL_CLASS || kind == SYMBOL_STRUCT || kind == SYMBOL_UNION || kind == SYMBOL_INTERFACE ||
           kind == SYMBOL_ENUM;
}

static b32 cpl_class_kind(u32 kind) {
    return kind == SYMBOL_CLASS || kind == SYMBOL_STRUCT || kind == SYMBOL_UNION || kind == SYMBOL_INTERFACE;
}

static u32 cpl_parent(SearchIndex* x, u32 s, u32 count) {
    u32 p = x->symbol_parent[s];
    return p < count ? p : INVALID_INDEX;
}

// The live symbols of a file: [*first, *first + *count).
static b32 cpl_file_range(SearchIndex* x, u32 file, u32* first, u32* count) {
    if (!x || file >= x->file_count) return 0;
    u64 range = atomic_load_u64(&x->file_symbols[file]);
    u32 published = atomic_load_u32(&x->symbol_count);
    *first = (u32)(range >> 32);
    *count = (u32)range;
    if (*first > published) return 0;
    *count = MIN(*count, published - *first);
    return 1;
}

struct CplResolver {
    CompletionSession* s;
    SearchIndex*       x;
    const CompletionSource* src;
    const CompletionContext* ctx;
    u32 steps;           // work done, bounded so a resolution never runs long
    // Expressions being read, nested (CompletionContext::resolve_tokens).
    CplTok* pool;
    u32 pool_used;
};

static_assert(sizeof(CplTok) * COMPLETION_RESOLVE_TOKENS == sizeof(((CompletionContext*)0)->resolve_tokens),
              "resolve_tokens holds COMPLETION_RESOLVE_TOKENS tokens");

// Lexes [start, start + len) of `text` into the pool (at most
// CPL_DECL_TOKENS tokens), which keeps them until cpl_tokens_pop(mark).
// Null when the pool is full: the resolution stops there.
static CplTok* cpl_tokens_push(CplResolver* r, CplLex* lx, String text, u32 start, u32 len, u32* count, u32* mark);
static void cpl_tokens_pop(CplResolver* r, u32 mark) {
    r->pool_used = mark;
}

#define CPL_MAX_STEPS 64
// How deep a resolution nests: a local whose initializer names a local
// whose initializer names another costs three levels a hop (declaration,
// initializer, chain), so this follows about five of them.
#define CPL_MAX_NESTING 15

#define CPL_SUBST 4   // type arguments a reference assembly type passes on to its members

struct CplType {
    char name[COMPLETION_NAME_CAP];
    u32  len;
    char arg[COMPLETION_NAME_CAP];
    u32  arg_len;
    // C#: the type as a reference assembly's signature names it (a DotnetRef
    // + 1; 0 when the type is only a name), and the refs (+ 1) its generic
    // parameters stand for (`T` of IReadOnlyList<T> in IReadOnlyList<ContentBlock>).
    u32  dotnet_ref;
    u32  subst[CPL_SUBST];
    // The type as its declaration spells it (`Dictionary<string, int>`,
    // `string?`, `int[]`), whitespace collapsed, or as C# spells an assembly
    // member's type (`IReadOnlyList<ContentBlock>`); 0 when unknown (only
    // `name<arg>` is known). Use Explicit Type writes it.
    char full[COMPLETION_NAME_CAP];
    u32  full_len;
};

static void cpl_type_set(CplType* t, const char* name, u32 len, const char* arg, u32 arg_len) {
    char copy[COMPLETION_NAME_CAP];
    u32 n = arg ? MIN(arg_len, (u32)COMPLETION_NAME_CAP - 1) : 0;
    if (n) memcpy(copy, arg, n);   // `arg` may be t->arg
    t->len = MIN(len, (u32)COMPLETION_NAME_CAP - 1);
    memmove(t->name, name, t->len);
    t->arg_len = n;
    if (n) memcpy(t->arg, copy, n);
    t->dotnet_ref = 0;
    memset(t->subst, 0, sizeof(t->subst));
    t->full_len = 0;
}

// A type's spelling with whitespace collapsed: none, except one space
// between two words (`unsigned int`) and after each comma
// (`Dictionary<string, int>`). Returns its length; 0 when it does not fit
// or holds something that is not a type (a comment, a string).
static u32 cpl_type_spelling(const char* text, u32 len, char* out, u32 capacity) {
    u32 n = 0;
    b32 space = 0;
    char previous = 0;
    for (u32 i = 0; i < len; ++i) {
        char c = text[i];
        if (char_is_space(c)) {
            space = 1;
            continue;
        }
        if (c == '/' || c == '"' || c == '\'' || c == ';' || c == '{' || c == '}' || c == '=') return 0;
        b32 gap = (space && n && cpl_ident_char(previous) && cpl_ident_char(c)) || previous == ',';
        if (n + (gap ? 2u : 1u) >= capacity) return 0;
        if (gap) out[n++] = ' ';
        out[n++] = c;
        previous = c;
        space = 0;
    }
    if (n < capacity) out[n] = 0;
    return n;
}

// The spelling of declaration `d`'s type, read from `text`.
static void cpl_type_full(CplType* t, const char* text, const CompletionDecl* d) {
    t->full_len = d->full_len ? cpl_type_spelling(text + d->full_start, d->full_len, t->full, sizeof(t->full)) : 0;
}

static b32 cpl_name_is_raw(const char* a, u32 alen, const char* b, u32 blen) {
    return alen == blen && memcmp(a, b, alen) == 0;
}

static u32 cpl_locate(String text, u32 line, const char* name, u32 len);
static b32 cpl_declaration_like(String text, u32 p);

u64 completion_files_memory_required(void) {
    return COMPLETION_FILE_SLOTS * (COMPLETION_FILE_BYTES + 64) + KB(64) + 64;
}

b32 completion_files_init(CompletionFiles* files, Arena* arena) {
    memset(files, 0, sizeof(*files));
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        void* block = arena_push(arena, COMPLETION_FILE_BYTES, 64);
        if (!block) return 0;
        arena_init(&files->slot_arena[i], block, COMPLETION_FILE_BYTES, "completion file");
        files->slot_file[i] = INVALID_INDEX;
    }
    void* scratch = arena_push(arena, KB(64), 64);
    if (!scratch) return 0;
    arena_init(&files->scratch, scratch, KB(64), "completion scratch");
    return 1;
}

// The text of an indexed file from disk (kept while the index version
// stays). Files that do not fit read as empty.
static String cpl_read_file(CompletionFiles* f, SearchIndex* x, u32 file) {
    if (!x || file >= x->file_count) return str_make("", 0);
    u32 version = atomic_load_u32(&x->version);
    u32 slot = INVALID_INDEX;
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        if (f->slot_file[i] == file && f->slot_version[i] == version) {
            f->slot_used[i] = ++f->clock;
            return f->slot_text[i];
        }
        // A pinned text is still being read: it stays.
        if (!f->slot_pins[i] && (slot == INVALID_INDEX || f->slot_used[i] < f->slot_used[slot])) slot = i;
    }
    if (slot == INVALID_INDEX) return str_make("", 0);
    arena_reset(&f->slot_arena[slot]);
    f->slot_file[slot] = file;
    f->slot_version[slot] = version;
    f->slot_used[slot] = ++f->clock;
    f->slot_text[slot] = str_make("", 0);
    ArenaMark mark = arena_mark(&f->scratch);
    String text;
    if (platform_read_file(&f->slot_arena[slot], &f->scratch, search_file_path(x, file), &text)) {
        u32 start = text.len >= 3 && (u8)text.data[0] == 0xEF && (u8)text.data[1] == 0xBB && (u8)text.data[2] == 0xBF ? 3 : 0;
        f->slot_text[slot] = str_make(text.data + start, text.len - start);
    }
    arena_restore(mark);
    return f->slot_text[slot];
}

// Keeps (delta 1) or releases (delta -1) the file slot holding `text` while
// it is read across other reads. Texts that are not slots (the document) are
// left alone.
static void cpl_pin(CompletionFiles* f, String text, s32 delta) {
    if (!f || !text.data) return;
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        const char* base = (const char*)f->slot_arena[i].base;
        if (base && text.data >= base && text.data < base + f->slot_arena[i].capacity) {
            f->slot_pins[i] = (u32)((s32)f->slot_pins[i] + delta);
            return;
        }
    }
}

// Where an index symbol is declared: its file's text and the name's offset.
// The document stands for its own file; when it no longer has the
// declaration there, the file the index read is asked for.
static b32 cpl_symbol_text(SearchIndex* x, const CompletionSource* src, u32 symbol, String* text, u32* pos) {
    String name = str_make(x->name_chars + x->symbol_name[symbol], x->symbol_name_len[symbol]);
    u32 file = x->symbol_file[symbol];
    u32 line = x->symbol_line[symbol];
    String doc = str_make("", 0);
    u32 doc_pos = INVALID_INDEX;
    if (file == src->file && src->text) {
        // The open document is newer than the index: lines may have moved
        // since, so a use of the name where the declaration was is not it.
        doc = str_make(src->text, src->length);
        doc_pos = cpl_locate(doc, line, name.data, name.len);
        if (doc_pos != INVALID_INDEX && cpl_declaration_like(doc, doc_pos)) {
            *text = doc;
            *pos = doc_pos;
            return 1;
        }
    }
    if (src->files && file != INVALID_INDEX) {
        *text = cpl_read_file(src->files, x, file);
        *pos = cpl_locate(*text, line, name.data, name.len);
        if (*pos != INVALID_INDEX && (doc_pos == INVALID_INDEX || cpl_declaration_like(*text, *pos))) return 1;
    }
    *text = doc;
    *pos = doc_pos;
    return doc_pos != INVALID_INDEX;
}

static u32 cpl_line_start(String text, u32 line) {
    u32 at = 0;
    for (u32 l = 1; l < line; ++l) {
        const char* nl = (const char*)memchr(text.data + at, '\n', text.len - at);
        if (!nl) return text.len;
        at = (u32)(nl - text.data) + 1;
    }
    return at;
}

static u32 cpl_find_word(String text, u32 from, u32 to, const char* name, u32 len) {
    for (u32 p = from; p + len <= to; ++p) {
        if (text.data[p] != name[0] || memcmp(text.data + p, name, len) != 0) continue;
        if (p > 0 && cpl_ident_char(text.data[p - 1])) continue;
        if (p + len < text.len && cpl_ident_char(text.data[p + len])) continue;
        return p;
    }
    return INVALID_INDEX;
}

// Whether the name at `p` reads like the subject of a declaration (after
// a type, `struct`, `#define`, `Type::` or `~`, also on the line before)
// rather than a use (after '.', '(', '=', ',', ';', '{' ...).
static b32 cpl_declaration_like(String text, u32 p) {
    // First on its line: the return type may end the line before.
    u32 q = p;
    while (q > 0 && char_is_space(text.data[q - 1])) --q;
    if (q == 0) return 1;
    char c = text.data[q - 1];
    if (c == ':') return q >= 2 && text.data[q - 2] == ':'; // Type::name, not `case x:` or `? a : b`
    return cpl_ident_char(c) || c == '*' || c == '&' || c == '>' || c == '~' || c == ']' || c == '^';
}

// Where `name` is declared on (or near) `line` of `text`: on the line
// itself (preferring an occurrence that looks like a declaration), else on
// a line around it that declares it (the file changed since it was indexed).
static u32 cpl_locate(String text, u32 line, const char* name, u32 len) {
    if (!text.len || !len) return INVALID_INDEX;
    if (line == 0) line = 1;
    u32 exact = cpl_line_start(text, line);
    u32 fallback = INVALID_INDEX;
    for (u32 attempt = 0; attempt < 49; ++attempt) {
        if (attempt == 1 && fallback != INVALID_INDEX) return fallback;
        s32 delta = attempt == 0 ? 0 : (attempt & 1) ? (s32)((attempt + 1) / 2) : -(s32)(attempt / 2);
        s64 l = (s64)line + delta;
        if (l < 1) continue;
        u32 start = delta == 0 ? exact : cpl_line_start(text, (u32)l);
        if (start >= text.len) continue;
        const char* nl = (const char*)memchr(text.data + start, '\n', text.len - start);
        u32 end = nl ? (u32)(nl - text.data) : text.len;
        for (u32 from = start;;) {
            u32 p = cpl_find_word(text, from, end, name, len);
            if (p == INVALID_INDEX) break;
            if (cpl_declaration_like(text, p)) return p;
            if (delta == 0 && fallback == INVALID_INDEX) fallback = p;
            from = p + len;
        }
    }
    return fallback;
}

// The start of the statement that holds `pos` (after the previous ';', '{'
// or '}' within a bounded distance).
static u32 cpl_statement_start(String text, u32 pos) {
    u32 limit = pos > 2048 ? pos - 2048 : 0;
    u32 p = pos;
    while (p > limit) {
        char c = text.data[p - 1];
        if (c == ';' || c == '{' || c == '}') break;
        if (c == '\n' && p < text.len && text.data[p] == '#') break;
        --p;
    }
    // A preprocessor line before the declaration is not part of it.
    for (;;) {
        u32 q = p;
        while (q < pos && char_is_space(text.data[q])) ++q;
        if (q < pos && text.data[q] == '#') {
            const char* nl = (const char*)memchr(text.data + q, '\n', pos - q);
            if (!nl) break;
            p = (u32)(nl - text.data) + 1;
            continue;
        }
        break;
    }
    return p;
}

#define CPL_DECL_TOKENS 256

static CplTok* cpl_tokens_push(CplResolver* r, CplLex* lx, String text, u32 start, u32 len, u32* count, u32* mark) {
    *count = 0;
    *mark = r->pool_used;
    if (!r->pool || r->pool_used > COMPLETION_RESOLVE_TOKENS - CPL_DECL_TOKENS) return 0;
    CplTok* t = r->pool + r->pool_used;
    cpl_lex_init(lx, text.data, MIN(start, text.len), MIN(start + len, text.len), r->src->language);
    u32 n = 0;
    CplTok tok;
    while (n < CPL_DECL_TOKENS) {
        cpl_next(lx, &tok);
        if (tok.type == CT_EOF) break;
        t[n++] = tok;
    }
    r->pool_used += n;
    *count = n;
    return t;
}

// Parses the declaration that names `pos` (an identifier of `len` bytes) in
// an indexed file's text: `int a, *b;`, `virtual Foo* get() const;`,
// `UPROPERTY() TArray<FItem> Items;`, `typedef Foo Bar;`.
static b32 cpl_decl_at(String text, u32 pos, u32 len, SourceLanguage lang, CompletionDecl* out) {
    u32 start = cpl_statement_start(text, pos);
    CplLex lx;
    cpl_lex_init(&lx, text.data, start, MIN(text.len, pos + len + 4096), lang);
    CplTok t[CPL_DECL_TOKENS];
    u32 n = 0;
    u32 target = INVALID_INDEX;
    u32 depth = 0;
    CplTok tok;
    for (;;) {
        cpl_next(&lx, &tok);
        if (tok.type == CT_EOF) break;
        if (target != INVALID_INDEX && depth == 0 && (cpl_punct(&tok, ';') || cpl_punct(&tok, '{'))) break;
        if (cpl_punct(&tok, '(') || cpl_punct(&tok, '[')) ++depth;
        else if ((cpl_punct(&tok, ')') || cpl_punct(&tok, ']')) && depth) --depth;
        if (n == CPL_DECL_TOKENS) {
            if (target != INVALID_INDEX) break;
            memmove(t, t + 1, sizeof(t[0]) * (CPL_DECL_TOKENS - 1));
            --n;
        }
        if (tok.start == pos) target = n;
        t[n++] = tok;
        if (tok.start > pos && depth == 0 && target == INVALID_INDEX) break;
    }
    if (target == INVALID_INDEX) return 0;
    // Access labels and `typedef` before the declaration.
    u32 s = 0;
    for (;;) {
        if (s + 1 < target && (cpl_tok_is(&lx, &t[s], "public") || cpl_tok_is(&lx, &t[s], "private") ||
                               cpl_tok_is(&lx, &t[s], "protected")) && cpl_punct(&t[s + 1], ':')) {
            s += 2;
            continue;
        }
        if (s < target && cpl_tok_is(&lx, &t[s], "typedef")) {
            ++s;
            continue;
        }
        break;
    }
    CompletionDecl previous;
    memset(&previous, 0, sizeof(previous));
    for (u32 seg = s; seg < n;) {
        u32 k = cpl_segment_end(t, seg, n);
        CompletionDecl d;
        memset(&d, 0, sizeof(d));
        b32 ok = k > seg && cpl_parse_one(&lx, t, seg, k, 0, &previous, &d);
        if (ok && d.name_start == pos) {
            *out = d;
            return 1;
        }
        if (seg <= target && target < k) return 0;
        if (ok) previous = d;
        else memset(&previous, 0, sizeof(previous));
        seg = k + 1;
    }
    return 0;
}

// The type of the declaration that names `pos`. For auto/var, *init
// receives its initializer and out->len is 0.
static b32 cpl_type_before(String text, u32 pos, u32 len, SourceLanguage lang, CplType* out, u32* init_start,
                           u32* init_len) {
    *init_start = *init_len = 0;
    out->len = out->arg_len = 0;
    CompletionDecl d;
    if (!cpl_decl_at(text, pos, len, lang, &d)) return 0;
    if (d.type_len) {
        if (cpl_word(text.data, d.type_start, d.type_len, "void")) return 0;
        cpl_type_set(out, text.data + d.type_start, d.type_len, text.data + d.arg_start, d.arg_len);
        cpl_type_full(out, text.data, &d);
        return 1;
    }
    if (!d.init_len) return 0;
    *init_start = d.init_start;
    *init_len = d.init_len;
    return 1;
}

static u32 cpl_find_type(CplResolver* r, const char* name, u32 len, u32 depth);
static u32 cpl_dotnet_type_in(const CompletionSource* src, const CompletionContext* imports, const char* name, u32 len);
static u32 cpl_dotnet_base_in(const CompletionSource* src, u32 type);
static b32 cpl_resolve_text(CplResolver* r, String text, u32 start, u32 len, b32 document, CplType* out, u32 depth);
static b32 cpl_type_of_symbol(CplResolver* r, u32 symbol, CplType* out, u32 depth);

// The target of a typedef or using alias symbol, or 0.
static b32 cpl_alias_target(CplResolver* r, u32 symbol, CplType* out) {
    SearchIndex* x = r->x;
    String name = cpl_symbol_name(x, symbol);
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, symbol, &text, &pos)) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos + name.len, MIN(text.len, pos + name.len + 512), r->src->language);
    lx.line_start = 0;
    CplTok t;
    cpl_next(&lx, &t);
    if (cpl_punct(&t, '=')) {
        // using Name = ns::Target<Arg>;  the last top-level name and its first argument.
        out->len = out->arg_len = 0;
        u32 angle = 0;
        for (;;) {
            cpl_next(&lx, &t);
            if (t.type == CT_EOF || cpl_punct(&t, ';')) break;
            if (cpl_punct(&t, '<')) {
                ++angle;
            } else if (cpl_punct(&t, '>')) {
                if (angle) --angle;
            } else if (t.type == CT_IDENT && !cpl_in(text.data, t.start, t.len, &k_qualifiers_set)) {
                if (angle == 0) cpl_type_set(out, text.data + t.start, t.len, 0, 0);
                else if (angle == 1 && !out->arg_len) {
                    out->arg_len = MIN(t.len, (u32)COMPLETION_NAME_CAP - 1);
                    memcpy(out->arg, text.data + t.start, out->arg_len);
                }
            }
        }
        return out->len > 0;
    }
    // typedef Target Name;
    u32 init_start, init_len;
    return cpl_type_before(text, pos, name.len, r->src->language, out, &init_start, &init_len) && out->len &&
           !cpl_name_is_raw(out->name, out->len, name.data, name.len);
}

// The struct, class, union or enum whose body a typedef names, as in
// `typedef struct tagName { ... } Name, *PName;`, or INVALID_INDEX. The
// declarator must follow the body's '}' (other declarators and pointers
// between them); the body is the closest type before it in the same scope.
static u32 cpl_typedef_body(CplResolver* r, u32 symbol) {
    SearchIndex* x = r->x;
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, symbol, &text, &pos) || pos > text.len) return INVALID_INDEX;
    u32 p = pos;
    u32 floor = pos > 1024 ? pos - 1024 : 0;
    b32 body = 0;
    while (p > floor) {
        char c = text.data[p - 1];
        if (c == '}') {
            body = 1;
            break;
        }
        b32 word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!(word || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '*' || c == '&' || c == ',')) break;
        --p;
    }
    if (!body) return INVALID_INDEX;
    u32 first, count;
    u32 file = x->symbol_file[symbol];
    if (!cpl_file_range(x, file, &first, &count) || symbol < first || symbol >= first + count) return INVALID_INDEX;
    u32 parent = x->symbol_parent[symbol];
    u32 floor_symbol = symbol - first > 4096 ? symbol - 4096 : first;   // a body's members, bounded
    for (u32 s = symbol; s > floor_symbol;) {
        --s;
        if (x->symbol_parent[s] != parent) continue;   // the body's members
        u32 kind = x->symbol_kind[s];
        if (kind == SYMBOL_TYPEDEF) continue;          // an earlier declarator
        return cpl_type_kind(kind) ? s : INVALID_INDEX;
    }
    return INVALID_INDEX;
}

static b32 cpl_symbol_is(SearchIndex* x, u32 s, const char* name, u32 len) {
    return x->symbol_name_len[s] == len && memcmp(x->name_chars + x->symbol_name[s], name, len) == 0;
}

// A type (or namespace) symbol named `name`: the document's file first,
// then the index's declared names. Aliases are followed.
static u32 cpl_find_type(CplResolver* r, const char* name, u32 len, u32 depth) {
    SearchIndex* x = r->x;
    if (!x || !len || depth > 4 || ++r->steps > CPL_MAX_STEPS) return INVALID_INDEX;
    u32 found = INVALID_INDEX;
    u32 first, count;
    if (cpl_file_range(x, r->src->file, &first, &count)) {
        for (u32 s = first; s < first + count; ++s) {
            u32 kind = x->symbol_kind[s];
            if ((cpl_type_kind(kind) || kind == SYMBOL_TYPEDEF) && cpl_symbol_is(x, s, name, len)) {
                found = s;
                if (cpl_type_kind(kind)) break;
            }
        }
    }
    if (found == INVALID_INDEX) {
        u32 s = search_declared_name(x, name, len);
        if (s != INVALID_INDEX) {
            u32 kind = x->symbol_kind[s];
            if (cpl_type_kind(kind) || kind == SYMBOL_TYPEDEF || kind == SYMBOL_NAMESPACE) found = s;
        }
    }
    if (found != INVALID_INDEX && x->symbol_kind[found] == SYMBOL_TYPEDEF) {
        // typedef struct tagName { ... } Name, *PName;  (winuser.h's WNDCLASSW)
        u32 body = cpl_typedef_body(r, found);
        if (body != INVALID_INDEX) return body;
        CplType target;
        memset(&target, 0, sizeof(target));
        if (cpl_alias_target(r, found, &target)) {
            u32 t = cpl_find_type(r, target.name, target.len, depth + 1);
            if (t != INVALID_INDEX) return t;
        }
    }
    return found;
}

// A member named `name` of the type symbol (declared in its body), or
// INVALID_INDEX. Functions are preferred for calls.
static u32 cpl_direct_member(SearchIndex* x, u32 type, const char* name, u32 len, b32 call) {
    u32 first, count;
    if (!cpl_file_range(x, x->symbol_file[type], &first, &count)) return INVALID_INDEX;
    u32 found = INVALID_INDEX;
    for (u32 s = type + 1; s < first + count; ++s) {
        if (x->symbol_parent[s] != type || !cpl_symbol_is(x, s, name, len)) continue;
        u32 kind = x->symbol_kind[s];
        b32 function = kind == SYMBOL_FUNCTION;
        if (found == INVALID_INDEX || (call && function && x->symbol_kind[found] != SYMBOL_FUNCTION) ||
            (!call && !function && x->symbol_kind[found] == SYMBOL_FUNCTION)) {
            found = s;
        }
    }
    return found;
}

// The bases of a class symbol, read from its declaration.
static u32 cpl_bases(CplResolver* r, u32 type, CplType* out, u32 capacity) {
    SearchIndex* x = r->x;
    if (!cpl_class_kind(x->symbol_kind[type])) return 0;
    String name = cpl_symbol_name(x, type);
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, type, &text, &pos)) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos + name.len, MIN(text.len, pos + name.len + 2048), r->src->language);
    CplTok t;
    cpl_next(&lx, &t);
    if (cpl_punct(&t, '<')) {
        u32 depth = 1;
        while (depth) {
            cpl_next(&lx, &t);
            if (t.type == CT_EOF) return 0;
            if (cpl_punct(&t, '<')) ++depth;
            else if (cpl_punct(&t, '>')) --depth;
        }
        cpl_next(&lx, &t);
    }
    while (t.type == CT_IDENT && (cpl_word(text.data, t.start, t.len, "final") || cpl_word(text.data, t.start, t.len, "sealed"))) {
        cpl_next(&lx, &t);
    }
    if (!cpl_punct(&t, ':')) return 0;
    u32 n = 0;
    u32 angle = 0;
    u32 last_start = 0, last_len = 0;
    for (;;) {
        cpl_next(&lx, &t);
        b32 end = t.type == CT_EOF || cpl_punct(&t, '{') || cpl_punct(&t, ';') ||
                  (t.type == CT_IDENT && cpl_word(text.data, t.start, t.len, "where"));
        if (end || (angle == 0 && cpl_punct(&t, ','))) {
            if (last_len && n < capacity) {
                cpl_type_set(&out[n], text.data + last_start, last_len, 0, 0);
                ++n;
            }
            last_len = 0;
            if (end) break;
            continue;
        }
        if (cpl_punct(&t, '<')) ++angle;
        else if (cpl_punct(&t, '>') && angle) --angle;
        else if (angle == 0 && t.type == CT_IDENT && !cpl_word(text.data, t.start, t.len, "public") &&
                 !cpl_word(text.data, t.start, t.len, "protected") && !cpl_word(text.data, t.start, t.len, "private") &&
                 !cpl_word(text.data, t.start, t.len, "virtual")) {
            last_start = t.start;
            last_len = t.len;
        }
    }
    return n;
}

// A member of a type (or one of its bases) by name.
static u32 cpl_member(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len, b32 call, u32 depth) {
    if (depth > 4 || ++r->steps > CPL_MAX_STEPS) return INVALID_INDEX;
    u32 t = cpl_find_type(r, type, type_len, 0);
    if (t == INVALID_INDEX) return INVALID_INDEX;
    u32 m = cpl_direct_member(r->x, t, name, len, call);
    if (m != INVALID_INDEX) return m;
    CplType bases[COMPLETION_MAX_BASES];
    u32 n = cpl_bases(r, t, bases, COMPLETION_MAX_BASES);
    for (u32 i = 0; i < n; ++i) {
        m = cpl_member(r, bases[i].name, bases[i].len, name, len, call, depth + 1);
        if (m != INVALID_INDEX) return m;
    }
    return INVALID_INDEX;
}

static b32 cpl_type_of_symbol(CplResolver* r, u32 symbol, CplType* out, u32 depth) {
    SearchIndex* x = r->x;
    if (depth > CPL_MAX_NESTING || ++r->steps > CPL_MAX_STEPS) return 0;
    u32 kind = x->symbol_kind[symbol];
    String name = cpl_symbol_name(x, symbol);
    if (cpl_type_kind(kind) || kind == SYMBOL_NAMESPACE || kind == SYMBOL_TYPEDEF) {
        cpl_type_set(out, name.data, name.len, 0, 0);
        return 1;
    }
    if (kind == SYMBOL_ENUMERATOR) {
        u32 p = cpl_parent(x, symbol, atomic_load_u32(&x->symbol_count));
        if (p == INVALID_INDEX) return 0;
        String parent = cpl_symbol_name(x, p);
        cpl_type_set(out, parent.data, parent.len, 0, 0);
        return 1;
    }
    if (kind != SYMBOL_VARIABLE && kind != SYMBOL_PROPERTY && kind != SYMBOL_FUNCTION) return 0;
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, symbol, &text, &pos)) return 0;
    u32 init_start, init_len;
    if (!cpl_type_before(text, pos, name.len, r->src->language, out, &init_start, &init_len)) return 0;
    if (out->len) return 1;
    if (!init_len) return 0;
    // Resolving reads other files: this one stays while its chain is read.
    cpl_pin(r->src->files, text, 1);
    b32 resolved = cpl_resolve_text(r, text, init_start, init_len, 0, out, depth + 1);
    cpl_pin(r->src->files, text, -1);
    return resolved;
}

// ---------------------------------------------------------------------------
// Types through the reference assemblies (C#)

static const DotnetTypes* cpl_types(const CplResolver* r) {
    const DotnetTypes* t = r->src->types;
    return r->src->language == SOURCE_CSHARP && t && t->type_count && r->src->namespaces && r->ctx ? t : 0;
}

// Follows generic parameters through `subst` to the ref they stand for.
static u32 cpl_ref_resolve(const DotnetTypes* t, u32 ref, const u32* subst) {
    for (u32 i = 0; i < 4 && ref < t->ref_count && t->ref_kind[ref] == DOTNET_REF_VAR; ++i) {
        u32 n = t->ref_name[ref];
        if (!subst || n >= CPL_SUBST || !subst[n]) return ref;
        ref = subst[n] - 1;
    }
    return ref;
}

// `out` is ref `ref` (whose generic parameters stand for `subst`): its
// name, its first type argument's name, and its C# spelling.
static b32 cpl_type_from_ref(CplResolver* r, u32 ref, const u32* subst, CplType* out) {
    const DotnetTypes* t = cpl_types(r);
    if (!t) return 0;
    ref = cpl_ref_resolve(t, ref, subst);
    if (ref >= t->ref_count) return 0;
    u32 kind = t->ref_kind[ref];
    if (kind != DOTNET_REF_TYPE && kind != DOTNET_REF_ARRAY) return 0;
    // An array is named like its element, so elements read the same way
    // as before (`for (x : array)`), but its members are System.Array's.
    u32 named = ref;
    for (u32 i = 0; i < 8 && named < t->ref_count && t->ref_kind[named] == DOTNET_REF_ARRAY; ++i) {
        named = cpl_ref_resolve(t, t->ref_arg[named], subst);
    }
    if (named >= t->ref_count || t->ref_kind[named] != DOTNET_REF_TYPE || t->ref_name[named] >= t->name_count) return 0;
    String name = dotnet_name(t, t->ref_name[named]);
    String arg = str_make("", 0);
    if (kind == DOTNET_REF_TYPE) {
        u32 a = cpl_ref_resolve(t, t->ref_arg[ref], subst);
        if (a < t->ref_count && t->ref_kind[a] == DOTNET_REF_TYPE && t->ref_name[a] < t->name_count) {
            arg = dotnet_name(t, t->ref_name[a]);
        }
    }
    cpl_type_set(out, name.data, name.len, arg.data, arg.len);
    out->dotnet_ref = ref + 1;
    u32 refs[CPL_SUBST];
    for (u32 i = 0; i < CPL_SUBST; ++i) {
        out->subst[i] = subst ? subst[i] : 0;
        refs[i] = out->subst[i] ? out->subst[i] - 1 : INVALID_INDEX;
    }
    out->full_len = dotnet_ref_spell(t, ref, refs, CPL_SUBST, out->full, sizeof(out->full));
    return 1;
}

// The assembly type a CplType names: by its ref, else by its name and the
// document's imports. INVALID_INDEX when it is none.
static u32 cpl_dotnet_of(CplResolver* r, const CplType* type) {
    const DotnetTypes* t = cpl_types(r);
    if (!t) return INVALID_INDEX;
    if (type->dotnet_ref) {
        u32 ref = type->dotnet_ref - 1;
        if (ref >= t->ref_count) return INVALID_INDEX;
        if (t->ref_kind[ref] == DOTNET_REF_ARRAY) {
            return dotnet_types_find(t, dotnet_namespaces_find(r->src->namespaces, STR("System")), STR("Array"));
        }
        return dotnet_ref_type(t, r->src->namespaces, ref);
    }
    return cpl_dotnet_type_in(r->src, r->ctx, type->name, type->len);
}

// The full name of the assembly type a CplType names
// ("Anthropic.Services.IMessageService"), so a scope finds it without the
// document importing its namespace. 0 when it is not one.
static u32 cpl_dotnet_scope_name(CplResolver* r, const CplType* type, char* out, u32 capacity) {
    u32 found = cpl_dotnet_of(r, type);
    if (found == INVALID_INDEX) return 0;
    const DotnetTypes* t = r->src->types;
    String ns = dotnet_namespace(r->src->namespaces, t->type_namespace[found]);
    String name = dotnet_name(t, t->type_name[found]);
    if (ns.len + 1 + name.len >= capacity) return 0;
    u32 n = 0;
    if (ns.len) {
        memcpy(out, ns.data, ns.len);
        n = ns.len;
        out[n++] = '.';
    }
    memcpy(out + n, name.data, name.len);
    return n + name.len;
}

// The element of a collection: an array's, else the first type argument
// (`foreach (var x in list)`, `list[i]`).
static b32 cpl_element(CplResolver* r, const CplType* in, CplType* out) {
    const DotnetTypes* t = cpl_types(r);
    if (t && in->dotnet_ref && in->dotnet_ref - 1 < t->ref_count) {
        u32 ref = cpl_ref_resolve(t, in->dotnet_ref - 1, in->subst);
        u32 element = ref < t->ref_count ? t->ref_arg[ref] : INVALID_INDEX;
        if (element != INVALID_INDEX && cpl_type_from_ref(r, element, in->subst, out)) return 1;
    }
    if (in->arg_len) cpl_type_set(out, in->arg, in->arg_len, 0, 0);
    else if (in->dotnet_ref) return 0;
    else cpl_type_set(out, in->name, in->len, 0, 0);
    return 1;
}

// The type of member `name` of assembly type `receiver` (or of its bases):
// a field's or property's type, a method's return type, or with
// `out_param` its last out parameter's.
static b32 cpl_dotnet_member(CplResolver* r, const CplType* receiver, const char* name, u32 len, b32 out_param,
                             CplType* out) {
    const DotnetTypes* t = cpl_types(r);
    if (!t || ++r->steps > CPL_MAX_STEPS) return 0;
    u32 type = cpl_dotnet_of(r, receiver);
    // The receiver's type arguments are what its generic parameters stand for.
    u32 subst[CPL_SUBST];
    memset(subst, 0, sizeof(subst));
    if (receiver->dotnet_ref) {
        for (u32 i = 0; i < CPL_SUBST; ++i) {
            u32 a = dotnet_ref_argument(t, cpl_ref_resolve(t, receiver->dotnet_ref - 1, receiver->subst), i);
            if (a != INVALID_INDEX) subst[i] = cpl_ref_resolve(t, a, receiver->subst) + 1;
        }
    }
    String wanted = str_make(name, len);
    for (u32 depth = 0; type != INVALID_INDEX && depth < 16; ++depth) {
        u32 first = t->type_first[type];
        u32 end = first + t->type_member_count[type];
        for (u32 m = first; m < end && m < t->member_count; ++m) {
            if (dotnet_name(t, t->member_name[m]) != wanted) continue;
            u32 ref = out_param ? t->member_out[m] : t->member_type[m];
            if (ref >= t->ref_count) return 0;
            if (cpl_type_from_ref(r, ref, subst, out)) return 1;
            // `T` of a receiver known only by name: its written argument.
            if (t->ref_kind[ref] == DOTNET_REF_VAR && t->ref_name[ref] == 0 && !receiver->dotnet_ref &&
                receiver->arg_len && depth == 0) {
                cpl_type_set(out, receiver->arg, receiver->arg_len, 0, 0);
                return 1;
            }
            return 0;
        }
        type = cpl_dotnet_base_in(r->src, type);
        memset(subst, 0, sizeof(subst));   // a base's parameters are not followed
    }
    return 0;
}

// `await e`: what the task gives (Task<T>, ValueTask<T>: a T).
static b32 cpl_awaited(CplResolver* r, CplType* type) {
    b32 task = cpl_word(type->name, 0, type->len, "Task") || cpl_word(type->name, 0, type->len, "ValueTask");
    if (!task || (!type->arg_len && !type->dotnet_ref)) return 0;
    CplType result;
    memset(&result, 0, sizeof(result));
    if (!cpl_element(r, type, &result)) return 0;
    *type = result;
    return 1;
}

static b32 cpl_name_is(const char* a, u32 alen, const char* b, u32 blen) {
    return alen == blen && memcmp(a, b, alen) == 0;
}

static const CompletionDecl* cpl_find_decl(const CompletionContext* ctx, const char* text, const char* name, u32 len) {
    for (u32 i = ctx->decl_count; i-- > 0;) {
        const CompletionDecl* d = &ctx->decls[i];
        if (cpl_name_is(text + d->name_start, d->name_len, name, len)) return d;
    }
    return 0;
}

static b32 cpl_resolve_chain(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth);

// Whether the document declares a class body named `name` before the caret.
static b32 cpl_doc_class(const CompletionContext* ctx, const char* text, const char* name, u32 len) {
    for (u32 i = 0; i < ctx->class_count; ++i) {
        if (cpl_name_is(text + ctx->classes[i].name_start, ctx->classes[i].name_len, name, len)) return 1;
    }
    return 0;
}

// A member `name` of a class body the document declares (or of its bases).
static const CompletionDecl* cpl_doc_member(const CompletionContext* ctx, const char* text, const char* type,
                                            u32 type_len, const char* name, u32 len, u32 depth) {
    if (depth > 4) return 0;
    for (u32 i = 0; i < ctx->class_count; ++i) {
        const CompletionClass* c = &ctx->classes[i];
        if (!cpl_name_is(text + c->name_start, c->name_len, type, type_len)) continue;
        for (u32 m = c->first; m < c->first + c->count; ++m) {
            const CompletionDecl* d = &ctx->members[m];
            if (cpl_name_is(text + d->name_start, d->name_len, name, len)) return d;
        }
        for (u32 b = 0; b < c->base_count; ++b) {
            const CompletionDecl* d = cpl_doc_member(ctx, text, text + c->base_start[b], c->base_len[b], name, len,
                                                     depth + 1);
            if (d) return d;
        }
    }
    return 0;
}

static b32 cpl_type_of_decl(CplResolver* r, const CompletionDecl* d, CplType* out, u32 depth);

// The type of member `name` of `type`: the document's class bodies first,
// then the index.
static b32 cpl_member_type(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len, b32 call,
                           CplType* out, u32 depth) {
    const CompletionDecl* d = cpl_doc_member(r->ctx, r->src->text, type, type_len, name, len, 0);
    if (d) return cpl_type_of_decl(r, d, out, depth + 1);
    if (!r->x) return 0;
    u32 m = cpl_member(r, type, type_len, name, len, call, 0);
    return m != INVALID_INDEX && cpl_type_of_symbol(r, m, out, depth + 1);
}

// `x` of `out var x`: the out parameter's type of the call d->init names
// (`block.TryPickText` in `block.TryPickText(out var x)`).
static b32 cpl_out_type(CplResolver* r, const CompletionDecl* d, CplType* out, u32 depth) {
    if (!cpl_types(r)) return 0;
    String text = str_make(r->src->text, r->src->length);
    CplLex lx;
    u32 n = 0, mark = 0;
    const CplTok* t = cpl_tokens_push(r, &lx, text, d->init_start, d->init_len, &n, &mark);
    CompletionChain chain;
    memset(&chain, 0, sizeof(chain));
    if (t && n) cpl_chain_backward(&lx, t, 0, n - 1, &chain);
    cpl_tokens_pop(r, mark);   // the chain keeps text offsets, not tokens
    if (chain.count < 2 || chain.sep[chain.count - 2] != COMPLETION_ACCESS_MEMBER) return 0;
    CompletionChain receiver = chain;
    --receiver.count;
    CplType type;
    memset(&type, 0, sizeof(type));
    if (!cpl_resolve_chain(r, text, &receiver, 1, &type, depth + 1)) return 0;
    return cpl_dotnet_member(r, &type, text.data + chain.start[chain.count - 1], chain.len[chain.count - 1], 1, out);
}

static b32 cpl_type_of_decl(CplResolver* r, const CompletionDecl* d, CplType* out, u32 depth) {
    const char* text = r->src->text;
    if (depth > CPL_MAX_NESTING || ++r->steps > CPL_MAX_STEPS) return 0;
    if (d->type_len) {
        cpl_type_set(out, text + d->type_start, d->type_len, text + d->arg_start, d->arg_len);
        cpl_type_full(out, text, d);
        return 1;
    }
    if (!d->init_len) return 0;
    if (d->out_param) return cpl_out_type(r, d, out, depth);
    CplType range;
    memset(&range, 0, sizeof(range));
    if (!cpl_resolve_text(r, str_make(text, r->src->length), d->init_start, d->init_len, 1, &range, depth + 1)) return 0;
    // The element of a container (its template argument) or of an array.
    if (d->range_for) return cpl_element(r, &range, out);
    *out = range;
    return 1;
}

static b32 cpl_smart_pointer(const CplType* t) {
    if (!t->arg_len) return 0;
    for (u32 i = 0; i + 3 <= t->len; ++i) {
        char a = char_lower(t->name[i]), b = char_lower(t->name[i + 1]), c = char_lower(t->name[i + 2]);
        if ((a == 'p' && b == 't' && c == 'r') || (a == 'r' && b == 'e' && c == 'f')) return 1;
    }
    return 0;
}

// The type of a component that starts a chain.
static b32 cpl_resolve_first(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth) {
    const char* name = text.data + chain->start[0];
    u32 len = chain->len[0];
    b32 call = (chain->flags[0] & COMPLETION_CHAIN_CALL) != 0;
    const CompletionContext* ctx = r->ctx;
    const char* doc = r->src->text;
    if (chain->constructed) {
        cpl_type_set(out, name, len, 0, 0);
        return 1;
    }
    if (document && (cpl_word(name, 0, len, "this") || cpl_word(name, 0, len, "base"))) {
        if (!ctx->class_len) return 0;
        if (cpl_word(name, 0, len, "base")) {
            if (ctx->base_count) {
                cpl_type_set(out, doc + ctx->base_start[0], ctx->base_len[0], 0, 0);
                return 1;
            }
            u32 t = cpl_find_type(r, doc + ctx->class_start, ctx->class_len, 0);
            return t != INVALID_INDEX && cpl_bases(r, t, out, 1);   // the first base
        }
        cpl_type_set(out, doc + ctx->class_start, ctx->class_len, 0, 0);
        return 1;
    }
    if (document) {
        const CompletionDecl* d = cpl_find_decl(ctx, doc, name, len);
        if (d) return cpl_type_of_decl(r, d, out, depth + 1);
    }
    if (document && ctx->class_len &&
        cpl_member_type(r, doc + ctx->class_start, ctx->class_len, name, len, call, out, depth)) {
        return 1;
    }
    if ((!call || chain->sep[0] == COMPLETION_ACCESS_SCOPE || chain->constructed) && cpl_doc_class(ctx, doc, name, len)) {
        cpl_type_set(out, name, len, 0, 0);
        return 1;
    }
    if (!r->x) {
        if (!call && cpl_types(r) && cpl_dotnet_type_in(r->src, r->ctx, name, len) != INVALID_INDEX) {
            cpl_type_set(out, name, len, 0, 0);
            return 1;
        }
        return 0;
    }
    if (!call || chain->sep[0] == COMPLETION_ACCESS_SCOPE) {
        u32 t = cpl_find_type(r, name, len, 0);
        if (t != INVALID_INDEX) {
            String n = cpl_symbol_name(r->x, t);
            cpl_type_set(out, n.data, n.len, 0, 0);
            return 1;
        }
    }
    // C#: a reference assembly's type (`Console.ReadLine()`, `Model.X`).
    if (!call && cpl_types(r) && cpl_dotnet_type_in(r->src, r->ctx, name, len) != INVALID_INDEX) {
        cpl_type_set(out, name, len, 0, 0);
        return 1;
    }
    // Variables of the document's own file, then any declared name.
    u32 first, count;
    if (cpl_file_range(r->x, r->src->file, &first, &count)) {
        for (u32 s = first; s < first + count; ++s) {
            u32 kind = r->x->symbol_kind[s];
            if ((kind == SYMBOL_VARIABLE || kind == SYMBOL_FUNCTION || kind == SYMBOL_PROPERTY) &&
                cpl_symbol_is(r->x, s, name, len) && cpl_parent(r->x, s, atomic_load_u32(&r->x->symbol_count)) == INVALID_INDEX) {
                if (cpl_type_of_symbol(r, s, out, depth + 1)) return 1;
            }
        }
    }
    // Any declared name: a function's return type, a variable's type, Type(...).
    u32 s = search_declared_name(r->x, name, len);
    if (s != INVALID_INDEX && cpl_type_of_symbol(r, s, out, depth + 1)) return 1;
    // Cast<T>(x), make_unique<T>(), static_cast<T*>(p): a T.
    if (call && chain->arg_len[0]) {
        cpl_type_set(out, text.data + chain->arg_start[0], chain->arg_len[0], 0, 0);
        return 1;
    }
    return 0;
}

static b32 cpl_resolve_chain(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth) {
    if (!chain->count || depth > CPL_MAX_NESTING + 2) return 0;
    CplType type;
    memset(&type, 0, sizeof(type));
    if (!cpl_resolve_first(r, text, chain, document, &type, depth)) return 0;
    for (u32 i = 0;; ++i) {
        if (chain->flags[i] & COMPLETION_CHAIN_INDEX) {
            CplType element;
            memset(&element, 0, sizeof(element));
            if (type.dotnet_ref && cpl_element(r, &type, &element)) type = element;
            else if (type.arg_len) cpl_type_set(&type, type.arg, type.arg_len, 0, 0);
            else type.full_len = 0;   // an element: its spelling is not known
        }
        if (chain->arrow[i] && cpl_smart_pointer(&type)) cpl_type_set(&type, type.arg, type.arg_len, 0, 0);
        if (i + 1 >= chain->count) break;
        const char* name = text.data + chain->start[i + 1];
        u32 len = chain->len[i + 1];
        b32 call = (chain->flags[i + 1] & COMPLETION_CHAIN_CALL) != 0;
        CplType next;
        memset(&next, 0, sizeof(next));
        // A reference assembly's type is followed through its signatures;
        // a type known only by name is looked for in the solution first.
        b32 found = type.dotnet_ref && cpl_dotnet_member(r, &type, name, len, 0, &next);
        if (!found) found = cpl_member_type(r, type.name, type.len, name, len, call, &next, depth);
        if (!found && !type.dotnet_ref) found = cpl_dotnet_member(r, &type, name, len, 0, &next);
        if (!found && chain->sep[i] == COMPLETION_ACCESS_SCOPE) {
            // Namespace::Type
            u32 t = r->x ? cpl_find_type(r, name, len, 0) : INVALID_INDEX;
            if (t != INVALID_INDEX) {
                String n = cpl_symbol_name(r->x, t);
                cpl_type_set(&next, n.data, n.len, 0, 0);
                found = 1;
            } else if (cpl_doc_class(r->ctx, r->src->text, name, len)) {
                cpl_type_set(&next, name, len, 0, 0);
                found = 1;
            }
        }
        if (!found && call && chain->arg_len[i + 1]) {
            // ...->Get<T>(): a T.
            cpl_type_set(&next, text.data + chain->arg_start[i + 1], chain->arg_len[i + 1], 0, 0);
            found = 1;
        }
        if (!found) return 0;
        type = next;
    }
    *out = type;
    return 1;
}

// Resolves an expression like an initializer: `new Foo(...)`, `make()`,
// `a.b->c`, `static_cast<T*>(p)`.
static b32 cpl_resolve_tokens(CplResolver* r, const CplLex* lx, const CplTok* t, u32 n, String text, b32 document,
                              CplType* out, u32 depth);

static b32 cpl_resolve_text(CplResolver* r, String text, u32 start, u32 len, b32 document, CplType* out, u32 depth) {
    if (depth > CPL_MAX_NESTING + 2 || ++r->steps > CPL_MAX_STEPS) return 0;
    CplLex lx;
    u32 n = 0, mark = 0;
    const CplTok* t = cpl_tokens_push(r, &lx, text, start, len, &n, &mark);
    b32 ok = t && n && cpl_resolve_tokens(r, &lx, t, n, text, document, out, depth);
    cpl_tokens_pop(r, mark);
    return ok;
}

// The expression of tokens t[0, n) (lexed by `lx` from `text`).
static b32 cpl_resolve_tokens(CplResolver* r, const CplLex* lx, const CplTok* t, u32 n, String text, b32 document,
                              CplType* out, u32 depth) {
    u32 i = 0;
    b32 constructed = 0;
    u32 awaits = 0;
    while (i < n && r->src->language == SOURCE_CSHARP && cpl_tok_is(lx, &t[i], "await")) {
        ++awaits;
        ++i;
    }
    if (i < n && cpl_tok_is(lx, &t[i], "new")) {
        constructed = 1;
        ++i;
    }
    while (i < n && cpl_punct(&t[i], '*')) ++i;   // *it
    if (i >= n) return 0;                          // `new;`, `*;`: no expression
    // The primary expression: up to where the postfix chain ends.
    u32 end = i;
    u32 depth_p = 0;
    for (u32 k = i; k < n; ++k) {
        const CplTok* x = &t[k];
        if (cpl_punct(x, '(') || cpl_punct(x, '[') || cpl_punct(x, '<')) {
            char open = x->c;
            char close = open == '(' ? ')' : open == '[' ? ']' : '>';
            u32 m = cpl_match_forward(t, k, n, open, close);
            if (m == INVALID_INDEX) break;
            k = m;
            end = k;
            (void)depth_p;
            continue;
        }
        if (x->type == CT_IDENT || cpl_punct(x, '.') || (x->type == CT_PUNCT && (x->c == CPL_ARROW || x->c == CPL_SCOPE))) {
            end = k;
            continue;
        }
        break;
    }
    CompletionChain chain;
    cpl_chain_backward(lx, t, i, end, &chain);
    if (!chain.count) return 0;
    if (constructed) chain.constructed = chain.count == 1;
    if (constructed && chain.count > 1) {
        // new ns::Foo(...)
        cpl_type_set(out, text.data + chain.start[chain.count - 1], chain.len[chain.count - 1], 0, 0);
        return 1;
    }
    // static_cast<T>(x), dynamic_cast<T>(x): a T.
    if (chain.count == 1 && chain.arg_len[0] &&
        (cpl_word(text.data, chain.start[0], chain.len[0], "static_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "dynamic_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "reinterpret_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "const_cast"))) {
        cpl_type_set(out, text.data + chain.arg_start[0], chain.arg_len[0], 0, 0);
        return 1;
    }
    if (!cpl_resolve_chain(r, text, &chain, document, out, depth + 1)) return 0;
    for (u32 k = 0; k < awaits; ++k) {
        if (!cpl_awaited(r, out)) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Items

#define CPL_BONUS_LOCAL 300
#define CPL_BONUS_MEMBER 250
#define CPL_BONUS_BASE_MEMBER 230
#define CPL_BONUS_FILE 100
#define CPL_BONUS_KEYWORD 80
#define CPL_BONUS_WORD 60

static s32 cpl_compare(const CompletionItem* a, const CompletionItem* b) {
    if (a->score != b->score) return a->score > b->score ? -1 : 1;
    s32 c = str_cmp_nocase(str_make(a->name, a->name_len), str_make(b->name, b->name_len));
    if (c) return c;
    u32 n = MIN(a->name_len, b->name_len);
    s32 d = memcmp(a->name, b->name, n);
    if (d) return d;
    return a->name_len < b->name_len ? -1 : a->name_len > b->name_len ? 1 : 0;
}

static void cpl_find_worst(CompletionSession* s) {
    u32 worst = 0;
    for (u32 i = 1; i < s->count; ++i) {
        if (cpl_compare(&s->items[i], &s->items[worst]) > 0) worst = i;
    }
    s->worst = worst;
}

struct CplCandidate {
    const char* name;
    u32 len;
    s32 score;
    u8  kind;
    u32 symbol;
    u32 file;
    u32 line;
    u32 decl;
    const char* detail;
    u32 detail_len;
};

// Adds a candidate (the best of equally named ones stays). Returns the item
// or 0.
static CompletionItem* cpl_insert(CompletionSession* s, const CplCandidate* c) {
    if (c->len == 0 || c->len >= COMPLETION_NAME_CAP) return 0;
    CompletionItem probe;
    probe.score = c->score;
    memcpy(probe.name, c->name, c->len);
    probe.name_len = c->len;
    b32 full = s->count == COMPLETION_MAX_ITEMS;
    u32 hash = cpl_hash(c->name, c->len);
    for (u32 i = 0; i < s->count; ++i) {
        CompletionItem* it = &s->items[i];
        if (it->hash != hash || it->name_len != c->len || memcmp(it->name, c->name, c->len) != 0) continue;
        // The same name: the better declaration describes it; a document
        // word only adds its score to a symbol.
        b32 better = c->score > it->score;
        b32 described = it->kind == COMPLETION_KIND_WORD && c->kind != COMPLETION_KIND_WORD;
        if (!better && !described) return it;
        if (better) {
            it->score = c->score;
            it->bonus = c->score - completion_match(s->prefix, s->lower, s->prefix_len, c->name, c->len);
        }
        if (c->kind != COMPLETION_KIND_WORD && (described || better)) {
            it->kind = c->kind;
            it->symbol = c->symbol;
            it->file = c->file;
            it->line = c->line;
            it->decl = c->decl;
            it->detail_len = MIN(c->detail_len, (u32)COMPLETION_DETAIL_CAP - 1);
            if (it->detail_len) memcpy(it->detail, c->detail, it->detail_len);
        }
        s->sorted = 0;
        ++s->version;
        if (full) cpl_find_worst(s);
        return it;
    }
    u32 slot;
    if (full) {
        if (cpl_compare(&probe, &s->items[s->worst]) >= 0) return 0;
        slot = s->worst;
    } else {
        slot = s->count++;
    }
    CompletionItem* it = &s->items[slot];
    memcpy(it->name, c->name, c->len);
    it->name[c->len] = 0;
    it->name_len = c->len;
    it->detail_len = MIN(c->detail_len, (u32)COMPLETION_DETAIL_CAP - 1);
    if (it->detail_len) memcpy(it->detail, c->detail, it->detail_len);
    it->detail[it->detail_len] = 0;
    it->score = c->score;
    it->bonus = c->score - completion_match(s->prefix, s->lower, s->prefix_len, c->name, c->len);
    it->hash = hash;
    it->symbol = c->symbol;
    it->file = c->file;
    it->line = c->line;
    it->decl = c->decl;
    it->kind = c->kind;
    s->sorted = 0;
    ++s->version;
    if (s->count == COMPLETION_MAX_ITEMS) cpl_find_worst(s);
    return it;
}

// Cheap rejection before a candidate is built: it cannot beat the worst item.
static b32 cpl_hopeless(const CompletionSession* s, s32 score) {
    return s->count == COMPLETION_MAX_ITEMS && score < s->items[s->worst].score;
}

static void cpl_sort(CompletionSession* s) {
    if (s->sorted) return;
    for (u32 i = 0; i < s->count; ++i) s->order[i] = i;
    for (u32 i = 1; i < s->count; ++i) {
        u32 v = s->order[i];
        u32 j = i;
        while (j > 0 && cpl_compare(&s->items[v], &s->items[s->order[j - 1]]) < 0) {
            s->order[j] = s->order[j - 1];
            --j;
        }
        s->order[j] = v;
    }
    s->sorted = 1;
}

const CompletionItem* completion_item(CompletionSession* s, u32 i) {
    cpl_sort(s);
    return i < s->count ? &s->items[s->order[i]] : 0;
}

static s32 cpl_score(const CompletionSession* s, const char* name, u32 len) {
    return completion_match(s->prefix, s->lower, s->prefix_len, name, len);
}

static b32 cpl_quick_reject(const CompletionSession* s, const char* name, u32 len) {
    if (!s->prefix_len) return 0;
    if (len < s->prefix_len) return 1;
    return (s->prefix_mask & ~cpl_mask(name, len)) != 0;
}

// Which listed scope a parent name is, or -1.
static s32 cpl_scope_of(const CompletionSession* s, const char* name, u32 len) {
    if (!s->scope_count) return -1;
    u32 hash = cpl_hash(name, len);
    for (u32 i = 0; i < s->scope_count; ++i) {
        if (s->scope_hash[i] == hash && cpl_name_is(s->scope[i], s->scope_len[i], name, len)) return (s32)i;
    }
    return -1;
}

static void cpl_add_scope(CompletionSession* s, const char* name, u32 len, u32 symbol) {
    if (!len || len >= COMPLETION_NAME_CAP || s->scope_count >= COMPLETION_MAX_SCOPES) return;
    if (cpl_scope_of(s, name, len) >= 0) return;
    u32 i = s->scope_count++;
    memcpy(s->scope[i], name, len);
    s->scope_len[i] = len;
    s->scope_hash[i] = cpl_hash(name, len);
    s->scope_symbol[i] = symbol;
}

// Adds a type (by the name it is declared with, through aliases), then its
// bases breadth first.
static void cpl_add_type_scopes(CplResolver* r, const char* name, u32 len) {
    CompletionSession* s = r->s;
    u32 begin = s->scope_count;
    u32 t = r->x ? cpl_find_type(r, name, len, 0) : INVALID_INDEX;
    if (t != INVALID_INDEX) {
        String real = cpl_symbol_name(r->x, t);
        cpl_add_scope(s, real.data, real.len, t);
    } else {
        cpl_add_scope(s, name, len, INVALID_INDEX);
    }
    if (s->scope_count == begin) return;
    const CompletionContext* ctx = r->ctx;
    const char* text = r->src->text;
    for (u32 i = begin; i < s->scope_count; ++i) {
        // Bases of the class bodies the document declares ...
        for (u32 k = 0; k < ctx->class_count; ++k) {
            const CompletionClass* c = &ctx->classes[k];
            if (!cpl_name_is(text + c->name_start, c->name_len, s->scope[i], s->scope_len[i])) continue;
            for (u32 b = 0; b < c->base_count; ++b) {
                cpl_add_scope(s, text + c->base_start[b], c->base_len[b], INVALID_INDEX);
            }
        }
        // ... and of the index's.
        if (!r->x) continue;
        u32 scope = s->scope_symbol[i];
        if (scope == INVALID_INDEX) scope = s->scope_symbol[i] = cpl_find_type(r, s->scope[i], s->scope_len[i], 0);
        if (scope == INVALID_INDEX) continue;
        CplType bases[COMPLETION_MAX_BASES];
        u32 n = cpl_bases(r, scope, bases, COMPLETION_MAX_BASES);
        for (u32 b = 0; b < n; ++b) cpl_add_scope(s, bases[b].name, bases[b].len, INVALID_INDEX);
    }
}

static String cpl_kind_detail(u32 kind) {
    switch (kind) {
    case COMPLETION_KIND_KEYWORD: return STR("keyword");
    case COMPLETION_KIND_PARAMETER: return STR("parameter");
    case COMPLETION_KIND_LOCAL: return STR("local");
    default: return str_make("", 0);
    }
}

// ---------------------------------------------------------------------------
// Namespaces in a C# using directive.

// Whether the word at `word_start` is the namespace of a using directive:
// `using A.B.wo`, `global using wo`, `using static A.wo`, `using X = A.wo`.
// The namespace typed before the word ("A.B") goes into s->qualifier.
static b32 cpl_using_directive(CompletionSession* s, const char* text, u32 word_start) {
    u32 p = word_start;
    u32 parts_start[COMPLETION_MAX_CHAIN], parts_len[COMPLETION_MAX_CHAIN];
    u32 parts = 0;
    for (;;) {
        while (p > 0 && (text[p - 1] == ' ' || text[p - 1] == '\t')) --p;
        if (p == 0 || text[p - 1] != '.') break;
        --p;
        while (p > 0 && (text[p - 1] == ' ' || text[p - 1] == '\t')) --p;
        u32 end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        if (p == end || !cpl_ident_start(text[p]) || parts == COMPLETION_MAX_CHAIN) return 0;
        parts_start[parts] = p;
        parts_len[parts] = end - p;
        ++parts;
    }
    // The keyword before the name (an alias's `=` comes after `using X`).
    b32 alias = 0;
    while (p > 0 && char_is_space(text[p - 1])) --p;
    if (p > 0 && text[p - 1] == '=') {
        --p;
        while (p > 0 && char_is_space(text[p - 1])) --p;
        u32 end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        if (p == end) return 0;
        while (p > 0 && char_is_space(text[p - 1])) --p;
        alias = 1;
    }
    u32 end = p;
    while (p > 0 && cpl_ident_char(text[p - 1])) --p;
    String word = str_make(text + p, end - p);
    b32 is_static = word == STR("static") && !alias;
    if (is_static) {
        while (p > 0 && char_is_space(text[p - 1])) --p;
        end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        word = str_make(text + p, end - p);
    }
    if (word != STR("using")) return 0;
    // The directive starts a line or follows another declaration (or
    // `global`).
    u32 q = p;
    while (q > 0 && (text[q - 1] == ' ' || text[q - 1] == '\t')) --q;
    b32 starts = q == 0 || text[q - 1] == '\n' || text[q - 1] == '\r' || text[q - 1] == ';' || text[q - 1] == '{' ||
                 text[q - 1] == '}';
    if (!starts) {
        u32 global_end = q;
        while (q > 0 && cpl_ident_char(text[q - 1])) --q;
        starts = str_make(text + q, global_end - q) == STR("global");
    }
    if (!starts) return 0;
    // "A.B": the parts were found last first.
    u32 len = 0;
    for (u32 i = parts; i-- > 0;) {
        if (len + parts_len[i] + 1 >= COMPLETION_NAME_CAP) return 0;
        if (len) s->qualifier[len++] = '.';
        memcpy(s->qualifier + len, text + parts_start[i], parts_len[i]);
        len += parts_len[i];
    }
    s->qualifier[len] = 0;
    s->qualifier_len = len;
    s->using_keywords = !parts && !alias && !is_static;
    s->namespace_access = is_static;
    return 1;
}

// A namespace's next part under the qualifier.
static void cpl_add_namespace_item(CompletionSession* s, const char* name, u32 len) {
    if (cpl_quick_reject(s, name, len)) return;
    s32 score = cpl_score(s, name, len);
    if (score < 0 || cpl_hopeless(s, score)) return;
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = SYMBOL_NAMESPACE;
    c.symbol = c.file = c.decl = INVALID_INDEX;
    c.line = 0;
    c.detail = "namespace";
    c.detail_len = 9;
    cpl_insert(s, &c);
}

// `full` is a namespace ("System.Collections.Generic"): under the
// qualifier ("System"), its next part ("Collections") is an item.
static void cpl_add_namespace_under(CompletionSession* s, const char* full, u32 len) {
    u32 q = s->qualifier_len;
    if (q) {
        if (len <= q + 1 || full[q] != '.' || memcmp(full, s->qualifier, q) != 0) return;
        full += q + 1;
        len -= q + 1;
    }
    u32 part = 0;
    while (part < len && full[part] != '.') ++part;
    if (part) cpl_add_namespace_item(s, full, part);
}

// The reference assemblies' namespaces under the qualifier.
static void cpl_add_namespaces(CompletionSession* s) {
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!ns) return;
    u32 q = s->qualifier_len;
    for (u32 i = 0; i < ns->count; ++i) {
        // Every parent is in the set too: the children of the qualifier
        // are the names whose parent it is.
        if (ns->parent_len[i] != q) continue;
        String name = dotnet_namespace(ns, i);
        if (q && memcmp(name.data, s->qualifier, q) != 0) continue;
        cpl_add_namespace_under(s, name.data, name.len);
    }
}

// An index symbol in a using directive: the namespaces the solution's C#
// files declare (`namespace A.B;`, or `namespace B` inside `namespace A`).
static void cpl_consider_namespace(CompletionSession* s, u32 sym, u32 published) {
    SearchIndex* x = s->index;
    if (x->symbol_kind[sym] != SYMBOL_NAMESPACE || !search_symbol_alive(x, sym)) return;
    if (!str_ends_with_nocase(search_file_name(x, x->symbol_file[sym]), STR(".cs"))) return;
    // The full name, from the outermost namespace in.
    u32 chain[8];
    u32 depth = 0;
    for (u32 at = sym; at != INVALID_INDEX && depth < ARRAY_COUNT(chain); at = cpl_parent(x, at, published)) {
        if (x->symbol_kind[at] != SYMBOL_NAMESPACE) return;
        chain[depth++] = at;
    }
    char full[COMPLETION_NAME_CAP];
    u32 len = 0;
    for (u32 i = depth; i-- > 0;) {
        String name = cpl_symbol_name(x, chain[i]);
        if (len && len + 1 < sizeof(full)) full[len++] = '.';
        for (u32 k = 0; k < name.len && len + 1 < sizeof(full); ++k) {
            if (!char_is_space(name.data[k])) full[len++] = name.data[k];
        }
    }
    cpl_add_namespace_under(s, full, len);
}

// ---------------------------------------------------------------------------
// The reference assemblies' types and members (C#).

static void cpl_add_import(CompletionContext* s, const char* name, u32 len, b32 is_static) {
    if (!len || s->import_count >= COMPLETION_MAX_IMPORTS || len > COMPLETION_IMPORT_BYTES - s->import_used) return;
    for (u32 i = 0; i < s->import_count; ++i) {
        if (s->import_len[i] == len && s->import_static[i] == (u8)is_static &&
            memcmp(s->import_chars + s->import_start[i], name, len) == 0) {
            return;
        }
    }
    u32 i = s->import_count++;
    memcpy(s->import_chars + s->import_used, name, len);
    s->import_start[i] = s->import_used;
    s->import_len[i] = (u16)len;
    s->import_static[i] = (u8)is_static;
    s->import_used += len;
}

static String cpl_import(const CompletionContext* s, u32 i) {
    return str_make(s->import_chars + s->import_start[i], s->import_len[i]);
}

// The namespaces the document imports before the caret: its using
// directives and the namespaces it declares (with their parents), read up
// to its first type declaration, where they end.
static void cpl_read_imports(CompletionContext* s, const CompletionSource* src) {
    s->import_count = 0;
    s->import_used = 0;
    for (u32 i = 0; i < DOTNET_IMPLICIT_USINGS; ++i) {
        cpl_add_import(s, dotnet_implicit_usings[i], (u32)strlen(dotnet_implicit_usings[i]), 0);
    }
    CplLex lx;
    cpl_lex_init(&lx, src->text, 0, src->caret, src->language);
    CplTok t;
    b32 starts = 1;   // a directive can start here
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (t.type != CT_IDENT) {
            starts = cpl_punct(&t, ';') || cpl_punct(&t, '{') || cpl_punct(&t, '}') || cpl_punct(&t, ']');
            continue;
        }
        if (cpl_tok_is(&lx, &t, "class") || cpl_tok_is(&lx, &t, "struct") || cpl_tok_is(&lx, &t, "interface") ||
            cpl_tok_is(&lx, &t, "enum") || cpl_tok_is(&lx, &t, "record") || cpl_tok_is(&lx, &t, "delegate")) {
            break;
        }
        b32 is_namespace = cpl_tok_is(&lx, &t, "namespace");
        if (!starts || (!is_namespace && !cpl_tok_is(&lx, &t, "using"))) {
            starts = cpl_tok_is(&lx, &t, "global");
            continue;
        }
        // `using A.B;`, `using static A.B.T;`, `namespace A.B` (not an
        // alias, `using (...)` or `using var`).
        b32 is_static = 0;
        cpl_next(&lx, &t);
        if (!is_namespace && t.type == CT_IDENT && cpl_tok_is(&lx, &t, "static")) {
            is_static = 1;
            cpl_next(&lx, &t);
        }
        char name[COMPLETION_NAME_CAP];
        u32 len = 0;
        while (t.type == CT_IDENT && len + t.len + 1 < sizeof(name)) {
            if (len) name[len++] = '.';
            memcpy(name + len, src->text + t.start, t.len);
            len += t.len;
            if (is_namespace) cpl_add_import(s, name, len, 0);
            cpl_next(&lx, &t);
            if (!cpl_punct(&t, '.')) break;
            cpl_next(&lx, &t);
        }
        if (!is_namespace && len && cpl_punct(&t, ';')) cpl_add_import(s, name, len, is_static);
        if (t.type == CT_EOF) break;
        starts = cpl_punct(&t, ';') || cpl_punct(&t, '{');
    }
}

// The assembly type that `name` ("List", or "System.Collections.Generic.List")
// names in the document, or INVALID_INDEX.
static u32 cpl_dotnet_type_in(const CompletionSource* src, const CompletionContext* s, const char* name, u32 len) {
    const DotnetTypes* types = src->types;
    const DotnetNamespaces* ns = src->namespaces;
    if (!types || !ns || !types->type_count || !len) return INVALID_INDEX;
    String n = str_make(name, len);
    u32 dot = len;
    while (dot > 0 && name[dot - 1] != '.') --dot;
    if (dot) return dotnet_types_find(types, dotnet_namespaces_find(ns, str_prefix(n, dot - 1)), str_skip(n, dot));
    for (u32 i = 0; i < s->import_count; ++i) {
        if (s->import_static[i]) continue;
        u32 found = dotnet_types_find(types, dotnet_namespaces_find(ns, cpl_import(s, i)), n);
        if (found != INVALID_INDEX) return found;
    }
    return INVALID_INDEX;
}

static u32 cpl_dotnet_type(const CompletionSession* s, const char* name, u32 len) {
    return cpl_dotnet_type_in(&s->source, &s->context, name, len);
}

// The base of assembly type `type`, when the assemblies have it.
static u32 cpl_dotnet_base_in(const CompletionSource* src, u32 type) {
    const DotnetTypes* types = src->types;
    u32 name = types->type_base_name[type], space = types->type_base_namespace[type];
    if (name == INVALID_INDEX || space == INVALID_INDEX) return INVALID_INDEX;
    u32 found = dotnet_namespaces_find(src->namespaces, dotnet_name(types, space));
    return dotnet_types_find(types, found, dotnet_name(types, name));
}

static u32 cpl_dotnet_base(const CompletionSession* s, u32 type) {
    return cpl_dotnet_base_in(&s->source, type);
}

static void cpl_add_dotnet_type(CompletionSession* s, u32 type) {
    const DotnetTypes* types = s->source.types;
    u32 n = types->type_name[type];
    u32 len = types->name_len[n];
    if (s->prefix_len && (len < s->prefix_len || (s->prefix_mask & ~types->name_mask[n]))) return;
    const char* name = types->chars + types->name_start[n];
    s32 score = cpl_score(s, name, len);
    if (score < 0 || cpl_hopeless(s, score)) return;
    String space = dotnet_namespace(s->source.namespaces, types->type_namespace[type]);
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = types->type_kind[type];
    c.symbol = c.file = c.decl = INVALID_INDEX;
    c.line = 0;
    c.detail = space.data;
    c.detail_len = space.len;
    cpl_insert(s, &c);
}

// The types of the imported namespaces, or with `only` of that namespace.
static void cpl_add_dotnet_types(CompletionSession* s, u32 only) {
    const DotnetTypes* types = s->source.types;
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!types || !ns || !types->type_count) return;
    u64 wanted[DOTNET_MAX_NAMESPACES / 64];
    memset(wanted, 0, sizeof(wanted));
    b32 any = 0;
    for (u32 i = 0; i < s->context.import_count + 1; ++i) {
        u32 space = i < s->context.import_count ? (only == INVALID_INDEX && !s->context.import_static[i]
                                               ? dotnet_namespaces_find(ns, cpl_import(&s->context, i))
                                               : INVALID_INDEX)
                                        : only;
        if (space >= DOTNET_MAX_NAMESPACES) continue;
        wanted[space >> 6] |= 1ull << (space & 63);
        any = 1;
    }
    if (!any) return;
    for (u32 i = 0; i < types->type_count; ++i) {
        u32 space = types->type_namespace[i];
        if (space < ns->count && (wanted[space >> 6] & (1ull << (space & 63)))) cpl_add_dotnet_type(s, i);
    }
}

// The members of assembly type `type` that `want` (CompletionDotnetMembers) asks for.
static void cpl_add_dotnet_type_members(CompletionSession* s, u32 type, u32 want, s32 bonus) {
    const DotnetTypes* types = s->source.types;
    String owner = dotnet_name(types, types->type_name[type]);
    u32 first = types->type_first[type];
    u32 end = first + types->type_member_count[type];
    for (u32 m = first; m < end && m < types->member_count; ++m) {
        b32 is_static = (types->member_flags[m] & DOTNET_MEMBER_STATIC) != 0;
        if (!(want & (is_static ? COMPLETION_DOTNET_STATIC : COMPLETION_DOTNET_INSTANCE))) continue;
        u32 n = types->member_name[m];
        u32 len = types->name_len[n];
        if (s->prefix_len && (len < s->prefix_len || (s->prefix_mask & ~types->name_mask[n]))) continue;
        const char* name = types->chars + types->name_start[n];
        s32 score = cpl_score(s, name, len);
        if (score < 0 || cpl_hopeless(s, score + bonus)) continue;
        CplCandidate c;
        c.name = name;
        c.len = len;
        c.score = score + bonus;
        c.kind = types->member_kind[m];
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = 0;
        c.detail = owner.data;
        c.detail_len = owner.len;
        cpl_insert(s, &c);
    }
}

// The members of the listed scopes that are assembly types, and of their
// bases; and unqualified, the static members of `using static` types.
static void cpl_add_dotnet_members(CompletionSession* s) {
    if (!s->source.types || !s->source.types->type_count) return;
    b32 unqualified = s->access == COMPLETION_ACCESS_NONE;
    for (u32 i = 0; s->dotnet_members && i < s->scope_count; ++i) {
        if (s->scope_symbol[i] != INVALID_INDEX) continue;   // the solution's own type
        u32 type = cpl_dotnet_type(s, s->scope[i], s->scope_len[i]);
        for (u32 depth = 0; type != INVALID_INDEX && depth < 16; ++depth) {
            cpl_add_dotnet_type_members(s, type, s->dotnet_members, unqualified ? CPL_BONUS_BASE_MEMBER : 0);
            type = cpl_dotnet_base(s, type);
        }
    }
    for (u32 i = 0; unqualified && i < s->context.import_count; ++i) {
        if (!s->context.import_static[i]) continue;
        String name = cpl_import(&s->context, i);
        u32 type = cpl_dotnet_type(s, name.data, name.len);
        if (type != INVALID_INDEX) cpl_add_dotnet_type_members(s, type, COMPLETION_DOTNET_STATIC, 0);
    }
}

// The top-level namespaces of the assemblies (`Sys` completes `System`).
static void cpl_add_root_namespaces(CompletionSession* s) {
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!ns || !s->prefix_len) return;
    for (u32 i = 0; i < ns->count; ++i) {
        if (ns->parent_len[i] != 0) continue;
        String name = dotnet_namespace(ns, i);
        cpl_add_namespace_item(s, name.data, name.len);
    }
}

// Whether the document declares a local, parameter or member `name` in scope.
static b32 cpl_doc_value(const CompletionSession* s, const char* name, u32 len) {
    const CompletionContext* ctx = &s->context;
    for (u32 i = 0; i < ctx->decl_count; ++i) {
        const CompletionDecl* d = &ctx->decls[i];
        if (cpl_name_is_raw(s->source.text + d->name_start, d->name_len, name, len)) return 1;
    }
    return 0;
}

// After '.' in C# when the index does not know the expression: `Ns.` lists
// a namespace, `Type.` an assembly type's static members, and `value.`
// (whose declared type is an assembly type) its instance members.
static void cpl_dotnet_access(CompletionSession* s) {
    const CompletionChain* chain = &s->context.access_chain;
    const char* text = s->source.text;
    const DotnetNamespaces* ns = s->source.namespaces;
    char name[COMPLETION_NAME_CAP];
    u32 len = 0;
    b32 dotted = chain->count > 0 && !chain->constructed && ns &&
                 !cpl_doc_value(s, text + chain->start[0], chain->len[0]);
    for (u32 i = 0; dotted && i < chain->count; ++i) {
        dotted = !chain->flags[i] && !chain->arg_len[i] && !chain->arrow[i] &&
                 (i + 1 == chain->count || chain->sep[i] == COMPLETION_ACCESS_MEMBER) &&
                 len + chain->len[i] + 1 < sizeof(name);
        if (!dotted) break;
        if (len) name[len++] = '.';
        memcpy(name + len, text + chain->start[i], chain->len[i]);
        len += chain->len[i];
    }
    if (dotted && dotnet_namespaces_find(ns, str_make(name, len)) != INVALID_INDEX) {
        memcpy(s->qualifier, name, len);
        s->qualifier[len] = 0;
        s->qualifier_len = len;
        s->using_namespace = 1;
        s->namespace_access = 1;
        s->scope_count = 0;
        s->resolved = 1;
        return;
    }
    if (dotted && cpl_dotnet_type(s, name, len) != INVALID_INDEX) {
        s->scope_count = 0;
        cpl_add_scope(s, name, len, INVALID_INDEX);
        s->dotnet_members = COMPLETION_DOTNET_STATIC;
        s->resolved = 1;
        return;
    }
    if (s->scope_count && cpl_dotnet_type(s, s->scope[0], s->scope_len[0]) != INVALID_INDEX) {
        s->dotnet_members = COMPLETION_DOTNET_INSTANCE;
        s->resolved = 1;
    }
}

// Considers index symbol `sym` (published and live).
static void cpl_consider(CompletionSession* s, u32 sym, u32 published) {
    if (s->using_namespace) {
        cpl_consider_namespace(s, sym, published);
        return;
    }
    SearchIndex* x = s->index;
    u32 len = x->symbol_name_len[sym];
    if (len == 0 || len >= COMPLETION_NAME_CAP) return;
    if (s->prefix_len && (s->prefix_mask & ~x->symbol_mask[sym])) return;
    const char* name = x->name_chars + x->symbol_name[sym];
    s32 score = cpl_score(s, name, len);
    if (score < 0) return;
    // Only the most each could reach: rejected before any lookups.
    if (cpl_hopeless(s, score + CPL_BONUS_MEMBER + CPL_BONUS_FILE)) return;
    if (!cpl_plain_name(name, len) || !search_symbol_alive(x, sym)) return;
    u32 kind = x->symbol_kind[sym];
    u32 parent = cpl_parent(x, sym, published);
    u32 pkind = parent != INVALID_INDEX ? (u32)x->symbol_kind[parent] : (u32)SYMBOL_KIND_COUNT;
    String pname = parent != INVALID_INDEX ? cpl_symbol_name(x, parent) : str_make("", 0);
    s32 scope = parent != INVALID_INDEX ? cpl_scope_of(s, pname.data, pname.len) : -1;
    if (s->access != COMPLETION_ACCESS_NONE) {
        if (s->resolved) {
            if (scope < 0) return;
            if (s->access == COMPLETION_ACCESS_MEMBER) {
                // Members of a value: not its constructors.
                if (kind == SYMBOL_FUNCTION && cpl_name_is(name, len, pname.data, pname.len)) return;
            }
        } else if (!cpl_type_kind(pkind) && pkind != SYMBOL_NAMESPACE) {
            return;
        }
    } else if (scope < 0 && parent != INVALID_INDEX && cpl_class_kind(pkind) && !cpl_type_kind(kind)) {
        return; // a member of another class needs qualifying
    } else if (kind == SYMBOL_FUNCTION && scope >= 0 && cpl_name_is(name, len, pname.data, pname.len)) {
        return; // a constructor
    }
    s32 bonus = 0;
    if (s->access == COMPLETION_ACCESS_NONE) {
        if (scope == 0) bonus += CPL_BONUS_MEMBER;
        else if (scope > 0) bonus += CPL_BONUS_BASE_MEMBER;
        if (x->symbol_file[sym] == s->source.file) bonus += CPL_BONUS_FILE;
        if (kind == SYMBOL_MACRO) bonus += s->context.in_directive ? CPL_BONUS_LOCAL : -20;
    }
    score += bonus;
    if (cpl_hopeless(s, score)) return;
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = (u8)kind;
    c.symbol = sym;
    c.file = x->symbol_file[sym];
    c.line = x->symbol_line[sym];
    c.decl = INVALID_INDEX;
    if (parent != INVALID_INDEX) {
        c.detail = pname.data;
        c.detail_len = pname.len;
    } else {
        String file = search_file_name(x, c.file);
        c.detail = file.data;
        c.detail_len = file.len;
    }
    cpl_insert(s, &c);
}

static void cpl_add_decl_items(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = ctx->decl_count; i-- > 0;) {
        const CompletionDecl* d = &ctx->decls[i];
        const char* name = text + d->name_start;
        if (d->name_start + d->name_len == ctx->caret && d->name_start == ctx->word_start) continue; // being typed
        if (cpl_quick_reject(s, name, d->name_len)) continue;
        s32 score = cpl_score(s, name, d->name_len);
        if (score < 0) continue;
        b32 local = d->kind == COMPLETION_KIND_LOCAL || d->kind == COMPLETION_KIND_PARAMETER;
        b32 member = d->kind == SYMBOL_VARIABLE || d->kind == SYMBOL_FUNCTION || d->kind == SYMBOL_PROPERTY;
        // Declarations at file or namespace scope are globals of this file.
        b32 global = member && d->depth == 0;
        score += local ? CPL_BONUS_LOCAL : global ? CPL_BONUS_FILE : CPL_BONUS_MEMBER;
        CplCandidate c;
        c.name = name;
        c.len = d->name_len;
        c.score = score;
        c.kind = d->kind;
        c.symbol = INVALID_INDEX;
        c.file = INVALID_INDEX;
        c.line = d->line;
        c.decl = (u32)i;
        if (d->type_len) {
            c.detail = text + d->type_start;
            c.detail_len = d->type_len;
        } else {
            String k = cpl_kind_detail(d->kind);
            c.detail = k.data;
            c.detail_len = k.len;
        }
        cpl_insert(s, &c);
    }
}

// Members of the listed scopes that the index declares in their bodies.
static void cpl_add_scope_members(CompletionSession* s) {
    SearchIndex* x = s->index;
    if (!x) return;
    u32 published = atomic_load_u32(&x->symbol_count);
    for (u32 i = 0; i < s->scope_count; ++i) {
        u32 t = s->scope_symbol[i];
        if (t == INVALID_INDEX || t >= published || !search_symbol_alive(x, t)) continue;
        u32 first, count;
        if (!cpl_file_range(x, x->symbol_file[t], &first, &count)) continue;
        for (u32 m = t + 1; m < first + count; ++m) {
            if (x->symbol_parent[m] == t) cpl_consider(s, m, published);
        }
    }
}

static void cpl_add_keywords(CompletionSession* s, const char* const* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        u32 len = (u32)strlen(words[i]);
        if (cpl_quick_reject(s, words[i], len)) continue;
        s32 score = cpl_score(s, words[i], len);
        if (score < 0) continue;
        CplCandidate c;
        c.name = words[i];
        c.len = len;
        c.score = score + CPL_BONUS_KEYWORD;
        c.kind = COMPLETION_KIND_KEYWORD;
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = 0;
        String detail = cpl_kind_detail(COMPLETION_KIND_KEYWORD);
        c.detail = detail.data;
        c.detail_len = detail.len;
        cpl_insert(s, &c);
    }
}

#define CPL_WORD_WINDOW (128u * 1024u)

// Identifiers of the document near the caret.
static void cpl_add_words(CompletionSession* s) {
    const CompletionSource* src = &s->source;
    if (!s->prefix_len) return;
    u32 from = src->caret > CPL_WORD_WINDOW ? src->caret - CPL_WORD_WINDOW : 0;
    u32 to = MIN(src->length, src->caret + CPL_WORD_WINDOW);
    // Start on a line.
    while (from > 0 && src->text[from - 1] != '\n') --from;
    CplLex lx;
    cpl_lex_init(&lx, src->text, from, to, src->language);
    CplTok t;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (t.type != CT_IDENT || t.start == s->context.word_start) continue;
        const char* name = src->text + t.start;
        if (cpl_quick_reject(s, name, t.len)) continue;
        if (src->language != SOURCE_NONE && cpl_tok_keyword(&t, src->language)) continue;
        s32 score = cpl_score(s, name, t.len);
        if (score < 0 || cpl_hopeless(s, score + CPL_BONUS_WORD)) continue;
        CplCandidate c;
        c.name = name;
        c.len = t.len;
        c.score = score + CPL_BONUS_WORD;
        c.kind = COMPLETION_KIND_WORD;
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = t.line;
        c.detail = 0;
        c.detail_len = 0;
        cpl_insert(s, &c);
    }
}

// Members of class bodies the document declares, for the listed scopes.
static void cpl_add_doc_scope_members(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = 0; i < s->scope_count; ++i) {
        for (u32 k = 0; k < ctx->class_count; ++k) {
            const CompletionClass* c = &ctx->classes[k];
            if (!cpl_name_is(text + c->name_start, c->name_len, s->scope[i], s->scope_len[i])) continue;
            for (u32 m = c->first; m < c->first + c->count; ++m) {
                const CompletionDecl* d = &ctx->members[m];
                const char* name = text + d->name_start;
                if (cpl_quick_reject(s, name, d->name_len)) continue;
                if (d->kind == SYMBOL_FUNCTION && cpl_name_is(name, d->name_len, s->scope[i], s->scope_len[i])) {
                    continue; // a constructor
                }
                s32 score = cpl_score(s, name, d->name_len);
                if (score < 0) continue;
                if (s->access == COMPLETION_ACCESS_NONE) score += i == 0 ? CPL_BONUS_MEMBER : CPL_BONUS_BASE_MEMBER;
                CplCandidate cand;
                cand.name = name;
                cand.len = d->name_len;
                cand.score = score;
                cand.kind = d->kind;
                cand.symbol = cand.file = INVALID_INDEX;
                cand.line = d->line;
                cand.decl = COMPLETION_DECL_MEMBER | m;
                cand.detail = s->scope[i];
                cand.detail_len = s->scope_len[i];
                cpl_insert(s, &cand);
            }
        }
    }
}

// Members the document declares in the open body of the class being
// accessed (`this->` in an inline member function).
static void cpl_add_own_class_members(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = 0; i < ctx->decl_count; ++i) {
        const CompletionDecl* d = &ctx->decls[i];
        b32 member = d->kind == SYMBOL_VARIABLE || d->kind == SYMBOL_FUNCTION || d->kind == SYMBOL_PROPERTY;
        if (!member || d->depth == 0) continue;
        const char* name = text + d->name_start;
        if (cpl_quick_reject(s, name, d->name_len)) continue;
        s32 score = cpl_score(s, name, d->name_len);
        if (score < 0) continue;
        CplCandidate c;
        c.name = name;
        c.len = d->name_len;
        c.score = score;
        c.kind = d->kind;
        c.symbol = c.file = INVALID_INDEX;
        c.line = d->line;
        c.decl = i;
        c.detail = text + ctx->class_start;
        c.detail_len = ctx->class_len;
        cpl_insert(s, &c);
    }
}

// The reference assemblies' items of a C# list outside using directives.
static void cpl_add_dotnet_items(CompletionSession* s) {
    if (s->context.directive_name || s->context.in_directive) return;
    if (s->access != COMPLETION_ACCESS_NONE) {
        cpl_add_dotnet_members(s);
        return;
    }
    cpl_add_dotnet_types(s, INVALID_INDEX);
    cpl_add_dotnet_members(s);
    cpl_add_root_namespaces(s);
}

// Fills the items for the analysis and scopes the session has.
static void cpl_gather(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    SourceLanguage language = s->source.language;
    if (ctx->directive_name) {
        s->scan_done = 1;
        cpl_add_keywords(s, k_directives, ARRAY_COUNT(k_directives));
        return;
    }
    if (language == SOURCE_NONE) {
        s->scan_done = 1;
        cpl_add_words(s);
        return;
    }
    if (s->using_namespace) {
        // The index adds the solution's own namespaces as it is scanned.
        static const char* const k_using_keywords[] = { "static" };
        cpl_add_namespaces(s);
        if (s->using_keywords) cpl_add_keywords(s, k_using_keywords, ARRAY_COUNT(k_using_keywords));
        // `Ns.` and `using static Ns.`: its types too.
        if (s->namespace_access && s->source.namespaces) {
            u32 space = dotnet_namespaces_find(s->source.namespaces, str_make(s->qualifier, s->qualifier_len));
            if (space != INVALID_INDEX) cpl_add_dotnet_types(s, space);
        }
        return;
    }
    if (s->access != COMPLETION_ACCESS_NONE) {
        if (s->own_class) cpl_add_own_class_members(s);
        cpl_add_doc_scope_members(s);
        if (language == SOURCE_CSHARP) cpl_add_dotnet_items(s);
        if (s->resolved) cpl_add_scope_members(s);
        else cpl_add_words(s);
        return;
    }
    if (!ctx->in_directive) cpl_add_decl_items(s);
    cpl_add_doc_scope_members(s);
    cpl_add_scope_members(s);
    if (!ctx->in_directive) {
        if (language == SOURCE_CSHARP) cpl_add_keywords(s, k_csharp_keywords, ARRAY_COUNT(k_csharp_keywords));
        else cpl_add_keywords(s, k_cpp_keywords, ARRAY_COUNT(k_cpp_keywords));
    }
    if (language == SOURCE_CSHARP) cpl_add_dotnet_items(s);
    cpl_add_words(s);
}

// Empties the items and restarts the index scan.
static void cpl_reset(CompletionSession* s) {
    s->count = 0;
    s->worst = 0;
    s->sorted = 1;
    s->scan_next = 0;
    s->scan_done = s->index == 0;
    s->scan_version = s->index ? atomic_load_u32(&s->index->version) : 0;
    ++s->version;
}

// The word being typed becomes the prefix. Returns 0 when it is too long.
static b32 cpl_set_prefix(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    u32 len = ctx->caret - ctx->word_start;
    s->prefix_len = 0;
    s->prefix[0] = s->lower[0] = 0;
    s->prefix_mask = 0;
    if (len >= COMPLETION_NAME_CAP) return 0;
    memcpy(s->prefix, s->source.text + ctx->word_start, len);
    s->prefix[len] = 0;
    for (u32 i = 0; i < len; ++i) s->lower[i] = char_lower(s->prefix[i]);
    s->lower[len] = 0;
    s->prefix_len = len;
    s->prefix_mask = cpl_mask(s->prefix, len);
    return 1;
}

b32 completion_begin(CompletionSession* s, SearchIndex* index, const CompletionSource* source) {
    s->index = index && index->initialized ? index : 0;
    s->source = *source;
    s->source.caret = MIN(source->caret, source->length);
    source = &s->source;
    s->scope_count = 0;
    s->resolved = 0;
    s->own_class = 0;
    s->active = 0;
    s->using_namespace = 0;
    s->using_keywords = 0;
    s->qualifier_len = 0;
    s->qualifier[0] = 0;
    s->context.import_count = 0;
    s->context.import_used = 0;
    s->namespace_access = 0;
    s->dotnet_members = 0;
    cpl_reset(s);
    CompletionContext* ctx = &s->context;
    completion_analyze(str_make(source->text, source->length), source->caret, source->language, ctx);
    s->access = ctx->access;
    if ((!ctx->in_code && !ctx->directive_name) || !cpl_set_prefix(s)) {
        s->scan_done = 1;
        return 0;
    }
    s->active = 1;
    if (source->language == SOURCE_CSHARP && !ctx->directive_name && !ctx->in_function &&
        (ctx->access == COMPLETION_ACCESS_NONE || ctx->access == COMPLETION_ACCESS_MEMBER) &&
        cpl_using_directive(s, source->text, ctx->word_start)) {
        // `using System.`: namespaces, not the members of a type. Like a
        // member access whose type is known, '.' opens the list.
        s->using_namespace = 1;
        s->resolved = s->access == COMPLETION_ACCESS_MEMBER;
    }
    if (!ctx->directive_name && source->language != SOURCE_NONE && !s->using_namespace) {
        CplResolver r;
        memset(&r, 0, sizeof(r));
        r.s = s;
        r.x = s->index;
        r.src = &s->source;
        r.ctx = ctx;
        r.pool = (CplTok*)ctx->resolve_tokens;
        const char* text = source->text;
        // C#: what the document imports decides which assembly types its names are.
        if (source->language == SOURCE_CSHARP) cpl_read_imports(ctx, source);
        if (s->access != COMPLETION_ACCESS_NONE) {
            // The members of the type before '.', '->' or '::' (and of its bases).
            CplType type;
            memset(&type, 0, sizeof(type));
            if (cpl_resolve_chain(&r, str_make(text, source->length), &ctx->access_chain, 1, &type, 0)) {
                r.steps = 0;
                // An assembly type by its full name, imported or not.
                char full[COMPLETION_NAME_CAP];
                u32 full_len = type.dotnet_ref ? cpl_dotnet_scope_name(&r, &type, full, sizeof(full)) : 0;
                if (full_len) cpl_add_scope(s, full, full_len, INVALID_INDEX);
                else cpl_add_type_scopes(&r, type.name, type.len);
                s->own_class = ctx->class_len && s->scope_count &&
                               cpl_name_is(s->scope[0], s->scope_len[0], text + ctx->class_start, ctx->class_len);
                if (s->own_class) {
                    for (u32 b = 0; b < ctx->base_count; ++b) {
                        r.steps = 0;
                        cpl_add_type_scopes(&r, text + ctx->base_start[b], ctx->base_len[b]);
                    }
                }
                s->resolved = s->scope_count > 0 &&
                              (s->scope_symbol[0] != INVALID_INDEX || s->own_class ||
                               cpl_doc_class(ctx, text, s->scope[0], s->scope_len[0]));
            }
            if (source->language == SOURCE_CSHARP && s->access == COMPLETION_ACCESS_MEMBER) {
                // The reference assemblies: a solution type's assembly bases,
                // or what the index does not know at all.
                if (s->resolved) s->dotnet_members = COMPLETION_DOTNET_INSTANCE;
                else cpl_dotnet_access(s);
            }
        } else if (ctx->class_len) {
            // In a member function: its class's members (and its bases') first.
            cpl_add_type_scopes(&r, text + ctx->class_start, ctx->class_len);
            for (u32 b = 0; b < ctx->base_count; ++b) {
                r.steps = 0;
                cpl_add_type_scopes(&r, text + ctx->base_start[b], ctx->base_len[b]);
            }
        }
        if (source->language == SOURCE_CSHARP && s->access == COMPLETION_ACCESS_NONE) {
            s->dotnet_members = COMPLETION_DOTNET_STATIC | COMPLETION_DOTNET_INSTANCE;
        }
    }
    cpl_gather(s);
    cpl_sort(s);
    return 1;
}

b32 completion_refine(CompletionSession* s, SearchIndex* index, const CompletionSource* source) {
    CompletionContext* ctx = &s->context;
    SearchIndex* x = index && index->initialized ? index : 0;
    b32 same = s->active && x == s->index && !ctx->directive_name && source->caret >= ctx->word_start &&
               source->caret <= source->length && source->caret - ctx->word_start < COMPLETION_NAME_CAP;
    for (u32 i = ctx->word_start; same && i < source->caret; ++i) same = cpl_ident_char(source->text[i]);
    if (same && source->caret > ctx->word_start && cpl_digit(source->text[ctx->word_start])) same = 0;
    if (!same) return completion_begin(s, index, source);
    // The text before the word is what was analyzed: only the word changed.
    s->source = *source;
    ctx->caret = source->caret;
    cpl_reset(s);
    cpl_set_prefix(s);
    cpl_gather(s);
    cpl_sort(s);
    return 1;
}

b32 completion_step(CompletionSession* s, u32 budget) {
    SearchIndex* x = s->index;
    if (s->scan_done || !x || !s->active) return 1;
    u32 version = atomic_load_u32(&x->version);
    if (version != s->scan_version) {
        // Symbols were retired or the solution changed: scan again. Items
        // keep their copies, but their symbol numbers may be stale.
        s->scan_version = version;
        s->scan_next = 0;
        for (u32 i = 0; i < s->count; ++i) s->items[i].symbol = INVALID_INDEX;
    }
    b32 complete = atomic_load_u32(&x->state) == SEARCH_STATE_READY;
    u32 published = atomic_load_u32(&x->symbol_count);
    if (s->scan_next > published) s->scan_next = 0;
    u32 end = published - s->scan_next > budget ? s->scan_next + budget : published;
    for (u32 sym = s->scan_next; sym < end; ++sym) cpl_consider(s, sym, published);
    s->scan_next = end;
    if (end >= published && complete && atomic_load_u32(&x->version) == s->scan_version) s->scan_done = 1;
    cpl_sort(s);
    return s->scan_done;
}

// ---------------------------------------------------------------------------
// Declarations

// Copies tokens [from, to) of `text` with single spaces where there was
// space or a comment between them.
static u32 cpl_copy_tokens(String text, u32 from, u32 to, SourceLanguage lang, char* out, u32 capacity) {
    if (!capacity) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, from, MIN(to, text.len), lang);
    lx.line_start = 0;
    CplTok t;
    u32 n = 0;
    u32 prev_end = INVALID_INDEX;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        b32 space = prev_end != INVALID_INDEX && t.start > prev_end;
        u32 need = t.len + (space ? 1 : 0);
        if (n + need >= capacity) {
            u32 room = capacity - 1 - n;
            if (space && room) {
                out[n++] = ' ';
                --room;
            }
            u32 part = MIN(room, t.len);
            memcpy(out + n, text.data + t.start, part);
            n += part;
            break;
        }
        if (space) out[n++] = ' ';
        memcpy(out + n, text.data + t.start, t.len);
        n += t.len;
        prev_end = t.start + t.len;
    }
    out[n] = 0;
    return n;
}

// The end of the declaration that names `pos`: ';', '{' or (enumerators)
// ',' or '}' at depth 0; for functions, after the parameter list.
static u32 cpl_declaration_end(String text, u32 pos, SourceLanguage lang, b32 function_only) {
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos, MIN(text.len, pos + 2048), lang);
    lx.line_start = 0;
    CplTok t;
    u32 depth = 0;
    u32 end = pos;
    b32 params_done = 0;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (depth == 0 && (cpl_punct(&t, ';') || cpl_punct(&t, '{') || cpl_punct(&t, '}') ||
                           (cpl_punct(&t, ',') && !params_done) || (cpl_punct(&t, '=') && params_done) ||
                           (cpl_punct(&t, ':') && params_done))) {
            break;
        }
        if (cpl_punct(&t, '(') || cpl_punct(&t, '[')) ++depth;
        else if ((cpl_punct(&t, ')') || cpl_punct(&t, ']')) && depth) {
            --depth;
            if (depth == 0 && cpl_punct(&t, ')')) params_done = 1;
        }
        end = t.start + t.len;
        if (function_only && params_done && depth == 0) {
            // Keep qualifiers like const and noexcept after the parameters.
            CplLex peek = lx;
            CplTok q;
            cpl_next(&peek, &q);
            if (!(q.type == CT_IDENT && (cpl_word(text.data, q.start, q.len, "const") ||
                                        cpl_word(text.data, q.start, q.len, "noexcept") ||
                                        cpl_word(text.data, q.start, q.len, "override") ||
                                        cpl_word(text.data, q.start, q.len, "final")))) {
                break;
            }
        }
    }
    return end;
}

static u32 cpl_text_declaration(String text, u32 pos, SourceLanguage language, b32 function_only, char* out,
                                u32 capacity, u32* name_offset);

static u32 cpl_symbol_declaration(SearchIndex* x, const CompletionSource* source, u32 symbol, b32 function_only,
                                  char* out, u32 capacity, u32* name_offset) {
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, source, symbol, &text, &pos)) return 0;
    u32 start;
    u32 end;
    if (x->symbol_kind[symbol] == SYMBOL_MACRO) {
        // #define NAME(params) body: up to the line's end.
        start = pos;
        while (start > 0 && text.data[start - 1] != '\n') --start;
        const char* nl = (const char*)memchr(text.data + pos, '\n', text.len - pos);
        end = nl ? (u32)(nl - text.data) : text.len;
        u32 n = MIN(end - start, capacity - 1);
        u32 k = 0;
        b32 space = 0;
        for (u32 i = 0; i < n; ++i) {
            char c = text.data[start + i];
            if (char_is_space(c)) {
                space = k > 0;
                continue;
            }
            if (space && k + 1 < capacity - 1) out[k++] = ' ';
            space = 0;
            if (start + i == pos && name_offset) *name_offset = k;
            out[k++] = c;
        }
        out[k] = 0;
        return k;
    }
    return cpl_text_declaration(text, pos, source->language, function_only, out, capacity, name_offset);
}

// The declaration whose name is at `pos` in `text`, from its statement's
// start, whitespace collapsed.
static u32 cpl_text_declaration(String text, u32 pos, SourceLanguage language, b32 function_only, char* out,
                                u32 capacity, u32* name_offset) {
    u32 start = cpl_statement_start(text, pos);
    // Skip comments and access labels before the declaration.
    CplLex lx;
    cpl_lex_init(&lx, text.data, start, pos + 1, language);
    CplTok t;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        start = t.start;
        if (t.type == CT_IDENT && (cpl_word(text.data, t.start, t.len, "public") ||
                                   cpl_word(text.data, t.start, t.len, "private") ||
                                   cpl_word(text.data, t.start, t.len, "protected"))) {
            CplLex peek = lx;
            CplTok colon;
            cpl_next(&peek, &colon);
            if (cpl_punct(&colon, ':')) {
                lx = peek;
                start = pos;
                continue;
            }
        }
        break;
    }
    u32 end = cpl_declaration_end(text, pos, language, function_only);
    u32 n = cpl_copy_tokens(text, start, end, language, out, capacity);
    if (name_offset) {
        char before[COMPLETION_SIGNATURE_CAP];
        *name_offset = cpl_copy_tokens(text, start, pos, language, before, sizeof(before));
        if (*name_offset && *name_offset < n && out[*name_offset] == ' ') ++*name_offset;
    }
    return n;
}

u32 completion_declaration(CompletionSession* s, const CompletionItem* item, const CompletionSource* source,
                           char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    u32 at = item->decl & ~COMPLETION_DECL_MEMBER;
    b32 member = item->decl != INVALID_INDEX && (item->decl & COMPLETION_DECL_MEMBER);
    if (item->decl != INVALID_INDEX && source->text && at < (member ? s->context.member_count : s->context.decl_count)) {
        const CompletionDecl* d = member ? &s->context.members[at] : &s->context.decls[at];
        if (d->name_start + d->name_len > source->length || !cpl_name_is(source->text + d->name_start, d->name_len,
                                                                         item->name, item->name_len)) {
            return 0;
        }
        String text = str_make(source->text, source->length);
        b32 function = d->kind == SYMBOL_FUNCTION;
        u32 end = function ? cpl_declaration_end(text, d->name_start, source->language, 1) : d->name_start + d->name_len;
        return cpl_copy_tokens(text, d->decl_start, end, source->language, out, capacity);
    }
    if (item->kind == COMPLETION_KIND_KEYWORD || item->kind == COMPLETION_KIND_WORD) return 0;
    SearchIndex* x = s->index;
    u32 sym = item->symbol;
    if (!x || sym == INVALID_INDEX || !search_symbol_alive(x, sym) ||
        !cpl_symbol_is(x, sym, item->name, item->name_len)) {
        return 0;
    }
    return cpl_symbol_declaration(x, source, sym, x->symbol_kind[sym] == SYMBOL_FUNCTION, out, capacity, 0);
}

// ---------------------------------------------------------------------------
// Parameter info

// Finds parameter `argument` in a signature: the range inside the first
// parenthesis after the name.
static void cpl_signature_param(CompletionSignature* sig, u32 name_offset) {
    sig->param_start = sig->param_end = 0;
    const char* t = sig->text;
    u32 n = sig->length;
    u32 p = name_offset;
    while (p < n && t[p] != '(') ++p;
    if (p >= n) return;
    u32 depth = 0;
    u32 index = 0;
    u32 start = p + 1;
    char quote = 0;   // a default value's string or character
    for (u32 i = p; i < n; ++i) {
        char c = t[i];
        if (quote) {
            if (c == '\\') ++i;
            else if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '(' || c == '<' || c == '[' || c == '{') {
            ++depth;
            continue;
        }
        if (c == ')' || c == '>' || c == ']' || c == '}') {
            if (--depth == 0) {
                // Arguments past the last parameter go to `...` and to C#'s `params T[] items`.
                u32 first = start;
                while (first < i && t[first] == ' ') ++first;
                b32 rest = (i > start && i - start >= 3 && memcmp(t + i - 3, "...", 3) == 0) ||
                           (i - first > 7 && memcmp(t + first, "params ", 7) == 0);
                if (index == sig->argument || (index < sig->argument && rest)) {
                    while (start < i && t[start] == ' ') ++start;
                    sig->param_start = start;
                    sig->param_end = i;
                }
                return;
            }
            continue;
        }
        if (c == ',' && depth == 1) {
            if (index == sig->argument) {
                while (start < i && t[start] == ' ') ++start;
                sig->param_start = start;
                sig->param_end = i;
                return;
            }
            ++index;
            start = i + 1;
        }
    }
}

// Drops access modifiers before the declaration (`public void Start(int)`
// shows as `void Start(int)`, as Visual Studio does).
static void cpl_signature_trim(CompletionSignature* sig, u32* name_offset) {
    static const char* const k_access[] = { "public ", "private ", "protected ", "internal " };
    for (b32 again = 1; again;) {
        again = 0;
        for (u32 i = 0; i < ARRAY_COUNT(k_access); ++i) {
            u32 n = (u32)strlen(k_access[i]);
            if (sig->length > n && *name_offset >= n && memcmp(sig->text, k_access[i], n) == 0) {
                memmove(sig->text, sig->text + n, sig->length - n);
                sig->length -= n;
                sig->text[sig->length] = 0;
                *name_offset -= n;
                again = 1;
            }
        }
    }
}

// Where a declaration line names what it declares: the identifier before
// its first '(' (past a generic parameter list: `Create<T>(`). Returns its
// offset, INVALID_INDEX when there is none.
static u32 cpl_metadata_name(const char* t, u32 n, u32* name_len) {
    *name_len = 0;
    u32 open = 0;
    while (open < n && t[open] != '(') ++open;
    if (open >= n) return INVALID_INDEX;
    u32 p = open;
    while (p > 0 && t[p - 1] == ' ') --p;
    if (p > 0 && t[p - 1] == '>') {
        u32 depth = 0;
        while (p > 0) {
            char c = t[--p];
            if (c == '>') ++depth;
            else if (c == '<' && --depth == 0) break;
        }
        if (depth) return INVALID_INDEX;
        while (p > 0 && t[p - 1] == ' ') --p;
    }
    u32 end = p;
    while (p > 0 && cpl_ident_char(t[p - 1])) --p;
    if (p == end) return INVALID_INDEX;
    *name_len = end - p;
    return p;
}

static void cpl_signature_text(SearchIndex* x, const CompletionSource* source, CompletionSignature* sig) {
    sig->length = 0;
    sig->param_start = sig->param_end = 0;
    if (!sig->overloads) return;
    u32 sym = sig->symbols[sig->overload % sig->overloads];
    u32 name_offset = 0;
    if (sig->metadata) {
        // A line of the caller's, read from an assembly.
        if (!sig->metadata_lines || sym >= COMPLETION_MAX_OVERLOADS) return;
        const char* line = sig->metadata_lines + (u64)sym * COMPLETION_SIGNATURE_CAP;
        u32 n = 0;
        while (n < COMPLETION_SIGNATURE_CAP - 1 && line[n]) ++n;
        memcpy(sig->text, line, n);
        sig->length = n;
        u32 name_len = 0;
        name_offset = cpl_metadata_name(line, n, &name_len);
        if (name_offset == INVALID_INDEX) name_offset = 0;
    } else if (sig->document) {
        // Offsets into the document the request came with.
        if (!source->text || sym >= source->length) return;
        sig->length = cpl_text_declaration(str_make(source->text, source->length), sym, source->language, 1,
                                           sig->text, sizeof(sig->text), &name_offset);
    } else {
        // Symbols found before the index changed may name something else now.
        if (!x || atomic_load_u32(&x->version) != sig->index_version || !search_symbol_alive(x, sym)) return;
        sig->length = cpl_symbol_declaration(x, source, sym, 1, sig->text, sizeof(sig->text), &name_offset);
        if (x->symbol_kind[sym] == SYMBOL_MACRO) {
            // `#define NAME value` takes no arguments: nothing to show.
            u32 after = name_offset + x->symbol_name_len[sym];
            if (after >= sig->length || sig->text[after] != '(') sig->length = 0;
        }
    }
    if (sig->length > sizeof(sig->text) - 1) sig->length = sizeof(sig->text) - 1;
    sig->text[sig->length] = 0;
    cpl_signature_trim(sig, &name_offset);
    cpl_signature_param(sig, name_offset);
}

// Whether the tokens of a parenthesized list read like parameters: empty,
// a built-in type alone, or every comma-separated part a type and a name
// (`Foo x(a, b);` constructs a variable).
static b32 cpl_parameter_list(const CplTok* t, u32 count) {
    if (count == 0) return 1;
    u32 part = 0;
    u32 depth = 0;
    for (u32 i = 0; i < count; ++i) {
        if (cpl_punct(&t[i], '(') || cpl_punct(&t[i], '<') || cpl_punct(&t[i], '[') || cpl_punct(&t[i], '{')) ++depth;
        else if ((cpl_punct(&t[i], ')') || cpl_punct(&t[i], '>') || cpl_punct(&t[i], ']') || cpl_punct(&t[i], '}')) &&
                 depth) {
            --depth;
        }
        if (depth == 0 && cpl_punct(&t[i], ',')) {
            if (part < 2) return 0;
            part = 0;
            continue;
        }
        if (t[i].type == CT_NUMBER || t[i].type == CT_STRING) {
            if (depth == 0 && part == 0) return 0; // a value, not a type
        }
        ++part;
    }
    // `(int x)`, `(...)`; one token only when it is a built-in type: `(void)`,
    // `(int)` (`Foo x(y);` constructs a variable).
    return part >= 2 || (count == 1 && cpl_tok_in(&t[0], &k_builtin_types_set));
}

static void cpl_add_overload(CompletionSignature* sig, u32 sym);

#define CPL_DOC_PARAM_TOKENS 128

// Every declaration of function `name` the document itself makes: the name
// after a type (or on its own line after one), then a parameter list, then
// a body, ';' or what may come between (const, noexcept, -> type, = 0, a
// constructor's ':'). Calls and `Type::name` definitions are not.
static void cpl_document_overloads(const CompletionSource* src, const char* name, u32 len, CompletionSignature* sig) {
    if (!src->text || !len) return;
    CplLex lx;
    cpl_lex_init(&lx, src->text, 0, src->length, src->language);
    CplTok prev;
    memset(&prev, 0, sizeof(prev));
    CplTok t = {};
    u64 hash = cpl_word_hash(name, len);
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        b32 candidate = t.type == CT_IDENT && t.hash == hash && t.len == len && memcmp(src->text + t.start, name, len) == 0;
        CplTok before = prev;
        prev = t;
        if (!candidate || sig->overloads >= COMPLETION_MAX_OVERLOADS) continue;
        // After a return type: a type's name, a built-in type, or the end of one.
        b32 typed = cpl_punct(&before, '*') || cpl_punct(&before, '&') || cpl_punct(&before, '>') ||
                    (before.type == CT_IDENT &&
                     (!cpl_tok_keyword(&before, src->language) || cpl_tok_in(&before, &k_builtin_types_set) ||
                      cpl_tok_is(&lx, &before, "auto")));
        if (!typed) continue;
        CplLex peek = lx;
        CplTok open = {};
        cpl_next(&peek, &open);
        if (!cpl_punct(&open, '(')) continue;
        CplTok params[CPL_DOC_PARAM_TOKENS];
        u32 count = 0;
        u32 depth = 1;
        CplTok q = {};
        for (;;) {
            cpl_next(&peek, &q);
            if (q.type == CT_EOF || cpl_punct(&q, ';') || cpl_punct(&q, '{') || cpl_punct(&q, '}')) break;
            if (cpl_punct(&q, '(')) ++depth;
            else if (cpl_punct(&q, ')') && --depth == 0) break;
            // Longer lists are not read: each candidate costs at most this many tokens.
            if (count == CPL_DOC_PARAM_TOKENS) break;
            params[count++] = q;
        }
        if (!cpl_punct(&q, ')') || depth) continue; // the cap reached inside a nested pair
        CplTok after = {};
        cpl_next(&peek, &after);
        b32 body = cpl_punct(&after, '{') || cpl_punct(&after, ':') || cpl_punct(&after, CPL_ARROW) ||
                   cpl_punct(&after, '=') || after.type == CT_IDENT;
        if (!(body || (cpl_punct(&after, ';') && cpl_parameter_list(params, count)))) continue;
        cpl_add_overload(sig, t.start);
    }
}

static void cpl_add_overload(CompletionSignature* sig, u32 sym) {
    for (u32 i = 0; i < sig->overloads; ++i) {
        if (sig->symbols[i] == sym) return;
    }
    if (sig->overloads < COMPLETION_MAX_OVERLOADS) sig->symbols[sig->overloads++] = sym;
}

// Every function named `name` declared in the body of type symbol `t`
// (and its bases).
static void cpl_member_overloads(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len,
                                 CompletionSignature* sig, u32 depth) {
    if (depth > 4 || ++r->steps > CPL_MAX_STEPS) return;
    SearchIndex* x = r->x;
    u32 t = cpl_find_type(r, type, type_len, 0);
    if (t == INVALID_INDEX) return;
    u32 first, count;
    if (cpl_file_range(x, x->symbol_file[t], &first, &count)) {
        for (u32 s = t + 1; s < first + count; ++s) {
            if (x->symbol_parent[s] == t && x->symbol_kind[s] == SYMBOL_FUNCTION && cpl_symbol_is(x, s, name, len)) {
                cpl_add_overload(sig, s);
            }
        }
    }
    if (sig->overloads) return;
    CplType bases[COMPLETION_MAX_BASES];
    u32 n = cpl_bases(r, t, bases, COMPLETION_MAX_BASES);
    for (u32 i = 0; i < n && !sig->overloads; ++i) {
        cpl_member_overloads(r, bases[i].name, bases[i].len, name, len, sig, depth + 1);
    }
}

static void cpl_index_signature(SearchIndex* x, const CompletionSource* source, CompletionContext* ctx,
                                CompletionSignature* out);
static void cpl_signature_first_fit(SearchIndex* x, const CompletionSource* source, CompletionSignature* out);
static void cpl_dotnet_signature(SearchIndex* x, const CompletionSource* source, CompletionContext* ctx,
                                 CompletionSignature* out);

b32 completion_signature(SearchIndex* index, const CompletionSource* source, CompletionContext* ctx,
                         CompletionSignature* out) {
    memset(out, 0, sizeof(*out));
    SearchIndex* x = index && index->initialized ? index : 0;
    if (source->language == SOURCE_NONE || !source->text) return 0;
    completion_analyze(str_make(source->text, source->length), source->caret, source->language, ctx);
    if (!ctx->in_code || !ctx->call_name_len || !ctx->call_chain.count) return 0;
    const char* name = source->text + ctx->call_name_start;
    u32 len = ctx->call_name_len;
    out->call_paren = ctx->call_paren;
    out->argument = ctx->call_argument;
    if (x) {
        cpl_index_signature(x, source, ctx, out);
    } else if (ctx->call_chain.count == 1 && !ctx->call_constructs) {
        // No index (a file outside any solution): the document's own.
        cpl_document_overloads(source, name, len, out);
        out->document = out->overloads > 0;
    }
    if (!out->overloads) {
        // Not declared in the solution: a method of a reference assembly's
        // type, which the worker reads from the assembly.
        cpl_dotnet_signature(x, source, ctx, out);
        return 0;
    }
    cpl_signature_first_fit(x, source, out);
    return out->length > 0;
}

// Shows the first overload with enough parameters for the arguments so far.
static void cpl_signature_first_fit(SearchIndex* x, const CompletionSource* source, CompletionSignature* out) {
    out->overload = 0;
    for (u32 i = 0; i < out->overloads; ++i) {
        out->overload = i;
        cpl_signature_text(x, source, out);
        if (out->param_end > out->param_start) break;
    }
    if (!out->length) {
        out->overload = 0;
        cpl_signature_text(x, source, out);
    }
}

// C#: the assembly type that declares the method the call around the caret
// calls (the receiver's type or the base that declares it), or the type
// `new T(` constructs, into out->dotnet_type and dotnet_name.
static void cpl_dotnet_signature(SearchIndex* x, const CompletionSource* source, CompletionContext* ctx,
                                 CompletionSignature* out) {
    CplResolver r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.src = source;
    r.ctx = ctx;
    r.pool = (CplTok*)ctx->resolve_tokens;
    const DotnetTypes* t = cpl_types(&r);
    if (!t) return;
    cpl_read_imports(ctx, source);   // which assembly types the document's names are
    const char* name = source->text + ctx->call_name_start;
    u32 len = ctx->call_name_len;
    const CompletionChain* chain = &ctx->call_chain;
    u32 owner = INVALID_INDEX;
    if (ctx->call_constructs) {
        // new Type(...): its constructors, found by the type's name.
        owner = cpl_dotnet_type_in(source, ctx, name, len);
        if (owner != INVALID_INDEX) {
            String type_name = dotnet_name(t, t->type_name[owner]);
            name = type_name.data;
            len = type_name.len;
        }
    } else if (chain->count > 1) {
        // obj.Method( / Type.Method(: the receiver's type or a base of it.
        CompletionChain head = *chain;
        --head.count;
        CplType receiver;
        memset(&receiver, 0, sizeof(receiver));
        String text = str_make(source->text, source->length);
        u32 type = INVALID_INDEX;
        if (cpl_resolve_chain(&r, text, &head, 1, &receiver, 0)) {
            // A type known only by name is the solution's when it declares one.
            b32 own = !receiver.dotnet_ref &&
                      (cpl_doc_class(ctx, source->text, receiver.name, receiver.len) ||
                       (x && cpl_find_type(&r, receiver.name, receiver.len, 0) != INVALID_INDEX));
            if (!own) type = cpl_dotnet_of(&r, &receiver);
        }
        String wanted = str_make(name, len);
        for (u32 depth = 0; type != INVALID_INDEX && type < t->type_count && depth < 16 && owner == INVALID_INDEX;
             ++depth) {
            u32 first = t->type_first[type];
            u32 end = first + t->type_member_count[type];
            for (u32 m = first; m < end && m < t->member_count; ++m) {
                if (t->member_kind[m] == SYMBOL_FUNCTION && t->member_name[m] < t->name_count &&
                    dotnet_name(t, t->member_name[m]) == wanted) {
                    owner = type;
                    break;
                }
            }
            if (owner == INVALID_INDEX) type = cpl_dotnet_base_in(source, type);
        }
    }
    if (owner == INVALID_INDEX || owner >= t->type_count || !len || len >= sizeof(out->dotnet_name)) return;
    out->dotnet_type = owner + 1;
    memcpy(out->dotnet_name, name, len);
    out->dotnet_name[len] = 0;
    out->dotnet_name_len = len;
}

// Whether `t` (n bytes) starts with the word `w` and a space.
static b32 cpl_starts_word(const char* t, u32 n, const char* w) {
    u32 k = (u32)strlen(w);
    return n > k && memcmp(t, w, k) == 0 && t[k] == ' ';
}

b32 completion_signature_metadata(CompletionSignature* sig, String type_source, char* lines) {
    if (!sig->dotnet_type || !sig->dotnet_name_len || !lines) return 0;
    sig->overloads = 0;
    sig->metadata = 0;
    sig->document = 0;
    sig->length = 0;
    const char* src = type_source.data;
    u32 size = type_source.len;
    // The type's members are one level inside it: inside its namespace's
    // braces when it has one.
    b32 in_namespace = str_starts_with(type_source, STR("namespace ")) ||
                       str_find(type_source, STR("\nnamespace "), 0) != INVALID_INDEX;
    u32 member_indent = in_namespace ? 8u : 4u;
    for (u32 at = 0; at < size && sig->overloads < COMPLETION_MAX_OVERLOADS;) {
        u32 end = at;
        while (end < size && src[end] != '\n') ++end;
        u32 next = end + 1;
        if (end > at && src[end - 1] == '\r') --end;
        u32 indent = 0;
        while (at + indent < end && src[at + indent] == ' ') ++indent;
        const char* t = src + at + indent;
        u32 n = end - at - indent;
        at = next;
        if (indent != member_indent || !n || t[n - 1] != ';') continue;
        // Delegates and operators have parentheses too, but are not calls of it.
        if (str_find(str_make(t, n), STR(" delegate "), 0) != INVALID_INDEX ||
            str_find(str_make(t, n), STR(" operator "), 0) != INVALID_INDEX) {
            continue;
        }
        u32 name_len = 0;
        u32 name_at = cpl_metadata_name(t, n, &name_len);
        if (name_at == INVALID_INDEX || name_len != sig->dotnet_name_len ||
            memcmp(t + name_at, sig->dotnet_name, name_len) != 0) {
            continue;
        }
        // Shown as Visual Studio does: no modifiers before it, no
        // constraints or ';' after the parameters.
        static const char* const k_modifiers[] = { "public", "protected", "internal", "private", "static", "virtual",
                                                   "abstract", "override", "sealed", "new", "extern", "unsafe",
                                                   "readonly" };
        u32 skip = 0;
        for (b32 again = 1; again;) {
            again = 0;
            for (u32 i = 0; i < ARRAY_COUNT(k_modifiers); ++i) {
                u32 k = (u32)strlen(k_modifiers[i]);
                if (skip + k < name_at && cpl_starts_word(t + skip, n - skip, k_modifiers[i])) {
                    skip += k + 1;
                    again = 1;
                }
            }
        }
        u32 close = INVALID_INDEX;
        u32 depth = 0;
        char quote = 0;
        for (u32 i = name_at + name_len; i < n; ++i) {
            char c = t[i];
            if (quote) {
                if (c == '\\') ++i;
                else if (c == quote) quote = 0;
                continue;
            }
            if (c == '"' || c == '\'') quote = c;
            else if (c == '(') ++depth;
            else if (c == ')' && depth && --depth == 0) {
                close = i + 1;
                break;
            }
        }
        if (close == INVALID_INDEX) close = n - 1;   // damaged: as far as it reads
        u32 len = MIN(close - skip, (u32)COMPLETION_SIGNATURE_CAP - 1);
        char* line = lines + (u64)sig->overloads * COMPLETION_SIGNATURE_CAP;
        memcpy(line, t + skip, len);
        line[len] = 0;
        sig->symbols[sig->overloads] = sig->overloads;
        ++sig->overloads;
    }
    return completion_signature_lines(sig, lines, sig->overloads);
}

b32 completion_signature_lines(CompletionSignature* sig, const char* lines, u32 count) {
    if (!lines || !count || count > COMPLETION_MAX_OVERLOADS) return 0;
    sig->overloads = count;
    for (u32 i = 0; i < count; ++i) sig->symbols[i] = i;
    sig->metadata = 1;
    sig->document = 0;
    sig->metadata_lines = lines;
    cpl_signature_first_fit(0, 0, sig);
    return sig->length > 0;
}

#define CPL_MACRO_ALIAS_HOPS 4   // `#define A B`, `#define B C`, ... followed at most this far

// Skips spaces, tabs and line continuations on a #define line.
static u32 cpl_skip_define_space(String text, u32 p) {
    while (p < text.len) {
        char c = text.data[p];
        if (c == ' ' || c == '\t') {
            ++p;
        } else if (c == '\\' && p + 1 < text.len && (text.data[p + 1] == '\n' || text.data[p + 1] == '\r')) {
            p += (p + 2 < text.len && text.data[p + 1] == '\r' && text.data[p + 2] == '\n') ? 3 : 2;
        } else {
            break;
        }
    }
    return p;
}

// What an object-like macro stands for when its whole body is one
// identifier: `#define CreateFile  CreateFileW` (the Windows API's A and W
// names) stands for CreateFileW. Writes that identifier to `out` and
// returns its length; 0 when the macro takes parameters, its body is
// anything else, or its #define is not where the index says.
static u32 cpl_macro_alias(SearchIndex* x, const CompletionSource* source, u32 macro, char* out, u32 capacity) {
    String text = str_make("", 0);
    u32 pos = 0;
    if (!cpl_symbol_text(x, source, macro, &text, &pos) || pos >= text.len) return 0;
    // The name follows `#define` on its line.
    u32 p = pos;
    while (p > 0 && text.data[p - 1] != '\n') --p;
    while (p < pos && char_is_space(text.data[p])) ++p;
    if (p >= pos || text.data[p] != '#') return 0;
    p = cpl_skip_define_space(text, p + 1);
    if (pos - p < 7 || memcmp(text.data + p, "define", 6) != 0 ||
        cpl_skip_define_space(text, p + 6) != pos || p + 6 == pos) {
        return 0;
    }
    p = pos + x->symbol_name_len[macro];
    if (p > text.len || (p < text.len && text.data[p] == '(')) return 0;   // NAME(params)
    p = cpl_skip_define_space(text, p);
    u32 start = p;
    while (p < text.len && cpl_ident_char(text.data[p])) ++p;
    u32 len = p - start;
    if (!len || len >= capacity || (text.data[start] >= '0' && text.data[start] <= '9')) return 0;
    // Nothing but a comment may follow on the line.
    p = cpl_skip_define_space(text, p);
    if (p < text.len && text.data[p] != '\n' && text.data[p] != '\r' &&
        !(text.data[p] == '/' && p + 1 < text.len && (text.data[p + 1] == '/' || text.data[p + 1] == '*'))) {
        return 0;
    }
    memcpy(out, text.data + start, len);
    out[len] = 0;
    return len;
}

// The overloads of the function called around the caret, from the index.
static void cpl_index_signature(SearchIndex* x, const CompletionSource* source, CompletionContext* ctx,
                                CompletionSignature* out) {
    CplResolver r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.src = source;
    r.ctx = ctx;
    r.pool = (CplTok*)ctx->resolve_tokens;
    const char* name = source->text + ctx->call_name_start;
    u32 len = ctx->call_name_len;
    const CompletionChain* chain = &ctx->call_chain;
    String text = str_make(source->text, source->length);
    out->index_version = atomic_load_u32(&x->version);
    if (ctx->call_constructs) {
        // new Type(...), Type name(...): its constructors.
        u32 t = cpl_find_type(&r, name, len, 0);
        if (t != INVALID_INDEX && cpl_class_kind(x->symbol_kind[t])) {
            String tn = cpl_symbol_name(x, t);
            r.steps = 0;
            cpl_member_overloads(&r, tn.data, tn.len, tn.data, tn.len, out, 0);
        }
    } else if (chain->count > 1) {
        // obj.method( / Type::method(
        CompletionChain head = *chain;
        --head.count;
        CplType type;
        memset(&type, 0, sizeof(type));
        if (cpl_resolve_chain(&r, text, &head, 1, &type, 0)) {
            r.steps = 0;
            cpl_member_overloads(&r, type.name, type.len, name, len, out, 0);
        }
    } else {
        if (ctx->class_len) cpl_member_overloads(&r, source->text + ctx->class_start, ctx->class_len, name, len, out, 0);
        if (!out->overloads) {
            // The document's own declarations: newer than the index, and
            // they name what this file means by the name.
            cpl_document_overloads(source, name, len, out);
            out->document = out->overloads > 0;
        }
        if (!out->overloads) {
            // Type(...) and new Type(...): its constructors.
            r.steps = 0;
            u32 t = cpl_find_type(&r, name, len, 0);
            if (t != INVALID_INDEX && cpl_class_kind(x->symbol_kind[t])) {
                String tn = cpl_symbol_name(x, t);
                cpl_member_overloads(&r, tn.data, tn.len, tn.data, tn.len, out, 0);
            }
        }
        if (!out->overloads) {
            u32 s = search_declared_name(x, name, len);
            // A macro that stands for a function (`CreateFile` for
            // CreateFileW, as the Windows headers name the A and W
            // versions): that function's parameters, as Visual Studio shows.
            char alias[COMPLETION_NAME_CAP];
            for (u32 hop = 0; hop < CPL_MACRO_ALIAS_HOPS && s != INVALID_INDEX && x->symbol_kind[s] == SYMBOL_MACRO;
                 ++hop) {
                u32 n = cpl_macro_alias(x, source, s, alias, sizeof(alias));
                u32 t = n ? search_declared_name(x, alias, n) : INVALID_INDEX;
                if (t == INVALID_INDEX || t == s) break;
                s = t;
                name = alias;
                len = n;
            }
            if (s != INVALID_INDEX && (x->symbol_kind[s] == SYMBOL_FUNCTION || x->symbol_kind[s] == SYMBOL_MACRO)) {
                cpl_add_overload(out, s);
                // Overloads declared next to it.
                u32 first, count;
                if (x->symbol_kind[s] == SYMBOL_FUNCTION && cpl_file_range(x, x->symbol_file[s], &first, &count)) {
                    for (u32 k = first; k < first + count; ++k) {
                        if (x->symbol_kind[k] == SYMBOL_FUNCTION && x->symbol_parent[k] == x->symbol_parent[s] &&
                            cpl_symbol_is(x, k, name, len)) {
                            cpl_add_overload(out, k);
                        }
                    }
                }
            }
        }
    }
}

void completion_signature_select(SearchIndex* index, const CompletionSource* source, CompletionSignature* sig,
                                 s32 delta) {
    if (!sig->overloads || (!index && !sig->document && !sig->metadata)) return;
    s32 n = (s32)sig->overloads;
    sig->overload = (u32)((((s32)sig->overload + delta) % n + n) % n);
    cpl_signature_text(index, source, sig);
}

// ---------------------------------------------------------------------------
// Use Explicit Type: the type a C# `var` stands for.
//
// Only what is known for certain is written; anything else answers "not
// known" rather than guess: an initializer that is one literal, `new T(...)`,
// a cast, `x as T`, `x is T`, typeof/nameof/sizeof/default(T), or one chain
// of names, member accesses and calls (`a.b.C(x)`) whose last link has a
// declared type spelled in full. `await` unwraps Task<T> and ValueTask<T>;
// a foreach variable is the element of an array or of a known collection.

#define CPL_EXPLICIT_TOKENS 128   // tokens outside brackets
#define CPL_EXPLICIT_ALL 64        // tokens kept of all (casts, default(T), array ranks)
#define CPL_EXPLICIT_SCAN 65536   // tokens read to find the initializer's end at most

// An initializer's tokens: `top` are those outside brackets (the brackets
// themselves included, their contents left out); `all` the first of every
// token.
struct CplExplicitExpr {
    CplTok top[CPL_EXPLICIT_TOKENS];
    u32    top_count;
    CplTok all[CPL_EXPLICIT_ALL];
    u32    all_count;
    b32    all_truncated;
    u32    end;                       // the end of its last token
};

static b32 cpl_explicit_gather(const char* text, u32 length, u32 from, b32 paren_ends, CplExplicitExpr* x) {
    CplLex lx;
    cpl_lex_init(&lx, text, from, length, SOURCE_CSHARP);
    x->top_count = x->all_count = 0;
    x->all_truncated = 0;
    x->end = from;
    u32 depth = 0;
    u32 angle = 0;    // template arguments open outside brackets
    for (u32 scanned = 0; scanned < CPL_EXPLICIT_SCAN; ++scanned) {
        CplTok t = {};
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) return 0;   // the statement never ends
        if (depth == 0) {
            if (cpl_punct(&t, ';')) return !paren_ends && x->top_count > 0;
            if (cpl_punct(&t, ')')) return x->top_count > 0;  // for (...), using (...), foreach (...)
            if (cpl_punct(&t, ']') || cpl_punct(&t, '}')) return 0;
            // `var a = 1, b = 2;` is not C#; `new Dictionary<K, V>()` is.
            if (cpl_punct(&t, ',') && !angle) return 0;
            if (cpl_punct(&t, '<') && x->top_count && x->top[x->top_count - 1].type == CT_IDENT) ++angle;
            else if (cpl_punct(&t, '>') && angle) --angle;
        }
        b32 close = cpl_punct(&t, ')') || cpl_punct(&t, ']') || cpl_punct(&t, '}');
        if (close) --depth;
        if (depth == 0) {
            if (x->top_count == CPL_EXPLICIT_TOKENS) return 0;
            x->top[x->top_count++] = t;
        }
        if (x->all_count < CPL_EXPLICIT_ALL) x->all[x->all_count++] = t;
        else x->all_truncated = 1;
        if (cpl_punct(&t, '(') || cpl_punct(&t, '[') || cpl_punct(&t, '{')) ++depth;
        x->end = t.start + t.len;
    }
    return 0;
}

// The index in `all` of the token that starts where top token `tok` does.
static u32 cpl_explicit_all_index(const CplExplicitExpr* x, const CplTok* tok) {
    for (u32 i = 0; i < x->all_count; ++i) {
        if (x->all[i].start == tok->start) return i;
    }
    return INVALID_INDEX;
}

static b32 cpl_explicit_word(const char* text, const CplTok* t, const char* word) {
    return t->type == CT_IDENT && cpl_word(text, t->start, t->len, word);
}

// Template arguments `<...>` starting at top[i]: the index after the '>'
// that closes them, or INVALID_INDEX.
static u32 cpl_explicit_arguments(const CplTok* t, u32 i, u32 end) {
    u32 nest = 0;
    for (u32 k = i; k < end; ++k) {
        if (cpl_punct(&t[k], '<')) {
            ++nest;
        } else if (cpl_punct(&t[k], '>')) {
            if (--nest == 0) return k + 1;
        } else if (!(t[k].type == CT_IDENT || cpl_punct(&t[k], '.') || cpl_punct(&t[k], ',') ||
                     cpl_punct(&t[k], '?') || cpl_punct(&t[k], '[') || cpl_punct(&t[k], ']') ||
                     cpl_punct(&t[k], '(') || cpl_punct(&t[k], ')'))) {
            return INVALID_INDEX;
        }
    }
    return INVALID_INDEX;
}

// A type `A.B<C, D>.E?[]` in top tokens [i, end): the index after it, or
// INVALID_INDEX. `nullable_arrays`: '?' and '[]' may follow.
static u32 cpl_explicit_type_tokens(const char* text, const CplTok* t, u32 i, u32 end, b32 nullable_arrays) {
    for (;;) {
        if (i >= end || t[i].type != CT_IDENT || cpl_explicit_word(text, &t[i], "new") ||
            cpl_explicit_word(text, &t[i], "var")) {
            return INVALID_INDEX;
        }
        ++i;
        if (i < end && cpl_punct(&t[i], '<')) {
            i = cpl_explicit_arguments(t, i, end);
            if (i == INVALID_INDEX) return INVALID_INDEX;
        }
        if (i + 1 < end && cpl_punct(&t[i], '.')) {
            ++i;
            continue;
        }
        break;
    }
    while (nullable_arrays && i < end) {
        if (cpl_punct(&t[i], '?')) ++i;
        else if (i + 1 < end && cpl_punct(&t[i], '[') && cpl_punct(&t[i + 1], ']')) i += 2;
        else break;
    }
    return i;
}

static constexpr const char* const k_explicit_not_values[] = {
    "await", "new", "typeof", "nameof", "sizeof", "default", "null", "true", "false", "throw", "from",
    "stackalloc", "checked", "unchecked", "delegate", "async", "static", "ref", "out", "in", "is", "as",
    "switch", "with", "var",
};

static b32 cpl_explicit_value_word(const char* text, const CplTok* t) {
    if (t->type != CT_IDENT) return 0;
    for (u32 i = 0; i < ARRAY_COUNT(k_explicit_not_values); ++i) {
        if (cpl_word(text, t->start, t->len, k_explicit_not_values[i])) return 0;
    }
    return 1;
}

// One chain of names, member accesses, calls and subscripts in top tokens
// [i, end) (`a.b<T>(x).c[i]`), all of them. *subscript: it has one.
static b32 cpl_explicit_chain(const char* text, const CplTok* t, u32 i, u32 end, b32* subscript) {
    *subscript = 0;
    if (i >= end || !cpl_explicit_value_word(text, &t[i])) return 0;
    ++i;
    while (i < end) {
        if (i + 1 < end && cpl_punct(&t[i], '.') && t[i + 1].type == CT_IDENT) {
            i += 2;
        } else if (i + 1 < end && cpl_punct(&t[i], '(') && cpl_punct(&t[i + 1], ')')) {
            i += 2;
        } else if (i + 1 < end && cpl_punct(&t[i], '[') && cpl_punct(&t[i + 1], ']')) {
            *subscript = 1;
            i += 2;
        } else if (cpl_punct(&t[i], '<') && t[i - 1].type == CT_IDENT) {
            // Name<T>(...) or Type<T>.Member: never `a < b`.
            u32 after = cpl_explicit_arguments(t, i, end);
            if (after == INVALID_INDEX || after >= end || !(cpl_punct(&t[after], '(') || cpl_punct(&t[after], '.'))) {
                return 0;
            }
            i = after;
        } else {
            return 0;
        }
    }
    return 1;
}

// Whether every '<', '(' and '[' of a spelling pairs with its own closer.
static b32 cpl_explicit_balanced(const char* s, u32 len) {
    char want[COMPLETION_NAME_CAP];
    u32 depth = 0;
    for (u32 i = 0; i < len; ++i) {
        char c = s[i];
        if (c == '<' || c == '(' || c == '[') {
            if (depth == sizeof(want)) return 0;
            want[depth++] = c == '<' ? '>' : c == '(' ? ')' : ']';
        } else if (c == '>' || c == ')' || c == ']') {
            if (!depth || want[--depth] != c) return 0;
        }
    }
    return depth == 0;
}

// Every type offered passes here: a malformed spelling (a damaged
// declaration's `Task<(a]>`) is not known, and the code that takes it apart
// later only ever sees balanced brackets.
static u32 cpl_explicit_set(CompletionExplicitType* out, const char* text, u32 len) {
    out->len = 0;
    if (!len || len >= sizeof(out->text) || !cpl_explicit_balanced(text, len)) return 0;
    memcpy(out->text, text, len);
    out->text[len] = 0;
    out->len = len;
    return len;
}

static u32 cpl_explicit_spell(CompletionExplicitType* out, const char* text, u32 from, u32 to) {
    out->len = to > from ? cpl_type_spelling(text + from, to - from, out->text, sizeof(out->text)) : 0;
    if (out->len && !cpl_explicit_balanced(out->text, out->len)) out->len = 0;
    return out->len;
}

// The type of a C# numeric literal, with an optional sign before it.
static u32 cpl_explicit_number(CompletionExplicitType* out, const char* s, u32 len, b32 negative) {
    b32 hex = len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    b32 binary = len > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B');
    u32 digits_end = len;
    // The suffix: letters at the end that are not digits of the literal.
    while (digits_end > 0) {
        char c = char_lower(s[digits_end - 1]);
        b32 suffix = c == 'u' || c == 'l' || ((c == 'f' || c == 'd' || c == 'm') && !hex);
        if (!suffix) break;
        --digits_end;
    }
    char suffix[4] = {};
    u32 suffix_len = len - digits_end;
    if (suffix_len > 2) return 0;
    for (u32 i = 0; i < suffix_len; ++i) suffix[i] = char_lower(s[digits_end + i]);
    b32 real = 0;
    if (!hex && !binary) {
        for (u32 i = 0; i < digits_end; ++i) {
            if (s[i] == '.' || s[i] == 'e' || s[i] == 'E') real = 1;
        }
    }
    if (suffix_len == 1 && (suffix[0] == 'f' || suffix[0] == 'd' || suffix[0] == 'm')) {
        const char* name = suffix[0] == 'f' ? "float" : suffix[0] == 'd' ? "double" : "decimal";
        return cpl_explicit_set(out, name, (u32)strlen(name));
    }
    if (real) return suffix_len ? 0 : cpl_explicit_set(out, "double", 6);
    // An integer: its value decides among int, uint, long and ulong.
    u64 value = 0;
    u32 base = hex ? 16 : binary ? 2 : 10;
    u32 i = hex || binary ? 2 : 0;
    if (i >= digits_end) return 0;
    for (; i < digits_end; ++i) {
        char c = char_lower(s[i]);
        if (c == '_') continue;
        u32 d = c >= '0' && c <= '9' ? (u32)(c - '0') : c >= 'a' && c <= 'f' ? (u32)(c - 'a' + 10) : 99;
        if (d >= base) return 0;
        if (value > (~0ull - d) / base) return 0;   // too large for any integer type
        value = value * base + d;
    }
    b32 u = suffix_len && (suffix[0] == 'u' || suffix[1] == 'u');
    b32 l = suffix_len && (suffix[0] == 'l' || suffix[1] == 'l');
    if (suffix_len == 2 && !(u && l)) return 0;
    const char* name;
    if (negative && (hex || binary)) {
        // The literal's own type, negated: -int is int, -uint and -long
        // are long, -ulong does not compile. (Only decimal 2147483648 and
        // 9223372036854775808 have a rule of their own after a minus.)
        if (u) return 0;
        if (!l && value <= 0x7FFFFFFFull) name = "int";
        else if (value <= 0x7FFFFFFFFFFFFFFFull) name = "long";
        else return 0;
    } else if (negative) {
        if (u) return 0;
        if (!l && value <= 0x80000000ull) name = "int";
        else if (value <= 0x8000000000000000ull) name = "long";
        else return 0;
    } else if (u && l) {
        name = "ulong";
    } else if (u) {
        name = value <= 0xFFFFFFFFull ? "uint" : "ulong";
    } else if (l) {
        name = value <= 0x7FFFFFFFFFFFFFFFull ? "long" : "ulong";
    } else {
        name = value <= 0x7FFFFFFFull ? "int" : value <= 0xFFFFFFFFull ? "uint" :
               value <= 0x7FFFFFFFFFFFFFFFull ? "long" : "ulong";
    }
    return cpl_explicit_set(out, name, (u32)strlen(name));
}

// Splits the spelling `Name<args>` (Name possibly qualified): the last
// part of the name and the arguments. Returns their count, 0 when it is
// not that shape.
static u32 cpl_explicit_generic(const char* s, u32 len, String* name, String* args) {
    const char* lt = (const char*)memchr(s, '<', len);
    if (!lt || len < 3 || s[len - 1] != '>') return 0;
    u32 open = (u32)(lt - s);
    u32 name_start = open;
    while (name_start > 0 && s[name_start - 1] != '.') --name_start;
    *name = str_make(s + name_start, open - name_start);
    *args = str_make(s + open + 1, len - open - 2);
    u32 count = 1;
    s32 nest = 0;
    for (u32 i = 0; i < args->len; ++i) {
        char c = args->data[i];
        if (c == '<' || c == '(' || c == '[') ++nest;
        else if (c == '>' || c == ')' || c == ']') --nest;
        else if (c == ',' && nest == 0) ++count;
        if (nest < 0) return 0;   // `A<B>.C<D>`: not one generic
    }
    return nest == 0 && args->len ? count : 0;
}

static b32 cpl_explicit_in(String name, const char* const* names, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        if (name == str_make(names[i], (u32)strlen(names[i]))) return 1;
    }
    return 0;
}

// `await e`: e's Task<T> or ValueTask<T> becomes T.
static b32 cpl_explicit_await(CompletionExplicitType* out) {
    String name = {}, args = {};
    if (cpl_explicit_generic(out->text, out->len, &name, &args) != 1) return 0;
    if (name != STR("Task") && name != STR("ValueTask")) return 0;
    char inner[COMPLETION_NAME_CAP];
    memcpy(inner, args.data, args.len);
    return cpl_explicit_set(out, inner, args.len) > 0;
}

// `foreach (var x in e)`: the element of e's type.
static b32 cpl_explicit_element(CompletionExplicitType* out) {
    static constexpr const char* const k_sequences[] = {
        "IEnumerable", "ICollection", "IList", "IReadOnlyCollection", "IReadOnlyList", "List", "HashSet",
        "ISet", "IReadOnlySet", "SortedSet", "Queue", "Stack", "LinkedList", "Collection", "ReadOnlyCollection",
        "ObservableCollection", "ImmutableArray", "ImmutableList", "ImmutableHashSet", "ImmutableSortedSet",
        "ImmutableQueue", "ImmutableStack", "IImmutableList", "IImmutableSet", "ConcurrentBag", "ConcurrentQueue",
        "ConcurrentStack", "BlockingCollection", "IProducerConsumerCollection", "Span", "ReadOnlySpan",
        "IQueryable", "IOrderedEnumerable", "IOrderedQueryable", "FrozenSet",
    };
    static constexpr const char* const k_maps[] = {
        "Dictionary", "IDictionary", "IReadOnlyDictionary", "SortedDictionary", "SortedList",
        "ConcurrentDictionary", "ImmutableDictionary", "ImmutableSortedDictionary", "IImmutableDictionary",
        "FrozenDictionary",
    };
    char inner[COMPLETION_NAME_CAP];
    String s = str_make(out->text, out->len);
    if (s == STR("string")) return cpl_explicit_set(out, "char", 4) > 0;
    if (s.len > 2 && s.data[s.len - 1] == ']') {
        // T[] (T[,] alike): one rank, its element T.
        const char* open = (const char*)memchr(s.data, '[', s.len);
        if (!open) return 0;
        u32 at = (u32)(open - s.data);
        for (u32 i = at + 1; i + 1 < s.len; ++i) {
            if (s.data[i] != ',') return 0;
        }
        if (!at || s.data[at - 1] == '?') return 0;
        memcpy(inner, s.data, at);
        return cpl_explicit_set(out, inner, at) > 0;
    }
    String name = {}, args = {};
    u32 count = cpl_explicit_generic(s.data, s.len, &name, &args);
    if (count == 1 && cpl_explicit_in(name, k_sequences, ARRAY_COUNT(k_sequences))) {
        memcpy(inner, args.data, args.len);
        return cpl_explicit_set(out, inner, args.len) > 0;
    }
    if (count == 2 && cpl_explicit_in(name, k_maps, ARRAY_COUNT(k_maps))) {
        u32 n = (u32)sizeof("KeyValuePair<") - 1;
        if (n + args.len + 1 >= sizeof(inner)) return 0;
        memcpy(inner, "KeyValuePair<", n);
        memcpy(inner + n, args.data, args.len);
        inner[n + args.len] = '>';
        return cpl_explicit_set(out, inner, n + args.len + 1) > 0;
    }
    return 0;
}

// The spelling a resolved type is written with, when it is known in full.
static u32 cpl_explicit_resolved(CompletionExplicitType* out, const CplType* t) {
    if (t->full_len) return cpl_explicit_set(out, t->full, t->full_len);
    if (t->arg_len || !t->len || !cpl_plain_name(t->name, t->len)) return 0;
    if (cpl_word(t->name, 0, t->len, "var") || cpl_word(t->name, 0, t->len, "void") ||
        cpl_word(t->name, 0, t->len, "auto")) {
        return 0;
    }
    return cpl_explicit_set(out, t->name, t->len);
}

// The type of initializer `x` (its tokens in the document `text`).
static u32 cpl_explicit_value(CplResolver* r, const char* text, const CplExplicitExpr* x, CompletionExplicitType* out) {
    const CplTok* t = x->top;
    u32 m = x->top_count;
    if (!m) return 0;
    if (cpl_explicit_word(text, &t[0], "await")) {
        if (m < 2) return 0;
        b32 subscript;
        if (!cpl_explicit_chain(text, t, 1, m, &subscript) || subscript) return 0;
        CplType type;
        memset(&type, 0, sizeof(type));
        if (!cpl_resolve_text(r, str_make(text, r->src->length), t[1].start, x->end - t[1].start, 1, &type, 0)) {
            return 0;
        }
        if (!cpl_explicit_resolved(out, &type)) return 0;
        return cpl_explicit_await(out) ? out->len : (out->len = 0);
    }
    // Literals.
    if (m == 1 && t[0].type == CT_NUMBER) return cpl_explicit_number(out, text + t[0].start, t[0].len, 0);
    if (m == 2 && t[1].type == CT_NUMBER && (cpl_punct(&t[0], '-') || cpl_punct(&t[0], '+'))) {
        return cpl_explicit_number(out, text + t[1].start, t[1].len, cpl_punct(&t[0], '-'));
    }
    if (m == 1 && t[0].type == CT_STRING) {
        return text[t[0].start] == '\'' ? cpl_explicit_set(out, "char", 4) : cpl_explicit_set(out, "string", 6);
    }
    if (m == 1 && (cpl_explicit_word(text, &t[0], "true") || cpl_explicit_word(text, &t[0], "false"))) {
        return cpl_explicit_set(out, "bool", 4);
    }
    // typeof(T), nameof(x), sizeof(T), default(T).
    if (m == 3 && cpl_punct(&t[1], '(') && cpl_punct(&t[2], ')')) {
        if (cpl_explicit_word(text, &t[0], "typeof")) return cpl_explicit_set(out, "Type", 4);
        if (cpl_explicit_word(text, &t[0], "nameof")) return cpl_explicit_set(out, "string", 6);
        if (cpl_explicit_word(text, &t[0], "sizeof")) return cpl_explicit_set(out, "int", 3);
        if (cpl_explicit_word(text, &t[0], "default")) {
            u32 open = cpl_explicit_all_index(x, &t[1]);
            if (open == INVALID_INDEX) return 0;
            u32 close = cpl_match_forward(x->all, open, x->all_count, '(', ')');
            if (close == INVALID_INDEX || close == open + 1) return 0;
            if (cpl_explicit_type_tokens(text, x->all, open + 1, close, 1) != close) return 0;
            return cpl_explicit_spell(out, text, x->all[open + 1].start, x->all[close].start);
        }
    }
    // new T(...), new T { ... }, new T[n], new T[] { ... }.
    if (cpl_explicit_word(text, &t[0], "new")) {
        u32 k = cpl_explicit_type_tokens(text, t, 1, m, 0);
        if (k == INVALID_INDEX || k >= m) return 0;   // new(), new[], new { } and `new T;`
        if (cpl_punct(&t[k], '?')) return 0;
        u32 type_end = t[k - 1].start + t[k - 1].len;
        if (cpl_punct(&t[k], '[')) {
            // Array creation: one rank specifier per bracket pair, then an
            // optional initializer.
            char spelled[COMPLETION_NAME_CAP];
            u32 n = cpl_type_spelling(text + t[1].start, type_end - t[1].start, spelled, sizeof(spelled));
            if (!n) return 0;
            u32 i = k;
            while (i + 1 < m && cpl_punct(&t[i], '[') && cpl_punct(&t[i + 1], ']')) {
                u32 open = cpl_explicit_all_index(x, &t[i]);
                if (open == INVALID_INDEX) return 0;
                u32 close = cpl_match_forward(x->all, open, x->all_count, '[', ']');
                if (close == INVALID_INDEX) return 0;
                if (n + 2 >= sizeof(spelled)) return 0;
                spelled[n++] = '[';
                u32 nest = 0;
                for (u32 q = open + 1; q < close; ++q) {
                    const CplTok* a = &x->all[q];
                    if (cpl_punct(a, '(') || cpl_punct(a, '[') || cpl_punct(a, '{')) ++nest;
                    else if (cpl_punct(a, ')') || cpl_punct(a, ']') || cpl_punct(a, '}')) --nest;
                    else if (nest == 0 && cpl_punct(a, ',')) {
                        if (n + 2 >= sizeof(spelled)) return 0;
                        spelled[n++] = ',';
                    }
                }
                spelled[n++] = ']';
                i += 2;
            }
            if (i + 2 == m && cpl_punct(&t[i], '{') && cpl_punct(&t[i + 1], '}')) i += 2;
            if (i != m) return 0;
            return cpl_explicit_set(out, spelled, n);
        }
        u32 i = k;
        if (i + 1 < m && cpl_punct(&t[i], '(') && cpl_punct(&t[i + 1], ')')) i += 2;
        if (i + 1 < m && cpl_punct(&t[i], '{') && cpl_punct(&t[i + 1], '}')) i += 2;
        if (i == k || i != m) return 0;   // `new T(...).Member` and the like
        return cpl_explicit_spell(out, text, t[1].start, type_end);
    }
    b32 subscript = 0;
    // (T)x: a parenthesized type, then one operand.
    if (m > 2 && cpl_punct(&t[0], '(') && cpl_punct(&t[1], ')')) {
        u32 open = cpl_explicit_all_index(x, &t[0]);
        u32 close = open == INVALID_INDEX ? INVALID_INDEX : cpl_match_forward(x->all, open, x->all_count, '(', ')');
        if (close == INVALID_INDEX || close == open + 1) return 0;
        if (cpl_explicit_type_tokens(text, x->all, open + 1, close, 1) != close) return 0;
        b32 literal = m == 3 && (t[2].type == CT_NUMBER || t[2].type == CT_STRING);
        if (!literal && !cpl_explicit_chain(text, t, 2, m, &subscript)) return 0;
        return cpl_explicit_spell(out, text, x->all[open + 1].start, x->all[close].start);
    }
    // x as T, x is T.
    for (u32 k = 1; k + 1 < m; ++k) {
        b32 as = cpl_explicit_word(text, &t[k], "as");
        if (!as && !cpl_explicit_word(text, &t[k], "is")) continue;
        if (!cpl_explicit_chain(text, t, 0, k, &subscript)) return 0;
        if (cpl_explicit_type_tokens(text, t, k + 1, m, 1) != m) return 0;
        if (!as) return cpl_explicit_set(out, "bool", 4);
        return cpl_explicit_spell(out, text, t[k + 1].start, x->end);
    }
    // a.b.C(x): the declared type of its last link.
    if (!cpl_explicit_chain(text, t, 0, m, &subscript) || subscript) return 0;
    // Get<T>(): what T stands for in its return type is not known.
    if (m >= 3 && cpl_punct(&t[m - 1], ')') && cpl_punct(&t[m - 3], '>')) return 0;
    CplType type;
    memset(&type, 0, sizeof(type));
    if (!cpl_resolve_text(r, str_make(text, r->src->length), t[0].start, x->end - t[0].start, 1, &type, 0)) return 0;
    return cpl_explicit_resolved(out, &type);
}

b32 completion_explicit_type(SearchIndex* index, const CompletionSource* source, CompletionContext* ctx,
                             CompletionExplicitType* out) {
    memset(out, 0, sizeof(*out));
    if (source->language != SOURCE_CSHARP || !source->text) return 0;
    const char* text = source->text;
    u32 length = source->length;
    u32 caret = MIN(source->caret, length);
    // The word at the caret (or just before it) is `var`.
    u32 start = caret, end = caret;
    while (start > 0 && caret - start < 8 && cpl_ident_char(text[start - 1])) --start;
    while (end < length && end - caret < 8 && cpl_ident_char(text[end])) ++end;
    if (end - start != 3 || !cpl_word(text, start, 3, "var")) return 0;
    if (start > 0 && (text[start - 1] == '@' || text[start - 1] == '.')) return 0;
    completion_analyze(str_make(text, length), start, SOURCE_CSHARP, ctx);
    if (!ctx->in_code || ctx->in_directive) return 0;
    cpl_read_imports(ctx, source);   // which assembly types the document's names are
    // `foreach (var x in e)`: the words before it.
    b32 in_foreach = 0;
    u32 p = start;
    while (p > 0 && char_is_space(text[p - 1])) --p;
    if (p > 0 && text[p - 1] == '(') {
        --p;
        while (p > 0 && char_is_space(text[p - 1])) --p;
        in_foreach = p >= 7 && cpl_word(text, p - 7, 7, "foreach") && (p == 7 || !cpl_ident_char(text[p - 8]));
    }
    // var name = ...  /  var name in ...
    CplLex lx;
    cpl_lex_init(&lx, text, end, length, SOURCE_CSHARP);
    CplTok name = {}, op = {};
    cpl_next(&lx, &name);
    cpl_next(&lx, &op);
    if (name.type != CT_IDENT || cpl_tok_keyword(&name, SOURCE_CSHARP)) return 0;   // var (a, b) = ...
    out->var_start = start;
    out->var_len = 3;
    // `f(out var x)`: x is f's out parameter. The analysis declares it on
    // the ')' or ',' after it.
    u32 before = start;
    while (before > 0 && char_is_space(text[before - 1])) --before;
    b32 out_var = before >= 3 && cpl_word(text, before - 3, 3, "out") &&
                  (before == 3 || !cpl_ident_char(text[before - 4])) && (cpl_punct(&op, ')') || cpl_punct(&op, ','));
    if (out_var) {
        completion_analyze(str_make(text, length), op.start + 1, SOURCE_CSHARP, ctx);
        cpl_read_imports(ctx, source);
        const CompletionDecl* d = 0;
        for (u32 i = ctx->decl_count; i-- > 0 && !d;) {
            if (ctx->decls[i].out_param && ctx->decls[i].name_start == name.start) d = &ctx->decls[i];
        }
        CplResolver r;
        memset(&r, 0, sizeof(r));
        r.x = index && index->initialized ? index : 0;
        r.src = source;
        r.ctx = ctx;
        r.pool = (CplTok*)ctx->resolve_tokens;
        CplType type;
        memset(&type, 0, sizeof(type));
        if (!d || !cpl_type_of_decl(&r, d, &type, 0) || !cpl_explicit_resolved(out, &type)) {
            out->len = 0;
            out->text[0] = 0;
            return 0;
        }
        return out->len > 0;
    }
    b32 assigns = cpl_punct(&op, '=') && op.start + 1 < length && text[op.start + 1] != '=' && text[op.start + 1] != '>';
    b32 in = in_foreach && cpl_tok_is(&lx, &op, "in");
    if (!(in_foreach ? in : assigns)) return 0;
    CplExplicitExpr expr;
    CplExplicitExpr* x = &expr;
    if (!cpl_explicit_gather(text, length, op.start + op.len, in_foreach, x)) return 0;
    CplResolver r;
    memset(&r, 0, sizeof(r));
    r.x = index && index->initialized ? index : 0;
    r.src = source;
    r.ctx = ctx;
    r.pool = (CplTok*)ctx->resolve_tokens;
    if (!cpl_explicit_value(&r, text, x, out) || (in_foreach && !cpl_explicit_element(out))) {
        out->len = 0;
        out->text[0] = 0;
        return 0;
    }
    return out->len > 0;
}

const char* completion_kind_name(u32 kind) {
    switch (kind) {
    case COMPLETION_KIND_LOCAL: return "local";
    case COMPLETION_KIND_PARAMETER: return "parameter";
    case COMPLETION_KIND_KEYWORD: return "keyword";
    case COMPLETION_KIND_WORD: return "word";
    default: return kind < SYMBOL_KIND_COUNT ? symbol_kind_name(kind) : "";
    }
}

// ---------------------------------------------------------------------------
// Go To Definition

// A declaration of the name: an index symbol, or one of the document's.
struct CplDef {
    s32 score;
    u32 symbol;     // index symbol, INVALID_INDEX for the document's
    u32 file;       // index file (the document's own for its declarations)
    u32 line;
    u32 offset;     // the document's: where the name is
    u8  kind;
    u8  document;
};

struct CplDefs {
    CplDef items[COMPLETION_MAX_DEFINITIONS];
    u32    count;
};

// Better first; equal scores in solution order.
static b32 cpl_def_before(const CplDef* a, const CplDef* b) {
    if (a->score != b->score) return a->score > b->score;
    if (a->document != b->document) return a->document;
    if (a->file != b->file) return a->file < b->file;
    if (a->line != b->line) return a->line < b->line;
    return a->offset < b->offset;
}

// Keeps the COMPLETION_MAX_DEFINITIONS best, sorted.
static void cpl_def_add(CplDefs* d, const CplDef* c) {
    u32 at = d->count;
    while (at > 0 && cpl_def_before(c, &d->items[at - 1])) --at;
    if (at >= COMPLETION_MAX_DEFINITIONS) return;
    u32 end = MIN(d->count, (u32)COMPLETION_MAX_DEFINITIONS - 1);
    for (u32 i = end; i > at; --i) d->items[i] = d->items[i - 1];
    d->items[at] = *c;
    if (d->count < COMPLETION_MAX_DEFINITIONS) ++d->count;
}

static s32 cpl_def_kind_score(u32 kind) {
    if (cpl_type_kind(kind)) return 600;
    switch (kind) {
    case SYMBOL_TYPEDEF: return 550;
    case SYMBOL_FUNCTION: return 500;
    case SYMBOL_MACRO: return 450;
    case SYMBOL_ENUMERATOR: return 400;
    case SYMBOL_VARIABLE:
    case SYMBOL_PROPERTY: return 300;
    default: return 100;   // namespaces: declared in many places
    }
}

// What a declaration is worth where the name is used. `parent` is the name
// of the scope that declares it ("" outside any), `in_class` whether that
// is a class (not a namespace).
struct CplDefUse {
    const CompletionSession* s;
    b32 call;        // the name is called: `name(`
    u32 file;        // the document's index file
};

static s32 cpl_def_score(const CplDefUse* u, u32 kind, String parent, b32 in_class, b32 source_file, b32 own_file) {
    const CompletionSession* s = u->s;
    s32 score = 0;
    s32 scope = parent.len ? cpl_scope_of(s, parent.data, parent.len) : -1;
    if (scope >= 0) score += 10000 - 100 * scope;
    else if (s->access != COMPLETION_ACCESS_NONE && s->resolved) score -= 10000;   // another type's
    else if (s->access != COMPLETION_ACCESS_NONE) score += in_class ? 1000 : 0;    // some type's member
    else if (!in_class) score += 1000;
    score += cpl_def_kind_score(kind);
    if (u->call && kind == SYMBOL_FUNCTION) score += 200;
    else if (u->call && cpl_class_kind(kind)) score += 100;   // a constructor call
    if (kind == SYMBOL_FUNCTION && source_file) score += 50;
    if (own_file) score += 20;
    return score;
}

static b32 cpl_source_file(String path) {
    return tree_counterpart_kind(path) == COUNTERPART_SOURCE;
}

// Whether `name` at `pos` of `text` is qualified by `cls`: `cls::name` or
// `cls<T>::name`.
static b32 cpl_qualified_by(String text, u32 pos, const char* cls, u32 len) {
    u32 p = pos;
    while (p > 0 && char_is_space(text.data[p - 1])) --p;
    if (p < 2 || text.data[p - 1] != ':' || text.data[p - 2] != ':') return 0;
    p -= 2;
    while (p > 0 && char_is_space(text.data[p - 1])) --p;
    if (p > 0 && text.data[p - 1] == '>') {
        u32 depth = 0;
        u32 limit = p > 512 ? p - 512 : 0;
        while (p > limit) {
            char c = text.data[--p];
            if (c == '>') ++depth;
            else if (c == '<' && --depth == 0) break;
        }
        if (depth) return 0;
        while (p > 0 && char_is_space(text.data[p - 1])) --p;
    }
    u32 end = p;
    while (p > 0 && cpl_ident_char(text.data[p - 1])) --p;
    return cpl_name_is(text.data + p, end - p, cls, len);
}

// The 1-based line of byte `pos`, and where that line starts.
static u32 cpl_line_of(String text, u32 pos, u32* line_start) {
    u32 line = 1, start = 0;
    pos = MIN(pos, text.len);
    for (u32 i = 0; i < pos; ++i) {
        if (text.data[i] == '\n') {
            ++line;
            start = i + 1;
        }
    }
    if (line_start) *line_start = start;
    return line;
}

// The whole state of one lookup.
struct CplDefSearch {
    CompletionSession* s;
    SearchIndex* x;               // may be null
    const CompletionSource* src;
    String text;                  // the document
    const char* name;
    u32 len;
    ScannedSymbol* doc;           // the document's declarations (when scanned)
    u32 doc_count;
    CplDefUse use;
    CplDefs defs;
};

static String cpl_doc_symbol_name(const CplDefSearch* d, u32 i) {
    return str_make(d->text.data + d->doc[i].name_start, d->doc[i].name_len);
}

// The scope a document declaration is in: its name and whether it is a class.
static String cpl_doc_parent(const CplDefSearch* d, u32 i, b32* in_class) {
    u32 p = d->doc[i].parent;
    *in_class = 0;
    if (p >= d->doc_count) return str_make("", 0);
    *in_class = cpl_class_kind(d->doc[p].kind) || d->doc[p].kind == SYMBOL_ENUM;
    return cpl_doc_symbol_name(d, p);
}

static String cpl_index_parent(SearchIndex* x, u32 sym, u32 published, b32* in_class) {
    u32 p = cpl_parent(x, sym, published);
    *in_class = 0;
    if (p == INVALID_INDEX) return str_make("", 0);
    *in_class = cpl_class_kind(x->symbol_kind[p]) || x->symbol_kind[p] == SYMBOL_ENUM;
    return cpl_symbol_name(x, p);
}

// Whether the C or C++ function named at `pos` has its body there: `{` (or a
// constructor's `:` initializers) after its parameters and qualifiers.
static b32 cpl_has_body(String text, u32 pos, SourceLanguage lang) {
    u32 end = cpl_declaration_end(text, pos, lang, 1);
    CplLex lx;
    cpl_lex_init(&lx, text.data, end, MIN(text.len, end + 256), lang);
    lx.line_start = 0;
    CplTok t;
    cpl_next(&lx, &t);
    return cpl_punct(&t, '{') || (cpl_punct(&t, ':') && t.len == 1);
}

static void cpl_def_document(CplDefSearch* d, u32 i, s32 bonus) {
    b32 in_class = 0;
    String parent = cpl_doc_parent(d, i, &in_class);
    u32 kind = d->doc[i].kind;
    String path = d->x && d->src->file != INVALID_INDEX ? search_file_path(d->x, d->src->file) : str_make("", 0);
    // In the document a definition is known by its body.
    if (kind == SYMBOL_FUNCTION && d->src->language == SOURCE_C_FAMILY &&
        cpl_has_body(d->text, d->doc[i].name_start, d->src->language)) {
        bonus += 60;
    }
    CplDef c;
    memset(&c, 0, sizeof(c));
    c.score = cpl_def_score(&d->use, kind, parent, in_class, cpl_source_file(path), 1) + bonus;
    c.symbol = INVALID_INDEX;
    c.file = d->src->file;
    c.line = d->doc[i].line;
    c.offset = d->doc[i].name_start;
    c.kind = (u8)kind;
    c.document = 1;
    cpl_def_add(&d->defs, &c);
}

static void cpl_def_index(CplDefSearch* d, u32 sym, u32 published, s32 bonus) {
    SearchIndex* x = d->x;
    b32 in_class = 0;
    String parent = cpl_index_parent(x, sym, published, &in_class);
    u32 kind = x->symbol_kind[sym];
    u32 file = x->symbol_file[sym];
    CplDef c;
    memset(&c, 0, sizeof(c));
    c.score = cpl_def_score(&d->use, kind, parent, in_class, cpl_source_file(search_file_path(x, file)),
                            file == d->src->file) + bonus;
    c.symbol = sym;
    c.file = file;
    c.line = x->symbol_line[sym];
    c.offset = INVALID_INDEX;
    c.kind = (u8)kind;
    cpl_def_add(&d->defs, &c);
}

// Every declaration of the name: the document's as scanned now, the other
// files' from the index (the document's file is the scan's when it ran).
static void cpl_def_gather(CplDefSearch* d) {
    for (u32 i = 0; i < d->doc_count; ++i) {
        if (cpl_name_is(d->text.data + d->doc[i].name_start, d->doc[i].name_len, d->name, d->len)) {
            cpl_def_document(d, i, 0);
        }
    }
    SearchIndex* x = d->x;
    if (!x) return;
    u32 published = atomic_load_u32(&x->symbol_count);
    u32 mask = search_char_mask(d->name, d->len);
    b32 own_scanned = d->doc != 0;
    for (u32 sym = 0; sym < published; ++sym) {
        if (x->symbol_name_len[sym] != d->len || x->symbol_mask[sym] != mask) continue;
        if (!cpl_symbol_is(x, sym, d->name, d->len) || !search_symbol_alive(x, sym)) continue;
        if (own_scanned && x->symbol_file[sym] == d->src->file) continue;
        cpl_def_index(d, sym, published, 0);
    }
}

// A member function declared in a class (the best found) is defined out of
// line as `Class::name`: in the document, in the declaring file or in its
// counterpart (Widget.h, Widget.cpp). Those definitions go first.
static void cpl_def_out_of_line(CplDefSearch* d) {
    if (!d->defs.count || d->src->language != SOURCE_C_FAMILY) return;
    CplDef best = d->defs.items[0];
    if (best.kind != SYMBOL_FUNCTION) return;
    SearchIndex* x = d->x;
    b32 in_class = 0;
    String cls;
    if (best.document) {
        u32 i = INVALID_INDEX;
        for (u32 k = 0; k < d->doc_count && i == INVALID_INDEX; ++k) {
            if (d->doc[k].name_start == best.offset) i = k;
        }
        if (i == INVALID_INDEX) return;
        cls = cpl_doc_parent(d, i, &in_class);
    } else {
        cls = cpl_index_parent(x, best.symbol, atomic_load_u32(&x->symbol_count), &in_class);
    }
    if (!in_class || !cls.len || cls.len >= COMPLETION_NAME_CAP) return;
    char cls_name[COMPLETION_NAME_CAP];
    memcpy(cls_name, cls.data, cls.len);
    u32 cls_len = cls.len;
    s32 bonus = best.score + 1;
    // The document.
    for (u32 i = 0; i < d->doc_count; ++i) {
        b32 member = 0;
        cpl_doc_parent(d, i, &member);
        if (d->doc[i].kind != SYMBOL_FUNCTION || member ||
            !cpl_name_is(d->text.data + d->doc[i].name_start, d->doc[i].name_len, d->name, d->len) ||
            !cpl_qualified_by(d->text, d->doc[i].name_start, cls_name, cls_len)) {
            continue;
        }
        CplDef c;
        memset(&c, 0, sizeof(c));
        c.score = bonus;
        c.symbol = INVALID_INDEX;
        c.file = d->src->file;
        c.line = d->doc[i].line;
        c.offset = d->doc[i].name_start;
        c.kind = SYMBOL_FUNCTION;
        c.document = 1;
        cpl_def_add(&d->defs, &c);
    }
    if (!x) return;
    // The declaring file and its counterpart (the document's file was scanned).
    u32 files[2];
    u32 file_count = 0;
    u32 declaring = best.file;
    if (declaring < x->file_count) {
        files[file_count++] = declaring;
        u32 other = search_find_counterpart(x, search_file_path(x, declaring));
        if (other != INVALID_INDEX && other != declaring) files[file_count++] = other;
    }
    u32 published = atomic_load_u32(&x->symbol_count);
    for (u32 f = 0; f < file_count; ++f) {
        if (d->doc && files[f] == d->src->file) continue;
        u32 first, count;
        if (!cpl_file_range(x, files[f], &first, &count)) continue;
        for (u32 sym = first; sym < first + count; ++sym) {
            if (x->symbol_kind[sym] != SYMBOL_FUNCTION || !cpl_symbol_is(x, sym, d->name, d->len)) continue;
            b32 member = 0;
            cpl_index_parent(x, sym, published, &member);
            if (member) continue;
            String text;
            u32 pos;
            if (!cpl_symbol_text(x, d->src, sym, &text, &pos) || !cpl_qualified_by(text, pos, cls_name, cls_len)) {
                continue;
            }
            CplDef c;
            memset(&c, 0, sizeof(c));
            c.score = bonus;
            c.symbol = sym;
            c.file = files[f];
            c.line = x->symbol_line[sym];
            c.offset = INVALID_INDEX;
            c.kind = SYMBOL_FUNCTION;
            cpl_def_add(&d->defs, &c);
        }
    }
}

// A member named `name` of assembly type `type` or of its bases: the type
// that declares it, or INVALID_INDEX.
static u32 cpl_dotnet_declaring(const CompletionSession* s, u32 type, const char* name, u32 len) {
    const DotnetTypes* types = s->source.types;
    for (u32 depth = 0; type != INVALID_INDEX && depth < 16; ++depth) {
        u32 first = types->type_first[type];
        u32 end = first + types->type_member_count[type];
        for (u32 m = first; m < end && m < types->member_count; ++m) {
            if (dotnet_name(types, types->member_name[m]) == str_make(name, len)) return type;
        }
        type = cpl_dotnet_base(s, type);
    }
    return INVALID_INDEX;
}

// The reference assembly type (and with `member` set, the member) the name
// stands for in C#, or INVALID_INDEX.
static u32 cpl_def_dotnet(CompletionSession* s, const char* name, u32 len, b32* member) {
    const DotnetTypes* types = s->source.types;
    const DotnetNamespaces* ns = s->source.namespaces;
    *member = 0;
    if (s->source.language != SOURCE_CSHARP || !types || !ns || !types->type_count) return INVALID_INDEX;
    if (s->using_namespace) {
        // `System.IO.File`, `using static System.IO.File;`: a type of the namespace before the name.
        u32 space = dotnet_namespaces_find(ns, str_make(s->qualifier, s->qualifier_len));
        return dotnet_types_find(types, space, str_make(name, len));
    }
    // A member of the scopes that are assembly types (`value.`, `Type.`, the
    // enclosing class's assembly bases).
    for (u32 i = 0; s->dotnet_members && i < s->scope_count; ++i) {
        if (s->scope_symbol[i] != INVALID_INDEX) continue;
        u32 type = cpl_dotnet_type(s, s->scope[i], s->scope_len[i]);
        u32 declaring = type != INVALID_INDEX ? cpl_dotnet_declaring(s, type, name, len) : INVALID_INDEX;
        if (declaring != INVALID_INDEX) {
            *member = 1;
            return declaring;
        }
    }
    if (s->access != COMPLETION_ACCESS_NONE) return INVALID_INDEX;
    for (u32 i = 0; i < s->context.import_count; ++i) {
        if (!s->context.import_static[i]) continue;
        String imported = cpl_import(&s->context, i);
        u32 type = cpl_dotnet_type(s, imported.data, imported.len);
        u32 declaring = type != INVALID_INDEX ? cpl_dotnet_declaring(s, type, name, len) : INVALID_INDEX;
        if (declaring != INVALID_INDEX) {
            *member = 1;
            return declaring;
        }
    }
    u32 type = cpl_dotnet_type(s, name, len);
    if (type == INVALID_INDEX && len + 9 < COMPLETION_NAME_CAP) {
        // [Serializable] is SerializableAttribute.
        char attribute[COMPLETION_NAME_CAP];
        memcpy(attribute, name, len);
        memcpy(attribute + len, "Attribute", 9);
        type = cpl_dotnet_type(s, attribute, len + 9);
    }
    return type;
}

static void cpl_def_set_name(CompletionDefinition* out, const char* name, u32 len) {
    out->name_len = MIN(len, (u32)COMPLETION_NAME_CAP - 1);
    memcpy(out->name, name, out->name_len);
    out->name[out->name_len] = 0;
}

// Where an index symbol's name is in its file (read from disk).
static void cpl_def_locate(CplDefSearch* d, u32 sym, CompletionDefinition* out) {
    out->line = d->x->symbol_line[sym];
    out->column = 0;
    String text;
    u32 pos;
    if (!cpl_symbol_text(d->x, d->src, sym, &text, &pos)) return;
    u32 start = 0;
    out->line = cpl_line_of(text, pos, &start);
    out->column = pos - start;
}

b32 completion_definition(CompletionSession* s, SearchIndex* index, const CompletionSource* source,
                          ScannedSymbol* symbols, CompletionDefinition* out) {
    memset(out, 0, sizeof(*out));
    out->kind = COMPLETION_DEFINITION_NONE;
    out->file = out->symbol = out->dotnet_type = INVALID_INDEX;
    if (!source->text || source->language == SOURCE_NONE) return 0;
    // The identifier at the caret, or ending at it.
    String text = str_make(source->text, source->length);
    u32 caret = MIN(source->caret, source->length);
    u32 start = caret, end = caret;
    while (start > 0 && cpl_ident_char(text.data[start - 1])) --start;
    while (end < text.len && cpl_ident_char(text.data[end])) ++end;
    if (start == end || end - start >= COMPLETION_NAME_CAP || cpl_digit(text.data[start])) return 0;
    CompletionSource at = *source;
    at.caret = end;
    if (!completion_begin(s, index, &at) || s->context.directive_name || s->context.word_start != start) return 0;
    const CompletionContext* ctx = &s->context;
    const char* name = text.data + start;
    u32 len = end - start;
    cpl_def_set_name(out, name, len);
    // A namespace qualifies the name: `Ns.Type`, `using static Ns.Type;`.
    b32 member = 0;
    if (s->using_namespace) {
        u32 type = cpl_def_dotnet(s, name, len, &member);
        if (type != INVALID_INDEX) {
            out->kind = COMPLETION_DEFINITION_METADATA;
            out->dotnet_type = type;
            return 1;
        }
        if (!s->namespace_access) return 0;   // a using directive's namespace
    }
    // A local or parameter in scope, or a variable member of a class body
    // before the caret (functions are ranked below: their definitions first).
    const CompletionDecl* local = 0;
    if (ctx->access == COMPLETION_ACCESS_NONE) {
        local = cpl_find_decl(ctx, text.data, name, len);
        if (local && local->kind != COMPLETION_KIND_LOCAL && local->kind != COMPLETION_KIND_PARAMETER) local = 0;
        if (!local && ctx->class_len) {
            local = cpl_doc_member(ctx, text.data, text.data + ctx->class_start, ctx->class_len, name, len, 0);
        }
    } else if (s->resolved && s->scope_count) {
        local = cpl_doc_member(ctx, text.data, s->scope[0], s->scope_len[0], name, len, 0);
    }
    if (local && local->kind != SYMBOL_FUNCTION) {
        out->kind = COMPLETION_DEFINITION_DOCUMENT;
        out->offset = local->name_start;
        return 1;
    }

    CplDefSearch search;
    memset(&search, 0, sizeof(search));
    CplDefSearch* d = &search;
    d->s = s;
    d->x = s->index;
    d->src = &s->source;
    d->text = text;
    d->name = name;
    d->len = len;
    d->use.s = s;
    d->use.file = source->file;
    u32 after = end;
    while (after < text.len && (text.data[after] == ' ' || text.data[after] == '\t')) ++after;
    d->use.call = after < text.len && text.data[after] == '(';
    if (symbols) {
        b32 truncated = 0;
        d->doc = symbols;
        d->doc_count = symbols_scan(text, source->language, symbols, COMPLETION_DEFINITION_SYMBOLS, &truncated);
        // A document with more declarations than fit keeps the index's for its file.
        if (truncated) {
            d->doc = 0;
            d->doc_count = 0;
        }
    }
    cpl_def_gather(d);
    cpl_def_out_of_line(d);

    // The assemblies win over a solution declaration that is only a member
    // of some other type.
    b32 strong = d->defs.count && d->defs.items[0].score >= 1000;
    u32 type = strong ? INVALID_INDEX : cpl_def_dotnet(s, name, len, &member);
    if (type != INVALID_INDEX) {
        out->kind = COMPLETION_DEFINITION_METADATA;
        out->dotnet_type = type;
        out->dotnet_member = member;
        return 1;
    }
    if (!d->defs.count) return 0;
    // On the first already: the next of its kind (declaration <-> definition).
    const CplDef* pick = &d->defs.items[0];
    if (pick->document && pick->offset == start) {
        for (u32 i = 1; i < d->defs.count; ++i) {
            if (d->defs.items[i].kind == pick->kind) {
                pick = &d->defs.items[i];
                break;
            }
        }
    }
    if (pick->document) {
        out->kind = COMPLETION_DEFINITION_DOCUMENT;
        out->offset = pick->offset;
        return 1;
    }
    out->kind = COMPLETION_DEFINITION_FILE;
    out->file = pick->file;
    out->symbol = pick->symbol;
    cpl_def_locate(d, pick->symbol, out);
    return 1;
}

// ---------------------------------------------------------------------------
// The completion worker

#define CPW_FRESH 4u                    // the middle buffer was not taken yet
#define CPW_BUDGET (256u * 1024u)       // index symbols per slice
#define CPW_PUBLISH_MS 16.0
#define CPW_IDLE_MS 20u                 // the scan caught up with an index still growing
#define CPW_DEFINITION_MS 100.0         // a waiting definition is looked for again this often

static void cpw_lock(volatile u32* lock) {
    while (atomic_cas_u32(lock, 0, 1) != 0) cpu_relax();
}

static void cpw_unlock(volatile u32* lock) {
    atomic_store_u32(lock, 0);
}

// Swaps `mine` in as the newest buffer; returns the one that comes back.
static u32 cpw_swap_in(volatile u32* middle, u32 mine) {
    u32 old;
    do {
        old = atomic_load_u32(middle);
    } while (atomic_cas_u32(middle, old, mine | CPW_FRESH) != old);
    return old & 3u;
}

// Swaps the newest buffer out for `mine` when there is a fresh one.
static b32 cpw_swap_out(volatile u32* middle, u32* mine) {
    u32 old = atomic_load_u32(middle);
    if (!(old & CPW_FRESH)) return 0;
    do {
        old = atomic_load_u32(middle);
    } while (atomic_cas_u32(middle, old, *mine) != old);
    *mine = old & 3u;
    return 1;
}

// Whether assemblies the spec names are still to be read.
static b32 cpw_dotnet_pending(CompletionWorker* w) {
    return atomic_load_u32(&w->dotnet_wanted) && atomic_load_u32(&w->spec_seq) != atomic_load_u32(&w->spec_done);
}

// The list may still improve: the index is being scanned, or a C# list's
// namespaces and types are still coming in.
static b32 cpw_searching(CompletionWorker* w) {
    return w->scanning ||
           (w->session.active && w->session.source.language == SOURCE_CSHARP && cpw_dotnet_pending(w));
}

static void cpw_publish(CompletionWorker* w) {
    memcpy(&w->results[w->result_back], w->current, sizeof(CompletionResult));
    w->result_back = cpw_swap_in(&w->result_middle, w->result_back);
    w->published_ticks = platform_ticks();
    // Told only now, so the result holding the answer can be taken.
    if (w->definition_answered) {
        w->definition_answered = 0;
        if (w->definition_notify) w->definition_notify(w->notify_user);
    }
}

// What a using directive's list leaves out: the namespaces of references
// that did not fit, of assemblies too large to read, and namespaces over
// the set's capacity. (Files that are not .NET assemblies have none.)
static u32 cpw_note_append(CompletionResult* out, u32 n, String text) {
    u32 room = (u32)sizeof(out->note) - n;
    u32 take = MIN(text.len, room);
    memcpy(out->note + n, text.data, take);
    return n + take;
}

// "2 assemblies too large to read".
static u32 cpw_note_too_large(CompletionResult* out, u32 n, u32 large) {
    char digits[10];
    u32 d = sizeof(digits);
    for (u32 v = large; v || d == sizeof(digits); v /= 10) digits[--d] = (char)('0' + v % 10);
    n = cpw_note_append(out, n, str_make(digits + d, (u32)sizeof(digits) - d));
    return cpw_note_append(out, n, large == 1 ? STR(" assembly too large to read") : STR(" assemblies too large to read"));
}

static void cpw_fill_note(CompletionWorker* w, CompletionResult* out) {
    out->note_len = 0;
    u32 large = w->assemblies_too_large;
    if (!w->session.using_namespace) {
        // Full is not fatal: a C# list says when assembly types were dropped
        // or an assembly could not be read at all.
        if (!w->session.active || w->session.source.language != SOURCE_CSHARP) return;
        // Types and enum values the editor cannot color are missing too.
        b32 dropped = w->types.truncated || w->colors_truncated;
        if (!dropped && !large) return;
        u32 n = cpw_note_append(out, 0, STR("Some .NET types and members are missing: "));
        if (large) n = cpw_note_too_large(out, n, large);
        if (large && dropped) n = cpw_note_append(out, n, STR("; "));
        if (dropped) n = cpw_note_append(out, n, STR("more than fit"));
        out->note_len = n;
        return;
    }
    b32 references = w->spec_truncated || w->assemblies.truncated;
    b32 names = w->namespaces.truncated;
    if (!references && !large && !names) return;
    u32 n = cpw_note_append(out, 0, STR("Some namespaces are missing:"));
    String sep = STR(" ");
    if (references) {
        n = cpw_note_append(out, cpw_note_append(out, n, sep), STR("more references than fit"));
        sep = STR("; ");
    }
    if (large) {
        n = cpw_note_too_large(out, cpw_note_append(out, n, sep), large);
        sep = STR("; ");
    }
    if (names) n = cpw_note_append(out, cpw_note_append(out, n, sep), STR("more namespaces than fit"));
    out->note_len = n;
}

// The list of the session into the result.
static void cpw_fill_list(CompletionWorker* w, u32 seq) {
    CompletionSession* s = &w->session;
    CompletionResult* out = w->current;
    out->list_seq = seq;
    out->active = s->active;
    out->resolved = s->resolved;
    out->access = s->access;
    out->word_start = s->context.word_start;
    out->caret = s->context.caret;
    out->prefix_len = s->prefix_len;
    memcpy(out->prefix, s->prefix, sizeof(out->prefix));
    out->count = s->count;
    for (u32 i = 0; i < s->count; ++i) out->items[i] = *completion_item(s, i);
    out->searching = cpw_searching(w);
    cpw_fill_note(w, out);
}

static CompletionSource cpw_source(CompletionWorker* w, const CompletionRequest* r) {
    CompletionSource src;
    src.text = r->text;
    src.length = r->length;
    src.caret = r->caret;
    src.language = (SourceLanguage)r->language;
    src.file = r->file;
    src.files = &w->files;
    src.namespaces = &w->namespaces;
    src.types = &w->types;
    return src;
}

static SearchIndex* cpw_enter(CompletionWorker* w, b32 wanted) {
    w->reading = wanted && w->index && search_read_begin(w->index);
    return w->reading ? w->index : 0;
}

static void cpw_leave(CompletionWorker* w) {
    if (w->reading) search_read_end(w->index);
    w->reading = 0;
}

static b32 cpw_read_metadata(CompletionWorker* w, String path, String* metadata, b32* too_large);

// An assembly type's source for a metadata answer; 0 when it cannot be
// read (its assembly changed or went away).
static b32 cpw_definition_source(CompletionWorker* w, CompletionDefinition* d) {
    const DotnetTypes* types = &w->types;
    u32 t = d->dotnet_type;
    if (t >= types->type_count || types->type_assembly[t] >= w->assemblies.count) return 0;
    String path = w->assemblies.paths[types->type_assembly[t]];
    String ns = dotnet_namespace(&w->namespaces, types->type_namespace[t]);
    String name = dotnet_name(types, types->type_name[t]);
    if (ns.len + 1 + name.len >= sizeof(d->full_name)) return 0;
    memcpy(d->full_name, ns.data, ns.len);
    u32 n = ns.len;
    if (n) d->full_name[n++] = '.';
    memcpy(d->full_name + n, name.data, name.len);
    d->full_len = n + name.len;
    d->full_name[d->full_len] = 0;
    d->namespace_len = ns.len;
    String metadata;
    b32 too_large = 0;
    b32 ok = cpw_read_metadata(w, path, &metadata, &too_large);
    DotnetSource source;
    memset(&source, 0, sizeof(source));
    source.text = w->definition_text;
    source.capacity = MIN((u32)DOTNET_SOURCE_BYTES, (u32)COMPLETION_DEFINITION_TEXT);
    String member = d->dotnet_member ? str_make(d->name, d->name_len) : str_make("", 0);
    ok = ok && dotnet_type_source(metadata, path, types->type_row[t], ns, name, member, &w->definition_scratch,
                                  &source);
    arena_reset(&w->dotnet_file);
    arena_reset(&w->dotnet_scratch);
    arena_reset(&w->definition_scratch);
    if (!ok) return 0;
    d->text = w->definition_text;
    d->text_len = source.length;
    d->line = source.line;
    d->column = source.column;
    d->truncated = source.truncated;
    return 1;
}

// A file answer carries the file's text (the worker read it to find the
// name's column), so the UI opens it without reading the disk. Text the
// editor would refuse to open carries none.
static void cpw_definition_file(CompletionWorker* w, SearchIndex* x, CompletionDefinition* d) {
    d->text = 0;
    d->text_len = 0;
    String text = cpl_read_file(&w->files, x, d->file);
    if (!text.len || text.len > COMPLETION_DEFINITION_TEXT || memchr(text.data, 0, text.len) ||
        !text_valid_utf8((const u8*)text.data, text.len)) {
        return;
    }
    memcpy(w->definition_text, text.data, text.len);
    d->text = w->definition_text;
    d->text_len = text.len;
}

// Go To Definition for text request `r`: answered now when found or when
// nothing more can come (the index is complete, the assemblies are read),
// else it waits and is looked for again (cpw_definition_retry).
static void cpw_definition(CompletionWorker* w, const CompletionRequest* r, SearchIndex* x) {
    CompletionResult* out = w->current;
    CompletionSource src = cpw_source(w, r);
    CompletionDefinition* d = &out->definition;
    b32 found = completion_definition(&w->session, x, &src, w->definition_symbols, d);
    // The session's analysis belongs to this request now, not to a list.
    w->analyzed = 0;
    if (found && d->kind == COMPLETION_DEFINITION_METADATA && !cpw_definition_source(w, d)) {
        found = 0;
        d->kind = COMPLETION_DEFINITION_NONE;
    }
    if (found && d->kind == COMPLETION_DEFINITION_FILE && x) cpw_definition_file(w, x, d);
    b32 indexing = x && atomic_load_u32(&x->state) == SEARCH_STATE_INDEXING;
    b32 assemblies = r->language == SOURCE_CSHARP && cpw_dotnet_pending(w);
    w->definition_ticks = platform_ticks();
    if (!found && (indexing || assemblies)) {
        w->definition_waiting = r->seq;
        return;
    }
    w->definition_waiting = 0;
    out->definition_seq = r->seq;
    w->definition_answered = 1;
}

// Looks again for a definition that waits: once the assemblies are read,
// and every CPW_DEFINITION_MS while the index grows. Returns 1 when it
// published an answer.
static b32 cpw_definition_retry(CompletionWorker* w) {
    if (!w->definition_waiting) return 0;
    const CompletionRequest* r = &w->requests[w->request_front];
    if (r->seq != w->definition_waiting) {
        w->definition_waiting = 0;
        return 0;
    }
    b32 assemblies = r->language == SOURCE_CSHARP && cpw_dotnet_pending(w);
    b32 due = platform_ticks_to_ms(platform_ticks() - w->definition_ticks) >= CPW_DEFINITION_MS;
    if (assemblies && !due) return 0;
    SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
    cpw_definition(w, r, x);
    cpw_leave(w);
    if (w->definition_waiting) return 0;
    w->current->seq = MAX(w->current->seq, w->seen);
    cpw_publish(w);
    return 1;
}

// Parameter info on an assembly type's method: its declarations, from the
// type's source as Go To Definition shows it. 0 when it cannot be read.
static b32 cpw_signature_metadata(CompletionWorker* w, CompletionSignature* sig) {
    const DotnetTypes* types = &w->types;
    u32 t = sig->dotnet_type - 1;
    if (!sig->dotnet_type || t >= types->type_count || types->type_assembly[t] >= w->assemblies.count) return 0;
    // Typing in the arguments asks again for the same method: read it once.
    if (w->signature_cached && w->signature_type == sig->dotnet_type && w->signature_name_len == sig->dotnet_name_len &&
        memcmp(w->signature_name, sig->dotnet_name, sig->dotnet_name_len) == 0) {
        return completion_signature_lines(sig, w->signature_lines, w->signature_cached);
    }
    w->signature_cached = 0;
    String path = w->assemblies.paths[types->type_assembly[t]];
    String ns = dotnet_namespace(&w->namespaces, types->type_namespace[t]);
    String name = dotnet_name(types, types->type_name[t]);
    String metadata = str_make("", 0);
    b32 too_large = 0;
    b32 ok = cpw_read_metadata(w, path, &metadata, &too_large);
    // The text a definition answer carried is the worker's only until the
    // next request, and this is one: its buffer is free.
    DotnetSource source;
    memset(&source, 0, sizeof(source));
    source.text = w->definition_text;
    source.capacity = MIN((u32)DOTNET_SOURCE_BYTES, (u32)COMPLETION_DEFINITION_TEXT);
    ok = ok && dotnet_type_source(metadata, path, types->type_row[t], ns, name,
                                  str_make(sig->dotnet_name, sig->dotnet_name_len), &w->definition_scratch, &source);
    arena_reset(&w->dotnet_file);
    arena_reset(&w->dotnet_scratch);
    arena_reset(&w->definition_scratch);
    if (!ok || !completion_signature_metadata(sig, str_make(source.text, source.length), w->signature_lines)) return 0;
    w->signature_cached = sig->overloads;
    w->signature_type = sig->dotnet_type;
    w->signature_name_len = sig->dotnet_name_len;
    memcpy(w->signature_name, sig->dotnet_name, sig->dotnet_name_len);
    return 1;
}

static void cpw_text(CompletionWorker* w, const CompletionRequest* r) {
    CompletionResult* out = w->current;
    CompletionSource src = cpw_source(w, r);
    // The .NET assemblies are read once C# is edited.
    if (r->language == SOURCE_CSHARP) atomic_store_u32(&w->dotnet_wanted, 1);
    SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
    // Go To Definition works in the session: it asks for nothing else.
    b32 definition = (r->flags & COMPLETION_REQUEST_DEFINITION) != 0;
    if ((r->flags & COMPLETION_REQUEST_LIST) && !definition) {
        if (r->refine_base && r->refine_base == w->analyzed) completion_refine(&w->session, x, &src);
        else completion_begin(&w->session, x, &src);
        w->analyzed = r->seq;
        w->scanning = !completion_step(&w->session, CPW_BUDGET);
        cpw_fill_list(w, r->seq);
    } else {
        // The session's text is gone with the request it came with.
        w->analyzed = 0;
        w->scanning = 0;
        out->list_seq = 0;
        out->count = 0;
        out->active = 0;
        out->searching = 0;
    }
    out->signature_seq = 0;
    b32 signature_metadata = 0;
    if ((r->flags & COMPLETION_REQUEST_SIGNATURE) && !definition) {
        if (completion_signature(x, &src, &w->scratch, &out->signature)) out->signature_seq = r->seq;
        else signature_metadata = out->signature.dotnet_type != 0;
    }
    out->explicit_seq = 0;
    if ((r->flags & COMPLETION_REQUEST_EXPLICIT_TYPE) && !definition) {
        // Answered whether or not the type is known: the view says which.
        completion_explicit_type(x, &src, &w->scratch, &out->explicit_type);
        out->explicit_seq = r->seq;
    }
    out->definition_seq = 0;
    w->definition_waiting = 0;
    if (definition) cpw_definition(w, r, x);
    cpw_leave(w);
    // An assembly method's overloads are read from its assembly, with the index let go.
    if (signature_metadata && cpw_signature_metadata(w, &out->signature)) out->signature_seq = r->seq;
    out->described = 0;
    out->description_len = 0;
}

static void cpw_side(CompletionWorker* w) {
    cpw_lock(&w->side_lock);
    u32 describe = w->describe_seq;
    CompletionItem item = w->describe_item;
    u32 overload_seq = w->overload_seq;
    u32 overload = w->overload;
    w->describe_seq = 0;
    w->overload_seq = 0;
    cpw_unlock(&w->side_lock);
    CompletionResult* out = w->current;
    const CompletionRequest* r = &w->requests[w->request_front];
    CompletionSource src = cpw_source(w, r);
    if (describe) {
        w->seen = MAX(w->seen, describe);
        out->described = describe;
        out->description_len = 0;
        out->description[0] = 0;
        if (out->list_seq && w->analyzed == out->list_seq) {
            // Index symbols are described only while the index may be read.
            SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
            SearchIndex* listed = w->session.index;
            w->session.index = x;
            out->description_len = completion_declaration(&w->session, &item, &src, out->description,
                                                          sizeof(out->description));
            w->session.index = listed;
            cpw_leave(w);
        }
    }
    if (overload_seq) {
        w->seen = MAX(w->seen, overload_seq);
        if (out->signature_seq && out->signature.overloads) {
            SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
            if (x || out->signature.document || out->signature.metadata) {
                s32 delta = (s32)(overload % out->signature.overloads) - (s32)out->signature.overload;
                completion_signature_select(x, &src, &out->signature, delta);
            }
            cpw_leave(w);
        }
    }
}

// More of the index for the list. Returns 1 when something was scanned.
static b32 cpw_scan(CompletionWorker* w) {
    if (!w->session.index || !search_read_begin(w->index)) {
        // The index is being replaced: the list stays as it is.
        w->scanning = 0;
        w->current->searching = 0;
        return 0;
    }
    u32 before = w->session.scan_next;
    u32 version = w->session.version;
    b32 done = completion_step(&w->session, CPW_BUDGET);
    b32 moved = w->session.scan_next != before;
    search_read_end(w->index);
    w->scanning = !done;
    if (w->session.version != version || done) cpw_fill_list(w, w->current->list_seq);
    w->current->searching = w->scanning;
    return moved || done;
}

// The namespaces changed: a using directive's list is gathered again (its
// index part is scanned again) and published, at most every
// CPW_PUBLISH_MS while assemblies are still being read.
static void cpw_namespaces_changed(CompletionWorker* w) {
    CompletionSession* s = &w->session;
    CompletionResult* out = w->current;
    if (!s->active || !w->analyzed || out->list_seq != w->analyzed) return;
    if (s->using_namespace) {
        cpl_reset(s);
        cpl_gather(s);
        cpl_sort(s);
        w->scanning = !s->scan_done;
    } else if (s->source.language == SOURCE_CSHARP) {
        // Other C# lists gain the new types and members (the rest of the
        // list stays: the next keystroke gathers it anew).
        cpl_add_dotnet_items(s);
        cpl_sort(s);
    } else {
        return;
    }
    cpw_fill_list(w, out->list_seq);
    if (!cpw_dotnet_pending(w) || platform_ticks_to_ms(platform_ticks() - w->published_ticks) >= CPW_PUBLISH_MS) {
        cpw_publish(w);
    }
}

// Hands the editor what it colors: built whole from the namespaces and
// types into the back buffer, then swapped in as the newest.
static void cpw_publish_colors(CompletionWorker* w) {
    DotnetColors* c = &w->colors[w->colors_back];
    dotnet_colors_build(c, &w->namespaces, &w->types, w->colors_scratch);
    w->colors_truncated = c->truncated;
    w->colors_back = cpw_swap_in(&w->colors_middle, w->colors_back);
    w->colors_stale = 0;
    atomic_store_u32(&w->colors_published, w->colors_published + 1);
    if (w->notify) w->notify(w->notify_user);
}

// Reads an assembly's metadata into dotnet_file: its headers, its CLI
// header, then only its metadata (not the code and resources around it).
static b32 cpw_read_metadata(CompletionWorker* w, String path, String* metadata_out, b32* too_large) {
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    if (!platform_file_open_read(&w->dotnet_scratch, path, &file, &info)) return 0;
    u32 head_size = (u32)MIN(info.size, (u64)DOTNET_HEAD_BYTES);
    char* head = (char*)arena_push(&w->dotnet_file, head_size + DOTNET_CLI_BYTES, 8);
    char* cli = head ? head + head_size : 0;
    u32 cli_at = 0, metadata_at = 0, metadata_size = 0;
    String h = str_make(head, head_size);
    b32 ok = head && platform_file_read(&file, head, head_size) && dotnet_assembly_cli(h, info.size, &cli_at) &&
             platform_file_read_at(&file, cli_at, cli, DOTNET_CLI_BYTES) &&
             dotnet_assembly_metadata(h, str_make(cli, DOTNET_CLI_BYTES), info.size, &metadata_at, &metadata_size);
    *too_large = ok && metadata_size > DOTNET_METADATA_BYTES;
    ok = ok && !*too_large;
    char* metadata = ok ? (char*)arena_push(&w->dotnet_file, metadata_size, 8) : 0;
    ok = metadata && platform_file_read_at(&file, metadata_at, metadata, metadata_size);
    platform_file_close(&file);
    *metadata_out = ok ? str_make(metadata, metadata_size) : str_make("", 0);
    return ok;
}

// Reads an assembly's namespaces, types and members; its types record
// `assembly`, its index in w->assemblies.
static b32 cpw_read_assembly(CompletionWorker* w, String path, u32 assembly, b32* too_large) {
    String metadata;
    if (!cpw_read_metadata(w, path, &metadata, too_large)) return 0;
    w->types.assembly = assembly;
    return dotnet_read_metadata(metadata, &w->namespaces, &w->types);
}

// One piece of the .NET work: take a new spec and find its assemblies, or
// read the next assembly. Returns 0 when there was nothing to do.
static b32 cpw_dotnet_step(CompletionWorker* w) {
    if (!cpw_dotnet_pending(w)) return 0;
    u32 before = w->namespaces.count;
    u32 types_before = w->types.type_count + w->types.member_count;
    u32 seq = atomic_load_u32(&w->spec_seq);
    if (seq != w->spec_taken) {
        cpw_lock(&w->side_lock);
        seq = w->spec_seq;
        memcpy(w->spec, w->spec_posted, w->spec_posted_len);
        w->spec_len = w->spec_posted_len;
        w->spec_truncated = w->spec_posted_truncated;
        cpw_unlock(&w->side_lock);
        w->spec_taken = seq;
        w->signature_cached = 0;   // its types may be numbered anew
        if (!w->dotnet_rooted) {
            dotnet_default_roots(&w->dotnet_paths, &w->dotnet_scratch, &w->dotnet_roots);
            w->paths_base = arena_mark(&w->dotnet_paths);
            w->dotnet_rooted = 1;
        }
        // The same files keep the namespaces read from them.
        u64 previous = w->assemblies.hash;
        u32 previous_count = w->assemblies.count;
        arena_restore(w->paths_base);
        dotnet_resolve(&w->dotnet_paths, &w->dotnet_scratch, str_make(w->spec, w->spec_len), &w->dotnet_roots,
                       &w->assemblies);
        arena_reset(&w->dotnet_scratch);
        if (w->assemblies.hash != previous || w->assemblies.count != previous_count || !previous_count) {
            dotnet_namespaces_clear(&w->namespaces);
            dotnet_types_clear(&w->types);
            w->colors_stale = 1;
            w->assembly_next = 0;
            w->assemblies_read = 0;
            w->assemblies_skipped = 0;
            w->assemblies_too_large = 0;
        }
    } else if (w->assembly_next < w->assemblies.count) {
        u32 assembly = w->assembly_next++;
        b32 too_large = 0;
        b32 ok = cpw_read_assembly(w, w->assemblies.paths[assembly], assembly, &too_large);
        if (ok) ++w->assemblies_read;
        else ++w->assemblies_skipped;
        if (too_large) ++w->assemblies_too_large;
        arena_reset(&w->dotnet_file);
        arena_reset(&w->dotnet_scratch);
    }
    b32 finished = w->assembly_next >= w->assemblies.count && w->spec_taken == atomic_load_u32(&w->spec_seq);
    if (finished) atomic_store_u32(&w->spec_done, w->spec_taken);
    // The editor colors with all of them once they are read (not piece by
    // piece: a reload that reads them again does not flicker); a list
    // showing gets the new namespaces and types, and stops searching at
    // the end.
    b32 grew = w->namespaces.count != before || w->types.type_count + w->types.member_count != types_before;
    if (grew) w->colors_stale = 1;
    if (finished && w->colors_stale) cpw_publish_colors(w);
    if (grew || finished) cpw_namespaces_changed(w);
    if (finished) atomic_store_u32(&w->spec_published, w->spec_taken);
    return 1;
}

static void cpw_thread(void* data) {
    CompletionWorker* w = (CompletionWorker*)data;
    for (;;) {
        if (atomic_load_u32(&w->shutdown)) return;
        b32 changed = 0;
        if (cpw_swap_out(&w->request_middle, &w->request_front)) {
            const CompletionRequest* r = &w->requests[w->request_front];
            w->seen = MAX(w->seen, r->seq);
            w->current->seq = r->seq;
            cpw_text(w, r);
            changed = 1;
        }
        if (atomic_load_u32(&w->describe_seq) || atomic_load_u32(&w->overload_seq)) {
            cpw_side(w);
            w->current->seq = MAX(w->current->seq, w->seen);
            changed = 1;
        }
        if (changed) {
            cpw_publish(w);
            continue;
        }
        // .NET assemblies are read one at a time, between index slices.
        b32 worked = cpw_dotnet_step(w);
        if (cpw_definition_retry(w)) continue;
        if (w->definition_waiting) {
            // The answer waits for the index or the assemblies.
            if (!worked && !w->scanning) platform_sleep_ms(CPW_IDLE_MS);
            if (!w->scanning) continue;
        }
        if (w->scanning) {
            b32 moved = cpw_scan(w);
            if (!w->scanning || platform_ticks_to_ms(platform_ticks() - w->published_ticks) >= CPW_PUBLISH_MS) {
                cpw_publish(w);
            }
            if (!moved && !worked && w->scanning) platform_sleep_ms(CPW_IDLE_MS);
            continue;
        }
        atomic_store_u32(&w->answered, w->seen);
        if (worked || atomic_load_u32(&w->posted) != w->seen) continue;
        platform_semaphore_wait(&w->wake);
    }
}

#define CPW_DOTNET_PATHS KB(384)    // the assemblies' paths (and the roots)
#define CPW_DOTNET_SCRATCH KB(320)  // directory listings, the package queue, a .nuspec, path conversion
#define CPW_DOTNET_FILE (DOTNET_METADATA_BYTES + DOTNET_HEAD_BYTES + 256) // an assembly's headers and metadata

static u64 cpw_dotnet_memory_required(void) {
    return 2 * (DOTNET_SPEC_CAPACITY + 64) + dotnet_namespaces_memory_required() + dotnet_types_memory_required() +
           CPW_DOTNET_PATHS + CPW_DOTNET_SCRATCH + CPW_DOTNET_FILE + 3 * 64 +
           COMPLETION_BUFFERS * dotnet_colors_memory_required() + DOTNET_COLOR_SCRATCH + 64;
}

#define CPW_DEFINITION_SCRATCH (DOTNET_SOURCE_BYTES + KB(4))

static u64 cpw_definition_memory_required(void) {
    return (u64)COMPLETION_DEFINITION_SYMBOLS * sizeof(ScannedSymbol) + COMPLETION_DEFINITION_TEXT + CPW_DEFINITION_SCRATCH +
           COMPLETION_METADATA_LINES + 4 * 64;
}

u64 completion_worker_memory_required(u32 text_capacity) {
    return COMPLETION_BUFFERS * ((u64)text_capacity + 64) + (COMPLETION_BUFFERS + 1) * (sizeof(CompletionResult) + 64) +
           completion_files_memory_required() + cpw_dotnet_memory_required() + cpw_definition_memory_required() + 64;
}

static b32 cpw_dotnet_init(CompletionWorker* w, Arena* arena) {
    w->spec_posted = (char*)arena_push(arena, DOTNET_SPEC_CAPACITY, 64);
    w->spec = (char*)arena_push(arena, DOTNET_SPEC_CAPACITY, 64);
    void* paths = arena_push(arena, CPW_DOTNET_PATHS, 64);
    void* scratch = arena_push(arena, CPW_DOTNET_SCRATCH, 64);
    void* file = arena_push(arena, CPW_DOTNET_FILE, 64);
    if (!w->spec_posted || !w->spec || !paths || !scratch || !file) return 0;
    arena_init(&w->dotnet_paths, paths, CPW_DOTNET_PATHS, "completion .NET paths");
    arena_init(&w->dotnet_scratch, scratch, CPW_DOTNET_SCRATCH, "completion .NET scratch");
    arena_init(&w->dotnet_file, file, CPW_DOTNET_FILE, "completion .NET assembly");
    for (u32 i = 0; i < COMPLETION_BUFFERS; ++i) {
        if (!dotnet_colors_init(&w->colors[i], arena)) return 0;
    }
    w->colors_scratch = (u32*)arena_push(arena, DOTNET_COLOR_SCRATCH, 64);
    return w->colors_scratch && dotnet_namespaces_init(&w->namespaces, arena) && dotnet_types_init(&w->types, arena);
}

b32 completion_worker_init(CompletionWorker* w, Arena* arena, SearchIndex* index, u32 text_capacity,
                           void (*notify)(void* user), void (*definition_notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    w->index = index && index->initialized ? index : 0;
    w->notify = notify;
    w->definition_notify = definition_notify;
    w->notify_user = user;
    w->text_capacity = text_capacity;
    for (u32 i = 0; i < COMPLETION_BUFFERS; ++i) {
        w->requests[i].text = (char*)arena_push(arena, text_capacity, 64);
        if (!w->requests[i].text) return 0;
    }
    w->results = (CompletionResult*)arena_push_zero(arena, COMPLETION_BUFFERS * sizeof(CompletionResult), 64);
    w->current = (CompletionResult*)arena_push_zero(arena, sizeof(CompletionResult), 64);
    if (!w->results || !w->current || !completion_files_init(&w->files, arena) || !cpw_dotnet_init(w, arena)) {
        return 0;
    }
    w->definition_symbols = (ScannedSymbol*)arena_push(arena, (u64)COMPLETION_DEFINITION_SYMBOLS * sizeof(ScannedSymbol), 64);
    w->definition_text = (char*)arena_push(arena, COMPLETION_DEFINITION_TEXT, 64);
    void* definition_scratch = arena_push(arena, CPW_DEFINITION_SCRATCH, 64);
    w->signature_lines = (char*)arena_push(arena, COMPLETION_METADATA_LINES, 64);
    if (!w->definition_symbols || !w->definition_text || !definition_scratch || !w->signature_lines) return 0;
    arena_init(&w->definition_scratch, definition_scratch, CPW_DEFINITION_SCRATCH, "completion definition scratch");
    w->request_back = 0;
    w->request_middle = 1;
    w->request_front = 2;
    w->result_back = 0;
    w->result_middle = 1;
    w->result_front = 2;
    w->colors_back = 0;
    w->colors_middle = 1;
    w->colors_front = 2;
    if (!platform_semaphore_init(&w->wake)) return 0;
    return platform_thread_start(&w->thread, cpw_thread, w);
}

void completion_worker_shutdown(CompletionWorker* w) {
    if (!w->thread.handle) return;
    atomic_store_u32(&w->shutdown, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->thread.handle = 0;
}

CompletionRequest* completion_worker_request(CompletionWorker* w) {
    return &w->requests[w->request_back];
}

u32 completion_worker_post(CompletionWorker* w) {
    CompletionRequest* r = &w->requests[w->request_back];
    r->seq = ++w->next_seq;
    r->length = MIN(r->length, w->text_capacity);
    r->caret = MIN(r->caret, r->length);
    w->request_back = cpw_swap_in(&w->request_middle, w->request_back);
    atomic_store_u32(&w->posted, r->seq);
    platform_semaphore_signal(&w->wake, 1);
    return r->seq;
}

u32 completion_worker_describe(CompletionWorker* w, const CompletionItem* item) {
    u32 seq = ++w->next_seq;
    cpw_lock(&w->side_lock);
    w->describe_item = *item;
    w->describe_seq = seq;
    cpw_unlock(&w->side_lock);
    atomic_store_u32(&w->posted, seq);
    platform_semaphore_signal(&w->wake, 1);
    return seq;
}

void completion_worker_references(CompletionWorker* w, String spec, b32 truncated) {
    if (!w->spec_posted) return;
    // A spec too long for the buffer keeps its whole lines.
    if (spec.len >= DOTNET_SPEC_CAPACITY) {
        truncated = 1;
        spec.len = DOTNET_SPEC_CAPACITY - 1;
        while (spec.len && spec.data[spec.len - 1] != '\n') --spec.len;
    }
    cpw_lock(&w->side_lock);
    memcpy(w->spec_posted, spec.data, spec.len);
    w->spec_posted_len = spec.len;
    w->spec_posted_truncated = truncated;
    w->spec_seq = w->spec_seq + 1;
    cpw_unlock(&w->side_lock);
    platform_semaphore_signal(&w->wake, 1);
}

u32 completion_worker_overload(CompletionWorker* w, u32 overload) {
    u32 seq = ++w->next_seq;
    cpw_lock(&w->side_lock);
    w->overload = overload;
    w->overload_seq = seq;
    cpw_unlock(&w->side_lock);
    atomic_store_u32(&w->posted, seq);
    platform_semaphore_signal(&w->wake, 1);
    return seq;
}

const CompletionResult* completion_worker_take(CompletionWorker* w) {
    if (!cpw_swap_out(&w->result_middle, &w->result_front)) return 0;
    return &w->results[w->result_front];
}

void completion_worker_want_dotnet(CompletionWorker* w) {
    if (atomic_load_u32(&w->dotnet_wanted)) return;
    atomic_store_u32(&w->dotnet_wanted, 1);
    platform_semaphore_signal(&w->wake, 1);
}

const DotnetColors* completion_worker_colors(CompletionWorker* w) {
    if (!w->colors_scratch || !cpw_swap_out(&w->colors_middle, &w->colors_front)) return 0;
    return &w->colors[w->colors_front];
}

b32 completion_worker_busy(CompletionWorker* w) {
    return atomic_load_u32(&w->posted) != atomic_load_u32(&w->answered);
}

void completion_worker_wait(CompletionWorker* w) {
    while (completion_worker_busy(w) ||
           (atomic_load_u32(&w->dotnet_wanted) && atomic_load_u32(&w->spec_seq) != atomic_load_u32(&w->spec_published))) {
        platform_sleep_ms(1);
    }
}
