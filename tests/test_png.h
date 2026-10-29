// test_png.h - minimal PNG files for golden image tests.
//
// Writes 8-bit RGB PNGs with uncompressed (stored) deflate blocks, which any
// image viewer and GitHub can display, and reads back exactly that subset.
// Golden images are always produced by this writer, so the reader rejects
// anything else (compressed data, other color types, filters).
#pragma once

#include <stdio.h>
#include <stdlib.h>

#include "base/arena.h"
#include "render/draw.h"

static inline u32 png_crc_update(u32 crc, const u8* data, u64 length) {
    static u32 table[256];
    static b32 ready = 0;
    if (!ready) {
        for (u32 n = 0; n < 256; ++n) {
            u32 c = n;
            for (u32 k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        ready = 1;
    }
    for (u64 i = 0; i < length; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

static inline void png_put32(u8* p, u32 v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static inline u32 png_get32(const u8* p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

// Appends a chunk (length, type, data, CRC) to out.
static inline u8* png_chunk(u8* out, const char* type, const u8* data, u32 length) {
    png_put32(out, length);
    memcpy(out + 4, type, 4);
    if (length) memcpy(out + 8, data, length);
    u32 crc = png_crc_update(0xFFFFFFFFu, out + 4, (u64)length + 4) ^ 0xFFFFFFFFu;
    png_put32(out + 8 + length, crc);
    return out + 12 + length;
}

// Writes RGBA8 pixels (DRAW_RGBA order) as an RGB PNG, dropping alpha.
static inline b32 png_write_rgb(const char* path, const u32* pixels, u32 width, u32 height, Arena* scratch) {
    ArenaMark mark = arena_mark(scratch);
    u64 raw_size = (u64)height * (1 + 3 * (u64)width);
    u64 blocks = (raw_size + 65534) / 65535;
    u64 zlib_size = 2 + blocks * 5 + raw_size + 4;
    u8* raw = (u8*)arena_push(scratch, raw_size, 1);
    u8* zlib = (u8*)arena_push(scratch, zlib_size, 1);
    u8* file = (u8*)arena_push(scratch, zlib_size + 128, 1);
    b32 ok = raw && zlib && file && zlib_size < 0x7FFFFFFF;
    if (ok) {
        u8* r = raw;
        for (u32 y = 0; y < height; ++y) {
            *r++ = 0; // filter: none
            for (u32 x = 0; x < width; ++x) {
                u32 c = pixels[(u64)y * width + x];
                *r++ = (u8)c;
                *r++ = (u8)(c >> 8);
                *r++ = (u8)(c >> 16);
            }
        }
        u8* z = zlib;
        *z++ = 0x78;
        *z++ = 0x01;
        for (u64 offset = 0; offset < raw_size; offset += 65535) {
            u32 length = (u32)MIN((u64)65535, raw_size - offset);
            *z++ = offset + length >= raw_size ? 1 : 0;
            *z++ = (u8)length;
            *z++ = (u8)(length >> 8);
            *z++ = (u8)~length;
            *z++ = (u8)(~length >> 8);
            memcpy(z, raw + offset, length);
            z += length;
        }
        u32 a = 1, b = 0;
        for (u64 i = 0; i < raw_size; ++i) {
            a = (a + raw[i]) % 65521;
            b = (b + a) % 65521;
        }
        png_put32(z, (b << 16) | a);

        static const u8 signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        u8 header[13];
        png_put32(header, width);
        png_put32(header + 4, height);
        header[8] = 8;   // bit depth
        header[9] = 2;   // RGB
        header[10] = 0;
        header[11] = 0;
        header[12] = 0;
        u8* f = file;
        memcpy(f, signature, 8);
        f += 8;
        f = png_chunk(f, "IHDR", header, 13);
        f = png_chunk(f, "IDAT", zlib, (u32)zlib_size);
        f = png_chunk(f, "IEND", 0, 0);
        FILE* out = fopen(path, "wb");
        ok = out != 0;
        if (out) {
            ok = fwrite(file, 1, (size_t)(f - file), out) == (size_t)(f - file);
            ok = fclose(out) == 0 && ok;
        }
    }
    arena_restore(mark);
    return ok;
}

// Reads a PNG written by png_write_rgb into RGBA8 pixels (alpha 255) pushed
// on `arena`.
static inline b32 png_read_rgb(const char* path, Arena* arena, u32** out_pixels, u32* out_width, u32* out_height) {
    *out_pixels = 0;
    FILE* in = fopen(path, "rb");
    if (!in) return 0;
    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    u8* file = size > 0 ? (u8*)arena_push(arena, (u64)size, 1) : 0;
    b32 ok = file && fread(file, 1, (size_t)size, in) == (size_t)size;
    fclose(in);
    if (!ok || size < 8 + 25) return 0;
    u32 width = 0, height = 0;
    u8* zlib = (u8*)arena_push(arena, (u64)size, 1);
    u64 zlib_size = 0;
    if (!zlib) return 0;
    for (u64 p = 8; p + 12 <= (u64)size;) {
        u32 length = png_get32(file + p);
        if (p + 12 + length > (u64)size) return 0;
        const u8* type = file + p + 4;
        const u8* data = file + p + 8;
        if (memcmp(type, "IHDR", 4) == 0) {
            if (length != 13 || data[8] != 8 || data[9] != 2 || data[12] != 0) return 0;
            width = png_get32(data);
            height = png_get32(data + 4);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            memcpy(zlib + zlib_size, data, length);
            zlib_size += length;
        }
        p += 12 + (u64)length;
    }
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || zlib_size < 6) return 0;
    u64 raw_size = (u64)height * (1 + 3 * (u64)width);
    u8* raw = (u8*)arena_push(arena, raw_size, 1);
    u32* pixels = (u32*)arena_push(arena, (u64)width * height * 4, 4);
    if (!raw || !pixels) return 0;
    u64 z = 2;
    u64 got = 0;
    for (;;) {
        if (z + 5 > zlib_size) return 0;
        u8 block = zlib[z];
        if ((block & 6) != 0) return 0; // only stored blocks
        u32 length = (u32)zlib[z + 1] | ((u32)zlib[z + 2] << 8);
        z += 5;
        if (z + length > zlib_size || got + length > raw_size) return 0;
        memcpy(raw + got, zlib + z, length);
        got += length;
        z += length;
        if (block & 1) break;
    }
    if (got != raw_size) return 0;
    for (u32 y = 0; y < height; ++y) {
        const u8* row = raw + (u64)y * (1 + 3 * (u64)width);
        if (row[0] != 0) return 0;
        for (u32 x = 0; x < width; ++x) {
            pixels[(u64)y * width + x] = DRAW_RGBA(row[1 + 3 * x], row[2 + 3 * x], row[3 + 3 * x], 255);
        }
    }
    *out_pixels = pixels;
    *out_width = width;
    *out_height = height;
    return 1;
}

struct ImageDiff {
    u32 max_difference;   // largest per-channel difference (RGB)
    u32 differing_pixels; // pixels with any channel differing by more than the tolerance
};

static inline ImageDiff image_compare_rgb(const u32* actual, const u32* expected, u32 count, u32 tolerance) {
    ImageDiff diff;
    diff.max_difference = 0;
    diff.differing_pixels = 0;
    for (u32 i = 0; i < count; ++i) {
        u32 worst = 0;
        for (u32 shift = 0; shift < 24; shift += 8) {
            s32 a = (s32)((actual[i] >> shift) & 0xFF);
            s32 e = (s32)((expected[i] >> shift) & 0xFF);
            u32 d = (u32)(a > e ? a - e : e - a);
            if (d > worst) worst = d;
        }
        if (worst > diff.max_difference) diff.max_difference = worst;
        if (worst > tolerance) ++diff.differing_pixels;
    }
    return diff;
}

// Compares `pixels` with tests/golden/<name>.png. When the environment variable
// JOOBALLIN_UPDATE_GOLDENS is set and `may_update` is true, the golden is
// (re)written instead. On mismatch the actual image is written to
// <name>.actual.png in the working directory.
static inline b32 golden_check(const char* golden_dir, const char* name, const u32* pixels, u32 width, u32 height,
                        u32 tolerance, b32 may_update, Arena* scratch) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.png", golden_dir, name);
    const char* update = getenv("JOOBALLIN_UPDATE_GOLDENS");
    if (may_update && update && update[0] && update[0] != '0') {
        b32 written = png_write_rgb(path, pixels, width, height, scratch);
        printf("golden %s: %s\n", name, written ? "updated" : "could not be written");
        return written;
    }
    ArenaMark mark = arena_mark(scratch);
    u32* expected = 0;
    u32 expected_width = 0, expected_height = 0;
    b32 ok = png_read_rgb(path, scratch, &expected, &expected_width, &expected_height);
    if (!ok) {
        printf("golden %s: cannot read %s\n", name, path);
    } else if (expected_width != width || expected_height != height) {
        printf("golden %s: size %ux%u, expected %ux%u\n", name, width, height, expected_width, expected_height);
        ok = 0;
    } else {
        ImageDiff diff = image_compare_rgb(pixels, expected, width * height, tolerance);
        ok = diff.differing_pixels == 0;
        printf("golden %s: max channel difference %u, %u pixels over tolerance %u\n", name,
               diff.max_difference, diff.differing_pixels, tolerance);
    }
    if (!ok) {
        char actual_path[1024];
        snprintf(actual_path, sizeof(actual_path), "%s.actual.png", name);
        if (png_write_rgb(actual_path, pixels, width, height, scratch)) {
            printf("golden %s: actual image written to %s\n", name, actual_path);
        }
    }
    arena_restore(mark);
    return ok;
}
