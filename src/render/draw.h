// draw.h - platform independent draw lists.
//
// Everything the UI draws is a textured, colored, axis-aligned quad: solid
// rectangles sample the opaque corner of the glyph atlas, glyphs sample their
// coverage and images (icons) sample the atlas's RGBA image page, tinted by
// the quad's color. A frame is one flat array of quads split into batches that
// share a clip rectangle, which a GPU backend draws as one instanced draw call
// per batch. Quads outside the clip rectangle are culled while recording, so
// off-screen text never reaches the glyph cache.
//
// The draw list arrays are carved from an arena once; recording a frame never
// allocates. When a list is full further quads are dropped and `overflowed`
// is set.
#pragma once

#include "render/glyph_atlas.h"

// Coverage gamma applied to glyphs by every backend: dark text is thinned and
// light text is thickened to compensate for blending in gamma space. The
// exponent is lerp(DRAW_TEXT_GAMMA_DARK, DRAW_TEXT_GAMMA_LIGHT, luminance).
#define DRAW_TEXT_GAMMA_DARK 1.2f
#define DRAW_TEXT_GAMMA_LIGHT 0.8f

// Colors are 8-bit RGBA packed as r | g << 8 | b << 16 | a << 24 (the byte
// order of R8G8B8A8 in memory).
#define DRAW_RGBA(r, g, b, a) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | ((u32)(a) << 24))
#define DRAW_RGB(r, g, b) DRAW_RGBA(r, g, b, 255)

enum DrawTexture {
    DRAW_TEXTURE_GLYPHS = 0,   // 8-bit coverage: color with coverage as alpha
    DRAW_TEXTURE_IMAGES = 1,   // RGBA: texel * color
};

// Added to a quad's texture: the texels are turned a quarter turn clockwise
// (u runs down the quad, v runs from its right edge to its left), for text
// written top to bottom.
#define DRAW_QUAD_ROTATED 0x100u
#define DRAW_QUAD_PAGE_MASK 0xFFu

struct DrawQuad {
    f32 x0, y0, x1, y1;   // pixels, y down
    f32 u0, v0, u1, v1;   // atlas texels
    u32 color;
    u32 texture;          // DrawTexture, optionally | DRAW_QUAD_ROTATED
};

struct DrawRect {
    s32 x0, y0, x1, y1;   // half open: [x0, x1) x [y0, y1)
};

struct DrawBatch {
    u32 first;
    u32 count;
    DrawRect clip;
};

// A font at one pixel size, as used for drawing.
struct DrawFont {
    const Font* font;
    u32 id;              // the font's id in the glyph atlas
    f32 pixels_per_em;
    f32 scale;           // pixels per font unit
    f32 ascent;          // pixels above the baseline
    f32 descent;         // pixels below the baseline (positive)
    f32 line_height;
    f32 tab_width;       // pixels per tab stop (four spaces)
};

struct DrawList {
    DrawQuad*  quads;
    u32        quad_count;
    u32        quad_capacity;
    DrawBatch* batches;
    u32        batch_count;
    u32        batch_capacity;
    u32        width;
    u32        height;
    DrawRect   clip;
    b32        overflowed;
    GlyphAtlas* atlas;
    Arena*     scratch;   // glyph rasterization temporaries
};

b32  draw_list_init(DrawList* list, Arena* arena, u32 quad_capacity, u32 batch_capacity);
u64  draw_list_memory_required(u32 quad_capacity, u32 batch_capacity);
// Starts recording a frame for a width x height target.
void draw_begin(DrawList* list, GlyphAtlas* atlas, Arena* scratch, u32 width, u32 height);
// Restricts further drawing to `clip` (intersected with the target).
void draw_set_clip(DrawList* list, DrawRect clip);
void draw_reset_clip(DrawList* list);
void draw_rect(DrawList* list, f32 x0, f32 y0, f32 x1, f32 y1, u32 color);
// Draws an image of the atlas's image page (one texel per pixel when the
// rectangle has the image's size), multiplied by `tint`.
void draw_image(DrawList* list, f32 x0, f32 y0, f32 x1, f32 y1, DrawImage image, u32 tint);

void draw_font_init(DrawFont* font, const Font* source, u32 id, f32 pixels_per_em);
// Draws UTF-8 text with its baseline at `baseline`. Glyph positions are
// quantized to GLYPH_SUBPIXEL_STEPS horizontally and to whole pixels
// vertically. Invalid UTF-8 is drawn as U+FFFD and characters the font lacks
// as its missing glyph. Drawing stops as soon as the rest of the text cannot
// be visible (past the clip rectangle's right edge, or the whole line above
// or below it), so very long lines cost only their visible part. Returns the
// pen position where drawing stopped: after the last character when the
// whole text was laid out. Use draw_text_width to measure.
f32  draw_text(DrawList* list, const DrawFont* font, f32 x, f32 baseline, String text, u32 color);
// Like draw_text, starting at pen position `x` of a line that starts at
// `origin` (tab stops count from the origin): for drawing a line in pieces.
f32  draw_text_at(DrawList* list, const DrawFont* font, f32 origin, f32 x, f32 baseline, String text, u32 color);
// Draws text written top to bottom (each glyph turned a quarter turn
// clockwise): the baseline is the vertical line at `baseline_x` and the text
// starts at `y`. Returns the pen position (y) after the last character.
f32  draw_text_vertical(DrawList* list, const DrawFont* font, f32 baseline_x, f32 y, String text, u32 color);
// Width of the text as draw_text would advance it from x = 0.
f32  draw_text_width(const DrawFont* font, String text);
// Byte offset of the character boundary nearest to `x` (pixels from the
// start of the text, laid out as draw_text does).
u32  draw_text_hit(const DrawFont* font, String text, f32 x);

// Decodes the code point at text[*index] and advances *index (by one byte
// for invalid sequences, which decode to U+FFFD).
u32  utf8_next(String text, u32* index);
