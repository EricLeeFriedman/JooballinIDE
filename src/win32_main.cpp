// win32_main.cpp - the Windows shell of the IDE.
//
// A main window with a menu, a Solution Explorer tree on the left, a text editor
// and details pane on the right, and a status bar. The tree view never owns any
// data: every item stores the index of its TreeNode in lParam, text and icons
// are supplied on demand (LPSTR_TEXTCALLBACK / I_IMAGECALLBACK) and children
// are inserted lazily in short batches when a node is expanded.
//
// Model loading runs on a worker; only the UI thread touches window handles.
//
// Alt+Shift+O ("Open Any File") and Alt+Shift+S ("Go To Symbol") open one
// reusable finder popup. It appears instantly: queries go to the search
// thread (search.h) and the work timer polls for new results, which keep
// improving while the index is still being built in the background.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <stdio.h>
#include <wchar.h>

#include "jobs.h"
#include "build.h"
#include "memory.h"
#include "platform.h"
#include "search.h"
#include "solution.h"
#include "tree.h"

enum {
    ID_TREE = 100,
    ID_DETAILS,
    ID_STATUS,
    ID_FINDER_EDIT,
    ID_FINDER_LIST,
    ID_FINDER_STATUS,
    ID_EDITOR_TABS,
    CMD_OPEN = 200,
    CMD_RELOAD,
    CMD_CLOSE,
    CMD_EXIT,
    CMD_EXPAND_ALL,
    CMD_COLLAPSE_ALL,
    CMD_ABOUT,
    CMD_DARK_MODE,
    CMD_GOTO_FILE,
    CMD_GOTO_SYMBOL,
    CMD_SAVE,
    CMD_CLOSE_TAB,
    CMD_BUILD_TARGET,
    CMD_BUILD,
    CMD_RUN,
    CMD_BUILD_OUTPUT,
};

#define PATH_CAPACITY 32768
#define ICON_CACHE_SIZE 256 // power of two
#define SPLITTER_WIDTH 5
#define TEXT_PREVIEW_MAX_BYTES KB(512)
#define EDITOR_TAB_CAPACITY 16
#define WORK_TIMER 1
#define WORK_INTERVAL_MS 10
#define FINDER_WIDTH 1100
#define FINDER_HEIGHT 640
#define FINDER_TARGETS 2
#define FINDER_OUTPUT 3
#define BUILD_TARGET_CAPACITY 32768
#define BUILD_OUTPUT_CAPACITY KB(64)

struct ViewNode {
    HTREEITEM item;
    u32 previous_sibling;
    u32 next_child;
    u32 next_pending;
    b32 queued;
    b32 expand_requested;
};

struct IconCacheEntry {
    u64 hash;
    s32 image;
    b32 used;
};

struct EditorTab {
    u32 node;
    u32 buffer_slot;
    wchar_t* snapshot;
    b32 dirty;
};

struct App {
    Memory   memory;
    Solution sol;
    Tree     tree;
    b32      loaded;
    BuildTargets build_targets;
    BuildExecutor* build_executor;
    u32      build_target;
    b32      build_busy;
    b32      build_success;
    char     build_output[BUILD_OUTPUT_CAPACITY];
    u32      build_output_offsets[4096];
    u32      build_output_first_line;
    u32      build_output_lines;
    u32      target_cursor;
    char     target_query[256];
    f64      tree_ms;
    HANDLE   loader;
    HANDLE   loader_thread;
    HANDLE   loader_wake;
    HANDLE   loader_done;
    volatile LONG loader_stop;
    b32      load_ok;
    b32      pending_load;
    b32      discard_load;
    char*    worker_path;
    ViewNode* view_nodes;
    u32      pending_head;
    u32      pending_tail;
    u32      expansion_cursor;
    b32      expanding_all;
    b32      collapsing_all;
    b32      populating;
    u32*     inserted_nodes;
    u32      inserted_count;
    b32      retiring;
    HTREEITEM expanding_item;
    u64      request_start;
    f64      ready_ms;

    HINSTANCE instance;
    HWND      window;
    HWND      header;
    HWND      treeview;
    HWND      editor_tabs;
    HWND      details;
    EditorTab editor_tab_list[EDITOR_TAB_CAPACITY];
    wchar_t*  editor_buffers[EDITOR_TAB_CAPACITY];
    b32       editor_buffer_used[EDITOR_TAB_CAPACITY];
    u32       editor_tab_count;
    u32       active_editor_tab;
    u32       editor_node;
    b32       editor_dirty;
    b32       updating_details;
    HWND      status;
    HFONT     font;
    HACCEL    accelerators;
    s32       splitter_x;
    b32       dragging_splitter;
    b32       light_mode;
    COLORREF  background_color;
    COLORREF  surface_color;
    COLORREF  text_color;
    HBRUSH    background_brush;
    HBRUSH    surface_brush;

    char*     path_utf8;   // current solution path (permanent arena)
    wchar_t*  wide_buffer; // PATH_CAPACITY wide chars for conversions

    // System image list indices.
    s32 icon_solution;
    s32 icon_folder;
    s32 icon_folder_open;
    s32 icon_project;
    s32 icon_warning;
    s32 icon_reference;
    s32 icon_group;
    s32 icon_item;
    s32 icon_info;
    IconCacheEntry* icon_cache;

    // File/symbol search (search.h). The index copies what it needs from the
    // tree, so it never touches the solution arenas.
    SearchIndex search;
    HWND      finder;
    HWND      finder_edit;
    HWND      finder_list;
    HWND      finder_status;
    b32       finder_positioned;
    u32       finder_mode;      // SearchMode
    SearchResult finder_results[SEARCH_MAX_RESULTS];
    u32       finder_count;
    u32       finder_version;
    b32       finder_searching;
    b32       finder_fresh;     // select the first result when results arrive
    char      finder_status_text[256];
    u32       reveal_node;      // tree node to select once its item exists
    u32       reveal_line;      // 1-based line to show in the preview, or 0
    u64       reveal_start;
};

static App g_app;

static void build_poll(void);

static const char* const kind_display_names[NODE_KIND_COUNT] = {
    "Solution", "Solution Folder", "Solution Item", "Project", "Unavailable Project", "Folder",
    "File", "Group", "Reference", "Target", "Configuration", "Property", "Diagnostic",
};

// ---------------------------------------------------------------------------
// String conversion (UTF-8 <-> UTF-16) using caller provided buffers/arenas.

static void utf8_to_wide(String s, wchar_t* out, int out_capacity) {
    if (out_capacity <= 0) return;
    int written = 0;
    if (s.len) {
        written = MultiByteToWideChar(CP_UTF8, 0, s.data, (int)s.len, out, out_capacity - 1);
    }
    if (written < 0) written = 0;
    out[written] = 0;
}

static String wide_to_utf8(Arena* arena, const wchar_t* wide) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, 0, 0, 0, 0);
    if (needed <= 0) return str_make(0, 0);
    char* buffer = (char*)arena_push(arena, (u64)needed, 1);
    if (!buffer) return str_make(0, 0);
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, buffer, needed, 0, 0);
    return str_make(buffer, (u32)(needed - 1));
}

static void set_window_text_utf8(HWND window, String text) {
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    int capacity = (int)text.len + 1;
    wchar_t* wide = (wchar_t*)arena_push(ui, (u64)capacity * sizeof(wchar_t), sizeof(wchar_t));
    if (wide) {
        utf8_to_wide(text, wide, capacity);
        SetWindowTextW(window, wide);
    }
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Icons: everything comes from the system image list, which the shell owns.

static s32 stock_icon(SHSTOCKICONID id) {
    SHSTOCKICONINFO info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_SYSICONINDEX | SHGSI_SMALLICON, &info))) {
        return info.iSysImageIndex;
    }
    return 0;
}

static s32 file_icon(String path, b32 resolve) {
    String ext = path_extension(path);
    u64 hash = str_hash_nocase(ext) | 1;
    u32 mask = ICON_CACHE_SIZE - 1;
    u32 slot = (u32)hash & mask;
    for (u32 probe = 0; probe < ICON_CACHE_SIZE; ++probe) {
        IconCacheEntry* entry = &g_app.icon_cache[slot];
        if (!entry->used) break;
        if (entry->hash == hash) return entry->image;
        slot = (slot + 1) & mask;
    }
    if (!resolve || g_app.icon_cache[slot].used) return g_app.icon_item;

    // Ask the shell by extension only (no disk access).
    wchar_t name[64];
    name[0] = L'x';
    utf8_to_wide(ext.len < 60 ? ext : str_make(0, 0), name + 1, 63);
    SHFILEINFOW info;
    ZeroMemory(&info, sizeof(info));
    s32 image = g_app.icon_item;
    if (SHGetFileInfoW(name, FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) {
        image = info.iIcon;
    }

    IconCacheEntry* entry = &g_app.icon_cache[slot];
    if (!entry->used) {
        entry->used = 1;
        entry->hash = hash;
        entry->image = image;
    }
    return image;
}

static void init_icons(void) {
    SHFILEINFOW info;
    ZeroMemory(&info, sizeof(info));
    HIMAGELIST system_list = (HIMAGELIST)SHGetFileInfoW(
        L"x.txt", FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
        SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    if (system_list) TreeView_SetImageList(g_app.treeview, system_list, TVSIL_NORMAL);

    g_app.icon_item        = info.iIcon;
    g_app.icon_solution    = stock_icon(SIID_STACK);
    g_app.icon_folder      = stock_icon(SIID_FOLDER);
    g_app.icon_folder_open = stock_icon(SIID_FOLDEROPEN);
    g_app.icon_project     = stock_icon(SIID_APPLICATION);
    g_app.icon_warning     = stock_icon(SIID_WARNING);
    g_app.icon_reference   = stock_icon(SIID_LINK);
    g_app.icon_group       = stock_icon(SIID_FOLDER);
    g_app.icon_info        = stock_icon(SIID_INFO);
}

static s32 node_icon(u32 node_index, b32 expanded) {
    TreeNode* node = &g_app.tree.nodes[node_index];
    switch (node->kind) {
        case NODE_SOLUTION:            return g_app.icon_solution;
        case NODE_SOLUTION_FOLDER:
        case NODE_FOLDER:
        case NODE_GROUP:               return expanded ? g_app.icon_folder_open : g_app.icon_folder;
        case NODE_PROJECT:             return g_app.icon_project;
        case NODE_PROJECT_UNAVAILABLE: return g_app.icon_warning;
        case NODE_DIAGNOSTIC:          return g_app.icon_warning;
        case NODE_REFERENCE:           return g_app.icon_reference;
        case NODE_SOLUTION_FILE:
        case NODE_FILE:                return file_icon(node->label, 0);
        default:                       return g_app.icon_info;
    }
}

// ---------------------------------------------------------------------------
// Tree view population.

static HTREEITEM insert_node(HTREEITEM parent, u32 node_index) {
    TVINSERTSTRUCTW insert;
    ZeroMemory(&insert, sizeof(insert));
    insert.hParent = parent;
    // TVI_LAST makes the native control walk all existing siblings per insert.
    // Insert siblings in reverse order at the head instead.
    insert.hInsertAfter = TVI_FIRST;
    insert.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_CHILDREN | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
    insert.item.pszText = LPSTR_TEXTCALLBACKW;
    insert.item.iImage = I_IMAGECALLBACK;
    insert.item.iSelectedImage = I_IMAGECALLBACK;
    insert.item.cChildren = g_app.tree.nodes[node_index].child_count ? 1 : 0;
    insert.item.lParam = (LPARAM)node_index;
    HTREEITEM item = (HTREEITEM)SendMessageW(g_app.treeview, TVM_INSERTITEMW, 0, (LPARAM)&insert);
    g_app.view_nodes[node_index].item = item;
    if (item) g_app.inserted_nodes[g_app.inserted_count++] = node_index;
    return item;
}

static void populate_children(HTREEITEM item, u32 node_index) {
    (void)item;
    if (node_index >= g_app.tree.count) return;
    ViewNode* view = &g_app.view_nodes[node_index];
    if (view->queued || view->next_child == INVALID_INDEX) return;
    view->queued = 1;
    view->next_pending = INVALID_INDEX;
    if (g_app.pending_tail != INVALID_INDEX) {
        g_app.view_nodes[g_app.pending_tail].next_pending = node_index;
    } else {
        g_app.pending_head = node_index;
    }
    g_app.pending_tail = node_index;
}

static void expand_item(HTREEITEM item) {
    // TVN_ITEMEXPANDING populates the children.
    TreeView_Expand(g_app.treeview, item, TVE_EXPAND);
}

static void populate_slice(void) {
    if (g_app.populating) return;
    g_app.populating = 1;
    u64 start = platform_ticks();
    u32 operations = 0;
    SendMessageW(g_app.treeview, WM_SETREDRAW, FALSE, 0);
    while (g_app.pending_head != INVALID_INDEX && operations < 512) {
        u32 parent = g_app.pending_head;
        ViewNode* view = &g_app.view_nodes[parent];
        u32 child = view->next_child;
        if (child != INVALID_INDEX) {
            if (!insert_node(view->item, child)) break;
            view->next_child = g_app.view_nodes[child].previous_sibling;
            ++operations;
            if (g_app.expanding_all) expand_item(g_app.view_nodes[child].item);
        }
        if (view->next_child == INVALID_INDEX) {
            g_app.pending_head = view->next_pending;
            if (g_app.pending_head == INVALID_INDEX) g_app.pending_tail = INVALID_INDEX;
            view->queued = 0;
            if (view->expand_requested && view->item != g_app.expanding_item) expand_item(view->item);
        } else if (view->next_pending != INVALID_INDEX) {
            // A wide folder must not starve another folder the user just opened.
            g_app.pending_head = view->next_pending;
            view->next_pending = INVALID_INDEX;
            g_app.view_nodes[g_app.pending_tail].next_pending = parent;
            g_app.pending_tail = parent;
        }
        if (platform_ticks_to_ms(platform_ticks() - start) >= 3.0) break;
    }
    SendMessageW(g_app.treeview, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_app.treeview, 0, FALSE);
    g_app.populating = 0;
}

static void show_tree(void) {
    SendMessageW(g_app.treeview, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(g_app.treeview);
    if (g_app.loaded && g_app.tree.count) {
        HTREEITEM root = insert_node(TVI_ROOT, 0);
        expand_item(root);
        TreeView_SelectItem(g_app.treeview, root);
        TreeView_EnsureVisible(g_app.treeview, root);
    }
    SendMessageW(g_app.treeview, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_app.treeview, 0, TRUE);
}

// ---------------------------------------------------------------------------
// Status bar, details pane and title.

static u64 arena_used_total(void) {
    Memory* m = &g_app.memory;
    return m->files.used + m->strings.used + m->model.used + m->tree.used + m->scratch.used;
}

static void update_status(void) {
    char text[512];
    if (g_app.loaded) {
        snprintf(text, sizeof(text),
                 "%u of %u projects loaded | %u files | %u nodes | ready %.1f ms (load %.1f, tree %.1f) | %.1f MB of %.0f MB%s",
                 g_app.tree.loaded_projects, g_app.sol.project_count, g_app.tree.file_count, g_app.tree.count,
                 g_app.ready_ms, g_app.sol.load_ms, g_app.tree_ms, (double)arena_used_total() / (1024.0 * 1024.0),
                 (double)g_app.memory.block_size / (1024.0 * 1024.0),
                 (g_app.sol.truncated || g_app.tree.truncated) ? " | TRUNCATED: capacity exhausted" : "");
    } else if (g_app.loader && !g_app.discard_load) {
        snprintf(text, sizeof(text), "Loading solution in background...");
    } else {
        snprintf(text, sizeof(text), "Ready - open a .sln or .slnx file (Ctrl+O) or drop one on the window");
    }
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    wchar_t* wide = (wchar_t*)arena_push(ui, sizeof(text) * sizeof(wchar_t), sizeof(wchar_t));
    if (wide) {
        utf8_to_wide(str_cstr(text), wide, (int)sizeof(text));
        SendMessageW(g_app.status, SB_SETTEXTW, 0, (LPARAM)wide);
    }
    arena_restore(mark);
}

static void update_title(void) {
    if (g_app.loaded) {
        Arena* ui = &g_app.memory.ui;
        ArenaMark mark = arena_mark(ui);
        b32 dirty = g_app.editor_dirty;
        for (u32 i = 0; i < g_app.editor_tab_count; ++i) dirty |= g_app.editor_tab_list[i].dirty;
        String title = str_concat(ui, path_file_name(g_app.sol.path),
                                  dirty ? STR(" * - Jooballin IDE") : STR(" - Jooballin IDE"));
        set_window_text_utf8(g_app.window, title);
        arena_restore(mark);
    } else {
        SetWindowTextW(g_app.window, L"Jooballin IDE");
    }
}

static void append(Arena* arena, String s) {
    if (!s.len) return;
    char* dest = (char*)arena_push(arena, s.len, 1);
    if (dest) memcpy(dest, s.data, s.len);
}

static void append_line(Arena* arena, String name, String value) {
    append(arena, name);
    append(arena, STR(": "));
    append(arena, value);
    append(arena, STR("\r\n"));
}

static b32 is_text_file(String path) {
    String ext = path_extension(path);
    static const char* const extensions[] = {
        ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".m", ".mm",
        ".cs", ".vb", ".fs", ".java", ".js", ".jsx", ".ts", ".tsx", ".py", ".rs", ".go",
        ".html", ".htm", ".css", ".xml", ".xaml", ".resx", ".json", ".yaml", ".yml", ".toml",
        ".ini", ".cfg", ".conf", ".cmake", ".md", ".txt", ".sql", ".sh", ".bat", ".ps1",
        ".sln", ".slnx", ".vcxproj", ".vcxitems", ".csproj", ".vbproj", ".fsproj", ".props",
        ".targets", ".filters", ".editorconfig", ".gradle",
    };
    for (u32 i = 0; i < ARRAY_COUNT(extensions); ++i) {
        if (str_eq_nocase(ext, str_cstr(extensions[i]))) return 1;
    }
    return 0;
}

static String read_text_preview(Arena* arena, String path, b32* editable) {
    *editable = 0;
    int path_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data, (int)path.len,
                                       g_app.wide_buffer, PATH_CAPACITY - 1);
    if (path_len <= 0) return STR("Unable to read this file.");
    g_app.wide_buffer[path_len] = 0;

    HANDLE file = CreateFileW(g_app.wide_buffer, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, 0);
    if (file == INVALID_HANDLE_VALUE) return STR("Unable to read this file.");

    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0) {
        CloseHandle(file);
        return STR("Unable to read this file.");
    }
    if ((u64)file_size.QuadPart > TEXT_PREVIEW_MAX_BYTES) {
        CloseHandle(file);
        return STR("File is larger than 512 KiB; preview unavailable.");
    }

    u32 size = (u32)file_size.QuadPart;
    char* data = (char*)arena_push(arena, (u64)size + 1, 1);
    if (!data) {
        CloseHandle(file);
        return STR("Unable to read this file.");
    }

    u32 total = 0;
    while (total < size) {
        DWORD read = 0;
        if (!ReadFile(file, data + total, size - total, &read, 0) || read == 0) break;
        total += read;
    }
    CloseHandle(file);
    if (total != size) return STR("Unable to read this file.");
    for (u32 i = 0; i < size; ++i) {
        if (data[i] == 0) return STR("This file contains binary data and cannot be previewed.");
    }

    data[size] = 0;
    u32 start = size >= 3 && (u8)data[0] == 0xEF && (u8)data[1] == 0xBB && (u8)data[2] == 0xBF ? 3 : 0;
    if (size > start &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data + start, (int)(size - start), 0, 0) == 0) {
        return STR("File is not valid UTF-8 text.");
    }
    // Native multiline EDIT controls require CRLF for line navigation.
    u32 extra = 0;
    for (u32 i = start; i < size; ++i) {
        if (data[i] == '\n' && (i == start || data[i - 1] != '\r')) ++extra;
    }
    if (extra) {
        char* normalized = (char*)arena_push(arena, (u64)(size - start) + extra + 1, 1);
        if (!normalized) return STR("Unable to read this file.");
        u32 count = 0;
        for (u32 i = start; i < size; ++i) {
            if (data[i] == '\n' && (i == start || data[i - 1] != '\r')) normalized[count++] = '\r';
            normalized[count++] = data[i];
        }
        normalized[count] = 0;
        *editable = 1;
        return str_make(normalized, count);
    }
    *editable = 1;
    return str_make(data + start, size - start);
}

static s32 editor_find_tab(u32 node) {
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) {
        if (g_app.editor_tab_list[i].node == node) return (s32)i;
    }
    return -1;
}

static void editor_update_tab_label(u32 index) {
    if (index >= g_app.editor_tab_count) return;
    EditorTab* tab = &g_app.editor_tab_list[index];
    wchar_t text[256];
    utf8_to_wide(g_app.tree.nodes[tab->node].label, text, ARRAY_COUNT(text) - 2);
    if (tab->dirty) {
        int length = (int)wcslen(text);
        text[length++] = L' ';
        text[length++] = L'*';
        text[length] = 0;
    }
    TCITEMW item;
    ZeroMemory(&item, sizeof(item));
    item.mask = TCIF_TEXT;
    item.pszText = text;
    TabCtrl_SetItem(g_app.editor_tabs, (int)index, &item);
}

static void editor_update_tab_labels(void) {
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) editor_update_tab_label(i);
}

static b32 editor_init_buffers(void) {
    u64 buffer_chars = (u64)TEXT_PREVIEW_MAX_BYTES + 1;
    wchar_t* buffers = (wchar_t*)arena_push(&g_app.memory.ui,
                                            buffer_chars * EDITOR_TAB_CAPACITY * sizeof(wchar_t),
                                            sizeof(wchar_t));
    if (!buffers) return 0;
    for (u32 i = 0; i < EDITOR_TAB_CAPACITY; ++i) {
        g_app.editor_buffers[i] = buffers + i * buffer_chars;
    }
    return 1;
}

static b32 editor_capture_active(void) {
    if (!g_app.editor_dirty || g_app.active_editor_tab >= g_app.editor_tab_count ||
        g_app.editor_node == INVALID_INDEX) return 1;
    EditorTab* tab = &g_app.editor_tab_list[g_app.active_editor_tab];
    if (!tab->snapshot) {
        u32 slot = INVALID_INDEX;
        for (u32 i = 0; i < EDITOR_TAB_CAPACITY; ++i) {
            if (!g_app.editor_buffer_used[i]) {
                slot = i;
                break;
            }
        }
        if (slot == INVALID_INDEX) return 0;
        tab->snapshot = g_app.editor_buffers[slot];
        if (!tab->snapshot) return 0;
        tab->buffer_slot = slot;
        g_app.editor_buffer_used[slot] = 1;
    }
    GetWindowTextW(g_app.details, tab->snapshot, TEXT_PREVIEW_MAX_BYTES + 1);
    tab->dirty = 1;
    editor_update_tab_label(g_app.active_editor_tab);
    update_title();
    return 1;
}

static b32 editor_select_tab(u32 index) {
    if (index >= g_app.editor_tab_count || !editor_capture_active()) return 0;
    EditorTab* tab = &g_app.editor_tab_list[index];
    g_app.active_editor_tab = index;
    g_app.editor_node = tab->node;
    g_app.editor_dirty = tab->dirty;
    g_app.updating_details = 1;
    SendMessageW(g_app.details, EM_SETREADONLY, FALSE, 0);
    if (tab->dirty && tab->snapshot) {
        SetWindowTextW(g_app.details, tab->snapshot);
    } else {
        Arena* ui = &g_app.memory.ui;
        ArenaMark mark = arena_mark(ui);
        String path = tree_node_path(&g_app.tree, &g_app.sol, tab->node);
        b32 editable = 0;
        String text = read_text_preview(ui, path, &editable);
        set_window_text_utf8(g_app.details, text);
        if (!editable) {
            SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
            g_app.editor_node = INVALID_INDEX;
        }
        arena_restore(mark);
    }
    g_app.updating_details = 0;
    TabCtrl_SetCurSel(g_app.editor_tabs, (int)index);
    update_title();
    return 1;
}

static b32 editor_open_tab(u32 node) {
    s32 found = editor_find_tab(node);
    if (found >= 0) return editor_select_tab((u32)found);
    if (g_app.editor_tab_count >= EDITOR_TAB_CAPACITY || !editor_capture_active()) return 0;
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    String path = tree_node_path(&g_app.tree, &g_app.sol, node);
    b32 editable = 0;
    read_text_preview(ui, path, &editable);
    arena_restore(mark);
    if (!editable) return 0;

    u32 index = g_app.editor_tab_count++;
    EditorTab* tab = &g_app.editor_tab_list[index];
    tab->node = node;
    tab->buffer_slot = INVALID_INDEX;
    tab->snapshot = 0;
    tab->dirty = 0;
    wchar_t text[256];
    utf8_to_wide(g_app.tree.nodes[node].label, text, ARRAY_COUNT(text));
    TCITEMW item;
    ZeroMemory(&item, sizeof(item));
    item.mask = TCIF_TEXT;
    item.pszText = text;
    TabCtrl_InsertItem(g_app.editor_tabs, (int)index, &item);
    return editor_select_tab(index);
}

static b32 editor_save_error(void) {
    MessageBoxW(g_app.window, L"Unable to save the current file.", L"Jooballin IDE",
                MB_OK | MB_ICONERROR);
    return 0;
}

static b32 editor_save_tab(u32 index) {
    if (index >= g_app.editor_tab_count || !g_app.loaded) return editor_save_error();
    if (index == g_app.active_editor_tab && !editor_capture_active()) return editor_save_error();
    EditorTab* tab = &g_app.editor_tab_list[index];
    if (!tab->dirty || !tab->snapshot) return 1;
    String path = tree_node_path(&g_app.tree, &g_app.sol, tab->node);
    int path_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data, (int)path.len,
                                       g_app.wide_buffer, PATH_CAPACITY - 1);
    if (path_len <= 0) return editor_save_error();
    g_app.wide_buffer[path_len] = 0;

    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    int length = (int)wcslen(tab->snapshot);
    int bytes = length ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, tab->snapshot, length,
                                              0, 0, 0, 0) : 0;
    if (length && bytes <= 0) {
        arena_restore(mark);
        return editor_save_error();
    }
    char* utf8 = (char*)arena_push(ui, (u64)bytes + 1, 1);
    if (!utf8 || (bytes && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, tab->snapshot, length,
                                               utf8, bytes, 0, 0) != bytes)) {
        arena_restore(mark);
        return editor_save_error();
    }

    HANDLE file = CreateFileW(g_app.wide_buffer, GENERIC_WRITE, FILE_SHARE_READ,
                              0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) {
        arena_restore(mark);
        return editor_save_error();
    }
    u32 written_total = 0;
    b32 success = 1;
    while (written_total < (u32)bytes) {
        DWORD written = 0;
        if (!WriteFile(file, utf8 + written_total, (DWORD)((u32)bytes - written_total), &written, 0) ||
            written == 0) {
            success = 0;
            break;
        }
        written_total += written;
    }
    if (!CloseHandle(file)) success = 0;
    arena_restore(mark);
    if (!success) return editor_save_error();
    tab->dirty = 0;
    if (index == g_app.active_editor_tab) g_app.editor_dirty = 0;
    editor_update_tab_label(index);
    update_title();
    return 1;
}

static b32 editor_save(void) {
    return g_app.active_editor_tab < g_app.editor_tab_count
               ? editor_save_tab(g_app.active_editor_tab)
               : 0;
}

static b32 editor_confirm_changes(void) {
    if (!editor_capture_active()) return 0;
    b32 dirty = 0;
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) dirty |= g_app.editor_tab_list[i].dirty;
    if (!dirty) return 1;
    int choice = MessageBoxW(g_app.window, L"Save changes to open files before continuing?",
                             L"Unsaved Changes", MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON3);
    if (choice != IDYES && choice != IDNO) return 0;
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) {
        EditorTab* tab = &g_app.editor_tab_list[i];
        if (!tab->dirty) continue;
        if (choice == IDYES) {
            if (!editor_save_tab(i)) return 0;
        } else {
            if (tab->buffer_slot < EDITOR_TAB_CAPACITY) g_app.editor_buffer_used[tab->buffer_slot] = 0;
            tab->dirty = 0;
            tab->snapshot = 0;
            tab->buffer_slot = INVALID_INDEX;
            editor_update_tab_label(i);
        }
    }
    if (g_app.active_editor_tab < g_app.editor_tab_count) {
        g_app.editor_dirty = g_app.editor_tab_list[g_app.active_editor_tab].dirty;
    }
    update_title();
    return 1;
}

static void editor_clear_tabs(void) {
    TabCtrl_DeleteAllItems(g_app.editor_tabs);
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) {
        u32 slot = g_app.editor_tab_list[i].buffer_slot;
        if (slot < EDITOR_TAB_CAPACITY) g_app.editor_buffer_used[slot] = 0;
        g_app.editor_tab_list[i].snapshot = 0;
    }
    g_app.editor_tab_count = 0;
    g_app.active_editor_tab = INVALID_INDEX;
    g_app.editor_node = INVALID_INDEX;
    g_app.editor_dirty = 0;
    SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
}

static void editor_close_active_tab(void) {
    u32 index = g_app.active_editor_tab;
    if (index >= g_app.editor_tab_count || !editor_capture_active()) return;
    EditorTab* tab = &g_app.editor_tab_list[index];
    if (tab->dirty) {
        int choice = MessageBoxW(g_app.window, L"Save changes to this file before closing its tab?",
                                 L"Unsaved Changes", MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON3);
        if (choice == IDCANCEL) return;
        if (choice == IDYES && !editor_save_tab(index)) return;
    }
    if (tab->buffer_slot < EDITOR_TAB_CAPACITY) g_app.editor_buffer_used[tab->buffer_slot] = 0;
    TabCtrl_DeleteItem(g_app.editor_tabs, (int)index);
    for (u32 i = index + 1; i < g_app.editor_tab_count; ++i) {
        g_app.editor_tab_list[i - 1] = g_app.editor_tab_list[i];
    }
    --g_app.editor_tab_count;
    if (g_app.active_editor_tab >= g_app.editor_tab_count && g_app.editor_tab_count) {
        g_app.active_editor_tab = g_app.editor_tab_count - 1;
    }
    if (!g_app.editor_tab_count) {
        g_app.active_editor_tab = INVALID_INDEX;
        g_app.editor_node = INVALID_INDEX;
        g_app.editor_dirty = 0;
        SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
        SetWindowTextW(g_app.details, L"");
    } else {
        editor_update_tab_labels();
        editor_select_tab(g_app.active_editor_tab);
    }
    update_title();
}

static void update_details(u32 node_index) {
    Arena* ui = &g_app.memory.ui;
    if (!editor_capture_active()) return;
    ArenaMark mark = arena_mark(ui);
    if (g_app.loaded && node_index < g_app.tree.count) {
        TreeNode* node = &g_app.tree.nodes[node_index];
        if ((node->kind == NODE_FILE || node->kind == NODE_SOLUTION_FILE) &&
            is_text_file(tree_node_path(&g_app.tree, &g_app.sol, node_index))) {
            if (editor_open_tab(node_index)) {
                arena_restore(mark);
                return;
            }
        }
    }
    g_app.editor_node = INVALID_INDEX;
    g_app.editor_dirty = 0;
    g_app.updating_details = 1;
    SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
    char* start = (char*)arena_push(ui, 0, 1);
    if (g_app.loaded && node_index < g_app.tree.count) {
        TreeNode* node = &g_app.tree.nodes[node_index];
        Solution* sol = &g_app.sol;
        append_line(ui, STR("Name"), node->label);
        append_line(ui, STR("Kind"), str_cstr(kind_display_names[node->kind]));
        String path = tree_node_path(&g_app.tree, sol, node_index);
        if (path.len) append_line(ui, STR("Full Path"), path);
        char number[32];
        snprintf(number, sizeof(number), "%u", node->child_count);
        append_line(ui, STR("Children"), str_cstr(number));

        if ((node->kind == NODE_PROJECT || node->kind == NODE_PROJECT_UNAVAILABLE) &&
            node->ref < sol->project_count) {
            Project* project = &sol->projects[node->ref];
            if (project->guid.len) append_line(ui, STR("Project Guid"), project->guid);
            if (project->type_guid.len) append_line(ui, STR("Project Type"), project->type_guid);
            if (project->load_error.len) append_line(ui, STR("Load Error"), project->load_error);
            for (u32 i = 0; i < project->property_count; ++i) {
                ProjectProperty* p = &sol->properties[project->first_property + i];
                append_line(ui, p->name, p->value);
            }
        } else if (node->kind == NODE_FILE && node->ref < sol->item_count) {
            ProjectItem* item = &sol->items[node->ref];
            append_line(ui, STR("Item Type"), item->item_type);
            append_line(ui, STR("Include"), item->include);
            if (item->virtual_dir.len) append_line(ui, STR("Shown In"), item->virtual_dir);
        } else if (node->kind == NODE_REFERENCE && node->ref < sol->reference_count) {
            ProjectReference* r = &sol->references[node->ref];
            if (r->detail.len) append_line(ui, STR("Detail"), r->detail);
        } else if (node->kind == NODE_TARGET && node->ref < sol->target_count) {
            ProjectTarget* t = &sol->targets[node->ref];
            if (t->depends_on.len) append_line(ui, STR("Ordering"), t->depends_on);
        } else if (node->kind == NODE_SOLUTION) {
            snprintf(number, sizeof(number), "%u", sol->project_count);
            append_line(ui, STR("Projects"), str_cstr(number));
            snprintf(number, sizeof(number), "%u", g_app.tree.file_count);
            append_line(ui, STR("Files"), str_cstr(number));
            append_line(ui, STR("Format"), sol->format == SOLUTION_FORMAT_SLNX ? STR(".slnx (XML)") : STR(".sln"));
        }
    }
    char* end = (char*)arena_push(ui, 0, 1);
    set_window_text_utf8(g_app.details, str_make(start, (u32)(end - start)));
    g_app.updating_details = 0;
    arena_restore(mark);
    update_title();
}

// ---------------------------------------------------------------------------
// Loading.

static void finder_reset_results(void);

static void close_solution(void) {
    if (!editor_confirm_changes()) return;
    editor_clear_tabs();
    g_app.loaded = 0;
    g_app.build_target = INVALID_INDEX;
    g_app.reveal_node = INVALID_INDEX;
    search_index_cancel(&g_app.search);
    finder_reset_results();
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.expanding_all = g_app.collapsing_all = 0;
    g_app.pending_load = 0;
    g_app.discard_load = 1;
    g_app.path_utf8[0] = 0;
    g_app.retiring = g_app.inserted_count != 0;
    if (!g_app.loader && !g_app.retiring) {
        g_app.view_nodes = 0;
        g_app.inserted_nodes = 0;
        memory_reset_solution(&g_app.memory);
    }
    update_details(INVALID_INDEX);
    update_status();
    update_title();
}

static DWORD WINAPI load_worker(void*) {
    g_app.load_ok = solution_load(&g_app.memory, str_cstr(g_app.worker_path),
                                 solution_default_capacity(), &g_app.sol);
    if (g_app.load_ok) {
        build_targets_collect(&g_app.sol, &g_app.memory.model, &g_app.build_targets,
                              BUILD_TARGET_CAPACITY);
        u64 start = platform_ticks();
        g_app.load_ok = tree_build(&g_app.tree, &g_app.sol, &g_app.memory);
        g_app.tree_ms = platform_ticks_to_ms(platform_ticks() - start);
    }
    if (g_app.load_ok) {
        g_app.view_nodes = ARENA_PUSH_ARRAY_NOZERO(&g_app.memory.scratch, ViewNode, g_app.tree.count);
        g_app.inserted_nodes = ARENA_PUSH_ARRAY_NOZERO(&g_app.memory.scratch, u32, g_app.tree.count);
        g_app.load_ok = g_app.view_nodes != 0 && g_app.inserted_nodes != 0;
        if (g_app.load_ok) {
            for (u32 i = 0; i < g_app.tree.count; ++i) {
                ViewNode* view = &g_app.view_nodes[i];
                view->item = 0;
                view->previous_sibling = INVALID_INDEX;
                view->next_child = g_app.tree.nodes[i].last_child;
                view->next_pending = INVALID_INDEX;
                view->queued = 0;
                view->expand_requested = 0;
                u8 kind = g_app.tree.nodes[i].kind;
                if (kind == NODE_FILE || kind == NODE_SOLUTION_FILE) file_icon(g_app.tree.nodes[i].label, 1);
            }
            for (u32 i = 0; i < g_app.tree.count; ++i) {
                u32 next = g_app.tree.nodes[i].next_sibling;
                if (next != INVALID_INDEX) g_app.view_nodes[next].previous_sibling = i;
            }
        }
    }
    if (g_app.load_ok) {
        // Index files and symbols in the background; the cache lives next to
        // the solution in a hidden .jooballin directory.
        char cache[PATH_CAPACITY];
        String sln = g_app.sol.path;
        String dir = path_directory(sln);
        String name = path_file_name(sln);
        int written = snprintf(cache, sizeof(cache), "%.*s%c.jooballin%c%.*s.index", (int)dir.len, dir.data, PATH_SEP,
                               PATH_SEP, (int)name.len, name.data);
        String cache_path = written > 0 && written < (int)sizeof(cache) && dir.len ? str_make(cache, (u32)written)
                                                                                   : str_make("", 0);
        search_index_begin(&g_app.search, &g_app.tree, &g_app.sol, cache_path);
    }
    return 0;
}

static DWORD WINAPI loader_loop(void*) {
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SetEvent(g_app.loader_done);
    for (;;) {
        WaitForSingleObject(g_app.loader_wake, INFINITE);
        if (InterlockedCompareExchange(&g_app.loader_stop, 0, 0)) break;
        load_worker(0);
        SetEvent(g_app.loader_done);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

static void app_shutdown_loader(void) {
    InterlockedExchange(&g_app.loader_stop, 1);
    if (g_app.loader_wake) SetEvent(g_app.loader_wake);
    if (g_app.loader_thread) {
        WaitForSingleObject(g_app.loader_thread, INFINITE);
        CloseHandle(g_app.loader_thread);
    }
    if (g_app.loader_wake) CloseHandle(g_app.loader_wake);
    if (g_app.loader_done) CloseHandle(g_app.loader_done);
    g_app.loader = g_app.loader_thread = g_app.loader_wake = g_app.loader_done = 0;
}

static b32 app_init_loader(void) {
    g_app.loader_wake = CreateEventW(0, FALSE, FALSE, 0);
    g_app.loader_done = CreateEventW(0, TRUE, FALSE, 0);
    if (g_app.loader_wake && g_app.loader_done) {
        // Commit the stack up front rather than growing it during discovery.
        g_app.loader_thread = CreateThread(0, (SIZE_T)MB(1), loader_loop, 0, 0, 0);
    }
    if (!g_app.loader_thread) {
        app_shutdown_loader();
        return 0;
    }
    WaitForSingleObject(g_app.loader_done, INFINITE);
    return 1;
}

static void start_load(void) {
    memcpy(g_app.worker_path, g_app.path_utf8, strlen(g_app.path_utf8) + 1);
    g_app.pending_load = 0;
    g_app.discard_load = 0;
    g_app.load_ok = 0;
    g_app.view_nodes = 0;
    g_app.inserted_nodes = 0;
    memory_reset_solution(&g_app.memory);
    if (g_app.loader_thread && ResetEvent(g_app.loader_done)) {
        g_app.loader = g_app.loader_done;
        if (!SetEvent(g_app.loader_wake)) g_app.loader = 0;
    }
    if (!g_app.loader) {
        MessageBoxW(g_app.window, L"Unable to start the solution loader.", L"Jooballin IDE", MB_OK | MB_ICONERROR);
    }
    update_status();
}

static void load_solution(String path) {
    if (!path.len || path.len >= PATH_CAPACITY) return;
    if (!editor_confirm_changes()) return;
    editor_clear_tabs();
    g_app.request_start = platform_ticks();
    memmove(g_app.path_utf8, path.data, path.len);
    g_app.path_utf8[path.len] = 0;
    g_app.loaded = 0;
    g_app.reveal_node = INVALID_INDEX;
    finder_reset_results();
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.expanding_all = g_app.collapsing_all = 0;
    g_app.retiring = g_app.inserted_count != 0;
    update_details(INVALID_INDEX);
    update_title();
    if (g_app.loader || g_app.retiring) {
        // The worker owns all solution arenas until its handle is signaled.
        // Coalesce repeated opens/reloads to the latest requested path.
        g_app.pending_load = 1;
        g_app.discard_load = 1;
        set_window_text_utf8(g_app.status, STR("Waiting for the previous load; latest solution queued..."));
    } else {
        start_load();
    }
}

static void finish_load(void) {
    if (!g_app.loader || WaitForSingleObject(g_app.loader, 0) != WAIT_OBJECT_0) return;
    g_app.loader = 0;
    if (g_app.pending_load) {
        start_load();
        return;
    }

    if (g_app.discard_load) {
        search_index_cancel(&g_app.search);
        g_app.view_nodes = 0;
        g_app.inserted_nodes = 0;
        memory_reset_solution(&g_app.memory);
        return;
    }
    g_app.loaded = g_app.load_ok;
    g_app.build_target = INVALID_INDEX;
    show_tree();
    g_app.ready_ms = platform_ticks_to_ms(platform_ticks() - g_app.request_start);
    update_details(g_app.loaded ? 0 : INVALID_INDEX);
    update_status();
    update_title();

    if (!g_app.loaded) {
        wchar_t message[1024];
        Arena* ui = &g_app.memory.ui;
        ArenaMark mark = arena_mark(ui);
        String text = str_concat(ui, STR("Unable to open solution:\n"), str_cstr(g_app.path_utf8));
        utf8_to_wide(text, message, 1024);
        arena_restore(mark);
        MessageBoxW(g_app.window, message, L"Jooballin IDE", MB_OK | MB_ICONERROR);
    }
}

static b32 reveal_step(void);
static void finder_poll(void);
static void apply_finder_theme(void);

static void work_slice(void) {
    build_poll();
    finder_poll();
    if (g_app.retiring) {
        u64 start = platform_ticks();
        u32 operations = 0;
        SendMessageW(g_app.treeview, WM_SETREDRAW, FALSE, 0);
        // Reverse insertion order guarantees children are deleted before their
        // parents, avoiding an unbounded recursive native DeleteAllItems.
        while (g_app.inserted_count && operations++ < 512) {
            u32 node = g_app.inserted_nodes[--g_app.inserted_count];
            TreeView_DeleteItem(g_app.treeview, g_app.view_nodes[node].item);
            if (platform_ticks_to_ms(platform_ticks() - start) >= 3.0) break;
        }
        SendMessageW(g_app.treeview, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_app.treeview, 0, FALSE);
        if (!g_app.inserted_count) {
            g_app.retiring = 0;
            if (g_app.pending_load) start_load();
            else {
                g_app.view_nodes = 0;
                g_app.inserted_nodes = 0;
                memory_reset_solution(&g_app.memory);
            }
        }
        return;
    }
    finish_load();
    if (!g_app.loaded) return;
    u64 start = platform_ticks();
    u32 operations = 0;
    while ((g_app.expanding_all || g_app.collapsing_all) && operations++ < 512) {
        if (g_app.expansion_cursor >= g_app.tree.count) {
            g_app.collapsing_all = 0;
            if (g_app.pending_head == INVALID_INDEX) g_app.expanding_all = 0;
            break;
        }
        u32 node = g_app.collapsing_all
                       ? g_app.tree.count - 1 - g_app.expansion_cursor++
                       : g_app.expansion_cursor++;
        if (g_app.collapsing_all) g_app.view_nodes[node].expand_requested = node == 0;
        HTREEITEM item = g_app.view_nodes[node].item;
        if (item) {
            if (g_app.collapsing_all) {
                if (node != 0) TreeView_Expand(g_app.treeview, item, TVE_COLLAPSE);
                else expand_item(item);
            } else {
                expand_item(item);
            }
        }
        if (platform_ticks_to_ms(platform_ticks() - start) >= 3.0) break;
    }
    if (g_app.pending_head != INVALID_INDEX) populate_slice();
    if (g_app.reveal_node != INVALID_INDEX) reveal_step();
}

static void load_solution_wide(const wchar_t* path) {
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    String utf8 = wide_to_utf8(ui, path);
    load_solution(utf8);
    arena_restore(mark);
}

static void open_dialog(void) {
    wchar_t* file = g_app.wide_buffer;
    file[0] = 0;
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.window;
    ofn.lpstrFilter = L"Solution Files (*.sln;*.slnx)\0*.sln;*.slnx\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = PATH_CAPACITY;
    ofn.lpstrTitle = L"Open Solution";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) load_solution_wide(file);
}

// ---------------------------------------------------------------------------
// Layout.

static void layout(void) {
    RECT client;
    GetClientRect(g_app.window, &client);
    SendMessageW(g_app.status, WM_SIZE, 0, 0);
    RECT status_rect;
    GetWindowRect(g_app.status, &status_rect);
    s32 status_height = status_rect.bottom - status_rect.top;
    s32 width = client.right - client.left;
    s32 height = client.bottom - client.top - status_height;
    if (height < 0) height = 0;

    s32 min_pane = 120;
    if (g_app.splitter_x > width - min_pane) g_app.splitter_x = width - min_pane;
    if (g_app.splitter_x < min_pane) g_app.splitter_x = min_pane;

    s32 left = g_app.splitter_x;
    HDC dc = GetDC(g_app.header);
    HFONT font = (HFONT)SendMessageW(g_app.header, WM_GETFONT, 0, 0);
    HGDIOBJ old_font = font ? SelectObject(dc, font) : 0;
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);
    s32 header_height = metrics.tmHeight + MulDiv(12, GetDeviceCaps(dc, LOGPIXELSY), 96);
    if (old_font) SelectObject(dc, old_font);
    ReleaseDC(g_app.header, dc);
    s32 tree_height = height - header_height;
    if (tree_height < 0) tree_height = 0;
    MoveWindow(g_app.header, 0, 0, left, header_height, TRUE);
    MoveWindow(g_app.treeview, 0, header_height, left, tree_height, TRUE);
    s32 right = left + SPLITTER_WIDTH;
    s32 right_width = width - right;
    if (right_width < 0) right_width = 0;
    HDC tabs_dc = GetDC(g_app.editor_tabs);
    s32 tabs_height = MAX(24, MulDiv(28, GetDeviceCaps(tabs_dc, LOGPIXELSY), 96));
    ReleaseDC(g_app.editor_tabs, tabs_dc);
    MoveWindow(g_app.editor_tabs, right, 0, right_width, tabs_height, TRUE);
    MoveWindow(g_app.details, right, tabs_height - 2, right_width, MAX(0, height - tabs_height + 2), TRUE);
}

static void set_font(HWND window) {
    if (g_app.font) SendMessageW(window, WM_SETFONT, (WPARAM)g_app.font, TRUE);
}

static b32 apply_theme(b32 light_mode) {
    COLORREF background = light_mode ? GetSysColor(COLOR_WINDOW) : RGB(30, 30, 30);
    COLORREF surface = light_mode ? GetSysColor(COLOR_BTNFACE) : RGB(45, 45, 48);
    HBRUSH background_brush = CreateSolidBrush(background);
    HBRUSH surface_brush = CreateSolidBrush(surface);
    if (!background_brush || !surface_brush) {
        if (background_brush) DeleteObject(background_brush);
        if (surface_brush) DeleteObject(surface_brush);
        return 0;
    }
    HBRUSH old_background = g_app.background_brush;
    HBRUSH old_surface = g_app.surface_brush;
    g_app.light_mode = light_mode;
    g_app.background_color = background;
    g_app.surface_color = surface;
    g_app.text_color = light_mode ? GetSysColor(COLOR_WINDOWTEXT) : RGB(230, 230, 230);
    g_app.background_brush = background_brush;
    g_app.surface_brush = surface_brush;

    SetWindowTheme(g_app.treeview, light_mode ? L"Explorer" : L"DarkMode_Explorer", 0);
    SetWindowTheme(g_app.editor_tabs, light_mode ? L"Explorer" : L"DarkMode_Explorer", 0);
    TreeView_SetBkColor(g_app.treeview, background);
    TreeView_SetTextColor(g_app.treeview, g_app.text_color);
    TreeView_SetLineColor(g_app.treeview, light_mode ? GetSysColor(COLOR_GRAYTEXT) : RGB(128, 128, 128));
    SetWindowTheme(g_app.details, light_mode ? 0 : L"DarkMode_Explorer", 0);
    SetWindowTheme(g_app.status, light_mode ? 0 : L"", light_mode ? 0 : L"");
    SendMessageW(g_app.status, SB_SETBKCOLOR, 0, surface);
    BOOL dark = !light_mode;
    // Older Windows versions simply reject these optional title-bar attributes.
    if (FAILED(DwmSetWindowAttribute(g_app.window, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_app.window, 19, &dark, sizeof(dark));
    }
    CheckMenuItem(GetMenu(g_app.window), CMD_DARK_MODE,
                  MF_BYCOMMAND | (light_mode ? MF_UNCHECKED : MF_CHECKED));
    RedrawWindow(g_app.window, 0, 0, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
    apply_finder_theme();
    if (old_background) DeleteObject(old_background);
    if (old_surface) DeleteObject(old_surface);
    return 1;
}

static LRESULT CALLBACK status_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                    UINT_PTR subclass_id, DWORD_PTR reference) {
    (void)reference;
    if (message == WM_PAINT && !g_app.light_mode && g_app.surface_brush) {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        RECT rect;
        GetClientRect(window, &rect);
        FillRect(dc, &rect, g_app.surface_brush);
        ArenaMark mark = arena_mark(&g_app.memory.ui);
        u32 length = LOWORD(SendMessageW(window, SB_GETTEXTLENGTHW, 0, 0));
        wchar_t* text = ARENA_PUSH_ARRAY(&g_app.memory.ui, wchar_t, length + 1);
        if (text) {
            SendMessageW(window, SB_GETTEXTW, 0, (LPARAM)text);
            HGDIOBJ old_font = g_app.font ? SelectObject(dc, g_app.font) : 0;
            SetTextColor(dc, g_app.text_color);
            SetBkMode(dc, TRANSPARENT);
            rect.left += 4;
            rect.right -= GetSystemMetrics(SM_CXVSCROLL);
            DrawTextW(dc, text, -1, &rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            if (old_font) SelectObject(dc, old_font);
        }
        arena_restore(mark);
        EndPaint(window, &paint);
        return 0;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, status_proc, subclass_id);
    return DefSubclassProc(window, message, wparam, lparam);
}

// ---------------------------------------------------------------------------
// Open Any File / Go To Symbol.

static b32 app_init_search(void) {
    SearchConfig config = search_default_config(platform_logical_processor_count());
    if (search_memory_required(config) > arena_remaining(&g_app.memory.search)) return 0;
    return search_init(&g_app.search, &g_app.memory.search, config);
}

static void app_shutdown_search(void) {
    search_shutdown(&g_app.search);
}

static b32 finder_visible(void) {
    return g_app.finder && IsWindowVisible(g_app.finder);
}

static void finder_layout(void);

static void finder_reset_results(void) {
    g_app.finder_count = g_app.finder_mode == FINDER_OUTPUT ? g_app.build_output_lines : 0;
    g_app.target_cursor = 0;
    g_app.finder_fresh = 1;
    if (g_app.finder_list) {
        ListView_SetItemCountEx(g_app.finder_list, g_app.finder_count, 0);
        InvalidateRect(g_app.finder_list, 0, TRUE);
    }
}

static void finder_set_status(const char* text) {
    if (!g_app.finder_status || strcmp(text, g_app.finder_status_text) == 0) return;
    snprintf(g_app.finder_status_text, sizeof(g_app.finder_status_text), "%s", text);
    set_window_text_utf8(g_app.finder_status, str_cstr(text));
    finder_layout();
}

static void finder_update_status(void) {
    char text[256];
    if (g_app.finder_mode == FINDER_OUTPUT) {
        snprintf(text, sizeof(text), "%s | bounded build/run output (latest 64 KiB)",
                 g_app.build_busy ? "Working in background; waiting for command/program exit" :
                 g_app.build_success ? "Completed successfully" : "Idle or failed");
        finder_set_status(text);
        return;
    }
    if (!g_app.loaded) {
        snprintf(text, sizeof(text), "%s", g_app.loader ? "Loading solution..." : "No solution is open.");
        finder_set_status(text);
        return;
    }
    if (g_app.finder_mode == FINDER_TARGETS) {
        snprintf(text, sizeof(text), "%u shown of %u targets%s%s | Enter selects; Ctrl+Shift+B builds; Ctrl+F5 runs",
                 g_app.finder_count, g_app.build_targets.count,
                 g_app.finder_searching ? " | searching" : "",
                 g_app.build_targets.truncated ? " | TRUNCATED" : "");
        finder_set_status(text);
        return;
    }
    SearchProgress progress;
    search_progress(&g_app.search, &progress);
    char matches[64];
    if (g_app.finder_count == SEARCH_MAX_RESULTS) snprintf(matches, sizeof(matches), "best %u matches", g_app.finder_count);
    else snprintf(matches, sizeof(matches), "%u match%s", g_app.finder_count, g_app.finder_count == 1 ? "" : "es");
    if (progress.state == SEARCH_STATE_INDEXING) {
        snprintf(text, sizeof(text), "%s%s | indexing %u of %u source files | %u files, %u symbols",
                 matches, g_app.finder_searching ? " so far" : "", progress.files_done, progress.source_files,
                 progress.files, progress.symbols);
    } else {
        snprintf(text, sizeof(text), "%s%s | %u files, %u symbols indexed%s", matches,
                 g_app.finder_searching ? " so far" : "", progress.files, progress.symbols,
                 progress.truncated ? " | TRUNCATED: index capacity exhausted" : "");
    }
    finder_set_status(text);
}

static void finder_post_query(void) {
    if (!g_app.finder_edit) return;
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    s32 length = GetWindowTextLengthW(g_app.finder_edit);
    wchar_t* wide = ARENA_PUSH_ARRAY(ui, wchar_t, length + 1);
    if (wide) {
        GetWindowTextW(g_app.finder_edit, wide, length + 1);
        String text = wide_to_utf8(ui, wide);
        if (g_app.finder_mode == FINDER_TARGETS) {
            snprintf(g_app.target_query, sizeof(g_app.target_query), "%.*s",
                     (int)text.len, text.data);
            finder_reset_results();
        } else if (g_app.finder_mode != FINDER_OUTPUT) {
            search_query(&g_app.search, (SearchMode)g_app.finder_mode, text);
        }
    }
    arena_restore(mark);
    g_app.finder_fresh = 1;
}

static void finder_select(s32 index) {
    if (!g_app.finder_count) return;
    if (index < 0) index = 0;
    if (index >= (s32)g_app.finder_count) index = (s32)g_app.finder_count - 1;
    ListView_SetItemState(g_app.finder_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetItemState(g_app.finder_list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(g_app.finder_list, index, FALSE);
}

static b32 target_matches(String text, String query) {
    if (!query.len) return 1;
    if (query.len > text.len) return 0;
    for (u32 i = 0; i <= text.len - query.len; ++i) {
        if (str_eq_nocase(str_make(text.data + i, query.len), query)) return 1;
    }
    return 0;
}

static void target_picker_poll(void) {
    if (!g_app.loaded) return;
    u32 before = g_app.finder_count;
    u64 start = platform_ticks();
    for (u32 work = 0; work < 256 && g_app.target_cursor < g_app.build_targets.count &&
                           g_app.finder_count < SEARCH_MAX_RESULTS; ++work) {
        u32 index = g_app.target_cursor++;
        BuildTarget* target = &g_app.build_targets.targets[index];
        String query = str_cstr(g_app.target_query);
        if (target->project < g_app.sol.project_count &&
            (target_matches(g_app.sol.projects[target->project].name, query) ||
             target_matches(target->configuration, query) || target_matches(target->platform, query))) {
            g_app.finder_results[g_app.finder_count++].item = index;
        }
        if (platform_ticks_to_ms(platform_ticks() - start) >= 2.0) break;
    }
    g_app.finder_searching = g_app.target_cursor < g_app.build_targets.count &&
                             g_app.finder_count < SEARCH_MAX_RESULTS;
    if (before != g_app.finder_count) {
        ListView_SetItemCountEx(g_app.finder_list, g_app.finder_count, LVSICF_NOSCROLL);
        if (!before) finder_select(0);
        InvalidateRect(g_app.finder_list, 0, FALSE);
    }
}

// Pulls new results from the search thread (called by the work timer).
static void finder_poll(void) {
    if (!finder_visible()) return;
    if (g_app.finder_mode == FINDER_TARGETS || g_app.finder_mode == FINDER_OUTPUT) {
        if (g_app.finder_mode == FINDER_TARGETS) target_picker_poll();
        finder_update_status();
        return;
    }
    if (g_app.loaded) {
        u32 version = 0;
        b32 searching = 0;
        if (atomic_load_u32(&g_app.search.results_version) != g_app.finder_version || g_app.finder_searching) {
            u32 count = search_results(&g_app.search, g_app.finder_results, SEARCH_MAX_RESULTS, &version, &searching);
            if (version != g_app.finder_version) {
                s32 selected = ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED);
                g_app.finder_version = version;
                g_app.finder_count = count;
                ListView_SetItemCountEx(g_app.finder_list, count, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
                InvalidateRect(g_app.finder_list, 0, FALSE);
                if (g_app.finder_fresh || selected < 0) {
                    finder_select(0);
                    if (count) g_app.finder_fresh = 0;
                } else if (selected >= (s32)count) {
                    finder_select((s32)count - 1);
                }
            }
            g_app.finder_searching = searching;
        }
    }
    finder_update_status();
}

static s32 finder_pixels(s32 value) {
    HDC dc = GetDC(g_app.finder);
    s32 dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(g_app.finder, dc);
    return MulDiv(value, dpi, 96);
}

static RECT finder_frame(s32 width, s32 height) {
    RECT frame = { 0, 0, finder_pixels(width), finder_pixels(height) };
    AdjustWindowRectEx(&frame, WS_POPUP | WS_CAPTION | WS_THICKFRAME, FALSE, WS_EX_TOOLWINDOW);
    return frame;
}

static RECT finder_work_area(HWND owner) {
    MONITORINFO monitor;
    ZeroMemory(&monitor, sizeof(monitor));
    monitor.cbSize = sizeof(monitor);
    GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor);
    return monitor.rcWork;
}

static void finder_layout(void) {
    if (!g_app.finder) return;
    RECT client;
    GetClientRect(g_app.finder, &client);
    s32 width = client.right - client.left;
    s32 height = client.bottom - client.top;
    s32 pad = finder_pixels(12);
    s32 gap = finder_pixels(8);
    s32 content_width = MAX(1, width - 2 * pad);
    HDC dc = GetDC(g_app.finder_status);
    HGDIOBJ old_font = g_app.font ? SelectObject(dc, g_app.font) : 0;
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);
    wchar_t status[256];
    GetWindowTextW(g_app.finder_status, status, ARRAY_COUNT(status));
    RECT text = { 0, 0, content_width, 0 };
    DrawTextW(dc, status, -1, &text, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    if (old_font) SelectObject(dc, old_font);
    ReleaseDC(g_app.finder_status, dc);
    s32 edit_height = MAX(finder_pixels(34), metrics.tmHeight + finder_pixels(12));
    s32 status_height = MAX(metrics.tmHeight, text.bottom);
    MoveWindow(g_app.finder_edit, pad, pad, content_width, edit_height, TRUE);
    s32 list_top = pad + edit_height + gap;
    s32 list_height = height - list_top - gap - status_height - pad;
    if (list_height < 0) list_height = 0;
    MoveWindow(g_app.finder_list, pad, list_top, content_width, list_height, TRUE);
    MoveWindow(g_app.finder_status, pad, list_top + list_height + gap, content_width, status_height, TRUE);
    RECT list_client;
    GetClientRect(g_app.finder_list, &list_client);
    s32 list_width = MAX(0, list_client.right);
    s32 first = g_app.finder_mode == FINDER_OUTPUT ? list_width :
                 list_width * (g_app.finder_mode == SEARCH_FILES ? 28 : 38) / 100;
    s32 second = g_app.finder_mode == FINDER_OUTPUT ? 0 :
                  list_width * (g_app.finder_mode == SEARCH_FILES ? 20 : 18) / 100;
    ListView_SetColumnWidth(g_app.finder_list, 0, first);
    ListView_SetColumnWidth(g_app.finder_list, 1, second);
    ListView_SetColumnWidth(g_app.finder_list, 2, list_width - first - second);
}

static void finder_hide(void) {
    if (finder_visible()) ShowWindow(g_app.finder, SW_HIDE);
}

static void show_finder(u32 mode) {
    if (!g_app.finder) return;
    b32 switched = g_app.finder_mode != (u32)mode;
    g_app.finder_mode = (u32)mode;
    SendMessageW(g_app.finder_edit, EM_SETREADONLY, mode == FINDER_OUTPUT, 0);
    SendMessageW(g_app.finder_edit, EM_SETCUEBANNER, TRUE,
                 (LPARAM)(mode == FINDER_TARGETS ? L"Select a build/run target: filter by project, configuration or platform" :
                          mode == FINDER_OUTPUT ? L"Build/run output (read only)" :
                          mode == SEARCH_FILES ? L"Open any file: type a name or part of a path"
                                               : L"Go to symbol: type a name, or Type::member"));
    if (switched) SetWindowTextW(g_app.finder_edit, L""); // EN_CHANGE posts the (empty) query
    SetWindowTextW(g_app.finder, mode == FINDER_TARGETS ? L"Select Build/Run Target" :
                                mode == FINDER_OUTPUT ? L"Build/Run Output" :
                                mode == SEARCH_FILES ? L"Open Any File" : L"Go To Symbol");
    const wchar_t* labels[3] = {
        mode == FINDER_TARGETS ? L"Project" : mode == FINDER_OUTPUT ? L"Output" : mode == SEARCH_FILES ? L"File" : L"Symbol",
        mode == FINDER_TARGETS ? L"Configuration" : mode == FINDER_OUTPUT ? L"" : mode == SEARCH_FILES ? L"Project" : L"Kind",
        mode == FINDER_TARGETS ? L"Platform / Run eligibility" : mode == FINDER_OUTPUT ? L"" : mode == SEARCH_FILES ? L"Folder" : L"Location",
    };
    for (s32 column = 0; column < 3; ++column) {
        LVCOLUMNW info;
        ZeroMemory(&info, sizeof(info));
        info.mask = LVCF_TEXT;
        info.pszText = (wchar_t*)labels[column];
        ListView_SetColumn(g_app.finder_list, column, &info);
    }
    RECT frame;
    GetWindowRect(g_app.window, &frame);
    RECT work = finder_work_area(g_app.window);
    RECT desired = finder_frame(FINDER_WIDTH, FINDER_HEIGHT);
    s32 width = desired.right - desired.left;
    s32 height = desired.bottom - desired.top;
    if (g_app.finder_positioned) {
        GetWindowRect(g_app.finder, &frame);
        width = frame.right - frame.left;
        height = frame.bottom - frame.top;
    }
    width = MIN(width, work.right - work.left);
    height = MIN(height, work.bottom - work.top);
    s32 x = g_app.finder_positioned ? frame.left : frame.left + (frame.right - frame.left - width) / 2;
    s32 y = g_app.finder_positioned ? frame.top : frame.top + finder_pixels(60);
    x = MAX(work.left, MIN(x, work.right - width));
    y = MAX(work.top, MIN(y, work.bottom - height));
    SetWindowPos(g_app.finder, HWND_TOP, x, y, width, height, SWP_SHOWWINDOW);
    g_app.finder_positioned = 1;
    finder_layout();
    SetForegroundWindow(g_app.finder);
    SetFocus(g_app.finder_edit);
    SendMessageW(g_app.finder_edit, EM_SETSEL, 0, -1);
    finder_post_query();
    if (mode == FINDER_OUTPUT) {
        g_app.finder_count = g_app.build_output_lines;
        ListView_SetItemCountEx(g_app.finder_list, g_app.finder_count, 0);
        InvalidateRect(g_app.finder_list, 0, FALSE);
    }
    finder_poll();
}

static void build_poll(void) {
    if (!g_app.build_executor) return;
    b32 was_busy = g_app.build_busy;
    if (!build_executor_poll(g_app.build_executor, g_app.build_output,
                             sizeof(g_app.build_output), &g_app.build_busy, &g_app.build_success)) return;
    u32 lines = 0;
    if (g_app.build_output[0]) {
        g_app.build_output_offsets[lines++] = 0;
        for (u32 i = 0; g_app.build_output[i]; ++i) {
            if (g_app.build_output[i] == '\n' && g_app.build_output[i + 1]) {
                g_app.build_output_offsets[lines++ % ARRAY_COUNT(g_app.build_output_offsets)] = i + 1;
            }
        }
    }
    g_app.build_output_lines = MIN(lines, (u32)ARRAY_COUNT(g_app.build_output_offsets));
    g_app.build_output_first_line = lines > ARRAY_COUNT(g_app.build_output_offsets)
                                      ? lines % (u32)ARRAY_COUNT(g_app.build_output_offsets) : 0;
    if (finder_visible() && g_app.finder_mode == FINDER_OUTPUT) {
        g_app.finder_count = g_app.build_output_lines;
        ListView_SetItemCountEx(g_app.finder_list, g_app.finder_count, LVSICF_NOSCROLL);
        InvalidateRect(g_app.finder_list, 0, FALSE);
        finder_update_status();
    }
    if (was_busy && !g_app.build_busy) {
        set_window_text_utf8(g_app.status, g_app.build_success
                             ? STR("Build/run completed successfully. Build > Output shows details.")
                             : STR("Build/run failed. Build > Output shows details."));
    }
}

static void build_start(b32 run) {
    if (!g_app.loaded || g_app.loader || g_app.retiring) return;
    if (g_app.build_busy) {
        show_finder(FINDER_OUTPUT);
        return;
    }
    if (!g_app.build_executor) {
        set_window_text_utf8(g_app.status, STR("Build execution is unavailable: startup resources could not be created."));
        return;
    }
    if (g_app.build_target >= g_app.build_targets.count) {
        show_finder(FINDER_TARGETS);
        return;
    }
    if (!editor_capture_active()) return;
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) {
        if (g_app.editor_tab_list[i].dirty && !editor_save_tab(i)) return;
    }
    if (!build_executor_submit(g_app.build_executor, &g_app.sol,
                                &g_app.build_targets.targets[g_app.build_target], run)) {
        set_window_text_utf8(g_app.status, STR("Cannot submit build/run: busy, unsupported or unsafe arguments. See Build > Output."));
        return;
    }
    g_app.build_busy = 1;
    set_window_text_utf8(g_app.status, run ? STR("Building and launching in background...") : STR("Building in background..."));
    show_finder(FINDER_OUTPUT);
}

// Selects `node` in the tree, inserting its ancestors first when needed.
// Returns 1 when done.
static b32 reveal_step(void) {
    u32 node = g_app.reveal_node;
    if (node == INVALID_INDEX) return 1;
    if (!g_app.loaded || node >= g_app.tree.count || !g_app.view_nodes) {
        g_app.reveal_node = INVALID_INDEX;
        return 1;
    }
    if (!g_app.view_nodes[node].item) {
        // Find the closest ancestor that has a native item and expand it.
        u32 missing = node;
        u32 guard = 0;
        while (missing != 0 && guard++ < g_app.tree.count) {
            u32 parent = g_app.tree.nodes[missing].parent;
            if (parent >= g_app.tree.count) break;
            if (g_app.view_nodes[parent].item) {
                // Expanding queues the children; populate_slice inserts them.
                HTREEITEM item = g_app.view_nodes[parent].item;
                if (!(TreeView_GetItemState(g_app.treeview, item, TVIS_EXPANDED) & TVIS_EXPANDED)) expand_item(item);
                break;
            }
            missing = parent;
        }
        if (!g_app.view_nodes[node].item) {
            // Give up instead of spinning if nothing can make progress.
            if (platform_ticks_to_ms(platform_ticks() - g_app.reveal_start) > 10000.0) g_app.reveal_node = INVALID_INDEX;
            return 0;
        }
    }
    HTREEITEM item = g_app.view_nodes[node].item;
    g_app.reveal_node = INVALID_INDEX;
    for (u32 p = g_app.tree.nodes[node].parent; p < g_app.tree.count; p = g_app.tree.nodes[p].parent) {
        if (g_app.view_nodes[p].item) expand_item(g_app.view_nodes[p].item);
        if (p == 0) break;
    }
    TreeView_SelectItem(g_app.treeview, item);
    TreeView_EnsureVisible(g_app.treeview, item);
    if (g_app.reveal_line) {
        // Show the declaration a few lines below the top of the preview.
        s32 line = (s32)g_app.reveal_line - 1;
        s32 lines = (s32)SendMessageW(g_app.details, EM_GETLINECOUNT, 0, 0);
        if (line < lines) {
            s32 start = (s32)SendMessageW(g_app.details, EM_LINEINDEX, (WPARAM)line, 0);
            s32 length = (s32)SendMessageW(g_app.details, EM_LINELENGTH, (WPARAM)start, 0);
            SetFocus(g_app.details);
            SendMessageW(g_app.details, EM_SETSEL, (WPARAM)start, (LPARAM)(start + length));
            s32 first = (s32)SendMessageW(g_app.details, EM_GETFIRSTVISIBLELINE, 0, 0);
            s32 target = line > 5 ? line - 5 : 0;
            SendMessageW(g_app.details, EM_LINESCROLL, 0, (LPARAM)(target - first));
        }
    } else {
        SetFocus(g_app.treeview);
    }
    return 1;
}

static void finder_open(s32 index) {
    if (g_app.finder_mode == FINDER_OUTPUT) return;
    if (!g_app.loaded || index < 0 || (u32)index >= g_app.finder_count) return;
    if (g_app.finder_mode == FINDER_TARGETS) {
        u32 target = g_app.finder_results[index].item;
        if (target >= g_app.build_targets.count) return;
        g_app.build_target = target;
        finder_hide();
        SetForegroundWindow(g_app.window);
        const BuildTarget* selected = &g_app.build_targets.targets[target];
        const Project* project = &g_app.sol.projects[selected->project];
        char text[1024];
        snprintf(text, sizeof(text), "Target: %.*s | %.*s | %.*s | Ctrl+Shift+B builds; Ctrl+F5 builds and runs",
                 (int)project->name.len, project->name.data,
                 (int)selected->configuration.len, selected->configuration.data,
                 (int)selected->platform.len, selected->platform.data);
        set_window_text_utf8(g_app.status, str_cstr(text));
        return;
    }
    SearchIndex* x = &g_app.search;
    u32 item = g_app.finder_results[index].item;
    u32 file = item;
    u32 line = 0;
    if (g_app.finder_mode == SEARCH_SYMBOLS) {
        if (item >= atomic_load_u32(&x->symbol_count)) return;
        file = x->symbol_file[item];
        line = x->symbol_line[item];
    }
    if (file >= x->file_count) return;
    finder_hide();
    SetForegroundWindow(g_app.window);
    g_app.reveal_node = x->file_node[file];
    g_app.reveal_line = line;
    g_app.reveal_start = platform_ticks();
    reveal_step();
}

static void finder_display_text(u32 index, u32 column, wchar_t* out, int capacity) {
    if (capacity <= 0) return;
    out[0] = 0;
    if (g_app.finder_mode == FINDER_OUTPUT) {
        if (column || index >= g_app.build_output_lines) return;
        u32 slot = (g_app.build_output_first_line + index) % (u32)ARRAY_COUNT(g_app.build_output_offsets);
        const char* line = g_app.build_output + g_app.build_output_offsets[slot];
        const char* end = strchr(line, '\n');
        u32 length = end ? (u32)(end - line) : (u32)strlen(line);
        if (length && line[length - 1] == '\r') --length;
        utf8_to_wide(str_make(line, MIN(length, (u32)capacity - 1)), out, capacity);
        return;
    }
    if (!g_app.loaded || index >= g_app.finder_count) return;
    SearchIndex* x = &g_app.search;
    u32 item = g_app.finder_results[index].item;
    char text[1024];
    text[0] = 0;
    if (g_app.finder_mode == FINDER_TARGETS) {
        if (item >= g_app.build_targets.count) return;
        const BuildTarget* target = &g_app.build_targets.targets[item];
        if (target->project >= g_app.sol.project_count) return;
        if (column == 0) utf8_to_wide(g_app.sol.projects[target->project].name, out, capacity);
        else if (column == 1) utf8_to_wide(target->configuration, out, capacity);
        else {
            snprintf(text, sizeof(text), "%.*s | %s", (int)target->platform.len, target->platform.data,
                     target->runnable ? "executable candidate (evaluated on Run)" : "build / evaluate on Run");
            utf8_to_wide(str_cstr(text), out, capacity);
        }
        return;
    }
    if (g_app.finder_mode == SEARCH_FILES) {
        if (item >= x->file_count) return;
        String value = column == 0 ? search_file_name(x, item)
                     : column == 1 ? search_file_project(x, item)
                                   : path_directory(search_file_path(x, item));
        utf8_to_wide(value, out, capacity);
        return;
    }
    if (item >= atomic_load_u32(&x->symbol_count)) return;
    if (column == 0) {
        String name = search_symbol_name(x, item);
        u32 parent = x->symbol_parent[item];
        String outer = parent < item ? search_symbol_name(x, parent) : str_make("", 0);
        const char* sep = x->symbol_kind[item] == SYMBOL_NAMESPACE || !outer.len ? "" : "::";
        if (x->symbol_kind[item] == SYMBOL_NAMESPACE) outer = str_make("", 0);
        snprintf(text, sizeof(text), "%.*s%s%.*s", (int)outer.len, outer.data, sep, (int)name.len, name.data);
    } else if (column == 1) {
        u32 kind = x->symbol_kind[item];
        u32 parent = x->symbol_parent[item];
        u32 outer = parent < item ? (u32)x->symbol_kind[parent] : (u32)SYMBOL_KIND_COUNT;
        b32 member = outer == SYMBOL_CLASS || outer == SYMBOL_STRUCT || outer == SYMBOL_UNION || outer == SYMBOL_INTERFACE;
        if (member && kind == SYMBOL_VARIABLE) snprintf(text, sizeof(text), "member variable");
        else if (member && kind == SYMBOL_FUNCTION) snprintf(text, sizeof(text), "member function");
        else snprintf(text, sizeof(text), "%s", symbol_kind_name(kind));
    } else {
        String file = search_file_name(x, x->symbol_file[item]);
        String project = search_file_project(x, x->symbol_file[item]);
        snprintf(text, sizeof(text), "%.*s:%u%s%.*s", (int)file.len, file.data, x->symbol_line[item],
                 project.len ? "  -  " : "", (int)project.len, project.data);
    }
    utf8_to_wide(str_cstr(text), out, capacity);
}

static LRESULT CALLBACK finder_edit_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                         UINT_PTR subclass_id, DWORD_PTR reference) {
    (void)reference;
    if (message == WM_KEYDOWN) {
        s32 selected = ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED);
        s32 page = ListView_GetCountPerPage(g_app.finder_list);
        if (page < 1) page = 1;
        switch (wparam) {
            case VK_DOWN:  finder_select(selected + 1); return 0;
            case VK_UP:    finder_select(selected - 1); return 0;
            case VK_NEXT:  finder_select(selected + page); return 0;
            case VK_PRIOR: finder_select(selected - page); return 0;
            case VK_RETURN: finder_open(selected < 0 ? 0 : selected); return 0;
            case VK_ESCAPE: finder_hide(); SetFocus(g_app.treeview); return 0;
        }
    }
    if (message == WM_CHAR && (wparam == '\r' || wparam == 27 || wparam == '\n')) return 0; // no beep
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, finder_edit_proc, subclass_id);
    return DefSubclassProc(window, message, wparam, lparam);
}

static LRESULT CALLBACK finder_list_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                         UINT_PTR subclass_id, DWORD_PTR reference) {
    (void)reference;
    if (message == WM_NOTIFY) {
        NMHDR* header = (NMHDR*)lparam;
        if (header->hwndFrom == ListView_GetHeader(window) &&
            header->code == NM_CUSTOMDRAW && g_app.surface_brush) {
            NMCUSTOMDRAW* draw = (NMCUSTOMDRAW*)lparam;
            if (draw->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (draw->dwDrawStage == CDDS_ITEMPREPAINT) {
                wchar_t text[64] = {};
                HDITEMW item;
                ZeroMemory(&item, sizeof(item));
                item.mask = HDI_TEXT;
                item.pszText = text;
                item.cchTextMax = ARRAY_COUNT(text);
                Header_GetItem(header->hwndFrom, (int)draw->dwItemSpec, &item);
                FillRect(draw->hdc, &draw->rc, g_app.surface_brush);
                SetTextColor(draw->hdc, g_app.text_color);
                SetBkMode(draw->hdc, TRANSPARENT);
                RECT rect = draw->rc;
                rect.left += finder_pixels(8);
                rect.right -= finder_pixels(8);
                DrawTextW(draw->hdc, text, -1, &rect, DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                          DT_END_ELLIPSIS | DT_NOPREFIX);
                return CDRF_SKIPDEFAULT;
            }
        }
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, finder_list_proc, subclass_id);
    return DefSubclassProc(window, message, wparam, lparam);
}

static LRESULT CALLBACK finder_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_GETMINMAXINFO: {
            RECT frame = finder_frame(720, 400);
            RECT work = finder_work_area(window);
            MINMAXINFO* info = (MINMAXINFO*)lparam;
            info->ptMinTrackSize.x = MIN(frame.right - frame.left, work.right - work.left);
            info->ptMinTrackSize.y = MIN(frame.bottom - frame.top, work.bottom - work.top);
            return 0;
        }
        case WM_SIZE:
            finder_layout();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wparam) == WA_INACTIVE) finder_hide();
            else SetFocus(g_app.finder_edit);
            return 0;
        case WM_CLOSE:
            finder_hide();
            return 0;
        case WM_COMMAND:
            if (LOWORD(wparam) == ID_FINDER_EDIT && HIWORD(wparam) == EN_CHANGE) {
                finder_post_query();
                return 0;
            }
            break;
        case WM_NOTIFY: {
            NMHDR* header = (NMHDR*)lparam;
            if (header->idFrom != ID_FINDER_LIST) break;
            if (header->code == LVN_GETDISPINFOW) {
                NMLVDISPINFOW* info = (NMLVDISPINFOW*)lparam;
                if (info->item.mask & LVIF_TEXT) {
                    finder_display_text((u32)info->item.iItem, (u32)info->item.iSubItem, info->item.pszText,
                                        info->item.cchTextMax);
                }
                return 0;
            }
            if (header->code == LVN_ITEMACTIVATE) {
                finder_open(((NMITEMACTIVATE*)lparam)->iItem);
                return 0;
            }
            break;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            if (g_app.background_brush) {
                HDC dc = (HDC)wparam;
                b32 status = (HWND)lparam == g_app.finder_status;
                SetTextColor(dc, g_app.text_color);
                SetBkColor(dc, status ? g_app.surface_color : g_app.background_color);
                return (LRESULT)(status ? g_app.surface_brush : g_app.background_brush);
            }
            break;
        case WM_ERASEBKGND:
            if (g_app.surface_brush) {
                RECT rect;
                GetClientRect(window, &rect);
                FillRect((HDC)wparam, &rect, g_app.surface_brush);
                return 1;
            }
            break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static void create_finder(HWND owner) {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = finder_proc;
    wc.hInstance = g_app.instance;
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"JooballinIDEFinder";
    RegisterClassExW(&wc); // fails harmlessly when already registered
    g_app.finder = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP | WS_CAPTION | WS_THICKFRAME,
                                   0, 0, FINDER_WIDTH, FINDER_HEIGHT, owner, 0, g_app.instance, 0);
    if (!g_app.finder) return;
    g_app.finder_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                        0, 0, 0, 0, g_app.finder, (HMENU)(INT_PTR)ID_FINDER_EDIT, g_app.instance, 0);
    g_app.finder_list = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_OWNERDATA | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, g_app.finder, (HMENU)(INT_PTR)ID_FINDER_LIST, g_app.instance, 0);
    g_app.finder_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                          0, 0, 0, 0, g_app.finder, (HMENU)(INT_PTR)ID_FINDER_STATUS, g_app.instance, 0);
    ListView_SetExtendedListViewStyle(g_app.finder_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    for (int column = 0; column < 3; ++column) {
        LVCOLUMNW info;
        ZeroMemory(&info, sizeof(info));
        info.mask = LVCF_WIDTH | LVCF_SUBITEM;
        info.cx = 200;
        info.iSubItem = column;
        ListView_InsertColumn(g_app.finder_list, column, &info);
    }
    set_font(g_app.finder_edit);
    set_font(g_app.finder_list);
    set_font(g_app.finder_status);
    SetWindowSubclass(g_app.finder_edit, finder_edit_proc, 1, 0);
    SetWindowSubclass(g_app.finder_list, finder_list_proc, 1, 0);
    finder_layout();
}

static void apply_finder_theme(void) {
    if (!g_app.finder_list) return;
    SetWindowTheme(g_app.finder_list, g_app.light_mode ? L"Explorer" : L"DarkMode_Explorer", 0);
    ListView_SetBkColor(g_app.finder_list, g_app.background_color);
    ListView_SetTextBkColor(g_app.finder_list, g_app.background_color);
    ListView_SetTextColor(g_app.finder_list, g_app.text_color);
    BOOL dark = !g_app.light_mode;
    if (FAILED(DwmSetWindowAttribute(g_app.finder, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_app.finder, 19, &dark, sizeof(dark));
    }
    RedrawWindow(g_app.finder, 0, 0, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static HACCEL create_accelerators(void) {
    ACCEL accels[10];
    accels[0].fVirt = FVIRTKEY | FCONTROL; accels[0].key = 'O';    accels[0].cmd = CMD_OPEN;
    accels[1].fVirt = FVIRTKEY;            accels[1].key = VK_F5;  accels[1].cmd = CMD_RELOAD;
    accels[2].fVirt = FVIRTKEY | FCONTROL; accels[2].key = 'R';    accels[2].cmd = CMD_RELOAD;
    accels[3].fVirt = FVIRTKEY | FALT | FSHIFT; accels[3].key = 'O'; accels[3].cmd = CMD_GOTO_FILE;
    accels[4].fVirt = FVIRTKEY | FALT | FSHIFT; accels[4].key = 'S'; accels[4].cmd = CMD_GOTO_SYMBOL;
    accels[5].fVirt = FVIRTKEY | FCONTROL; accels[5].key = 'S'; accels[5].cmd = CMD_SAVE;
    accels[6].fVirt = FVIRTKEY | FCONTROL; accels[6].key = 'W'; accels[6].cmd = CMD_CLOSE_TAB;
    accels[7].fVirt = FVIRTKEY | FCONTROL | FSHIFT; accels[7].key = 'B'; accels[7].cmd = CMD_BUILD;
    accels[8].fVirt = FVIRTKEY | FCONTROL; accels[8].key = VK_F5; accels[8].cmd = CMD_RUN;
    accels[9].fVirt = FVIRTKEY | FCONTROL | FALT; accels[9].key = 'B'; accels[9].cmd = CMD_BUILD_TARGET;
    return CreateAcceleratorTableW(accels, ARRAY_COUNT(accels));
}

static void create_children(HWND window) {
    NONCLIENTMETRICSW metrics;
    ZeroMemory(&metrics, sizeof(metrics));
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
        g_app.font = CreateFontIndirectW(&metrics.lfMessageFont);
    }

    g_app.header = CreateWindowExW(0, L"STATIC", L"  Solution Explorer",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                   0, 0, 0, 0, window, 0, g_app.instance, 0);
    g_app.treeview = CreateWindowExW(
        0, WC_TREEVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT |
            TVS_SHOWSELALWAYS | TVS_DISABLEDRAGDROP,
        0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_TREE, g_app.instance, 0);
    g_app.editor_tabs = CreateWindowExW(
        0, WC_TABCONTROLW, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP,
        0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_EDITOR_TABS, g_app.instance, 0);
    g_app.details = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE |
            ES_AUTOVSCROLL | ES_AUTOHSCROLL,
        0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_DETAILS, g_app.instance, 0);
    SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
    SendMessageW(g_app.details, EM_SETLIMITTEXT, (WPARAM)TEXT_PREVIEW_MAX_BYTES, 0);
    g_app.status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                                   0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_STATUS, g_app.instance, 0);

    SetWindowTheme(g_app.treeview, L"Explorer", 0);
    TreeView_SetExtendedStyle(g_app.treeview, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    set_font(g_app.header);
    set_font(g_app.treeview);
    set_font(g_app.editor_tabs);
    set_font(g_app.details);
    set_font(g_app.status);
    SetWindowSubclass(g_app.status, status_proc, 1, 0);
    init_icons();

    HMENU menu = CreateMenu();
    HMENU file_menu = CreatePopupMenu();
    AppendMenuW(file_menu, MF_STRING, CMD_OPEN, L"&Open Solution...\tCtrl+O");
    AppendMenuW(file_menu, MF_STRING, CMD_RELOAD, L"&Reload Solution\tF5");
    AppendMenuW(file_menu, MF_STRING, CMD_CLOSE, L"&Close Solution");
    AppendMenuW(file_menu, MF_STRING, CMD_SAVE, L"&Save File\tCtrl+S");
    AppendMenuW(file_menu, MF_STRING, CMD_CLOSE_TAB, L"&Close Tab\tCtrl+W");
    AppendMenuW(file_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(file_menu, MF_STRING, CMD_GOTO_FILE, L"Open &Any File...\tAlt+Shift+O");
    AppendMenuW(file_menu, MF_STRING, CMD_GOTO_SYMBOL, L"Go To &Symbol...\tAlt+Shift+S");
    AppendMenuW(file_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(file_menu, MF_STRING, CMD_EXIT, L"E&xit\tAlt+F4");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)file_menu, L"&File");
    HMENU view_menu = CreatePopupMenu();
    AppendMenuW(view_menu, MF_STRING, CMD_EXPAND_ALL, L"&Expand All");
    AppendMenuW(view_menu, MF_STRING, CMD_COLLAPSE_ALL, L"&Collapse All");
    AppendMenuW(view_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(view_menu, MF_STRING, CMD_DARK_MODE, L"&Dark Mode");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)view_menu, L"&View");
    HMENU build_menu = CreatePopupMenu();
    AppendMenuW(build_menu, MF_STRING, CMD_BUILD_TARGET, L"Select &Target...\tCtrl+Alt+B");
    AppendMenuW(build_menu, MF_STRING, CMD_BUILD, L"&Build Target\tCtrl+Shift+B");
    AppendMenuW(build_menu, MF_STRING, CMD_RUN, L"Build and &Run\tCtrl+F5");
    AppendMenuW(build_menu, MF_STRING, CMD_BUILD_OUTPUT, L"&Output");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)build_menu, L"&Build");
    HMENU help_menu = CreatePopupMenu();
    AppendMenuW(help_menu, MF_STRING, CMD_ABOUT, L"&About");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)help_menu, L"&Help");
    SetMenu(window, menu);
    create_finder(window);
    apply_theme(0);

    DragAcceptFiles(window, TRUE);
}

// ---------------------------------------------------------------------------
// Window procedure.

static LRESULT on_notify(NMHDR* header) {
    if (header->idFrom == ID_EDITOR_TABS) {
        if (header->code == TCN_SELCHANGE) {
            s32 selected = TabCtrl_GetCurSel(g_app.editor_tabs);
            if (selected >= 0 && !editor_select_tab((u32)selected) &&
                g_app.active_editor_tab < g_app.editor_tab_count) {
                TabCtrl_SetCurSel(g_app.editor_tabs, (int)g_app.active_editor_tab);
            }
        } else if (header->code == NM_CLICK) {
            s32 selected = TabCtrl_GetCurSel(g_app.editor_tabs);
            if (selected >= 0 && (u32)selected == g_app.active_editor_tab &&
                g_app.editor_node == INVALID_INDEX) {
                editor_select_tab((u32)selected);
            }
        }
        return 0;
    }
    if (header->idFrom != ID_TREE) return 0;
    switch (header->code) {
        case TVN_GETDISPINFOW: {
            NMTVDISPINFOW* info = (NMTVDISPINFOW*)header;
            u32 node = (u32)info->item.lParam;
            if (!g_app.loaded || node >= g_app.tree.count) return 0;
            if (info->item.mask & TVIF_TEXT) {
                utf8_to_wide(g_app.tree.nodes[node].label, info->item.pszText, info->item.cchTextMax);
            }
            if (info->item.mask & (TVIF_IMAGE | TVIF_SELECTEDIMAGE)) {
                b32 expanded = (TreeView_GetItemState(g_app.treeview, info->item.hItem, TVIS_EXPANDED) & TVIS_EXPANDED) != 0;
                s32 image = node_icon(node, expanded);
                info->item.iImage = image;
                info->item.iSelectedImage = image;
            }
            return 0;
        }
        case TVN_ITEMEXPANDINGW: {
            NMTREEVIEWW* tv = (NMTREEVIEWW*)header;
            if (!g_app.loaded) return 0;
            u32 node = (u32)tv->itemNew.lParam;
            if (node >= g_app.tree.count) return 0;
            g_app.view_nodes[node].expand_requested = (tv->action & TVE_EXPAND) != 0;
            if (tv->action & TVE_EXPAND) {
                HTREEITEM previous = g_app.expanding_item;
                g_app.expanding_item = tv->itemNew.hItem;
                populate_children(tv->itemNew.hItem, node);
                populate_slice();
                g_app.expanding_item = previous;
            }
            return 0;
        }
        case TVN_SELCHANGEDW: {
            NMTREEVIEWW* tv = (NMTREEVIEWW*)header;
            u32 node = (u32)tv->itemNew.lParam;
            update_details(node);
            return 0;
        }
    }
    return 0;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_CREATE:
            g_app.window = window;
            create_children(window);
            return 0;
        case WM_SIZE:
            layout();
            return 0;
        case WM_TIMER:
            if (wparam == WORK_TIMER) work_slice();
            return 0;
        case WM_INITMENUPOPUP: {
            HMENU menu = GetMenu(window);
            b32 available = g_app.loaded && !g_app.loader && !g_app.retiring;
            EnableMenuItem(menu, CMD_BUILD_TARGET, MF_BYCOMMAND | (available ? MF_ENABLED : MF_GRAYED));
            b32 can_build = available && g_app.build_executor && !g_app.build_busy;
            EnableMenuItem(menu, CMD_BUILD, MF_BYCOMMAND | (can_build ? MF_ENABLED : MF_GRAYED));
            EnableMenuItem(menu, CMD_RUN, MF_BYCOMMAND | (can_build ? MF_ENABLED : MF_GRAYED));
            return 0;
        }
        case WM_GETMINMAXINFO: {
            MINMAXINFO* info = (MINMAXINFO*)lparam;
            info->ptMinTrackSize.x = 400;
            info->ptMinTrackSize.y = 300;
            return 0;
        }
        case WM_SETCURSOR: {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(window, &p);
            if ((HWND)wparam == window && p.x >= g_app.splitter_x && p.x < g_app.splitter_x + SPLITTER_WIDTH) {
                SetCursor(LoadCursorW(0, IDC_SIZEWE));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            s32 x = (s16)LOWORD(lparam);
            if (x >= g_app.splitter_x && x < g_app.splitter_x + SPLITTER_WIDTH) {
                g_app.dragging_splitter = 1;
                SetCapture(window);
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_app.dragging_splitter) {
                g_app.splitter_x = (s16)LOWORD(lparam);
                layout();
            }
            return 0;
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED:
            if (g_app.dragging_splitter) {
                g_app.dragging_splitter = 0;
                if (message == WM_LBUTTONUP) ReleaseCapture();
            }
            return 0;
        case WM_NOTIFY:
            return on_notify((NMHDR*)lparam);
        case WM_ERASEBKGND: {
            if (!g_app.surface_brush) break;
            RECT rect;
            GetClientRect(window, &rect);
            FillRect((HDC)wparam, &rect, g_app.surface_brush);
            return 1;
        }
        case WM_SYSCOLORCHANGE:
        case WM_THEMECHANGED:
            if (g_app.background_brush) apply_theme(g_app.light_mode);
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            if (g_app.background_brush &&
                ((HWND)lparam == g_app.header || (HWND)lparam == g_app.details)) {
                HDC dc = (HDC)wparam;
                b32 header = (HWND)lparam == g_app.header;
                SetTextColor(dc, g_app.text_color);
                SetBkColor(dc, header ? g_app.surface_color : g_app.background_color);
                return (LRESULT)(header ? g_app.surface_brush : g_app.background_brush);
            }
            break;
        case WM_DROPFILES: {
            HDROP drop = (HDROP)wparam;
            if (DragQueryFileW(drop, 0, g_app.wide_buffer, PATH_CAPACITY)) {
                DragFinish(drop);
                load_solution_wide(g_app.wide_buffer);
            } else {
                DragFinish(drop);
            }
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case CMD_OPEN:   open_dialog(); return 0;
                case CMD_RELOAD:
                    if (g_app.path_utf8[0]) load_solution(str_cstr(g_app.path_utf8));
                    return 0;
                case CMD_CLOSE:  close_solution(); return 0;
                case CMD_EXIT:
                    if (editor_confirm_changes()) DestroyWindow(window);
                    return 0;
                case CMD_SAVE:
                    if (g_app.active_editor_tab < g_app.editor_tab_count) editor_save();
                    return 0;
                case CMD_CLOSE_TAB:
                    editor_close_active_tab();
                    return 0;
                case CMD_DARK_MODE: apply_theme(!g_app.light_mode); return 0;
                case CMD_GOTO_FILE: show_finder(SEARCH_FILES); return 0;
                case CMD_GOTO_SYMBOL: show_finder(SEARCH_SYMBOLS); return 0;
                case CMD_BUILD_TARGET: show_finder(FINDER_TARGETS); return 0;
                case CMD_BUILD: build_start(0); return 0;
                case CMD_RUN: build_start(1); return 0;
                case CMD_BUILD_OUTPUT: show_finder(FINDER_OUTPUT); return 0;
                case CMD_EXPAND_ALL:
                case CMD_COLLAPSE_ALL: {
                    if (!g_app.loaded) return 0;
                    g_app.expanding_all = LOWORD(wparam) == CMD_EXPAND_ALL;
                    g_app.collapsing_all = !g_app.expanding_all;
                    g_app.expansion_cursor = 0;
                    return 0;
                }
                case CMD_ABOUT:
                    MessageBoxW(window,
                                L"Jooballin IDE\n\nA fast solution explorer and text editor for .sln and .slnx files.",
                                L"About Jooballin IDE", MB_OK | MB_ICONINFORMATION);
                    return 0;
            }
            if (LOWORD(wparam) == ID_DETAILS && HIWORD(wparam) == EN_CHANGE &&
                !g_app.updating_details && g_app.editor_node != INVALID_INDEX) {
                g_app.editor_dirty = 1;
                if (g_app.active_editor_tab < g_app.editor_tab_count) {
                    g_app.editor_tab_list[g_app.active_editor_tab].dirty = 1;
                    editor_update_tab_label(g_app.active_editor_tab);
                }
                update_title();
                return 0;
            }
            break;
        case WM_CLOSE:
            if (editor_confirm_changes()) DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            if (g_app.background_brush) DeleteObject(g_app.background_brush);
            if (g_app.surface_brush) DeleteObject(g_app.surface_brush);
            g_app.background_brush = g_app.surface_brush = 0;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

// ---------------------------------------------------------------------------
// Entry point.

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE prev, PWSTR command_line, int show) {
    (void)prev;
    (void)command_line;
    (void)show;
    g_app.instance = instance;

    if (!memory_init(&g_app.memory, memory_default_budget())) {
        MessageBoxW(0, L"Unable to reserve the memory required to start.", L"Jooballin IDE", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (!editor_init_buffers()) {
        memory_shutdown(&g_app.memory);
        MessageBoxW(0, L"Unable to reserve the memory required to start.", L"Jooballin IDE", MB_OK | MB_ICONERROR);
        return 1;
    }
    // Loading fans out over every core but one; the UI thread stays free.
    u32 cores = platform_logical_processor_count();
    jobs_init(&g_app.memory.permanent, cores > 1 ? cores - 1 : 0);
    g_app.path_utf8 = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.worker_path = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.wide_buffer = (wchar_t*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY * sizeof(wchar_t), sizeof(wchar_t));
    g_app.icon_cache = (IconCacheEntry*)arena_push_zero(&g_app.memory.permanent,
                                                        ICON_CACHE_SIZE * sizeof(IconCacheEntry), 8);
    if (!g_app.path_utf8 || !g_app.worker_path || !g_app.wide_buffer || !g_app.icon_cache) return 1;
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.active_editor_tab = INVALID_INDEX;
    g_app.editor_node = INVALID_INDEX;
    g_app.reveal_node = INVALID_INDEX;
    g_app.build_target = INVALID_INDEX;
    g_app.build_executor = build_executor_init(&g_app.memory.permanent);
    // Without an index the finder still opens; it just never finds anything.
    app_init_search();
    if (!app_init_loader()) {
        build_executor_shutdown(g_app.build_executor);
        app_shutdown_search();
        jobs_shutdown();
        memory_shutdown(&g_app.memory);
        return 1;
    }

    CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX controls;
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_TREEVIEW_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES |
                     ICC_STANDARD_CLASSES | ICC_TAB_CLASSES;
    InitCommonControlsEx(&controls);

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(0, IDI_APPLICATION);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"JooballinIDEMainWindow";
    if (!RegisterClassExW(&wc)) return 1;

    g_app.splitter_x = 380;
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"Jooballin IDE", WS_OVERLAPPEDWINDOW,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 1200, 800, 0, 0, instance, 0);
    if (!window) return 1;
    if (!SetTimer(window, WORK_TIMER, WORK_INTERVAL_MS, 0)) {
        DestroyWindow(window);
        app_shutdown_loader();
        build_executor_shutdown(g_app.build_executor);
        app_shutdown_search();
        jobs_shutdown();
        memory_shutdown(&g_app.memory);
        return 1;
    }

    g_app.accelerators = create_accelerators();

    ShowWindow(window, SW_SHOWMAXIMIZED);
    update_status();
    UpdateWindow(window);

    // Open a solution passed on the command line (also enables file association).
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        if (argc > 1) load_solution_wide(argv[1]);
        LocalFree(argv);
    }

    MSG msg;
    while (GetMessageW(&msg, 0, 0, 0) > 0) {
        if (!TranslateAcceleratorW(window, g_app.accelerators, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    // No windows remain, so waiting here cannot freeze the UI. Never release
    // the arenas while the worker may still be reading or writing them.
    app_shutdown_loader();
    // Indexing threads stop at the next file and save what they learned.
    app_shutdown_search();
    build_executor_shutdown(g_app.build_executor);
    if (g_app.accelerators) DestroyAcceleratorTable(g_app.accelerators);
    if (g_app.font) DeleteObject(g_app.font);
    CoUninitialize();
    jobs_shutdown();
    memory_shutdown(&g_app.memory);
    return (int)msg.wParam;
}
