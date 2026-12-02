// win32_window.cpp - top-level windows drawn by the IDE's UI: input, custom frame, DPI.
#include "win32/win32_window.h"

#include <windowsx.h>

#define WIN32_WINDOW_CLASS L"JooballinIDEWindow"

typedef UINT(WINAPI* Win32GetDpiForWindowFn)(HWND);
typedef int(WINAPI* Win32GetSystemMetricsForDpiFn)(int, UINT);

static Win32GetDpiForWindowFn win32_get_dpi_for_window;
static Win32GetSystemMetricsForDpiFn win32_get_system_metrics_for_dpi;
static b32 win32_dpi_resolved;

static void win32_resolve_dpi_functions(void) {
    if (win32_dpi_resolved) return;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        win32_get_dpi_for_window = (Win32GetDpiForWindowFn)(void*)GetProcAddress(user32, "GetDpiForWindow");
        win32_get_system_metrics_for_dpi =
            (Win32GetSystemMetricsForDpiFn)(void*)GetProcAddress(user32, "GetSystemMetricsForDpi");
    }
    win32_dpi_resolved = 1;
}

u32 win32_window_dpi(HWND hwnd) {
    win32_resolve_dpi_functions();
    if (win32_get_dpi_for_window) {
        UINT dpi = win32_get_dpi_for_window(hwnd);
        if (dpi) return dpi;
    }
    HDC dc = GetDC(hwnd);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(hwnd, dc);
    return dpi > 0 ? (u32)dpi : 96;
}

static int win32_metric(int index, u32 dpi) {
    win32_resolve_dpi_functions();
    if (win32_get_system_metrics_for_dpi) return win32_get_system_metrics_for_dpi(index, dpi);
    return GetSystemMetrics(index);
}

s32 win32_window_frame_thickness(u32 dpi) {
    return win32_metric(SM_CYFRAME, dpi) + win32_metric(SM_CXPADDEDBORDER, dpi);
}

u16 win32_ui_key(WPARAM vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return (u16)vk;
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return (u16)('0' + (vk - VK_NUMPAD0));
    if (vk >= VK_F1 && vk <= VK_F12) return (u16)(UI_KEY_F1 + (vk - VK_F1));
    switch (vk) {
    case VK_BACK: return UI_KEY_BACKSPACE;
    case VK_TAB: return UI_KEY_TAB;
    case VK_RETURN: return UI_KEY_ENTER;
    case VK_ESCAPE: return UI_KEY_ESCAPE;
    case VK_SPACE: return UI_KEY_SPACE;
    case VK_LEFT: return UI_KEY_LEFT;
    case VK_RIGHT: return UI_KEY_RIGHT;
    case VK_UP: return UI_KEY_UP;
    case VK_DOWN: return UI_KEY_DOWN;
    case VK_HOME: return UI_KEY_HOME;
    case VK_END: return UI_KEY_END;
    case VK_PRIOR: return UI_KEY_PAGE_UP;
    case VK_NEXT: return UI_KEY_PAGE_DOWN;
    case VK_INSERT: return UI_KEY_INSERT;
    case VK_DELETE: return UI_KEY_DELETE;
    case VK_OEM_PLUS:
    case VK_ADD: return UI_KEY_PLUS;
    case VK_OEM_MINUS:
    case VK_SUBTRACT: return UI_KEY_MINUS;
    case VK_APPS: return UI_KEY_MENU;
    case VK_OEM_3: return UI_KEY_BACKQUOTE;
    case VK_BROWSER_BACK: return UI_KEY_BACK;
    case VK_BROWSER_FORWARD: return UI_KEY_FORWARD;
    default: return UI_KEY_NONE;
    }
}

u8 win32_ui_modifiers(void) {
    u8 mods = 0;
    if (GetKeyState(VK_CONTROL) < 0) mods |= UI_MOD_CTRL;
    if (GetKeyState(VK_SHIFT) < 0) mods |= UI_MOD_SHIFT;
    if (GetKeyState(VK_MENU) < 0) mods |= UI_MOD_ALT;
    return mods;
}

static LRESULT CALLBACK win32_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    Win32Window* window = (Win32Window*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (message == WM_NCCREATE) {
        CREATESTRUCTW* create = (CREATESTRUCTW*)lparam;
        window = (Win32Window*)create->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)window);
        if (window) window->hwnd = hwnd;
    }
    if (!window) return DefWindowProcW(hwnd, message, wparam, lparam);
    return win32_window_message(window, message, wparam, lparam);
}

static void win32_window_set_scale(Win32Window* window, u32 dpi) {
    window->dpi = dpi ? dpi : 96;
    window->viewport.scale = (f32)window->dpi / 96.0f;
    window->dirty = 1;
}

b32 win32_window_reserve(Win32Window* window, Arena* arena, u32 hit_capacity) {
    memset(window, 0, sizeof(*window));
    return ui_viewport_init(&window->viewport, arena, hit_capacity);
}

b32 win32_window_create(Win32Window* window, HINSTANCE instance, Renderer* renderer, HWND owner,
                        const wchar_t* title, s32 x, s32 y, s32 width, s32 height, Win32FrameFn frame,
                        Win32MessageFn hook, void* user) {
    if (!window->viewport.hits[0].capacity) return 0;
    UiViewport viewport = window->viewport;
    memset(window, 0, sizeof(*window));
    window->viewport = viewport;
    ui_viewport_reset(&window->viewport);
    window->renderer = renderer;
    window->frame = frame;
    window->hook = hook;
    window->user = user;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = win32_window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(0, IDI_APPLICATION);
    wc.lpszClassName = WIN32_WINDOW_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 0;

    HWND hwnd = CreateWindowExW(owner ? WS_EX_TOOLWINDOW : 0, WIN32_WINDOW_CLASS, title, WS_OVERLAPPEDWINDOW, x, y,
                                width, height, owner, 0, instance, window);
    if (!hwnd) return 0;
    window->hwnd = hwnd;
    win32_window_set_scale(window, win32_window_dpi(hwnd));
    // Recalculate the frame now that WM_NCCALCSIZE removes the caption.
    SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    RECT client;
    GetClientRect(hwnd, &client);
    window->width = (u32)MAX(client.right - client.left, 0);
    window->height = (u32)MAX(client.bottom - client.top, 0);
    window->surface = renderer_create_window_surface(renderer, hwnd, window->width, window->height);
    if (!window->surface) {
        DestroyWindow(hwnd);
        window->hwnd = 0;
        return 0;
    }
    window->dirty = 1;
    return 1;
}

// An icon of the app mark, or 0.
static HICON win32_mark_icon(u32 size, const Font* font, u32 fill, u32 text, Arena* arena) {
    ArenaMark mark = arena_mark(arena);
    HICON icon = 0;
    u32 mask_stride = (size + 15) / 16 * 2;   // 1 bpp rows are WORD aligned
    u32* pixels = ARENA_PUSH_ARRAY(arena, u32, (u64)size * size);
    u8* mask_bits = ARENA_PUSH_ARRAY(arena, u8, (u64)mask_stride * size);   // all opaque
    if (pixels && mask_bits && ui_render_mark(font, size, fill, text, pixels, arena)) {
        BITMAPINFO info;
        ZeroMemory(&info, sizeof(info));
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = (LONG)size;
        info.bmiHeader.biHeight = -(LONG)size;   // top down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = 0;
        HBITMAP color = CreateDIBSection(0, &info, DIB_RGB_COLORS, &bits, 0, 0);
        HBITMAP mask = CreateBitmap((int)size, (int)size, 1, 1, mask_bits);
        if (color && bits && mask) {
            // DRAW_RGBA to BGRA.
            u32* out = (u32*)bits;
            for (u32 i = 0; i < size * size; ++i) {
                u32 p = pixels[i];
                out[i] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
            }
            GdiFlush();
            ICONINFO icon_info;
            ZeroMemory(&icon_info, sizeof(icon_info));
            icon_info.fIcon = TRUE;
            icon_info.hbmMask = mask;
            icon_info.hbmColor = color;
            icon = CreateIconIndirect(&icon_info);
        }
        if (color) DeleteObject(color);
        if (mask) DeleteObject(mask);
    }
    arena_restore(mark);
    return icon;
}

void win32_window_set_mark_icons(Win32Window* window, u32 dpi, const Font* font, u32 fill, u32 text, Arena* arena) {
    if (!window->hwnd || !font) return;
    const int metrics[2] = { SM_CXSMICON, SM_CXICON };
    const WPARAM kinds[2] = { ICON_SMALL, ICON_BIG };
    for (u32 i = 0; i < 2; ++i) {
        int size = win32_metric(metrics[i], dpi ? dpi : 96);
        if (size <= 0 || size > 256) continue;
        HICON icon = win32_mark_icon((u32)size, font, fill, text, arena);
        if (!icon) continue;
        SendMessageW(window->hwnd, WM_SETICON, kinds[i], (LPARAM)icon);
    }
}

void win32_window_destroy(Win32Window* window) {
    if (window->surface && window->renderer) renderer_destroy_surface(window->renderer, window->surface);
    window->surface = 0;
    if (window->hwnd) {
        SetWindowLongPtrW(window->hwnd, GWLP_USERDATA, 0);
        DestroyWindow(window->hwnd);
    }
    window->hwnd = 0;
}

static void win32_window_set_cursor(Win32Window* window) {
    LPCWSTR shapes[] = { IDC_ARROW, IDC_IBEAM, IDC_HAND, IDC_SIZEWE, IDC_SIZENS, IDC_SIZEALL };
    u32 cursor = window->viewport.cursor;
    SetCursor(LoadCursorW(0, cursor < ARRAY_COUNT(shapes) ? shapes[cursor] : IDC_ARROW));
}

void win32_window_render(Win32Window* window) {
    if (!window->hwnd || !window->surface || window->width == 0 || window->height == 0 || window->render_failed) {
        return;
    }
    // Frames drawn outside win32_run (while resizing, for example) still wait
    // for the swap chain, so presenting never queues up behind the display.
    // The wait is bounded: the window must stay responsive.
    HANDLE waitable = (HANDLE)renderer_surface_waitable(window->surface);
    if (waitable && !window->frame_ready) WaitForSingleObject(waitable, 100);
    window->viewport.width = (f32)window->width;
    window->viewport.height = (f32)window->height;
    window->dirty = 0;
    window->frame_ready = 0;
    ++window->frames;
    if (window->frame) window->frame(window, window->user);
    // Windows asks for the cursor only when the mouse moves, and never while a
    // drag holds the mouse: show the frame's cursor now.
    if (GetCapture() == window->hwnd ||
        (window->viewport.input.mouse_inside && GetForegroundWindow() == window->hwnd)) {
        win32_window_set_cursor(window);
    }
    // The frame changed what is under the mouse or opened something: settle.
    if (window->viewport.needs_frame) window->dirty = 1;
}

static void win32_window_resize(Win32Window* window, u32 width, u32 height) {
    window->width = width;
    window->height = height;
    if (width == 0 || height == 0 || !window->surface) return;
    RenderResult result = renderer_resize_surface(window->renderer, window->surface, width, height);
    if (result == RENDER_DEVICE_LOST) {
        if (!renderer_recover(window->renderer)) window->render_failed = 1;
    } else if (result != RENDER_OK) {
        window->render_failed = 1;
    }
    window->occluded = 0;
    window->dirty = 1;
}

static POINT win32_client_point(HWND hwnd, LPARAM lparam) {
    POINT pt;
    pt.x = GET_X_LPARAM(lparam);
    pt.y = GET_Y_LPARAM(lparam);
    ScreenToClient(hwnd, &pt);
    return pt;
}

static void win32_track_mouse(Win32Window* window, b32 nonclient) {
    TRACKMOUSEEVENT track;
    track.cbSize = sizeof(track);
    track.dwFlags = TME_LEAVE | (nonclient ? TME_NONCLIENT : 0);
    track.hwndTrack = window->hwnd;
    track.dwHoverTime = 0;
    TrackMouseEvent(&track);
    window->tracking_mouse = 1;
}

// Asks for one WM_MOUSEHOVER once the mouse rests in the client area for the
// system's hover time (the tooltip delay). Windows stops hover tracking when
// it sends the message; the next mouse move arms it again.
static void win32_track_hover(Win32Window* window) {
    TRACKMOUSEEVENT track;
    track.cbSize = sizeof(track);
    track.dwFlags = TME_HOVER;
    track.hwndTrack = window->hwnd;
    track.dwHoverTime = HOVER_DEFAULT;
    window->tracking_hover = TrackMouseEvent(&track) != 0;
}

static b32 win32_caption_button(WPARAM hit) {
    return hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE;
}

static void win32_mouse_button(Win32Window* window, u32 button, b32 down, b32 double_click, LPARAM lparam) {
    UiInput* input = &window->viewport.input;
    ui_input_mouse_move(input, (f32)GET_X_LPARAM(lparam), (f32)GET_Y_LPARAM(lparam));
    input->modifiers = win32_ui_modifiers();
    ui_input_button(input, button, down, double_click);
    if (down) SetCapture(window->hwnd);
    else if (!input->buttons_down && GetCapture() == window->hwnd) ReleaseCapture();
    window->dirty = 1;
}

static LRESULT win32_hit_test(Win32Window* window, WPARAM wparam, LPARAM lparam) {
    HWND hwnd = window->hwnd;
    // The side and bottom borders keep their native resizing behavior.
    LRESULT native = DefWindowProcW(hwnd, WM_NCHITTEST, wparam, lparam);
    if (native >= HTLEFT && native <= HTBOTTOMRIGHT && native != HTTOP && native != HTTOPLEFT &&
        native != HTTOPRIGHT) {
        return native;
    }
    if (native == HTNOWHERE) return native;
    POINT pt = win32_client_point(hwnd, lparam);
    f32 border = (f32)win32_metric(SM_CYFRAME, window->dpi);
    if (!IsZoomed(hwnd) && pt.y >= 0 && (f32)pt.y < border) {
        if ((f32)pt.x < 2.0f * border) return HTTOPLEFT;
        if ((f32)pt.x >= (f32)window->width - 2.0f * border) return HTTOPRIGHT;
        return HTTOP;
    }
    u8 flags = 0;
    u8 layer = 0;
    ui_hit_test(&window->viewport, (f32)pt.x, (f32)pt.y, &flags, &layer);
    if (layer > UI_LAYER_BASE) return HTCLIENT;
    if (flags & UI_HIT_MINIMIZE) return HTMINBUTTON;
    if (flags & UI_HIT_MAXIMIZE) return HTMAXBUTTON;
    if (flags & UI_HIT_CLOSE) return HTCLOSE;
    if (flags & UI_HIT_CAPTION) return HTCAPTION;
    return HTCLIENT;
}

static void win32_key(Win32Window* window, WPARAM vk) {
    u8 mods = win32_ui_modifiers();
    u16 key = win32_ui_key(vk);
    if (vk == VK_MENU) {
        // Alt on its own (released without another key) enters the menu bar.
        window->alt_pending = 1;
        return;
    }
    window->alt_pending = 0;
    if (vk == VK_F10 && !(mods & (UI_MOD_CTRL | UI_MOD_ALT))) key = (u16)((mods & UI_MOD_SHIFT) ? UI_KEY_MENU : UI_KEY_ALT);
    if (key == UI_KEY_MENU || key == UI_KEY_ALT || key == UI_KEY_BACK || key == UI_KEY_FORWARD) mods = 0;
    if (key != UI_KEY_NONE) ui_input_key(&window->viewport.input, key, mods);
    window->dirty = 1;
}

LRESULT win32_window_message(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam) {
    HWND hwnd = window->hwnd;
    UiInput* input = &window->viewport.input;
    LRESULT hooked = 0;
    if (window->hook && window->hook(window, message, wparam, lparam, &hooked, window->user)) return hooked;
    switch (message) {
    case WM_NCCALCSIZE:
        if (wparam) {
            // Keep the native left, right and bottom borders (for resizing)
            // but draw the caption ourselves.
            NCCALCSIZE_PARAMS* params = (NCCALCSIZE_PARAMS*)lparam;
            LONG top = params->rgrc[0].top;
            LRESULT result = DefWindowProcW(hwnd, message, wparam, lparam);
            params->rgrc[0].top = top;
            // A maximized window hangs over the monitor edge by its frame.
            if (IsZoomed(hwnd)) params->rgrc[0].top += win32_window_frame_thickness(win32_window_dpi(hwnd));
            return result;
        }
        break;
    case WM_NCHITTEST:
        return win32_hit_test(window, wparam, lparam);
    case WM_NCMOUSEMOVE: {
        POINT pt = win32_client_point(hwnd, lparam);
        ui_input_mouse_move(input, (f32)pt.x, (f32)pt.y);
        if (!window->tracking_mouse) win32_track_mouse(window, 1);
        window->dirty = 1;
        if (win32_caption_button(wparam)) return 0;
        break;
    }
    case WM_NCMOUSELEAVE:
    case WM_MOUSELEAVE: {
        window->tracking_mouse = 0;
        // Leaving the client area cancels hover tracking as well.
        if (message == WM_MOUSELEAVE) window->tracking_hover = 0;
        // Taking capture for a press (a caption button's too) ends tracking,
        // but the mouse is still ours until the button goes up.
        if (GetCapture() == hwnd) return 0;
        POINT screen;
        GetCursorPos(&screen);
        POINT pt = screen;
        ScreenToClient(hwnd, &pt);
        RECT client;
        GetClientRect(hwnd, &client);
        if (!PtInRect(&client, pt) || WindowFromPoint(screen) != hwnd) ui_input_mouse_leave(input);
        window->dirty = 1;
        return 0;
    }
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        if (win32_caption_button(wparam)) {
            POINT pt = win32_client_point(hwnd, lparam);
            ui_input_mouse_move(input, (f32)pt.x, (f32)pt.y);
            ui_input_button(input, UI_BUTTON_LEFT, 1, 0);
            window->nc_button_down = 1;
            SetCapture(hwnd);
            window->dirty = 1;
            return 0;
        }
        break;
    case WM_NCLBUTTONUP:
        if (win32_caption_button(wparam) || window->nc_button_down) {
            POINT pt = win32_client_point(hwnd, lparam);
            ui_input_mouse_move(input, (f32)pt.x, (f32)pt.y);
            ui_input_button(input, UI_BUTTON_LEFT, 0, 0);
            window->nc_button_down = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            window->dirty = 1;
            return 0;
        }
        break;
    case WM_MOUSEMOVE:
        ui_input_mouse_move(input, (f32)GET_X_LPARAM(lparam), (f32)GET_Y_LPARAM(lparam));
        input->modifiers = win32_ui_modifiers();
        if (!window->tracking_mouse) win32_track_mouse(window, 0);
        if (!window->tracking_hover) win32_track_hover(window);
        window->dirty = 1;
        return 0;
    case WM_MOUSEHOVER:
        // The mouse rested for the system's hover time: tooltips may show.
        window->tracking_hover = 0;
        ui_input_mouse_rest(input);
        window->dirty = 1;
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        win32_mouse_button(window, UI_BUTTON_LEFT, 1, message == WM_LBUTTONDBLCLK, lparam);
        return 0;
    case WM_LBUTTONUP:
        window->nc_button_down = 0;
        win32_mouse_button(window, UI_BUTTON_LEFT, 0, 0, lparam);
        return 0;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        win32_mouse_button(window, UI_BUTTON_RIGHT, 1, message == WM_RBUTTONDBLCLK, lparam);
        return 0;
    case WM_RBUTTONUP:
        win32_mouse_button(window, UI_BUTTON_RIGHT, 0, 0, lparam);
        return 0;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        win32_mouse_button(window, UI_BUTTON_MIDDLE, 1, message == WM_MBUTTONDBLCLK, lparam);
        return 0;
    case WM_MBUTTONUP:
        win32_mouse_button(window, UI_BUTTON_MIDDLE, 0, 0, lparam);
        return 0;
    // The mouse's back and forward buttons walk the tab history (as Browser
    // Back and Forward do on keyboards: win32_ui_key). The button's release
    // is answered too, so Windows does not turn it into a second press as
    // WM_APPCOMMAND. Mice whose drivers send only WM_APPCOMMAND come there.
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
        ui_input_key(input, GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? (u16)UI_KEY_BACK : (u16)UI_KEY_FORWARD, 0);
        window->dirty = 1;
        return TRUE;
    case WM_XBUTTONUP:
        return TRUE;
    case WM_APPCOMMAND: {
        short app_command = GET_APPCOMMAND_LPARAM(lparam);
        // Keyboard keys came as WM_KEYDOWN already.
        if (GET_DEVICE_LPARAM(lparam) == FAPPCOMMAND_KEY) break;
        if (app_command != APPCOMMAND_BROWSER_BACKWARD && app_command != APPCOMMAND_BROWSER_FORWARD) break;
        ui_input_key(input, app_command == APPCOMMAND_BROWSER_BACKWARD ? (u16)UI_KEY_BACK : (u16)UI_KEY_FORWARD, 0);
        window->dirty = 1;
        return TRUE;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        POINT pt = win32_client_point(hwnd, lparam);
        ui_input_mouse_move(input, (f32)pt.x, (f32)pt.y);
        input->modifiers = win32_ui_modifiers();
        f32 notches = (f32)GET_WHEEL_DELTA_WPARAM(wparam) / (f32)WHEEL_DELTA;
        if (message == WM_MOUSEWHEEL) ui_input_wheel(input, notches, 0.0f);
        else ui_input_wheel(input, 0.0f, notches);
        window->dirty = 1;
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)lparam != hwnd && input->buttons_down) {
            // Capture was taken away: release every button.
            for (u32 b = 0; b < UI_BUTTON_COUNT; ++b) {
                if (input->buttons_down & (1 << b)) ui_input_button(input, b, 0, 0);
            }
            window->dirty = 1;
        }
        // Leaves were ignored while the window held the mouse. Tracking again
        // makes Windows post one if the button went up outside the window:
        // at once, or when its input thread next sees where the mouse is.
        if ((HWND)lparam != hwnd) win32_track_mouse(window, 0);
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // Alt+F4 and Alt+Space keep their system meaning.
        if (message == WM_SYSKEYDOWN && (wparam == VK_F4 || wparam == VK_SPACE)) {
            window->alt_pending = 0;
            break;
        }
        win32_key(window, wparam);
        return 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (wparam == VK_MENU && window->alt_pending) {
            window->alt_pending = 0;
            ui_input_key(input, UI_KEY_ALT, 0);
            window->dirty = 1;
            return 0;
        }
        // Releasing Ctrl ends a Ctrl+Tab cycle, which the next frame sees.
        if (wparam == VK_CONTROL && window->ctrl_up_frame) {
            window->ctrl_up_frame = 0;
            window->dirty = 1;
        }
        if (message == WM_SYSKEYUP && wparam != VK_F4) return 0;
        break;
    case WM_CHAR: {
        u32 c = (u32)wparam;
        static u32 high_surrogate;
        if (c >= 0xD800 && c <= 0xDBFF) {
            high_surrogate = c;
            return 0;
        }
        if (c >= 0xDC00 && c <= 0xDFFF) {
            if (!high_surrogate) return 0;
            c = 0x10000 + ((high_surrogate - 0xD800) << 10) + (c - 0xDC00);
        }
        high_surrogate = 0;
        if (c >= 32 && c != 127) {
            ui_input_char(input, c);
            window->dirty = 1;
        }
        return 0;
    }
    case WM_SYSCHAR:
        if (wparam == ' ') break; // the system menu
        return 0;                 // no beep for Alt+letter
    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
            win32_window_set_cursor(window);
            return TRUE;
        }
        break;
    case WM_ACTIVATE:
        window->viewport.active = LOWORD(wparam) != WA_INACTIVE;
        input->focused = window->viewport.active;
        if (!window->viewport.active) window->alt_pending = 0;
        window->dirty = 1;
        break;
    case WM_SIZE:
        window->viewport.maximized = wparam == SIZE_MAXIMIZED;
        win32_window_resize(window, LOWORD(lparam), HIWORD(lparam));
        if (wparam == SIZE_MINIMIZED) {
            window->occluded = 1;
        } else {
            // Draw right away so a resized window never shows stale or
            // stretched content.
            win32_window_render(window);
        }
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO* info = (MINMAXINFO*)lparam;
        f32 s = (f32)(window->dpi ? window->dpi : 96) / 96.0f;
        // Tool windows (owned) can be smaller than the main window.
        b32 tool = hwnd && GetWindow(hwnd, GW_OWNER) != 0;
        info->ptMinTrackSize.x = (LONG)((tool ? 200.0f : 480.0f) * s);
        info->ptMinTrackSize.y = (LONG)((tool ? 120.0f : 320.0f) * s);
        return 0;
    }
    case WM_ENTERSIZEMOVE:
        window->in_size_move = 1;
        return 0;
    case WM_MOVING:
        window->moving = 1;
        break;
    case WM_EXITSIZEMOVE:
        window->in_size_move = 0;
        window->moving = 0;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        BeginPaint(hwnd, &paint);
        EndPaint(hwnd, &paint);
        window->occluded = IsIconic(hwnd) != 0;
        window->dirty = 1;
        // The modal size/move loop does not return to win32_run.
        if (window->in_size_move) win32_window_render(window);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DISPLAYCHANGE:
    case WM_ACTIVATEAPP:
        // A minimized window stays hidden whatever else happens.
        window->occluded = IsIconic(hwnd) != 0;
        window->dirty = 1;
        break;
    case WM_DPICHANGED: {
        win32_window_set_scale(window, HIWORD(wparam));
        const RECT* suggested = (const RECT*)lparam;
        if (suggested) {
            SetWindowPos(hwnd, 0, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_CLOSE:
        // The app decides (it may ask about unsaved changes first).
        window->close_requested = 1;
        window->dirty = 1;
        return 0;
    case WM_NCDESTROY:
        window->hwnd = 0;
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

String win32_clipboard_get(void* user, Arena* arena) {
    Win32Window* window = (Win32Window*)user;
    String none = str_make("", 0);
    if (!OpenClipboard(window ? window->hwnd : 0)) return none;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    const wchar_t* wide = data ? (const wchar_t*)GlobalLock(data) : 0;
    String result = none;
    if (wide) {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, 0, 0, 0, 0);
        char* out = bytes > 1 ? (char*)arena_push(arena, (u64)bytes, 1) : 0;
        if (out && WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, bytes, 0, 0)) result = str_make(out, (u32)bytes - 1);
        GlobalUnlock(data);
    }
    CloseClipboard();
    return result;
}

void win32_clipboard_set(void* user, String text) {
    Win32Window* window = (Win32Window*)user;
    int units = text.len ? MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, 0, 0) : 0;
    if (units <= 0) return;
    // The clipboard owns the memory once the data is set.
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, ((SIZE_T)units + 1) * sizeof(wchar_t));
    if (!memory) return;
    wchar_t* wide = (wchar_t*)GlobalLock(memory);
    if (!wide) {
        GlobalFree(memory);
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, wide, units);
    wide[units] = 0;
    GlobalUnlock(memory);
    if (OpenClipboard(window ? window->hwnd : 0)) {
        EmptyClipboard();
        if (SetClipboardData(CF_UNICODETEXT, memory)) memory = 0;
        CloseClipboard();
    }
    if (memory) GlobalFree(memory);
}

int win32_run(Win32Window* const* windows, u32 count) {
    HANDLE handles[MAXIMUM_WAIT_OBJECTS];
    Win32Window* owners[MAXIMUM_WAIT_OBJECTS];
    for (;;) {
        // Wait for messages, and for the swap chains of dirty windows to be
        // ready for a new frame.
        DWORD handle_count = 0;
        DWORD timeout = INFINITE;
        for (u32 i = 0; i < count; ++i) {
            Win32Window* w = windows[i];
            if (!w->hwnd || !w->dirty || w->occluded || w->render_failed || !w->width || !w->height) continue;
            HANDLE waitable = (HANDLE)renderer_surface_waitable(w->surface);
            if (waitable && !w->frame_ready) {
                if (handle_count < MAXIMUM_WAIT_OBJECTS - 1) {
                    handles[handle_count] = waitable;
                    owners[handle_count] = w;
                    ++handle_count;
                }
            } else {
                timeout = 0;
            }
        }
        DWORD wait = MsgWaitForMultipleObjectsEx(handle_count, handles, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait < WAIT_OBJECT_0 + handle_count) owners[wait - WAIT_OBJECT_0]->frame_ready = 1;
        MSG msg;
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return (int)msg.wParam;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        for (u32 i = 0; i < count; ++i) {
            Win32Window* w = windows[i];
            if (!w->hwnd || !w->dirty || w->occluded || w->render_failed) continue;
            if (w->frame_ready || !renderer_surface_waitable(w->surface)) win32_window_render(w);
        }
    }
}
