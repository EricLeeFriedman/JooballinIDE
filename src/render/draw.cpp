// draw.cpp - draw list recording and text layout.
#include "render/draw.h"

#include <math.h>

u64 draw_list_memory_required(u32 quad_capacity, u32 batch_capacity) {
    return (u64)quad_capacity * sizeof(DrawQuad) + (u64)batch_capacity * sizeof(DrawBatch) + 2 * 64;
}

b32 draw_list_init(DrawList* list, Arena* arena, u32 quad_capacity, u32 batch_capacity) {
    memset(list, 0, sizeof(*list));
    list->quads = ARENA_PUSH_ARRAY_NOZERO(arena, DrawQuad, quad_capacity);
    list->batches = ARENA_PUSH_ARRAY_NOZERO(arena, DrawBatch, batch_capacity);
    if (!list->quads || !list->batches || quad_capacity == 0 || batch_capacity == 0) {
        memset(list, 0, sizeof(*list));
        return 0;
    }
    list->quad_capacity = quad_capacity;
    list->batch_capacity = batch_capacity;
    return 1;
}

void draw_begin(DrawList* list, GlyphAtlas* atlas, Arena* scratch, u32 width, u32 height) {
    list->quad_count = 0;
    list->batch_count = 0;
    list->width = width;
    list->height = height;
    list->overflowed = 0;
    list->atlas = atlas;
    list->scratch = scratch;
    draw_reset_clip(list);
}

void draw_reset_clip(DrawList* list) {
    list->clip.x0 = 0;
    list->clip.y0 = 0;
    list->clip.x1 = (s32)list->width;
    list->clip.y1 = (s32)list->height;
}

void draw_set_clip(DrawList* list, DrawRect clip) {
    list->clip.x0 = MAX(clip.x0, 0);
    list->clip.y0 = MAX(clip.y0, 0);
    list->clip.x1 = MIN(clip.x1, (s32)list->width);
    list->clip.y1 = MIN(clip.y1, (s32)list->height);
    if (list->clip.x1 < list->clip.x0) list->clip.x1 = list->clip.x0;
    if (list->clip.y1 < list->clip.y0) list->clip.y1 = list->clip.y0;
}

static b32 draw_same_rect(DrawRect a, DrawRect b) {
    return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
}

static void draw_push_quad(DrawList* list, f32 x0, f32 y0, f32 x1, f32 y1,
                           f32 u0, f32 v0, f32 u1, f32 v1, u32 color, u32 texture) {
    const DrawRect clip = list->clip;
    if (!(x1 > (f32)clip.x0 && x0 < (f32)clip.x1 && y1 > (f32)clip.y0 && y0 < (f32)clip.y1)) return;
    if (list->quad_count >= list->quad_capacity) {
        list->overflowed = 1;
        return;
    }
    DrawBatch* batch = list->batch_count ? &list->batches[list->batch_count - 1] : 0;
    if (!batch || !draw_same_rect(batch->clip, clip)) {
        if (batch && batch->count == 0) {
            batch->clip = clip;
        } else {
            if (list->batch_count >= list->batch_capacity) {
                list->overflowed = 1;
                return;
            }
            batch = &list->batches[list->batch_count++];
            batch->first = list->quad_count;
            batch->count = 0;
            batch->clip = clip;
        }
    }
    DrawQuad* quad = &list->quads[list->quad_count++];
    quad->x0 = x0;
    quad->y0 = y0;
    quad->x1 = x1;
    quad->y1 = y1;
    quad->u0 = u0;
    quad->v0 = v0;
    quad->u1 = u1;
    quad->v1 = v1;
    quad->color = color;
    quad->texture = texture;
    ++batch->count;
}

void draw_rect(DrawList* list, f32 x0, f32 y0, f32 x1, f32 y1, u32 color) {
    if (!(x1 > x0 && y1 > y0)) return;
    // Every corner samples the middle of the opaque atlas corner.
    const f32 solid = (f32)GLYPH_ATLAS_SOLID_SIZE * 0.5f - 0.5f;
    draw_push_quad(list, x0, y0, x1, y1, solid, solid, solid, solid, color, DRAW_TEXTURE_GLYPHS);
}

void draw_image(DrawList* list, f32 x0, f32 y0, f32 x1, f32 y1, DrawImage image, u32 tint) {
    if (!(x1 > x0 && y1 > y0) || image.width == 0 || image.height == 0) return;
    draw_push_quad(list, x0, y0, x1, y1, (f32)image.x, (f32)image.y, (f32)(image.x + image.width),
                   (f32)(image.y + image.height), tint, DRAW_TEXTURE_IMAGES);
}

// ---------------------------------------------------------------------------
// Text.

u32 utf8_next(String text, u32* index) {
    u32 i = *index;
    const u8* s = (const u8*)text.data;
    u32 c = s[i];
    u32 length = 0;
    u32 cp = 0;
    u32 minimum = 0;
    if (c < 0x80) {
        *index = i + 1;
        return c;
    } else if ((c & 0xE0) == 0xC0) {
        length = 2;
        cp = c & 0x1F;
        minimum = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        length = 3;
        cp = c & 0x0F;
        minimum = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        length = 4;
        cp = c & 0x07;
        minimum = 0x10000;
    }
    if (length == 0 || i + length > text.len) {
        *index = i + 1;
        return 0xFFFD;
    }
    for (u32 k = 1; k < length; ++k) {
        u32 next = s[i + k];
        if ((next & 0xC0) != 0x80) {
            *index = i + 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (next & 0x3F);
    }
    if (cp < minimum || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        *index = i + 1;
        return 0xFFFD;
    }
    *index = i + length;
    return cp;
}

void draw_font_init(DrawFont* font, const Font* source, u32 id, f32 pixels_per_em) {
    memset(font, 0, sizeof(*font));
    font->font = source;
    font->id = id;
    font->pixels_per_em = pixels_per_em;
    font->scale = font_scale(source, pixels_per_em);
    font->ascent = (f32)source->ascender * font->scale;
    font->descent = -(f32)source->descender * font->scale;
    font->line_height = (f32)(source->ascender - source->descender + source->line_gap) * font->scale;
    font->tab_width = 4.0f * (f32)source->fast_advance[' '] * font->scale;
}

static void draw_glyph_info(const DrawFont* font, u32 codepoint, u32* glyph, f32* advance) {
    const Font* source = font->font;
    if (codepoint < FONT_FAST_CODEPOINTS) {
        *glyph = source->fast_glyph[codepoint];
        *advance = (f32)source->fast_advance[codepoint] * font->scale;
    } else {
        *glyph = font_glyph_index(source, codepoint);
        *advance = (f32)font_glyph_advance(source, *glyph) * font->scale;
    }
}

// The tab stop after `offset` pixels from where stops count. The pen gets
// there through float sums that can fall a hair short of a stop it is on, so
// anything within 1/256 of a stop counts as on it; otherwise a tab could add
// no width.
static f32 draw_tab_stop(const DrawFont* font, f32 offset) {
    if (font->tab_width <= 0.0f) return offset;
    return floorf(offset / font->tab_width + 1.0f + 1.0f / 256.0f) * font->tab_width;
}

// Shared layout loop: advances the pen (starting at `pen`) exactly like
// drawing does; tab stops count from `x`. When `list` is null nothing is
// drawn.
static f32 draw_text_run(DrawList* list, const DrawFont* font, f32 x, f32 pen, f32 baseline, String text,
                         u32 color) {
    const Font* source = font->font;
    f32 base = floorf(baseline + 0.5f);
    b32 visible = list != 0 && list->atlas != 0;
    DrawRect clip;
    memset(&clip, 0, sizeof(clip));
    if (visible) {
        clip = list->clip;
        visible = clip.x1 > clip.x0 && base - font->ascent - 1.0f < (f32)clip.y1 &&
                  base + font->descent + 1.0f > (f32)clip.y0;
    }
    if (list && !visible) return pen;
    // Glyph bitmaps can reach beyond their advance; one em of slack is plenty.
    f32 slack = font->pixels_per_em;
    u32 previous = INVALID_INDEX;
    u32 i = 0;
    while (i < text.len) {
        u32 codepoint = (u8)text.data[i];
        if (codepoint < 0x80) ++i;
        else codepoint = utf8_next(text, &i);
        if (codepoint == '\t') {
            pen = x + draw_tab_stop(font, pen - x);
            previous = INVALID_INDEX;
            continue;
        }
        if (codepoint == '\n' || codepoint == '\r') {
            previous = INVALID_INDEX;
            continue;
        }
        u32 glyph;
        f32 advance;
        draw_glyph_info(font, codepoint, &glyph, &advance);
        if (previous != INVALID_INDEX && source->kern_pair_count) {
            pen += (f32)font_kerning(source, previous, glyph) * font->scale;
        }
        if (visible && pen - slack >= (f32)clip.x1) break;
        if (visible && pen + advance + slack > (f32)clip.x0) {
            f32 origin = floorf(pen);
            u32 subpixel = (u32)((pen - origin) * (f32)GLYPH_SUBPIXEL_STEPS);
            if (subpixel >= GLYPH_SUBPIXEL_STEPS) subpixel = GLYPH_SUBPIXEL_STEPS - 1;
            const GlyphEntry* entry = glyph_atlas_get(list->atlas, source, font->id, glyph,
                                                      font->pixels_per_em, subpixel, list->scratch);
            if (entry && entry->width) {
                f32 x0 = origin + (f32)entry->left;
                f32 y0 = base + (f32)entry->top;
                f32 u0 = (f32)entry->x;
                f32 v0 = (f32)entry->y;
                draw_push_quad(list, x0, y0, x0 + (f32)entry->width, y0 + (f32)entry->height,
                               u0, v0, u0 + (f32)entry->width, v0 + (f32)entry->height, color, DRAW_TEXTURE_GLYPHS);
            }
        }
        pen += advance;
        previous = glyph;
    }
    return pen;
}

f32 draw_text(DrawList* list, const DrawFont* font, f32 x, f32 baseline, String text, u32 color) {
    return draw_text_run(list, font, x, x, baseline, text, color);
}

f32 draw_text_at(DrawList* list, const DrawFont* font, f32 origin, f32 x, f32 baseline, String text, u32 color) {
    return draw_text_run(list, font, origin, x, baseline, text, color);
}

f32 draw_text_vertical(DrawList* list, const DrawFont* font, f32 baseline_x, f32 y, String text, u32 color) {
    const Font* source = font->font;
    if (!source || !list || !list->atlas) return y;
    // Glyph point (gx, gy) relative to the pen lands at (base - gy, pen + gx).
    f32 base = floorf(baseline_x + 0.5f);
    DrawRect clip = list->clip;
    if (!(clip.x1 > clip.x0 && base - font->descent - 1.0f < (f32)clip.x1 && base + font->ascent + 1.0f > (f32)clip.x0)) {
        return y + draw_text_width(font, text);
    }
    f32 slack = font->pixels_per_em;
    f32 pen = y;
    u32 previous = INVALID_INDEX;
    u32 i = 0;
    while (i < text.len) {
        u32 codepoint = (u8)text.data[i];
        if (codepoint < 0x80) ++i;
        else codepoint = utf8_next(text, &i);
        if (codepoint == '\t' || codepoint == '\n' || codepoint == '\r') {
            previous = INVALID_INDEX;
            continue;
        }
        u32 glyph;
        f32 advance;
        draw_glyph_info(font, codepoint, &glyph, &advance);
        if (previous != INVALID_INDEX && source->kern_pair_count) {
            pen += (f32)font_kerning(source, previous, glyph) * font->scale;
        }
        if (pen - slack >= (f32)clip.y1) break;
        if (pen + advance + slack > (f32)clip.y0) {
            f32 origin = floorf(pen);
            u32 subpixel = (u32)((pen - origin) * (f32)GLYPH_SUBPIXEL_STEPS);
            if (subpixel >= GLYPH_SUBPIXEL_STEPS) subpixel = GLYPH_SUBPIXEL_STEPS - 1;
            const GlyphEntry* entry = glyph_atlas_get(list->atlas, source, font->id, glyph, font->pixels_per_em,
                                                      subpixel, list->scratch);
            if (entry && entry->width) {
                f32 x1 = base - (f32)entry->top;
                f32 x0 = x1 - (f32)entry->height;
                f32 y0 = origin + (f32)entry->left;
                f32 u0 = (f32)entry->x;
                f32 v0 = (f32)entry->y;
                draw_push_quad(list, x0, y0, x1, y0 + (f32)entry->width, u0, v0, u0 + (f32)entry->width,
                               v0 + (f32)entry->height, color, DRAW_TEXTURE_GLYPHS | DRAW_QUAD_ROTATED);
            }
        }
        pen += advance;
        previous = glyph;
    }
    return pen;
}

f32 draw_text_width(const DrawFont* font, String text) {
    return draw_text_run(0, font, 0.0f, 0.0f, 0.0f, text, 0);
}

u32 draw_text_hit(const DrawFont* font, String text, f32 x) {
    const Font* source = font->font;
    if (!source) return 0;
    f32 pen = 0.0f;
    u32 previous = INVALID_INDEX;
    u32 i = 0;
    while (i < text.len) {
        u32 start = i;
        u32 codepoint = (u8)text.data[i];
        if (codepoint < 0x80) ++i;
        else codepoint = utf8_next(text, &i);
        f32 next = pen;
        if (codepoint == '\t') {
            next = draw_tab_stop(font, pen);
            previous = INVALID_INDEX;
        } else if (codepoint == '\n' || codepoint == '\r') {
            previous = INVALID_INDEX;
        } else {
            u32 glyph;
            f32 advance;
            draw_glyph_info(font, codepoint, &glyph, &advance);
            if (previous != INVALID_INDEX && source->kern_pair_count) {
                pen += (f32)font_kerning(source, previous, glyph) * font->scale;
            }
            next = pen + advance;
            previous = glyph;
        }
        // The nearer edge of this character wins.
        if (x < (pen + next) * 0.5f) return start;
        pen = next;
    }
    return text.len;
}
