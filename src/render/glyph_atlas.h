// glyph_atlas.h - a fixed-size cache of rasterized glyphs in one 8-bit texture.
//
// The atlas is a CPU copy of an R8 GPU texture plus the bookkeeping that maps
// (font, glyph, size, subpixel offset) to a rectangle in it. All arrays are
// carved from an arena at init; the cache never grows. Glyphs are packed into
// horizontal shelves of similar height. When space runs out, the least
// recently used shelves are evicted (never ones drawn in the current frame)
// and adjacent free shelves merge so that taller glyphs still fit.
//
// The renderer uploads the dirty rectangle once per frame and then clears it.
// The top-left GLYPH_ATLAS_SOLID_SIZE square is fully opaque and never
// evicted: solid rectangles sample it.
//
// An atlas can also own an optional RGBA image page (a second GPU texture)
// for small color images such as file icons. Images are packed into shelves
// as they are added and stay until glyph_atlas_clear_images; the caller keeps
// the returned rectangles.
#pragma once

#include "render/font.h"

#define GLYPH_SUBPIXEL_STEPS 4
#define GLYPH_ATLAS_MAX_FONTS 64
#define GLYPH_ATLAS_SOLID_SIZE 4
#define GLYPH_ATLAS_MAX_SHELVES 1024

struct GlyphEntry {
    s16 left;    // bitmap offset from the pen position, pixels (y down)
    s16 top;
    u16 width;   // 0 for blank glyphs (spaces), which occupy no atlas space
    u16 height;
    u16 x;       // atlas position
    u16 y;
};

// Shelf records live in a fixed pool so glyph slots can refer to them by a
// stable index; shelf_order lists the records in use from top to bottom.
struct GlyphShelf {
    u32 y;
    u32 height;
    u32 cursor_x;     // next free column
    u64 last_used;    // frame number of the last lookup that hit this shelf
    u32 first_slot;   // linked list of the glyphs stored on this shelf
    u8  used;         // record is in shelf_order
    u8  active;       // 0: free band available for new shelves
};

// A rectangle of the image page.
struct DrawImage {
    u16 x, y;
    u16 width, height;   // 0 for no image
};

struct GlyphAtlasStats {
    u32 glyphs;           // glyphs currently cached
    u32 rasterized;       // total rasterizations (cache misses)
    u32 evicted_shelves;  // total shelves evicted
    u32 failures;         // glyphs that could not be rasterized or placed
};

struct GlyphAtlas {
    u8* pixels;
    u32 width;
    u32 height;
    // Region changed since the last upload; empty when dirty_x0 >= dirty_x1.
    u32 dirty_x0, dirty_y0, dirty_x1, dirty_y1;

    // Open addressing table of keys -> slot (linear probing).
    u64* table_keys;      // 0 marks an empty bucket
    u32* table_slots;
    u32  table_mask;

    // Glyph slots (parallel arrays).
    GlyphEntry* entries;
    u64* slot_keys;
    u32* slot_shelf;      // INVALID_INDEX for blank glyphs
    u32* slot_next;       // next slot on the same shelf, or free list link
    u32  slot_capacity;
    u32  free_slot;

    // Ordered shelves cover rows [GLYPH_ATLAS_SOLID_SIZE, height) exactly.
    GlyphShelf shelves[GLYPH_ATLAS_MAX_SHELVES];
    u16 shelf_order[GLYPH_ATLAS_MAX_SHELVES];
    u32 shelf_count;

    u64 frame;
    GlyphAtlasStats stats;

    // Optional RGBA image page (DRAW_RGBA pixels, straight alpha).
    u32* images;
    u32  image_width;
    u32  image_height;
    u32  image_dirty_x0, image_dirty_y0, image_dirty_x1, image_dirty_y1;
    u32  image_shelf_y;       // top of the current image shelf
    u32  image_shelf_height;
    u32  image_cursor_x;
};

// Carves the pixels (width * height bytes) and tables for `slot_capacity`
// glyphs from `arena`. Width and height must be at least 64 and at most 16384.
b32 glyph_atlas_init(GlyphAtlas* atlas, Arena* arena, u32 width, u32 height, u32 slot_capacity);
// Bytes glyph_atlas_init takes from its arena.
u64 glyph_atlas_memory_required(u32 width, u32 height, u32 slot_capacity);
// Starts a new frame: glyphs looked up from now on are protected from eviction
// until the next call.
void glyph_atlas_begin_frame(GlyphAtlas* atlas);
// Returns the glyph, rasterizing and placing it on a miss. The pointer stays
// valid until the next glyph_atlas_begin_frame. `font_id` (below
// GLYPH_ATLAS_MAX_FONTS) identifies `font` among the fonts sharing the atlas;
// `subpixel` (below GLYPH_SUBPIXEL_STEPS) selects the horizontal offset in
// quarter pixels. Rasterization temporaries come from `scratch` and are
// released before returning. Returns null when the glyph cannot be drawn.
const GlyphEntry* glyph_atlas_get(GlyphAtlas* atlas, const Font* font, u32 font_id, u32 glyph,
                                  f32 pixels_per_em, u32 subpixel, Arena* scratch);
// Forgets every cached glyph (for example when fonts are reloaded).
void glyph_atlas_clear(GlyphAtlas* atlas);
// Both pages.
void glyph_atlas_mark_all_dirty(GlyphAtlas* atlas);
void glyph_atlas_clear_dirty(GlyphAtlas* atlas);

// Carves a width * height RGBA image page from `arena` (at least 16 and at
// most 4096 pixels on each side).
b32 glyph_atlas_init_images(GlyphAtlas* atlas, Arena* arena, u32 width, u32 height);
// Copies a width * height image (`stride` pixels per row) into the image
// page. Returns 0 when it does not fit; *out is then empty. One transparent
// pixel separates images.
b32 glyph_atlas_add_image(GlyphAtlas* atlas, const u32* pixels, u32 width, u32 height, u32 stride, DrawImage* out);
// Forgets every image (for example when icons are drawn at a new size).
void glyph_atlas_clear_images(GlyphAtlas* atlas);
