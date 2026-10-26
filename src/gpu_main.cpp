// gpu_main.cpp - the GPU-rendered shell of the IDE (JooballinIDE_gpu.exe).
//
// The first step of moving the IDE onto its own renderer: a window drawn
// entirely by the Direct3D 11 backend (render_d3d11.h) with the custom font
// rasterizer (font.h) and glyph atlas (glyph_atlas.h). It shows a scrollable
// text document (a file passed on the command line, or a built-in sample)
// next to live renderer statistics. The custom widgets, editor and docking
// panels are built on this foundation; JooballinIDE.exe remains the shipping
// application until the GPU shell reaches parity.
//
// Frames are drawn only when something changed. Before drawing, the message
// loop waits on the swap chain's frame latency object together with window
// messages, so input becomes a frame with the least possible delay and an
// idle window uses no CPU or GPU time. Every frame is recorded into a fresh
// draw list carved from one of the two alternating frame arenas.
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>

#include "draw.h"
#include "memory.h"
#include "platform.h"
#include "render_d3d11.h"
#include "ui_memory.h"

#define GPU_QUAD_CAPACITY 131072
#define GPU_BATCH_CAPACITY 4096
#define GPU_ATLAS_SIZE 2048
#define GPU_GLYPH_SLOTS 16384
#define GPU_PATH_CAPACITY 1024
#define GPU_MIN_CODE_POINTS 6.0f
#define GPU_MAX_CODE_POINTS 48.0f

enum GpuFont {
    GPU_FONT_UI = 0,
    GPU_FONT_CODE,
    GPU_FONT_COUNT,
};

struct GpuTheme {
    u32 background;
    u32 panel;
    u32 title;
    u32 status;
    u32 text;
    u32 dim;
    u32 accent;
    u32 gutter;
    u32 selection;
};

struct GpuApp {
    Memory    memory;
    UiMemory  ui;
    HINSTANCE instance;
    HWND      window;
    Renderer* renderer;
    RenderSurface* surface;
    GlyphAtlas atlas;
    Font      fonts[GPU_FONT_COUNT];
    char      font_files[GPU_FONT_COUNT][32];
    GpuTheme  theme;
    b32       force_software;

    u32       width;
    u32       height;
    u32       dpi;
    f32       scale;          // dpi / 96
    f32       code_points;    // code font size in points
    f32       scroll;         // first visible document line
    b32       dirty;          // the window needs a new frame
    b32       occluded;
    b32       frame_ready;    // the frame latency waitable was consumed for the next frame
    b32       in_size_move;
    b32       render_failed;
    b32       shutting_down;

    char      document_name[GPU_PATH_CAPACITY];
    const char* document;
    u32       document_length;
    u32*      line_starts;    // line_count + 1 offsets
    u32       line_count;

    // Statistics of the last frame.
    u32       frames;
    f64       build_ms;
    f64       submit_ms;
    u32       quads;
    u32       batches;
    u64       frame_bytes;
    b32       overflowed;
};

static GpuApp g_gpu;

static const char g_sample_text[] =
    "Jooballin IDE - GPU renderer preview\n"
    "\n"
    "Everything in this window is drawn by the Direct3D 11 renderer with the\n"
    "IDE's own TrueType rasterizer and glyph atlas. Nothing here uses GDI,\n"
    "DirectWrite or common controls.\n"
    "\n"
    "  Mouse wheel, arrows, Page Up/Down, Home/End   scroll\n"
    "  Ctrl + wheel, Ctrl + '+' / '-' / '0'          change the code font size\n"
    "\n"
    "Open a file by passing its path: JooballinIDE_gpu.exe path\\to\\file.cpp\n"
    "\n"
    "static void editor_paint(HWND window) {\n"
    "\tfor (u32 line = first; line < last; ++line) {\n"
    "\t\tdraw_text(&list, &code, x, baseline, text, color); // only visible lines\n"
    "\t}\n"
    "}\n"
    "\n"
    "The quick brown fox jumps over the lazy dog. 0123456789\n"
    "THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG. !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~\n"
    "Non-ASCII: caf\xC3\xA9, na\xC3\xAFve, \xC3\x85ngstr\xC3\xB6m, \xE2\x82\xAC 42, \xCE\xB1\xCE\xB2\xCE\xB3\n";

// ---------------------------------------------------------------------------
// Setup.

static void gpu_set_theme(void) {
    GpuTheme* t = &g_gpu.theme;
    t->background = DRAW_RGB(30, 30, 30);
    t->panel = DRAW_RGB(37, 37, 38);
    t->title = DRAW_RGB(45, 45, 48);
    t->status = DRAW_RGB(0, 122, 204);
    t->text = DRAW_RGB(212, 212, 212);
    t->dim = DRAW_RGB(150, 150, 150);
    t->accent = DRAW_RGB(78, 201, 176);
    t->gutter = DRAW_RGB(110, 118, 129);
    t->selection = DRAW_RGB(38, 79, 120);
}

// Sets the document shown in the text view; `text` must stay valid. The line
// index is built in the model arena.
static b32 gpu_set_document(const char* text, u32 length, const char* name) {
    arena_reset(&g_gpu.memory.model);
    u32 lines = 1;
    for (u32 i = 0; i < length; ++i) {
        if (text[i] == '\n') ++lines;
    }
    u32* starts = ARENA_PUSH_ARRAY_NOZERO(&g_gpu.memory.model, u32, (u64)lines + 1);
    if (!starts) return 0;
    u32 line = 0;
    starts[line++] = 0;
    for (u32 i = 0; i < length; ++i) {
        if (text[i] == '\n') starts[line++] = i + 1;
    }
    starts[lines] = length + 1; // as if the text ended with a line break
    g_gpu.document = text;
    g_gpu.document_length = length;
    g_gpu.line_starts = starts;
    g_gpu.line_count = lines;
    g_gpu.scroll = 0.0f;
    snprintf(g_gpu.document_name, sizeof(g_gpu.document_name), "%s", name);
    g_gpu.dirty = 1;
    return 1;
}

static b32 gpu_load_document(const wchar_t* path) {
    char utf8[GPU_PATH_CAPACITY * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, (int)sizeof(utf8), 0, 0)) return 0;
    arena_reset(&g_gpu.memory.files);
    String contents;
    if (!platform_read_file(&g_gpu.memory.files, &g_gpu.memory.scratch, str_cstr(utf8), &contents)) return 0;
    arena_reset(&g_gpu.memory.scratch);
    return gpu_set_document(contents.data, contents.len, utf8);
}

// Loads the first of `files` found in the Windows font directory.
static b32 gpu_load_font(u32 id, const char* const* files, u32 count) {
    wchar_t windows[MAX_PATH];
    UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return 0;
    char directory[MAX_PATH * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, windows, -1, directory, (int)sizeof(directory), 0, 0)) return 0;
    for (u32 i = 0; i < count; ++i) {
        char path[MAX_PATH * 3 + 64];
        snprintf(path, sizeof(path), "%s\\Fonts\\%s", directory, files[i]);
        ArenaMark mark = arena_mark(&g_gpu.ui.fonts);
        String contents;
        if (platform_read_file(&g_gpu.ui.fonts, &g_gpu.ui.scratch, str_cstr(path), &contents) &&
            font_init(&g_gpu.fonts[id], contents.data, contents.len, 0)) {
            snprintf(g_gpu.font_files[id], sizeof(g_gpu.font_files[id]), "%s", files[i]);
            return 1;
        }
        arena_restore(mark);
    }
    return 0;
}

typedef UINT(WINAPI* GpuGetDpiForWindowFn)(HWND);

static u32 gpu_window_dpi(HWND window) {
    static GpuGetDpiForWindowFn get_dpi_for_window = 0;
    static b32 resolved = 0;
    if (!resolved) {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32) get_dpi_for_window = (GpuGetDpiForWindowFn)(void*)GetProcAddress(user32, "GetDpiForWindow");
        resolved = 1;
    }
    if (get_dpi_for_window) {
        UINT dpi = get_dpi_for_window(window);
        if (dpi) return dpi;
    }
    HDC dc = GetDC(window);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(window, dc);
    return dpi > 0 ? (u32)dpi : 96;
}

static void gpu_set_dpi(u32 dpi) {
    g_gpu.dpi = dpi ? dpi : 96;
    g_gpu.scale = (f32)g_gpu.dpi / 96.0f;
    g_gpu.dirty = 1;
}

// ---------------------------------------------------------------------------
// Frame.

static f32 gpu_round(f32 value) {
    return floorf(value + 0.5f);
}

static f32 gpu_code_line_height(const DrawFont* code) {
    return ceilf(code->line_height);
}

static f32 gpu_max_scroll(f32 view_height, f32 line_height) {
    f32 visible = line_height > 0.0f ? floorf(view_height / line_height) : 1.0f;
    f32 max_scroll = (f32)g_gpu.line_count - MAX(visible, 1.0f);
    return max_scroll > 0.0f ? max_scroll : 0.0f;
}

// Draws one line of panel text and moves `y` to the next line.
static void gpu_panel_line(DrawList* list, const DrawFont* font, f32 x, f32* y, u32 color, const char* text) {
    draw_text(list, font, x, *y, str_cstr(text), color);
    *y += ceilf(font->line_height);
}

static void gpu_panel_heading(DrawList* list, const DrawFont* font, f32 x, f32* y, u32 color, const char* text) {
    *y += ceilf(font->line_height * 0.5f);
    draw_text(list, font, x, *y, str_cstr(text), color);
    *y += ceilf(font->line_height * 1.3f);
}

// Records the whole window into `list`.
static void gpu_build_frame(DrawList* list) {
    const GpuTheme* t = &g_gpu.theme;
    f32 s = g_gpu.scale;
    f32 width = (f32)g_gpu.width;
    f32 height = (f32)g_gpu.height;
    DrawFont ui, code;
    draw_font_init(&ui, &g_gpu.fonts[GPU_FONT_UI], GPU_FONT_UI, 12.0f * s);
    draw_font_init(&code, &g_gpu.fonts[GPU_FONT_CODE], GPU_FONT_CODE, g_gpu.code_points * 96.0f / 72.0f * s);

    f32 title_h = gpu_round(30.0f * s);
    f32 status_h = gpu_round(22.0f * s);
    f32 panel_w = MIN(gpu_round(300.0f * s), gpu_round(width * 0.4f));
    f32 pad = gpu_round(10.0f * s);
    f32 body_top = title_h;
    f32 body_bottom = MAX(height - status_h, body_top);

    // Title bar.
    draw_rect(list, 0.0f, 0.0f, width, title_h, t->title);
    f32 title_baseline = gpu_round((title_h + ui.ascent - ui.descent) * 0.5f);
    f32 x = draw_text(list, &ui, pad, title_baseline, STR("Jooballin IDE"), t->text);
    draw_text(list, &ui, x + pad, title_baseline, STR("GPU renderer preview"), t->dim);

    // Statistics panel.
    draw_rect(list, 0.0f, body_top, panel_w, body_bottom, t->panel);
    DrawRect panel_clip = { 0, (s32)body_top, (s32)panel_w, (s32)body_bottom };
    draw_set_clip(list, panel_clip);
    const RendererInfo* info = renderer_info(g_gpu.renderer);
    const GlyphAtlasStats* glyphs = &g_gpu.atlas.stats;
    char line[256];
    f32 y = body_top + pad * 0.5f + ui.ascent;
    gpu_panel_heading(list, &ui, pad, &y, t->accent, "RENDERER");
    gpu_panel_line(list, &ui, pad, &y, t->text, info->software ? "Direct3D 11 (WARP software)" : "Direct3D 11 (hardware)");
    gpu_panel_line(list, &ui, pad, &y, t->dim, info->adapter);
    snprintf(line, sizeof(line), "Feature level %u_%u", info->feature_level >> 12, (info->feature_level >> 8) & 0xF);
    gpu_panel_line(list, &ui, pad, &y, t->dim, line);
    snprintf(line, sizeof(line), "DPI %u (%u%%)", g_gpu.dpi, (u32)gpu_round(s * 100.0f));
    gpu_panel_line(list, &ui, pad, &y, t->dim, line);

    gpu_panel_heading(list, &ui, pad, &y, t->accent, "LAST FRAME");
    snprintf(line, sizeof(line), "Build %.3f ms, submit %.3f ms", g_gpu.build_ms, g_gpu.submit_ms);
    gpu_panel_line(list, &ui, pad, &y, t->text, line);
    snprintf(line, sizeof(line), "%u quads in %u batches", g_gpu.quads, g_gpu.batches);
    gpu_panel_line(list, &ui, pad, &y, t->text, line);
    snprintf(line, sizeof(line), "Frame memory %.1f of %u KB", (f64)g_gpu.frame_bytes / 1024.0,
             (u32)(ui_memory_frame(&g_gpu.ui)->capacity / 1024));
    gpu_panel_line(list, &ui, pad, &y, t->dim, line);
    snprintf(line, sizeof(line), "%u frames drawn", g_gpu.frames);
    gpu_panel_line(list, &ui, pad, &y, t->dim, line);
    if (g_gpu.overflowed) gpu_panel_line(list, &ui, pad, &y, t->status, "Draw list full: quads dropped");

    gpu_panel_heading(list, &ui, pad, &y, t->accent, "GLYPH ATLAS");
    snprintf(line, sizeof(line), "%u x %u, 8-bit coverage", g_gpu.atlas.width, g_gpu.atlas.height);
    gpu_panel_line(list, &ui, pad, &y, t->text, line);
    snprintf(line, sizeof(line), "%u glyphs cached, %u rasterized", glyphs->glyphs, glyphs->rasterized);
    gpu_panel_line(list, &ui, pad, &y, t->text, line);
    snprintf(line, sizeof(line), "%u shelves evicted, %u failures", glyphs->evicted_shelves, glyphs->failures);
    gpu_panel_line(list, &ui, pad, &y, t->dim, line);

    gpu_panel_heading(list, &ui, pad, &y, t->accent, "FONTS");
    gpu_panel_line(list, &ui, pad, &y, t->text, g_gpu.font_files[GPU_FONT_UI]);
    snprintf(line, sizeof(line), "%s, %.0f pt", g_gpu.font_files[GPU_FONT_CODE], (f64)g_gpu.code_points);
    gpu_panel_line(list, &ui, pad, &y, t->text, line);
    draw_reset_clip(list);

    // Document view: line numbers and only the visible lines.
    f32 view_x = panel_w;
    f32 line_h = gpu_code_line_height(&code);
    f32 max_scroll = gpu_max_scroll(body_bottom - body_top, line_h);
    if (g_gpu.scroll > max_scroll) g_gpu.scroll = max_scroll;
    if (g_gpu.scroll < 0.0f) g_gpu.scroll = 0.0f;
    char digits[16];
    int digit_count = snprintf(digits, sizeof(digits), "%u", g_gpu.line_count);
    f32 digit_w = draw_text_width(&code, STR("0"));
    f32 gutter_w = gpu_round((f32)MAX(digit_count, 3) * digit_w + 2.0f * pad);
    DrawRect view_clip = { (s32)view_x, (s32)body_top, (s32)width, (s32)body_bottom };
    draw_set_clip(list, view_clip);
    u32 first = (u32)g_gpu.scroll;
    f32 top = body_top + pad * 0.5f - (g_gpu.scroll - (f32)first) * line_h;
    for (u32 row = first; row < g_gpu.line_count; ++row) {
        f32 line_top = top + (f32)(row - first) * line_h;
        if (line_top >= body_bottom) break;
        f32 baseline = line_top + gpu_round((line_h + code.ascent - code.descent) * 0.5f);
        char number[16];
        int number_length = snprintf(number, sizeof(number), "%u", row + 1);
        if (number_length > 0) {
            String text = str_make(number, (u32)number_length);
            draw_text(list, &code, view_x + gutter_w - pad - draw_text_width(&code, text), baseline, text, t->gutter);
        }
        u32 start = g_gpu.line_starts[row];
        u32 end = g_gpu.line_starts[row + 1] - 1;
        if (end > start && g_gpu.document[end - 1] == '\r') --end;
        draw_text(list, &code, view_x + gutter_w, baseline, str_make(g_gpu.document + start, end - start), t->text);
    }
    draw_reset_clip(list);

    // Status bar.
    draw_rect(list, 0.0f, body_bottom, width, height, t->status);
    char status[GPU_PATH_CAPACITY + 64];
    int status_length = snprintf(status, sizeof(status), "%s  -  line %u of %u", g_gpu.document_name, first + 1,
                                 g_gpu.line_count);
    f32 status_baseline = body_bottom + gpu_round((status_h + ui.ascent - ui.descent) * 0.5f);
    if (status_length > 0) {
        draw_text(list, &ui, pad, status_baseline,
                  str_make(status, (u32)MIN((u32)status_length, (u32)sizeof(status) - 1)), DRAW_RGB(255, 255, 255));
    }
}

static void gpu_render(void) {
    if (!g_gpu.renderer || !g_gpu.surface || g_gpu.width == 0 || g_gpu.height == 0) return;
    u64 start = platform_ticks();
    Arena* frame = ui_memory_next_frame(&g_gpu.ui);
    DrawList list;
    g_gpu.frame_ready = 0;
    g_gpu.dirty = 0;
    if (!draw_list_init(&list, frame, GPU_QUAD_CAPACITY, GPU_BATCH_CAPACITY)) return;
    glyph_atlas_begin_frame(&g_gpu.atlas);
    draw_begin(&list, &g_gpu.atlas, &g_gpu.ui.scratch, g_gpu.width, g_gpu.height);
    gpu_build_frame(&list);
    u64 built = platform_ticks();
    RenderResult result = renderer_draw(g_gpu.renderer, g_gpu.surface, &list, &g_gpu.atlas, g_gpu.theme.background, 1);
    u64 done = platform_ticks();
    ++g_gpu.frames;
    g_gpu.build_ms = platform_ticks_to_ms(built - start);
    g_gpu.submit_ms = platform_ticks_to_ms(done - built);
    g_gpu.quads = list.quad_count;
    g_gpu.batches = list.batch_count;
    g_gpu.frame_bytes = frame->used;
    g_gpu.overflowed = list.overflowed;
    if (result == RENDER_OCCLUDED) {
        g_gpu.occluded = 1;
    } else if (result == RENDER_DEVICE_LOST) {
        // The atlas is uploaded again in full by the recreated device.
        if (renderer_recover(g_gpu.renderer)) g_gpu.dirty = 1;
        else g_gpu.render_failed = 1;
    } else if (result == RENDER_FAILED) {
        g_gpu.render_failed = 1;
    }
}

// ---------------------------------------------------------------------------
// Input.

static void gpu_scroll_by(f32 lines) {
    g_gpu.scroll += lines;
    if (g_gpu.scroll < 0.0f) g_gpu.scroll = 0.0f;
    // The upper bound depends on the layout and is applied when drawing.
    if (g_gpu.scroll > (f32)g_gpu.line_count) g_gpu.scroll = (f32)g_gpu.line_count;
    g_gpu.dirty = 1;
}

static void gpu_zoom(f32 points) {
    f32 size = points;
    if (size < GPU_MIN_CODE_POINTS) size = GPU_MIN_CODE_POINTS;
    if (size > GPU_MAX_CODE_POINTS) size = GPU_MAX_CODE_POINTS;
    g_gpu.code_points = size;
    g_gpu.dirty = 1;
}

static f32 gpu_page_lines(void) {
    DrawFont code;
    draw_font_init(&code, &g_gpu.fonts[GPU_FONT_CODE], GPU_FONT_CODE, g_gpu.code_points * 96.0f / 72.0f * g_gpu.scale);
    f32 line_h = gpu_code_line_height(&code);
    f32 lines = line_h > 0.0f ? floorf((f32)g_gpu.height * 0.8f / line_h) : 1.0f;
    return MAX(lines, 1.0f);
}

static void gpu_resize(u32 width, u32 height) {
    g_gpu.width = width;
    g_gpu.height = height;
    if (width == 0 || height == 0 || !g_gpu.surface) return;
    RenderResult result = renderer_resize_surface(g_gpu.renderer, g_gpu.surface, width, height);
    if (result == RENDER_DEVICE_LOST) {
        if (!renderer_recover(g_gpu.renderer)) g_gpu.render_failed = 1;
    } else if (result != RENDER_OK) {
        g_gpu.render_failed = 1;
    }
    g_gpu.occluded = 0;
    g_gpu.dirty = 1;
}

static LRESULT CALLBACK gpu_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_SIZE:
        gpu_resize(LOWORD(lparam), HIWORD(lparam));
        if (wparam == SIZE_MINIMIZED) g_gpu.occluded = 1;
        // Draw right away so the window never shows stale or stretched content
        // while it is being resized.
        else gpu_render();
        return 0;
    case WM_ENTERSIZEMOVE:
        g_gpu.in_size_move = 1;
        return 0;
    case WM_EXITSIZEMOVE:
        g_gpu.in_size_move = 0;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        BeginPaint(window, &paint);
        EndPaint(window, &paint);
        g_gpu.occluded = 0;
        g_gpu.dirty = 1;
        // The modal size/move loop does not return to our message loop.
        if (g_gpu.in_size_move) gpu_render();
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_ACTIVATEAPP:
    case WM_DISPLAYCHANGE:
        g_gpu.occluded = 0;
        g_gpu.dirty = 1;
        break;
    case WM_DPICHANGED: {
        gpu_set_dpi(HIWORD(wparam));
        const RECT* suggested = (const RECT*)lparam;
        if (suggested) {
            SetWindowPos(window, 0, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        f32 notches = (f32)GET_WHEEL_DELTA_WPARAM(wparam) / (f32)WHEEL_DELTA;
        if (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) gpu_zoom(g_gpu.code_points + notches);
        else gpu_scroll_by(-3.0f * notches);
        return 0;
    }
    case WM_KEYDOWN: {
        b32 control = GetKeyState(VK_CONTROL) < 0;
        switch (wparam) {
        case VK_UP: gpu_scroll_by(-1.0f); return 0;
        case VK_DOWN: gpu_scroll_by(1.0f); return 0;
        case VK_PRIOR: gpu_scroll_by(-gpu_page_lines()); return 0;
        case VK_NEXT: gpu_scroll_by(gpu_page_lines()); return 0;
        case VK_HOME: gpu_scroll_by(-(f32)g_gpu.line_count); return 0;
        case VK_END: gpu_scroll_by((f32)g_gpu.line_count); return 0;
        case VK_OEM_PLUS:
        case VK_ADD: if (control) gpu_zoom(g_gpu.code_points + 1.0f); return 0;
        case VK_OEM_MINUS:
        case VK_SUBTRACT: if (control) gpu_zoom(g_gpu.code_points - 1.0f); return 0;
        case '0':
        case VK_NUMPAD0: if (control) gpu_zoom(10.0f); return 0;
        default: break;
        }
        break;
    }
    case WM_DESTROY:
        if (!g_gpu.shutting_down) PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

// ---------------------------------------------------------------------------
// Lifetime.

static void gpu_error(const wchar_t* text) {
    MessageBoxW(g_gpu.window, text, L"Jooballin IDE", MB_OK | MB_ICONERROR);
}

static void gpu_shutdown(void) {
    g_gpu.shutting_down = 1;
    if (g_gpu.renderer) renderer_destroy(g_gpu.renderer);
    g_gpu.renderer = 0;
    g_gpu.surface = 0;
    if (g_gpu.window) DestroyWindow(g_gpu.window);
    g_gpu.window = 0;
    if (g_gpu.memory.block) memory_shutdown(&g_gpu.memory);
    memset(&g_gpu, 0, sizeof(g_gpu));
}

// Creates the window and everything it draws with. `document` may be null
// for the built-in sample text.
static b32 gpu_init(HINSTANCE instance, b32 force_software, const wchar_t* document, int show) {
    memset(&g_gpu, 0, sizeof(g_gpu));
    g_gpu.instance = instance;
    g_gpu.force_software = force_software;
    g_gpu.code_points = 10.0f;
    gpu_set_theme();

    MemoryBudget budget = memory_default_budget();
    UiBudget ui_budget = ui_default_budget();
    budget.ui = ui_budget_total(ui_budget);
    if (!memory_init(&g_gpu.memory, budget) || !ui_memory_init(&g_gpu.ui, &g_gpu.memory.ui, ui_budget) ||
        !glyph_atlas_init(&g_gpu.atlas, &g_gpu.ui.glyphs, GPU_ATLAS_SIZE, GPU_ATLAS_SIZE, GPU_GLYPH_SLOTS)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        gpu_shutdown();
        return 0;
    }
    static const char* const ui_fonts[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf" };
    static const char* const code_fonts[] = { "consola.ttf", "cour.ttf", "lucon.ttf" };
    if (!gpu_load_font(GPU_FONT_UI, ui_fonts, ARRAY_COUNT(ui_fonts)) ||
        !gpu_load_font(GPU_FONT_CODE, code_fonts, ARRAY_COUNT(code_fonts))) {
        gpu_error(L"No usable TrueType font was found in the Windows font directory.");
        gpu_shutdown();
        return 0;
    }
    if (!document || !gpu_load_document(document)) {
        gpu_set_document(g_sample_text, (u32)sizeof(g_sample_text) - 1, document ? "(file could not be read)" : "Welcome");
    }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = gpu_window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hIcon = LoadIconW(0, IDI_APPLICATION);
    wc.lpszClassName = L"JooballinIDEGpuWindow";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        gpu_shutdown();
        return 0;
    }
    g_gpu.window = CreateWindowExW(0, wc.lpszClassName, L"Jooballin IDE (GPU preview)", WS_OVERLAPPEDWINDOW,
                                   CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, 0, 0, instance, 0);
    if (!g_gpu.window) {
        gpu_shutdown();
        return 0;
    }
    BOOL dark = TRUE;
    // Older Windows versions simply reject this optional title bar attribute.
    if (FAILED(DwmSetWindowAttribute(g_gpu.window, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_gpu.window, 19, &dark, sizeof(dark));
    }
    gpu_set_dpi(gpu_window_dpi(g_gpu.window));

    g_gpu.renderer = renderer_create(&g_gpu.ui.render, force_software, GPU_QUAD_CAPACITY, GPU_ATLAS_SIZE, GPU_ATLAS_SIZE);
    if (!g_gpu.renderer) {
        gpu_error(L"Direct3D 11 is not available on this computer.");
        gpu_shutdown();
        return 0;
    }
    RECT client;
    GetClientRect(g_gpu.window, &client);
    g_gpu.width = (u32)MAX(client.right - client.left, 0);
    g_gpu.height = (u32)MAX(client.bottom - client.top, 0);
    g_gpu.surface = renderer_create_window_surface(g_gpu.renderer, g_gpu.window, g_gpu.width, g_gpu.height);
    if (!g_gpu.surface) {
        gpu_error(L"Unable to create the Direct3D swap chain.");
        gpu_shutdown();
        return 0;
    }
    g_gpu.dirty = 1;
    ShowWindow(g_gpu.window, show);
    return 1;
}

// Runs the message loop until the window closes; returns the exit code.
static int gpu_run(void) {
    for (;;) {
        HANDLE waitable = (HANDLE)renderer_surface_waitable(g_gpu.surface);
        b32 wants_frame = g_gpu.dirty && !g_gpu.occluded && !g_gpu.render_failed && g_gpu.width && g_gpu.height;
        DWORD handle_count = 0;
        DWORD timeout = INFINITE;
        if (wants_frame) {
            if (waitable && !g_gpu.frame_ready) handle_count = 1;
            else timeout = 0;
        }
        DWORD wait = MsgWaitForMultipleObjectsEx(handle_count, &waitable, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (handle_count && wait == WAIT_OBJECT_0) g_gpu.frame_ready = 1;
        MSG msg;
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return (int)msg.wParam;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_gpu.dirty && !g_gpu.occluded && !g_gpu.render_failed && (g_gpu.frame_ready || !waitable)) gpu_render();
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE prev, PWSTR command_line, int show) {
    (void)prev;
    (void)command_line;
    b32 force_software = 0;
    const wchar_t* document = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        if (lstrcmpiW(argv[i], L"--warp") == 0) force_software = 1;
        else document = argv[i];
    }
    int result = 1;
    if (gpu_init(instance, force_software, document, show == SW_SHOWDEFAULT ? SW_SHOWMAXIMIZED : show)) {
        result = gpu_run();
        gpu_shutdown();
    }
    if (argv) LocalFree(argv);
    return result;
}
