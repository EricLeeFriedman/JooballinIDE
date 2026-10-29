// glyph_atlas.cpp - glyph cache: hash table, shelf packing and LRU eviction.
#include "render/glyph_atlas.h"

#define GLYPH_KEY_PRESENT (1ull << 63)

static u32 atlas_table_size(u32 slot_capacity) {
    u32 size = 16;
    while (size < slot_capacity * 2) size <<= 1;
    return size;
}

u64 glyph_atlas_memory_required(u32 width, u32 height, u32 slot_capacity) {
    u64 table = atlas_table_size(slot_capacity);
    u64 bytes = (u64)width * height;
    bytes += table * (sizeof(u64) + sizeof(u32));
    bytes += (u64)slot_capacity * (sizeof(GlyphEntry) + sizeof(u64) + 2 * sizeof(u32));
    return bytes + 8 * 64; // alignment padding of each array
}

static void atlas_mark_dirty(GlyphAtlas* atlas, u32 x0, u32 y0, u32 x1, u32 y1) {
    if (atlas->dirty_x0 >= atlas->dirty_x1) {
        atlas->dirty_x0 = x0;
        atlas->dirty_y0 = y0;
        atlas->dirty_x1 = x1;
        atlas->dirty_y1 = y1;
        return;
    }
    atlas->dirty_x0 = MIN(atlas->dirty_x0, x0);
    atlas->dirty_y0 = MIN(atlas->dirty_y0, y0);
    atlas->dirty_x1 = MAX(atlas->dirty_x1, x1);
    atlas->dirty_y1 = MAX(atlas->dirty_y1, y1);
}

static void atlas_mark_image_dirty(GlyphAtlas* atlas, u32 x0, u32 y0, u32 x1, u32 y1) {
    if (atlas->image_dirty_x0 >= atlas->image_dirty_x1) {
        atlas->image_dirty_x0 = x0;
        atlas->image_dirty_y0 = y0;
        atlas->image_dirty_x1 = x1;
        atlas->image_dirty_y1 = y1;
        return;
    }
    atlas->image_dirty_x0 = MIN(atlas->image_dirty_x0, x0);
    atlas->image_dirty_y0 = MIN(atlas->image_dirty_y0, y0);
    atlas->image_dirty_x1 = MAX(atlas->image_dirty_x1, x1);
    atlas->image_dirty_y1 = MAX(atlas->image_dirty_y1, y1);
}

void glyph_atlas_mark_all_dirty(GlyphAtlas* atlas) {
    atlas_mark_dirty(atlas, 0, 0, atlas->width, atlas->height);
    if (atlas->images) atlas_mark_image_dirty(atlas, 0, 0, atlas->image_width, atlas->image_height);
}

void glyph_atlas_clear_dirty(GlyphAtlas* atlas) {
    atlas->dirty_x0 = atlas->dirty_y0 = atlas->dirty_x1 = atlas->dirty_y1 = 0;
    atlas->image_dirty_x0 = atlas->image_dirty_y0 = atlas->image_dirty_x1 = atlas->image_dirty_y1 = 0;
}

// ---------------------------------------------------------------------------
// Image page.

b32 glyph_atlas_init_images(GlyphAtlas* atlas, Arena* arena, u32 width, u32 height) {
    if (width < 16 || height < 16 || width > 4096 || height > 4096) return 0;
    u32* pixels = ARENA_PUSH_ARRAY(arena, u32, (u64)width * height);
    if (!pixels) return 0;
    atlas->images = pixels;
    atlas->image_width = width;
    atlas->image_height = height;
    glyph_atlas_clear_images(atlas);
    return 1;
}

void glyph_atlas_clear_images(GlyphAtlas* atlas) {
    if (!atlas->images) return;
    memset(atlas->images, 0, (size_t)atlas->image_width * atlas->image_height * sizeof(u32));
    atlas->image_shelf_y = 0;
    atlas->image_shelf_height = 0;
    atlas->image_cursor_x = 0;
    atlas_mark_image_dirty(atlas, 0, 0, atlas->image_width, atlas->image_height);
}

b32 glyph_atlas_add_image(GlyphAtlas* atlas, const u32* pixels, u32 width, u32 height, u32 stride, DrawImage* out) {
    memset(out, 0, sizeof(*out));
    if (!atlas->images || width == 0 || height == 0 || width > atlas->image_width || height > atlas->image_height) {
        return 0;
    }
    // Images are padded by one transparent pixel to the right and below.
    u32 x = atlas->image_cursor_x;
    u32 y = atlas->image_shelf_y;
    if (x + width > atlas->image_width) {
        y += atlas->image_shelf_height;
        x = 0;
        atlas->image_shelf_y = y;
        atlas->image_shelf_height = 0;
    }
    if (y + height > atlas->image_height) return 0;
    for (u32 row = 0; row < height; ++row) {
        memcpy(atlas->images + (u64)(y + row) * atlas->image_width + x, pixels + (u64)row * stride,
               (size_t)width * sizeof(u32));
    }
    atlas->image_cursor_x = x + width + 1;
    atlas->image_shelf_height = MAX(atlas->image_shelf_height, height + 1);
    atlas_mark_image_dirty(atlas, x, y, x + width, y + height);
    out->x = (u16)x;
    out->y = (u16)y;
    out->width = (u16)width;
    out->height = (u16)height;
    return 1;
}

void glyph_atlas_clear(GlyphAtlas* atlas) {
    u32 table_size = atlas->table_mask + 1;
    memset(atlas->table_keys, 0, (size_t)table_size * sizeof(u64));
    for (u32 i = 0; i < atlas->slot_capacity; ++i) {
        atlas->slot_next[i] = i + 1 < atlas->slot_capacity ? i + 1 : INVALID_INDEX;
        atlas->slot_shelf[i] = INVALID_INDEX;
    }
    atlas->free_slot = atlas->slot_capacity ? 0 : INVALID_INDEX;
    memset(atlas->shelves, 0, sizeof(atlas->shelves));
    GlyphShelf* band = &atlas->shelves[0];
    band->y = GLYPH_ATLAS_SOLID_SIZE;
    band->height = atlas->height - GLYPH_ATLAS_SOLID_SIZE;
    band->first_slot = INVALID_INDEX;
    band->used = 1;
    atlas->shelf_order[0] = 0;
    atlas->shelf_count = 1;
    atlas->stats.glyphs = 0;
}

b32 glyph_atlas_init(GlyphAtlas* atlas, Arena* arena, u32 width, u32 height, u32 slot_capacity) {
    memset(atlas, 0, sizeof(*atlas));
    if (width < 64 || height < 64 || width > 16384 || height > 16384 || slot_capacity == 0) return 0;
    u32 table_size = atlas_table_size(slot_capacity);
    atlas->pixels = ARENA_PUSH_ARRAY(arena, u8, (u64)width * height);
    atlas->table_keys = ARENA_PUSH_ARRAY(arena, u64, table_size);
    atlas->table_slots = ARENA_PUSH_ARRAY(arena, u32, table_size);
    atlas->entries = ARENA_PUSH_ARRAY(arena, GlyphEntry, slot_capacity);
    atlas->slot_keys = ARENA_PUSH_ARRAY(arena, u64, slot_capacity);
    atlas->slot_shelf = ARENA_PUSH_ARRAY(arena, u32, slot_capacity);
    atlas->slot_next = ARENA_PUSH_ARRAY(arena, u32, slot_capacity);
    if (!atlas->pixels || !atlas->table_keys || !atlas->table_slots || !atlas->entries ||
        !atlas->slot_keys || !atlas->slot_shelf || !atlas->slot_next) {
        memset(atlas, 0, sizeof(*atlas));
        return 0;
    }
    atlas->width = width;
    atlas->height = height;
    atlas->table_mask = table_size - 1;
    atlas->slot_capacity = slot_capacity;
    for (u32 y = 0; y < GLYPH_ATLAS_SOLID_SIZE; ++y) {
        memset(atlas->pixels + (u64)y * width, 0xFF, GLYPH_ATLAS_SOLID_SIZE);
    }
    glyph_atlas_clear(atlas);
    glyph_atlas_mark_all_dirty(atlas);
    atlas->frame = 1;
    return 1;
}

void glyph_atlas_begin_frame(GlyphAtlas* atlas) {
    ++atlas->frame;
}

// ---------------------------------------------------------------------------
// Hash table.

static u32 atlas_home(const GlyphAtlas* atlas, u64 key) {
    return (u32)((key * 0x9E3779B97F4A7C15ull) >> 32) & atlas->table_mask;
}

static u32 atlas_table_find(const GlyphAtlas* atlas, u64 key) {
    u32 i = atlas_home(atlas, key);
    for (;;) {
        u64 k = atlas->table_keys[i];
        if (k == key) return i;
        if (k == 0) return INVALID_INDEX;
        i = (i + 1) & atlas->table_mask;
    }
}

static void atlas_table_insert(GlyphAtlas* atlas, u64 key, u32 slot) {
    u32 i = atlas_home(atlas, key);
    while (atlas->table_keys[i] != 0) i = (i + 1) & atlas->table_mask;
    atlas->table_keys[i] = key;
    atlas->table_slots[i] = slot;
}

// Backward-shift deletion keeps probe sequences intact without tombstones.
static void atlas_table_remove(GlyphAtlas* atlas, u64 key) {
    u32 hole = atlas_table_find(atlas, key);
    if (hole == INVALID_INDEX) return;
    u32 j = hole;
    for (;;) {
        j = (j + 1) & atlas->table_mask;
        u64 k = atlas->table_keys[j];
        if (k == 0) break;
        u32 home = atlas_home(atlas, k);
        // Move k into the hole unless its home lies cyclically in (hole, j].
        b32 stays = hole <= j ? (home > hole && home <= j) : (home > hole || home <= j);
        if (stays) continue;
        atlas->table_keys[hole] = k;
        atlas->table_slots[hole] = atlas->table_slots[j];
        hole = j;
    }
    atlas->table_keys[hole] = 0;
}

// ---------------------------------------------------------------------------
// Shelves.

static void atlas_evict_shelf(GlyphAtlas* atlas, u32 shelf_index) {
    GlyphShelf* shelf = &atlas->shelves[shelf_index];
    u32 slot = shelf->first_slot;
    while (slot != INVALID_INDEX) {
        u32 next = atlas->slot_next[slot];
        atlas_table_remove(atlas, atlas->slot_keys[slot]);
        atlas->slot_shelf[slot] = INVALID_INDEX;
        atlas->slot_next[slot] = atlas->free_slot;
        atlas->free_slot = slot;
        --atlas->stats.glyphs;
        slot = next;
    }
    if (shelf->active) ++atlas->stats.evicted_shelves;
    shelf->first_slot = INVALID_INDEX;
    shelf->active = 0;
    shelf->cursor_x = 0;
}

static u32 atlas_new_record(GlyphAtlas* atlas) {
    for (u32 i = 0; i < GLYPH_ATLAS_MAX_SHELVES; ++i) {
        if (!atlas->shelves[i].used) return i;
    }
    return INVALID_INDEX;
}

static void atlas_order_insert(GlyphAtlas* atlas, u32 position, u32 record) {
    memmove(&atlas->shelf_order[position + 1], &atlas->shelf_order[position],
            (atlas->shelf_count - position) * sizeof(u16));
    atlas->shelf_order[position] = (u16)record;
    ++atlas->shelf_count;
}

static void atlas_order_remove(GlyphAtlas* atlas, u32 position, u32 count) {
    memmove(&atlas->shelf_order[position], &atlas->shelf_order[position + count],
            (atlas->shelf_count - position - count) * sizeof(u16));
    atlas->shelf_count -= count;
}

// Turns the free band at `position` into an active shelf of `height` rows,
// leaving the rest of the band free.
static u32 atlas_split(GlyphAtlas* atlas, u32 position, u32 height) {
    u32 index = atlas->shelf_order[position];
    GlyphShelf* shelf = &atlas->shelves[index];
    if (shelf->height > height) {
        u32 rest = atlas_new_record(atlas);
        if (rest != INVALID_INDEX) {
            GlyphShelf* band = &atlas->shelves[rest];
            memset(band, 0, sizeof(*band));
            band->y = shelf->y + height;
            band->height = shelf->height - height;
            band->first_slot = INVALID_INDEX;
            band->used = 1;
            shelf->height = height;
            atlas_order_insert(atlas, position + 1, rest);
        }
    }
    shelf->active = 1;
    shelf->cursor_x = 0;
    shelf->first_slot = INVALID_INDEX;
    shelf->last_used = atlas->frame;
    return index;
}

// Evicts the least recently used run of adjacent shelves (none of them used
// this frame) that is at least `height` rows tall and merges it into one band.
static u32 atlas_evict_band(GlyphAtlas* atlas, u32 height) {
    u32 best_first = INVALID_INDEX;
    u32 best_last = 0;
    u64 best_score = ~0ull;
    for (u32 i = 0; i < atlas->shelf_count; ++i) {
        u32 total = 0;
        u64 score = 0;
        for (u32 j = i; j < atlas->shelf_count; ++j) {
            const GlyphShelf* shelf = &atlas->shelves[atlas->shelf_order[j]];
            if (shelf->active && shelf->last_used >= atlas->frame) break;
            total += shelf->height;
            if (shelf->active && shelf->last_used > score) score = shelf->last_used;
            if (score >= best_score) break;
            if (total >= height) {
                best_first = i;
                best_last = j;
                best_score = score;
                break;
            }
        }
    }
    if (best_first == INVALID_INDEX) return INVALID_INDEX;
    u32 first = atlas->shelf_order[best_first];
    u32 merged = 0;
    for (u32 j = best_first; j <= best_last; ++j) {
        u32 index = atlas->shelf_order[j];
        atlas_evict_shelf(atlas, index);
        merged += atlas->shelves[index].height;
        if (index != first) atlas->shelves[index].used = 0;
    }
    atlas->shelves[first].height = merged;
    atlas_order_remove(atlas, best_first + 1, best_last - best_first);
    return best_first;
}

// Finds room for a width x height bitmap. Returns the shelf record index.
static u32 atlas_place(GlyphAtlas* atlas, u32 width, u32 height, u32* out_x) {
    u32 bucket = (height + 3) & ~3u;
    if (width > atlas->width || bucket > atlas->height - GLYPH_ATLAS_SOLID_SIZE) return INVALID_INDEX;
    u32 shelf_index = INVALID_INDEX;
    u32 best_band = INVALID_INDEX;
    for (u32 i = 0; i < atlas->shelf_count; ++i) {
        u32 index = atlas->shelf_order[i];
        const GlyphShelf* shelf = &atlas->shelves[index];
        if (shelf->active) {
            if (shelf->height == bucket && shelf->cursor_x + width <= atlas->width) {
                shelf_index = index;
                break;
            }
        } else if (shelf->height >= bucket &&
                   (best_band == INVALID_INDEX ||
                    shelf->height < atlas->shelves[atlas->shelf_order[best_band]].height)) {
            best_band = i;
        }
    }
    if (shelf_index == INVALID_INDEX) {
        if (best_band == INVALID_INDEX) best_band = atlas_evict_band(atlas, bucket);
        if (best_band == INVALID_INDEX) return INVALID_INDEX;
        shelf_index = atlas_split(atlas, best_band, bucket);
    }
    GlyphShelf* shelf = &atlas->shelves[shelf_index];
    *out_x = shelf->cursor_x;
    shelf->cursor_x += width;
    shelf->last_used = atlas->frame;
    return shelf_index;
}

static u32 atlas_alloc_slot(GlyphAtlas* atlas) {
    if (atlas->free_slot == INVALID_INDEX) {
        // Every slot is taken: evict the least recently used shelf with glyphs.
        u32 victim = INVALID_INDEX;
        for (u32 i = 0; i < atlas->shelf_count; ++i) {
            u32 index = atlas->shelf_order[i];
            const GlyphShelf* shelf = &atlas->shelves[index];
            if (!shelf->active || shelf->first_slot == INVALID_INDEX || shelf->last_used >= atlas->frame) continue;
            if (victim == INVALID_INDEX || shelf->last_used < atlas->shelves[victim].last_used) victim = index;
        }
        if (victim == INVALID_INDEX) return INVALID_INDEX;
        atlas_evict_shelf(atlas, victim);
    }
    u32 slot = atlas->free_slot;
    atlas->free_slot = atlas->slot_next[slot];
    return slot;
}

// ---------------------------------------------------------------------------
// Lookup.

const GlyphEntry* glyph_atlas_get(GlyphAtlas* atlas, const Font* font, u32 font_id, u32 glyph,
                                  f32 pixels_per_em, u32 subpixel, Arena* scratch) {
    if (font_id >= GLYPH_ATLAS_MAX_FONTS || subpixel >= GLYPH_SUBPIXEL_STEPS || glyph > 0xFFFF) return 0;
    if (!(pixels_per_em > 0.0f && pixels_per_em <= 4096.0f)) return 0;
    u32 size = (u32)(pixels_per_em * 16.0f + 0.5f);
    if (size == 0) size = 1;
    u64 key = GLYPH_KEY_PRESENT | ((u64)font_id << 42) | ((u64)subpixel << 40) | ((u64)size << 16) | glyph;

    u32 bucket = atlas_table_find(atlas, key);
    if (bucket != INVALID_INDEX) {
        u32 slot = atlas->table_slots[bucket];
        u32 shelf = atlas->slot_shelf[slot];
        if (shelf != INVALID_INDEX) atlas->shelves[shelf].last_used = atlas->frame;
        return &atlas->entries[slot];
    }

    ArenaMark mark = arena_mark(scratch);
    GlyphBitmap bitmap;
    ++atlas->stats.rasterized;
    // A glyph that cannot be rasterized is cached as blank so it is not
    // retried every frame.
    if (!font_rasterize_glyph(font, glyph, (f32)size / 16.0f, (f32)subpixel / (f32)GLYPH_SUBPIXEL_STEPS,
                              scratch, &bitmap)) {
        ++atlas->stats.failures;
        memset(&bitmap, 0, sizeof(bitmap));
    }
    u32 slot = atlas_alloc_slot(atlas);
    if (slot == INVALID_INDEX) {
        ++atlas->stats.failures;
        arena_restore(mark);
        return 0;
    }
    GlyphEntry* entry = &atlas->entries[slot];
    memset(entry, 0, sizeof(*entry));
    u32 shelf_index = INVALID_INDEX;
    if (bitmap.width > 0) {
        u32 x = 0;
        shelf_index = atlas_place(atlas, bitmap.width, bitmap.height, &x);
        if (shelf_index == INVALID_INDEX) {
            atlas->slot_next[slot] = atlas->free_slot;
            atlas->free_slot = slot;
            ++atlas->stats.failures;
            arena_restore(mark);
            return 0;
        }
        GlyphShelf* shelf = &atlas->shelves[shelf_index];
        for (u32 row = 0; row < bitmap.height; ++row) {
            memcpy(atlas->pixels + (u64)(shelf->y + row) * atlas->width + x,
                   bitmap.pixels + (u64)row * bitmap.width, bitmap.width);
        }
        atlas_mark_dirty(atlas, x, shelf->y, x + bitmap.width, shelf->y + bitmap.height);
        entry->left = (s16)bitmap.left;
        entry->top = (s16)bitmap.top;
        entry->width = (u16)bitmap.width;
        entry->height = (u16)bitmap.height;
        entry->x = (u16)x;
        entry->y = (u16)shelf->y;
        atlas->slot_next[slot] = shelf->first_slot;
        shelf->first_slot = slot;
    } else {
        atlas->slot_next[slot] = INVALID_INDEX;
    }
    atlas->slot_keys[slot] = key;
    atlas->slot_shelf[slot] = shelf_index;
    atlas_table_insert(atlas, key, slot);
    ++atlas->stats.glyphs;
    arena_restore(mark);
    return entry;
}
