// win32_icons.cpp - extracting shell icons with alpha and resampling them.
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <commctrl.h>

#include "win32_icons.h"

#define WIN32_ICON_SOURCE_PIXELS (WIN32_ICON_SOURCE_MAX * WIN32_ICON_SOURCE_MAX)
#define WIN32_ICON_IMAGE_MAX 64

// IID_IImageList, spelled out so no extra import library is needed.
static const GUID k_iid_image_list = { 0x46eb5926, 0x582e, 0x4017, { 0x9f, 0xdf, 0xe8, 0x99, 0x8d, 0xaa, 0x09, 0x50 } };
static const int k_icon_lists[WIN32_ICON_SOURCES] = { SHIL_SMALL, SHIL_LARGE, SHIL_EXTRALARGE };

u64 win32_icons_memory_required(void) {
    u64 slots = WIN32_ICON_SLOTS;
    return slots * (sizeof(s32) + WIN32_ICON_SOURCES * (WIN32_ICON_SOURCE_PIXELS * sizeof(u32) + 1) +
                    sizeof(DrawImage) + 2 * sizeof(u32)) +
           (u64)WIN32_ICON_EXTENSIONS * (sizeof(u64) + sizeof(u16) + WIN32_ICON_NAME_MAX * sizeof(wchar_t) +
                                         sizeof(u32)) +
           10 * 64;
}

// Everything one extraction batch needs: the shell's image lists and two
// drawing surfaces.
struct IconExtractor {
    IUnknown* lists[WIN32_ICON_SOURCES];
    HDC       dc;
    HBITMAP   black;
    HBITMAP   white;
    u32*      black_bits;
    u32*      white_bits;
};

static b32 extractor_begin(IconExtractor* x) {
    memset(x, 0, sizeof(*x));
    for (u32 i = 0; i < WIN32_ICON_SOURCES; ++i) {
        if (FAILED(SHGetImageList(k_icon_lists[i], k_iid_image_list, (void**)&x->lists[i]))) x->lists[i] = 0;
    }
    x->dc = CreateCompatibleDC(0);
    BITMAPINFO info;
    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = WIN32_ICON_SOURCE_MAX;
    info.bmiHeader.biHeight = -WIN32_ICON_SOURCE_MAX;   // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* black = 0;
    void* white = 0;
    if (x->dc) {
        x->black = CreateDIBSection(x->dc, &info, DIB_RGB_COLORS, &black, 0, 0);
        x->white = CreateDIBSection(x->dc, &info, DIB_RGB_COLORS, &white, 0, 0);
    }
    x->black_bits = (u32*)black;
    x->white_bits = (u32*)white;
    return x->dc && x->black && x->white && black && white;
}

static void extractor_end(IconExtractor* x) {
    for (u32 i = 0; i < WIN32_ICON_SOURCES; ++i) {
        if (x->lists[i]) x->lists[i]->Release();
    }
    if (x->black) DeleteObject(x->black);
    if (x->white) DeleteObject(x->white);
    if (x->dc) DeleteDC(x->dc);
    memset(x, 0, sizeof(*x));
}

// Draws one icon over black and over white; the difference gives its alpha
// whatever format the icon is stored in (masks or 32-bit alpha).
static u32 extractor_draw(IconExtractor* x, u32 list, s32 index, u32* out) {
    if (!x->lists[list] || index < 0) return 0;
    HIMAGELIST image_list = (HIMAGELIST)x->lists[list];
    int cx = 0, cy = 0;
    if (!ImageList_GetIconSize(image_list, &cx, &cy) || cx <= 0) return 0;
    u32 size = (u32)MIN(cx, WIN32_ICON_SOURCE_MAX);
    HICON icon = ImageList_GetIcon(image_list, index, ILD_NORMAL);
    if (!icon) return 0;
    for (u32 i = 0; i < WIN32_ICON_SOURCE_PIXELS; ++i) {
        x->black_bits[i] = 0xFF000000u;
        x->white_bits[i] = 0xFFFFFFFFu;
    }
    HGDIOBJ old = SelectObject(x->dc, x->black);
    DrawIconEx(x->dc, 0, 0, icon, (int)size, (int)size, 0, 0, DI_NORMAL);
    SelectObject(x->dc, x->white);
    DrawIconEx(x->dc, 0, 0, icon, (int)size, (int)size, 0, 0, DI_NORMAL);
    SelectObject(x->dc, old);
    GdiFlush();
    DestroyIcon(icon);
    for (u32 y = 0; y < size; ++y) {
        for (u32 px = 0; px < size; ++px) {
            u32 b = x->black_bits[y * WIN32_ICON_SOURCE_MAX + px];   // BGRA
            u32 w = x->white_bits[y * WIN32_ICON_SOURCE_MAX + px];
            s32 diff = 0;
            for (u32 shift = 0; shift < 24; shift += 8) diff += (s32)((w >> shift) & 0xFF) - (s32)((b >> shift) & 0xFF);
            s32 alpha = 255 - diff / 3;
            if (alpha < 0) alpha = 0;
            if (alpha > 255) alpha = 255;
            u32 rgb[3] = { 0, 0, 0 };
            if (alpha > 0) {
                // Over black the color is premultiplied by alpha.
                for (u32 c = 0; c < 3; ++c) {
                    u32 v = ((b >> (16 - 8 * c)) & 0xFF) * 255 / (u32)alpha;
                    rgb[c] = MIN(v, 255u);
                }
            }
            out[y * size + px] = DRAW_RGBA(rgb[0], rgb[1], rgb[2], (u32)alpha);
        }
    }
    return size;
}

// Extracts the icon at `index` of the system image lists into a new slot.
static u32 icons_new_slot(Win32Icons* icons, IconExtractor* x, s32 index) {
    u32 count = icons->slot_count;
    for (u32 i = 0; i < count; ++i) {
        if (icons->system_index[i] == index) return i;
    }
    if (count >= WIN32_ICON_SLOTS) return INVALID_INDEX;
    b32 any = 0;
    for (u32 k = 0; k < WIN32_ICON_SOURCES; ++k) {
        u32* pixels = icons->pixels + ((u64)count * WIN32_ICON_SOURCES + k) * WIN32_ICON_SOURCE_PIXELS;
        u32 size = extractor_draw(x, k, index, pixels);
        icons->source_size[count * WIN32_ICON_SOURCES + k] = (u8)size;
        if (size) any = 1;
    }
    if (!any) return INVALID_INDEX;
    icons->system_index[count] = index;
    memset(&icons->image[count], 0, sizeof(DrawImage));
    icons->image_size[count] = 0;
    icons->image_generation[count] = 0;
    // Publish the slot only once it is complete.
    atomic_store_u32(&icons->slot_count, count + 1);
    return count;
}

static u32 icons_stock(Win32Icons* icons, IconExtractor* x, SHSTOCKICONID id) {
    SHSTOCKICONINFO info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    if (FAILED(SHGetStockIconInfo(id, SHGSI_SYSICONINDEX | SHGSI_SMALLICON, &info))) return INVALID_INDEX;
    return icons_new_slot(icons, x, info.iSysImageIndex);
}

static void icons_thread(void* data);

b32 win32_icons_init(Win32Icons* icons, Arena* arena, Win32IconsNotifyFn notify, void* user) {
    memset(icons, 0, sizeof(*icons));
    icons->system_index = ARENA_PUSH_ARRAY(arena, s32, WIN32_ICON_SLOTS);
    icons->pixels = ARENA_PUSH_ARRAY_NOZERO(arena, u32, (u64)WIN32_ICON_SLOTS * WIN32_ICON_SOURCES * WIN32_ICON_SOURCE_PIXELS);
    icons->source_size = ARENA_PUSH_ARRAY(arena, u8, WIN32_ICON_SLOTS * WIN32_ICON_SOURCES);
    icons->image = ARENA_PUSH_ARRAY(arena, DrawImage, WIN32_ICON_SLOTS);
    icons->image_size = ARENA_PUSH_ARRAY(arena, u32, WIN32_ICON_SLOTS);
    icons->image_generation = ARENA_PUSH_ARRAY(arena, u32, WIN32_ICON_SLOTS);
    icons->extension_keys = ARENA_PUSH_ARRAY(arena, u64, WIN32_ICON_EXTENSIONS);
    icons->extension_slots = ARENA_PUSH_ARRAY(arena, u16, WIN32_ICON_EXTENSIONS);
    icons->pending_names = ARENA_PUSH_ARRAY_NOZERO(arena, wchar_t, (u64)WIN32_ICON_EXTENSIONS * WIN32_ICON_NAME_MAX);
    icons->pending_buckets = ARENA_PUSH_ARRAY_NOZERO(arena, u32, WIN32_ICON_EXTENSIONS);
    if (!icons->system_index || !icons->pixels || !icons->source_size || !icons->image || !icons->image_size ||
        !icons->image_generation || !icons->extension_keys || !icons->extension_slots || !icons->pending_names ||
        !icons->pending_buckets) {
        memset(icons, 0, sizeof(*icons));
        return 0;
    }
    icons->generation = 1;
    for (u32 i = 0; i < WIN32_ICON_STOCK_COUNT; ++i) icons->stock[i] = INVALID_INDEX;
    IconExtractor x;
    if (extractor_begin(&x)) {
        SHFILEINFOW info;
        ZeroMemory(&info, sizeof(info));
        if (SHGetFileInfoW(L"x.txt", FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                           SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) {
            icons->stock[WIN32_ICON_FILE] = icons_new_slot(icons, &x, info.iIcon);
        }
        icons->stock[WIN32_ICON_SOLUTION] = icons_stock(icons, &x, SIID_STACK);
        icons->stock[WIN32_ICON_FOLDER] = icons_stock(icons, &x, SIID_FOLDER);
        icons->stock[WIN32_ICON_FOLDER_OPEN] = icons_stock(icons, &x, SIID_FOLDEROPEN);
        icons->stock[WIN32_ICON_PROJECT] = icons_stock(icons, &x, SIID_APPLICATION);
        icons->stock[WIN32_ICON_WARNING] = icons_stock(icons, &x, SIID_WARNING);
        icons->stock[WIN32_ICON_REFERENCE] = icons_stock(icons, &x, SIID_LINK);
        icons->stock[WIN32_ICON_INFO] = icons_stock(icons, &x, SIID_INFO);
    }
    extractor_end(&x);
    icons->notify = notify;
    icons->user = user;
    if (platform_semaphore_init(&icons->wake)) {
        icons->threaded = platform_thread_start(&icons->thread, icons_thread, icons);
        if (!icons->threaded) platform_semaphore_destroy(&icons->wake);
    }
    icons->ready = 1;
    return 1;
}

// ---------------------------------------------------------------------------
// Extensions.

static u64 icons_extension_key(String path) {
    String ext = path_extension(path);
    return str_hash_nocase(ext) | 1;
}

// The table bucket of `key`: its own, or the empty one where it belongs.
static u32 icons_bucket(const Win32Icons* icons, u64 key) {
    u32 mask = WIN32_ICON_EXTENSIONS - 1;
    u32 i = (u32)(key * 0x9E3779B97F4A7C15ull >> 40) & mask;
    for (u32 probe = 0; probe < WIN32_ICON_EXTENSIONS; ++probe) {
        u64 k = icons->extension_keys[i];
        if (k == 0 || k == key) return i;
        i = (i + 1) & mask;
    }
    return INVALID_INDEX;
}

// The name the shell is asked about for the type of `path`: "x" and its
// extension (WIN32_ICON_NAME_MAX wide characters).
static void icons_extension_name(String path, wchar_t* name) {
    name[0] = L'x';
    String ext = path_extension(path);
    int length = ext.len && ext.len < 60 ? MultiByteToWideChar(CP_UTF8, 0, ext.data, (int)ext.len, name + 1, 62) : 0;
    name[1 + MAX(length, 0)] = 0;
}

// Looks `name` up in the shell (no disk access) and points `bucket` at its
// slot, extracting the icon when it is new.
static void icons_resolve(Win32Icons* icons, IconExtractor* x, const wchar_t* name, u32 bucket) {
    u32 slot = icons->stock[WIN32_ICON_FILE];
    SHFILEINFOW info;
    ZeroMemory(&info, sizeof(info));
    if (SHGetFileInfoW(name, FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) {
        u32 found = icons_new_slot(icons, x, info.iIcon);
        if (found != INVALID_INDEX) slot = found;
    }
    icons->extension_slots[bucket] = (u16)(slot == INVALID_INDEX ? 0xFFFF : slot);
}

// Queues the type of `path` when it is new; until it is resolved it maps to
// the generic file icon.
static void icons_queue_extension(Win32Icons* icons, String path) {
    u64 key = icons_extension_key(path);
    u32 bucket = icons_bucket(icons, key);
    if (bucket == INVALID_INDEX || icons->extension_keys[bucket] == key) return;
    u32 n = icons->pending_count;
    icons_extension_name(path, icons->pending_names + (u64)n * WIN32_ICON_NAME_MAX);
    icons->pending_buckets[n] = bucket;
    icons->pending_count = n + 1;
    u32 fallback = icons->stock[WIN32_ICON_FILE];
    icons->extension_keys[bucket] = key;
    icons->extension_slots[bucket] = (u16)(fallback == INVALID_INDEX ? 0xFFFF : fallback);
}

static void icons_resolve_pending(Win32Icons* icons) {
    IconExtractor x;
    if (extractor_begin(&x)) {
        for (u32 i = 0; i < icons->pending_count; ++i) {
            icons_resolve(icons, &x, icons->pending_names + (u64)i * WIN32_ICON_NAME_MAX, icons->pending_buckets[i]);
        }
    }
    extractor_end(&x);
    icons->pending_count = 0;
}

static void icons_thread(void* data) {
    Win32Icons* icons = (Win32Icons*)data;
    (void)CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // It ends with the process.
    for (;;) {
        platform_semaphore_wait(&icons->wake);
        icons_resolve_pending(icons);
        atomic_store_u32(&icons->busy, 0);
        if (icons->notify) icons->notify(icons->user);
    }
}

void win32_icons_add_solution(Win32Icons* icons, const Solution* sol) {
    if (!icons->ready) return;
    // The queue is the icon thread's until it is done with it.
    while (atomic_load_u32(&icons->busy)) platform_sleep_ms(1);
    atomic_store_u32(&icons->busy, 1);
    for (u32 i = 0; i < sol->file_count; ++i) icons_queue_extension(icons, sol->files[i].path);
    for (u32 i = 0; i < sol->item_count; ++i) {
        const ProjectItem* item = &sol->items[i];
        if (!(item->flags & (ITEM_FLAG_FOLDER | ITEM_FLAG_REMOVED))) icons_queue_extension(icons, item->include);
    }
    if (!icons->pending_count) {
        atomic_store_u32(&icons->busy, 0);
    } else if (icons->threaded) {
        platform_semaphore_signal(&icons->wake, 1);
    } else {
        HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        icons_resolve_pending(icons);
        if (SUCCEEDED(com)) CoUninitialize();
        atomic_store_u32(&icons->busy, 0);
    }
}

u32 win32_icons_file(Win32Icons* icons, String path, b32 extract) {
    u32 fallback = icons->stock[WIN32_ICON_FILE];
    if (!icons->ready || atomic_load_u32(&icons->busy)) return fallback;
    u64 key = icons_extension_key(path);
    u32 bucket = icons_bucket(icons, key);
    if (bucket == INVALID_INDEX) return fallback;
    if (icons->extension_keys[bucket] != key) {
        if (!extract) return fallback;
        IconExtractor x;
        if (extractor_begin(&x)) {
            wchar_t name[WIN32_ICON_NAME_MAX];
            icons_extension_name(path, name);
            icons_resolve(icons, &x, name, bucket);
            icons->extension_keys[bucket] = key;
        }
        extractor_end(&x);
        if (icons->extension_keys[bucket] != key) return fallback;
    }
    u16 slot = icons->extension_slots[bucket];
    return slot == 0xFFFF ? fallback : slot;
}

// ---------------------------------------------------------------------------
// Resampling into the atlas.

// Area-weighted resampling in premultiplied alpha (shrinking and growing).
static void icons_resample(const u32* source, u32 source_size, u32* dest, u32 size) {
    f32 scale = (f32)source_size / (f32)size;
    for (u32 ty = 0; ty < size; ++ty) {
        f32 y0 = (f32)ty * scale;
        f32 y1 = y0 + scale;
        for (u32 tx = 0; tx < size; ++tx) {
            f32 x0 = (f32)tx * scale;
            f32 x1 = x0 + scale;
            f32 sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            f32 area = 0.0f;
            for (u32 sy = (u32)y0; sy < source_size && (f32)sy < y1; ++sy) {
                f32 wy = MIN((f32)sy + 1.0f, y1) - MAX((f32)sy, y0);
                if (wy <= 0.0f) continue;
                for (u32 sx = (u32)x0; sx < source_size && (f32)sx < x1; ++sx) {
                    f32 wx = MIN((f32)sx + 1.0f, x1) - MAX((f32)sx, x0);
                    if (wx <= 0.0f) continue;
                    u32 p = source[sy * source_size + sx];
                    f32 a = (f32)(p >> 24) / 255.0f;
                    f32 w = wx * wy;
                    sum[0] += (f32)(p & 0xFF) * a * w;
                    sum[1] += (f32)((p >> 8) & 0xFF) * a * w;
                    sum[2] += (f32)((p >> 16) & 0xFF) * a * w;
                    sum[3] += a * w;
                    area += w;
                }
            }
            u32 out = 0;
            if (area > 0.0f && sum[3] > 0.0f) {
                f32 alpha = sum[3] / area;
                u32 c[3];
                for (u32 k = 0; k < 3; ++k) {
                    f32 v = sum[k] / sum[3] + 0.5f;
                    c[k] = v >= 255.0f ? 255u : (u32)v;
                }
                f32 av = alpha * 255.0f + 0.5f;
                out = DRAW_RGBA(c[0], c[1], c[2], av >= 255.0f ? 255u : (u32)av);
            }
            dest[ty * size + tx] = out;
        }
    }
}

DrawImage win32_icons_image(Win32Icons* icons, u32 slot, GlyphAtlas* atlas, u32 size) {
    DrawImage none = { 0, 0, 0, 0 };
    u32 count = atomic_load_u32(&icons->slot_count);
    if (slot >= count || size == 0 || !atlas->images) return none;
    size = MIN(size, (u32)WIN32_ICON_IMAGE_MAX);
    if (icons->image_generation[slot] == icons->generation && icons->image_size[slot] == size &&
        icons->image[slot].width) {
        return icons->image[slot];
    }
    // The smallest source at least as large as the target, else the largest.
    const u8* sizes = icons->source_size + slot * WIN32_ICON_SOURCES;
    u32 best = INVALID_INDEX;
    for (u32 k = 0; k < WIN32_ICON_SOURCES; ++k) {
        if (!sizes[k]) continue;
        if (best == INVALID_INDEX) {
            best = k;
            continue;
        }
        b32 fits = sizes[k] >= size;
        b32 best_fits = sizes[best] >= size;
        if ((fits && (!best_fits || sizes[k] < sizes[best])) || (!fits && !best_fits && sizes[k] > sizes[best])) {
            best = k;
        }
    }
    if (best == INVALID_INDEX) return none;
    const u32* source = icons->pixels + ((u64)slot * WIN32_ICON_SOURCES + best) * WIN32_ICON_SOURCE_PIXELS;
    u32 pixels[WIN32_ICON_IMAGE_MAX * WIN32_ICON_IMAGE_MAX];
    if (sizes[best] == size) memcpy(pixels, source, (size_t)size * size * sizeof(u32));
    else icons_resample(source, sizes[best], pixels, size);
    DrawImage image;
    if (!glyph_atlas_add_image(atlas, pixels, size, size, size, &image)) {
        // The page is full of images of other sizes: start over.
        glyph_atlas_clear_images(atlas);
        ++icons->generation;
        if (!glyph_atlas_add_image(atlas, pixels, size, size, size, &image)) return none;
    }
    icons->image[slot] = image;
    icons->image_size[slot] = size;
    icons->image_generation[slot] = icons->generation;
    return image;
}
