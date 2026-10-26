// gpu_main.cpp - the GPU-rendered shell of the IDE (JooballinIDE_gpu.exe).
//
// The application being moved onto the IDE's own renderer and UI. Everything
// in the window, including the title bar, menus, dialogs and status bar, is
// drawn by the immediate-mode UI (ui.h) with the Direct3D 11 backend and the
// custom font rasterizer. It currently shows a scrollable text document (a
// file passed on the command line or opened with File > Open File, or a
// built-in sample) next to live renderer statistics. JooballinIDE.exe remains
// the application until this shell reaches parity.
//
// Frames are drawn only when something changed, right after the swap chain is
// ready for a new one (win32_window.h), into one of two alternating frame
// arenas.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>

#include "draw.h"
#include "memory.h"
#include "platform.h"
#include "render_d3d11.h"
#include "ui.h"
#include "ui_memory.h"
#include "win32_window.h"

#define GPU_QUAD_CAPACITY 131072
#define GPU_ATLAS_SIZE 2048
#define GPU_GLYPH_SLOTS 16384
#define GPU_STATE_CAPACITY 4096
#define GPU_PATH_CAPACITY 1024
#define GPU_MIN_CODE_POINTS 6.0f
#define GPU_MAX_CODE_POINTS 48.0f
#define GPU_WM_COMMAND (WM_APP + 1)

enum GpuCommand {
    GPU_CMD_NONE = 0,
    GPU_CMD_OPEN_FILE,
    GPU_CMD_EXIT,
    GPU_CMD_ZOOM_IN,
    GPU_CMD_ZOOM_OUT,
    GPU_CMD_ZOOM_RESET,
    GPU_CMD_GO_TOP,
    GPU_CMD_GO_BOTTOM,
    GPU_CMD_DARK_MODE,
    GPU_CMD_ABOUT,
    GPU_CMD_MINIMIZE,
    GPU_CMD_MAXIMIZE,
    GPU_CMD_RESTORE,
    GPU_CMD_CLOSE,
};

struct GpuApp {
    Memory      memory;
    UiMemory    ui_memory;
    Ui          ui;
    HINSTANCE   instance;
    Renderer*   renderer;
    GlyphAtlas  atlas;
    Win32Window window;
    Font        fonts[UI_FONT_COUNT];
    b32         font_loaded[UI_FONT_COUNT];
    char        font_files[UI_FONT_COUNT][32];
    b32         force_software;
    b32         shutting_down;

    f32         code_points;    // code font size in points
    f32         scroll;         // first visible document line
    b32         about_open;
    u32         last_command;   // the last command executed (for tests)

    char        document_name[GPU_PATH_CAPACITY];
    const char* document;
    u32         document_length;
    u32*        line_starts;    // line_count + 1 offsets
    u32         line_count;

    // Statistics of the last frame.
    f64         build_ms;
    f64         submit_ms;
    u32         quads;
    u64         frame_bytes;
    b32         overflowed;
};

static GpuApp g_gpu;

static const char g_sample_text[] =
    "Jooballin IDE - GPU renderer preview\n"
    "\n"
    "Everything in this window is drawn by the IDE's own Direct3D 11 renderer,\n"
    "TrueType rasterizer, glyph atlas and immediate-mode UI: the title bar,\n"
    "menus, context menus, dialogs and status bar included. Nothing here uses\n"
    "GDI, DirectWrite or common controls.\n"
    "\n"
    "  Mouse wheel, arrows, Page Up/Down, Ctrl+Home/End    scroll\n"
    "  Ctrl + wheel, Ctrl + '+' / '-' / '0'                change the code font size\n"
    "  Alt, Alt + letter, F10                              menus from the keyboard\n"
    "  Right click or the Menu key                         context menu\n"
    "\n"
    "Open a file with File > Open File (Ctrl+O) or pass its path on the command line.\n"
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
// Documents and fonts.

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
    g_gpu.window.dirty = 1;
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
        ArenaMark mark = arena_mark(&g_gpu.ui_memory.fonts);
        String contents;
        if (platform_read_file(&g_gpu.ui_memory.fonts, &g_gpu.ui_memory.scratch, str_cstr(path), &contents) &&
            font_init(&g_gpu.fonts[id], contents.data, contents.len, 0)) {
            snprintf(g_gpu.font_files[id], sizeof(g_gpu.font_files[id]), "%s", files[i]);
            g_gpu.font_loaded[id] = 1;
            return 1;
        }
        arena_restore(mark);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Commands.

static void gpu_zoom(f32 points) {
    f32 size = points;
    if (size < GPU_MIN_CODE_POINTS) size = GPU_MIN_CODE_POINTS;
    if (size > GPU_MAX_CODE_POINTS) size = GPU_MAX_CODE_POINTS;
    g_gpu.code_points = size;
    g_gpu.ui.font_points[UI_FONT_CODE] = size;
    g_gpu.window.dirty = 1;
}

static void gpu_scroll_by(f32 lines) {
    g_gpu.scroll += lines;
    if (g_gpu.scroll < 0.0f) g_gpu.scroll = 0.0f;
    // The upper bound depends on the layout and is applied when drawing.
    if (g_gpu.scroll > (f32)g_gpu.line_count) g_gpu.scroll = (f32)g_gpu.line_count;
    g_gpu.window.dirty = 1;
}

static void gpu_open_file_dialog(void) {
    wchar_t path[GPU_PATH_CAPACITY];
    path[0] = 0;
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_gpu.window.hwnd;
    ofn.lpstrFilter = L"All files (*.*)\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = GPU_PATH_CAPACITY;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) gpu_load_document(path);
}

static void gpu_execute(u32 command) {
    g_gpu.last_command = command;
    HWND hwnd = g_gpu.window.hwnd;
    switch (command) {
    case GPU_CMD_OPEN_FILE: gpu_open_file_dialog(); break;
    case GPU_CMD_EXIT:
    case GPU_CMD_CLOSE:
        if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        break;
    case GPU_CMD_ZOOM_IN: gpu_zoom(g_gpu.code_points + 1.0f); break;
    case GPU_CMD_ZOOM_OUT: gpu_zoom(g_gpu.code_points - 1.0f); break;
    case GPU_CMD_ZOOM_RESET: gpu_zoom(10.0f); break;
    case GPU_CMD_GO_TOP: gpu_scroll_by(-(f32)g_gpu.line_count); break;
    case GPU_CMD_GO_BOTTOM: gpu_scroll_by((f32)g_gpu.line_count); break;
    case GPU_CMD_DARK_MODE: ui_set_theme(&g_gpu.ui, !g_gpu.ui.light); break;
    case GPU_CMD_ABOUT: g_gpu.about_open = 1; break;
    case GPU_CMD_MINIMIZE: ShowWindow(hwnd, SW_MINIMIZE); break;
    case GPU_CMD_MAXIMIZE: ShowWindow(hwnd, SW_MAXIMIZE); break;
    case GPU_CMD_RESTORE: ShowWindow(hwnd, SW_RESTORE); break;
    default: break;
    }
    g_gpu.window.dirty = 1;
}

// Commands chosen while building a frame run after it, from the message loop,
// so they can show native dialogs or resize the window.
static void gpu_post_command(u32 command) {
    if (command && g_gpu.window.hwnd) PostMessageW(g_gpu.window.hwnd, GPU_WM_COMMAND, command, 0);
}

// ---------------------------------------------------------------------------
// Frame.

static f32 gpu_round(f32 value) {
    return floorf(value + 0.5f);
}

static void gpu_panel_line(Ui* ui, UiRect* area, u32 color, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h), str_cstr(text), color, UI_ALIGN_LEFT);
}

static void gpu_panel_heading(Ui* ui, UiRect* area, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_cut_top(area, h * 0.5f);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h * 1.3f), str_cstr(text), ui->colors.accent, UI_ALIGN_LEFT);
}

static void gpu_stats_panel(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->panel);
    ui_set_clip(ui, r);
    UiRect area = ui_shrink(r, ui->m.padding);
    const RendererInfo* info = renderer_info(g_gpu.renderer);
    const GlyphAtlasStats* glyphs = &g_gpu.atlas.stats;
    char line[256];
    gpu_panel_heading(ui, &area, "RENDERER");
    gpu_panel_line(ui, &area, c->text, info->software ? "Direct3D 11 (WARP software)" : "Direct3D 11 (hardware)");
    gpu_panel_line(ui, &area, c->text_dim, info->adapter);
    snprintf(line, sizeof(line), "Feature level %u_%u", info->feature_level >> 12, (info->feature_level >> 8) & 0xF);
    gpu_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "DPI %u (%u%%)", g_gpu.window.dpi, (u32)gpu_round(ui->m.scale * 100.0f));
    gpu_panel_line(ui, &area, c->text_dim, line);

    gpu_panel_heading(ui, &area, "LAST FRAME");
    snprintf(line, sizeof(line), "Build %.3f ms, submit %.3f ms", g_gpu.build_ms, g_gpu.submit_ms);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u quads", g_gpu.quads);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "Frame memory %.1f of %u KB", (f64)g_gpu.frame_bytes / 1024.0,
             (u32)(ui_memory_frame(&g_gpu.ui_memory)->capacity / 1024));
    gpu_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "%u frames drawn", g_gpu.window.frames);
    gpu_panel_line(ui, &area, c->text_dim, line);
    if (g_gpu.overflowed) gpu_panel_line(ui, &area, c->close_hover, "Draw list full: quads dropped");

    gpu_panel_heading(ui, &area, "GLYPH ATLAS");
    snprintf(line, sizeof(line), "%u x %u, 8-bit coverage", g_gpu.atlas.width, g_gpu.atlas.height);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u glyphs cached, %u rasterized", glyphs->glyphs, glyphs->rasterized);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u shelves evicted, %u failures", glyphs->evicted_shelves, glyphs->failures);
    gpu_panel_line(ui, &area, c->text_dim, line);

    gpu_panel_heading(ui, &area, "FONTS");
    gpu_panel_line(ui, &area, c->text, g_gpu.font_files[UI_FONT_UI]);
    snprintf(line, sizeof(line), "%s, %.0f pt", g_gpu.font_files[UI_FONT_CODE], (f64)g_gpu.code_points);
    gpu_panel_line(ui, &area, c->text, line);
    gpu_panel_line(ui, &area, c->text_dim,
                   g_gpu.font_loaded[UI_FONT_ICON] ? g_gpu.font_files[UI_FONT_ICON] : "(no symbol font)");
    ui_reset_clip(ui);
}

static u32 gpu_document_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 pad = ui->m.padding;
    f32 line_h = ceilf(code->line_height);
    UiId id = ui_id(ui, STR("document"));
    UiResponse resp = ui_interact(ui, id, r, 0);

    // Wheel over the view scrolls; with Ctrl it zooms.
    if (vp->hot == id && input->wheel != 0.0f) {
        if (input->modifiers & UI_MOD_CTRL) gpu_zoom(g_gpu.code_points + input->wheel);
        else gpu_scroll_by(-3.0f * input->wheel);
    }
    f32 visible = line_h > 0.0f ? floorf((ui_height(r) - pad) / line_h) : 1.0f;
    f32 page = MAX(visible - 1.0f, 1.0f);
    if (ui_key(ui, UI_KEY_DOWN, 0)) gpu_scroll_by(1.0f);
    if (ui_key(ui, UI_KEY_UP, 0)) gpu_scroll_by(-1.0f);
    if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) gpu_scroll_by(page);
    if (ui_key(ui, UI_KEY_PAGE_UP, 0)) gpu_scroll_by(-page);
    f32 max_scroll = MAX((f32)g_gpu.line_count - MAX(visible, 1.0f), 0.0f);
    if (g_gpu.scroll > max_scroll) g_gpu.scroll = max_scroll;
    if (g_gpu.scroll < 0.0f) g_gpu.scroll = 0.0f;

    char digits[16];
    int digit_count = snprintf(digits, sizeof(digits), "%u", g_gpu.line_count);
    f32 digit_w = ui_text_width(ui, UI_FONT_CODE, STR("0"));
    f32 gutter_w = gpu_round((f32)MAX(digit_count, 3) * digit_w + 2.0f * pad);
    ui_fill(ui, r, c->background);
    ui_set_clip(ui, r);
    u32 first = (u32)g_gpu.scroll;
    f32 top = r.y0 + pad * 0.5f - (g_gpu.scroll - (f32)first) * line_h;
    for (u32 row = first; row < g_gpu.line_count; ++row) {
        f32 line_top = top + (f32)(row - first) * line_h;
        if (line_top >= r.y1) break;
        UiRect line = ui_rect(r.x0, line_top, r.x1, line_top + line_h);
        char number[16];
        int number_length = snprintf(number, sizeof(number), "%u", row + 1);
        if (number_length > 0) {
            UiRect gutter = ui_rect(r.x0, line.y0, r.x0 + gutter_w - pad, line.y1);
            ui_text(ui, UI_FONT_CODE, gutter, str_make(number, (u32)number_length), c->text_dim, UI_ALIGN_RIGHT);
        }
        u32 start = g_gpu.line_starts[row];
        u32 end = g_gpu.line_starts[row + 1] - 1;
        if (end > start && g_gpu.document[end - 1] == '\r') --end;
        UiRect text = ui_rect(r.x0 + gutter_w, line.y0, r.x1, line.y1);
        ui_text(ui, UI_FONT_CODE, text, str_make(g_gpu.document + start, end - start), c->text, UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);

    // Context menu (right click or the Menu key).
    if (resp.right_clicked) ui_open_context_menu(ui, id, input->mouse_x, input->mouse_y, 0);
    if (ui_key(ui, UI_KEY_MENU, 0)) ui_open_context_menu(ui, id, r.x0 + pad * 4.0f, r.y0 + pad * 4.0f, 1);
    static const UiMenuItem context[] = {
        { STR("Zoom &In"), STR("Ctrl++"), GPU_CMD_ZOOM_IN, 0, 0, 0 },
        { STR("Zoom &Out"), STR("Ctrl+-"), GPU_CMD_ZOOM_OUT, 0, 0, 0 },
        { STR("&Reset Zoom"), STR("Ctrl+0"), GPU_CMD_ZOOM_RESET, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Go to &Top"), STR("Ctrl+Home"), GPU_CMD_GO_TOP, 0, 0, 0 },
        { STR("Go to &Bottom"), STR("Ctrl+End"), GPU_CMD_GO_BOTTOM, 0, 0, 0 },
    };
    return ui_context_menu(ui, id, context, ARRAY_COUNT(context));
}

// Builds the whole window; returns the command chosen in this frame.
static u32 gpu_build_ui(Ui* ui, UiRect screen) {
    const UiMetrics* m = &ui->m;
    u32 command = 0;

    static const UiMenuItem file_items[] = {
        { STR("&Open File..."), STR("Ctrl+O"), GPU_CMD_OPEN_FILE, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("E&xit"), STR("Alt+F4"), GPU_CMD_EXIT, 0, 0, 0 },
    };
    static const UiMenuItem go_items[] = {
        { STR("&Top"), STR("Ctrl+Home"), GPU_CMD_GO_TOP, 0, 0, 0 },
        { STR("&Bottom"), STR("Ctrl+End"), GPU_CMD_GO_BOTTOM, 0, 0, 0 },
    };
    const UiMenuItem view_items[] = {
        { STR("Zoom &In"), STR("Ctrl++"), GPU_CMD_ZOOM_IN, 0, 0, 0 },
        { STR("Zoom &Out"), STR("Ctrl+-"), GPU_CMD_ZOOM_OUT, 0, 0, 0 },
        { STR("&Reset Zoom"), STR("Ctrl+0"), GPU_CMD_ZOOM_RESET, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Go To"), STR(""), 0, 0, go_items, ARRAY_COUNT(go_items) },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Dark Mode"), STR(""), GPU_CMD_DARK_MODE, ui->light ? 0u : (u32)UI_MENU_CHECKED, 0, 0 },
    };
    static const UiMenuItem help_items[] = {
        { STR("&About Jooballin IDE"), STR(""), GPU_CMD_ABOUT, 0, 0, 0 },
    };
    const UiMenu menus[] = {
        { STR("&File"), file_items, ARRAY_COUNT(file_items) },
        { STR("&View"), view_items, ARRAY_COUNT(view_items) },
        { STR("&Help"), help_items, ARRAY_COUNT(help_items) },
    };

    UiRect rest = screen;
    UiRect title_bar = ui_cut_top(&rest, m->title_height);
    char title[GPU_PATH_CAPACITY + 32];
    const char* name = g_gpu.document_name;
    for (const char* p = g_gpu.document_name; *p; ++p) {
        if (*p == '\\' || *p == '/') name = p + 1;
    }
    int title_length = snprintf(title, sizeof(title), "%s - Jooballin IDE", name);
    u32 menu_command = 0;
    u32 action = ui_title_bar(ui, title_bar, str_make(title, (u32)MAX(title_length, 0)), menus, ARRAY_COUNT(menus),
                              &menu_command);
    if (menu_command) command = menu_command;
    if (action == UI_CHROME_MINIMIZE) command = GPU_CMD_MINIMIZE;
    else if (action == UI_CHROME_MAXIMIZE) command = GPU_CMD_MAXIMIZE;
    else if (action == UI_CHROME_RESTORE) command = GPU_CMD_RESTORE;
    else if (action == UI_CHROME_CLOSE) command = GPU_CMD_CLOSE;

    UiRect status = ui_cut_bottom(&rest, m->status_height);
    UiRect panel = ui_cut_left(&rest, MIN(gpu_round(300.0f * m->scale), gpu_round(ui_width(screen) * 0.4f)));
    ui_fill(ui, ui_cut_left(&rest, m->border), ui->colors.border);
    gpu_stats_panel(ui, panel);
    u32 context_command = gpu_document_view(ui, rest);
    if (context_command) command = context_command;

    char left[GPU_PATH_CAPACITY + 64];
    int left_length = snprintf(left, sizeof(left), "%s", g_gpu.document_name);
    char right[64];
    int right_length = snprintf(right, sizeof(right), "Ln %u of %u", (u32)g_gpu.scroll + 1, g_gpu.line_count);
    ui_status_bar(ui, status, str_make(left, (u32)MIN((u32)MAX(left_length, 0), (u32)sizeof(left) - 1)),
                  str_make(right, (u32)MAX(right_length, 0)));

    if (g_gpu.about_open) {
        static const String ok[] = { STR("OK") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("about")), STR("About Jooballin IDE"),
                                    STR("Jooballin IDE - GPU renderer preview.\n\nEverything here is drawn by the IDE's "
                                        "own renderer, font rasterizer and user interface."),
                                    ok, 1, 0);
        if (chosen) g_gpu.about_open = 0;
    }

    // Shortcuts get the keys nothing else used.
    if (ui_key(ui, 'O', UI_MOD_CTRL)) command = GPU_CMD_OPEN_FILE;
    if (ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL) || ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL | UI_MOD_SHIFT)) {
        command = GPU_CMD_ZOOM_IN;
    }
    if (ui_key(ui, UI_KEY_MINUS, UI_MOD_CTRL)) command = GPU_CMD_ZOOM_OUT;
    if (ui_key(ui, '0', UI_MOD_CTRL)) command = GPU_CMD_ZOOM_RESET;
    if (ui_key(ui, UI_KEY_HOME, UI_MOD_CTRL)) command = GPU_CMD_GO_TOP;
    if (ui_key(ui, UI_KEY_END, UI_MOD_CTRL)) command = GPU_CMD_GO_BOTTOM;
    return command;
}

static void gpu_frame(Win32Window* window, void* user) {
    (void)user;
    u64 start = platform_ticks();
    Arena* frame = ui_memory_next_frame(&g_gpu.ui_memory);
    glyph_atlas_begin_frame(&g_gpu.atlas);
    Ui* ui = &g_gpu.ui;
    if (!ui_begin_frame(ui, &window->viewport, &g_gpu.atlas, &g_gpu.ui_memory.scratch, frame, GPU_QUAD_CAPACITY)) {
        return;
    }
    UiRect screen = ui_rect(0.0f, 0.0f, window->viewport.width, window->viewport.height);
    u32 command = gpu_build_ui(ui, screen);
    u32 quads = 0;
    b32 overflowed = 0;
    for (u32 i = 0; i < UI_LAYER_COUNT; ++i) {
        quads += ui->layers[i].quad_count;
        if (ui->layers[i].overflowed) overflowed = 1;
    }
    const DrawList* const* lists = ui_end_frame(ui);
    u64 built = platform_ticks();
    RenderResult result = renderer_draw_lists(g_gpu.renderer, window->surface, lists, UI_LAYER_COUNT, &g_gpu.atlas,
                                              ui->colors.background, 1);
    u64 done = platform_ticks();
    g_gpu.build_ms = platform_ticks_to_ms(built - start);
    g_gpu.submit_ms = platform_ticks_to_ms(done - built);
    g_gpu.quads = quads;
    g_gpu.overflowed = overflowed;
    g_gpu.frame_bytes = frame->used;
    if (result == RENDER_OCCLUDED) {
        window->occluded = 1;
    } else if (result == RENDER_DEVICE_LOST) {
        // The atlas is uploaded again in full by the recreated device.
        if (renderer_recover(g_gpu.renderer)) window->dirty = 1;
        else window->render_failed = 1;
    } else if (result == RENDER_FAILED) {
        window->render_failed = 1;
    }
    gpu_post_command(command);
}

static b32 gpu_hook(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result, void* user) {
    (void)user;
    (void)lparam;
    switch (message) {
    case GPU_WM_COMMAND:
        gpu_execute((u32)wparam);
        *result = 0;
        return 1;
    case WM_CLOSE:
        DestroyWindow(window->hwnd);
        *result = 0;
        return 1;
    case WM_DESTROY:
        if (!g_gpu.shutting_down) PostQuitMessage(0);
        *result = 0;
        return 1;
    default:
        return 0;
    }
}

// ---------------------------------------------------------------------------
// Lifetime.

static void gpu_error(const wchar_t* text) {
    MessageBoxW(g_gpu.window.hwnd, text, L"Jooballin IDE", MB_OK | MB_ICONERROR);
}

static void gpu_shutdown(void) {
    g_gpu.shutting_down = 1;
    win32_window_destroy(&g_gpu.window);
    if (g_gpu.renderer) renderer_destroy(g_gpu.renderer);
    g_gpu.renderer = 0;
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

    MemoryBudget budget = memory_default_budget();
    UiBudget ui_budget = ui_default_budget();
    budget.ui = ui_budget_total(ui_budget);
    if (!memory_init(&g_gpu.memory, budget) || !ui_memory_init(&g_gpu.ui_memory, &g_gpu.memory.ui, ui_budget) ||
        !glyph_atlas_init(&g_gpu.atlas, &g_gpu.ui_memory.glyphs, GPU_ATLAS_SIZE, GPU_ATLAS_SIZE, GPU_GLYPH_SLOTS) ||
        !ui_init(&g_gpu.ui, &g_gpu.ui_memory.widgets, GPU_STATE_CAPACITY)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        gpu_shutdown();
        return 0;
    }
    static const char* const ui_fonts[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf" };
    static const char* const code_fonts[] = { "consola.ttf", "cour.ttf", "lucon.ttf" };
    static const char* const icon_fonts[] = { "SegoeIcons.ttf", "segmdl2.ttf" };
    if (!gpu_load_font(UI_FONT_UI, ui_fonts, ARRAY_COUNT(ui_fonts)) ||
        !gpu_load_font(UI_FONT_CODE, code_fonts, ARRAY_COUNT(code_fonts))) {
        gpu_error(L"No usable TrueType font was found in the Windows font directory.");
        gpu_shutdown();
        return 0;
    }
    // The symbol font is optional: the UI draws simple shapes without it.
    gpu_load_font(UI_FONT_ICON, icon_fonts, ARRAY_COUNT(icon_fonts));
    ui_set_fonts(&g_gpu.ui, &g_gpu.fonts[UI_FONT_UI], 9.0f, &g_gpu.fonts[UI_FONT_CODE], g_gpu.code_points,
                 g_gpu.font_loaded[UI_FONT_ICON] ? &g_gpu.fonts[UI_FONT_ICON] : 0);
    ui_set_theme(&g_gpu.ui, 0);
    if (!document || !gpu_load_document(document)) {
        gpu_set_document(g_sample_text, (u32)sizeof(g_sample_text) - 1, document ? "(file could not be read)" : "Welcome");
    }

    g_gpu.renderer = renderer_create(&g_gpu.ui_memory.render, force_software, GPU_QUAD_CAPACITY, GPU_ATLAS_SIZE,
                                     GPU_ATLAS_SIZE);
    if (!g_gpu.renderer) {
        gpu_error(L"Direct3D 11 is not available on this computer.");
        gpu_shutdown();
        return 0;
    }
    if (!win32_window_create(&g_gpu.window, instance, g_gpu.renderer, &g_gpu.ui_memory.widgets,
                             L"Jooballin IDE (GPU preview)", 1280, 800, gpu_frame, gpu_hook, 0)) {
        gpu_error(L"Unable to create the window.");
        gpu_shutdown();
        return 0;
    }
    BOOL dark = TRUE;
    // Older Windows versions simply reject this optional attribute (it colors
    // the resize borders).
    if (FAILED(DwmSetWindowAttribute(g_gpu.window.hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_gpu.window.hwnd, 19, &dark, sizeof(dark));
    }
    ShowWindow(g_gpu.window.hwnd, show);
    return 1;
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
        Win32Window* windows[1] = { &g_gpu.window };
        result = win32_run(windows, 1);
        gpu_shutdown();
    }
    if (argv) LocalFree(argv);
    return result;
}
