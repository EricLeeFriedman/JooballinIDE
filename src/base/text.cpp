// text.cpp - BOM detection and UTF-16 -> UTF-8 conversion.
#include "base/text.h"

static u32 utf8_encode(u32 cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

String text_decode_to_utf8(Arena* arena, String raw) {
    const u8* b = (const u8*)raw.data;
    if (raw.len >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
        return str_skip(raw, 3);
    }
    b32 le = raw.len >= 2 && b[0] == 0xFF && b[1] == 0xFE;
    b32 be = raw.len >= 2 && b[0] == 0xFE && b[1] == 0xFF;
    if (!le && !be) return raw;

    u32 unit_count = (raw.len - 2) / 2;
    // Each UTF-16 unit expands to at most 3 UTF-8 bytes.
    u64 cap = (u64)unit_count * 3 + 1;
    if (cap >= 0xFFFFFFFFull) return str_make("", 0);
    char* out = (char*)arena_push(arena, cap, 1);
    if (!out) return str_make("", 0);
    u32 len = 0;
    const u8* p = b + 2;
    for (u32 i = 0; i < unit_count; ++i) {
        u32 u = le ? (u32)(p[i * 2] | (p[i * 2 + 1] << 8)) : (u32)((p[i * 2] << 8) | p[i * 2 + 1]);
        u32 cp = u;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < unit_count) {
            u32 lo = le ? (u32)(p[(i + 1) * 2] | (p[(i + 1) * 2 + 1] << 8))
                        : (u32)((p[(i + 1) * 2] << 8) | p[(i + 1) * 2 + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            } else {
                cp = 0xFFFD;
            }
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            cp = 0xFFFD;
        }
        len += utf8_encode(cp, out + len);
    }
    out[len] = 0;
    // Return unused tail to the arena when possible.
    if (arena->base + arena->used == (u8*)out + cap) arena->used -= cap - (len + 1);
    return str_make(out, len);
}
