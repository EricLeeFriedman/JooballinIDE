// syntax.h - allocation-free lexical highlighting of wide source text.
#pragma once

#include "code/symbols.h"

enum SyntaxKind {
    SYNTAX_TEXT = 0,
    SYNTAX_KEYWORD,
    SYNTAX_STRING,
    SYNTAX_COMMENT,
    SYNTAX_NUMBER,
    SYNTAX_PREPROCESSOR,
    SYNTAX_TYPE,
    SYNTAX_FUNCTION,
    SYNTAX_ENUMERATOR, // only from symbol_colors.h: lexing alone never yields it
    // C# only, from symbol_colors.h, as Visual Studio classifies them:
    SYNTAX_INTERFACE,  // an interface or an enum type (one color in Visual Studio)
    SYNTAX_STRUCT,     // a struct
    SYNTAX_VARIABLE,   // a local or a parameter
    SYNTAX_KIND_COUNT,
};

enum SyntaxLanguage {
    SYNTAX_LANG_PLAIN = 0,
    SYNTAX_LANG_C,
    SYNTAX_LANG_CSHARP,
    SYNTAX_LANG_SCRIPT, // Lightweight shared JS/TS/Java/Rust vocabulary.
    SYNTAX_LANG_PYTHON,
    SYNTAX_LANG_JSON,
    SYNTAX_LANG_MARKUP,
    SYNTAX_LANG_GO, // Shared script vocabulary with raw backtick strings.
    SYNTAX_LANG_DIFF, // Unified diffs (git diff, .diff, .patch), colored by line.
    SYNTAX_LANG_COUNT,
};

// Uses the symbol scanner's path rules for C-family and C# sources.
SyntaxLanguage syntax_language_from_path(String path);

// Writes exactly length bytes; neither buffer needs a terminator. PLAIN
// (and unknown languages) is plain text. Null buffers and zero length are safe.
// Types are built-in types; functions are identifiers followed by '('.
// Preprocessor markers and directive names are colored, not directive bodies.
// This is lexical, not semantic: interpolated strings are colored as a whole.
// Markup tag names use TYPE, attribute names KEYWORD and values STRING.
// Diffs color whole lines, with the theme colors that read as a diff: added
// lines COMMENT (green), removed lines STRING (red), hunk headers ("@@")
// PREPROCESSOR and file headers (diff, index, ---, +++, ...) KEYWORD.
void syntax_classify(const wchar_t* text, u32 length, SyntaxLanguage language, u8* kinds);

// Classifies UTF-8 text, writing a kind per byte to `kinds`. `wide` and
// `wide_kinds` are scratch arrays of at least `length` entries (each code
// point becomes one unit for the classifier).
void syntax_classify_utf8(const char* text, u32 length, SyntaxLanguage language, wchar_t* wide, u8* wide_kinds,
                          u8* kinds);

// SourceLanguage callers can share the scanner's existing language selection.
inline void syntax_classify(const wchar_t* text, u32 length, SourceLanguage language, u8* kinds) {
    SyntaxLanguage syntax = language == SOURCE_C_FAMILY ? SYNTAX_LANG_C :
                            language == SOURCE_CSHARP ? SYNTAX_LANG_CSHARP : SYNTAX_LANG_PLAIN;
    syntax_classify(text, length, syntax, kinds);
}

// Shared lexical identifier predicates for consumers doing semantic lookup.
// Non-ASCII code units are conservatively retained as identifier characters.
b32 syntax_identifier_start(wchar_t c);
b32 syntax_identifier_continue(wchar_t c);
