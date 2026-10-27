// symbol_colors.h - colors identifiers the solution declares.
//
// Lexical highlighting (syntax.h) cannot tell a user type from a variable.
// The search index knows every declared type, function, macro and
// enumerator, and its index threads keep a table of those names as they
// publish symbols (search_declared_name), so the editor colors every
// identifier the solution declares. Nothing is built on the UI thread; a
// change of SearchIndex::names_version tells it to color again.
#pragma once

#include "search.h"

// Recolors identifiers of UTF-8 `text` that are still SYNTAX_TEXT in `kinds`
// and name an indexed type, function, macro or enumerator.
void symbol_colors_apply(SearchIndex* index, const char* text, u32 length, u8* kinds);
