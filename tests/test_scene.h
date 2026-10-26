// test_scene.h - the draw list scenes used by golden image tests.
//
// The same scene is rendered by the software reference renderer (core tests,
// every platform) and by the Direct3D 11 backend on WARP (Windows tests), and
// both are compared with the PNGs in tests/golden. Scenes use only the
// generated test font so they do not depend on installed fonts. Coordinates
// are whole pixels except where fractional pen positions are the point.
#pragma once

#include "draw.h"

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
}
