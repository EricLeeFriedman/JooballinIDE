// symbols.h - a fast lexical declaration scanner for C, C++, Objective-C and
// C# sources.
//
// It is not a compiler front end: it tokenizes once (skipping comments,
// strings, inactive #if/#else branches and every function body) and
// recognizes declarations by their shape at namespace/class/enum scope. That
// finds classes, structs, unions, interfaces, enums and their enumerators,
// namespaces, functions/methods (declarations and definitions), global and
// member variables, properties, typedefs/aliases and macros. Local variables
// inside function bodies are not symbols. Names are reported as byte ranges
// of the scanned text, so scanning never allocates.
#pragma once

#include "base/base.h"

enum SymbolKind {
    SYMBOL_NAMESPACE = 0,
    SYMBOL_CLASS,
    SYMBOL_STRUCT,
    SYMBOL_UNION,
    SYMBOL_INTERFACE,
    SYMBOL_ENUM,
    SYMBOL_ENUMERATOR,
    SYMBOL_FUNCTION,
    SYMBOL_VARIABLE,
    SYMBOL_PROPERTY,
    SYMBOL_MACRO,
    SYMBOL_TYPEDEF,
    SYMBOL_KIND_COUNT,
};

enum SourceLanguage {
    SOURCE_NONE = 0,
    SOURCE_C_FAMILY,   // C, C++, Objective-C(++) and their headers
    SOURCE_CSHARP,
};

struct ScannedSymbol {
    u32 name_start;  // byte range of the name in the scanned text; may span
    u32 name_len;    // several tokens ("operator ==", "A::B")
    u32 line;        // 1-based
    u32 parent;      // index of the enclosing namespace/class/enum symbol or INVALID_INDEX
    u8  kind;        // SymbolKind
};

// Decides from the extension whether (and how) a file is scanned.
SourceLanguage source_language_from_path(String path);
const char*    symbol_kind_name(u32 kind);

// Scans `text` and writes up to `capacity` symbols in source order. Returns
// the number written; sets *truncated when more were found.
u32 symbols_scan(String text, SourceLanguage language, ScannedSymbol* out, u32 capacity, b32* truncated);

// ---------------------------------------------------------------------------
// Reference scanning (Find All References).
//
// Every identifier occurrence outside comments, string and character literals
// and #include/#import/#pragma/#error/#warning/#line/#region lines is a
// reference, except reserved keywords. Matching is lexical and exact (case
// sensitive); a C# verbatim identifier "@name" is the identifier "name", and
// the holes of C# interpolated strings ($"...{expr}...") are scanned as code.
// Unlike symbols_scan, inactive #if branches and function bodies are scanned
// too: a reference anywhere in the text is found.
//
// Each occurrence is written as three parallel values so the index can keep
// them in flat arrays and scan only the narrow key column:
//   key   - bits 0..15 of the 64-bit identifier hash (the scanned column)
//   check - bits 32..63 of the hash (confirms a key match)
//   pos   - reference_pos(line, column): 1-based line, 0-based UTF-16 column
#define REFERENCE_COLUMN_BITS 12u
#define REFERENCE_MAX_COLUMN  ((1u << REFERENCE_COLUMN_BITS) - 1u) // larger columns saturate
#define REFERENCE_MAX_LINE    ((1u << (32u - REFERENCE_COLUMN_BITS)) - 1u)

inline u32 reference_pos(u32 line, u32 column) {
    return (line << REFERENCE_COLUMN_BITS) | (column < REFERENCE_MAX_COLUMN ? column : REFERENCE_MAX_COLUMN);
}
inline u32 reference_line(u32 pos) { return pos >> REFERENCE_COLUMN_BITS; }
inline u32 reference_column(u32 pos) { return pos & REFERENCE_MAX_COLUMN; }
inline u16 reference_key(u64 hash) { return (u16)hash; }
inline u32 reference_check(u64 hash) { return (u32)(hash >> 32); }

// Hash of an identifier as the reference scanner computes it ("@name" hashes
// like "name").
u64 symbols_identifier_hash(const char* text, u32 len);
// Writes up to `capacity` references in source order and returns the number
// written; sets *truncated when the text holds more (or lines past
// REFERENCE_MAX_LINE). Never allocates.
u32 symbols_scan_references(String text, SourceLanguage language, u16* key, u32* check, u32* pos, u32 capacity,
                            b32* truncated);

// Whether `name` is a reserved keyword of `language` (the words the
// reference scanner never reports).
b32 symbols_is_keyword(String name, SourceLanguage language);

// The references to one identifier (Rename): scans like
// symbols_scan_references, but keeps only the occurrences of `name` ("@name"
// finds "name") and writes the byte offset of each one's first character
// (after a C# '@'), in source order. Each occurrence is name's length long
// (without the '@'). Writes up to `capacity` and returns the number written;
// sets *truncated when the text holds more. Never allocates.
u32 symbols_find_identifier(String text, SourceLanguage language, String name, u32* offsets, u32 capacity,
                            b32* truncated);

// ---------------------------------------------------------------------------
// Include scanning (External Dependencies).
//
// The files a C or C++ text includes: every #include, #include_next and
// #import line, in every #if branch, as written between the quotes or angle
// brackets. Lines are recognized lexically: one inside a block comment may
// be reported too.
struct ScannedInclude {
    u32 start;    // byte range of the name in the text
    u32 len;
    u8  quoted;   // "name" (searched next to the including file first), not <name>
};

// Writes up to `capacity` includes in source order and returns the number
// written; sets *truncated when the text holds more. Never allocates.
u32 symbols_scan_includes(String text, ScannedInclude* out, u32 capacity, b32* truncated);
