#include "code/syntax.h"

SyntaxLanguage syntax_language_from_path(String path) {
    SourceLanguage source = source_language_from_path(path);
    if (source == SOURCE_C_FAMILY) return SYNTAX_LANG_C;
    if (source == SOURCE_CSHARP) return SYNTAX_LANG_CSHARP;
    String ext = path_extension(path);
    if (str_eq_nocase(ext, STR(".go"))) return SYNTAX_LANG_GO;
    const char* script[] = { ".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".java", ".rs" };
    for (u32 i = 0; i < ARRAY_COUNT(script); ++i)
        if (str_eq_nocase(ext, str_cstr(script[i]))) return SYNTAX_LANG_SCRIPT;
    if (str_eq_nocase(ext, STR(".py")) || str_eq_nocase(ext, STR(".pyw")) ||
        str_eq_nocase(ext, STR(".pyi"))) return SYNTAX_LANG_PYTHON;
    if (str_eq_nocase(ext, STR(".json"))) return SYNTAX_LANG_JSON;
    if (str_eq_nocase(ext, STR(".diff")) || str_eq_nocase(ext, STR(".patch"))) return SYNTAX_LANG_DIFF;
    const char* markup[] = { ".xml", ".html", ".htm", ".xhtml", ".svg", ".xaml", ".config",
                             ".csproj", ".vbproj", ".fsproj", ".vcxproj", ".props", ".targets",
                             ".slnx", ".filters", ".resx", ".manifest", ".nuspec" };
    for (u32 i = 0; i < ARRAY_COUNT(markup); ++i)
        if (str_eq_nocase(ext, str_cstr(markup[i]))) return SYNTAX_LANG_MARKUP;
    return SYNTAX_LANG_PLAIN;
}

static b32 syntax_digit(wchar_t c) {
    return c >= L'0' && c <= L'9';
}

b32 syntax_identifier_start(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
           c == L'_' || (u32)c >= 0x80;
}

b32 syntax_identifier_continue(wchar_t c) {
    return syntax_identifier_start(c) || syntax_digit(c);
}

static b32 syntax_space(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' ||
           c == L'\v' || c == L'\f';
}

struct SyntaxWord {
    u32 length;
    u32 first;
    const char* text;
};

#define SYNTAX_WORD(word) { (u32)(sizeof(#word) - 1), (u32)(u8)(#word)[0], #word }

static b32 syntax_word(const wchar_t* text, u32 length, const SyntaxWord* words, u32 count) {
    if (!length) return 0;
    u32 first = (u32)text[0];
    for (u32 i = 0; i < count; ++i) {
        if (words[i].length != length || words[i].first != first) continue;
        u32 j = 1;
        while (j < length && text[j] == (wchar_t)(u8)words[i].text[j]) ++j;
        if (j == length) return 1;
    }
    return 0;
}

static SyntaxKind syntax_identifier_kind(const wchar_t* text, u32 length, SyntaxLanguage language) {
    if (language == SYNTAX_LANG_PYTHON) {
        static const SyntaxWord keywords[] = {
            SYNTAX_WORD(False), SYNTAX_WORD(None), SYNTAX_WORD(True), SYNTAX_WORD(and),
            SYNTAX_WORD(as), SYNTAX_WORD(assert), SYNTAX_WORD(async), SYNTAX_WORD(await),
            SYNTAX_WORD(break), SYNTAX_WORD(case), SYNTAX_WORD(class), SYNTAX_WORD(continue),
            SYNTAX_WORD(def), SYNTAX_WORD(del), SYNTAX_WORD(elif), SYNTAX_WORD(else),
            SYNTAX_WORD(except), SYNTAX_WORD(finally), SYNTAX_WORD(for), SYNTAX_WORD(from),
            SYNTAX_WORD(global), SYNTAX_WORD(if), SYNTAX_WORD(import), SYNTAX_WORD(in),
            SYNTAX_WORD(is), SYNTAX_WORD(lambda), SYNTAX_WORD(match), SYNTAX_WORD(nonlocal),
            SYNTAX_WORD(not), SYNTAX_WORD(or), SYNTAX_WORD(pass), SYNTAX_WORD(raise),
            SYNTAX_WORD(return), SYNTAX_WORD(try), SYNTAX_WORD(while), SYNTAX_WORD(with),
            SYNTAX_WORD(yield),
        };
        if (syntax_word(text, length, keywords, ARRAY_COUNT(keywords))) return SYNTAX_KEYWORD;
    } else if (language == SYNTAX_LANG_SCRIPT || language == SYNTAX_LANG_GO) {
        static const SyntaxWord types[] = {
            SYNTAX_WORD(boolean), SYNTAX_WORD(bool), SYNTAX_WORD(byte), SYNTAX_WORD(char),
            SYNTAX_WORD(double), SYNTAX_WORD(float), SYNTAX_WORD(int), SYNTAX_WORD(long),
            SYNTAX_WORD(short), SYNTAX_WORD(string), SYNTAX_WORD(number), SYNTAX_WORD(bigint),
            SYNTAX_WORD(symbol), SYNTAX_WORD(void), SYNTAX_WORD(never), SYNTAX_WORD(unknown),
            SYNTAX_WORD(any), SYNTAX_WORD(i8), SYNTAX_WORD(i16), SYNTAX_WORD(i32),
            SYNTAX_WORD(i64), SYNTAX_WORD(i128), SYNTAX_WORD(isize), SYNTAX_WORD(u8),
            SYNTAX_WORD(u16), SYNTAX_WORD(u32), SYNTAX_WORD(u64), SYNTAX_WORD(u128),
            SYNTAX_WORD(usize), SYNTAX_WORD(f32), SYNTAX_WORD(f64),
        };
        static const SyntaxWord keywords[] = {
            SYNTAX_WORD(abstract), SYNTAX_WORD(as), SYNTAX_WORD(async), SYNTAX_WORD(await),
            SYNTAX_WORD(break), SYNTAX_WORD(case), SYNTAX_WORD(catch), SYNTAX_WORD(chan),
            SYNTAX_WORD(class), SYNTAX_WORD(const), SYNTAX_WORD(continue), SYNTAX_WORD(crate),
            SYNTAX_WORD(debugger), SYNTAX_WORD(default), SYNTAX_WORD(defer), SYNTAX_WORD(delete),
            SYNTAX_WORD(do), SYNTAX_WORD(dyn), SYNTAX_WORD(else), SYNTAX_WORD(enum),
            SYNTAX_WORD(export), SYNTAX_WORD(extends), SYNTAX_WORD(extern), SYNTAX_WORD(false),
            SYNTAX_WORD(final), SYNTAX_WORD(finally), SYNTAX_WORD(fn), SYNTAX_WORD(for),
            SYNTAX_WORD(from), SYNTAX_WORD(func), SYNTAX_WORD(function), SYNTAX_WORD(go),
            SYNTAX_WORD(goto), SYNTAX_WORD(if), SYNTAX_WORD(impl), SYNTAX_WORD(implements),
            SYNTAX_WORD(import), SYNTAX_WORD(in), SYNTAX_WORD(instanceof), SYNTAX_WORD(interface),
            SYNTAX_WORD(let), SYNTAX_WORD(map), SYNTAX_WORD(match), SYNTAX_WORD(mod),
            SYNTAX_WORD(move), SYNTAX_WORD(mut), SYNTAX_WORD(native), SYNTAX_WORD(new),
            SYNTAX_WORD(null), SYNTAX_WORD(of), SYNTAX_WORD(package), SYNTAX_WORD(private),
            SYNTAX_WORD(protected), SYNTAX_WORD(pub), SYNTAX_WORD(public), SYNTAX_WORD(range),
            SYNTAX_WORD(record), SYNTAX_WORD(ref), SYNTAX_WORD(return), SYNTAX_WORD(select),
            SYNTAX_WORD(self), SYNTAX_WORD(Self), SYNTAX_WORD(static), SYNTAX_WORD(strictfp),
            SYNTAX_WORD(struct), SYNTAX_WORD(super), SYNTAX_WORD(switch), SYNTAX_WORD(synchronized),
            SYNTAX_WORD(this), SYNTAX_WORD(throw), SYNTAX_WORD(throws), SYNTAX_WORD(trait),
            SYNTAX_WORD(transient), SYNTAX_WORD(true), SYNTAX_WORD(try), SYNTAX_WORD(type),
            SYNTAX_WORD(typeof), SYNTAX_WORD(undefined), SYNTAX_WORD(unsafe), SYNTAX_WORD(use),
            SYNTAX_WORD(var), SYNTAX_WORD(virtual), SYNTAX_WORD(volatile), SYNTAX_WORD(while),
            SYNTAX_WORD(with), SYNTAX_WORD(yield),
        };
        if (syntax_word(text, length, types, ARRAY_COUNT(types))) return SYNTAX_TYPE;
        if (syntax_word(text, length, keywords, ARRAY_COUNT(keywords))) return SYNTAX_KEYWORD;
    } else if (language == SYNTAX_LANG_CSHARP) {
        static const SyntaxWord types[] = {
            SYNTAX_WORD(bool), SYNTAX_WORD(byte), SYNTAX_WORD(char), SYNTAX_WORD(decimal),
            SYNTAX_WORD(double), SYNTAX_WORD(float), SYNTAX_WORD(int), SYNTAX_WORD(long),
            SYNTAX_WORD(object), SYNTAX_WORD(sbyte), SYNTAX_WORD(short), SYNTAX_WORD(string),
            SYNTAX_WORD(uint), SYNTAX_WORD(ulong), SYNTAX_WORD(ushort), SYNTAX_WORD(void),
            SYNTAX_WORD(nint), SYNTAX_WORD(nuint), SYNTAX_WORD(dynamic),
        };
        static const SyntaxWord keywords[] = {
            SYNTAX_WORD(abstract), SYNTAX_WORD(as), SYNTAX_WORD(base), SYNTAX_WORD(break),
            SYNTAX_WORD(case), SYNTAX_WORD(catch), SYNTAX_WORD(checked), SYNTAX_WORD(class),
            SYNTAX_WORD(const), SYNTAX_WORD(continue), SYNTAX_WORD(default), SYNTAX_WORD(delegate),
            SYNTAX_WORD(do), SYNTAX_WORD(else), SYNTAX_WORD(enum), SYNTAX_WORD(event),
            SYNTAX_WORD(explicit), SYNTAX_WORD(extern), SYNTAX_WORD(false), SYNTAX_WORD(finally),
            SYNTAX_WORD(fixed), SYNTAX_WORD(for), SYNTAX_WORD(foreach), SYNTAX_WORD(goto),
            SYNTAX_WORD(if), SYNTAX_WORD(implicit), SYNTAX_WORD(in), SYNTAX_WORD(interface),
            SYNTAX_WORD(internal), SYNTAX_WORD(is), SYNTAX_WORD(lock), SYNTAX_WORD(namespace),
            SYNTAX_WORD(new), SYNTAX_WORD(null), SYNTAX_WORD(operator), SYNTAX_WORD(out),
            SYNTAX_WORD(override), SYNTAX_WORD(params), SYNTAX_WORD(private), SYNTAX_WORD(protected),
            SYNTAX_WORD(public), SYNTAX_WORD(readonly), SYNTAX_WORD(ref), SYNTAX_WORD(return),
            SYNTAX_WORD(sealed), SYNTAX_WORD(sizeof), SYNTAX_WORD(stackalloc), SYNTAX_WORD(static),
            SYNTAX_WORD(struct), SYNTAX_WORD(switch), SYNTAX_WORD(this), SYNTAX_WORD(throw),
            SYNTAX_WORD(true), SYNTAX_WORD(try), SYNTAX_WORD(typeof), SYNTAX_WORD(unchecked),
            SYNTAX_WORD(unsafe), SYNTAX_WORD(using), SYNTAX_WORD(virtual), SYNTAX_WORD(volatile),
            SYNTAX_WORD(while), SYNTAX_WORD(add), SYNTAX_WORD(alias), SYNTAX_WORD(and),
            SYNTAX_WORD(ascending), SYNTAX_WORD(async), SYNTAX_WORD(await), SYNTAX_WORD(by),
            SYNTAX_WORD(descending), SYNTAX_WORD(equals), SYNTAX_WORD(file), SYNTAX_WORD(from),
            SYNTAX_WORD(get), SYNTAX_WORD(global), SYNTAX_WORD(group), SYNTAX_WORD(init),
            SYNTAX_WORD(into), SYNTAX_WORD(join), SYNTAX_WORD(let), SYNTAX_WORD(managed),
            SYNTAX_WORD(nameof), SYNTAX_WORD(not), SYNTAX_WORD(notnull), SYNTAX_WORD(on),
            SYNTAX_WORD(or), SYNTAX_WORD(orderby), SYNTAX_WORD(partial), SYNTAX_WORD(record),
            SYNTAX_WORD(remove), SYNTAX_WORD(required), SYNTAX_WORD(scoped), SYNTAX_WORD(select),
            SYNTAX_WORD(set), SYNTAX_WORD(unmanaged), SYNTAX_WORD(value), SYNTAX_WORD(var),
            SYNTAX_WORD(when), SYNTAX_WORD(where), SYNTAX_WORD(with), SYNTAX_WORD(yield),
        };
        if (syntax_word(text, length, types, ARRAY_COUNT(types))) return SYNTAX_TYPE;
        if (syntax_word(text, length, keywords, ARRAY_COUNT(keywords))) return SYNTAX_KEYWORD;
    } else if (language == SYNTAX_LANG_C) {
        static const SyntaxWord types[] = {
            SYNTAX_WORD(bool), SYNTAX_WORD(char), SYNTAX_WORD(char8_t), SYNTAX_WORD(char16_t),
            SYNTAX_WORD(char32_t), SYNTAX_WORD(double), SYNTAX_WORD(float), SYNTAX_WORD(int),
            SYNTAX_WORD(long), SYNTAX_WORD(short), SYNTAX_WORD(signed), SYNTAX_WORD(unsigned),
            SYNTAX_WORD(void), SYNTAX_WORD(wchar_t), SYNTAX_WORD(_Bool), SYNTAX_WORD(_Complex),
            SYNTAX_WORD(_Imaginary),
        };
        static const SyntaxWord keywords[] = {
            SYNTAX_WORD(alignas), SYNTAX_WORD(alignof), SYNTAX_WORD(and), SYNTAX_WORD(and_eq),
            SYNTAX_WORD(asm), SYNTAX_WORD(auto), SYNTAX_WORD(bitand), SYNTAX_WORD(bitor),
            SYNTAX_WORD(break), SYNTAX_WORD(case), SYNTAX_WORD(catch), SYNTAX_WORD(class),
            SYNTAX_WORD(compl), SYNTAX_WORD(concept), SYNTAX_WORD(const), SYNTAX_WORD(consteval),
            SYNTAX_WORD(constexpr), SYNTAX_WORD(constinit), SYNTAX_WORD(const_cast), SYNTAX_WORD(continue),
            SYNTAX_WORD(co_await), SYNTAX_WORD(co_return), SYNTAX_WORD(co_yield), SYNTAX_WORD(decltype),
            SYNTAX_WORD(default), SYNTAX_WORD(delete), SYNTAX_WORD(do), SYNTAX_WORD(dynamic_cast),
            SYNTAX_WORD(else), SYNTAX_WORD(enum), SYNTAX_WORD(explicit), SYNTAX_WORD(export),
            SYNTAX_WORD(extern), SYNTAX_WORD(false), SYNTAX_WORD(for), SYNTAX_WORD(friend),
            SYNTAX_WORD(goto), SYNTAX_WORD(if), SYNTAX_WORD(inline), SYNTAX_WORD(mutable),
            SYNTAX_WORD(namespace), SYNTAX_WORD(new), SYNTAX_WORD(noexcept), SYNTAX_WORD(not),
            SYNTAX_WORD(not_eq), SYNTAX_WORD(nullptr), SYNTAX_WORD(operator), SYNTAX_WORD(or),
            SYNTAX_WORD(or_eq), SYNTAX_WORD(private), SYNTAX_WORD(protected), SYNTAX_WORD(public),
            SYNTAX_WORD(register), SYNTAX_WORD(reinterpret_cast), SYNTAX_WORD(requires), SYNTAX_WORD(restrict),
            SYNTAX_WORD(return), SYNTAX_WORD(sizeof), SYNTAX_WORD(static), SYNTAX_WORD(static_assert),
            SYNTAX_WORD(static_cast), SYNTAX_WORD(struct), SYNTAX_WORD(switch), SYNTAX_WORD(template),
            SYNTAX_WORD(this), SYNTAX_WORD(thread_local), SYNTAX_WORD(throw), SYNTAX_WORD(true),
            SYNTAX_WORD(try), SYNTAX_WORD(typedef), SYNTAX_WORD(typeid), SYNTAX_WORD(typename),
            SYNTAX_WORD(union), SYNTAX_WORD(using), SYNTAX_WORD(virtual), SYNTAX_WORD(volatile),
            SYNTAX_WORD(while), SYNTAX_WORD(xor), SYNTAX_WORD(xor_eq), SYNTAX_WORD(_Alignas),
            SYNTAX_WORD(_Alignof), SYNTAX_WORD(_Atomic), SYNTAX_WORD(_Generic), SYNTAX_WORD(_Noreturn),
            SYNTAX_WORD(_Static_assert), SYNTAX_WORD(_Thread_local),
        };
        if (syntax_word(text, length, types, ARRAY_COUNT(types))) return SYNTAX_TYPE;
        if (syntax_word(text, length, keywords, ARRAY_COUNT(keywords))) return SYNTAX_KEYWORD;
    }
    return SYNTAX_TEXT;
}

static b32 syntax_prefix(const wchar_t* text, u32 length, u32 start, const char* prefix) {
    u32 i = 0;
    while (prefix[i]) {
        if (i >= length - start || text[start + i] != (wchar_t)(u8)prefix[i]) return 0;
        ++i;
    }
    return 1;
}

// Returns the opening quote, or length when this is not a string prefix.
static u32 syntax_quote(const wchar_t* text, u32 length, u32 start,
                        SyntaxLanguage language, b32* raw, b32* verbatim) {
    *raw = 0;
    *verbatim = 0;
    if (text[start] == L'"' || text[start] == L'\'') return start;
    if ((language == SYNTAX_LANG_SCRIPT || language == SYNTAX_LANG_GO) &&
        text[start] == L'`') return start;
    if (language == SYNTAX_LANG_PYTHON) {
        u32 i = start;
        while (i < length && i - start < 2 &&
               (text[i] == L'r' || text[i] == L'R' || text[i] == L'f' || text[i] == L'F' ||
                text[i] == L'b' || text[i] == L'B' || text[i] == L'u' || text[i] == L'U')) ++i;
        if (i < length && (text[i] == L'"' || text[i] == L'\'')) return i;
    } else if (language == SYNTAX_LANG_CSHARP) {
        if (syntax_prefix(text, length, start, "@$\"") ||
            syntax_prefix(text, length, start, "$@\"")) {
            *verbatim = 1;
            return start + 2;
        }
        if (syntax_prefix(text, length, start, "@\"")) {
            *verbatim = 1;
            return start + 1;
        }
        if (syntax_prefix(text, length, start, "$\"")) return start + 1;
    } else if (language == SYNTAX_LANG_C) {
        u32 prefix = 0;
        if (syntax_prefix(text, length, start, "u8")) prefix = 2;
        else if (text[start] == L'u' || text[start] == L'U' || text[start] == L'L') prefix = 1;
        if (prefix < length - start && text[start + prefix] == L'R') {
            ++prefix;
            *raw = 1;
        }
        if (prefix < length - start &&
            (text[start + prefix] == L'"' || (!*raw && text[start + prefix] == L'\'')))
            return start + prefix;
    }
    return length;
}

static u32 syntax_string_end(const wchar_t* text, u32 length, u32 quote, b32 raw, b32 verbatim) {
    u32 i = quote + 1;
    if (raw) {
        u32 delimiter = i;
        while (i < length && i - delimiter <= 16 && text[i] != L'(') {
            if (syntax_space(text[i]) || text[i] == L')' || text[i] == L'\\') return quote + 1;
            ++i;
        }
        if (i == length) return length;
        if (i - delimiter > 16) return quote + 1;
        u32 delimiter_length = i - delimiter;
        ++i;
        while (i < length) {
            if (text[i] == L')' && length - i >= delimiter_length + 2) {
                u32 j = 0;
                while (j < delimiter_length && text[i + 1 + j] == text[delimiter + j]) ++j;
                if (j == delimiter_length && text[i + 1 + j] == L'"') return i + j + 2;
            }
            ++i;
        }
        return length;
    }
    while (i < length) {
        if (text[i] == text[quote]) {
            ++i;
            if (verbatim && i < length && text[i] == L'"') ++i;
            else return i;
        } else if (!verbatim && text[i] == L'\\') {
            ++i;
            if (i < length) {
                if (text[i] == L'\r' && length - i > 1 && text[i + 1] == L'\n') ++i;
                ++i;
            }
        } else {
            // Recover at a physical newline for incomplete ordinary literals.
            if (!verbatim && (text[i] == L'\r' || text[i] == L'\n')) return i;
            ++i;
        }
    }
    return length;
}

static u32 syntax_number_end(const wchar_t* text, u32 length, u32 start, SyntaxLanguage language) {
    u32 i = start;
    b32 hex = length - i > 1 && text[i] == L'0' && (text[i + 1] == L'x' || text[i + 1] == L'X');
    b32 binary = length - i > 1 && text[i] == L'0' && (text[i + 1] == L'b' || text[i + 1] == L'B');
    if (hex || binary) i += 2;
    while (i < length) {
        wchar_t c = text[i];
        if (syntax_digit(c) || (hex && ((c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F')))) {
            ++i;
        } else if ((c == L'\'' && language == SYNTAX_LANG_C) ||
                   (c == L'_' && language != SYNTAX_LANG_C)) {
            ++i;
        } else if (!binary && c == L'.' &&
                   (hex || length - i == 1 || !syntax_identifier_start(text[i + 1]))) {
            ++i;
        } else if ((!hex && !binary && (c == L'e' || c == L'E')) ||
                   (hex && (c == L'p' || c == L'P'))) {
            ++i;
            if (i < length && (text[i] == L'+' || text[i] == L'-')) ++i;
        } else break;
    }
    while (i < length && (text[i] == L'u' || text[i] == L'U' || text[i] == L'l' ||
           text[i] == L'L' || text[i] == L'f' || text[i] == L'F' ||
           (language == SYNTAX_LANG_CSHARP && (text[i] == L'm' || text[i] == L'M' ||
                                              text[i] == L'd' || text[i] == L'D')) ||
           (language == SYNTAX_LANG_PYTHON && (text[i] == L'j' || text[i] == L'J')))) ++i;
    return i;
}

static u32 syntax_multiline_string_end(const wchar_t* text, u32 length, u32 quote,
                                      u32 quote_count, b32 escapes) {
    u32 i = quote + quote_count;
    while (i < length) {
        if (escapes && text[i] == L'\\') {
            ++i;
            if (i < length) ++i;
            continue;
        }
        if (text[i] == text[quote] && length - i >= quote_count) {
            u32 j = 1;
            while (j < quote_count && text[i + j] == text[quote]) ++j;
            if (j == quote_count) return i + quote_count;
        }
        ++i;
    }
    return length;
}

static void syntax_json(const wchar_t* text, u32 length, u8* kinds) {
    u32 i = 0;
    while (i < length) {
        u32 start = i;
        SyntaxKind kind = SYNTAX_TEXT;
        if (text[i] == L'"') {
            i = syntax_string_end(text, length, i, 0, 0);
            kind = SYNTAX_STRING;
        } else if (syntax_digit(text[i]) ||
                   (text[i] == L'-' && length - i > 1 && syntax_digit(text[i + 1]))) {
            if (text[i] == L'-') ++i;
            while (i < length && syntax_digit(text[i])) ++i;
            if (length - i > 1 && text[i] == L'.' && syntax_digit(text[i + 1])) {
                ++i;
                while (i < length && syntax_digit(text[i])) ++i;
            }
            if (i < length && (text[i] == L'e' || text[i] == L'E')) {
                u32 exponent = i + 1;
                if (exponent < length && (text[exponent] == L'+' || text[exponent] == L'-')) ++exponent;
                if (exponent < length && syntax_digit(text[exponent])) {
                    i = exponent + 1;
                    while (i < length && syntax_digit(text[i])) ++i;
                }
            }
            kind = SYNTAX_NUMBER;
        } else if (syntax_identifier_start(text[i])) {
            ++i;
            while (i < length && syntax_identifier_continue(text[i])) ++i;
            static const SyntaxWord literals[] = {
                SYNTAX_WORD(true), SYNTAX_WORD(false), SYNTAX_WORD(null),
            };
            if (syntax_word(text + start, i - start, literals, ARRAY_COUNT(literals))) kind = SYNTAX_KEYWORD;
        } else ++i;
        memset(kinds + start, (int)kind, i - start);
    }
}

static b32 syntax_markup_name(wchar_t c) {
    return syntax_identifier_continue(c) || c == L':' || c == L'-' || c == L'.';
}

static u32 syntax_markup_section_end(const wchar_t* text, u32 length, u32 start,
                                     const char* terminator, u32 terminator_length) {
    u32 i = start;
    while (i < length) {
        if (syntax_prefix(text, length, i, terminator)) return i + terminator_length;
        ++i;
    }
    return length;
}

static void syntax_markup(const wchar_t* text, u32 length, u8* kinds) {
    u32 i = 0;
    b32 tag = 0;
    b32 name = 0;
    b32 value = 0;
    while (i < length) {
        u32 start = i;
        SyntaxKind kind = SYNTAX_TEXT;
        if (syntax_prefix(text, length, i, "<!--")) {
            i = syntax_markup_section_end(text, length, i + 4, "-->", 3);
            kind = SYNTAX_COMMENT;
        } else if (!tag && syntax_prefix(text, length, i, "<![CDATA[")) {
            i = syntax_markup_section_end(text, length, i + 9, "]]>", 3);
        } else if (!tag && text[i] == L'<' && length - i > 1 &&
                   (syntax_identifier_start(text[i + 1]) || text[i + 1] == L'/' ||
                    text[i + 1] == L'!' || text[i + 1] == L'?')) {
            ++i;
            if (text[i] == L'/' || text[i] == L'!' || text[i] == L'?') ++i;
            tag = 1;
            name = 1;
            value = 0;
        } else if (tag && text[i] == L'>') {
            ++i;
            tag = 0;
            value = 0;
        } else if (tag && (text[i] == L'"' || text[i] == L'\'')) {
            wchar_t quote = text[i++];
            while (i < length && text[i] != quote) ++i;
            if (i < length) ++i;
            kind = SYNTAX_STRING;
            value = 0;
        } else if (tag && text[i] == L'=') {
            ++i;
            value = 1;
        } else if (tag && value && !syntax_space(text[i])) {
            while (i < length && !syntax_space(text[i]) && text[i] != L'>') ++i;
            kind = SYNTAX_STRING;
            value = 0;
        } else if (tag && syntax_markup_name(text[i])) {
            ++i;
            while (i < length && syntax_markup_name(text[i])) ++i;
            kind = name ? SYNTAX_TYPE : SYNTAX_KEYWORD;
            name = 0;
        } else ++i;
        memset(kinds + start, (int)kind, i - start);
    }
}

static b32 syntax_line_starts(const wchar_t* text, u32 length, const wchar_t* prefix) {
    u32 i = 0;
    for (; prefix[i]; ++i) {
        if (i >= length || text[i] != prefix[i]) return 0;
    }
    return 1;
}

// A unified diff, a line at a time. File headers come before a file's first
// hunk; inside hunks, "---" and "+++" are removed and added lines.
static void syntax_diff(const wchar_t* text, u32 length, u8* kinds) {
    static const wchar_t* const headers[] = { L"diff ", L"index ", L"--- ", L"+++ ", L"new file", L"deleted file",
                                              L"old mode", L"new mode", L"similarity", L"dissimilarity", L"rename ",
                                              L"copy ", L"Binary files" };
    b32 in_hunk = 0;
    u32 i = 0;
    while (i < length) {
        u32 end = i;
        while (end < length && text[end] != L'\n') ++end;
        const wchar_t* line = text + i;
        u32 n = end - i;
        SyntaxKind kind = SYNTAX_TEXT;
        if (syntax_line_starts(line, n, L"diff ")) in_hunk = 0;
        if (syntax_line_starts(line, n, L"@@")) {
            in_hunk = 1;
            kind = SYNTAX_PREPROCESSOR;
        } else if (in_hunk && n && line[0] == L'+') {
            kind = SYNTAX_COMMENT;
        } else if (in_hunk && n && line[0] == L'-') {
            kind = SYNTAX_STRING;
        } else if (!in_hunk) {
            for (u32 h = 0; h < ARRAY_COUNT(headers) && kind == SYNTAX_TEXT; ++h) {
                if (syntax_line_starts(line, n, headers[h])) kind = SYNTAX_KEYWORD;
            }
        }
        memset(kinds + i, (int)kind, n);
        i = end < length ? end + 1 : end;
    }
}

void syntax_classify(const wchar_t* text, u32 length, SyntaxLanguage language, u8* kinds) {
    if (!kinds) return;
    memset(kinds, SYNTAX_TEXT, length);
    if (!text || language <= SYNTAX_LANG_PLAIN || language >= SYNTAX_LANG_COUNT) return;
    if (language == SYNTAX_LANG_DIFF) {
        syntax_diff(text, length, kinds);
        return;
    }
    if (language == SYNTAX_LANG_JSON) {
        syntax_json(text, length, kinds);
        return;
    }
    if (language == SYNTAX_LANG_MARKUP) {
        syntax_markup(text, length, kinds);
        return;
    }
    u32 i = 0;
    b32 line_start = 1;
    while (i < length) {
        if (syntax_space(text[i])) {
            if (text[i] == L'\r' || text[i] == L'\n') line_start = 1;
            ++i;
            continue;
        }
        u32 start = i;
        SyntaxKind kind = SYNTAX_TEXT;
        if ((language == SYNTAX_LANG_PYTHON && text[i] == L'#') ||
            (language != SYNTAX_LANG_PYTHON && length - i > 1 &&
             text[i] == L'/' && text[i + 1] == L'/')) {
            if (language == SYNTAX_LANG_PYTHON) ++i;
            else i += 2;
            while (i < length) {
                if (text[i] == L'\r' || text[i] == L'\n') {
                    if (language != SYNTAX_LANG_C || text[i - 1] != L'\\') break;
                    if (text[i] == L'\r' && length - i > 1 && text[i + 1] == L'\n') ++i;
                }
                ++i;
            }
            kind = SYNTAX_COMMENT;
        } else if (language != SYNTAX_LANG_PYTHON && length - i > 1 &&
                   text[i] == L'/' && text[i + 1] == L'*') {
            i += 2;
            while (i < length) {
                if (length - i > 1 && text[i] == L'*' && text[i + 1] == L'/') {
                    i += 2;
                    break;
                }
                if (text[i] == L'\r' || text[i] == L'\n') line_start = 1;
                ++i;
            }
            kind = SYNTAX_COMMENT;
        } else if (line_start && text[i] == L'#' &&
                   (language == SYNTAX_LANG_C || language == SYNTAX_LANG_CSHARP)) {
            ++i;
            while (i < length && (text[i] == L' ' || text[i] == L'\t')) ++i;
            while (i < length && syntax_identifier_continue(text[i])) ++i;
            kind = SYNTAX_PREPROCESSOR;
        } else {
            b32 raw, verbatim;
            u32 quote = syntax_quote(text, length, i, language, &raw, &verbatim);
            if (quote < length) {
                if (language == SYNTAX_LANG_PYTHON && length - quote >= 3 &&
                    text[quote + 1] == text[quote] && text[quote + 2] == text[quote])
                    i = syntax_multiline_string_end(text, length, quote, 3, 1);
                else if ((language == SYNTAX_LANG_SCRIPT || language == SYNTAX_LANG_GO) &&
                         text[quote] == L'`')
                    i = syntax_multiline_string_end(text, length, quote, 1,
                                                    language != SYNTAX_LANG_GO);
                else i = syntax_string_end(text, length, quote, raw, verbatim);
                kind = SYNTAX_STRING;
            } else if (syntax_digit(text[i]) ||
                       (text[i] == L'.' && length - i > 1 && syntax_digit(text[i + 1]))) {
                i = syntax_number_end(text, length, i, language);
                kind = SYNTAX_NUMBER;
            } else if (syntax_identifier_start(text[i]) ||
                       (language == SYNTAX_LANG_CSHARP && text[i] == L'@' &&
                        length - i > 1 && syntax_identifier_start(text[i + 1]))) {
                b32 escaped = text[i] == L'@';
                ++i;
                while (i < length && syntax_identifier_continue(text[i])) ++i;
                if (!escaped) kind = syntax_identifier_kind(text + start, i - start, language);
                if (kind == SYNTAX_TEXT) {
                    u32 next = i;
                    while (next < length && syntax_space(text[next])) ++next;
                    if (next < length && text[next] == L'(') kind = SYNTAX_FUNCTION;
                }
            } else {
                ++i;
            }
        }
        memset(kinds + start, (int)kind, i - start);
        if (kind != SYNTAX_COMMENT) line_start = 0;
    }
}

void syntax_classify_utf8(const char* text, u32 length, SyntaxLanguage language, wchar_t* wide, u8* wide_kinds,
                          u8* kinds) {
    if (!text || !length || !wide || !wide_kinds || !kinds) return;
    // One unit per code point; anything outside the basic plane only needs
    // to stay a non-ASCII (identifier) character.
    u32 units = 0;
    for (u32 i = 0; i < length;) {
        u8 c = (u8)text[i];
        u32 n = c < 0x80 ? 1u : c < 0xE0 ? 2u : c < 0xF0 ? 3u : 4u;
        if (i + n > length) n = length - i;
        u32 cp = c;
        if (n == 2) cp = ((c & 0x1Fu) << 6) | ((u8)text[i + 1] & 0x3Fu);
        else if (n == 3) cp = ((c & 0x0Fu) << 12) | (((u8)text[i + 1] & 0x3Fu) << 6) | ((u8)text[i + 2] & 0x3Fu);
        else if (n == 4) cp = 0xFFFD;
        if (cp < 0x80 && n > 1) cp = 0xFFFD;   // malformed: not ASCII
        wide[units++] = (wchar_t)cp;
        i += n;
    }
    syntax_classify(wide, units, language, wide_kinds);
    u32 unit = 0;
    for (u32 i = 0; i < length;) {
        u8 c = (u8)text[i];
        u32 n = c < 0x80 ? 1u : c < 0xE0 ? 2u : c < 0xF0 ? 3u : 4u;
        if (i + n > length) n = length - i;
        memset(kinds + i, wide_kinds[unit++], n);
        i += n;
    }
}
