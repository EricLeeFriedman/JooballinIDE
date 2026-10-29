// completion.cpp - code completion and parameter info (see completion.h).
#include "completion.h"
#include "platform.h"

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
    // Initials: each character at the next word start ("gad" in gpu_active_document).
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

// The rest, one part per file. Each part is compiled here, in this
// translation unit, in this order: a part may use anything defined above
// it or in the parts before it.
#include "completion_analysis.cpp"
#include "completion_index.cpp"
#include "completion_items.cpp"
#include "completion_dotnet.cpp"
#include "completion_signatures.cpp"
#include "completion_worker.cpp"
