// win32_window.h - top-level windows drawn entirely by the IDE's UI (Windows).
//
// A Win32Window turns window messages into UiInput for its UiViewport, owns
// its Direct3D swap chain surface and draws itself without a native caption:
// the client area covers the whole window except the invisible resize borders,
// and non-client hit tests are answered from the UI's last frame (the title
// bar background moves the window; the caption buttons report HTMINBUTTON,
// HTMAXBUTTON and HTCLOSE so Windows offers snap layouts). Frames are built
// by a callback, only when something changed.
#pragma once

#include <windows.h>

#include "render/render_d3d11.h"
#include "ui/ui.h"

struct Win32Window;
// Builds and presents one frame of the window.
typedef void (*Win32FrameFn)(Win32Window* window, void* user);
// Sees every message first; returns 1 (with *result set) to handle it.
typedef b32 (*Win32MessageFn)(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result,
                              void* user);

struct Win32Window {
    HWND           hwnd;
    UiViewport     viewport;
    Renderer*      renderer;
    RenderSurface* surface;
    Win32FrameFn   frame;
    Win32MessageFn hook;
    void*          user;
    u32            width;
    u32            height;
    u32            dpi;
    b32            dirty;            // needs a new frame
    b32            occluded;
    b32            frame_ready;      // the frame latency waitable was consumed
    b32            in_size_move;
    b32            render_failed;
    b32            close_requested;  // WM_CLOSE arrived; the app decides
    b32            alt_pending;      // Alt is down and nothing else was pressed
    b32            ctrl_up_frame;    // draw a frame when Ctrl is released (it ends a Ctrl+Tab cycle)
    b32            tracking_mouse;
    b32            tracking_hover;   // WM_MOUSEHOVER is armed (tooltips)
    b32            nc_button_down;   // a caption button holds the mouse
    b32            moving;           // the modal move loop is moving the window
    u32            frames;
};

// Carves the window's UI viewport (hit lists) from `arena`: done once, so
// windows can be created and destroyed again without allocating.
b32  win32_window_reserve(Win32Window* window, Arena* arena, u32 hit_capacity);
// Registers the window class (once) and creates a hidden window with a swap
// chain surface, for a reserved Win32Window. An `owner` makes it a tool
// window that stays above its owner; `x` may be CW_USEDEFAULT.
b32  win32_window_create(Win32Window* window, HINSTANCE instance, Renderer* renderer, HWND owner,
                         const wchar_t* title, s32 x, s32 y, s32 width, s32 height, Win32FrameFn frame,
                         Win32MessageFn hook, void* user);
void win32_window_destroy(Win32Window* window);
// Gives the window the app mark (ui_render_mark) as its small and big icons
// (taskbar, Alt+Tab) at the sizes Windows uses at `dpi`. `font` is the UI
// font; temporaries come from `arena`. It creates GDI objects: call it at
// start-up only. The icons live as long as the process. An icon that cannot
// be made leaves the window's previous one.
void win32_window_set_mark_icons(Win32Window* window, u32 dpi, const Font* font, u32 fill, u32 text, Arena* arena);
// Builds and presents a frame now (also used while Windows runs a modal
// size/move loop).
void win32_window_render(Win32Window* window);
// The window procedure's message handling; exposed for tests.
LRESULT win32_window_message(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam);
// Thickness of the frame Windows adds around a maximized window.
s32  win32_window_frame_thickness(u32 dpi);
u32  win32_window_dpi(HWND hwnd);
u16  win32_ui_key(WPARAM vk);
u8   win32_ui_modifiers(void);

// The clipboard as UTF-8 for the UI (Ui::clipboard_get/set); `user` is the
// Win32Window that owns the clipboard while copying.
String win32_clipboard_get(void* user, Arena* arena);
void   win32_clipboard_set(void* user, String text);

// Runs the message loop until WM_QUIT, drawing each window when it is dirty
// right after its swap chain is ready for a new frame. Returns the exit code.
int  win32_run(Win32Window* const* windows, u32 count);
