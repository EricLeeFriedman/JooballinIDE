// font.cpp - TrueType parsing, outline flattening and coverage rasterization.
#include "render/font.h"

#include <math.h>

#define FONT_TAG(a, b, c, d) (((u32)(a) << 24) | ((u32)(b) << 16) | ((u32)(c) << 8) | (u32)(d))
// Flattening tolerance: maximum distance in pixels between a curve and the
// line segments replacing it.
#define FONT_FLATNESS 0.025f
#define FONT_MAX_CURVE_SEGMENTS 32
#define FONT_MAX_COMPOSITE_DEPTH 8
#define FONT_MAX_COMPONENTS 4096

// ---------------------------------------------------------------------------
// Bounds checked big-endian reads. Out of range reads return 0.

static u32 rd8(const u8* d, u32 size, u64 off) {
    return off < size ? d[off] : 0;
}

static u32 rd16(const u8* d, u32 size, u64 off) {
    if (off + 2 > size) return 0;
    return ((u32)d[off] << 8) | (u32)d[off + 1];
}

static s32 rd16s(const u8* d, u32 size, u64 off) {
    return (s32)(s16)(u16)rd16(d, size, off);
}

static u32 rd32(const u8* d, u32 size, u64 off) {
    if (off + 4 > size) return 0;
    return ((u32)d[off] << 24) | ((u32)d[off + 1] << 16) | ((u32)d[off + 2] << 8) | (u32)d[off + 3];
}

static f32 rd_f2dot14(const u8* d, u32 size, u64 off) {
    return (f32)rd16s(d, size, off) / 16384.0f;
}

static b32 font_find_table(const u8* d, u32 size, u32 base, u32 tag, u32* out_offset, u32* out_length) {
    u32 count = rd16(d, size, (u64)base + 4);
    for (u32 i = 0; i < count; ++i) {
        u64 record = (u64)base + 12 + 16 * (u64)i;
        if (record + 16 > size) break;
        if (rd32(d, size, record) != tag) continue;
        u32 offset = rd32(d, size, record + 8);
        u32 length = rd32(d, size, record + 12);
        if ((u64)offset + length > size) return 0;
        *out_offset = offset;
        *out_length = length;
        return 1;
    }
    return 0;
}

u32 font_face_count(const void* data, u32 size) {
    const u8* d = (const u8*)data;
    if (!d || size < 12) return 0;
    u32 tag = rd32(d, size, 0);
    if (tag == 0x00010000u || tag == FONT_TAG('t', 'r', 'u', 'e')) return 1;
    if (tag != FONT_TAG('t', 't', 'c', 'f')) return 0;
    u32 count = rd32(d, size, 8);
    u32 max_count = (size - 12) / 4;
    return count <= max_count ? count : max_count;
}

// ---------------------------------------------------------------------------
// Character mapping.

static u32 cmap_lookup(const Font* font, u32 codepoint) {
    const u8* d = font->data;
    u32 size = font->size;
    u64 sub = font->cmap_table;
    if (font->cmap_format == 4) {
        if (codepoint > 0xFFFF) return 0;
        u32 segments = rd16(d, size, sub + 6) / 2;
        u64 ends = sub + 14;
        u64 starts = ends + 2 * (u64)segments + 2;
        u64 deltas = starts + 2 * (u64)segments;
        u64 ranges = deltas + 2 * (u64)segments;
        u32 lo = 0;
        u32 hi = segments;
        while (lo < hi) {
            u32 mid = lo + (hi - lo) / 2;
            if (rd16(d, size, ends + 2 * (u64)mid) < codepoint) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= segments) return 0;
        u32 start = rd16(d, size, starts + 2 * (u64)lo);
        if (codepoint < start) return 0;
        u32 delta = rd16(d, size, deltas + 2 * (u64)lo);
        u32 range_offset = rd16(d, size, ranges + 2 * (u64)lo);
        if (range_offset == 0) return (codepoint + delta) & 0xFFFF;
        u64 address = ranges + 2 * (u64)lo + range_offset + 2 * (u64)(codepoint - start);
        u32 glyph = rd16(d, size, address);
        return glyph ? (glyph + delta) & 0xFFFF : 0;
    }
    if (font->cmap_format == 12) {
        u32 groups = rd32(d, size, sub + 12);
        u64 first = sub + 16;
        u64 max_groups = first < size ? (size - first) / 12 : 0;
        if (groups > max_groups) groups = (u32)max_groups;
        u32 lo = 0;
        u32 hi = groups;
        while (lo < hi) {
            u32 mid = lo + (hi - lo) / 2;
            if (rd32(d, size, first + 12 * (u64)mid + 4) < codepoint) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= groups) return 0;
        u64 group = first + 12 * (u64)lo;
        u32 start = rd32(d, size, group);
        if (codepoint < start) return 0;
        return rd32(d, size, group + 8) + (codepoint - start);
    }
    return 0;
}

static u32 font_lookup(const Font* font, u32 codepoint) {
    u32 glyph = cmap_lookup(font, codepoint);
    if (glyph == 0 && font->cmap_symbol && codepoint <= 0xFF) glyph = cmap_lookup(font, 0xF000 + codepoint);
    return glyph < font->glyph_count ? glyph : 0;
}

static void font_choose_cmap(Font* font, u32 cmap, u32 cmap_len) {
    const u8* d = font->data;
    u32 size = font->size;
    u32 count = rd16(d, size, (u64)cmap + 2);
    u32 best_score = 0;
    for (u32 i = 0; i < count; ++i) {
        u64 record = (u64)cmap + 4 + 8 * (u64)i;
        if (record + 8 > (u64)cmap + cmap_len) break;
        u32 platform = rd16(d, size, record);
        u32 encoding = rd16(d, size, record + 2);
        u64 sub = (u64)cmap + rd32(d, size, record + 4);
        if (sub + 8 > size) continue;
        u32 format = rd16(d, size, sub);
        u32 score = 0;
        u64 length = 0;
        if (format == 12 && ((platform == 3 && encoding == 10) || platform == 0)) {
            score = 4;
            length = rd32(d, size, sub + 4);
        } else if (format == 4 && ((platform == 3 && encoding == 1) || platform == 0)) {
            score = 3;
            length = rd16(d, size, sub + 2);
        } else if (format == 4 && platform == 3 && encoding == 0) {
            score = 2;
            length = rd16(d, size, sub + 2);
        }
        if (score <= best_score || sub + length > size) continue;
        best_score = score;
        font->cmap_table = (u32)sub;
        font->cmap_format = (u16)format;
        font->cmap_symbol = score == 2;
    }
}

static void font_find_kerning(Font* font, u32 kern, u32 kern_len) {
    const u8* d = font->data;
    u32 size = font->size;
    u64 end = (u64)kern + kern_len;
    if (rd16(d, size, kern) != 0) return; // only the Microsoft table layout
    u32 tables = rd16(d, size, (u64)kern + 2);
    u64 sub = (u64)kern + 4;
    for (u32 i = 0; i < tables && sub + 14 <= end; ++i) {
        u32 length = rd16(d, size, sub + 2);
        u32 coverage = rd16(d, size, sub + 4);
        // Format 0, horizontal, not minimum values, not cross-stream.
        if ((coverage >> 8) == 0 && (coverage & 0x7) == 0x1) {
            u32 pairs = rd16(d, size, sub + 6);
            u64 first = sub + 14;
            u64 max_pairs = (end - first) / 6;
            font->kern_pairs = (u32)first;
            font->kern_pair_count = pairs <= max_pairs ? pairs : (u32)max_pairs;
            return;
        }
        if (length == 0) return;
        sub += length;
    }
}

b32 font_init(Font* font, const void* data, u32 size, u32 face_index) {
    memset(font, 0, sizeof(*font));
    const u8* d = (const u8*)data;
    u32 faces = font_face_count(data, size);
    if (face_index >= faces) return 0;
    u32 base = 0;
    if (rd32(d, size, 0) == FONT_TAG('t', 't', 'c', 'f')) base = rd32(d, size, 12 + 4 * (u64)face_index);
    u32 version = rd32(d, size, base);
    if (version != 0x00010000u && version != FONT_TAG('t', 'r', 'u', 'e')) return 0;
    font->data = d;
    font->size = size;

    u32 head = 0, head_len = 0, hhea = 0, hhea_len = 0, maxp = 0, maxp_len = 0, cmap = 0, cmap_len = 0;
    if (!font_find_table(d, size, base, FONT_TAG('h', 'e', 'a', 'd'), &head, &head_len) || head_len < 54) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('h', 'h', 'e', 'a'), &hhea, &hhea_len) || hhea_len < 36) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('m', 'a', 'x', 'p'), &maxp, &maxp_len) || maxp_len < 6) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('c', 'm', 'a', 'p'), &cmap, &cmap_len) || cmap_len < 4) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('h', 'm', 't', 'x'), &font->hmtx, &font->hmtx_len)) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('l', 'o', 'c', 'a'), &font->loca, &font->loca_len)) return 0;
    if (!font_find_table(d, size, base, FONT_TAG('g', 'l', 'y', 'f'), &font->glyf, &font->glyf_len)) return 0;

    font->units_per_em = rd16(d, size, (u64)head + 18);
    if (font->units_per_em < 16 || font->units_per_em > 16384) return 0;
    s32 loca_format = rd16s(d, size, (u64)head + 50);
    if (loca_format != 0 && loca_format != 1) return 0;
    font->loca_long = loca_format == 1;

    font->glyph_count = rd16(d, size, (u64)maxp + 4);
    u32 loca_entries = font->loca_len / (font->loca_long ? 4 : 2);
    if (loca_entries == 0) return 0;
    if (font->glyph_count > loca_entries - 1) font->glyph_count = loca_entries - 1;
    if (font->glyph_count == 0) return 0;

    font->ascender = rd16s(d, size, (u64)hhea + 4);
    font->descender = rd16s(d, size, (u64)hhea + 6);
    font->line_gap = rd16s(d, size, (u64)hhea + 8);
    font->hmetric_count = rd16(d, size, (u64)hhea + 34);
    if (font->hmetric_count > font->hmtx_len / 4) font->hmetric_count = font->hmtx_len / 4;
    if (font->hmetric_count == 0) return 0;

    font_choose_cmap(font, cmap, cmap_len);
    u32 kern = 0, kern_len = 0;
    if (font_find_table(d, size, base, FONT_TAG('k', 'e', 'r', 'n'), &kern, &kern_len)) {
        font_find_kerning(font, kern, kern_len);
    }

    for (u32 cp = 0; cp < FONT_FAST_CODEPOINTS; ++cp) {
        u32 glyph = font_lookup(font, cp);
        font->fast_glyph[cp] = (u16)glyph;
        font->fast_advance[cp] = (u16)font_glyph_advance(font, glyph);
    }
    return 1;
}

u32 font_glyph_index(const Font* font, u32 codepoint) {
    if (codepoint < FONT_FAST_CODEPOINTS) return font->fast_glyph[codepoint];
    return font_lookup(font, codepoint);
}

u32 font_glyph_advance(const Font* font, u32 glyph) {
    if (glyph >= font->glyph_count) return 0;
    u32 metric = glyph < font->hmetric_count ? glyph : font->hmetric_count - 1;
    return rd16(font->data, font->size, (u64)font->hmtx + 4 * (u64)metric);
}

s32 font_kerning(const Font* font, u32 left, u32 right) {
    if (font->kern_pair_count == 0) return 0;
    u32 key = (left << 16) | (right & 0xFFFF);
    u32 lo = 0;
    u32 hi = font->kern_pair_count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        u64 pair = (u64)font->kern_pairs + 6 * (u64)mid;
        u32 candidate = rd32(font->data, font->size, pair);
        if (candidate == key) return rd16s(font->data, font->size, pair + 4);
        if (candidate < key) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

f32 font_scale(const Font* font, f32 pixels_per_em) {
    return font->units_per_em ? pixels_per_em / (f32)font->units_per_em : 0.0f;
}

// ---------------------------------------------------------------------------
// Outlines.
//
// Glyph points are mapped to pixel space with an affine transform
//   x' = m[0] * x + m[2] * y + m[4]
//   y' = m[1] * x + m[3] * y + m[5]
// which composite glyphs compose with each component's own transform.

struct OutlineSink {
    FontLine* lines;
    u32 count;
    u32 capacity;
    u32 components;
    b32 overflow;
};

static void sink_line(OutlineSink* sink, f32 x0, f32 y0, f32 x1, f32 y1) {
    if (y0 == y1) return; // horizontal edges add no coverage
    if (sink->count >= sink->capacity) {
        sink->overflow = 1;
        return;
    }
    FontLine* line = &sink->lines[sink->count++];
    line->x0 = x0;
    line->y0 = y0;
    line->x1 = x1;
    line->y1 = y1;
}

static void sink_quad(OutlineSink* sink, f32 x0, f32 y0, f32 cx, f32 cy, f32 x1, f32 y1) {
    // A quadratic's chord error with n uniform segments is |p0 - 2c + p1| / (4 n^2).
    f32 dx = x0 - 2.0f * cx + x1;
    f32 dy = y0 - 2.0f * cy + y1;
    f32 deviation = sqrtf(dx * dx + dy * dy);
    f32 wanted = sqrtf(deviation / (4.0f * FONT_FLATNESS));
    u32 segments = 1;
    if (wanted > 1.0f) segments = wanted < (f32)FONT_MAX_CURVE_SEGMENTS ? (u32)ceilf(wanted) : FONT_MAX_CURVE_SEGMENTS;
    f32 px = x0;
    f32 py = y0;
    for (u32 i = 1; i <= segments; ++i) {
        f32 t = (f32)i / (f32)segments;
        f32 u = 1.0f - t;
        f32 nx = u * u * x0 + 2.0f * u * t * cx + t * t * x1;
        f32 ny = u * u * y0 + 2.0f * u * t * cy + t * t * y1;
        sink_line(sink, px, py, nx, ny);
        px = nx;
        py = ny;
    }
}

static void outline_point(const f32* m, s32 x, s32 y, f32* out_x, f32* out_y) {
    *out_x = m[0] * (f32)x + m[2] * (f32)y + m[4];
    *out_y = m[1] * (f32)x + m[3] * (f32)y + m[5];
}

// Emits one closed contour of points [first, last]. Off-curve points are
// quadratic control points; two consecutive ones imply an on-curve midpoint.
static void outline_contour(OutlineSink* sink, const u8* flags, const s32* xs, const s32* ys,
                            u32 first, u32 last, const f32* m) {
    if (last <= first) return;
    f32 start_x, start_y;
    u32 begin, end;
    if (flags[first] & 1) {
        outline_point(m, xs[first], ys[first], &start_x, &start_y);
        begin = first + 1;
        end = last;
    } else if (flags[last] & 1) {
        outline_point(m, xs[last], ys[last], &start_x, &start_y);
        begin = first;
        end = last - 1;
    } else {
        f32 ax, ay, bx, by;
        outline_point(m, xs[first], ys[first], &ax, &ay);
        outline_point(m, xs[last], ys[last], &bx, &by);
        start_x = 0.5f * (ax + bx);
        start_y = 0.5f * (ay + by);
        begin = first;
        end = last;
    }
    f32 cur_x = start_x;
    f32 cur_y = start_y;
    f32 ctrl_x = 0.0f;
    f32 ctrl_y = 0.0f;
    b32 have_ctrl = 0;
    for (u32 i = begin; i <= end; ++i) {
        f32 px, py;
        outline_point(m, xs[i], ys[i], &px, &py);
        if (flags[i] & 1) {
            if (have_ctrl) sink_quad(sink, cur_x, cur_y, ctrl_x, ctrl_y, px, py);
            else sink_line(sink, cur_x, cur_y, px, py);
            cur_x = px;
            cur_y = py;
            have_ctrl = 0;
        } else {
            if (have_ctrl) {
                f32 mid_x = 0.5f * (ctrl_x + px);
                f32 mid_y = 0.5f * (ctrl_y + py);
                sink_quad(sink, cur_x, cur_y, ctrl_x, ctrl_y, mid_x, mid_y);
                cur_x = mid_x;
                cur_y = mid_y;
            }
            ctrl_x = px;
            ctrl_y = py;
            have_ctrl = 1;
        }
    }
    if (have_ctrl) sink_quad(sink, cur_x, cur_y, ctrl_x, ctrl_y, start_x, start_y);
    else sink_line(sink, cur_x, cur_y, start_x, start_y);
}

static b32 outline_simple(const Font* font, u64 offset, u64 end, u32 contours, const f32* m,
                          Arena* scratch, OutlineSink* sink) {
    const u8* d = font->data;
    u32 size = font->size;
    u64 ends = offset + 10;
    u64 p = ends + 2 * (u64)contours;
    if (p + 2 > end) return 0;
    u32 point_count = rd16(d, size, ends + 2 * (u64)(contours - 1)) + 1;
    p += 2 + (u64)rd16(d, size, p); // skip instructions
    if (p > end) return 0;

    ArenaMark mark = arena_mark(scratch);
    u8* flags = ARENA_PUSH_ARRAY_NOZERO(scratch, u8, point_count);
    s32* xs = ARENA_PUSH_ARRAY_NOZERO(scratch, s32, point_count);
    s32* ys = ARENA_PUSH_ARRAY_NOZERO(scratch, s32, point_count);
    b32 ok = flags && xs && ys;

    for (u32 i = 0; ok && i < point_count;) {
        if (p >= end) { ok = 0; break; }
        u8 flag = d[p++];
        flags[i++] = flag;
        if (flag & 8) {
            if (p >= end) { ok = 0; break; }
            u32 repeat = d[p++];
            while (repeat-- > 0 && i < point_count) flags[i++] = flag;
        }
    }
    s32 x = 0;
    for (u32 i = 0; ok && i < point_count; ++i) {
        u8 flag = flags[i];
        if (flag & 2) {
            if (p >= end) { ok = 0; break; }
            s32 delta = d[p++];
            x += (flag & 16) ? delta : -delta;
        } else if (!(flag & 16)) {
            if (p + 2 > end) { ok = 0; break; }
            x += rd16s(d, size, p);
            p += 2;
        }
        xs[i] = x;
    }
    s32 y = 0;
    for (u32 i = 0; ok && i < point_count; ++i) {
        u8 flag = flags[i];
        if (flag & 4) {
            if (p >= end) { ok = 0; break; }
            s32 delta = d[p++];
            y += (flag & 32) ? delta : -delta;
        } else if (!(flag & 32)) {
            if (p + 2 > end) { ok = 0; break; }
            y += rd16s(d, size, p);
            p += 2;
        }
        ys[i] = y;
    }
    u32 first = 0;
    for (u32 c = 0; ok && c < contours; ++c) {
        u32 last = rd16(d, size, ends + 2 * (u64)c);
        if (last < first || last >= point_count) { ok = 0; break; }
        outline_contour(sink, flags, xs, ys, first, last, m);
        first = last + 1;
    }
    arena_restore(mark);
    return ok;
}

static b32 outline_glyph(const Font* font, u32 glyph, const f32* m, u32 depth, Arena* scratch, OutlineSink* sink) {
    if (glyph >= font->glyph_count || depth > FONT_MAX_COMPOSITE_DEPTH) return 0;
    if (++sink->components > FONT_MAX_COMPONENTS) return 0;
    const u8* d = font->data;
    u32 size = font->size;
    u64 start, stop;
    if (font->loca_long) {
        start = rd32(d, size, (u64)font->loca + 4 * (u64)glyph);
        stop = rd32(d, size, (u64)font->loca + 4 * (u64)glyph + 4);
    } else {
        start = 2 * (u64)rd16(d, size, (u64)font->loca + 2 * (u64)glyph);
        stop = 2 * (u64)rd16(d, size, (u64)font->loca + 2 * (u64)glyph + 2);
    }
    if (stop == start) return 1; // blank glyph
    if (stop < start || stop > font->glyf_len || stop - start < 10) return 0;
    u64 offset = (u64)font->glyf + start;
    u64 end = (u64)font->glyf + stop;

    s32 contours = rd16s(d, size, offset);
    if (contours > 0) return outline_simple(font, offset, end, (u32)contours, m, scratch, sink);
    if (contours == 0) return 1;

    u64 p = offset + 10;
    for (;;) {
        if (p + 4 > end) return 0;
        u32 flags = rd16(d, size, p);
        u32 component = rd16(d, size, p + 2);
        p += 4;
        s32 arg1, arg2;
        if (flags & 0x0001) { // ARG_1_AND_2_ARE_WORDS
            arg1 = rd16s(d, size, p);
            arg2 = rd16s(d, size, p + 2);
            p += 4;
        } else {
            arg1 = (s32)(s8)(u8)rd8(d, size, p);
            arg2 = (s32)(s8)(u8)rd8(d, size, p + 1);
            p += 2;
        }
        f32 a = 1.0f, b = 0.0f, c = 0.0f, e = 1.0f;
        if (flags & 0x0008) { // WE_HAVE_A_SCALE
            a = e = rd_f2dot14(d, size, p);
            p += 2;
        } else if (flags & 0x0040) { // WE_HAVE_AN_X_AND_Y_SCALE
            a = rd_f2dot14(d, size, p);
            e = rd_f2dot14(d, size, p + 2);
            p += 4;
        } else if (flags & 0x0080) { // WE_HAVE_A_TWO_BY_TWO
            a = rd_f2dot14(d, size, p);
            b = rd_f2dot14(d, size, p + 2);
            c = rd_f2dot14(d, size, p + 4);
            e = rd_f2dot14(d, size, p + 6);
            p += 8;
        }
        if (p > end) return 0;
        // Point-matched placement (ARGS_ARE_XY_VALUES clear) is not supported;
        // such components are drawn unshifted.
        f32 dx = (flags & 0x0002) ? (f32)arg1 : 0.0f;
        f32 dy = (flags & 0x0002) ? (f32)arg2 : 0.0f;
        if (flags & 0x0800) { // SCALED_COMPONENT_OFFSET
            f32 sx = a * dx + c * dy;
            f32 sy = b * dx + e * dy;
            dx = sx;
            dy = sy;
        }
        f32 child[6];
        child[0] = m[0] * a + m[2] * b;
        child[1] = m[1] * a + m[3] * b;
        child[2] = m[0] * c + m[2] * e;
        child[3] = m[1] * c + m[3] * e;
        child[4] = m[0] * dx + m[2] * dy + m[4];
        child[5] = m[1] * dx + m[3] * dy + m[5];
        if (!outline_glyph(font, component, child, depth + 1, scratch, sink)) return 0;
        if (!(flags & 0x0020)) break; // MORE_COMPONENTS
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Rasterization.
//
// Each line adds its signed area contribution to the cells it crosses; a
// running sum along each row then yields the exact covered area of every
// pixel (the approach of Raph Levien's font-rs).

static void raster_add(f32* row, u32 width, s32 x, f32 value) {
    if ((u32)x < width) row[x] += value;
}

static void raster_line(f32* accumulation, u32 width, u32 height, f32 x0, f32 y0, f32 x1, f32 y1) {
    if (y0 == y1) return;
    f32 dir = 1.0f;
    if (y0 > y1) {
        dir = -1.0f;
        f32 tx = x0, ty = y0;
        x0 = x1;
        y0 = y1;
        x1 = tx;
        y1 = ty;
    }
    f32 dxdy = (x1 - x0) / (y1 - y0);
    f32 x = x0;
    if (y0 < 0.0f) {
        x -= y0 * dxdy;
        y0 = 0.0f;
    }
    if (y1 > (f32)height) y1 = (f32)height;
    if (y0 >= y1) return;
    s32 y_end = (s32)ceilf(y1);
    for (s32 y = (s32)y0; y < y_end; ++y) {
        f32* row = accumulation + (u64)y * width;
        f32 dy = MIN((f32)(y + 1), y1) - MAX((f32)y, y0);
        f32 x_next = x + dxdy * dy;
        f32 d = dy * dir;
        f32 xa = x < x_next ? x : x_next;
        f32 xb = x < x_next ? x_next : x;
        f32 xa_floor = floorf(xa);
        s32 xa_i = (s32)xa_floor;
        f32 xb_ceil = ceilf(xb);
        s32 xb_i = (s32)xb_ceil;
        if (xb_i <= xa_i + 1) {
            f32 mid = 0.5f * (x + x_next) - xa_floor;
            raster_add(row, width, xa_i, d - d * mid);
            raster_add(row, width, xa_i + 1, d * mid);
        } else {
            f32 s = 1.0f / (xb - xa);
            f32 xa_frac = xa - xa_floor;
            f32 a0 = 0.5f * s * (1.0f - xa_frac) * (1.0f - xa_frac);
            f32 xb_frac = xb - xb_ceil + 1.0f;
            f32 am = 0.5f * s * xb_frac * xb_frac;
            raster_add(row, width, xa_i, d * a0);
            if (xb_i == xa_i + 2) {
                raster_add(row, width, xa_i + 1, d * (1.0f - a0 - am));
            } else {
                f32 a1 = s * (1.5f - xa_frac);
                raster_add(row, width, xa_i + 1, d * (a1 - a0));
                for (s32 xi = xa_i + 2; xi < xb_i - 1; ++xi) raster_add(row, width, xi, d * s);
                f32 a2 = a1 + (f32)(xb_i - xa_i - 3) * s;
                raster_add(row, width, xb_i - 1, d * (1.0f - a2 - am));
            }
            raster_add(row, width, xb_i, d * am);
        }
        x = x_next;
    }
}

void font_rasterize_lines(const FontLine* lines, u32 line_count, u32 width, u32 height,
                          f32* accumulation, u8* out_pixels) {
    u64 cells = (u64)width * height;
    memset(accumulation, 0, (size_t)(cells * sizeof(f32)));
    for (u32 i = 0; i < line_count; ++i) {
        const FontLine* line = &lines[i];
        raster_line(accumulation, width, height, line->x0, line->y0, line->x1, line->y1);
    }
    for (u32 y = 0; y < height; ++y) {
        const f32* row = accumulation + (u64)y * width;
        u8* out = out_pixels + (u64)y * width;
        f32 sum = 0.0f;
        for (u32 x = 0; x < width; ++x) {
            sum += row[x];
            f32 coverage = fabsf(sum);
            if (coverage > 1.0f) coverage = 1.0f;
            out[x] = (u8)(coverage * 255.0f + 0.5f);
        }
    }
}

b32 font_rasterize_glyph(const Font* font, u32 glyph, f32 pixels_per_em, f32 subpixel_x,
                         Arena* scratch, GlyphBitmap* out) {
    memset(out, 0, sizeof(*out));
    if (!(pixels_per_em > 0.0f && pixels_per_em <= 4096.0f)) return 0;
    if (!(subpixel_x >= 0.0f && subpixel_x <= 1.0f)) return 0;
    f32 scale = font_scale(font, pixels_per_em);
    OutlineSink sink;
    memset(&sink, 0, sizeof(sink));
    sink.lines = ARENA_PUSH_ARRAY_NOZERO(scratch, FontLine, FONT_MAX_LINES);
    if (!sink.lines) return 0;
    sink.capacity = FONT_MAX_LINES;
    f32 m[6] = { scale, 0.0f, 0.0f, -scale, subpixel_x, 0.0f };
    if (!outline_glyph(font, glyph, m, 0, scratch, &sink) || sink.overflow) return 0;
    if (sink.count == 0) return 1;

    f32 min_x = sink.lines[0].x0, max_x = min_x;
    f32 min_y = sink.lines[0].y0, max_y = min_y;
    for (u32 i = 0; i < sink.count; ++i) {
        const FontLine* line = &sink.lines[i];
        min_x = MIN(min_x, MIN(line->x0, line->x1));
        max_x = MAX(max_x, MAX(line->x0, line->x1));
        min_y = MIN(min_y, MIN(line->y0, line->y1));
        max_y = MAX(max_y, MAX(line->y0, line->y1));
    }
    const f32 limit = (f32)(FONT_MAX_GLYPH_PIXELS * 4);
    if (!(min_x > -limit && max_x < limit && min_y > -limit && max_y < limit)) return 0;
    s32 left = (s32)floorf(min_x) - 1;
    s32 top = (s32)floorf(min_y) - 1;
    s32 right = (s32)ceilf(max_x) + 1;
    s32 bottom = (s32)ceilf(max_y) + 1;
    u32 width = (u32)(right - left);
    u32 height = (u32)(bottom - top);
    if (width > FONT_MAX_GLYPH_PIXELS || height > FONT_MAX_GLYPH_PIXELS) return 0;
    for (u32 i = 0; i < sink.count; ++i) {
        FontLine* line = &sink.lines[i];
        line->x0 -= (f32)left;
        line->x1 -= (f32)left;
        line->y0 -= (f32)top;
        line->y1 -= (f32)top;
    }
    f32* accumulation = ARENA_PUSH_ARRAY_NOZERO(scratch, f32, (u64)width * height);
    u8* pixels = ARENA_PUSH_ARRAY_NOZERO(scratch, u8, (u64)width * height);
    if (!accumulation || !pixels) return 0;
    font_rasterize_lines(sink.lines, sink.count, width, height, accumulation, pixels);
    out->pixels = pixels;
    out->width = width;
    out->height = height;
    out->left = left;
    out->top = top;
    return 1;
}
