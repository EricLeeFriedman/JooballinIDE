// symbol_colors.cpp - the identifier -> declared symbol table for coloring.
#include "symbol_colors.h"
#include "syntax.h"

static u32 symbol_colors_hash(const char* text, u32 length) {
    u32 hash = 2166136261u;
    for (u32 i = 0; i < length; ++i) hash = (hash ^ (u8)text[i]) * 16777619u;
    return hash;
}

static u8 symbol_colors_kind(u32 kind) {
    switch (kind) {
    case SYMBOL_CLASS: case SYMBOL_STRUCT: case SYMBOL_UNION:
    case SYMBOL_INTERFACE: case SYMBOL_ENUM: case SYMBOL_TYPEDEF: return SYNTAX_TYPE;
    case SYMBOL_FUNCTION: return SYNTAX_FUNCTION;
    case SYMBOL_MACRO: return SYNTAX_PREPROCESSOR;
    default: return SYNTAX_TEXT;
    }
}

b32 symbol_colors_init(SymbolColors* colors, Arena* arena) {
    memset(colors, 0, sizeof(*colors));
    colors->slots = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SYMBOL_COLORS_CAPACITY);
    if (!colors->slots) return 0;
    memset(colors->slots, 0xFF, SYMBOL_COLORS_CAPACITY * sizeof(u32));
    return 1;
}

void symbol_colors_reset(SymbolColors* colors, SearchIndex* index) {
    memset(colors->slots, 0xFF, SYMBOL_COLORS_CAPACITY * sizeof(u32));
    colors->cursor = 0;
    colors->version = index->initialized ? atomic_load_u32(&index->version) : 0;
}

b32 symbol_colors_update(SymbolColors* colors, SearchIndex* index, u32 budget) {
    if (!index->initialized || !colors->slots) return 0;
    b32 reset = colors->version != atomic_load_u32(&index->version);
    if (reset) symbol_colors_reset(colors, index);
    // Only the release-published prefix of the symbol arrays is read.
    u32 count = atomic_load_u32(&index->symbol_count);
    if (colors->cursor > count) colors->cursor = count;
    u32 end = MIN(colors->cursor + budget, count);
    b32 changed = reset || end != colors->cursor;
    const u32 mask = SYMBOL_COLORS_CAPACITY - 1;
    while (colors->cursor < end) {
        u32 symbol = colors->cursor++;
        if (!search_symbol_alive(index, symbol) || symbol_colors_kind(index->symbol_kind[symbol]) == SYNTAX_TEXT) continue;
        String name = search_symbol_name(index, symbol);
        u32 slot = symbol_colors_hash(name.data, name.len) & mask;
        // Bounded probing: a crowded table degrades to lexical colors.
        for (u32 probe = 0; probe < 16; ++probe) {
            u32 previous = colors->slots[slot];
            if (previous == INVALID_INDEX || !search_symbol_alive(index, previous)) {
                colors->slots[slot] = symbol;
                break;
            }
            if (name == search_symbol_name(index, previous)) break;
            slot = (slot + 1) & mask;
        }
    }
    return changed;
}

static b32 symbol_colors_start(char c) {
    u8 b = (u8)c;
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_' || b >= 0x80;
}

static b32 symbol_colors_continue(char c) {
    return symbol_colors_start(c) || (c >= '0' && c <= '9');
}

void symbol_colors_apply(const SymbolColors* colors, SearchIndex* index, const char* text, u32 length, u8* kinds) {
    if (!index->initialized || !colors->slots || colors->cursor == 0) return;
    const u32 mask = SYMBOL_COLORS_CAPACITY - 1;
    for (u32 at = 0; at < length;) {
        if (kinds[at] != SYNTAX_TEXT || !symbol_colors_start(text[at]) ||
            (at > 0 && symbol_colors_continue(text[at - 1]) && kinds[at - 1] == SYNTAX_TEXT)) {
            ++at;
            continue;
        }
        u32 start = at++;
        while (at < length && kinds[at] == SYNTAX_TEXT && symbol_colors_continue(text[at])) ++at;
        u32 n = at - start;
        if (n > SEARCH_MAX_NAME) continue;
        String name = str_make(text + start, n);
        u32 slot = symbol_colors_hash(name.data, n) & mask;
        for (u32 probe = 0; probe < 16; ++probe) {
            u32 symbol = colors->slots[slot];
            if (symbol == INVALID_INDEX) break;
            if (search_symbol_alive(index, symbol) && search_symbol_name(index, symbol) == name) {
                memset(kinds + start, symbol_colors_kind(index->symbol_kind[symbol]), n);
                break;
            }
            slot = (slot + 1) & mask;
        }
    }
}
