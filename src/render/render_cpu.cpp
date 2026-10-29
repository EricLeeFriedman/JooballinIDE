// render_cpu.cpp - software reference renderer for draw lists.
#include "render/render_cpu.h"

#include <math.h>

static f32 unorm(u32 color, u32 shift) {
    return (f32)((color >> shift) & 0xFF) / 255.0f;
}

static u32 to_unorm(f32 value) {
    if (value <= 0.0f) return 0;
    if (value >= 1.0f) return 255;
    return (u32)(value * 255.0f + 0.5f);
}

f32 render_text_gamma(u32 color) {
    f32 luminance = 0.2126f * unorm(color, 0) + 0.7152f * unorm(color, 8) + 0.0722f * unorm(color, 16);
    return DRAW_TEXT_GAMMA_DARK + (DRAW_TEXT_GAMMA_LIGHT - DRAW_TEXT_GAMMA_DARK) * luminance;
}

void render_cpu(const DrawList* list, const GlyphAtlas* atlas, u32* pixels, u32 width, u32 height,
                u32 clear_color) {
    render_cpu_lists(&list, 1, atlas, pixels, width, height, clear_color);
}

static void render_cpu_list(const DrawList* list, const GlyphAtlas* atlas, u32* pixels, u32 width, u32 height) {
    for (u32 b = 0; b < list->batch_count; ++b) {
        const DrawBatch* batch = &list->batches[b];
        s32 clip_x0 = MAX(batch->clip.x0, 0);
        s32 clip_y0 = MAX(batch->clip.y0, 0);
        s32 clip_x1 = MIN(batch->clip.x1, (s32)width);
        s32 clip_y1 = MIN(batch->clip.y1, (s32)height);
        for (u32 q = batch->first; q < batch->first + batch->count; ++q) {
            const DrawQuad* quad = &list->quads[q];
            f32 r = unorm(quad->color, 0);
            f32 g = unorm(quad->color, 8);
            f32 bl = unorm(quad->color, 16);
            f32 a = unorm(quad->color, 24);
            f32 gamma = render_text_gamma(quad->color);
            // Pixels whose centers (px + 0.5) lie in [x0, x1).
            s32 x_begin = MAX((s32)ceilf(quad->x0 - 0.5f), clip_x0);
            s32 x_end = MIN((s32)ceilf(quad->x1 - 0.5f), clip_x1);
            s32 y_begin = MAX((s32)ceilf(quad->y0 - 0.5f), clip_y0);
            s32 y_end = MIN((s32)ceilf(quad->y1 - 0.5f), clip_y1);
            // Texel steps per pixel along x and y. A rotated quad's u runs
            // down and its v runs from the right edge to the left.
            b32 rotated = (quad->texture & DRAW_QUAD_ROTATED) != 0;
            f32 du = (quad->u1 - quad->u0) / (rotated ? quad->y1 - quad->y0 : quad->x1 - quad->x0);
            f32 dv = (quad->v1 - quad->v0) / (rotated ? quad->x1 - quad->x0 : quad->y1 - quad->y0);
            b32 image = (quad->texture & DRAW_QUAD_PAGE_MASK) == DRAW_TEXTURE_IMAGES;
            if (image && !atlas->images) continue;
            u32 tex_w = image ? atlas->image_width : atlas->width;
            u32 tex_h = image ? atlas->image_height : atlas->height;
            for (s32 y = y_begin; y < y_end; ++y) {
                f32 fy = (f32)y + 0.5f;
                f32 v = rotated ? 0.0f : quad->v0 + (fy - quad->y0) * dv;
                u32* row = pixels + (u64)y * width;
                for (s32 x = x_begin; x < x_end; ++x) {
                    f32 fx = (f32)x + 0.5f;
                    f32 u = rotated ? quad->u0 + (fy - quad->y0) * du : quad->u0 + (fx - quad->x0) * du;
                    if (rotated) v = quad->v0 + (quad->x1 - fx) * dv;
                    s32 ty = (s32)floorf(v);
                    ty = MAX(0, MIN(ty, (s32)tex_h - 1));
                    s32 tx = (s32)floorf(u);
                    tx = MAX(0, MIN(tx, (s32)tex_w - 1));
                    f32 sr = r, sg = g, sb = bl, alpha = 0.0f;
                    if (image) {
                        u32 texel = atlas->images[(u64)ty * tex_w + (u32)tx];
                        sr = r * unorm(texel, 0);
                        sg = g * unorm(texel, 8);
                        sb = bl * unorm(texel, 16);
                        alpha = a * unorm(texel, 24);
                    } else {
                        f32 coverage = (f32)atlas->pixels[(u64)ty * tex_w + (u32)tx] / 255.0f;
                        alpha = a * powf(coverage, gamma);
                    }
                    u32 dst = row[x];
                    f32 inv = 1.0f - alpha;
                    u32 out_r = to_unorm(sr * alpha + unorm(dst, 0) * inv);
                    u32 out_g = to_unorm(sg * alpha + unorm(dst, 8) * inv);
                    u32 out_b = to_unorm(sb * alpha + unorm(dst, 16) * inv);
                    u32 out_a = to_unorm(alpha + unorm(dst, 24) * inv);
                    row[x] = DRAW_RGBA(out_r, out_g, out_b, out_a);
                }
            }
        }
    }
}

void render_cpu_lists(const DrawList* const* lists, u32 list_count, const GlyphAtlas* atlas, u32* pixels,
                      u32 width, u32 height, u32 clear_color) {
    for (u64 i = 0; i < (u64)width * height; ++i) pixels[i] = clear_color;
    for (u32 i = 0; i < list_count; ++i) render_cpu_list(lists[i], atlas, pixels, width, height);
}
