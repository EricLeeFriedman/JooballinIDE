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
// Threads: win32_icons_init runs on the UI thread before anything else and
// starts the icon thread; win32_icons_add_solution runs on the solution
// loader thread and only queues the file types it has not seen. The icon
// thread asks the shell about them and extracts their icons (hundreds of
// milliseconds for a large solution), so the solution shows without waiting
// for it. From the queueing until the icon thread is done (`busy` is set) the
// UI thread draws the generic file icon for every file; the notify hook then
// asks for a frame with the right ones. Without the icon thread the loader
// extracts the icons itself.
#pragma once

#include "draw.h"
#include "platform.h"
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
#define WIN32_ICON_NAME_MAX 64        // "x" + extension, in wide characters with the terminator

// Runs on the icon thread when the icons it was asked for are in place.
typedef void (*Win32IconsNotifyFn)(void* user);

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
    // File types queued for the icon thread: their shell names and buckets.
    // Each takes an empty bucket, so there are never more than the table holds.
    wchar_t* pending_names;    // WIN32_ICON_EXTENSIONS names of WIN32_ICON_NAME_MAX
    u32*  pending_buckets;
    u32   pending_count;
    volatile u32 busy;     // icons are being added (queued by the loader until the icon thread is done)
    u32   generation;      // bumped when the atlas page is cleared
    b32   ready;
    b32   threaded;        // the icon thread runs
    PlatformThread    thread;
    PlatformSemaphore wake;
    Win32IconsNotifyFn notify;
    void* user;
};

u64  win32_icons_memory_required(void);
// Carves the slots from `arena`, extracts the stock icons and starts the icon
// thread, which calls `notify` (may be null) after each batch.
b32  win32_icons_init(Win32Icons* icons, Arena* arena, Win32IconsNotifyFn notify, void* user);
// Queues the icons of every file type in the solution for the icon thread
// (loader thread). Waits for the icon thread to finish the previous batch.
void win32_icons_add_solution(Win32Icons* icons, const Solution* sol);
// The slot of a file's icon. With `extract`, a missing type is extracted now
// (UI thread, when no load runs); otherwise it gets the generic file icon.
u32  win32_icons_file(Win32Icons* icons, String path, b32 extract);
// The image of `slot` at `size` pixels, added to the atlas when needed.
// Returns an empty image when the slot has no icon.
DrawImage win32_icons_image(Win32Icons* icons, u32 slot, GlyphAtlas* atlas, u32 size);
