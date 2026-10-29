// render_cpu.h - a software reference implementation of the draw list contract.
//
// Renders a DrawList exactly as the GPU backends are specified to: a pixel is
// covered by a quad when its center lies in [x0, x1) x [y0, y1) and inside
// the batch clip rectangle; the atlas texel is found by interpolating the
// quad's texel rectangle at the pixel center; glyph coverage is shaped by the
// DRAW_TEXT_GAMMA exponent and blended with straight alpha over the target.
//
// It serves as the specification for golden image tests on every platform
// (GPU output is compared against images it produced) and is not meant to be
// fast.
#pragma once

#include "render/draw.h"

// Exponent applied to glyph coverage for a text color.
f32 render_text_gamma(u32 color);

// `pixels` holds width * height RGBA8 values (DRAW_RGBA byte order). It is
// cleared to `clear_color` first.
void render_cpu(const DrawList* list, const GlyphAtlas* atlas, u32* pixels, u32 width, u32 height,
                u32 clear_color);
// Draws several lists in order over one clear, like renderer_draw_lists.
void render_cpu_lists(const DrawList* const* lists, u32 list_count, const GlyphAtlas* atlas, u32* pixels,
                      u32 width, u32 height, u32 clear_color);
