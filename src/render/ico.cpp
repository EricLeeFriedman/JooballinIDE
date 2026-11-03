// ico.cpp - see ico.h.
#include "render/ico.h"

static void ico_put16(u8* p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void ico_put32(u8* p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

// Bytes of one image: the header, the BGRA rows and the 1 bpp mask, whose
// rows are padded to 4 bytes.
static u32 ico_image_bytes(u32 size) {
    u32 mask_stride = (size + 31) / 32 * 4;
    return 40 + size * size * 4 + mask_stride * size;
}

b32 ico_encode(const IcoImage* images, u32 count, Arena* arena, String* out) {
    *out = str_make("", 0);
    if (!images || count == 0 || count > ICO_MAX_IMAGES) return 0;
    u32 total = 6 + 16 * count;
    for (u32 i = 0; i < count; ++i) {
        if (images[i].size == 0 || images[i].size > 256 || !images[i].pixels) return 0;
        total += ico_image_bytes(images[i].size);   // at most 16 * 270 KB: no overflow
    }
    u8* file = (u8*)arena_push_zero(arena, total, 4);
    if (!file) return 0;
    ico_put16(file + 2, 1);   // an icon
    ico_put16(file + 4, count);
    u32 offset = 6 + 16 * count;
    for (u32 i = 0; i < count; ++i) {
        u32 size = images[i].size;
        u32 bytes = ico_image_bytes(size);
        u8* entry = file + 6 + 16 * i;
        entry[0] = (u8)(size & 0xFF);   // 0 means 256
        entry[1] = (u8)(size & 0xFF);
        ico_put16(entry + 4, 1);    // planes
        ico_put16(entry + 6, 32);   // bits per pixel
        ico_put32(entry + 8, bytes);
        ico_put32(entry + 12, offset);
        u8* bmp = file + offset;
        ico_put32(bmp, 40);
        ico_put32(bmp + 4, size);
        ico_put32(bmp + 8, size * 2);   // the color rows and the mask rows
        ico_put16(bmp + 12, 1);
        ico_put16(bmp + 14, 32);
        ico_put32(bmp + 20, size * size * 4);
        // Rows bottom up, BGRA. The mask stays zero: opaque, alpha decides.
        u8* rows = bmp + 40;
        const u32* pixels = images[i].pixels;
        for (u32 y = 0; y < size; ++y) {
            const u32* src = pixels + (u64)(size - 1 - y) * size;
            u8* dst = rows + (u64)y * size * 4;
            for (u32 x = 0; x < size; ++x) {
                u32 p = src[x];
                dst[x * 4 + 0] = (u8)(p >> 16);
                dst[x * 4 + 1] = (u8)(p >> 8);
                dst[x * 4 + 2] = (u8)p;
                dst[x * 4 + 3] = (u8)(p >> 24);
            }
        }
        offset += bytes;
    }
    *out = str_make((const char*)file, total);
    return 1;
}
