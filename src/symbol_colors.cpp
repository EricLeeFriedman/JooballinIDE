// symbol_colors.cpp - recolors identifiers the search index declares.
#include "symbol_colors.h"
#include "syntax.h"

static u8 symbol_colors_kind(u32 kind) {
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

void symbol_colors_apply(SearchIndex* index, const char* text, u32 length, u8* kinds) {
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
        if (symbol != INVALID_INDEX) memset(kinds + start, symbol_colors_kind(index->symbol_kind[symbol]), at - start);
    }
}
