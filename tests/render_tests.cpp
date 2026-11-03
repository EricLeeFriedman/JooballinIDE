// render_tests.cpp - tests for fonts, the glyph atlas, draw lists and the
// software reference renderer (every platform).
//
// They describe what the user interface needs: correct and robust glyph
// coverage from TrueType outlines, a glyph cache that never grows and never
// drops glyphs of the frame being drawn, draw lists that batch by clip
// rectangle and cull off-screen text, and pixel-exact rendering rules shared
// with the Direct3D backend.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "base/arena.h"
#include "render/draw.h"
#include "render/font.h"
#include "render/glyph_atlas.h"
#include "render/ico.h"
#include "base/platform.h"
#include "render/render_cpu.h"
#include "ui/ui_memory.h"

#include "test_font.h"
#include "test_png.h"
#include "test_scene.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                             \
    } while (0)

static Arena g_arena;
static u8 g_font_data[16384];
static u32 g_font_size;
static Font g_font;

static u32 coverage_sum(const GlyphBitmap* bitmap) {
    u32 sum = 0;
    for (u32 i = 0; i < bitmap->width * bitmap->height; ++i) sum += bitmap->pixels[i];
    return sum;
}

static u32 be16_at(const u8* data, u32 offset) {
    return ((u32)data[offset] << 8) | data[offset + 1];
}

// ---------------------------------------------------------------------------
// Fonts

static void test_font_metrics_and_mapping(void) {
    CHECK(font_face_count(g_font_data, g_font_size) == 1);
    Font font;
    CHECK(font_init(&font, g_font_data, g_font_size, 0));
    CHECK(font.units_per_em == 1000);
    CHECK(font.glyph_count == TEST_FONT_GLYPHS);
    CHECK(font.ascender == 800 && font.descender == -200 && font.line_gap == 100);
    CHECK(font_glyph_index(&font, ' ') == 5);
    CHECK(font_glyph_index(&font, 'A') == 1);
    CHECK(font_glyph_index(&font, 'D') == 4);
    CHECK(font_glyph_index(&font, 'E') == 6);
    CHECK(font_glyph_index(&font, 'a') == 1);
    CHECK(font_glyph_index(&font, 'e') == 1);
    CHECK(font_glyph_index(&font, 'z') == 2);
    CHECK(font_glyph_index(&font, '!') == 0);
    // The format 12 table is preferred: it maps code points format 4 lacks.
    CHECK(font_glyph_index(&font, 0xE9) == 3);
    CHECK(font_glyph_index(&font, 0x1F600) == 2);
    CHECK(font_glyph_index(&font, 0x20AC) == 0);
    CHECK(font_glyph_index(&font, 0x110000) == 0);
    CHECK(font_glyph_advance(&font, 1) == 600);
    CHECK(font_glyph_advance(&font, 4) == 1000);
    CHECK(font_glyph_advance(&font, 5) == 300);
    CHECK(font_glyph_advance(&font, 99) == 0);
    CHECK(font_kerning(&font, 1, 2) == -100);
    CHECK(font_kerning(&font, 3, 3) == -50);
    CHECK(font_kerning(&font, 2, 1) == 0);
    CHECK(fabsf(font_scale(&font, 10.0f) - 0.01f) < 1e-7f);
    CHECK(font.fast_glyph['A'] == 1 && font.fast_advance[' '] == 300);
}

static void test_font_collection_faces(void) {
    static u8 data[40000];
    u32 size = test_font_build_collection(data, sizeof(data));
    CHECK(size > 0);
    CHECK(font_face_count(data, size) == 2);
    Font first, second, third;
    CHECK(font_init(&first, data, size, 0));
    CHECK(font_init(&second, data, size, 1));
    CHECK(!font_init(&third, data, size, 2));
    CHECK(first.ascender == 800 && second.ascender == 900);
    CHECK(!first.loca_long && second.loca_long);
    CHECK(font_glyph_index(&first, 0xE9) == 3);
    CHECK(font_glyph_index(&second, 0xE9) == 0); // format 4 only
    CHECK(font_glyph_index(&second, 'B') == 2);
    CHECK(font_kerning(&second, 1, 2) == 0);
    // Long and short loca offsets describe the same outlines.
    for (u32 glyph = 0; glyph < TEST_FONT_GLYPHS; ++glyph) {
        ArenaMark mark = arena_mark(&g_arena);
        GlyphBitmap a, b;
        CHECK(font_rasterize_glyph(&first, glyph, 20.0f, 0.5f, &g_arena, &a));
        CHECK(font_rasterize_glyph(&second, glyph, 20.0f, 0.5f, &g_arena, &b));
        CHECK(a.width == b.width && a.height == b.height && a.left == b.left && a.top == b.top);
        CHECK(a.width == 0 || memcmp(a.pixels, b.pixels, a.width * a.height) == 0);
        arena_restore(mark);
    }
}

static void test_font_rejects_other_data(void) {
    Font font;
    static const u8 otto[64] = { 'O', 'T', 'T', 'O', 0, 1 };
    static const u8 junk[64] = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    CHECK(font_face_count(0, 0) == 0);
    CHECK(!font_init(&font, 0, 0, 0));
    CHECK(!font_init(&font, otto, sizeof(otto), 0));
    CHECK(!font_init(&font, junk, sizeof(junk), 0));
    CHECK(!font_init(&font, g_font_data, 11, 0));
}

static void test_rasterizer_square_is_exact(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphBitmap bitmap;
    // Glyph 1 is 500 x 700 units: 5 x 7 pixels at 10 pixels per em.
    CHECK(font_rasterize_glyph(&g_font, 1, 10.0f, 0.0f, &g_arena, &bitmap));
    CHECK(bitmap.width == 7 && bitmap.height == 9);
    CHECK(bitmap.left == -1 && bitmap.top == -8);
    b32 exact = bitmap.pixels != 0;
    for (u32 y = 0; exact && y < bitmap.height; ++y) {
        for (u32 x = 0; x < bitmap.width; ++x) {
            b32 inside = x >= 1 && x <= 5 && y >= 1 && y <= 7;
            if (bitmap.pixels[y * bitmap.width + x] != (inside ? 255 : 0)) exact = 0;
        }
    }
    CHECK(exact);
    // A quarter pixel shift splits the edge columns 3:1 and keeps the area.
    CHECK(font_rasterize_glyph(&g_font, 1, 10.0f, 0.25f, &g_arena, &bitmap));
    CHECK(bitmap.width == 8 && bitmap.left == -1);
    CHECK(bitmap.pixels[4 * bitmap.width + 1] == 191);
    CHECK(bitmap.pixels[4 * bitmap.width + 2] == 255);
    CHECK(bitmap.pixels[4 * bitmap.width + 6] == 64);
    CHECK(coverage_sum(&bitmap) == 35 * 255);
    arena_restore(mark);
}

static void test_rasterizer_lines_are_exact(void) {
    // Two vertical edges at x = 1.5 and 3.5 between rows 1 and 3.
    FontLine lines[2] = { { 1.5f, 1.0f, 1.5f, 3.0f }, { 3.5f, 3.0f, 3.5f, 1.0f } };
    f32 accumulation[5 * 4];
    u8 pixels[5 * 4];
    font_rasterize_lines(lines, 2, 5, 4, accumulation, pixels);
    static const u8 expected[5 * 4] = {
        0, 0,   0,   0,   0,
        0, 128, 255, 128, 0,
        0, 128, 255, 128, 0,
        0, 0,   0,   0,   0,
    };
    CHECK(memcmp(pixels, expected, sizeof(expected)) == 0);
    // A right triangle covering half of a 2 x 2 square.
    FontLine triangle[3] = { { 1.0f, 1.0f, 3.0f, 3.0f }, { 3.0f, 3.0f, 1.0f, 3.0f }, { 1.0f, 3.0f, 1.0f, 1.0f } };
    font_rasterize_lines(triangle, 3, 5, 4, accumulation, pixels);
    u32 sum = 0;
    for (u32 i = 0; i < 20; ++i) sum += pixels[i];
    CHECK(sum >= 2 * 255 - 2 && sum <= 2 * 255 + 2);
    CHECK(pixels[1 * 5 + 1] == 128 && pixels[2 * 5 + 1] == 255 && pixels[1 * 5 + 2] == 0);
}

static void test_rasterizer_preserves_outline_area(void) {
    const u32 glyphs[5] = { 0, 1, 2, 3, 6 };
    const f32 sizes[3] = { 16.0f, 37.5f, 80.0f };
    for (u32 s = 0; s < ARRAY_COUNT(sizes); ++s) {
        f32 scale = sizes[s] / 1000.0f;
        for (u32 g = 0; g < ARRAY_COUNT(glyphs) + 1; ++g) {
            u32 glyph = g < ARRAY_COUNT(glyphs) ? glyphs[g] : 4;
            f64 units = glyph == 4 ? 0.25 * test_glyph_area(1) + test_glyph_area(3) : test_glyph_area(glyph);
            f64 expected = units * (f64)scale * (f64)scale;
            for (u32 sub = 0; sub < 4; ++sub) {
                ArenaMark mark = arena_mark(&g_arena);
                GlyphBitmap bitmap;
                CHECK(font_rasterize_glyph(&g_font, glyph, sizes[s], (f32)sub * 0.25f, &g_arena, &bitmap));
                f64 area = (f64)coverage_sum(&bitmap) / 255.0;
                // Flattening error is bounded by 0.025 px along the outline;
                // rounding adds at most half a level per pixel.
                f64 tolerance = expected * 0.01 + 0.5;
                if (fabs(area - expected) > tolerance) {
                    printf("glyph %u at %.1f px, subpixel %u: area %.2f, expected %.2f\n", glyph,
                           (f64)sizes[s], sub, area, expected);
                }
                CHECK(fabs(area - expected) <= tolerance);
                // Every bitmap keeps a border of zero coverage.
                b32 border_clear = 1;
                for (u32 x = 0; x < bitmap.width; ++x) {
                    if (bitmap.pixels[x] || bitmap.pixels[(bitmap.height - 1) * bitmap.width + x]) border_clear = 0;
                }
                for (u32 y = 0; y < bitmap.height; ++y) {
                    if (bitmap.pixels[y * bitmap.width] || bitmap.pixels[y * bitmap.width + bitmap.width - 1]) {
                        border_clear = 0;
                    }
                }
                CHECK(border_clear);
                arena_restore(mark);
            }
        }
    }
    // The ring's hole is empty.
    ArenaMark mark = arena_mark(&g_arena);
    GlyphBitmap ring;
    CHECK(font_rasterize_glyph(&g_font, 2, 100.0f, 0.0f, &g_arena, &ring));
    s32 cx = 25 - ring.left;   // center (250, 350) units = (25, -35) px
    s32 cy = -35 - ring.top;
    CHECK(cx > 0 && cy > 0 && (u32)cx < ring.width && (u32)cy < ring.height);
    CHECK(ring.pixels[(u32)cy * ring.width + (u32)cx] == 0);
    CHECK(ring.pixels[(u32)cy * ring.width + (u32)(cx + 19)] == 255);
    // Blank glyphs succeed with an empty bitmap.
    GlyphBitmap blank;
    CHECK(font_rasterize_glyph(&g_font, 5, 20.0f, 0.0f, &g_arena, &blank));
    CHECK(blank.width == 0 && blank.height == 0);
    // Out of range requests fail cleanly.
    CHECK(!font_rasterize_glyph(&g_font, 99, 20.0f, 0.0f, &g_arena, &blank));
    CHECK(!font_rasterize_glyph(&g_font, 1, 0.0f, 0.0f, &g_arena, &blank));
    f32 not_a_number;
    const u32 nan_bits = 0x7FC00000;
    memcpy(&not_a_number, &nan_bits, sizeof(not_a_number));
    CHECK(!font_rasterize_glyph(&g_font, 1, not_a_number, 0.0f, &g_arena, &blank));
    CHECK(!font_rasterize_glyph(&g_font, 1, 20.0f, 1.5f, &g_arena, &blank));
    CHECK(!font_rasterize_glyph(&g_font, 1, 4000.0f, 0.0f, &g_arena, &blank)); // larger than the limit
    arena_restore(mark);
}

static void rasterize_every_glyph(const Font* font) {
    for (u32 glyph = 0; glyph < font->glyph_count && glyph < 16; ++glyph) {
        ArenaMark mark = arena_mark(&g_arena);
        GlyphBitmap bitmap;
        if (font_rasterize_glyph(font, glyph, 16.0f, 0.25f, &g_arena, &bitmap) && bitmap.width) {
            CHECK(bitmap.width <= FONT_MAX_GLYPH_PIXELS && bitmap.height <= FONT_MAX_GLYPH_PIXELS);
        }
        arena_restore(mark);
    }
    for (u32 cp = 0; cp < 0x180; ++cp) (void)font_glyph_index(font, cp);
    (void)font_kerning(font, 1, 2);
}

static void test_rasterizer_survives_damaged_fonts(void) {
    static u8 damaged[sizeof(g_font_data)];
    // Every truncation.
    for (u32 length = 0; length <= g_font_size; ++length) {
        memcpy(damaged, g_font_data, length);
        Font font;
        if (font_init(&font, damaged, length, 0)) rasterize_every_glyph(&font);
    }
    // Random corruption.
    u32 seed = 12345;
    for (u32 round = 0; round < 3000; ++round) {
        memcpy(damaged, g_font_data, g_font_size);
        u32 flips = 1 + round % 8;
        for (u32 f = 0; f < flips; ++f) {
            seed = seed * 1664525u + 1013904223u;
            u32 at = (seed >> 8) % g_font_size;
            seed = seed * 1664525u + 1013904223u;
            damaged[at] = (u8)(seed >> 24);
        }
        Font font;
        if (font_init(&font, damaged, g_font_size, 0)) rasterize_every_glyph(&font);
    }
    // A composite glyph that contains itself terminates.
    memcpy(damaged, g_font_data, g_font_size);
    Font font;
    CHECK(font_init(&font, damaged, g_font_size, 0));
    u32 composite = font.glyf + 2 * be16_at(damaged, font.loca + 2 * 4);
    CHECK(be16_at(damaged, composite + 12) == 1);
    damaged[composite + 12] = 0;
    damaged[composite + 13] = 4;
    GlyphBitmap bitmap;
    ArenaMark mark = arena_mark(&g_arena);
    CHECK(!font_rasterize_glyph(&font, 4, 20.0f, 0.0f, &g_arena, &bitmap));
    arena_restore(mark);
}

static void test_installed_fonts_if_present(void) {
    static const char* const candidates[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\consola.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    };
    u32 tested = 0;
    for (u32 i = 0; i < ARRAY_COUNT(candidates); ++i) {
        ArenaMark mark = arena_mark(&g_arena);
        String contents;
        if (!platform_read_file(&g_arena, &g_arena, str_cstr(candidates[i]), &contents)) {
            arena_restore(mark);
            continue;
        }
        ++tested;
        Font font;
        CHECK(font_init(&font, contents.data, contents.len, 0));
        u32 missing = 0;
        for (u32 cp = 33; cp < 127; ++cp) {
            u32 glyph = font_glyph_index(&font, cp);
            if (glyph == 0) ++missing;
            for (u32 sub = 0; sub < 4; sub += 3) {
                ArenaMark glyph_mark = arena_mark(&g_arena);
                GlyphBitmap bitmap;
                CHECK(font_rasterize_glyph(&font, glyph, 13.0f, (f32)sub * 0.25f, &g_arena, &bitmap));
                CHECK(bitmap.width > 2 && bitmap.height > 2);
                arena_restore(glyph_mark);
            }
        }
        CHECK(missing == 0);
        // A capital H at 40 px stands between about half and the full em.
        GlyphBitmap h;
        CHECK(font_rasterize_glyph(&font, font_glyph_index(&font, 'H'), 40.0f, 0.0f, &g_arena, &h));
        CHECK(h.height - 2 >= 20 && h.height - 2 <= 40 && h.top + (s32)h.height - 1 == 0);
        printf("font %s: %u glyphs, H at 40 px is %ux%u\n", candidates[i], font.glyph_count, h.width - 2,
               h.height - 2);
        arena_restore(mark);
    }
    if (tested == 0) printf("no installed fonts found; installed font checks skipped\n");
}

// ---------------------------------------------------------------------------
// Glyph atlas

static void check_atlas_invariants(const GlyphAtlas* atlas) {
    // Ordered shelves tile the rows below the solid block exactly.
    u32 y = GLYPH_ATLAS_SOLID_SIZE;
    for (u32 i = 0; i < atlas->shelf_count; ++i) {
        const GlyphShelf* shelf = &atlas->shelves[atlas->shelf_order[i]];
        CHECK(shelf->used);
        CHECK(shelf->y == y);
        CHECK(shelf->cursor_x <= atlas->width);
        y += shelf->height;
    }
    CHECK(y == atlas->height);
    // Cached glyphs lie inside their shelf and never overlap.
    u32 cached = 0;
    for (u32 i = 0; i <= atlas->table_mask; ++i) {
        if (!atlas->table_keys[i]) continue;
        ++cached;
        u32 slot = atlas->table_slots[i];
        CHECK(atlas->slot_keys[slot] == atlas->table_keys[i]);
        u32 shelf_index = atlas->slot_shelf[slot];
        const GlyphEntry* e = &atlas->entries[slot];
        if (shelf_index == INVALID_INDEX) {
            CHECK(e->width == 0);
            continue;
        }
        const GlyphShelf* shelf = &atlas->shelves[shelf_index];
        CHECK(shelf->active);
        CHECK(e->y == shelf->y && e->height <= shelf->height && (u32)e->x + e->width <= shelf->cursor_x);
        for (u32 j = i + 1; j <= atlas->table_mask; ++j) {
            if (!atlas->table_keys[j]) continue;
            const GlyphEntry* f = &atlas->entries[atlas->table_slots[j]];
            if (f->width == 0) continue;
            b32 apart = e->x + e->width <= f->x || f->x + f->width <= e->x || e->y + e->height <= f->y ||
                        f->y + f->height <= e->y;
            CHECK(apart);
        }
    }
    CHECK(cached == atlas->stats.glyphs);
}

static b32 atlas_holds(const GlyphAtlas* atlas, const GlyphEntry* entry, u32 glyph, f32 size, u32 subpixel) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphBitmap bitmap;
    b32 same = font_rasterize_glyph(&g_font, glyph, size, (f32)subpixel / 4.0f, &g_arena, &bitmap) &&
               bitmap.width == entry->width && bitmap.height == entry->height &&
               bitmap.left == entry->left && bitmap.top == entry->top;
    for (u32 y = 0; same && y < bitmap.height; ++y) {
        same = memcmp(atlas->pixels + (entry->y + y) * atlas->width + entry->x, bitmap.pixels + y * bitmap.width,
                      bitmap.width) == 0;
    }
    arena_restore(mark);
    return same;
}

static void test_atlas_caches_glyphs(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 256, 128, 64));
    CHECK(atlas.pixels[0] == 255 && atlas.pixels[3 * 256 + 3] == 255 && atlas.pixels[4] == 0);
    CHECK(atlas.dirty_x0 == 0 && atlas.dirty_x1 == 256 && atlas.dirty_y1 == 128);
    glyph_atlas_clear_dirty(&atlas);

    glyph_atlas_begin_frame(&atlas);
    const GlyphEntry* a = glyph_atlas_get(&atlas, &g_font, 0, 1, 16.0f, 0, &g_arena);
    CHECK(a && a->width > 0);
    CHECK(atlas.stats.rasterized == 1 && atlas.stats.glyphs == 1);
    CHECK(atlas_holds(&atlas, a, 1, 16.0f, 0));
    CHECK(atlas.dirty_x0 == a->x && atlas.dirty_y0 == a->y);
    CHECK(atlas.dirty_x1 == (u32)a->x + a->width && atlas.dirty_y1 == (u32)a->y + a->height);
    CHECK(glyph_atlas_get(&atlas, &g_font, 0, 1, 16.0f, 0, &g_arena) == a);
    CHECK(atlas.stats.rasterized == 1);
    // Subpixel offset, size and font id are part of the key.
    const GlyphEntry* b = glyph_atlas_get(&atlas, &g_font, 0, 1, 16.0f, 2, &g_arena);
    const GlyphEntry* c = glyph_atlas_get(&atlas, &g_font, 0, 1, 17.0f, 0, &g_arena);
    const GlyphEntry* d = glyph_atlas_get(&atlas, &g_font, 1, 1, 16.0f, 0, &g_arena);
    CHECK(b && c && d && b != a && c != a && d != a);
    CHECK(atlas_holds(&atlas, b, 1, 16.0f, 2));
    CHECK(atlas.stats.rasterized == 4);
    // Blank glyphs are cached without taking atlas space.
    const GlyphEntry* blank = glyph_atlas_get(&atlas, &g_font, 0, 5, 16.0f, 0, &g_arena);
    CHECK(blank && blank->width == 0);
    CHECK(glyph_atlas_get(&atlas, &g_font, 0, 5, 16.0f, 0, &g_arena) == blank);
    // Invalid requests.
    CHECK(!glyph_atlas_get(&atlas, &g_font, GLYPH_ATLAS_MAX_FONTS, 1, 16.0f, 0, &g_arena));
    CHECK(!glyph_atlas_get(&atlas, &g_font, 0, 1, 16.0f, GLYPH_SUBPIXEL_STEPS, &g_arena));
    CHECK(!glyph_atlas_get(&atlas, &g_font, 0, 1, -3.0f, 0, &g_arena));
    // A damaged glyph is cached as blank so it is not retried.
    u32 before = atlas.stats.rasterized;
    const GlyphEntry* bad = glyph_atlas_get(&atlas, &g_font, 0, 70000, 16.0f, 0, &g_arena);
    CHECK(!bad);
    const GlyphEntry* missing = glyph_atlas_get(&atlas, &g_font, 0, 99, 16.0f, 0, &g_arena);
    CHECK(missing && missing->width == 0);
    CHECK(glyph_atlas_get(&atlas, &g_font, 0, 99, 16.0f, 0, &g_arena) == missing);
    CHECK(atlas.stats.rasterized == before + 1);
    check_atlas_invariants(&atlas);

    glyph_atlas_clear(&atlas);
    CHECK(atlas.stats.glyphs == 0);
    check_atlas_invariants(&atlas);
    CHECK(glyph_atlas_get(&atlas, &g_font, 0, 1, 16.0f, 0, &g_arena) != 0);
    arena_restore(mark);
}

static void test_atlas_evicts_least_recently_used(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 64, 64, 512));
    u32 seed = 7;
    for (u32 frame = 0; frame < 300; ++frame) {
        glyph_atlas_begin_frame(&atlas);
        const GlyphEntry* entries[6];
        u32 glyphs[6], subpixels[6];
        f32 sizes[6];
        u32 count = 0;
        for (u32 k = 0; k < 6; ++k) {
            seed = seed * 1664525u + 1013904223u;
            glyphs[count] = 1 + (seed >> 9) % 3;
            sizes[count] = 8.0f + (f32)((seed >> 13) % 24);
            subpixels[count] = (seed >> 20) % 4;
            entries[count] = glyph_atlas_get(&atlas, &g_font, 0, glyphs[count], sizes[count], subpixels[count],
                                             &g_arena);
            if (entries[count]) ++count;
        }
        // Everything returned this frame is still intact at the end of it.
        for (u32 k = 0; k < count; ++k) CHECK(atlas_holds(&atlas, entries[k], glyphs[k], sizes[k], subpixels[k]));
        if (frame % 50 == 0) check_atlas_invariants(&atlas);
    }
    CHECK(atlas.stats.evicted_shelves > 0);
    check_atlas_invariants(&atlas);

    // After small glyphs filled every row, a tall glyph still fits: adjacent
    // unused shelves merge.
    glyph_atlas_begin_frame(&atlas);
    for (u32 size = 8; size < 13; ++size) {
        for (u32 sub = 0; sub < 4; ++sub) (void)glyph_atlas_get(&atlas, &g_font, 0, 3, (f32)size, sub, &g_arena);
    }
    glyph_atlas_begin_frame(&atlas);
    const GlyphEntry* tall = glyph_atlas_get(&atlas, &g_font, 0, 1, 70.0f, 0, &g_arena);
    CHECK(tall && tall->height > 40);
    CHECK(tall && atlas_holds(&atlas, tall, 1, 70.0f, 0));
    check_atlas_invariants(&atlas);

    // Within one frame nothing is evicted: once the atlas is full of this
    // frame's glyphs, further glyphs fail instead.
    glyph_atlas_begin_frame(&atlas);
    const GlyphEntry* first = glyph_atlas_get(&atlas, &g_font, 0, 1, 30.0f, 1, &g_arena);
    CHECK(first != 0);
    u32 failures = atlas.stats.failures;
    for (u32 size = 31; size < 60; ++size) (void)glyph_atlas_get(&atlas, &g_font, 0, 1, (f32)size, 1, &g_arena);
    CHECK(atlas.stats.failures > failures);
    CHECK(first && atlas_holds(&atlas, first, 1, 30.0f, 1));
    check_atlas_invariants(&atlas);
    arena_restore(mark);
}

static void test_atlas_slot_exhaustion(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 128, 128, 4));
    // Across frames, slots are recycled from the least recently used shelf.
    for (u32 size = 10; size < 30; ++size) {
        glyph_atlas_begin_frame(&atlas);
        CHECK(glyph_atlas_get(&atlas, &g_font, 0, 1, (f32)size, 0, &g_arena) != 0);
        check_atlas_invariants(&atlas);
    }
    CHECK(atlas.stats.glyphs <= 4);
    // Within a frame, the fifth glyph has no slot.
    glyph_atlas_begin_frame(&atlas);
    for (u32 size = 40; size < 44; ++size) CHECK(glyph_atlas_get(&atlas, &g_font, 0, 2, (f32)size, 0, &g_arena));
    CHECK(!glyph_atlas_get(&atlas, &g_font, 0, 2, 44.0f, 0, &g_arena));
    // Too large for the atlas at all.
    CHECK(!glyph_atlas_get(&atlas, &g_font, 0, 1, 300.0f, 0, &g_arena));
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Draw lists

static void test_draw_list_batches_and_culls(void) {
    ArenaMark mark = arena_mark(&g_arena);
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 8, 3));
    draw_begin(&list, 0, &g_arena, 100, 50);
    draw_rect(&list, 0.0f, 0.0f, 10.0f, 10.0f, DRAW_RGB(1, 2, 3));
    draw_rect(&list, 10.0f, 0.0f, 20.0f, 10.0f, DRAW_RGB(1, 2, 3));
    CHECK(list.quad_count == 2 && list.batch_count == 1);
    CHECK(list.batches[0].clip.x1 == 100 && list.batches[0].clip.y1 == 50);
    CHECK(list.quads[0].color == DRAW_RGB(1, 2, 3) && list.quads[0].u0 == 1.5f && list.quads[0].v1 == 1.5f);
    // Empty and inverted rectangles draw nothing.
    draw_rect(&list, 5.0f, 5.0f, 5.0f, 9.0f, 0);
    draw_rect(&list, 9.0f, 5.0f, 5.0f, 9.0f, 0);
    CHECK(list.quad_count == 2);
    // A clip change starts a batch only when something is drawn with it.
    DrawRect clip = { 20, 10, 60, 40 };
    draw_set_clip(&list, clip);
    DrawRect other = { 0, 0, 5, 5 };
    draw_set_clip(&list, other);
    draw_set_clip(&list, clip);
    draw_rect(&list, 0.0f, 0.0f, 15.0f, 15.0f, 0);     // outside the clip: culled
    CHECK(list.quad_count == 2 && list.batch_count == 1);
    draw_rect(&list, 15.0f, 5.0f, 30.0f, 20.0f, 0);    // partly inside: kept, scissored
    CHECK(list.quad_count == 3 && list.batch_count == 2);
    CHECK(list.batches[1].first == 2 && list.batches[1].count == 1 && list.batches[1].clip.x0 == 20);
    // Clips are intersected with the target.
    DrawRect wide = { -10, -10, 500, 500 };
    draw_set_clip(&list, wide);
    CHECK(list.clip.x0 == 0 && list.clip.y0 == 0 && list.clip.x1 == 100 && list.clip.y1 == 50);
    draw_reset_clip(&list);
    draw_rect(&list, 0.0f, 0.0f, 1.0f, 1.0f, 0);
    CHECK(list.batch_count == 3);
    // Running out of batches or quads drops further quads and is reported.
    draw_set_clip(&list, clip);
    draw_rect(&list, 30.0f, 20.0f, 31.0f, 21.0f, 0);
    CHECK(list.overflowed && list.quad_count == 4);
    draw_begin(&list, 0, &g_arena, 100, 50);
    CHECK(!list.overflowed && list.quad_count == 0 && list.batch_count == 0);
    for (u32 i = 0; i < 10; ++i) draw_rect(&list, 0.0f, 0.0f, 1.0f, 1.0f, 0);
    CHECK(list.quad_count == 8 && list.overflowed);
    arena_restore(mark);
}

static void test_utf8_decoding(void) {
    struct Case {
        const char* text;
        u32 length;
        u32 codepoint;
        u32 consumed;
    };
    static const Case cases[] = {
        { "A", 1, 'A', 1 },
        { "\xC3\xA9", 2, 0xE9, 2 },
        { "\xE2\x82\xAC", 3, 0x20AC, 3 },
        { "\xF0\x9F\x98\x80", 4, 0x1F600, 4 },
        { "\xC3", 1, 0xFFFD, 1 },               // truncated
        { "\xE2\x28\xA1", 3, 0xFFFD, 1 },       // bad continuation
        { "\xC0\xAF", 2, 0xFFFD, 1 },           // overlong
        { "\xED\xA0\x80", 3, 0xFFFD, 1 },       // surrogate
        { "\xF4\x90\x80\x80", 4, 0xFFFD, 1 },   // beyond U+10FFFF
        { "\x80", 1, 0xFFFD, 1 },               // lone continuation
    };
    for (u32 i = 0; i < ARRAY_COUNT(cases); ++i) {
        u32 index = 0;
        u32 cp = utf8_next(str_make(cases[i].text, cases[i].length), &index);
        CHECK(cp == cases[i].codepoint);
        CHECK(index == cases[i].consumed);
    }
}

static void test_draw_text_layout(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 256, 256, 256));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 1024, 16));
    DrawFont font;
    draw_font_init(&font, &g_font, 0, 10.0f);
    CHECK(fabsf(font.ascent - 8.0f) < 1e-4f && fabsf(font.descent - 2.0f) < 1e-4f);
    CHECK(fabsf(font.line_height - 11.0f) < 1e-4f && fabsf(font.tab_width - 12.0f) < 1e-4f);

    glyph_atlas_begin_frame(&atlas);
    draw_begin(&list, &atlas, &g_arena, 400, 100);
    // 'C' (3), 'A' (1), 'B' (2): A-B kerns by -100 units = -1 px.
    f32 end = draw_text(&list, &font, 10.25f, 20.4f, STR("CAB"), DRAW_RGB(9, 9, 9));
    CHECK(fabsf(end - (10.25f + 6.0f + 6.0f - 1.0f + 6.0f)) < 1e-4f);
    CHECK(fabsf(draw_text_width(&font, STR("CAB")) - 17.0f) < 1e-4f);
    CHECK(list.quad_count == 3);
    const GlyphEntry* c = glyph_atlas_get(&atlas, &g_font, 0, 3, 10.0f, 1, &g_arena);
    CHECK(c && list.quads[0].x0 == 10.0f + (f32)c->left && list.quads[0].y0 == 20.0f + (f32)c->top);
    CHECK(c && list.quads[0].u0 == (f32)c->x && list.quads[0].u1 == (f32)(c->x + c->width));
    CHECK(list.quads[0].color == DRAW_RGB(9, 9, 9));
    // Spaces advance without quads; tabs go to the next stop; line breaks
    // are ignored by single-line drawing.
    u32 quads = list.quad_count;
    CHECK(fabsf(draw_text(&list, &font, 0.0f, 50.0f, STR("  "), 0) - 6.0f) < 1e-4f);
    CHECK(list.quad_count == quads);
    CHECK(fabsf(draw_text_width(&font, STR("A\tA")) - 18.0f) < 1e-4f);
    CHECK(fabsf(draw_text_width(&font, STR("\t\t")) - 24.0f) < 1e-4f);
    CHECK(fabsf(draw_text_width(&font, STR("A\r\nA")) - 12.0f) < 1e-4f);
    // Unmapped characters draw the missing glyph; invalid UTF-8 too.
    CHECK(fabsf(draw_text_width(&font, STR("\xE2\x82\xAC\xFF")) - 12.0f) < 1e-4f);
    // Hit testing finds the nearest character edge, kerning and tabs included.
    CHECK(draw_text_hit(&font, STR("CAB"), -5.0f) == 0 && draw_text_hit(&font, STR("CAB"), 2.9f) == 0);
    CHECK(draw_text_hit(&font, STR("CAB"), 3.1f) == 1 && draw_text_hit(&font, STR("CAB"), 8.9f) == 1);
    CHECK(draw_text_hit(&font, STR("CAB"), 9.1f) == 2 && draw_text_hit(&font, STR("CAB"), 13.9f) == 2);
    CHECK(draw_text_hit(&font, STR("CAB"), 14.1f) == 3 && draw_text_hit(&font, STR("CAB"), 100.0f) == 3);
    CHECK(draw_text_hit(&font, STR("A\tA"), 8.9f) == 1 && draw_text_hit(&font, STR("A\tA"), 9.1f) == 2);
    CHECK(draw_text_hit(&font, STR("\xE2\x82\xAC" "A"), 3.1f) == 3);

    // Every tab reaches the next stop even when the stop width and the
    // origin are fractional, also when a line is drawn in several runs.
    DrawFont wide;
    draw_font_init(&wide, &g_font, 0, 26.0f);
    CHECK(fabsf(wide.tab_width - 31.2f) < 1e-4f);
    b32 tabs_ok = 1;
    for (u32 k = 0; k < 800; ++k) {
        f32 origin = 0.25f * (f32)k;
        f32 whole = draw_text_at(&list, &wide, origin, origin, 50.0f, STR("\t\t\t"), 0);
        f32 pen = origin;
        for (u32 t = 0; t < 3; ++t) pen = draw_text_at(&list, &wide, origin, pen, 50.0f, STR("\t"), 0);
        if (fabsf(whole - origin - 3.0f * wide.tab_width) > 1e-3f) tabs_ok = 0;
        if (fabsf(pen - origin - 3.0f * wide.tab_width) > 1e-3f) tabs_ok = 0;
    }
    CHECK(tabs_ok);
    b32 hits_ok = 1;
    for (u32 t = 1; t <= 8; ++t) {
        f32 middle = ((f32)t - 0.5f) * wide.tab_width;
        if (draw_text_hit(&wide, STR("\t\t\t\t\t\t\t\tA"), middle - 1.0f) != t - 1) hits_ok = 0;
        if (draw_text_hit(&wide, STR("\t\t\t\t\t\t\t\tA"), middle + 1.0f) != t) hits_ok = 0;
    }
    CHECK(hits_ok);

    // Text outside the clip rectangle never reaches the glyph cache.
    u32 rasterized = atlas.stats.rasterized;
    quads = list.quad_count;
    f32 below = draw_text(&list, &font, 0.0f, 400.0f, STR("ABCDE"), 0);
    f32 right = draw_text(&list, &font, 500.0f, 50.0f, STR("ABCDE"), 0);
    DrawRect clip = { 0, 0, 400, 30 };
    draw_set_clip(&list, clip);
    draw_text(&list, &font, 0.0f, 45.0f, STR("abcde"), 0);
    CHECK(atlas.stats.rasterized == rasterized && list.quad_count == quads);
    // Drawing stops where the rest cannot be visible.
    CHECK(below == 0.0f && right == 500.0f);
    // A line partly inside the clip is drawn.
    draw_text(&list, &font, 0.0f, 33.0f, STR("A"), 0);
    CHECK(list.quad_count == quads + 1);
    // A very long line costs only its visible part.
    static char long_line[100000];
    memset(long_line, 'A', sizeof(long_line));
    f32 stopped = draw_text(&list, &font, 0.0f, 20.0f, str_make(long_line, sizeof(long_line)), 0);
    CHECK(stopped >= 400.0f && stopped < 400.0f + 2.0f * font.pixels_per_em);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Reference renderer and golden images

static void test_reference_renderer_rules(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 64, 64, 16));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 16, 4));
    u32 pixels[6 * 4];
    const u32 black = DRAW_RGB(0, 0, 0);
    const u32 white = DRAW_RGB(255, 255, 255);

    // Pixels are covered when their centers lie in [x0, x1) x [y0, y1).
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    draw_rect(&list, 0.5f, 0.5f, 2.5f, 1.5f, white);  // centers x 0.5 and 1.5, y 0.5
    render_cpu(&list, &atlas, pixels, 6, 4, black);
    CHECK(pixels[0] == white && pixels[1] == white && pixels[2] == black);
    CHECK(pixels[6] == black && pixels[7] == black);
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    draw_rect(&list, 0.4f, 0.4f, 2.6f, 1.6f, white);
    render_cpu(&list, &atlas, pixels, 6, 4, black);
    CHECK(pixels[0] == white && pixels[1] == white && pixels[2] == white && pixels[3] == black);
    CHECK(pixels[6] == white && pixels[12] == black);
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    draw_rect(&list, 0.5f, 0.0f, 1.5f, 1.0f, white);  // center 0.5 is in, 1.5 is out
    render_cpu(&list, &atlas, pixels, 6, 4, black);
    CHECK(pixels[0] == white && pixels[1] == black);

    // Straight alpha blending, rounded to the nearest level.
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    draw_rect(&list, 0.0f, 0.0f, 6.0f, 4.0f, DRAW_RGBA(255, 0, 0, 128));
    draw_rect(&list, 0.0f, 0.0f, 3.0f, 4.0f, DRAW_RGBA(0, 0, 255, 64));
    render_cpu(&list, &atlas, pixels, 6, 4, DRAW_RGB(0, 255, 0));
    CHECK(pixels[5] == DRAW_RGBA(128, 127, 0, 255));
    // 0.25 blue over (128, 127, 0): (96, 95, 64).
    CHECK(pixels[0] == DRAW_RGBA(96, 95, 64, 255));

    // Batch clip rectangles bound drawing.
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    DrawRect clip = { 2, 1, 4, 3 };
    draw_set_clip(&list, clip);
    draw_rect(&list, 0.0f, 0.0f, 6.0f, 4.0f, white);
    render_cpu(&list, &atlas, pixels, 6, 4, black);
    u32 lit = 0;
    for (u32 i = 0; i < 24; ++i) {
        if (pixels[i] == white) ++lit;
    }
    CHECK(lit == 4 && pixels[1 * 6 + 2] == white && pixels[2 * 6 + 3] == white);

    // Rotated quads turn their texels a quarter turn clockwise: u runs down,
    // v runs from the right edge to the left.
    const u32 red = DRAW_RGB(255, 0, 0);
    const u32 blue = DRAW_RGB(0, 0, 255);
    const u32 texels[4] = { red, blue, white, black };   // 2 x 2: red blue / white black
    DrawImage image;
    CHECK(glyph_atlas_init_images(&atlas, &g_arena, 16, 16));
    CHECK(glyph_atlas_add_image(&atlas, texels, 2, 2, 2, &image));
    draw_begin(&list, &atlas, &g_arena, 6, 4);
    u32 quad = list.quad_count;
    draw_image(&list, 0.0f, 0.0f, 2.0f, 2.0f, image, white);
    CHECK(list.quad_count == quad + 1);
    if (list.quad_count == quad + 1) list.quads[quad].texture |= DRAW_QUAD_ROTATED;
    render_cpu(&list, &atlas, pixels, 6, 4, DRAW_RGB(9, 9, 9));
    // Texel (u, v) lands at (1 - v, u): red top right, blue bottom right,
    // white top left, black bottom left.
    CHECK(pixels[1] == red && pixels[6 + 1] == blue && pixels[0] == white && pixels[6] == black);

    CHECK(fabsf(render_text_gamma(white) - DRAW_TEXT_GAMMA_LIGHT) < 1e-5f);
    CHECK(fabsf(render_text_gamma(black) - DRAW_TEXT_GAMMA_DARK) < 1e-5f);
    arena_restore(mark);
}

static void test_golden_basic_scene(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 256, 256, 256));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 4096, 16));
    Arena scratch;
    arena_init(&scratch, arena_push(&g_arena, MB(2), 64), MB(2), "scratch");
    glyph_atlas_begin_frame(&atlas);
    test_scene_basic(&list, &atlas, &scratch, &g_font);
    CHECK(!list.overflowed && list.batch_count == 3);
    u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, TEST_SCENE_WIDTH * TEST_SCENE_HEIGHT);
    CHECK(pixels != 0);
    if (pixels) {
        render_cpu(&list, &atlas, pixels, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, TEST_SCENE_CLEAR);
        CHECK(golden_check(JOOBALLIN_GOLDEN_DIR, "basic_scene", pixels, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, 1, 1,
                           &g_arena));
    }
    arena_restore(mark);
}

static void test_image_page(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 64, 64, 16));
    DrawImage image;
    u32 pixels[20 * 20];
    for (u32 i = 0; i < 20 * 20; ++i) pixels[i] = DRAW_RGBA(i & 0xFF, 255 - (i & 0xFF), 7, 200);
    // No page yet: nothing can be added.
    CHECK(!glyph_atlas_add_image(&atlas, pixels, 4, 4, 4, &image) && image.width == 0);
    CHECK(!glyph_atlas_init_images(&atlas, &g_arena, 8, 64));
    CHECK(glyph_atlas_init_images(&atlas, &g_arena, 32, 32));
    CHECK(atlas.image_dirty_x1 == 32 && atlas.image_dirty_y1 == 32);
    glyph_atlas_clear_dirty(&atlas);

    // Images fill shelves left to right with a one pixel gap, copied row by
    // row from a source with its own stride.
    DrawImage a, b, c, d;
    CHECK(glyph_atlas_add_image(&atlas, pixels, 10, 10, 16, &a));
    CHECK(a.x == 0 && a.y == 0 && a.width == 10 && a.height == 10);
    CHECK(atlas.image_dirty_x0 == 0 && atlas.image_dirty_x1 == 10 && atlas.image_dirty_y1 == 10);
    CHECK(atlas.images[0] == pixels[0] && atlas.images[9 * 32 + 9] == pixels[9 * 16 + 9]);
    CHECK(atlas.images[10] == 0 && atlas.images[10 * 32] == 0);
    CHECK(glyph_atlas_add_image(&atlas, pixels, 12, 6, 16, &b));
    CHECK(b.x == 11 && b.y == 0);
    // 23 + 12 > 32: a new shelf below the tallest image of the first one.
    CHECK(glyph_atlas_add_image(&atlas, pixels, 12, 12, 16, &c));
    CHECK(c.x == 0 && c.y == 11);
    // The page is full when no shelf fits.
    CHECK(!glyph_atlas_add_image(&atlas, pixels, 20, 20, 20, &d) && d.width == 0);
    CHECK(!glyph_atlas_add_image(&atlas, pixels, 33, 1, 33, &d));
    // Mark-all covers both pages; clearing forgets every image.
    glyph_atlas_mark_all_dirty(&atlas);
    CHECK(atlas.image_dirty_x1 == 32 && atlas.dirty_x1 == 64);
    glyph_atlas_clear_images(&atlas);
    CHECK(atlas.images[0] == 0);
    CHECK(glyph_atlas_add_image(&atlas, pixels, 16, 16, 16, &d) && d.x == 0 && d.y == 0);

    // Drawing: images multiply the tint; empty images draw nothing.
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 16, 4));
    draw_begin(&list, &atlas, &g_arena, 4, 2);
    DrawImage none = { 0, 0, 0, 0 };
    draw_image(&list, 0.0f, 0.0f, 4.0f, 2.0f, none, DRAW_RGB(255, 255, 255));
    CHECK(list.quad_count == 0);
    u32 opaque[2] = { DRAW_RGB(255, 128, 0), DRAW_RGBA(0, 0, 255, 0) };
    glyph_atlas_clear_images(&atlas);
    CHECK(glyph_atlas_add_image(&atlas, opaque, 2, 1, 2, &a));
    draw_image(&list, 0.0f, 0.0f, 2.0f, 1.0f, a, DRAW_RGB(255, 255, 255));
    draw_image(&list, 0.0f, 1.0f, 2.0f, 2.0f, a, DRAW_RGBA(255, 0, 255, 128));
    draw_image(&list, 2.0f, 0.0f, 4.0f, 2.0f, a, DRAW_RGB(255, 255, 255));  // stretched x1, y2
    CHECK(list.quad_count == 3 && list.quads[0].texture == DRAW_TEXTURE_IMAGES);
    u32 out[4 * 2];
    const u32 gray = DRAW_RGB(100, 100, 100);
    render_cpu(&list, &atlas, out, 4, 2, gray);
    CHECK(out[0] == DRAW_RGB(255, 128, 0));
    CHECK(out[1] == gray);                    // transparent texel
    CHECK(out[4] == DRAW_RGB(178, 50, 50));   // (255, 0, 0) at 0.5 over gray
    CHECK(out[2] == DRAW_RGB(255, 128, 0) && out[6] == DRAW_RGB(255, 128, 0) && out[3] == gray);
    arena_restore(mark);
}

static void test_golden_image_scene(void) {
    ArenaMark mark = arena_mark(&g_arena);
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 64, 64, 16));
    CHECK(glyph_atlas_init_images(&atlas, &g_arena, 64, 64));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 256, 16));
    CHECK(test_scene_images(&list, &atlas, &g_arena));
    CHECK(!list.overflowed);
    u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, TEST_IMAGE_SCENE_WIDTH * TEST_IMAGE_SCENE_HEIGHT);
    CHECK(pixels != 0);
    if (pixels) {
        render_cpu(&list, &atlas, pixels, TEST_IMAGE_SCENE_WIDTH, TEST_IMAGE_SCENE_HEIGHT, TEST_SCENE_CLEAR);
        CHECK(golden_check(JOOBALLIN_GOLDEN_DIR, "image_scene", pixels, TEST_IMAGE_SCENE_WIDTH,
                           TEST_IMAGE_SCENE_HEIGHT, 1, 1, &g_arena));
    }
    arena_restore(mark);
}

static void test_png_round_trip(void) {
    ArenaMark mark = arena_mark(&g_arena);
    const u32 width = 300, height = 250; // more than one stored block
    u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, width * height);
    for (u32 i = 0; i < width * height; ++i) pixels[i] = DRAW_RGB(i & 0xFF, (i >> 8) & 0xFF, (i * 7) & 0xFF);
    CHECK(png_write_rgb("render_tests_round_trip.png", pixels, width, height, &g_arena));
    u32* read = 0;
    u32 w = 0, h = 0;
    CHECK(png_read_rgb("render_tests_round_trip.png", &g_arena, &read, &w, &h));
    CHECK(w == width && h == height && read && memcmp(read, pixels, width * height * 4) == 0);
    remove("render_tests_round_trip.png");
    arena_restore(mark);
}

static u32 le16_at(const u8* data, u32 offset) {
    return (u32)data[offset] | ((u32)data[offset + 1] << 8);
}

static u32 le32_at(const u8* data, u32 offset) {
    return le16_at(data, offset) | (le16_at(data, offset + 2) << 16);
}

// The exe's icon file: every image Windows may pick, each exactly the pixels
// it was given (alpha included), in a layout any icon reader accepts.
static void test_icon_file(void) {
    ArenaMark mark = arena_mark(&g_arena);
    const u32 sizes[] = { 16, 20, 256 };
    IcoImage images[ARRAY_COUNT(sizes)] = {};
    for (u32 i = 0; i < ARRAY_COUNT(sizes); ++i) {
        u32 size = sizes[i];
        u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)size * size);
        CHECK(pixels != 0);
        if (!pixels) {
            arena_restore(mark);
            return;
        }
        for (u32 y = 0; y < size; ++y) {
            for (u32 x = 0; x < size; ++x) pixels[y * size + x] = DRAW_RGBA(x, y, i * 50, (x + y) & 0xFF);
        }
        images[i].size = size;
        images[i].pixels = pixels;
    }
    String file = str_make("", 0);
    CHECK(ico_encode(images, ARRAY_COUNT(images), &g_arena, &file));
    const u8* d = (const u8*)file.data;
    CHECK(file.len > 6 + 16 * ARRAY_COUNT(sizes));
    if (file.len <= 6 + 16 * ARRAY_COUNT(sizes)) {
        arena_restore(mark);
        return;
    }
    CHECK(le16_at(d, 0) == 0 && le16_at(d, 2) == 1 && le16_at(d, 4) == ARRAY_COUNT(sizes));
    u32 expected_offset = 6 + 16 * ARRAY_COUNT(sizes);
    for (u32 i = 0; i < ARRAY_COUNT(sizes); ++i) {
        u32 size = sizes[i];
        const u8* e = d + 6 + 16 * i;
        CHECK((u32)e[0] == (size == 256 ? 0 : size) && e[1] == e[0] && e[2] == 0 && e[3] == 0);
        CHECK(le16_at(e, 4) == 1 && le16_at(e, 6) == 32);
        u32 bytes = le32_at(e, 8);
        u32 offset = le32_at(e, 12);
        u32 mask_stride = (size + 31) / 32 * 4;
        CHECK(bytes == 40 + size * size * 4 + mask_stride * size);
        CHECK(offset == expected_offset);
        CHECK((u64)offset + bytes <= file.len);
        if ((u64)offset + bytes > file.len) break;
        expected_offset = offset + bytes;
        const u8* bmp = d + offset;
        CHECK(le32_at(bmp, 0) == 40 && le32_at(bmp, 4) == size && le32_at(bmp, 8) == size * 2);
        CHECK(le16_at(bmp, 12) == 1 && le16_at(bmp, 14) == 32 && le32_at(bmp, 16) == 0);
        // Bottom-up BGRA rows: the file's first row is the image's last.
        u32 wrong = 0;
        for (u32 y = 0; y < size; ++y) {
            const u8* row = bmp + 40 + (u64)(size - 1 - y) * size * 4;
            for (u32 x = 0; x < size; ++x) {
                u32 p = images[i].pixels[y * size + x];
                const u8* q = row + x * 4;
                wrong += q[0] != (u8)(p >> 16) || q[1] != (u8)(p >> 8) || q[2] != (u8)p || q[3] != (u8)(p >> 24);
            }
        }
        CHECK(wrong == 0);
        // The AND mask marks every pixel opaque.
        u32 masked = 0;
        for (u32 b = 0; b < mask_stride * size; ++b) masked += bmp[40 + size * size * 4 + b] != 0;
        CHECK(masked == 0);
    }
    CHECK(expected_offset == file.len);
    arena_restore(mark);

    // Bad input and a full arena keep nothing.
    u32 pixel = DRAW_RGB(1, 2, 3);
    IcoImage bad[2] = { { 1, &pixel }, { 257, &pixel } };
    u64 before = g_arena.used;
    CHECK(!ico_encode(bad, 2, &g_arena, &file) && file.len == 0);
    bad[1].size = 0;
    CHECK(!ico_encode(bad, 2, &g_arena, &file));
    bad[1].size = 1;
    bad[1].pixels = 0;
    CHECK(!ico_encode(bad, 2, &g_arena, &file));
    CHECK(!ico_encode(bad, 0, &g_arena, &file));
    CHECK(!ico_encode(0, 1, &g_arena, &file));
    IcoImage many[ICO_MAX_IMAGES + 1] = {};
    for (u32 i = 0; i < ARRAY_COUNT(many); ++i) many[i] = bad[0];
    CHECK(!ico_encode(many, ARRAY_COUNT(many), &g_arena, &file));
    CHECK(g_arena.used == before);
    CHECK(ico_encode(many, ICO_MAX_IMAGES, &g_arena, &file) && file.len > 0);
    arena_restore(mark);
    Arena tiny;
    arena_init(&tiny, arena_push(&g_arena, 64, 64), 64, "tiny");
    CHECK(!ico_encode(bad, 1, &tiny, &file) && file.len == 0 && tiny.used == 0);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Memory and speed

static void test_ui_memory_partition(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Arena parent;
    UiBudget budget;
    budget.frame = KB(64);
    budget.fonts = KB(100);
    budget.glyphs = KB(30);
    budget.scratch = KB(10);
    budget.render = 1;
    budget.widgets = KB(20);
    budget.temp = KB(8);
    u64 total = ui_budget_total(budget);
    arena_init(&parent, arena_push(&g_arena, total, 64), total, "parent");
    UiMemory too_small;
    Arena tiny;
    arena_init(&tiny, parent.base, total / 2, "tiny");
    CHECK(!ui_memory_init(&too_small, &tiny, budget) && tiny.used == 0);

    UiMemory memory;
    CHECK(ui_memory_init(&memory, &parent, budget));
    Arena* arenas[8] = { &memory.frame[0], &memory.frame[1], &memory.fonts,  &memory.glyphs,
                         &memory.scratch,  &memory.render,   &memory.widgets, &memory.temp };
    u64 minimum[8] = { budget.frame,  budget.frame,  budget.fonts,  budget.glyphs,
                       budget.scratch, budget.render, budget.widgets, budget.temp };
    for (u32 i = 0; i < 8; ++i) {
        CHECK(arenas[i]->capacity >= minimum[i]);
        CHECK(arenas[i]->base >= parent.base && arenas[i]->base + arenas[i]->capacity <= parent.base + parent.capacity);
        for (u32 j = i + 1; j < 8; ++j) {
            CHECK(arenas[i]->base + arenas[i]->capacity <= arenas[j]->base ||
                  arenas[j]->base + arenas[j]->capacity <= arenas[i]->base);
        }
    }
    // Frames alternate; the previous frame stays readable for one frame.
    Arena* first = ui_memory_frame(&memory);
    u32* value = ARENA_PUSH_STRUCT(first, u32);
    *value = 42;
    Arena* second = ui_memory_next_frame(&memory);
    CHECK(second != first && ui_memory_previous_frame(&memory) == first && *value == 42);
    CHECK(second->used == 0);
    ARENA_PUSH_STRUCT(second, u32);
    CHECK(ui_memory_next_frame(&memory) == first && first->used == 0);
    CHECK(ui_default_budget().frame >= MB(4));
    // The whole UI stays within its 64 MiB budget.
    CHECK(ui_budget_total(ui_default_budget()) <= MB(64));
    arena_restore(mark);
}

static void test_frame_build_speed_and_steady_state(void) {
    ArenaMark mark = arena_mark(&g_arena);
    // Prefer a real font when one is installed: real outlines cost more.
    const Font* font = &g_font;
    Font installed;
    static const char* const candidates[] = {
        "C:\\Windows\\Fonts\\consola.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    };
    for (u32 i = 0; i < ARRAY_COUNT(candidates) && font == &g_font; ++i) {
        String contents;
        if (platform_read_file(&g_arena, &g_arena, str_cstr(candidates[i]), &contents) &&
            font_init(&installed, contents.data, contents.len, 0)) {
            font = &installed;
        }
    }
    UiMemory ui;
    CHECK(ui_memory_init(&ui, &g_arena, ui_default_budget()));
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &ui.glyphs, 2048, 2048, 16384));
    DrawFont code;
    draw_font_init(&code, font, 0, 14.0f);
    static char line[201];
    for (u32 i = 0; i < 200; ++i) line[i] = (char)(32 + (i * 7) % 95);

    const u32 frames = 40;
    f64 best_ms = 1e9;
    u64 frame_used = 0;
    u32 rasterized_after_warmup = 0;
    PlatformMemoryCounters before, after;
    memset(&before, 0, sizeof(before));
    for (u32 frame = 0; frame < frames; ++frame) {
        if (frame == 2) {
            rasterized_after_warmup = atlas.stats.rasterized;
            platform_memory_counters(&before);
        }
        u64 start = platform_ticks();
        Arena* arena = ui_memory_next_frame(&ui);
        DrawList list;
        CHECK(draw_list_init(&list, arena, 65536, 256));
        glyph_atlas_begin_frame(&atlas);
        draw_begin(&list, &atlas, &ui.scratch, 1920, 1080);
        draw_rect(&list, 0.0f, 0.0f, 1920.0f, 1080.0f, DRAW_RGB(30, 30, 30));
        for (u32 row = 0; row < 70; ++row) {
            f32 baseline = 16.0f + (f32)row * 15.0f;
            draw_rect(&list, 0.0f, baseline - 12.0f, 40.0f, baseline + 3.0f, DRAW_RGB(40, 40, 40));
            // Shift each line by a fraction so every subpixel variant is used.
            draw_text(&list, &code, 48.0f + (f32)(row % 4) * 0.25f, baseline, str_make(line + row % 7, 190),
                      DRAW_RGB(220, 220, 220));
        }
        f64 ms = platform_ticks_to_ms(platform_ticks() - start);
        CHECK(!list.overflowed && list.quad_count > 10000);
        if (frame >= 2) {
            if (ms < best_ms) best_ms = ms;
            if (frame == 2) frame_used = arena->used;
            CHECK(arena->used == frame_used);
        }
    }
    platform_memory_counters(&after);
    // Once every glyph is cached, frames rasterize nothing and use the same
    // memory; nothing comes from the process heap.
    CHECK(atlas.stats.rasterized == rasterized_after_warmup);
    CHECK(after.heap_bytes == before.heap_bytes);
    printf("frame build (14k glyphs, %s font): best %.3f ms\n", font == &g_font ? "test" : "installed", best_ms);
#if defined(NDEBUG)
    CHECK(best_ms < 2.0);
#endif
    arena_restore(mark);
}

int main(void) {
    const u64 size = MB(160);
    void* block = platform_alloc_block(size);
    if (!block) {
        printf("cannot allocate test memory\n");
        return 1;
    }
    arena_init(&g_arena, block, size, "render tests");
    g_font_size = test_font_build(g_font_data, sizeof(g_font_data));
    CHECK(g_font_size > 0);
    CHECK(font_init(&g_font, g_font_data, g_font_size, 0));

    test_font_metrics_and_mapping();
    test_font_collection_faces();
    test_font_rejects_other_data();
    test_rasterizer_square_is_exact();
    test_rasterizer_lines_are_exact();
    test_rasterizer_preserves_outline_area();
    test_rasterizer_survives_damaged_fonts();
    test_installed_fonts_if_present();
    test_atlas_caches_glyphs();
    test_atlas_evicts_least_recently_used();
    test_atlas_slot_exhaustion();
    test_draw_list_batches_and_culls();
    test_utf8_decoding();
    test_draw_text_layout();
    test_reference_renderer_rules();
    test_png_round_trip();
    test_icon_file();
    test_golden_basic_scene();
    test_image_page();
    test_golden_image_scene();
    test_ui_memory_partition();
    test_frame_build_speed_and_steady_state();

    platform_free_block(block, size);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
