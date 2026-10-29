// font.h - TrueType font parsing and glyph rasterization.
//
// Reads TrueType (glyf outline) fonts and font collections straight from the
// file bytes; nothing is copied and nothing is allocated at load time. Glyph
// outlines are flattened into line segments and rasterized with exact-area
// coverage accumulation (grayscale anti-aliasing, no hinting). Temporary
// memory for outlines and coverage comes from a caller supplied scratch arena.
//
// Every read is bounds checked: damaged or hostile font files produce blank or
// missing glyphs, never out-of-bounds accesses.
#pragma once

#include "base/arena.h"

// Glyph indices and advances for these code points are looked up once at
// load so drawing ASCII text never touches the cmap.
#define FONT_FAST_CODEPOINTS 128
// Glyphs larger than this in either dimension (in pixels) are not rasterized.
#define FONT_MAX_GLYPH_PIXELS 512
// Upper bound on line segments per flattened glyph outline.
#define FONT_MAX_LINES 16384

struct Font {
    const u8* data;
    u32 size;
    // Table locations (offsets into data, lengths in bytes).
    u32 glyf, glyf_len;
    u32 loca, loca_len;
    u32 hmtx, hmtx_len;
    u32 cmap_table;       // chosen cmap subtable
    u32 kern_pairs;       // first pair of a format 0 'kern' subtable, or 0
    u32 kern_pair_count;
    u16 cmap_format;      // 4 or 12; 0 when the font has no usable cmap
    b32 cmap_symbol;      // (3,0) symbol encoding: ASCII lives at U+F000
    u32 glyph_count;
    u32 hmetric_count;
    u32 units_per_em;
    b32 loca_long;
    s32 ascender;         // font units, y up
    s32 descender;        // font units, negative below the baseline
    s32 line_gap;
    u16 fast_glyph[FONT_FAST_CODEPOINTS];
    u16 fast_advance[FONT_FAST_CODEPOINTS];
};

// Number of faces in a font file (1 for a plain .ttf, n for a .ttc), or 0
// when the data is not a TrueType font.
u32 font_face_count(const void* data, u32 size);
// Prepares `font` to read face `face_index` of the file. The data must stay
// valid while the font is used. Returns 0 for unsupported or damaged files
// (including CFF-flavored OpenType, which has no glyf outlines).
b32 font_init(Font* font, const void* data, u32 size, u32 face_index);

// Glyph index for a Unicode code point; 0 (the "missing glyph" box) when the
// font does not map it.
u32 font_glyph_index(const Font* font, u32 codepoint);
// Horizontal advance in font units.
u32 font_glyph_advance(const Font* font, u32 glyph);
// Kerning adjustment between two glyphs in font units (from a format 0 'kern'
// table; 0 when the font has none).
s32 font_kerning(const Font* font, u32 left, u32 right);
// Pixels per font unit for a font size given in pixels per em.
f32 font_scale(const Font* font, f32 pixels_per_em);

// An 8-bit coverage bitmap. `left` and `top` place its top-left pixel relative
// to the pen position on the baseline (y grows downward). Every bitmap has a
// one pixel border of zero coverage. Blank glyphs have zero width and height.
struct GlyphBitmap {
    u8* pixels;
    u32 width;
    u32 height;
    s32 left;
    s32 top;
};

// Rasterizes a glyph at `pixels_per_em`, shifted right by `subpixel_x` (0..1)
// pixels so that text can be positioned at fractional pen positions. The
// pixels and all temporaries come from `scratch`. Returns 0 (with an empty
// bitmap) when the outline is damaged, too large or does not fit in scratch.
b32 font_rasterize_glyph(const Font* font, u32 glyph, f32 pixels_per_em, f32 subpixel_x,
                         Arena* scratch, GlyphBitmap* out);

// Line segment in pixel space (y down).
struct FontLine {
    f32 x0, y0, x1, y1;
};

// Accumulates exact signed-area coverage of closed outlines given as line
// segments into `width` x `height` pixels. Segments must lie within
// [1, width - 1] x [0, height]. `accumulation` must hold width * height
// floats and is overwritten. Exposed for tests.
void font_rasterize_lines(const FontLine* lines, u32 line_count, u32 width, u32 height,
                          f32* accumulation, u8* out_pixels);
