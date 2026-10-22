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

#include "base.h"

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
