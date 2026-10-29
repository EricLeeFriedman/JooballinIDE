// test_scene.h - the draw list scenes used by golden image tests.
//
// The same scene is rendered by the software reference renderer (core tests,
// every platform) and by the Direct3D 11 backend on WARP (Windows tests), and
// both are compared with the PNGs in tests/golden. Scenes use only the
// generated test font so they do not depend on installed fonts. Coordinates
// are whole pixels except where fractional pen positions are the point.
#pragma once

#include "render/draw.h"

#define TEST_SCENE_WIDTH 192
#define TEST_SCENE_HEIGHT 96
#define TEST_SCENE_CLEAR DRAW_RGB(30, 30, 30)

static inline void test_scene_basic(DrawList* list, GlyphAtlas* atlas, Arena* scratch, const Font* font) {
    draw_begin(list, atlas, scratch, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT);
    DrawFont font12;
    DrawFont font13;
    DrawFont font24;
    draw_font_init(&font12, font, 0, 12.0f);
    draw_font_init(&font13, font, 0, 13.0f);   // fractional advances (7.8 px)
    draw_font_init(&font24, font, 0, 24.0f);

    // Light text on a dark title band.
    draw_rect(list, 0.0f, 0.0f, 192.0f, 18.0f, DRAW_RGB(45, 45, 48));
    draw_text(list, &font12, 4.0f, 13.0f, STR("ABCDE abcd"), DRAW_RGB(230, 230, 230));

    // Dark text on a light area, starting at a quarter pixel.
    draw_rect(list, 0.0f, 18.0f, 192.0f, 96.0f, DRAW_RGB(250, 250, 250));
    draw_text(list, &font13, 4.25f, 34.0f, STR("AbCdE ab\xC3\xA9"), DRAW_RGB(20, 20, 20));
    draw_text(list, &font24, 4.0f, 60.0f, STR("BDE\xE2\x82\xAC"), DRAW_RGB(0, 90, 200)); // U+20AC: missing glyph

    // Translucent overlapping rectangles.
    draw_rect(list, 120.0f, 24.0f, 170.0f, 64.0f, DRAW_RGBA(255, 0, 0, 128));
    draw_rect(list, 140.0f, 40.0f, 186.0f, 84.0f, DRAW_RGBA(0, 0, 255, 160));

    // Text and a rectangle cut by a clip rectangle.
    DrawRect clip = { 8, 66, 88, 90 };
    draw_set_clip(list, clip);
    draw_rect(list, 0.0f, 70.0f, 40.0f, 96.0f, DRAW_RGB(200, 230, 200));
    draw_text(list, &font24, 10.0f, 88.0f, STR("ABCDEABCDE"), DRAW_RGB(120, 0, 120));
    draw_reset_clip(list);
    draw_rect(list, 96.0f, 88.0f, 192.0f, 90.0f, DRAW_RGB(0, 0, 0));

    // Text written top to bottom (rotated glyphs), over the blue rectangle.
    draw_text_vertical(list, &font12, 176.0f, 22.0f, STR("AbCd"), DRAW_RGB(20, 20, 20));
}

// Images (icons) of the atlas's image page: generated so the scene is the
// same everywhere. `atlas` needs an image page of at least 32 x 32.
#define TEST_IMAGE_SCENE_WIDTH 64
#define TEST_IMAGE_SCENE_HEIGHT 32

static inline b32 test_scene_images(DrawList* list, GlyphAtlas* atlas, Arena* scratch) {
    // A 12 x 12 color gradient with a translucent ring and a transparent
    // corner, and an 8 x 8 opaque checkerboard.
    u32 gradient[12 * 12];
    for (u32 y = 0; y < 12; ++y) {
        for (u32 x = 0; x < 12; ++x) {
            u32 alpha = 255;
            if (x == 0 || y == 0 || x == 11 || y == 11) alpha = 96;
            if (x + y < 3) alpha = 0;
            gradient[y * 12 + x] = DRAW_RGBA(x * 21, y * 21, 255 - x * 10, alpha);
        }
    }
    u32 checker[8 * 8];
    for (u32 y = 0; y < 8; ++y) {
        for (u32 x = 0; x < 8; ++x) {
            checker[y * 8 + x] = ((x ^ y) & 1) ? DRAW_RGB(255, 255, 255) : DRAW_RGB(0, 0, 0);
        }
    }
    glyph_atlas_clear_images(atlas);
    DrawImage a, b;
    if (!glyph_atlas_add_image(atlas, gradient, 12, 12, 12, &a)) return 0;
    if (!glyph_atlas_add_image(atlas, checker, 8, 8, 8, &b)) return 0;

    draw_begin(list, atlas, scratch, TEST_IMAGE_SCENE_WIDTH, TEST_IMAGE_SCENE_HEIGHT);
    draw_rect(list, 0.0f, 0.0f, 64.0f, 16.0f, DRAW_RGB(240, 240, 240));
    draw_rect(list, 0.0f, 16.0f, 64.0f, 32.0f, DRAW_RGB(40, 40, 40));
    draw_image(list, 2.0f, 2.0f, 14.0f, 14.0f, a, DRAW_RGB(255, 255, 255));
    draw_image(list, 18.0f, 18.0f, 30.0f, 30.0f, a, DRAW_RGB(255, 255, 255));
    draw_image(list, 34.0f, 4.0f, 42.0f, 12.0f, b, DRAW_RGB(255, 255, 255));
    // Tinted and translucent (a disabled icon), then magnified twice.
    draw_image(list, 34.0f, 20.0f, 42.0f, 28.0f, b, DRAW_RGBA(255, 128, 0, 128));
    draw_image(list, 46.0f, 8.0f, 62.0f, 24.0f, b, DRAW_RGB(255, 255, 255));
    // Cut by a clip rectangle.
    DrawRect clip = { 16, 0, 22, 16 };
    draw_set_clip(list, clip);
    draw_image(list, 14.0f, 2.0f, 26.0f, 14.0f, a, DRAW_RGB(255, 255, 255));
    draw_reset_clip(list);
    return 1;
}
