// test_font.h - builds small TrueType fonts in memory for tests.
//
// The fonts are written from the TrueType specification (not from what the
// parser happens to accept) so the tests do not depend on font files installed
// on the machine. Glyphs (1000 units per em):
//   0 .notdef  rectangle with a rectangular hole
//   1 square   (0,0)-(500,700), encoded with a repeated flag
//   2 ring     circle of radius 250 with a hole of radius 125, all points
//              off-curve (implied on-curve midpoints)
//   3 triangle (0,0) (500,0) (250,700), short coordinate deltas
//   4 composite: glyph 1 scaled by 0.5 plus glyph 3 moved right by 500
//   5 blank    (a space: no outline)
//   6 blob     four off-curve points, the contour starts off-curve
// Character map: ' ' -> 5, 'A'..'E' -> 1 2 3 4 6, 'a'..'z' -> 1 2 3 6 repeating.
// With the format 12 table, U+00E9 -> 3 and U+1F600 -> 2 as well.
// Kerning: (1, 2) = -100 and (3, 3) = -50 units.
#pragma once

#include <math.h>

#include "base.h"

#define TEST_FONT_GLYPHS 7
#define TEST_FONT_UNITS_PER_EM 1000

struct TestFontWriter {
    u8* data;
    u32 size;
    u32 capacity;
};

struct TestFontOptions {
    b32 long_loca;
    b32 cmap12;
    b32 kern;
    s16 ascender;
};

struct TestPoint {
    s32 x;
    s32 y;
    b32 on;
};

static inline void tfw_u8(TestFontWriter* w, u32 v) {
    if (w->size < w->capacity) w->data[w->size] = (u8)v;
    ++w->size;
}

static inline void tfw_u16(TestFontWriter* w, u32 v) {
    tfw_u8(w, (v >> 8) & 0xFF);
    tfw_u8(w, v & 0xFF);
}

static inline void tfw_u32(TestFontWriter* w, u32 v) {
    tfw_u16(w, v >> 16);
    tfw_u16(w, v & 0xFFFF);
}

static inline void tfw_pad4(TestFontWriter* w) {
    while (w->size & 3) tfw_u8(w, 0);
}

static inline void tfw_patch32(TestFontWriter* w, u32 offset, u32 v) {
    if (offset + 4 > w->capacity) return;
    w->data[offset] = (u8)(v >> 24);
    w->data[offset + 1] = (u8)(v >> 16);
    w->data[offset + 2] = (u8)(v >> 8);
    w->data[offset + 3] = (u8)v;
}

// Outlines of the simple glyphs (contours closed implicitly).
static inline u32 test_glyph_points(u32 glyph, TestPoint* points, u32* ends, u32* contour_count) {
    u32 n = 0;
    u32 c = 0;
#define TP(px, py, pon) do { points[n].x = (px); points[n].y = (py); points[n].on = (pon); ++n; } while (0)
    if (glyph == 0) {
        TP(50, 0, 1); TP(50, 700, 1); TP(450, 700, 1); TP(450, 0, 1); ends[c++] = n - 1;
        TP(100, 50, 1); TP(400, 50, 1); TP(400, 650, 1); TP(100, 650, 1); ends[c++] = n - 1;
    } else if (glyph == 1) {
        TP(0, 0, 1); TP(0, 700, 1); TP(500, 700, 1); TP(500, 0, 1); ends[c++] = n - 1;
    } else if (glyph == 2) {
        // Octagon of control points at radius r / cos(22.5 deg): the implied
        // midpoints lie on the circle. Outer clockwise, inner counterclockwise.
        const f64 pi = 3.14159265358979323846;
        for (u32 ring = 0; ring < 2; ++ring) {
            f64 radius = (ring == 0 ? 250.0 : 125.0) / cos(pi / 8.0);
            for (u32 k = 0; k < 8; ++k) {
                f64 angle = pi / 8.0 + (ring == 0 ? -1.0 : 1.0) * (f64)k * pi / 4.0;
                TP((s32)floor(250.0 + radius * cos(angle) + 0.5), (s32)floor(350.0 + radius * sin(angle) + 0.5), 0);
            }
            ends[c++] = n - 1;
        }
    } else if (glyph == 3) {
        TP(0, 0, 1); TP(250, 700, 1); TP(500, 0, 1); ends[c++] = n - 1;
    } else if (glyph == 6) {
        TP(0, 350, 0); TP(250, 700, 0); TP(500, 350, 0); TP(250, 0, 0); ends[c++] = n - 1;
    }
#undef TP
    *contour_count = c;
    return n;
}

static inline void test_font_write_simple_glyph(TestFontWriter* w, u32 glyph, b32 short_deltas) {
    TestPoint points[32];
    u32 ends[4];
    u32 contours = 0;
    u32 n = test_glyph_points(glyph, points, ends, &contours);
    s32 x_min = points[0].x, x_max = points[0].x, y_min = points[0].y, y_max = points[0].y;
    for (u32 i = 0; i < n; ++i) {
        x_min = MIN(x_min, points[i].x);
        x_max = MAX(x_max, points[i].x);
        y_min = MIN(y_min, points[i].y);
        y_max = MAX(y_max, points[i].y);
    }
    tfw_u16(w, contours);
    tfw_u16(w, (u32)(u16)x_min);
    tfw_u16(w, (u32)(u16)y_min);
    tfw_u16(w, (u32)(u16)x_max);
    tfw_u16(w, (u32)(u16)y_max);
    for (u32 c = 0; c < contours; ++c) tfw_u16(w, ends[c]);
    tfw_u16(w, 0); // no instructions

    u8 flags[32];
    s32 previous_x = 0, previous_y = 0;
    for (u32 i = 0; i < n; ++i) {
        s32 dx = points[i].x - previous_x;
        s32 dy = points[i].y - previous_y;
        u8 flag = points[i].on ? 1 : 0;
        if (dx == 0) flag |= 16;
        else if (short_deltas && dx > -256 && dx < 256) flag |= (u8)(2 | (dx > 0 ? 16 : 0));
        if (dy == 0) flag |= 32;
        else if (short_deltas && dy > -256 && dy < 256) flag |= (u8)(4 | (dy > 0 ? 32 : 0));
        flags[i] = flag;
        previous_x = points[i].x;
        previous_y = points[i].y;
    }
    // Flags, compressed with the repeat bit.
    for (u32 i = 0; i < n;) {
        u32 run = 1;
        while (i + run < n && flags[i + run] == flags[i] && run < 255) ++run;
        if (run > 1) {
            tfw_u8(w, flags[i] | 8);
            tfw_u8(w, run - 1);
        } else {
            tfw_u8(w, flags[i]);
        }
        i += run;
    }
    previous_x = 0;
    for (u32 i = 0; i < n; ++i) {
        s32 dx = points[i].x - previous_x;
        previous_x = points[i].x;
        if (flags[i] & 2) tfw_u8(w, (u32)(dx < 0 ? -dx : dx));
        else if (!(flags[i] & 16)) tfw_u16(w, (u32)(u16)(s16)dx);
    }
    previous_y = 0;
    for (u32 i = 0; i < n; ++i) {
        s32 dy = points[i].y - previous_y;
        previous_y = points[i].y;
        if (flags[i] & 4) tfw_u8(w, (u32)(dy < 0 ? -dy : dy));
        else if (!(flags[i] & 32)) tfw_u16(w, (u32)(u16)(s16)dy);
    }
}

static inline void test_font_write_composite(TestFontWriter* w) {
    tfw_u16(w, 0xFFFF); // -1 contours
    tfw_u16(w, 0);
    tfw_u16(w, 0);
    tfw_u16(w, 1000);
    tfw_u16(w, 700);
    // Glyph 1 at half size: byte arguments, XY values, a scale, more follow.
    tfw_u16(w, 0x0002 | 0x0008 | 0x0020);
    tfw_u16(w, 1);
    tfw_u8(w, 0);
    tfw_u8(w, 0);
    tfw_u16(w, 0x2000); // 0.5 in F2Dot14
    // Glyph 3 moved right by 500: word arguments.
    tfw_u16(w, 0x0001 | 0x0002);
    tfw_u16(w, 3);
    tfw_u16(w, 500);
    tfw_u16(w, 0);
}

static inline u32 test_font_advance(u32 glyph) {
    if (glyph == 4) return 1000;
    if (glyph == 5) return 300;
    return 600;
}

// Code point -> glyph mapping shared by both cmap formats.
static inline u32 test_font_map(u32 cp, b32 cmap12) {
    static const u8 upper[5] = { 1, 2, 3, 4, 6 };
    static const u8 lower[4] = { 1, 2, 3, 6 };
    if (cp == ' ') return 5;
    if (cp >= 'A' && cp <= 'E') return upper[cp - 'A'];
    if (cp >= 'a' && cp <= 'z') return lower[(cp - 'a') % 4];
    if (cmap12 && cp == 0xE9) return 3;
    if (cmap12 && cp == 0x1F600) return 2;
    return 0;
}

// Appends one complete font (table directory and tables) at the next 4 byte
// boundary and returns its offset. Table offsets are absolute in the file.
static inline u32 test_font_write(TestFontWriter* w, const TestFontOptions* options) {
    tfw_pad4(w);
    u32 base = w->size;
    const u32 table_count = options->kern ? 8 : 7;
    static const char* const tags[8] = { "cmap", "glyf", "head", "hhea", "hmtx", "kern", "loca", "maxp" };
    tfw_u32(w, 0x00010000);
    tfw_u16(w, table_count);
    tfw_u16(w, 0);
    tfw_u16(w, 0);
    tfw_u16(w, 0);
    u32 records = w->size;
    for (u32 i = 0; i < table_count * 4; ++i) tfw_u32(w, 0);
    u32 table_offsets[8];
    u32 table_lengths[8];
    u32 glyph_offsets[TEST_FONT_GLYPHS + 1];

    for (u32 t = 0; t < 8; ++t) {
        if (t == 5 && !options->kern) continue;
        tfw_pad4(w);
        u32 start = w->size;
        if (t == 0) { // cmap
            tfw_u16(w, 0);
            tfw_u16(w, options->cmap12 ? 2 : 1);
            tfw_u16(w, 3);
            tfw_u16(w, 1);
            u32 format4_record = w->size;
            tfw_u32(w, 0);
            u32 format12_record = 0;
            if (options->cmap12) {
                tfw_u16(w, 3);
                tfw_u16(w, 10);
                format12_record = w->size;
                tfw_u32(w, 0);
            }
            // Format 4: segments ' ', 'A'-'E' and 'a'-'z' through glyphIdArray, end.
            tfw_patch32(w, format4_record, w->size - start);
            u32 seg_count = 4;
            u32 glyph_ids = 5 + 26;
            tfw_u16(w, 4);
            tfw_u16(w, 16 + seg_count * 8 + glyph_ids * 2);
            tfw_u16(w, 0);
            tfw_u16(w, seg_count * 2);
            tfw_u16(w, 8); // searchRange, entrySelector, rangeShift for 4 segments
            tfw_u16(w, 2);
            tfw_u16(w, 0);
            const u32 starts[4] = { ' ', 'A', 'a', 0xFFFF };
            const u32 stops[4] = { ' ', 'E', 'z', 0xFFFF };
            for (u32 s = 0; s < seg_count; ++s) tfw_u16(w, stops[s]);
            tfw_u16(w, 0);
            for (u32 s = 0; s < seg_count; ++s) tfw_u16(w, starts[s]);
            tfw_u16(w, (u32)(u16)(5 - ' '));
            tfw_u16(w, 0);
            tfw_u16(w, 0);
            tfw_u16(w, 1);
            // idRangeOffset: bytes from this entry to the segment's first glyph id.
            tfw_u16(w, 0);
            tfw_u16(w, (seg_count - 1) * 2);
            tfw_u16(w, (seg_count - 2) * 2 + 5 * 2);
            tfw_u16(w, 0);
            for (u32 cp = 'A'; cp <= 'E'; ++cp) tfw_u16(w, test_font_map(cp, 0));
            for (u32 cp = 'a'; cp <= 'z'; ++cp) tfw_u16(w, test_font_map(cp, 0));
            if (options->cmap12) {
                tfw_patch32(w, format12_record, w->size - start);
                u32 groups = 1 + 5 + 26 + 2;
                tfw_u16(w, 12);
                tfw_u16(w, 0);
                tfw_u32(w, 16 + groups * 12);
                tfw_u32(w, 0);
                tfw_u32(w, groups);
                const u32 extra[2] = { 0xE9, 0x1F600 };
                u32 codes[34];
                u32 k = 0;
                codes[k++] = ' ';
                for (u32 cp = 'A'; cp <= 'E'; ++cp) codes[k++] = cp;
                for (u32 cp = 'a'; cp <= 'z'; ++cp) codes[k++] = cp;
                codes[k++] = extra[0];
                codes[k++] = extra[1];
                for (u32 i = 0; i < k; ++i) {
                    tfw_u32(w, codes[i]);
                    tfw_u32(w, codes[i]);
                    tfw_u32(w, test_font_map(codes[i], 1));
                }
            }
        } else if (t == 1) { // glyf
            for (u32 g = 0; g < TEST_FONT_GLYPHS; ++g) {
                glyph_offsets[g] = w->size - start;
                if (g == 4) test_font_write_composite(w);
                else if (g != 5) test_font_write_simple_glyph(w, g, g == 3);
                while (w->size & 1) tfw_u8(w, 0);
            }
            glyph_offsets[TEST_FONT_GLYPHS] = w->size - start;
        } else if (t == 2) { // head
            tfw_u32(w, 0x00010000);
            tfw_u32(w, 0x00010000);
            tfw_u32(w, 0);
            tfw_u32(w, 0x5F0F3CF5);
            tfw_u16(w, 0);
            tfw_u16(w, TEST_FONT_UNITS_PER_EM);
            for (u32 i = 0; i < 4; ++i) tfw_u32(w, 0); // created, modified
            tfw_u16(w, 0);
            tfw_u16(w, (u32)(u16)(s16)-200);
            tfw_u16(w, 1000);
            tfw_u16(w, 700);
            tfw_u16(w, 0);
            tfw_u16(w, 8);
            tfw_u16(w, 2);
            tfw_u16(w, options->long_loca ? 1 : 0);
            tfw_u16(w, 0);
        } else if (t == 3) { // hhea
            tfw_u32(w, 0x00010000);
            tfw_u16(w, (u32)(u16)options->ascender);
            tfw_u16(w, (u32)(u16)(s16)-200);
            tfw_u16(w, 100);
            tfw_u16(w, 1000);
            for (u32 i = 0; i < 11; ++i) tfw_u16(w, 0); // offsets 12..33
            tfw_u16(w, TEST_FONT_GLYPHS);                // numberOfHMetrics
        } else if (t == 4) { // hmtx
            for (u32 g = 0; g < TEST_FONT_GLYPHS; ++g) {
                tfw_u16(w, test_font_advance(g));
                tfw_u16(w, 0);
            }
        } else if (t == 5) { // kern
            tfw_u16(w, 0);
            tfw_u16(w, 1);
            tfw_u16(w, 0);
            tfw_u16(w, 14 + 2 * 6);
            tfw_u16(w, 0x0001);
            tfw_u16(w, 2);
            tfw_u16(w, 12);
            tfw_u16(w, 1);
            tfw_u16(w, 0);
            tfw_u16(w, 1);
            tfw_u16(w, 2);
            tfw_u16(w, (u32)(u16)(s16)-100);
            tfw_u16(w, 3);
            tfw_u16(w, 3);
            tfw_u16(w, (u32)(u16)(s16)-50);
        } else if (t == 6) { // loca
            for (u32 g = 0; g <= TEST_FONT_GLYPHS; ++g) {
                if (options->long_loca) tfw_u32(w, glyph_offsets[g]);
                else tfw_u16(w, glyph_offsets[g] / 2);
            }
        } else if (t == 7) { // maxp
            tfw_u32(w, 0x00005000);
            tfw_u16(w, TEST_FONT_GLYPHS);
        }
        table_offsets[t] = start;
        table_lengths[t] = w->size - start;
    }
    u32 record = 0;
    for (u32 t = 0; t < 8; ++t) {
        if (t == 5 && !options->kern) continue;
        u32 at = records + 16 * record++;
        const char* tag = tags[t];
        tfw_patch32(w, at, ((u32)(u8)tag[0] << 24) | ((u32)(u8)tag[1] << 16) | ((u32)(u8)tag[2] << 8) | (u32)(u8)tag[3]);
        tfw_patch32(w, at + 8, table_offsets[t]);
        tfw_patch32(w, at + 12, table_lengths[t]);
    }
    tfw_pad4(w);
    return base;
}

static inline TestFontOptions test_font_default_options(void) {
    TestFontOptions options;
    options.long_loca = 0;
    options.cmap12 = 1;
    options.kern = 1;
    options.ascender = 800;
    return options;
}

// A plain .ttf with the default options. Returns the size in bytes.
static inline u32 test_font_build(u8* data, u32 capacity) {
    TestFontWriter w;
    w.data = data;
    w.size = 0;
    w.capacity = capacity;
    TestFontOptions options = test_font_default_options();
    test_font_write(&w, &options);
    return w.size <= capacity ? w.size : 0;
}

// A .ttc with two faces: the default font and one with long loca offsets,
// only a format 4 cmap, no kerning and an ascender of 900.
static inline u32 test_font_build_collection(u8* data, u32 capacity) {
    TestFontWriter w;
    w.data = data;
    w.size = 0;
    w.capacity = capacity;
    tfw_u32(&w, 0x74746366); // 'ttcf'
    tfw_u32(&w, 0x00010000);
    tfw_u32(&w, 2);
    tfw_u32(&w, 0);
    tfw_u32(&w, 0);
    TestFontOptions first = test_font_default_options();
    TestFontOptions second = first;
    second.long_loca = 1;
    second.cmap12 = 0;
    second.kern = 0;
    second.ascender = 900;
    tfw_patch32(&w, 12, test_font_write(&w, &first));
    tfw_patch32(&w, 16, test_font_write(&w, &second));
    return w.size <= capacity ? w.size : 0;
}

// Exact area (in font units squared) enclosed by a simple glyph outline,
// treating off-curve points as quadratic control points. Holes count
// negatively when they wind the other way.
static inline f64 test_glyph_area(u32 glyph) {
    TestPoint points[32];
    u32 ends[4];
    u32 contours = 0;
    test_glyph_points(glyph, points, ends, &contours);
    f64 area = 0.0;
    u32 first = 0;
    for (u32 c = 0; c < contours; ++c) {
        u32 last = ends[c];
        u32 count = last - first + 1;
        // Expand to an on/off sequence starting at an on-curve point.
        f64 xs[64], ys[64];
        b32 on[64];
        u32 m = 0;
        for (u32 k = 0; k < count; ++k) {
            const TestPoint* p = &points[first + k];
            const TestPoint* q = &points[first + (k + 1) % count];
            xs[m] = p->x;
            ys[m] = p->y;
            on[m++] = p->on;
            if (!p->on && !q->on) {
                xs[m] = 0.5 * (p->x + q->x);
                ys[m] = 0.5 * (p->y + q->y);
                on[m++] = 1;
            }
        }
        u32 start = 0;
        while (start < m && !on[start]) ++start;
        f64 contour_area = 0.0;
        for (u32 k = 0; k < m;) {
            u32 i0 = (start + k) % m;
            u32 i1 = (start + k + 1) % m;
            if (on[i1]) {
                contour_area += xs[i0] * ys[i1] - xs[i1] * ys[i0];
                k += 1;
            } else {
                u32 i2 = (start + k + 2) % m;
                // Chord plus the parabolic segment (2/3 of the control triangle).
                contour_area += xs[i0] * ys[i2] - xs[i2] * ys[i0];
                f64 triangle = (xs[i1] - xs[i0]) * (ys[i2] - ys[i0]) - (xs[i2] - xs[i0]) * (ys[i1] - ys[i0]);
                contour_area += 2.0 / 3.0 * triangle;
                k += 2;
            }
        }
        area += 0.5 * contour_area;
        first = last + 1;
    }
    return area < 0.0 ? -area : area;
}
