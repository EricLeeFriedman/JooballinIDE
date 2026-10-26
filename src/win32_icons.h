// win32_icons.h - shell file icons as images of the UI atlas (Windows only).
//
// Icons come from the system image lists, looked up by file extension only
// (no disk access) like Explorer and Visual Studio's Solution Explorer do. Every
// distinct icon is extracted once, with its alpha, at the small, large and
// extra large shell sizes into fixed slots; when the UI draws it at some
// pixel size the closest source is resampled into the atlas's image page.
// Images are re-added when the atlas page is cleared (for example after a
// DPI change filled it with icons of the old size).
//
// Threads: win32_icons_init runs on the UI thread before anything else;
// win32_icons_add_solution runs on the solution loader thread. While it runs
// the UI thread only uses icons that already existed (`busy` is set), and
// new slots become visible when it publishes the slot count.
#pragma once

#include "draw.h"
#include "solution.h"

enum Win32StockIcon {
    WIN32_ICON_FILE = 0,    // a file whose type has no icon of its own
    WIN32_ICON_SOLUTION,
    WIN32_ICON_FOLDER,
    WIN32_ICON_FOLDER_OPEN,
    WIN32_ICON_PROJECT,
    WIN32_ICON_WARNING,
    WIN32_ICON_REFERENCE,
    WIN32_ICON_INFO,
    WIN32_ICON_STOCK_COUNT,
};

#define WIN32_ICON_SLOTS 128
#define WIN32_ICON_EXTENSIONS 1024    // power of two
#define WIN32_ICON_SOURCES 3
#define WIN32_ICON_SOURCE_MAX 48

struct Win32Icons {
    // Slots (parallel arrays): one per distinct system image list index.
    s32*  system_index;
    u32*  pixels;          // WIN32_ICON_SOURCES images of WIN32_ICON_SOURCE_MAX^2 pixels per slot
    u8*   source_size;     // WIN32_ICON_SOURCES sizes per slot (0: missing)
    DrawImage* image;      // in the atlas
    u32*  image_size;      // pixel size `image` was made for
    u32*  image_generation;
    volatile u32 slot_count;
    u32   stock[WIN32_ICON_STOCK_COUNT];
    // Extension (hash) -> slot, open addressing.
    u64*  extension_keys;
    u16*  extension_slots;
    volatile u32 busy;     // the loader is adding icons
    u32   generation;      // bumped when the atlas page is cleared
    b32   ready;
};

u64  win32_icons_memory_required(void);
// Carves the slots from `arena` and extracts the stock icons.
b32  win32_icons_init(Win32Icons* icons, Arena* arena);
// Adds the icons of every file type in the solution (loader thread).
void win32_icons_add_solution(Win32Icons* icons, const Solution* sol);
// The slot of a file's icon. With `extract`, a missing type is extracted now
// (UI thread, when no load runs); otherwise it gets the generic file icon.
u32  win32_icons_file(Win32Icons* icons, String path, b32 extract);
// The image of `slot` at `size` pixels, added to the atlas when needed.
// Returns an empty image when the slot has no icon.
DrawImage win32_icons_image(Win32Icons* icons, u32 slot, GlyphAtlas* atlas, u32 size);
