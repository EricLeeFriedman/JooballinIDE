// ico.h - writes Windows icon (.ico) files from RGBA images.
//
// Contract: ico_encode packs square images of 1 to 256 pixels (DRAW_RGBA
// byte order, top row first) into one .ico file, in the order given: an
// ICONDIR header, one directory entry per image, then each image as a
// 32 bits per pixel BITMAPINFOHEADER bitmap with its alpha channel and an
// all-opaque AND mask, which every Windows version reads. The file is
// pushed onto `arena`; on bad input (no images, more than ICO_MAX_IMAGES, a
// size outside 1..256, a missing pixel array) or a full arena nothing is
// kept and 0 is returned.
#pragma once

#include "base/arena.h"

#define ICO_MAX_IMAGES 16

struct IcoImage {
    u32        size;     // width and height in pixels, 1..256
    const u32* pixels;   // size * size RGBA values, top row first
};

b32 ico_encode(const IcoImage* images, u32 count, Arena* arena, String* out);
