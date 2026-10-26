// symbol_colors.h - colors identifiers the solution declares.
//
// Lexical highlighting (syntax.h) cannot tell a user type from a variable.
// The search index knows every declared type, function and macro, so the
// editor colors identifiers whose names it declares. The lookup table holds
// symbol indices (not copies of names) in a fixed open-addressing table and
// is filled from the index's published symbols a bounded slice at a time,
// so the UI never stalls while indexing streams symbols in. A full table
// degrades to lexical colors.
#pragma once

#include "search.h"

#define SYMBOL_COLORS_CAPACITY 65536   // power of two

struct SymbolColors {
    u32* slots;          // symbol index, or INVALID_INDEX
    u32  cursor;         // next published symbol to look at
    u32  version;        // index version the table was built for
};

b32  symbol_colors_init(SymbolColors* colors, Arena* arena);
void symbol_colors_reset(SymbolColors* colors, SearchIndex* index);
// Takes up to `budget` newly published symbols into the table (starting
// over when the index retired symbols). Returns 1 when colors may change.
b32  symbol_colors_update(SymbolColors* colors, SearchIndex* index, u32 budget);
// Recolors identifiers of UTF-8 `text` that are still SYNTAX_TEXT in `kinds`
// and name an indexed type, function or macro.
void symbol_colors_apply(const SymbolColors* colors, SearchIndex* index, const char* text, u32 length, u8* kinds);
