// gpu_main.cpp - the GPU-rendered IDE shell (JooballinIDE_gpu.exe).
//
// The application being moved onto the IDE's own renderer and UI. Everything
// in the window, including the title bar, menus, dialogs, the Solution
// Explorer and the status bar, is drawn by the immediate-mode UI (ui.h) with
// the Direct3D 11 backend and the custom font rasterizer. Solutions load in
// the background (workspace.h) and are shown in a virtualized tree with the
// shell's file icons; selecting a text file opens it in a read-only document
// tab, anything else shows its details. JooballinIDE.exe remains the
// application until this shell reaches parity.
//
// Frames are drawn only when something changed, right after the swap chain is
// ready for a new one (win32_window.h), into one of two alternating frame
// arenas. All memory, including the document buffers, is reserved at start.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>

#include "draw.h"
#include "exclusions.h"
#include "finder.h"
#include "memory.h"
#include "platform.h"
#include "render_d3d11.h"
#include "ui.h"
#include "ui_memory.h"
#include "win32_icons.h"
#include "win32_window.h"
#include "workspace.h"

#define GPU_QUAD_CAPACITY 131072
#define GPU_ATLAS_SIZE 2048
#define GPU_IMAGE_PAGE_SIZE 512
#define GPU_GLYPH_SLOTS 16384
#define GPU_STATE_CAPACITY 4096
#define GPU_MIN_CODE_POINTS 6.0f
#define GPU_MAX_CODE_POINTS 48.0f
#define GPU_DOCUMENT_SLOTS 16
#define GPU_DOCUMENT_BYTES WORKSPACE_PREVIEW_MAX_BYTES
#define GPU_DOCUMENT_LINES 262144
#define GPU_DOCUMENT_PATH 4096
#define GPU_DETAILS_BYTES KB(64)
#define GPU_STATUS_BYTES 1024
#define GPU_WM_COMMAND (WM_APP + 1)
#define GPU_WM_WORKSPACE (WM_APP + 2)
#define GPU_TIMER_INDEX 1
#define GPU_INDEX_TIMER_MS 250
#define GPU_TIMER_FINDER 2
#define GPU_FINDER_TIMER_MS 30
#define GPU_DEFENDER_BYTES 8192
#define GPU_DEFENDER_SECTION L"DefenderPrompt"

enum GpuCommand {
    GPU_CMD_NONE = 0,
    GPU_CMD_OPEN_SOLUTION,
    GPU_CMD_OPEN_FILE,
    GPU_CMD_RELOAD,
    GPU_CMD_REBUILD_INDEX,
    GPU_CMD_CLOSE_SOLUTION,
    GPU_CMD_CLOSE_TAB,
    GPU_CMD_EXIT,
    GPU_CMD_EXPAND_ALL,
    GPU_CMD_COLLAPSE_ALL,
    GPU_CMD_OPEN_SELECTED,
    GPU_CMD_ZOOM_IN,
    GPU_CMD_ZOOM_OUT,
    GPU_CMD_ZOOM_RESET,
    GPU_CMD_GO_TOP,
    GPU_CMD_GO_BOTTOM,
    GPU_CMD_DARK_MODE,
    GPU_CMD_STATISTICS,
    GPU_CMD_ABOUT,
    GPU_CMD_MINIMIZE,
    GPU_CMD_MAXIMIZE,
    GPU_CMD_RESTORE,
    GPU_CMD_CLOSE,
    GPU_CMD_OPEN_ANY_FILE,
    GPU_CMD_GOTO_SYMBOL,
    GPU_CMD_FIND_IN_FILES,
    GPU_CMD_FIND_REFERENCES,
    GPU_CMD_FIND_REFERENCES_AT,   // the identifier under the document's context menu
    GPU_CMD_DEFENDER_EXCLUDE,
    GPU_CMD_DEFENDER_RUN,
    GPU_CMD_RECENT_BASE = 100,   // + index into the recent list
};

// A read-only text document shown in a tab. Its buffers are carved once at
// start; opening a file copies it into them.
struct GpuDocument {
    b32   used;
    u32   node;          // tree node, or INVALID_INDEX for files outside the solution
    u32   icon;          // Win32Icons slot
    u64   last_used;
    char* path;          // GPU_DOCUMENT_PATH bytes
    char* text;          // GPU_DOCUMENT_BYTES bytes
    u32   length;
    u32*  line_starts;   // line_count + 1 offsets (GPU_DOCUMENT_LINES + 1)
    u32   line_count;
    f32   scroll;        // first visible line
    u32   mark_line;     // 1-based line with a highlighted match, or 0
    u32   mark_start;    // byte offsets of the match on that line
    u32   mark_end;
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
    b32         com_initialized;

    Workspace   workspace;
    SearchIndex search;
    b32         search_ready;
    Win32Icons  icons;
    RecentList  recent;
    wchar_t*    recent_file;     // %LOCALAPPDATA%\JooballinIDE\recent.ini, or empty
    b32         recent_error;
    wchar_t*    wide;            // WORKSPACE_PATH_CAPACITY wide characters for conversions

    // Views.
    UiTreeView  tree;
    u32         selected_node;   // INVALID_INDEX when nothing is selected
    f32         explorer_width;  // pixels at 96 DPI
    GpuDocument documents[GPU_DOCUMENT_SLOTS];
    u32         tabs[GPU_DOCUMENT_SLOTS];   // document slots in tab order
    u32         tab_count;
    s32         active_tab;      // index into tabs, or -1 (details or welcome)
    u64         document_clock;
    GpuDocument welcome;
    char*       details;         // details of `details_node` (GPU_DETAILS_BYTES)
    u32         details_length;
    u32         details_node;
    const char* details_error;   // why the selected file is not shown
    f32         details_scroll;
    b32         show_statistics;
    f32         code_points;     // code font size in points
    b32         about_open;
    b32         error_open;
    char        error_text[1024];
    b32         index_timer;
    u32         last_command;    // the last command executed (for tests)

    // Finder (Open Any File, Go To Symbol, Find in Files, Find All References).
    Finder      finder;
    b32         finder_open;
    UiTextField finder_field;
    char        finder_text[SEARCH_MAX_QUERY + 1];
    UiListView  finder_list;
    UiRect      finder_rect;     // where it was drawn last
    UiId        finder_return;   // focus to give back when it closes
    b32         finder_timer;
    char        context_word[SEARCH_MAX_QUERY + 1];   // identifier under the last context menu

    // Microsoft Defender exclusion offer.
    char*       defender_text;   // GPU_DEFENDER_BYTES
    b32         defender_open;
    b32         defender_unprompted;   // offered by the IDE: No remembers the answer
    HANDLE      defender_process;

    // Statistics of the last frame.
    f64         build_ms;
    f64         submit_ms;
    u32         quads;
    u64         frame_bytes;
    b32         overflowed;
};

static GpuApp g_gpu;

static const char g_welcome_text[] =
    "Jooballin IDE - GPU renderer preview\n"
    "\n"
    "Everything in this window is drawn by the IDE's own Direct3D 11 renderer,\n"
    "TrueType rasterizer, glyph atlas and immediate-mode UI: the title bar,\n"
    "menus, context menus, dialogs, the Solution Explorer and the status bar.\n"
    "Nothing here uses GDI, DirectWrite or common controls.\n"
    "\n"
    "  File > Open Solution (Ctrl+O), or drop a .sln/.slnx on the window\n"
    "  Arrows, Home, End, Page Up/Down, Left/Right    navigate the Solution Explorer\n"
    "  Mouse wheel, Page Up/Down, Ctrl+Home/End       scroll documents\n"
    "  Ctrl + wheel, Ctrl + '+' / '-' / '0'           change the code font size\n"
    "  Alt, Alt + letter, F10                         menus from the keyboard\n"
    "  Right click or the Menu key                    context menus\n"
    "\n"
    "The quick brown fox jumps over the lazy dog. 0123456789\n"
    "Non-ASCII: caf\xC3\xA9, na\xC3\xAFve, \xC3\x85ngstr\xC3\xB6m, \xE2\x82\xAC 42, \xCE\xB1\xCE\xB2\xCE\xB3\n";

// ---------------------------------------------------------------------------
// Strings and fonts.

static u32 gpu_to_wide(String text, wchar_t* out, u32 capacity) {
    if (capacity == 0) return 0;
    int written = text.len ? MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, out, (int)capacity - 1) : 0;
    if (written < 0) written = 0;
    out[written] = 0;
    return (u32)written;
}

static String gpu_to_utf8(Arena* arena, const wchar_t* text) {
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, 0, 0, 0, 0);
    if (bytes <= 1) return str_make("", 0);
    char* out = (char*)arena_push(arena, (u64)bytes, 1);
    if (!out || !WideCharToMultiByte(CP_UTF8, 0, text, -1, out, bytes, 0, 0)) return str_make("", 0);
    return str_make(out, (u32)bytes - 1);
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

static void gpu_dirty(void) {
    g_gpu.window.dirty = 1;
}

static void gpu_show_error(const char* first, String detail) {
    snprintf(g_gpu.error_text, sizeof(g_gpu.error_text), "%s%.*s", first, (int)MIN(detail.len, 900u), detail.data);
    g_gpu.error_open = 1;
    gpu_dirty();
}

// ---------------------------------------------------------------------------
// Recent solutions, stored where the native IDE keeps them.

static void gpu_recent_save(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return;
    for (u32 i = 0; i < WORKSPACE_RECENT_CAPACITY; ++i) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + i);
        const wchar_t* value = 0;
        if (i < g_gpu.recent.count) {
            gpu_to_wide(recent_get(&g_gpu.recent, i), g_gpu.wide, WORKSPACE_PATH_CAPACITY);
            value = g_gpu.wide;
        }
        if (!WritePrivateProfileStringW(L"Recent", key, value, g_gpu.recent_file)) {
            g_gpu.recent_error = 1;
            return;
        }
    }
    // Flushing the profile cache returns zero even on success.
    WritePrivateProfileStringW(0, 0, 0, g_gpu.recent_file);
}

static void gpu_recent_load(void) {
    g_gpu.recent_file = ARENA_PUSH_ARRAY(&g_gpu.memory.permanent, wchar_t, MAX_PATH + 64);
    if (!g_gpu.recent_file) return;
    g_gpu.recent_file[0] = 0;
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(0, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, 0, SHGFP_TYPE_CURRENT, base))) {
        g_gpu.recent_error = 1;
        return;
    }
    swprintf(g_gpu.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE", base);
    if (!CreateDirectoryW(g_gpu.recent_file, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        g_gpu.recent_file[0] = 0;
        g_gpu.recent_error = 1;
        return;
    }
    swprintf(g_gpu.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\recent.ini", base);
    // Oldest first, so the newest ends up in front.
    for (u32 n = WORKSPACE_RECENT_CAPACITY; n > 0; --n) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + n - 1);
        DWORD length = GetPrivateProfileStringW(L"Recent", key, L"", g_gpu.wide, WORKSPACE_PATH_CAPACITY,
                                                g_gpu.recent_file);
        if (length == 0 || length >= WORKSPACE_PATH_CAPACITY - 1) continue;
        ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
        recent_add(&g_gpu.recent, gpu_to_utf8(&g_gpu.ui_memory.temp, g_gpu.wide));
        arena_restore(mark);
    }
}

// ---------------------------------------------------------------------------
// Documents.

static void gpu_index_lines(GpuDocument* doc) {
    u32 line = 0;
    doc->line_starts[line++] = 0;
    for (u32 i = 0; i < doc->length && line <= GPU_DOCUMENT_LINES; ++i) {
        if (doc->text[i] == '\n') doc->line_starts[line++] = i + 1;
    }
    doc->line_count = line;
    doc->line_starts[line] = doc->length + 1;   // as if the text ended with a line break
}

static u32 gpu_count_lines(String text) {
    u32 lines = 1;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') ++lines;
    }
    return lines;
}

static GpuDocument* gpu_active_document(void) {
    if (g_gpu.active_tab < 0 || (u32)g_gpu.active_tab >= g_gpu.tab_count) return 0;
    return &g_gpu.documents[g_gpu.tabs[g_gpu.active_tab]];
}

// The document shown in the document area: the active tab, else the welcome
// page when no solution is open.
static GpuDocument* gpu_shown_document(void) {
    GpuDocument* doc = gpu_active_document();
    if (doc) return doc;
    if (g_gpu.workspace.state == WORKSPACE_EMPTY) return &g_gpu.welcome;
    return 0;
}

static void gpu_activate_tab(s32 tab) {
    g_gpu.active_tab = tab;
    GpuDocument* doc = gpu_active_document();
    if (doc) doc->last_used = ++g_gpu.document_clock;
    gpu_dirty();
}

static void gpu_close_tab(u32 tab) {
    if (tab >= g_gpu.tab_count) return;
    GpuDocument* doc = &g_gpu.documents[g_gpu.tabs[tab]];
    doc->used = 0;
    for (u32 i = tab; i + 1 < g_gpu.tab_count; ++i) g_gpu.tabs[i] = g_gpu.tabs[i + 1];
    --g_gpu.tab_count;
    if (g_gpu.active_tab == (s32)tab) {
        // The next tab takes its place, or the one before the last.
        s32 next = (s32)MIN(tab, g_gpu.tab_count ? g_gpu.tab_count - 1 : 0u);
        g_gpu.active_tab = g_gpu.tab_count ? next : -1;
    } else if (g_gpu.active_tab > (s32)tab) {
        --g_gpu.active_tab;
    }
    gpu_dirty();
}

static void gpu_close_all_tabs(void) {
    while (g_gpu.tab_count) gpu_close_tab(g_gpu.tab_count - 1);
    g_gpu.active_tab = -1;
}

// A free document slot, closing the least recently used tab when all are
// taken.
static u32 gpu_free_slot(void) {
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        if (!g_gpu.documents[i].used) return i;
    }
    u32 oldest = 0;
    for (u32 t = 1; t < g_gpu.tab_count; ++t) {
        if (g_gpu.documents[g_gpu.tabs[t]].last_used < g_gpu.documents[g_gpu.tabs[oldest]].last_used) oldest = t;
    }
    u32 slot = g_gpu.tabs[oldest];
    gpu_close_tab(oldest);
    return slot;
}

static u32 gpu_file_icon(String path) {
    // The icon table belongs to the loader while it runs.
    if (g_gpu.workspace.thread_running) return g_gpu.icons.stock[WIN32_ICON_FILE];
    return win32_icons_file(&g_gpu.icons, path, 1);
}

// Opens `text` (copied) in a new tab named `path`.
static b32 gpu_open_text(String path, u32 node, String text, const char** error) {
    *error = 0;
    if (text.len > GPU_DOCUMENT_BYTES || gpu_count_lines(text) > GPU_DOCUMENT_LINES) {
        *error = "File is too large to open here.";
        return 0;
    }
    u32 slot = gpu_free_slot();
    GpuDocument* doc = &g_gpu.documents[slot];
    memcpy(doc->text, text.data, text.len);
    doc->length = text.len;
    u32 path_len = MIN(path.len, (u32)GPU_DOCUMENT_PATH - 1);
    memcpy(doc->path, path.data, path_len);
    doc->path[path_len] = 0;
    doc->node = node;
    doc->scroll = 0.0f;
    doc->mark_line = 0;
    doc->icon = gpu_file_icon(path);
    gpu_index_lines(doc);
    doc->used = 1;
    g_gpu.tabs[g_gpu.tab_count++] = slot;
    gpu_activate_tab((s32)g_gpu.tab_count - 1);
    return 1;
}

// Opens a file in a tab (or activates the tab already showing it).
static b32 gpu_open_file(String path, u32 node, const char** error) {
    *error = 0;
    for (u32 t = 0; t < g_gpu.tab_count; ++t) {
        GpuDocument* doc = &g_gpu.documents[g_gpu.tabs[t]];
        if ((node != INVALID_INDEX && doc->node == node) || str_cstr(doc->path) == path) {
            gpu_activate_tab((s32)t);
            return 1;
        }
    }
    if (path.len >= GPU_DOCUMENT_PATH) {
        *error = "The path of this file is too long.";
        return 0;
    }
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String text;
    b32 ok = workspace_read_text(temp, &g_gpu.ui_memory.scratch, path, GPU_DOCUMENT_BYTES, &text, error) &&
             gpu_open_text(path, node, text, error);
    arena_restore(mark);
    return ok;
}

// Opens a file chosen outside the solution (dialog, drop, command line).
static void gpu_open_file_path(String path) {
    const char* error = 0;
    if (gpu_open_file(path, INVALID_INDEX, &error)) return;
    char first[160];
    snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
    gpu_show_error(first, path);
}

// ---------------------------------------------------------------------------
// Solution Explorer.

static void gpu_set_details(u32 node, const char* error) {
    g_gpu.details_node = node;
    g_gpu.details_error = error;
    g_gpu.details_scroll = 0.0f;
    ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
    String text = workspace_details(&g_gpu.workspace, &g_gpu.ui_memory.temp, node);
    g_gpu.details_length = MIN(text.len, (u32)GPU_DETAILS_BYTES);
    memcpy(g_gpu.details, text.data, g_gpu.details_length);
    arena_restore(mark);
    gpu_dirty();
}

// Shows a node: text files open in a tab, anything else shows its details.
static void gpu_select_node(u32 node) {
    Workspace* ws = &g_gpu.workspace;
    g_gpu.selected_node = node;
    if (!workspace_ready(ws) || node >= ws->tree.count) return;
    TreeNode* n = &ws->tree.nodes[node];
    if (n->kind == NODE_FILE || n->kind == NODE_SOLUTION_FILE) {
        String path = tree_node_path(&ws->tree, &ws->sol, node);
        if (workspace_is_text_file(path)) {
            const char* error = 0;
            if (gpu_open_file(path, node, &error)) return;
            g_gpu.active_tab = -1;
            gpu_set_details(node, error);
            return;
        }
    }
    g_gpu.active_tab = -1;
    gpu_set_details(node, 0);
}

// Keeps the tree's selected row on the selected node after rows changed.
static void gpu_sync_tree_selection(void) {
    g_gpu.tree.selected = explorer_row(&g_gpu.workspace.explorer, g_gpu.selected_node);
    gpu_dirty();
}

static u32 gpu_node_icon(u32 node, b32 expanded) {
    Workspace* ws = &g_gpu.workspace;
    const TreeNode* n = &ws->tree.nodes[node];
    const u32* stock = g_gpu.icons.stock;
    switch (n->kind) {
    case NODE_SOLUTION: return stock[WIN32_ICON_SOLUTION];
    case NODE_SOLUTION_FOLDER:
    case NODE_FOLDER:
    case NODE_GROUP: return stock[expanded ? WIN32_ICON_FOLDER_OPEN : WIN32_ICON_FOLDER];
    case NODE_PROJECT: return stock[WIN32_ICON_PROJECT];
    case NODE_PROJECT_UNAVAILABLE:
    case NODE_DIAGNOSTIC: return stock[WIN32_ICON_WARNING];
    case NODE_REFERENCE: return stock[WIN32_ICON_REFERENCE];
    case NODE_SOLUTION_FILE:
    case NODE_FILE: return win32_icons_file(&g_gpu.icons, n->label, 0);
    default: return stock[WIN32_ICON_INFO];
    }
}

static void gpu_tree_row(void* user, u32 row, UiTreeRow* out) {
    (void)user;
    Explorer* e = &g_gpu.workspace.explorer;
    u32 node = e->rows[row];
    const TreeNode* n = &g_gpu.workspace.tree.nodes[node];
    b32 expanded = e->expanded[node] != 0;
    out->label = n->label;
    out->depth = e->depths[row];
    out->flags = 0;
    if (n->child_count) out->flags |= UI_TREE_HAS_CHILDREN;
    if (expanded) out->flags |= UI_TREE_EXPANDED;
    if (n->kind == NODE_PROJECT_UNAVAILABLE) out->flags |= UI_TREE_DIM;
    out->icon = win32_icons_image(&g_gpu.icons, gpu_node_icon(node, expanded), &g_gpu.atlas,
                                  (u32)g_gpu.ui.m.icon_size);
}

static void gpu_workspace_loaded(void) {
    Workspace* ws = &g_gpu.workspace;
    if (ws->state == WORKSPACE_READY) {
        recent_add(&g_gpu.recent, str_cstr(ws->path));
        gpu_recent_save();
        ui_tree_view_init(&g_gpu.tree);
        g_gpu.tree.selected = 0;
        g_gpu.selected_node = 0;
        gpu_set_details(0, 0);
        g_gpu.active_tab = -1;
        ui_set_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("explorer")));
        if (g_gpu.window.hwnd && !g_gpu.index_timer) {
            g_gpu.index_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_INDEX, GPU_INDEX_TIMER_MS, 0) != 0;
        }
    } else if (ws->state == WORKSPACE_FAILED) {
        gpu_show_error("Unable to open solution:\n", str_cstr(ws->path));
    }
    gpu_dirty();
}

static void gpu_poll_workspace(void) {
    if (workspace_poll(&g_gpu.workspace) && g_gpu.workspace.state != WORKSPACE_LOADING) gpu_workspace_loaded();
}

static void gpu_close_finder(void);

static void gpu_open_solution(String path) {
    gpu_close_finder();
    finder_reset(&g_gpu.finder);
    gpu_close_all_tabs();
    g_gpu.selected_node = INVALID_INDEX;
    g_gpu.details_node = INVALID_INDEX;
    if (!workspace_open(&g_gpu.workspace, path)) gpu_show_error("Unable to open solution:\n", path);
    gpu_dirty();
}

static b32 gpu_is_solution_path(String path) {
    String ext = path_extension(path);
    return str_eq_nocase(ext, STR(".sln")) || str_eq_nocase(ext, STR(".slnx"));
}

// Opens a path given by the user: solutions load, other files open in tabs.
static void gpu_open_path(const wchar_t* path) {
    ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
    String utf8 = gpu_to_utf8(&g_gpu.ui_memory.temp, path);
    String absolute = utf8.len ? platform_absolute_path(&g_gpu.ui_memory.temp, &g_gpu.ui_memory.scratch, utf8) : utf8;
    if (absolute.len) {
        if (gpu_is_solution_path(absolute)) gpu_open_solution(absolute);
        else gpu_open_file_path(absolute);
    }
    arena_restore(mark);
}

static void gpu_workspace_worker(Workspace* ws, void* user) {
    (void)user;
    win32_icons_add_solution(&g_gpu.icons, &ws->sol);
}

static void gpu_workspace_notify(Workspace* ws, void* user) {
    (void)ws;
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_WORKSPACE, 0, 0);
}

// ---------------------------------------------------------------------------
// Finder.

static UiId gpu_finder_field_id(void) {
    return ui_id(&g_gpu.ui, STR("finder field"));
}

static void gpu_finder_post(void) {
    finder_query(&g_gpu.finder, &g_gpu.search, g_gpu.finder.mode, ui_text_field_string(&g_gpu.finder_field),
                 workspace_ready(&g_gpu.workspace));
    ui_list_view_init(&g_gpu.finder_list);
    gpu_dirty();
}

// Shows the finder in `mode`. `text` (may be null) replaces the query; a
// mode switch without text clears it; reopening keeps it, selected.
static void gpu_show_finder(u32 mode, const char* text) {
    if (!g_gpu.search_ready) return;
    b32 switched = g_gpu.finder.mode != mode;
    if (!g_gpu.finder_open) g_gpu.finder_return = g_gpu.ui.focus;
    g_gpu.finder_open = 1;
    g_gpu.finder.mode = mode;
    if (text) ui_text_field_set(&g_gpu.finder_field, str_cstr(text));
    else if (switched) ui_text_field_set(&g_gpu.finder_field, STR(""));
    else ui_text_field_set(&g_gpu.finder_field, ui_text_field_string(&g_gpu.finder_field));
    ui_set_focus(&g_gpu.ui, gpu_finder_field_id());
    gpu_finder_post();
    if (g_gpu.window.hwnd && !g_gpu.finder_timer) {
        g_gpu.finder_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_FINDER, GPU_FINDER_TIMER_MS, 0) != 0;
    }
}

static void gpu_close_finder(void) {
    if (!g_gpu.finder_open) return;
    g_gpu.finder_open = 0;
    if (ui_has_focus(&g_gpu.ui, gpu_finder_field_id())) ui_set_focus(&g_gpu.ui, g_gpu.finder_return);
    if (g_gpu.finder_timer && g_gpu.window.hwnd) KillTimer(g_gpu.window.hwnd, GPU_TIMER_FINDER);
    g_gpu.finder_timer = 0;
    gpu_dirty();
}

// Byte offset on `line` (UTF-8) of a UTF-16 column.
static u32 gpu_utf16_to_byte(String line, u32 column) {
    u32 units = 0;
    u32 i = 0;
    while (i < line.len && units < column) {
        u8 c = (u8)line.data[i];
        u32 length = c < 0x80 ? 1u : c < 0xE0 ? 2u : c < 0xF0 ? 3u : 4u;
        units += length == 4 ? 2u : 1u;
        i = MIN(i + length, line.len);
    }
    return i;
}

// Selects a result's file in the tree, opens it and shows the match.
static void gpu_open_target(const FinderTarget* target) {
    Workspace* ws = &g_gpu.workspace;
    if (!workspace_ready(ws) || target->node >= ws->tree.count) return;
    u32 row = explorer_reveal(&ws->explorer, target->node);
    g_gpu.tree.selected = row;
    g_gpu.tree.reveal = row;
    gpu_select_node(target->node);
    GpuDocument* doc = gpu_active_document();
    if (doc && doc->node == target->node && target->line) {
        u32 line = MIN(target->line, doc->line_count);
        // The match shows a few lines below the top.
        doc->scroll = (f32)(line > 6 ? line - 6 : 0);
        u32 start = doc->line_starts[line - 1];
        u32 end = doc->line_starts[line] - 1;
        String text = str_make(doc->text + start, end - start);
        doc->mark_line = line;
        doc->mark_start = gpu_utf16_to_byte(text, target->column);
        String rest = str_make(text.data + doc->mark_start, text.len - doc->mark_start);
        doc->mark_end = doc->mark_start + gpu_utf16_to_byte(rest, target->length);
        g_gpu.finder_return = ui_id(&g_gpu.ui, STR("document"));
    } else {
        g_gpu.finder_return = ui_id(&g_gpu.ui, STR("explorer"));
    }
    gpu_dirty();
}

static String gpu_finder_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    return finder_cell(&g_gpu.finder, &g_gpu.search, row, column, buffer, capacity);
}

static void gpu_finder(Ui* ui, UiRect screen) {
    if (!g_gpu.finder_open) return;
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    Finder* f = &g_gpu.finder;
    b32 loaded = workspace_ready(&g_gpu.workspace);
    // A press outside closes it; the press still reaches what is there.
    if (input->buttons_pressed && ui_width(g_gpu.finder_rect) > 0.0f &&
        !ui_contains(g_gpu.finder_rect, input->mouse_x, input->mouse_y)) {
        gpu_close_finder();
        return;
    }
    if (!loaded) finder_reset(f);
    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    f32 pad = m->padding;
    f32 w = MIN(floorf(1100.0f * m->scale), ui_width(screen) - 4.0f * pad);
    f32 top = screen.y0 + m->title_height + floorf(24.0f * m->scale);
    f32 h = MIN(floorf(640.0f * m->scale), screen.y1 - top - 2.0f * pad);
    f32 x = floorf(screen.x0 + (ui_width(screen) - w) * 0.5f);
    UiRect box = ui_rect(x, top, x + w, top + MAX(h, 0.0f));
    g_gpu.finder_rect = box;
    ui_register_hit(ui, ui_id(ui, STR("finder")), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->popup);

    UiRect caption = ui_cut_top(&inner, m->tab_height);
    UiRect close = ui_cut_right(&caption, m->tab_height);
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("finder close")), close, 0);
    if (close_resp.hovered) ui_fill(ui, close, c->hover);
    ui_icon(ui, close, UI_ICON_CLOSE, c->text);
    ui_cut_left(&caption, pad);
    ui_text(ui, UI_FONT_UI, caption, str_cstr(finder_title(f->mode)), c->text, UI_ALIGN_LEFT);
    UiRect body = ui_shrink(inner, pad);
    body.y0 = inner.y0;
    UiRect field = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, pad * 0.5f);
    UiRect status = ui_cut_bottom(&body, m->row_height);

    if (loaded && finder_poll(f, &g_gpu.search)) {
        g_gpu.finder_list.selected = f->selected;
        g_gpu.finder_list.reveal = f->selected;
    }
    u32 result = ui_text_field(ui, gpu_finder_field_id(), field, &g_gpu.finder_field,
                               str_cstr(finder_placeholder(f->mode)));
    if (result & UI_TEXT_CHANGED) gpu_finder_post();
    // The field keeps the keyboard; arrows and pages move through the results.
    if (ui_has_focus(ui, gpu_finder_field_id())) {
        s32 page = (s32)g_gpu.finder_list.page_rows;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(&g_gpu.finder_list, 1, f->count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(&g_gpu.finder_list, -1, f->count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(&g_gpu.finder_list, page, f->count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(&g_gpu.finder_list, -page, f->count);
    }
    UiListColumn columns[FINDER_COLUMNS];
    b32 located = f->mode == SEARCH_FIND_ALL || f->mode == SEARCH_REFERENCES;
    const f32 weights[3][FINDER_COLUMNS] = { { 28.0f, 20.0f, 52.0f }, { 38.0f, 18.0f, 44.0f }, { 20.0f, 35.0f, 45.0f } };
    const f32* weight = located ? weights[2] : f->mode == SEARCH_FILES ? weights[0] : weights[1];
    for (u32 i = 0; i < FINDER_COLUMNS; ++i) {
        columns[i].title = finder_column_title(f->mode, i);
        columns[i].weight = weight[i];
    }
    UiListResult list;
    ui_list_view(ui, ui_id(ui, STR("finder list")), body, &g_gpu.finder_list, f->count, columns, FINDER_COLUMNS,
                 gpu_finder_cell, 0, 0, &list);
    f->selected = g_gpu.finder_list.selected;
    char text[256];
    u32 length = finder_status(f, &g_gpu.search, loaded, g_gpu.workspace.state == WORKSPACE_LOADING, text,
                               sizeof(text));
    ui_text(ui, UI_FONT_UI, status, str_make(text, length), c->text_dim, UI_ALIGN_LEFT);
    ui_set_layer(ui, previous_layer);

    u32 open = INVALID_INDEX;
    if (list.activated != INVALID_INDEX) open = list.activated;
    else if ((result & UI_TEXT_SUBMITTED) && f->selected != INVALID_INDEX) open = f->selected;
    if (open != INVALID_INDEX) {
        FinderTarget target;
        if (finder_target(f, &g_gpu.search, open, &target)) {
            // The target decides where the keyboard goes once the finder closes.
            gpu_open_target(&target);
            gpu_close_finder();
        }
    } else if ((result & UI_TEXT_CANCELLED) || close_resp.clicked) {
        gpu_close_finder();
    }
}

static b32 gpu_is_ident(char c) {
    u8 b = (u8)c;
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_' || b >= 0x80;
}

// The identifier at a point of a document line, copied into context_word.
static void gpu_identifier_at(Ui* ui, GpuDocument* doc, u32 line, f32 x) {
    g_gpu.context_word[0] = 0;
    if (line >= doc->line_count) return;
    u32 start = doc->line_starts[line];
    u32 end = doc->line_starts[line + 1] - 1;
    String text = str_make(doc->text + start, end - start);
    u32 at = ui_text_hit(ui, UI_FONT_CODE, text, x);
    // Clicking right after a word still means that word.
    if ((at >= text.len || !gpu_is_ident(text.data[at])) && at > 0 && gpu_is_ident(text.data[at - 1])) --at;
    if (at >= text.len || !gpu_is_ident(text.data[at])) return;
    u32 a = at, b = at;
    while (a > 0 && gpu_is_ident(text.data[a - 1])) --a;
    while (b < text.len && gpu_is_ident(text.data[b])) ++b;
    if ((text.data[a] >= '0' && text.data[a] <= '9') || b - a > SEARCH_MAX_QUERY) return;
    memcpy(g_gpu.context_word, text.data + a, b - a);
    g_gpu.context_word[b - a] = 0;
}

// ---------------------------------------------------------------------------
// Antivirus exclusion. Microsoft Defender scans every file the indexer opens;
// on a large solution that can cost more CPU than indexing itself. When a
// finished index run shows that (exclusion_worth_offering), the IDE offers
// once per solution to exclude the solution's source folders; File >
// Exclude Solution Folders from Defender offers it on demand. PowerShell's
// Add-MpPreference adds the exclusion, run elevated, so Windows asks for
// administrator approval. Declined offers are remembered next to the recent
// solutions, as the native IDE does.

// INI keys cannot hold arbitrary paths; a hash of the folded path can.
static void gpu_defender_key(wchar_t* key, u32 capacity) {
    u64 hash = 1469598103934665603ull;
    for (const char* c = g_gpu.workspace.path; *c; ++c) {
        char folded = *c >= 'A' && *c <= 'Z' ? (char)(*c + ('a' - 'A')) : *c == '/' ? '\\' : *c;
        hash = (hash ^ (u8)folded) * 1099511628211ull;
    }
    swprintf(key, capacity, L"%016llx", (unsigned long long)hash);
}

static b32 gpu_defender_declined(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return 0;
    wchar_t key[32], value[16];
    gpu_defender_key(key, ARRAY_COUNT(key));
    return GetPrivateProfileStringW(GPU_DEFENDER_SECTION, key, L"", value, ARRAY_COUNT(value), g_gpu.recent_file) != 0;
}

static void gpu_defender_decline(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return;
    wchar_t key[32];
    gpu_defender_key(key, ARRAY_COUNT(key));
    WritePrivateProfileStringW(GPU_DEFENDER_SECTION, key, L"declined", g_gpu.recent_file);
}

// Folders that must never be excluded, nor any folder containing them.
static u32 gpu_defender_protected(Arena* arena, String* out, u32 capacity) {
    static const wchar_t* const variables[] = {
        L"USERPROFILE", L"SystemRoot", L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432",
        L"ProgramData", L"PUBLIC", L"TEMP", L"OneDrive",
    };
    static const wchar_t* const profile_folders[] = { L"Desktop", L"Documents", L"Downloads", L"OneDrive" };
    wchar_t path[1024];
    u32 count = 0;
    for (u32 i = 0; i < ARRAY_COUNT(variables) && count < capacity; ++i) {
        DWORD len = GetEnvironmentVariableW(variables[i], path, ARRAY_COUNT(path));
        if (len == 0 || len >= ARRAY_COUNT(path)) continue;
        String dir = gpu_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", path, ARRAY_COUNT(path));
    if (len == 0 || len + 16 >= ARRAY_COUNT(path)) return count;
    for (u32 i = 0; i < ARRAY_COUNT(profile_folders) && count < capacity; ++i) {
        swprintf(path + len, ARRAY_COUNT(path) - len, L"\\%ls", profile_folders[i]);
        String dir = gpu_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    return count;
}

// The folders holding the solution's source files (exclusions.h). The roots
// point into the index, the solution path and `arena`.
static void gpu_defender_roots(Arena* arena, ExclusionRoots* roots) {
    String* protected_dirs = ARENA_PUSH_ARRAY_NOZERO(arena, String, 16);
    u32 protected_count = protected_dirs ? gpu_defender_protected(arena, protected_dirs, 16) : 0;
    exclusion_roots_begin(roots, path_directory(str_cstr(g_gpu.workspace.path)), protected_dirs, protected_count);
    SearchIndex* x = &g_gpu.search;
    for (u32 f = 0; f < x->file_count; ++f) {
        if (x->file_lang[f] != SOURCE_NONE) exclusion_roots_add_file(roots, search_file_path(x, f));
    }
    exclusion_roots_finish(roots);
}

static void gpu_defender_append(u32* length, const char* text) {
    int n = snprintf(g_gpu.defender_text + *length, GPU_DEFENDER_BYTES - *length, "%s", text);
    if (n > 0) *length = MIN(*length + (u32)n, (u32)GPU_DEFENDER_BYTES - 1);
}

// Offers the exclusion: unprompted with the evidence of the index run that
// warranted it, or on request (evidence = 0).
static void gpu_defender_offer(const ExclusionEvidence* evidence) {
    if (!workspace_ready(&g_gpu.workspace) || !g_gpu.search_ready) return;
    if (g_gpu.defender_process) {
        gpu_show_error("Microsoft Defender exclusions are already being added.", STR(""));
        return;
    }
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    gpu_defender_roots(temp, &roots);
    if (!roots.count) {
        if (!evidence) {
            gpu_show_error("The solution's files are only in folders that should not be excluded (such as your user "
                           "profile, Downloads or Program Files), so no folders can be suggested.",
                           STR(""));
        }
        arena_restore(mark);
        return;
    }
    u32 length = 0;
    g_gpu.defender_text[0] = 0;
    if (evidence) {
        char line[512];
        snprintf(line, sizeof(line),
                 "Microsoft Defender used %.1f s of CPU time scanning files while Jooballin IDE indexed %u source "
                 "files (the IDE itself used %.1f s).\n\n",
                 (f64)evidence->antimalware_ms / 1000.0, evidence->files_parsed, (f64)evidence->process_ms / 1000.0);
        gpu_defender_append(&length, line);
    }
    gpu_defender_append(&length, "Excluding these folders from real-time scanning usually makes indexing (and "
                                 "building) much faster:\n\n");
    for (u32 i = 0; i < roots.count; ++i) {
        char line[1100];
        snprintf(line, sizeof(line), "    %.*s\n", (int)MIN(roots.roots[i].len, 1000u), roots.roots[i].data);
        gpu_defender_append(&length, line);
    }
    gpu_defender_append(&length, "\nFiles in excluded folders are no longer scanned for malware, so only exclude "
                                 "folders whose contents you trust. Windows will ask for administrator permission."
                                 "\n\nExclude these folders now?");
    if (evidence) {
        gpu_defender_append(&length, "\n\n(No stops asking for this solution. File > Exclude Solution Folders from "
                                     "Defender offers this again at any time.)");
    }
    arena_restore(mark);
    g_gpu.defender_open = 1;
    g_gpu.defender_unprompted = evidence != 0;
    gpu_dirty();
}

// Appends a UTF-8 path as a PowerShell single-quoted string. Doubling is the
// only escape such a string has; it applies to the typographic single quotes
// PowerShell also accepts as delimiters.
static b32 gpu_defender_quoted(wchar_t* out, u32 capacity, u32* len, String path) {
    wchar_t wide[1024];
    int n = path.len ? MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, wide, (int)ARRAY_COUNT(wide)) : 0;
    if (n <= 0) return 0;
    if (*len + 2 * (u32)n + 3 >= capacity) return 0;
    out[(*len)++] = L'\'';
    for (int i = 0; i < n; ++i) {
        wchar_t c = wide[i];
        if (c == L'\'' || c == 0x2018 || c == 0x2019 || c == 0x201A || c == 0x201B) out[(*len)++] = c;
        out[(*len)++] = c;
    }
    out[(*len)++] = L'\'';
    out[*len] = 0;
    return 1;
}

static b32 gpu_defender_wide(wchar_t* out, u32 capacity, u32* len, const wchar_t* text) {
    u32 n = (u32)wcslen(text);
    if (*len + n >= capacity) return 0;
    memcpy(out + *len, text, (n + 1) * sizeof(wchar_t));
    *len += n;
    return 1;
}

static void gpu_defender_exclude(void) {
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    gpu_defender_roots(temp, &roots);
    const u32 capacity = GPU_DEFENDER_BYTES;
    wchar_t* params = ARENA_PUSH_ARRAY_NOZERO(temp, wchar_t, capacity);
    u32 len = 0;
    b32 ok = params != 0 && roots.count != 0 &&
             gpu_defender_wide(params, capacity, &len,
                               L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command \"try { "
                               L"Add-MpPreference -ExclusionPath ");
    for (u32 i = 0; ok && i < roots.count; ++i) {
        ok = (i == 0 || gpu_defender_wide(params, capacity, &len, L",")) &&
             gpu_defender_quoted(params, capacity, &len, roots.roots[i]);
    }
    ok = ok && gpu_defender_wide(params, capacity, &len, L" -ErrorAction Stop; exit 0 } catch { exit 1 }\"");
    if (!ok) {
        arena_restore(mark);
        gpu_show_error("The folder paths are too long to pass to Microsoft Defender.", STR(""));
        return;
    }
    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = g_gpu.window.hwnd;
    info.lpVerb = L"runas";
    info.lpFile = L"powershell.exe";
    info.lpParameters = params;
    info.nShow = SW_HIDE;
    b32 started = ShellExecuteExW(&info) && info.hProcess;
    DWORD error = started ? 0 : GetLastError();
    arena_restore(mark);
    if (started) {
        g_gpu.defender_process = info.hProcess;
        if (g_gpu.window.hwnd && !g_gpu.index_timer) {
            g_gpu.index_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_INDEX, GPU_INDEX_TIMER_MS, 0) != 0;
        }
    } else if (error != ERROR_CANCELLED) {   // declining the elevation prompt is an answer, not an error
        gpu_show_error("Unable to start PowerShell to add the Microsoft Defender exclusions.", STR(""));
    }
}

// Reports the outcome of the elevated PowerShell once it exits.
static void gpu_defender_poll(void) {
    if (!g_gpu.defender_process || WaitForSingleObject(g_gpu.defender_process, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    if (!GetExitCodeProcess(g_gpu.defender_process, &code)) code = 1;
    CloseHandle(g_gpu.defender_process);
    g_gpu.defender_process = 0;
    if (code == 0) {
        gpu_show_error("The folders were excluded from Microsoft Defender real-time scanning.\n\nUse File > Rebuild "
                       "Symbol Index to index the solution again without scanning.",
                       STR(""));
    } else {
        gpu_show_error("Microsoft Defender did not accept the exclusions. Defender settings may be managed by your "
                       "organization; ask your administrator to exclude the solution folders.",
                       STR(""));
    }
}

// Judges a finished index run once and offers the exclusion when the
// antivirus scanner cost a lot.
static void gpu_defender_check_index(void) {
    ExclusionEvidence evidence;
    if (!workspace_take_index_evidence(&g_gpu.workspace, &g_gpu.ui_memory.temp, &evidence)) return;
    if (exclusion_worth_offering(&evidence) && !gpu_defender_declined()) gpu_defender_offer(&evidence);
}

// ---------------------------------------------------------------------------
// Commands.

static void gpu_zoom(f32 points) {
    f32 size = points;
    if (size < GPU_MIN_CODE_POINTS) size = GPU_MIN_CODE_POINTS;
    if (size > GPU_MAX_CODE_POINTS) size = GPU_MAX_CODE_POINTS;
    g_gpu.code_points = size;
    g_gpu.ui.font_points[UI_FONT_CODE] = size;
    gpu_dirty();
}

static void gpu_scroll_by(f32 lines) {
    GpuDocument* doc = gpu_shown_document();
    if (!doc) return;
    doc->scroll += lines;
    if (doc->scroll < 0.0f) doc->scroll = 0.0f;
    // The upper bound depends on the layout and is applied when drawing.
    if (doc->scroll > (f32)doc->line_count) doc->scroll = (f32)doc->line_count;
    gpu_dirty();
}

static b32 gpu_file_dialog(const wchar_t* title, const wchar_t* filter, wchar_t* path) {
    path[0] = 0;
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_gpu.window.hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = path;
    ofn.nMaxFile = WORKSPACE_PATH_CAPACITY;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&ofn) != 0;
}

static void gpu_execute(u32 command) {
    g_gpu.last_command = command;
    HWND hwnd = g_gpu.window.hwnd;
    Workspace* ws = &g_gpu.workspace;
    if (command >= GPU_CMD_RECENT_BASE && command < GPU_CMD_RECENT_BASE + WORKSPACE_RECENT_CAPACITY) {
        u32 index = command - GPU_CMD_RECENT_BASE;
        if (index < g_gpu.recent.count) {
            // The list changes when the solution loads; open a copy.
            ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
            String path = recent_get(&g_gpu.recent, index);
            char* copy = (char*)arena_push(&g_gpu.ui_memory.temp, (u64)path.len + 1, 1);
            if (copy) {
                memcpy(copy, path.data, path.len);
                copy[path.len] = 0;
                gpu_open_solution(str_make(copy, path.len));
            }
            arena_restore(mark);
        }
        gpu_dirty();
        return;
    }
    switch (command) {
    case GPU_CMD_OPEN_SOLUTION:
        if (gpu_file_dialog(L"Open Solution", L"Solution Files (*.sln;*.slnx)\0*.sln;*.slnx\0All Files (*.*)\0*.*\0",
                            g_gpu.wide)) {
            gpu_open_path(g_gpu.wide);
        }
        break;
    case GPU_CMD_OPEN_FILE:
        if (gpu_file_dialog(L"Open File", L"All Files (*.*)\0*.*\0", g_gpu.wide)) gpu_open_path(g_gpu.wide);
        break;
    case GPU_CMD_RELOAD:
    case GPU_CMD_REBUILD_INDEX:
        if (ws->path[0]) {
            gpu_close_finder();
            finder_reset(&g_gpu.finder);
            gpu_close_all_tabs();
            g_gpu.selected_node = INVALID_INDEX;
            g_gpu.details_node = INVALID_INDEX;
            workspace_reload(ws, command == GPU_CMD_REBUILD_INDEX);
        }
        break;
    case GPU_CMD_CLOSE_SOLUTION:
        gpu_close_finder();
        finder_reset(&g_gpu.finder);
        gpu_close_all_tabs();
        workspace_close(ws);
        g_gpu.selected_node = INVALID_INDEX;
        g_gpu.details_node = INVALID_INDEX;
        break;
    case GPU_CMD_CLOSE_TAB:
        if (g_gpu.active_tab >= 0) gpu_close_tab((u32)g_gpu.active_tab);
        break;
    case GPU_CMD_EXPAND_ALL:
        if (workspace_ready(ws)) {
            explorer_expand_all(&ws->explorer);
            gpu_sync_tree_selection();
        }
        break;
    case GPU_CMD_COLLAPSE_ALL:
        if (workspace_ready(ws)) {
            explorer_collapse_all(&ws->explorer);
            if (explorer_row(&ws->explorer, g_gpu.selected_node) == INVALID_INDEX) g_gpu.selected_node = 0;
            gpu_sync_tree_selection();
            g_gpu.tree.reveal = g_gpu.tree.selected;
        }
        break;
    case GPU_CMD_OPEN_SELECTED:
        if (workspace_ready(ws) && g_gpu.selected_node != INVALID_INDEX) gpu_select_node(g_gpu.selected_node);
        break;
    case GPU_CMD_EXIT:
    case GPU_CMD_CLOSE:
        if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        break;
    case GPU_CMD_ZOOM_IN: gpu_zoom(g_gpu.code_points + 1.0f); break;
    case GPU_CMD_ZOOM_OUT: gpu_zoom(g_gpu.code_points - 1.0f); break;
    case GPU_CMD_ZOOM_RESET: gpu_zoom(10.0f); break;
    case GPU_CMD_GO_TOP: gpu_scroll_by(-(f32)GPU_DOCUMENT_LINES); break;
    case GPU_CMD_GO_BOTTOM: gpu_scroll_by((f32)GPU_DOCUMENT_LINES); break;
    case GPU_CMD_DARK_MODE: ui_set_theme(&g_gpu.ui, !g_gpu.ui.light); break;
    case GPU_CMD_STATISTICS: g_gpu.show_statistics = !g_gpu.show_statistics; break;
    case GPU_CMD_ABOUT: g_gpu.about_open = 1; break;
    case GPU_CMD_OPEN_ANY_FILE: gpu_show_finder(SEARCH_FILES, 0); break;
    case GPU_CMD_GOTO_SYMBOL: gpu_show_finder(SEARCH_SYMBOLS, 0); break;
    case GPU_CMD_FIND_IN_FILES: gpu_show_finder(SEARCH_FIND_ALL, 0); break;
    case GPU_CMD_FIND_REFERENCES: gpu_show_finder(SEARCH_REFERENCES, 0); break;
    case GPU_CMD_FIND_REFERENCES_AT:
        gpu_show_finder(SEARCH_REFERENCES, g_gpu.context_word[0] ? g_gpu.context_word : 0);
        break;
    case GPU_CMD_DEFENDER_EXCLUDE: gpu_defender_offer(0); break;
    case GPU_CMD_DEFENDER_RUN:
        if (workspace_ready(ws)) gpu_defender_exclude();
        break;
    case GPU_CMD_MINIMIZE: ShowWindow(hwnd, SW_MINIMIZE); break;
    case GPU_CMD_MAXIMIZE: ShowWindow(hwnd, SW_MAXIMIZE); break;
    case GPU_CMD_RESTORE: ShowWindow(hwnd, SW_RESTORE); break;
    default: break;
    }
    gpu_dirty();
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

// A panel's caption strip ("SOLUTION EXPLORER").
static void gpu_panel_caption(Ui* ui, UiRect* panel, const char* title) {
    UiRect caption = ui_cut_top(panel, ui->m.tab_height);
    ui_fill(ui, caption, ui->colors.panel);
    UiRect text = caption;
    ui_cut_left(&text, ui->m.padding);
    ui_text(ui, UI_FONT_UI, text, str_cstr(title), ui->colors.text_dim, UI_ALIGN_LEFT);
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
    snprintf(line, sizeof(line), "%u icons, image page %u x %u", g_gpu.icons.slot_count, g_gpu.atlas.image_width,
             g_gpu.atlas.image_height);
    gpu_panel_line(ui, &area, c->text_dim, line);

    gpu_panel_heading(ui, &area, "FONTS");
    gpu_panel_line(ui, &area, c->text, g_gpu.font_files[UI_FONT_UI]);
    snprintf(line, sizeof(line), "%s, %.0f pt", g_gpu.font_files[UI_FONT_CODE], (f64)g_gpu.code_points);
    gpu_panel_line(ui, &area, c->text, line);
    gpu_panel_line(ui, &area, c->text_dim,
                   g_gpu.font_loaded[UI_FONT_ICON] ? g_gpu.font_files[UI_FONT_ICON] : "(no symbol font)");
    ui_reset_clip(ui);
}

static const UiMenuItem g_document_context[] = {
    { STR("Find All &References"), STR("Alt+Shift+F"), GPU_CMD_FIND_REFERENCES_AT, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Zoom &In"), STR("Ctrl++"), GPU_CMD_ZOOM_IN, 0, 0, 0 },
    { STR("Zoom &Out"), STR("Ctrl+-"), GPU_CMD_ZOOM_OUT, 0, 0, 0 },
    { STR("&Reset Zoom"), STR("Ctrl+0"), GPU_CMD_ZOOM_RESET, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Go to &Top"), STR("Ctrl+Home"), GPU_CMD_GO_TOP, 0, 0, 0 },
    { STR("Go to &Bottom"), STR("Ctrl+End"), GPU_CMD_GO_BOTTOM, 0, 0, 0 },
};

static u32 gpu_document_view(Ui* ui, UiRect r, GpuDocument* doc) {
    const UiColors* c = &ui->colors;
    UiInput* input = &ui->vp->input;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 pad = ui->m.padding;
    f32 line_h = MAX(ceilf(code->line_height), 1.0f);
    UiId id = ui_id(ui, STR("document"));
    UiRect area = r;
    f32 visible = MAX(floorf((ui_height(r) - pad) / line_h), 1.0f);
    b32 needs_bar = (f32)doc->line_count > visible;
    UiRect bar = needs_bar ? ui_cut_right(&area, ui->m.scrollbar_width) : ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    UiResponse resp = ui_interact(ui, id, area, 0);
    if (resp.pressed || resp.right_clicked) ui_set_focus(ui, id);
    b32 focused = ui_has_focus(ui, id);

    // Ctrl + wheel over the view zooms; the wheel alone scrolls.
    if (input->wheel != 0.0f && (input->modifiers & UI_MOD_CTRL) && ui_mouse_over(ui, area)) {
        gpu_zoom(g_gpu.code_points + input->wheel);
        input->wheel = 0.0f;
    }
    f32 page = MAX(visible - 1.0f, 1.0f);
    if (focused) {
        if (ui_key(ui, UI_KEY_DOWN, 0)) gpu_scroll_by(1.0f);
        if (ui_key(ui, UI_KEY_UP, 0)) gpu_scroll_by(-1.0f);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) gpu_scroll_by(page);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) gpu_scroll_by(-page);
    }
    f32 max_scroll = MAX((f32)doc->line_count - visible, 0.0f);
    f32 scroll_px = doc->scroll * line_h;
    if (ui_wheel_scroll(ui, area, 3.0f * line_h, max_scroll * line_h, &scroll_px)) {
        doc->scroll = floorf(scroll_px / line_h + 0.5f);
    }
    if (needs_bar) {
        scroll_px = doc->scroll * line_h;
        if (ui_scrollbar(ui, ui_id(ui, STR("document bar")), bar, 0, (max_scroll + visible) * line_h,
                         visible * line_h, &scroll_px)) {
            doc->scroll = floorf(scroll_px / line_h + 0.5f);
        }
    }
    if (doc->scroll > max_scroll) doc->scroll = max_scroll;
    if (doc->scroll < 0.0f) doc->scroll = 0.0f;

    char digits[16];
    int digit_count = snprintf(digits, sizeof(digits), "%u", doc->line_count);
    f32 digit_w = ui_text_width(ui, UI_FONT_CODE, STR("0"));
    f32 gutter_w = gpu_round((f32)MAX(digit_count, 3) * digit_w + 2.0f * pad);
    ui_fill(ui, area, c->background);
    ui_set_clip(ui, area);
    u32 first = (u32)doc->scroll;
    f32 top = area.y0 + pad * 0.5f;
    for (u32 row = first; row < doc->line_count; ++row) {
        f32 line_top = top + (f32)(row - first) * line_h;
        if (line_top >= area.y1) break;
        UiRect line = ui_rect(area.x0, line_top, area.x1, line_top + line_h);
        char number[16];
        int number_length = snprintf(number, sizeof(number), "%u", row + 1);
        if (number_length > 0) {
            UiRect gutter = ui_rect(area.x0, line.y0, area.x0 + gutter_w - pad, line.y1);
            ui_text(ui, UI_FONT_CODE, gutter, str_make(number, (u32)number_length), c->text_dim, UI_ALIGN_RIGHT);
        }
        u32 start = doc->line_starts[row];
        u32 end = doc->line_starts[row + 1] - 1;
        if (end > start && doc->text[end - 1] == '\r') --end;
        UiRect text = ui_rect(area.x0 + gutter_w, line.y0, area.x1, line.y1);
        if (doc->mark_line == row + 1 && doc->mark_end <= end - start) {
            // The match a search result led to.
            f32 x0 = text.x0 + ui_text_width(ui, UI_FONT_CODE, str_make(doc->text + start, doc->mark_start));
            f32 x1 = text.x0 + ui_text_width(ui, UI_FONT_CODE, str_make(doc->text + start, doc->mark_end));
            if (x1 <= x0) x1 = text.x1;   // a whole line when no column is known
            ui_fill(ui, ui_snap(ui_rect(x0, line.y0, x1, line.y1)), c->selection);
        }
        ui_text(ui, UI_FONT_CODE, text, str_make(doc->text + start, end - start), c->text, UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);

    // Context menu (right click or the Menu key); it can look up the
    // identifier that was clicked.
    if (resp.right_clicked) {
        f32 row = floorf((input->mouse_y - top) / line_h);
        gpu_identifier_at(ui, doc, first + (u32)MAX(row, 0.0f), input->mouse_x - (area.x0 + gutter_w));
        ui_open_context_menu(ui, id, input->mouse_x, input->mouse_y, 0);
    }
    if (focused && ui_key(ui, UI_KEY_MENU, 0)) {
        g_gpu.context_word[0] = 0;
        ui_open_context_menu(ui, id, area.x0 + pad * 4.0f, area.y0 + pad * 4.0f, 1);
    }
    UiMenuItem items[ARRAY_COUNT(g_document_context)];
    memcpy(items, g_document_context, sizeof(items));
    if (!g_gpu.context_word[0] || !workspace_ready(&g_gpu.workspace)) items[0].flags = UI_MENU_DISABLED;
    return ui_context_menu(ui, id, items, ARRAY_COUNT(items));
}

// "Name: value" lines of the selected node, names in one column.
static void gpu_details_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->background);
    UiRect area = ui_shrink(r, ui->m.padding);
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height * 1.25f);
    String text = str_make(g_gpu.details, g_gpu.details_length);
    u32 lines = g_gpu.details_error ? 2u : 0u;
    f32 name_w = 0.0f;
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        u32 colon = str_find(str_make(text.data + i, end - i), STR(": "), 0);
        if (colon != INVALID_INDEX) name_w = MAX(name_w, ui_text_width(ui, UI_FONT_UI, str_make(text.data + i, colon)));
        ++lines;
        i = end + 1;
    }
    name_w += ui->m.padding * 2.0f;
    f32 content = (f32)lines * line_h;
    ui_wheel_scroll(ui, r, 3.0f * line_h, content - ui_height(area), &g_gpu.details_scroll);
    ui_set_clip(ui, r);
    f32 y = area.y0 - floorf(g_gpu.details_scroll);
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        String line = str_make(text.data + i, end - i);
        u32 colon = str_find(line, STR(": "), 0);
        UiRect row = ui_rect(area.x0, y, area.x1, y + line_h);
        if (y + line_h > r.y0 && y < r.y1) {
            if (colon != INVALID_INDEX) {
                ui_text(ui, UI_FONT_UI, row, str_make(line.data, colon), c->text_dim, UI_ALIGN_LEFT);
                ui_text(ui, UI_FONT_UI, ui_rect(row.x0 + name_w, row.y0, row.x1, row.y1),
                        str_make(line.data + colon + 2, line.len - colon - 2), c->text, UI_ALIGN_LEFT);
            } else {
                ui_text(ui, UI_FONT_UI, row, line, c->text, UI_ALIGN_LEFT);
            }
        }
        y += line_h;
        i = end + 1;
    }
    if (g_gpu.details_error) {
        y += line_h;
        ui_text(ui, UI_FONT_UI, ui_rect(area.x0, y, area.x1, y + line_h), str_cstr(g_gpu.details_error), c->text_dim,
                UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);
}

static const UiMenuItem g_explorer_context[] = {
    { STR("&Open"), STR("Enter"), GPU_CMD_OPEN_SELECTED, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Expand All"), STR(""), GPU_CMD_EXPAND_ALL, 0, 0, 0 },
    { STR("&Collapse All"), STR(""), GPU_CMD_COLLAPSE_ALL, 0, 0, 0 },
};

static u32 gpu_explorer(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    Workspace* ws = &g_gpu.workspace;
    ui_fill(ui, r, c->panel);
    gpu_panel_caption(ui, &r, "SOLUTION EXPLORER");
    if (!workspace_ready(ws)) {
        UiRect text = ui_shrink(r, ui->m.padding);
        text.y1 = text.y0 + ui->m.row_height;
        const char* message = ws->state == WORKSPACE_LOADING ? "Loading..." : "No solution open";
        ui_text(ui, UI_FONT_UI, text, str_cstr(message), c->text_dim, UI_ALIGN_LEFT);
        return 0;
    }
    UiId id = ui_id(ui, STR("explorer"));
    UiTreeResult result;
    ui_tree_view(ui, id, r, &g_gpu.tree, ws->explorer.row_count, gpu_tree_row, 0, &result);
    Explorer* e = &ws->explorer;
    if (result.selected != INVALID_INDEX) gpu_select_node(e->rows[result.selected]);
    if (result.toggled != INVALID_INDEX) {
        explorer_toggle(e, e->rows[result.toggled]);
        gpu_sync_tree_selection();
    }
    if (result.activated != INVALID_INDEX) {
        u32 node = e->rows[result.activated];
        if (ws->tree.nodes[node].child_count) {
            explorer_toggle(e, node);
            gpu_sync_tree_selection();
        } else {
            gpu_select_node(node);
        }
    }
    if (result.context != INVALID_INDEX) {
        ui_open_context_menu(ui, id, result.context_x, result.context_y, result.context_keyboard);
    }
    return ui_context_menu(ui, id, g_explorer_context, ARRAY_COUNT(g_explorer_context));
}

static u32 gpu_document_area(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    if (g_gpu.tab_count) {
        UiTab tabs[GPU_DOCUMENT_SLOTS];
        for (u32 t = 0; t < g_gpu.tab_count; ++t) {
            GpuDocument* doc = &g_gpu.documents[g_gpu.tabs[t]];
            tabs[t].label = path_file_name(str_cstr(doc->path));
            tabs[t].icon = win32_icons_image(&g_gpu.icons, doc->icon, &g_gpu.atlas, (u32)ui->m.icon_size);
            tabs[t].flags = 0;
        }
        b32 focused = ui_has_focus(ui, ui_id(ui, STR("document")));
        UiTabResult tab = ui_tab_bar(ui, ui_id(ui, STR("tabs")), ui_cut_top(&r, ui->m.tab_height), tabs,
                                     g_gpu.tab_count, g_gpu.active_tab, focused);
        if (tab.closed >= 0) {
            gpu_close_tab((u32)tab.closed);
        } else if (tab.clicked >= 0) {
            gpu_activate_tab(tab.clicked);
            ui_set_focus(ui, ui_id(ui, STR("document")));
        }
    }
    GpuDocument* doc = gpu_shown_document();
    if (doc) return gpu_document_view(ui, r, doc);
    if (workspace_ready(&g_gpu.workspace) && g_gpu.details_node != INVALID_INDEX) gpu_details_view(ui, r);
    else ui_fill(ui, r, c->background);
    return 0;
}

static void gpu_status(Ui* ui, UiRect r) {
    char left[GPU_STATUS_BYTES];
    u32 left_length = workspace_status(&g_gpu.workspace, left, sizeof(left));
    char right[160];
    u32 used = 0;
    if (workspace_ready(&g_gpu.workspace) && g_gpu.search_ready) {
        SearchProgress progress;
        search_progress(&g_gpu.search, &progress);
        int n = progress.state == SEARCH_STATE_INDEXING
                    ? snprintf(right, sizeof(right), "Indexing %u of %u files   ", progress.files_done,
                               progress.source_files)
                    : snprintf(right, sizeof(right), "%u symbols   ", progress.symbols);
        used = n > 0 ? MIN((u32)n, (u32)sizeof(right) - 1) : 0;
    }
    GpuDocument* doc = gpu_active_document();
    if (doc) {
        int n = snprintf(right + used, sizeof(right) - used, "Ln %u of %u", (u32)doc->scroll + 1, doc->line_count);
        if (n > 0) used = MIN(used + (u32)n, (u32)sizeof(right) - 1);
    }
    ui_status_bar(ui, r, str_make(left, left_length), str_make(right, used));
}

static void gpu_menu_item(UiMenuItem* item, String label, u32 command, u32 flags) {
    item->label = label;
    item->shortcut = STR("");
    item->command = command;
    item->flags = flags;
    item->children = 0;
    item->child_count = 0;
}

// Builds the whole window; returns the command chosen in this frame.
static u32 gpu_build_ui(Ui* ui, UiRect screen) {
    const UiMetrics* m = &ui->m;
    Workspace* ws = &g_gpu.workspace;
    u32 command = 0;
    u32 unless_loaded = workspace_ready(ws) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_solution = ws->path[0] ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_tab = g_gpu.active_tab >= 0 ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_search = g_gpu.search_ready ? 0u : (u32)UI_MENU_DISABLED;

    UiMenuItem recent_items[WORKSPACE_RECENT_CAPACITY];
    u32 recent_count = 0;
    for (u32 i = 0; i < g_gpu.recent.count; ++i) {
        gpu_menu_item(&recent_items[recent_count++], recent_get(&g_gpu.recent, i), GPU_CMD_RECENT_BASE + i, 0);
    }
    if (recent_count == 0) gpu_menu_item(&recent_items[recent_count++], STR("No Recent Solutions"), 0, UI_MENU_DISABLED);
    const UiMenuItem file_items[] = {
        { STR("&Open Solution..."), STR("Ctrl+O"), GPU_CMD_OPEN_SOLUTION, 0, 0, 0 },
        { STR("Open &File..."), STR(""), GPU_CMD_OPEN_FILE, 0, 0, 0 },
        { STR("Open &Recent"), STR(""), 0, 0, recent_items, recent_count },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Reload Solution"), STR("F5"), GPU_CMD_RELOAD, unless_solution, 0, 0 },
        { STR("Re&build Symbol Index"), STR(""), GPU_CMD_REBUILD_INDEX, unless_solution, 0, 0 },
        { STR("&Close Solution"), STR(""), GPU_CMD_CLOSE_SOLUTION, unless_solution, 0, 0 },
        { STR("Close &Tab"), STR("Ctrl+W"), GPU_CMD_CLOSE_TAB, unless_tab, 0, 0 },
        { STR("Exclude Solution Folders from &Defender..."), STR(""), GPU_CMD_DEFENDER_EXCLUDE, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Open &Any File..."), STR("Alt+Shift+O"), GPU_CMD_OPEN_ANY_FILE, unless_search, 0, 0 },
        { STR("Go To &Symbol..."), STR("Alt+Shift+S"), GPU_CMD_GOTO_SYMBOL, unless_search, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("E&xit"), STR("Alt+F4"), GPU_CMD_EXIT, 0, 0, 0 },
    };
    const UiMenuItem edit_items[] = {
        { STR("Find in &Files..."), STR("Ctrl+Shift+F"), GPU_CMD_FIND_IN_FILES, unless_search, 0, 0 },
        { STR("Find All &References"), STR("Alt+Shift+F"), GPU_CMD_FIND_REFERENCES, unless_search, 0, 0 },
    };
    const UiMenuItem view_items[] = {
        { STR("&Expand All"), STR(""), GPU_CMD_EXPAND_ALL, unless_loaded, 0, 0 },
        { STR("&Collapse All"), STR(""), GPU_CMD_COLLAPSE_ALL, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Zoom &In"), STR("Ctrl++"), GPU_CMD_ZOOM_IN, 0, 0, 0 },
        { STR("Zoom &Out"), STR("Ctrl+-"), GPU_CMD_ZOOM_OUT, 0, 0, 0 },
        { STR("&Reset Zoom"), STR("Ctrl+0"), GPU_CMD_ZOOM_RESET, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Renderer &Statistics"), STR(""), GPU_CMD_STATISTICS, g_gpu.show_statistics ? (u32)UI_MENU_CHECKED : 0u,
          0, 0 },
        { STR("&Dark Mode"), STR(""), GPU_CMD_DARK_MODE, ui->light ? 0u : (u32)UI_MENU_CHECKED, 0, 0 },
    };
    static const UiMenuItem help_items[] = {
        { STR("&About Jooballin IDE"), STR(""), GPU_CMD_ABOUT, 0, 0, 0 },
    };
    const UiMenu menus[] = {
        { STR("&File"), file_items, ARRAY_COUNT(file_items) },
        { STR("&Edit"), edit_items, ARRAY_COUNT(edit_items) },
        { STR("&View"), view_items, ARRAY_COUNT(view_items) },
        { STR("&Help"), help_items, ARRAY_COUNT(help_items) },
    };

    // The finder floats over everything (except menus) and takes the keys first.
    gpu_finder(ui, screen);

    UiRect rest = screen;
    UiRect title_bar = ui_cut_top(&rest, m->title_height);
    String name = ws->path[0] ? path_file_name(str_cstr(ws->path)) : STR("");
    GpuDocument* active = gpu_active_document();
    if (!name.len && active) name = path_file_name(str_cstr(active->path));
    char title[512];
    int title_length = name.len ? snprintf(title, sizeof(title), "%.*s - Jooballin IDE", (int)MIN(name.len, 400u),
                                           name.data)
                                : snprintf(title, sizeof(title), "Jooballin IDE");
    u32 menu_command = 0;
    u32 action = ui_title_bar(ui, title_bar, str_make(title, (u32)MAX(title_length, 0)), menus, ARRAY_COUNT(menus),
                              &menu_command);
    if (menu_command) command = menu_command;
    if (action == UI_CHROME_MINIMIZE) command = GPU_CMD_MINIMIZE;
    else if (action == UI_CHROME_MAXIMIZE) command = GPU_CMD_MAXIMIZE;
    else if (action == UI_CHROME_RESTORE) command = GPU_CMD_RESTORE;
    else if (action == UI_CHROME_CLOSE) command = GPU_CMD_CLOSE;

    gpu_status(ui, ui_cut_bottom(&rest, m->status_height));
    if (g_gpu.show_statistics) {
        UiRect stats = ui_cut_right(&rest, MIN(gpu_round(300.0f * m->scale), gpu_round(ui_width(screen) * 0.3f)));
        ui_fill(ui, ui_cut_left(&stats, m->border), ui->colors.border);
        gpu_stats_panel(ui, stats);
    }
    // Solution Explorer | splitter | documents.
    f32 min_w = gpu_round(120.0f * m->scale);
    f32 max_w = MAX(ui_width(rest) - gpu_round(200.0f * m->scale), min_w);
    f32 explorer_w = MIN(MAX(gpu_round(g_gpu.explorer_width * m->scale), min_w), max_w);
    UiRect explorer = ui_cut_left(&rest, explorer_w);
    f32 split = explorer.x1;
    if (ui_splitter(ui, ui_id(ui, STR("split")), ui_cut_left(&rest, m->splitter), 1, &split, explorer.x0 + min_w,
                    explorer.x0 + max_w)) {
        g_gpu.explorer_width = (split - explorer.x0) / m->scale;
    }
    u32 explorer_command = gpu_explorer(ui, explorer);
    if (explorer_command) command = explorer_command;
    u32 document_command = gpu_document_area(ui, rest);
    if (document_command) command = document_command;

    static const String ok[] = { STR("OK") };
    if (g_gpu.about_open) {
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("about")), STR("About Jooballin IDE"),
                                    STR("Jooballin IDE - GPU renderer preview.\n\nEverything here is drawn by the IDE's "
                                        "own renderer, font rasterizer and user interface."),
                                    ok, 1, 0);
        if (chosen) g_gpu.about_open = 0;
    } else if (g_gpu.defender_open) {
        static const String yes_no[] = { STR("Yes"), STR("No") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("defender")), STR("Speed up indexing"),
                                    str_cstr(g_gpu.defender_text), yes_no, 2, 0);
        if (chosen) {
            g_gpu.defender_open = 0;
            // Elevation shows a system dialog: run it from the message loop.
            if (chosen == 1) command = GPU_CMD_DEFENDER_RUN;
            else if (g_gpu.defender_unprompted) gpu_defender_decline();
        }
    } else if (g_gpu.error_open) {
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("error")), STR("Jooballin IDE"), str_cstr(g_gpu.error_text), ok,
                                    1, 0);
        if (chosen) g_gpu.error_open = 0;
    }

    // Shortcuts get the keys nothing else used.
    if (ui_key(ui, 'O', UI_MOD_CTRL)) command = GPU_CMD_OPEN_SOLUTION;
    if (ui_key(ui, UI_KEY_F1 + 4, 0) || ui_key(ui, 'R', UI_MOD_CTRL)) command = GPU_CMD_RELOAD;
    if (ui_key(ui, 'W', UI_MOD_CTRL)) command = GPU_CMD_CLOSE_TAB;
    if (ui_key(ui, 'O', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_OPEN_ANY_FILE;
    if (ui_key(ui, 'S', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_GOTO_SYMBOL;
    if (ui_key(ui, 'F', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_FIND_IN_FILES;
    if (ui_key(ui, 'F', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_FIND_REFERENCES;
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
    case GPU_WM_WORKSPACE:
        gpu_poll_workspace();
        *result = 0;
        return 1;
    case WM_TIMER:
        if (wparam == GPU_TIMER_FINDER) {
            // Results stream in from the search thread.
            if (g_gpu.finder_open && workspace_ready(&g_gpu.workspace) &&
                (finder_poll(&g_gpu.finder, &g_gpu.search) || g_gpu.finder.searching)) {
                g_gpu.finder_list.selected = g_gpu.finder.selected;
                gpu_dirty();
            }
            *result = 0;
            return 1;
        }
        if (wparam != GPU_TIMER_INDEX) return 0;
        gpu_poll_workspace();
        gpu_defender_poll();
        if (g_gpu.search_ready && workspace_ready(&g_gpu.workspace)) {
            gpu_defender_check_index();
            SearchProgress progress;
            search_progress(&g_gpu.search, &progress);
            if (progress.state != SEARCH_STATE_INDEXING && !g_gpu.defender_process && !g_gpu.workspace.index_watch) {
                KillTimer(window->hwnd, GPU_TIMER_INDEX);
                g_gpu.index_timer = 0;
            }
        } else if (!g_gpu.defender_process && g_gpu.workspace.state != WORKSPACE_LOADING) {
            KillTimer(window->hwnd, GPU_TIMER_INDEX);
            g_gpu.index_timer = 0;
        }
        gpu_dirty();
        *result = 0;
        return 1;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wparam;
        if (DragQueryFileW(drop, 0, g_gpu.wide, WORKSPACE_PATH_CAPACITY)) gpu_open_path(g_gpu.wide);
        DragFinish(drop);
        *result = 0;
        return 1;
    }
    case WM_CLOSE:
        DestroyWindow(window->hwnd);
        *result = 0;
        return 1;
    case WM_DESTROY:
        if (g_gpu.index_timer) KillTimer(window->hwnd, GPU_TIMER_INDEX);
        if (g_gpu.finder_timer) KillTimer(window->hwnd, GPU_TIMER_FINDER);
        g_gpu.index_timer = 0;
        g_gpu.finder_timer = 0;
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
    if (g_gpu.workspace.memory) workspace_shutdown(&g_gpu.workspace);
    if (g_gpu.search_ready) search_shutdown(&g_gpu.search);
    if (g_gpu.defender_process) CloseHandle(g_gpu.defender_process);
    win32_window_destroy(&g_gpu.window);
    if (g_gpu.renderer) renderer_destroy(g_gpu.renderer);
    g_gpu.renderer = 0;
    if (g_gpu.memory.block) memory_shutdown(&g_gpu.memory);
    if (g_gpu.com_initialized) CoUninitialize();
    memset(&g_gpu, 0, sizeof(g_gpu));
}

static u64 gpu_document_memory(void) {
    return (u64)GPU_DOCUMENT_SLOTS *
           (GPU_DOCUMENT_BYTES + ((u64)GPU_DOCUMENT_LINES + 1) * sizeof(u32) + GPU_DOCUMENT_PATH + 3 * 64);
}

static b32 gpu_init_documents(void) {
    Arena* arena = &g_gpu.memory.permanent;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        GpuDocument* doc = &g_gpu.documents[i];
        doc->text = (char*)arena_push(arena, GPU_DOCUMENT_BYTES, 64);
        doc->line_starts = ARENA_PUSH_ARRAY_NOZERO(arena, u32, (u64)GPU_DOCUMENT_LINES + 1);
        doc->path = (char*)arena_push_zero(arena, GPU_DOCUMENT_PATH, 64);
        if (!doc->text || !doc->line_starts || !doc->path) return 0;
    }
    // The welcome page shows the built-in text without copying it.
    GpuDocument* welcome = &g_gpu.welcome;
    welcome->text = (char*)g_welcome_text;
    welcome->length = (u32)sizeof(g_welcome_text) - 1;
    welcome->line_starts = ARENA_PUSH_ARRAY_NOZERO(arena, u32, gpu_count_lines(str_cstr(g_welcome_text)) + 1);
    welcome->path = (char*)"Welcome";
    welcome->node = INVALID_INDEX;
    if (!welcome->line_starts) return 0;
    gpu_index_lines(welcome);
    g_gpu.details = (char*)arena_push(arena, GPU_DETAILS_BYTES, 64);
    g_gpu.wide = ARENA_PUSH_ARRAY(arena, wchar_t, WORKSPACE_PATH_CAPACITY);
    g_gpu.defender_text = (char*)arena_push_zero(arena, GPU_DEFENDER_BYTES, 64);
    ui_text_field_init(&g_gpu.finder_field, g_gpu.finder_text, sizeof(g_gpu.finder_text));
    ui_list_view_init(&g_gpu.finder_list);
    return g_gpu.details && g_gpu.wide && g_gpu.defender_text && finder_init(&g_gpu.finder, arena);
}

// Creates the window and everything it draws with. `path` may name a
// solution or a file to open, or be null.
static b32 gpu_init(HINSTANCE instance, b32 force_software, const wchar_t* path, int show) {
    memset(&g_gpu, 0, sizeof(g_gpu));
    g_gpu.instance = instance;
    g_gpu.force_software = force_software;
    g_gpu.code_points = 10.0f;
    g_gpu.explorer_width = 320.0f;
    g_gpu.active_tab = -1;
    g_gpu.selected_node = INVALID_INDEX;
    g_gpu.details_node = INVALID_INDEX;
    ui_tree_view_init(&g_gpu.tree);
    g_gpu.com_initialized = SUCCEEDED(CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));

    MemoryBudget budget = memory_default_budget();
    UiBudget ui_budget = ui_default_budget();
    budget.ui = ui_budget_total(ui_budget);
    budget.permanent += gpu_document_memory() + win32_icons_memory_required() +
                        (u64)WORKSPACE_RECENT_CAPACITY * WORKSPACE_PATH_CAPACITY + 4 * WORKSPACE_PATH_CAPACITY +
                        (u64)SEARCH_MAX_RESULTS * sizeof(SearchResult) + (u64)SEARCH_MAX_REFERENCES * sizeof(u64) +
                        GPU_DEFENDER_BYTES + MB(1);
    if (!memory_init(&g_gpu.memory, budget) || !ui_memory_init(&g_gpu.ui_memory, &g_gpu.memory.ui, ui_budget) ||
        !glyph_atlas_init(&g_gpu.atlas, &g_gpu.ui_memory.glyphs, GPU_ATLAS_SIZE, GPU_ATLAS_SIZE, GPU_GLYPH_SLOTS) ||
        !glyph_atlas_init_images(&g_gpu.atlas, &g_gpu.ui_memory.glyphs, GPU_IMAGE_PAGE_SIZE, GPU_IMAGE_PAGE_SIZE) ||
        !ui_init(&g_gpu.ui, &g_gpu.ui_memory.widgets, GPU_STATE_CAPACITY) || !gpu_init_documents() ||
        !recent_init(&g_gpu.recent, &g_gpu.memory.permanent) ||
        !win32_icons_init(&g_gpu.icons, &g_gpu.memory.permanent)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        gpu_shutdown();
        return 0;
    }
    SearchConfig search = search_default_config(platform_logical_processor_count());
    g_gpu.search_ready = search_memory_required(search) <= arena_remaining(&g_gpu.memory.search) &&
                         search_init(&g_gpu.search, &g_gpu.memory.search, search);
    if (!workspace_init(&g_gpu.workspace, &g_gpu.memory, g_gpu.search_ready ? &g_gpu.search : 0,
                        gpu_workspace_worker, gpu_workspace_notify, 0)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        gpu_shutdown();
        return 0;
    }
    gpu_recent_load();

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

    g_gpu.renderer = renderer_create(&g_gpu.ui_memory.render, force_software, GPU_QUAD_CAPACITY, GPU_ATLAS_SIZE,
                                     GPU_ATLAS_SIZE, GPU_IMAGE_PAGE_SIZE, GPU_IMAGE_PAGE_SIZE);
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
    DragAcceptFiles(g_gpu.window.hwnd, TRUE);
    g_gpu.ui.clipboard_get = win32_clipboard_get;
    g_gpu.ui.clipboard_set = win32_clipboard_set;
    g_gpu.ui.clipboard_user = &g_gpu.window;
    BOOL dark = TRUE;
    // Older Windows versions simply reject this optional attribute (it colors
    // the resize borders).
    if (FAILED(DwmSetWindowAttribute(g_gpu.window.hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_gpu.window.hwnd, 19, &dark, sizeof(dark));
    }
    if (path) gpu_open_path(path);
    ShowWindow(g_gpu.window.hwnd, show);
    return 1;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE prev, PWSTR command_line, int show) {
    (void)prev;
    (void)command_line;
    b32 force_software = 0;
    const wchar_t* path = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        if (lstrcmpiW(argv[i], L"--warp") == 0) force_software = 1;
        else path = argv[i];
    }
    int result = 1;
    if (gpu_init(instance, force_software, path, show == SW_SHOWDEFAULT ? SW_SHOWMAXIMIZED : show)) {
        Win32Window* windows[1] = { &g_gpu.window };
        result = win32_run(windows, 1);
        gpu_shutdown();
    }
    if (argv) LocalFree(argv);
    return result;
}
