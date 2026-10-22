// arena.cpp - linear allocator implementation and arena-backed strings.
#include "arena.h"

void arena_init(Arena* arena, void* memory, u64 capacity, const char* name) {
    arena->base = (u8*)memory;
    arena->capacity = memory ? capacity : 0;
    arena->used = 0;
    arena->high_water = 0;
    arena->name = name;
    arena->overflowed = 0;
}

void* arena_push(Arena* arena, u64 size, u64 align) {
    if (align == 0) align = 1;
    ASSERT((align & (align - 1)) == 0);
    u64 address = (u64)(uintptr_t)(arena->base + arena->used);
    u64 padding = (align - (address & (align - 1))) & (align - 1);
    if (size > arena->capacity || padding > arena->capacity - arena->used ||
        size > arena->capacity - arena->used - padding) {
        arena->overflowed = 1;
        return 0;
    }
    void* result = arena->base + arena->used + padding;
    arena->used += padding + size;
    if (arena->used > arena->high_water) arena->high_water = arena->used;
    return result;
}

void* arena_push_zero(Arena* arena, u64 size, u64 align) {
    void* result = arena_push(arena, size, align);
    if (result) memset(result, 0, (size_t)size);
    return result;
}

void arena_reset(Arena* arena) {
    arena->used = 0;
    arena->overflowed = 0;
}

u64 arena_remaining(Arena* arena) {
    return arena->capacity - arena->used;
}

ArenaMark arena_mark(Arena* arena) {
    ArenaMark mark;
    mark.arena = arena;
    mark.used = arena->used;
    return mark;
}

void arena_restore(ArenaMark mark) {
    ASSERT(mark.used <= mark.arena->used);
    mark.arena->used = mark.used;
}

String str_copy(Arena* arena, String s) {
    return str_concat3(arena, s, str_make(0, 0), str_make(0, 0));
}

String str_concat(Arena* arena, String a, String b) {
    return str_concat3(arena, a, b, str_make(0, 0));
}

String str_concat3(Arena* arena, String a, String b, String c) {
    u64 total = (u64)a.len + b.len + c.len;
    if (total >= 0xFFFFFFFFull) return str_make("", 0);
    char* out = (char*)arena_push(arena, total + 1, 1);
    if (!out) return str_make("", 0);
    char* at = out;
    if (a.len) { memcpy(at, a.data, a.len); at += a.len; }
    if (b.len) { memcpy(at, b.data, b.len); at += b.len; }
    if (c.len) { memcpy(at, c.data, c.len); at += c.len; }
    *at = 0;
    return str_make(out, (u32)total);
}

String path_join_normalize(Arena* arena, String base, String rel, char sep) {
    rel = str_trim(rel);
    b32 rel_absolute = path_is_absolute(rel);
    u64 cap = (u64)(rel_absolute ? 0 : base.len) + rel.len + 2;
    if (cap >= 0xFFFFFFFFull) return str_make("", 0);
    char* out = (char*)arena_push(arena, cap, 1);
    if (!out) return str_make("", 0);

    // Copy the root portion ("C:", "\\\\server", "/") verbatim, then process
    // components while maintaining a stack of component start offsets.
    u32 len = 0;
    u32 root_len = 0;
    String sources[2];
    u32 source_count = 0;
    if (!rel_absolute && base.len) sources[source_count++] = base;
    sources[source_count++] = rel;

    String first = sources[0];
    if (first.len >= 2 && first.data[1] == ':') {
        out[len++] = first.data[0];
        out[len++] = ':';
        if (first.len >= 3 && char_is_sep(first.data[2])) out[len++] = sep;
        sources[0] = str_skip(first, len);
    } else if (first.len >= 2 && char_is_sep(first.data[0]) && char_is_sep(first.data[1])) {
        out[len++] = sep;
        out[len++] = sep;
        sources[0] = str_skip(first, 2);
    } else if (first.len >= 1 && char_is_sep(first.data[0])) {
        out[len++] = sep;
        sources[0] = str_skip(first, 1);
    }
    root_len = len;

    for (u32 s = 0; s < source_count; ++s) {
        String rest = sources[s];
        u32 i = 0;
        while (i < rest.len) {
            while (i < rest.len && char_is_sep(rest.data[i])) ++i;
            u32 start = i;
            while (i < rest.len && !char_is_sep(rest.data[i])) ++i;
            String comp = str_make(rest.data + start, i - start);
            if (comp.len == 0 || comp == STR(".")) continue;
            if (comp == STR("..")) {
                // Pop the last component unless it is itself ".." or we are at the root.
                u32 comp_start = len;
                while (comp_start > root_len && !char_is_sep(out[comp_start - 1])) --comp_start;
                String last = str_make(out + comp_start, len - comp_start);
                if (len > root_len && last != STR("..")) {
                    len = comp_start > root_len ? comp_start - 1 : root_len;
                    continue;
                }
                if (root_len > 0 && len == root_len) continue; // cannot go above root
            }
            if (len > root_len) out[len++] = sep;
            memcpy(out + len, comp.data, comp.len);
            len += comp.len;
        }
    }
    out[len] = 0;
    // Give back the unused tail when this was the last allocation.
    if (arena->base + arena->used == (u8*)out + cap) arena->used -= cap - (len + 1);
    return str_make(out, len);
}
