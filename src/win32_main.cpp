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
//
// Alt+Shift+F ("Find All References", also on the editor's context menu)
// takes the identifier under the caret (or under the right-click) and lists
// every occurrence in the solution's source files from the reference index:
// the scan itself takes about a millisecond and previews follow.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <stdio.h>
#include <wchar.h>

#include "exclusions.h"
#include "jobs.h"
#include "memory.h"
#include "platform.h"
#include "search.h"
#include "syntax.h"
#include "solution.h"
#include "tree.h"

enum {
    ID_TREE = 100,
    ID_DETAILS,
    ID_STATUS,
    ID_FINDER_EDIT,
    ID_FINDER_LIST,
    ID_FINDER_STATUS,
    ID_FINDER_PREV,
    ID_FINDER_NEXT,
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
    CMD_FIND_CURRENT,
    CMD_FIND_ALL,
    CMD_SAVE,
    CMD_CLOSE_TAB,
    CMD_FIND_REFERENCES,
    CMD_EDIT_UNDO,
    CMD_EDIT_CUT,
    CMD_EDIT_COPY,
    CMD_EDIT_PASTE,
    CMD_EDIT_DELETE,
    CMD_EDIT_SELECT_ALL,
    CMD_REBUILD_INDEX,
    CMD_DEFENDER_EXCLUDE,
    CMD_RECENT_BASE = 300,
};

#define PATH_CAPACITY 32768
#define RECENT_CAPACITY 8
#define ICON_CACHE_SIZE 256 // power of two
#define SPLITTER_WIDTH 5
#define TEXT_PREVIEW_MAX_BYTES KB(512)
#define EDITOR_TAB_CAPACITY 16
#define EDITOR_SYMBOL_CAPACITY 65536
#define WORK_TIMER 1
#define WORK_INTERVAL_MS 10
#define FINDER_WIDTH 1100
#define FINDER_HEIGHT 640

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
    f64      tree_ms;
    f64      view_ms;
    f64      index_setup_ms;
    f64      icons_ms;
    HANDLE   loader;
    b32      load_ok;
    b32      pending_load;
    b32      discard_load;
    char*    worker_path;
    b32      rebuild_index;        // the next load deletes the index cache first
    b32      worker_rebuild_index; // owned by the loader while it runs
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
    wchar_t*  syntax_text;
    u8*       syntax_kinds;
    u32*      syntax_symbols;
    u32       syntax_length;
    u32       syntax_symbol_cursor;
    u32       syntax_index_version;
    b32       syntax_dirty;
    HWND      status;
    HFONT     font;
    HACCEL    accelerators;
    HMENU     editor_menu;     // context menu, created once
    s32       splitter_x;
    b32       dragging_splitter;
    b32       light_mode;
    COLORREF  background_color;
    COLORREF  surface_color;
    COLORREF  text_color;
    HBRUSH    background_brush;
    HBRUSH    surface_brush;

    char*     path_utf8;   // current solution path (permanent arena)
    char*     recent_paths;
    wchar_t*  recent_file_path;
    u32       recent_count;
    b32       recent_storage_ready;
    b32       recent_storage_error;
    HMENU     recent_menu;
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
    // CPU usage when the current index run started, to tell afterwards how
    // much antivirus scanning it caused (written by the loader).
    PlatformCpuUsage index_cpu;
    b32       index_cpu_ok;
    b32       index_watch;      // the index run has not been evaluated yet
    HANDLE    defender_process; // elevated Add-MpPreference still running
    HWND      finder;
    HWND      finder_edit;
    HWND      finder_list;
    HWND      finder_status;
    HWND      finder_prev;
    HWND      finder_next;
    b32       finder_positioned;
    u32       finder_mode;      // SearchMode
    SearchResult finder_results[SEARCH_MAX_RESULTS];
    u32       finder_count;
    u32       finder_version;
    b32       finder_searching;
    b32       finder_fresh;     // select the first result when results arrive
    char      finder_status_text[256];
    char      finder_query[SEARCH_MAX_QUERY + 1];
    u64*      finder_refs;      // SEARCH_MAX_REFERENCES reference keys (ui arena)
    SearchReferenceInfo finder_ref_info;
    u32       current_file;
    u32       reveal_node;      // tree node to select once its item exists
    u32       reveal_line;      // 1-based line to show in the preview, or 0
    u32       reveal_column;    // UTF-16 column to select for a text match
    b32       reveal_match;
    u64       reveal_start;
};

static App g_app;

static void finder_update_current(void);
static void finder_navigate_current(b32 forward);
static void finder_update_status(void);
static void find_references_at(u32 position);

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

static IconCacheEntry* file_icon_entry(String path) {
    String ext = path_extension(path);
    u64 hash = str_hash_nocase(ext) | 1;
    u32 mask = ICON_CACHE_SIZE - 1;
    u32 slot = (u32)hash & mask;
    for (u32 probe = 0; probe < ICON_CACHE_SIZE; ++probe) {
        IconCacheEntry* entry = &g_app.icon_cache[slot];
        if (!entry->used || entry->hash == hash) return entry;
        slot = (slot + 1) & mask;
    }
    return 0;
}

static void cache_file_icon(String path) {
    IconCacheEntry* entry = file_icon_entry(path);
    if (!entry || entry->used) return;
    // Ask the shell by extension only (no disk access).
    wchar_t name[64];
    name[0] = L'x';
    String ext = path_extension(path);
    utf8_to_wide(ext.len < 60 ? ext : str_make(0, 0), name + 1, 63);
    SHFILEINFOW info;
    ZeroMemory(&info, sizeof(info));
    s32 image = g_app.icon_item;
    if (SHGetFileInfoW(name, FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) {
        image = info.iIcon;
    }

    entry->used = 1;
    entry->hash = str_hash_nocase(ext) | 1;
    entry->image = image;
}

static void load_file_icons(void*, u32 worker) {
    (void)worker;
    u64 start = platform_ticks();
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    Solution* sol = &g_app.sol;
    for (u32 i = 0; i < sol->file_count; ++i) cache_file_icon(sol->files[i].path);
    for (u32 i = 0; i < sol->item_count; ++i) {
        ProjectItem* item = &sol->items[i];
        if (!(item->flags & (ITEM_FLAG_FOLDER | ITEM_FLAG_REMOVED))) cache_file_icon(item->include);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    g_app.icons_ms = platform_ticks_to_ms(platform_ticks() - start);
}

static s32 file_icon(String path) {
    IconCacheEntry* entry = file_icon_entry(path);
    return entry && entry->used ? entry->image : g_app.icon_item;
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
        case NODE_FILE:                return file_icon(node->label);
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
    g_app.syntax_text = (wchar_t*)arena_push(&g_app.memory.ui, buffer_chars * sizeof(wchar_t), sizeof(wchar_t));
    g_app.syntax_kinds = (u8*)arena_push(&g_app.memory.ui, buffer_chars, 1);
    g_app.syntax_symbols = (u32*)arena_push(&g_app.memory.ui, EDITOR_SYMBOL_CAPACITY * sizeof(u32), sizeof(u32));
    g_app.finder_refs = ARENA_PUSH_ARRAY_NOZERO(&g_app.memory.ui, u64, SEARCH_MAX_REFERENCES);
    if (!g_app.syntax_text || !g_app.syntax_kinds || !g_app.syntax_symbols || !g_app.finder_refs) return 0;
    memset(g_app.syntax_symbols, 0xFF, EDITOR_SYMBOL_CAPACITY * sizeof(u32));
    g_app.syntax_dirty = 1;
    return 1;
}

static void editor_reset_symbols(void) {
    memset(g_app.syntax_symbols, 0xFF, EDITOR_SYMBOL_CAPACITY * sizeof(u32));
    g_app.syntax_symbol_cursor = 0;
    g_app.syntax_index_version = atomic_load_u32(&g_app.search.version);
    g_app.syntax_dirty = 1;
}

static u32 editor_name_hash(const char* text, u32 length) {
    u32 hash = 2166136261u;
    for (u32 i = 0; i < length; ++i) hash = (hash ^ (u8)text[i]) * 16777619u;
    return hash;
}

static u8 editor_symbol_kind(u32 kind) {
    switch (kind) {
        case SYMBOL_CLASS: case SYMBOL_STRUCT: case SYMBOL_UNION:
        case SYMBOL_INTERFACE: case SYMBOL_ENUM: case SYMBOL_TYPEDEF: return SYNTAX_TYPE;
        case SYMBOL_FUNCTION: return SYNTAX_FUNCTION;
        case SYMBOL_MACRO: return SYNTAX_PREPROCESSOR;
        default: return SYNTAX_TEXT;
    }
}

// Consume a bounded prefix of the release-published index, never the worker's
// unpublished tail. The table stores indices, not copies of the symbol names.
static void editor_index_slice(void) {
    SearchIndex* index = &g_app.search;
    if (!index->initialized || !g_app.syntax_symbols) return;
    if (g_app.syntax_index_version != atomic_load_u32(&index->version)) editor_reset_symbols();
    u32 count = atomic_load_u32(&index->symbol_count);
    u32 end = g_app.syntax_symbol_cursor + 2048;
    if (end > count) end = count;
    b32 changed = end != g_app.syntax_symbol_cursor;
    while (g_app.syntax_symbol_cursor < end) {
        u32 symbol = g_app.syntax_symbol_cursor++;
        if (!search_symbol_alive(index, symbol) || editor_symbol_kind(index->symbol_kind[symbol]) == SYNTAX_TEXT) continue;
        String name = search_symbol_name(index, symbol);
        u32 slot = editor_name_hash(name.data, name.len) & (EDITOR_SYMBOL_CAPACITY - 1);
        // Bound collisions too: a full table degrades to lexical highlighting.
        for (u32 probe = 0; probe < 16; ++probe) {
            u32 previous = g_app.syntax_symbols[slot];
            if (previous == INVALID_INDEX || !search_symbol_alive(index, previous)) {
                g_app.syntax_symbols[slot] = symbol;
                break;
            }
            if (name == search_symbol_name(index, previous)) break;
            slot = (slot + 1) & (EDITOR_SYMBOL_CAPACITY - 1);
        }
    }
    if (changed) {
        g_app.syntax_dirty = 1;
        InvalidateRect(g_app.details, 0, FALSE);
    }
}

static void editor_classify(void) {
    if (!g_app.syntax_dirty) return;
    g_app.syntax_dirty = 0;
    g_app.syntax_length = (u32)GetWindowTextW(g_app.details, g_app.syntax_text, TEXT_PREVIEW_MAX_BYTES + 1);
    String path = tree_node_path(&g_app.tree, &g_app.sol, g_app.editor_node);
    syntax_classify(g_app.syntax_text, g_app.syntax_length, syntax_language_from_path(path), g_app.syntax_kinds);
    if (source_language_from_path(path) == SOURCE_NONE || !g_app.search.initialized) return;
    for (u32 at = 0; at < g_app.syntax_length;) {
        if (g_app.syntax_kinds[at] != SYNTAX_TEXT || !syntax_identifier_start(g_app.syntax_text[at])) { ++at; continue; }
        u32 start = at++;
        while (at < g_app.syntax_length && g_app.syntax_kinds[at] == SYNTAX_TEXT &&
               syntax_identifier_continue(g_app.syntax_text[at])) ++at;
        // UTF-8 index names and UTF-16 editor positions are deliberately kept
        // separate; conversion uses a bounded stack buffer, not an arena push.
        char name[SEARCH_MAX_NAME + 1];
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, g_app.syntax_text + start,
                                       (int)(at - start), name, sizeof(name), 0, 0);
        if (bytes <= 0) continue;
        u32 slot = editor_name_hash(name, (u32)bytes) & (EDITOR_SYMBOL_CAPACITY - 1);
        for (u32 probe = 0; probe < 16; ++probe) {
            u32 symbol = g_app.syntax_symbols[slot];
            if (symbol == INVALID_INDEX) break;
            if (search_symbol_alive(&g_app.search, symbol) &&
                search_symbol_name(&g_app.search, symbol) == str_make(name, (u32)bytes)) {
                memset(g_app.syntax_kinds + start, editor_symbol_kind(g_app.search.symbol_kind[symbol]), at - start);
                break;
            }
            slot = (slot + 1) & (EDITOR_SYMBOL_CAPACITY - 1);
        }
    }
}

static COLORREF editor_syntax_color(u8 kind) {
    static const COLORREF dark[SYNTAX_KIND_COUNT] = {
        RGB(220,220,220), RGB(86,156,214), RGB(206,145,120), RGB(106,153,85),
        RGB(181,206,168), RGB(197,134,192), RGB(78,201,176), RGB(220,220,170),
    };
    static const COLORREF light[SYNTAX_KIND_COUNT] = {
        RGB(30,30,30), RGB(0,70,180), RGB(163,21,21), RGB(0,110,40),
        RGB(9,110,94), RGB(128,0,128), RGB(0,100,120), RGB(121,80,0),
    };
    return kind == SYNTAX_TEXT || kind >= SYNTAX_KIND_COUNT ? g_app.text_color :
           (g_app.light_mode ? light[kind] : dark[kind]);
}

// Keep the native EDIT's storage, input, undo, navigation and caret. Painting
// reads cached flat color bytes and only visits visible lines; no rich-text
// formatting objects or allocations are needed.
static void editor_paint(HWND window) {
    editor_classify();
    PAINTSTRUCT paint;
    HDC target = BeginPaint(window, &paint);
    HideCaret(window);
    // Compose the frame off screen so clicks and typing never show the
    // cleared background before the text is drawn over it.
    HDC dc = 0;
    HPAINTBUFFER buffer = BeginBufferedPaint(target, &paint.rcPaint, BPBF_COMPATIBLEBITMAP, 0, &dc);
    if (!buffer) dc = target;
    FillRect(dc, &paint.rcPaint, g_app.background_brush);
    HFONT font = (HFONT)SendMessageW(window, WM_GETFONT, 0, 0);
    HGDIOBJ previous = SelectObject(dc, font ? font : GetStockObject(SYSTEM_FONT));
    SetBkMode(dc, OPAQUE);
    RECT format;
    SendMessageW(window, EM_GETRECT, 0, (LPARAM)&format);
    IntersectClipRect(dc, format.left, format.top, format.right, format.bottom);
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);
    DWORD selection_start = 0, selection_end = 0;
    SendMessageW(window, EM_GETSEL, (WPARAM)&selection_start, (LPARAM)&selection_end);
    b32 show_selection = GetFocus() == window ||
        (g_app.finder_mode == SEARCH_FIND_CURRENT && g_app.finder && IsWindowVisible(g_app.finder));
    int scroll_x = GetScrollPos(window, SB_HORZ);
    u32 line = (u32)SendMessageW(window, EM_GETFIRSTVISIBLELINE, 0, 0);
    u32 lines = (u32)SendMessageW(window, EM_GETLINECOUNT, 0, 0);
    for (; line < lines; ++line) {
        LRESULT first = SendMessageW(window, EM_LINEINDEX, line, 0);
        if (first < 0 || (u32)first >= g_app.syntax_length) break;
        u32 at = (u32)first;
        DWORD position = (DWORD)SendMessageW(window, EM_POSFROMCHAR, at, 0);
        int y = (s16)HIWORD(position);
        if (y >= format.bottom) break;
        if (y + metrics.tmHeight <= paint.rcPaint.top) continue;
        u32 end = at + (u32)SendMessageW(window, EM_LINELENGTH, at, 0);
        if (end > g_app.syntax_length) end = g_app.syntax_length;
        // EDIT returns packed 16-bit coordinates, even for very long lines.
        // Anchor at the full-width pixel scroll offset and unwrap only short
        // run advances; otherwise far-offscreen text wraps over visible text.
        int origin = format.left - scroll_x;
        int x = origin + (s16)((u16)LOWORD(position) - (u16)origin);
        while (at < end) {
            if (x >= format.right) break;
            b32 selected = show_selection && at >= selection_start && at < selection_end;
            u8 kind = g_app.syntax_kinds[at];
            u32 next = at + 1;
            if (g_app.syntax_text[at] != L'\t') {
                while (next < end && next - at < 128 && g_app.syntax_text[next] != L'\t' &&
                       g_app.syntax_kinds[next] == kind &&
                       (show_selection && next >= selection_start && next < selection_end) == selected) ++next;
                // Do not split a UTF-16 surrogate pair at the drawing batch limit.
                if (next < end && g_app.syntax_text[next - 1] >= 0xD800 &&
                    g_app.syntax_text[next - 1] <= 0xDBFF &&
                    g_app.syntax_text[next] >= 0xDC00 && g_app.syntax_text[next] <= 0xDFFF &&
                    g_app.syntax_kinds[next] == kind &&
                    (show_selection && next >= selection_start && next < selection_end) == selected) ++next;
            }
            DWORD after = 0;
            int next_x;
            if (next < g_app.syntax_length) after = (DWORD)SendMessageW(window, EM_POSFROMCHAR, next, 0);
            if (next < g_app.syntax_length && (s16)HIWORD(after) == y) {
                next_x = x + (s16)((u16)LOWORD(after) - (u16)LOWORD(position));
            } else if (g_app.syntax_text[at] == L'\t') {
                int width = MAX(1, metrics.tmAveCharWidth * 8);
                next_x = x + width - (x - origin) % width;
            } else {
                SIZE extent;
                GetTextExtentPoint32W(dc, g_app.syntax_text + at, (int)(next - at), &extent);
                next_x = x + extent.cx;
            }
            if (next_x > format.left) {
                if (g_app.syntax_text[at] != L'\t') {
                    SetTextColor(dc, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) : editor_syntax_color(kind));
                    SetBkColor(dc, selected ? GetSysColor(COLOR_HIGHLIGHT) : g_app.background_color);
                    ExtTextOutW(dc, x, y, ETO_OPAQUE, 0, g_app.syntax_text + at, next - at, 0);
                } else if (selected) {
                    RECT tab = { x, y, next_x, y + metrics.tmHeight };
                    FillRect(dc, &tab, GetSysColorBrush(COLOR_HIGHLIGHT));
                }
            }
            x = next_x;
            position = after;
            at = next;
        }
        if (at == end && show_selection && end >= selection_start && end < selection_end) {
            RECT newline = { x, y, x + metrics.tmAveCharWidth,
                             y + metrics.tmHeight };
            FillRect(dc, &newline, GetSysColorBrush(COLOR_HIGHLIGHT));
        }
    }
    SelectObject(dc, previous);
    if (buffer) EndBufferedPaint(buffer, TRUE);
    ShowCaret(window);
    EndPaint(window, &paint);
}

// EM_CHARFROMPOS packs the character and line into 16 bits each; recover the
// full values from the first visible line and the line's start.
static u32 editor_char_from_point(HWND window, POINT client) {
    LRESULT result = SendMessageW(window, EM_CHARFROMPOS, 0, MAKELPARAM(client.x, client.y));
    if (result == -1) return INVALID_INDEX;
    u32 first_line = (u32)SendMessageW(window, EM_GETFIRSTVISIBLELINE, 0, 0);
    u32 line = first_line + (u16)((u16)HIWORD(result) - (u16)first_line);
    LRESULT start = SendMessageW(window, EM_LINEINDEX, (WPARAM)line, 0);
    if (start < 0) return INVALID_INDEX;
    u32 length = (u32)SendMessageW(window, EM_LINELENGTH, (WPARAM)start, 0);
    u32 offset = (u16)((u16)LOWORD(result) - (u16)start);
    return (u32)start + MIN(offset, length);
}

// Writes the UTF-8 identifier at (or just before) editor character
// `position` and returns its length, or 0 when there is none. Reads only that
// line into a stack buffer.
static u32 editor_identifier_at(u32 position, char* out, u32 capacity) {
    if (capacity) out[0] = 0;
    if (g_app.editor_node == INVALID_INDEX || capacity < 2) return 0;
    LRESULT line = SendMessageW(g_app.details, EM_LINEFROMCHAR, (WPARAM)position, 0);
    LRESULT start = SendMessageW(g_app.details, EM_LINEINDEX, (WPARAM)line, 0);
    if (line < 0 || start < 0 || (u32)start > position) return 0;
    wchar_t text[2048];
    u32 length = (u32)SendMessageW(g_app.details, EM_LINELENGTH, (WPARAM)start, 0);
    if (length == 0 || length >= ARRAY_COUNT(text)) return 0;
    text[0] = (wchar_t)ARRAY_COUNT(text); // EM_GETLINE reads the capacity from the buffer
    length = (u32)SendMessageW(g_app.details, EM_GETLINE, (WPARAM)line, (LPARAM)text);
    u32 at = position - (u32)start;
    if (at > length) return 0;
    if ((at == length || !syntax_identifier_continue(text[at])) && at > 0 && syntax_identifier_continue(text[at - 1]))
        --at;
    if (at >= length || !syntax_identifier_continue(text[at])) return 0;
    u32 begin = at, end = at;
    while (begin > 0 && syntax_identifier_continue(text[begin - 1])) --begin;
    while (end < length && syntax_identifier_continue(text[end])) ++end;
    while (begin < end && !syntax_identifier_start(text[begin])) ++begin; // "2x" is a number
    if (begin == end) return 0;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text + begin, (int)(end - begin), out,
                                    (int)capacity - 1, 0, 0);
    if (bytes <= 0) {
        out[0] = 0;
        return 0;
    }
    out[bytes] = 0;
    return (u32)bytes;
}

static void editor_context_menu(HWND window, LPARAM lparam) {
    HMENU menu = g_app.editor_menu;
    if (!menu) return;
    DWORD selection_start = 0, selection_end = 0;
    SendMessageW(window, EM_GETSEL, (WPARAM)&selection_start, (LPARAM)&selection_end);
    POINT screen = { (s16)LOWORD(lparam), (s16)HIWORD(lparam) };
    u32 position = selection_start;
    if (screen.x == -1 && screen.y == -1) {
        // Keyboard (Shift+F10 / menu key): open at the caret.
        LRESULT caret = SendMessageW(window, EM_POSFROMCHAR, selection_start, 0);
        screen.x = caret == -1 ? 0 : (s16)LOWORD(caret);
        screen.y = caret == -1 ? 0 : (s16)HIWORD(caret);
        ClientToScreen(window, &screen);
    } else {
        // A right-click outside the selection moves the caret there first.
        POINT client = screen;
        ScreenToClient(window, &client);
        u32 hit = editor_char_from_point(window, client);
        if (hit != INVALID_INDEX && (hit < selection_start || hit >= selection_end || selection_start == selection_end)) {
            position = hit;
            SendMessageW(window, EM_SETSEL, hit, hit);
            selection_start = selection_end = hit;
        }
    }
    char name[SEARCH_MAX_QUERY + 1];
    b32 identifier = editor_identifier_at(position, name, sizeof(name)) != 0;
    b32 writable = !(GetWindowLongW(window, GWL_STYLE) & ES_READONLY);
    b32 selected = selection_end > selection_start;
    EnableMenuItem(menu, CMD_FIND_REFERENCES, MF_BYCOMMAND | (identifier && g_app.loaded ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, CMD_EDIT_UNDO,
                   MF_BYCOMMAND | (writable && SendMessageW(window, EM_CANUNDO, 0, 0) ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, CMD_EDIT_CUT, MF_BYCOMMAND | (writable && selected ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, CMD_EDIT_COPY, MF_BYCOMMAND | (selected ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, CMD_EDIT_PASTE,
                   MF_BYCOMMAND | (writable && IsClipboardFormatAvailable(CF_UNICODETEXT) ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, CMD_EDIT_DELETE, MF_BYCOMMAND | (writable && selected ? MF_ENABLED : MF_GRAYED));
    UINT command = (UINT)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                        screen.x, screen.y, 0, window, 0);
    switch (command) {
        case CMD_FIND_REFERENCES: find_references_at(position); break;
        case CMD_EDIT_UNDO:       SendMessageW(window, WM_UNDO, 0, 0); break;
        case CMD_EDIT_CUT:        SendMessageW(window, WM_CUT, 0, 0); break;
        case CMD_EDIT_COPY:       SendMessageW(window, WM_COPY, 0, 0); break;
        case CMD_EDIT_PASTE:      SendMessageW(window, WM_PASTE, 0, 0); break;
        case CMD_EDIT_DELETE:     SendMessageW(window, WM_CLEAR, 0, 0); break;
        case CMD_EDIT_SELECT_ALL: SendMessageW(window, EM_SETSEL, 0, -1); break;
    }
}

static LRESULT CALLBACK editor_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                    UINT_PTR subclass, DWORD_PTR data) {
    (void)subclass;
    (void)data;
    if (message == WM_CONTEXTMENU && (HWND)wparam == window) {
        editor_context_menu(window, lparam);
        return 0;
    }
    if (message == WM_PAINT && g_app.editor_node != INVALID_INDEX && g_app.syntax_text) {
        editor_paint(window);
        return 0;
    }
    // editor_paint fills its own background; erasing first only flickers.
    if (message == WM_ERASEBKGND && g_app.editor_node != INVALID_INDEX && g_app.syntax_text) return 1;
    if (message == WM_SETTEXT || message == EM_REPLACESEL ||
        message == WM_CUT || message == WM_PASTE || message == WM_CLEAR ||
        message == WM_UNDO || message == EM_UNDO) g_app.syntax_dirty = 1;
    // Mouse selection makes the native EDIT draw the changed line in plain
    // text straight to the screen, which the compositor can present before
    // the colored repaint. Suppress that drawing while it updates selection.
    b32 quiet = g_app.editor_node != INVALID_INDEX && g_app.syntax_text && GetFocus() == window &&
        (GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) &&
        (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_LBUTTONDBLCLK ||
         (message == WM_MOUSEMOVE && (wparam & MK_LBUTTON)) ||
         (message == WM_TIMER && GetCapture() == window));
    if (quiet) {
        DWORD old_start = 0, old_end = 0, start = 0, end = 0;
        SendMessageW(window, EM_GETSEL, (WPARAM)&old_start, (LPARAM)&old_end);
        SendMessageW(window, WM_SETREDRAW, FALSE, 0);
        LRESULT result = DefSubclassProc(window, message, wparam, lparam);
        SendMessageW(window, WM_SETREDRAW, TRUE, 0);
        SendMessageW(window, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
        if (start != old_start || end != old_end) {
            // The EDIT leaves its caret line stale while redraw is off. Reapply
            // the unchanged selection with the caret on the moving end, which
            // the native EDIT draws nothing for, then scroll it into view and
            // repaint through this proc.
            b32 caret_at_start = start != end && start != old_start && (end == old_start || end == old_end);
            DefSubclassProc(window, EM_SETSEL, caret_at_start ? end : start, caret_at_start ? start : end);
            SendMessageW(window, EM_SCROLLCARET, 0, 0);
        } else {
            RedrawWindow(window, 0, 0, RDW_INVALIDATE | RDW_UPDATENOW);
        }
        return result;
    }
    LRESULT result = DefSubclassProc(window, message, wparam, lparam);
    switch (message) {
        case WM_SETTEXT: case EM_REPLACESEL: case WM_CHAR: case WM_KEYDOWN:
        case WM_CUT: case WM_PASTE: case WM_CLEAR: case WM_UNDO: case EM_UNDO:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_VSCROLL: case WM_HSCROLL: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case EM_SETSEL: case EM_LINESCROLL: case EM_SCROLL: case EM_SCROLLCARET:
        case WM_SETFOCUS: case WM_KILLFOCUS: case WM_SIZE: case WM_TIMER:
            // The native EDIT draws plain text directly during these messages;
            // repaint now so that uncolored frame is replaced before it shows.
            RedrawWindow(window, 0, 0, RDW_INVALIDATE | RDW_UPDATENOW);
            break;
        case WM_MOUSEMOVE:
            if (wparam & MK_LBUTTON) RedrawWindow(window, 0, 0, RDW_INVALIDATE | RDW_UPDATENOW);
            break;
    }
    return result;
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
static void recent_add(String path);

static void close_solution(void) {
    if (!editor_confirm_changes()) return;
    editor_clear_tabs();
    g_app.loaded = 0;
    g_app.current_file = INVALID_INDEX;
    g_app.reveal_node = INVALID_INDEX;
    search_index_cancel(&g_app.search);
    finder_reset_results();
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.expanding_all = g_app.collapsing_all = 0;
    g_app.pending_load = 0;
    g_app.discard_load = 1;
    g_app.rebuild_index = 0;
    g_app.index_watch = 0;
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
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    g_app.load_ok = solution_load(&g_app.memory, str_cstr(g_app.worker_path),
                                 solution_default_capacity(), &g_app.sol);
    JobCounter icons = {};
    if (g_app.load_ok) {
        // Shell extension lookups can serialize internally. Overlap one batch
        // with tree/index setup, without exposing a partially filled cache.
        jobs_submit(JOB_FINE, load_file_icons, 0, &icons, 0);
    }
    if (g_app.load_ok) {
        u64 start = platform_ticks();
        g_app.load_ok = tree_build(&g_app.tree, &g_app.sol, &g_app.memory);
        g_app.tree_ms = platform_ticks_to_ms(platform_ticks() - start);
    }
    if (g_app.load_ok) {
        u64 start = platform_ticks();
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
            }
            for (u32 i = 0; i < g_app.tree.count; ++i) {
                u32 next = g_app.tree.nodes[i].next_sibling;
                if (next != INVALID_INDEX) g_app.view_nodes[next].previous_sibling = i;
            }
        }
        g_app.view_ms = platform_ticks_to_ms(platform_ticks() - start);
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
        ArenaMark mark = arena_mark(&g_app.memory.scratch);
        g_app.index_cpu_ok = platform_cpu_usage(&g_app.memory.scratch, &g_app.index_cpu);
        arena_restore(mark);
        g_app.index_watch = 1;
        u64 start = platform_ticks();
        if (g_app.worker_rebuild_index) search_index_rebuild(&g_app.search, &g_app.tree, &g_app.sol, cache_path);
        else search_index_begin(&g_app.search, &g_app.tree, &g_app.sol, cache_path);
        g_app.index_setup_ms = platform_ticks_to_ms(platform_ticks() - start);
    }
    jobs_wait(&icons, 0, 1);
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

static void start_load(void) {
    editor_reset_symbols();
    memcpy(g_app.worker_path, g_app.path_utf8, strlen(g_app.path_utf8) + 1);
    g_app.worker_rebuild_index = g_app.rebuild_index;
    g_app.rebuild_index = 0;
    g_app.index_watch = 0;
    g_app.pending_load = 0;
    g_app.discard_load = 0;
    g_app.load_ok = 0;
    g_app.view_nodes = 0;
    g_app.inserted_nodes = 0;
    memory_reset_solution(&g_app.memory);
    g_app.loader = CreateThread(0, 0, load_worker, 0, 0, 0);
    if (!g_app.loader) {
        MessageBoxW(g_app.window, L"Unable to start the solution loader.", L"Jooballin IDE", MB_OK | MB_ICONERROR);
    }
    update_status();
}

// Returns 0 when nothing was started or queued (bad path, or the user kept
// unsaved edits).
static b32 load_solution(String path) {
    if (!path.len || path.len >= PATH_CAPACITY) return 0;
    if (!editor_confirm_changes()) return 0;
    editor_clear_tabs();
    // A queued rebuild only survives a reload of the same solution.
    if (strlen(g_app.path_utf8) != path.len || memcmp(g_app.path_utf8, path.data, path.len) != 0) {
        g_app.rebuild_index = 0;
    }
    g_app.request_start = platform_ticks();
    memmove(g_app.path_utf8, path.data, path.len);
    g_app.path_utf8[path.len] = 0;
    g_app.loaded = 0;
    g_app.current_file = INVALID_INDEX;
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
    return 1;
}

static void finish_load(void) {
    if (!g_app.loader || WaitForSingleObject(g_app.loader, 0) != WAIT_OBJECT_0) return;
    CloseHandle(g_app.loader);
    g_app.loader = 0;
    if (g_app.pending_load) {
        start_load();
        return;
    }

    if (g_app.discard_load) {
        g_app.index_watch = 0;
        search_index_cancel(&g_app.search);
        g_app.view_nodes = 0;
        g_app.inserted_nodes = 0;
        memory_reset_solution(&g_app.memory);
        return;
    }
    g_app.loaded = g_app.load_ok;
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
    } else {
        recent_add(str_cstr(g_app.path_utf8));
    }
}

static b32 reveal_step(void);
static void finder_poll(void);
static void apply_finder_theme(void);

// ---------------------------------------------------------------------------
// Antivirus exclusion. Microsoft Defender scans every file the indexer opens;
// on a large solution that can cost more CPU than the indexing itself and
// leave the indexer waiting. When a finished index run shows that
// (exclusion_worth_offering), the IDE offers once per solution to exclude the
// solution's source folders; File > Exclude Solution Folders from Defender
// offers it on demand. The exclusion is added by PowerShell's
// Add-MpPreference, run elevated, so Windows asks for administrator approval.

#define DEFENDER_SECTION L"DefenderPrompt"
#define DEFENDER_MESSAGE_CAPACITY 8192

// INI keys cannot hold arbitrary paths; a hash of the folded path can.
static void defender_prompt_key(wchar_t* key, u32 capacity) {
    u64 hash = 1469598103934665603ull;
    for (const char* c = g_app.path_utf8; *c; ++c) {
        char folded = *c >= 'A' && *c <= 'Z' ? (char)(*c + ('a' - 'A')) : *c == '/' ? '\\' : *c;
        hash = (hash ^ (u8)folded) * 1099511628211ull;
    }
    swprintf(key, capacity, L"%016llx", (unsigned long long)hash);
}

// Declined prompts are remembered next to the recent solutions.
static b32 defender_prompt_declined(void) {
    if (!g_app.recent_storage_ready) return 0;
    wchar_t key[32], value[16];
    defender_prompt_key(key, ARRAY_COUNT(key));
    return GetPrivateProfileStringW(DEFENDER_SECTION, key, L"", value, ARRAY_COUNT(value), g_app.recent_file_path) != 0;
}

static void defender_prompt_decline(void) {
    if (!g_app.recent_storage_ready) return;
    wchar_t key[32];
    defender_prompt_key(key, ARRAY_COUNT(key));
    WritePrivateProfileStringW(DEFENDER_SECTION, key, L"declined", g_app.recent_file_path);
}

// Folders that must never be excluded, nor any folder containing them.
static u32 defender_protected_dirs(Arena* arena, String* out, u32 capacity) {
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
        String dir = wide_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", path, ARRAY_COUNT(path));
    if (len == 0 || len + 16 >= ARRAY_COUNT(path)) return count;
    for (u32 i = 0; i < ARRAY_COUNT(profile_folders) && count < capacity; ++i) {
        swprintf(path + len, ARRAY_COUNT(path) - len, L"\\%ls", profile_folders[i]);
        String dir = wide_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    return count;
}

// The folders holding the solution's source files (see exclusions.h). The
// roots point into the index and the solution path; `arena` holds the
// protected folders and must outlive the roots.
static void defender_roots(Arena* arena, ExclusionRoots* roots) {
    String* protected_dirs = ARENA_PUSH_ARRAY_NOZERO(arena, String, 16);
    u32 protected_count = protected_dirs ? defender_protected_dirs(arena, protected_dirs, 16) : 0;
    exclusion_roots_begin(roots, path_directory(str_cstr(g_app.path_utf8)), protected_dirs, protected_count);
    SearchIndex* x = &g_app.search;
    for (u32 f = 0; f < x->file_count; ++f) {
        if (x->file_lang[f] != SOURCE_NONE) exclusion_roots_add_file(roots, search_file_path(x, f));
    }
    exclusion_roots_finish(roots);
}

// Appends a UTF-8 path as a PowerShell single-quoted string. Doubling is the
// only escape such a string has; it applies to the typographic single quotes
// PowerShell also accepts as delimiters.
static b32 defender_append_quoted(wchar_t* out, u32 capacity, u32* len, String path) {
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

static b32 defender_append(wchar_t* out, u32 capacity, u32* len, const wchar_t* text) {
    u32 n = (u32)wcslen(text);
    if (*len + n >= capacity) return 0;
    memcpy(out + *len, text, (n + 1) * sizeof(wchar_t));
    *len += n;
    return 1;
}

static void defender_exclude(const ExclusionRoots* roots) {
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    const u32 capacity = DEFENDER_MESSAGE_CAPACITY;
    wchar_t* params = ARENA_PUSH_ARRAY_NOZERO(ui, wchar_t, capacity);
    u32 len = 0;
    b32 ok = params != 0 &&
             defender_append(params, capacity, &len,
                             L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command \"try { "
                             L"Add-MpPreference -ExclusionPath ");
    for (u32 i = 0; ok && i < roots->count; ++i) {
        ok = (i == 0 || defender_append(params, capacity, &len, L",")) &&
             defender_append_quoted(params, capacity, &len, roots->roots[i]);
    }
    ok = ok && defender_append(params, capacity, &len, L" -ErrorAction Stop; exit 0 } catch { exit 1 }\"");
    if (!ok) {
        arena_restore(mark);
        MessageBoxW(g_app.window, L"The folder paths are too long to pass to Microsoft Defender.", L"Jooballin IDE",
                    MB_OK | MB_ICONERROR);
        return;
    }
    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = g_app.window;
    info.lpVerb = L"runas";
    info.lpFile = L"powershell.exe";
    info.lpParameters = params;
    info.nShow = SW_HIDE;
    b32 started = ShellExecuteExW(&info) && info.hProcess;
    DWORD error = started ? 0 : GetLastError();
    arena_restore(mark);
    if (started) {
        g_app.defender_process = info.hProcess;
        SetWindowTextW(g_app.status, L"Adding Microsoft Defender exclusions...");
    } else if (error != ERROR_CANCELLED) { // declining the elevation prompt is an answer, not an error
        MessageBoxW(g_app.window, L"Unable to start PowerShell to add the Microsoft Defender exclusions.",
                    L"Jooballin IDE", MB_OK | MB_ICONERROR);
    }
}

// Reports the outcome of the elevated PowerShell once it exits.
static void defender_poll(void) {
    if (WaitForSingleObject(g_app.defender_process, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    if (!GetExitCodeProcess(g_app.defender_process, &code)) code = 1;
    CloseHandle(g_app.defender_process);
    g_app.defender_process = 0;
    if (code == 0) {
        MessageBoxW(g_app.window,
                    L"The folders were excluded from Microsoft Defender real-time scanning.\n\n"
                    L"Use File > Rebuild Symbol Index to index the solution again without scanning.",
                    L"Jooballin IDE", MB_OK | MB_ICONINFORMATION);
    } else {
        MessageBoxW(g_app.window,
                    L"Microsoft Defender did not accept the exclusions. Defender settings may be managed by "
                    L"your organization; ask your administrator to exclude the solution folders.",
                    L"Jooballin IDE", MB_OK | MB_ICONWARNING);
    }
}

// Offers the exclusion: unprompted with the evidence of the index run that
// warranted it, or on request (evidence = 0).
static void defender_offer(const ExclusionEvidence* evidence) {
    if (!g_app.loaded || g_app.loader) return;
    if (g_app.defender_process) {
        MessageBoxW(g_app.window, L"Microsoft Defender exclusions are already being added.", L"Jooballin IDE",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    ExclusionRoots roots;
    defender_roots(ui, &roots);
    const u32 capacity = DEFENDER_MESSAGE_CAPACITY;
    wchar_t* text = ARENA_PUSH_ARRAY_NOZERO(ui, wchar_t, capacity);
    if (!text) {
        arena_restore(mark);
        return;
    }
    if (!roots.count) {
        arena_restore(mark);
        if (!evidence) {
            MessageBoxW(g_app.window,
                        L"The solution's files are only in folders that should not be excluded (such as your user "
                        L"profile, Downloads or Program Files), so no folders can be suggested.",
                        L"Jooballin IDE", MB_OK | MB_ICONINFORMATION);
        }
        return;
    }
    u32 len = 0;
    if (evidence) {
        swprintf(text, capacity,
                 L"Microsoft Defender used %.1f s of CPU time scanning files while Jooballin IDE indexed %u source "
                 L"files (the IDE itself used %.1f s).\n\n",
                 (f64)evidence->antimalware_ms / 1000.0, evidence->files_parsed, (f64)evidence->process_ms / 1000.0);
        len = (u32)wcslen(text);
    }
    defender_append(text, capacity, &len,
                    L"Excluding these folders from real-time scanning usually makes indexing (and building) much "
                    L"faster:\n\n");
    for (u32 i = 0; i < roots.count; ++i) {
        wchar_t path[1024];
        utf8_to_wide(roots.roots[i], path, (int)ARRAY_COUNT(path));
        defender_append(text, capacity, &len, L"    ");
        defender_append(text, capacity, &len, path);
        defender_append(text, capacity, &len, L"\n");
    }
    defender_append(text, capacity, &len,
                    L"\nFiles in excluded folders are no longer scanned for malware, so only exclude folders whose "
                    L"contents you trust. Windows will ask for administrator permission.\n\nExclude these folders "
                    L"now?");
    if (evidence) {
        defender_append(text, capacity, &len,
                        L"\n\n(No stops asking for this solution. File > Exclude Solution Folders from Defender "
                        L"offers this again at any time.)");
    }
    int choice = MessageBoxW(g_app.window, text, L"Speed up indexing", MB_YESNO | MB_ICONQUESTION);
    // The roots borrow index memory: use them before anything can reload.
    if (choice == IDYES && g_app.loaded && !g_app.loader) defender_exclude(&roots);
    else if (choice != IDYES && evidence) defender_prompt_decline();
    arena_restore(mark);
}

// Evaluates a finished index run once and offers the exclusion when the
// antivirus scanner cost a lot.
static void defender_check_index(void) {
    SearchProgress progress;
    search_progress(&g_app.search, &progress);
    if (progress.state != SEARCH_STATE_READY) return;
    g_app.index_watch = 0;
    if (!g_app.index_cpu_ok) return;
    PlatformCpuUsage now;
    if (!platform_cpu_usage(&g_app.memory.ui, &now)) return;
    ExclusionEvidence evidence;
    evidence.files_parsed = progress.files_parsed;
    evidence.process_ms = now.process_ms - g_app.index_cpu.process_ms;
    evidence.antimalware_ms =
        now.antimalware_ms > g_app.index_cpu.antimalware_ms ? now.antimalware_ms - g_app.index_cpu.antimalware_ms : 0;
    evidence.antimalware_running = now.antimalware_running && g_app.index_cpu.antimalware_running;
    if (exclusion_worth_offering(&evidence) && !defender_prompt_declined()) defender_offer(&evidence);
}

static void work_slice(void) {
    finder_poll();
    if (g_app.defender_process) defender_poll();
    if (g_app.index_watch && g_app.loaded && !g_app.loader) defender_check_index();
    // The solution loader can replace index arrays; wait for its join before
    // borrowing any published symbol names on the UI thread.
    if (g_app.loaded && !g_app.loader) editor_index_slice();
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

static b32 recent_path_to_wide(const char* path) {
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, 0, 0);
    if (needed <= 0 || needed > PATH_CAPACITY) return 0;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                               g_app.wide_buffer, PATH_CAPACITY) == needed;
}

static void update_recent_menu(void) {
    if (!g_app.recent_menu) return;
    RemoveMenu(g_app.recent_menu, CMD_RECENT_BASE + RECENT_CAPACITY, MF_BYCOMMAND);
    for (u32 i = 0; i < RECENT_CAPACITY; ++i) {
        RemoveMenu(g_app.recent_menu, CMD_RECENT_BASE + i, MF_BYCOMMAND);
    }

    u32 visible_count = 0;
    for (u32 i = 0; i < g_app.recent_count; ++i) {
        if (!recent_path_to_wide(g_app.recent_paths + (u64)i * PATH_CAPACITY)) continue;
        AppendMenuW(g_app.recent_menu, MF_STRING, CMD_RECENT_BASE + i, g_app.wide_buffer);
        ++visible_count;
    }
    if (!visible_count) {
        AppendMenuW(g_app.recent_menu, MF_STRING | MF_GRAYED,
                    CMD_RECENT_BASE + RECENT_CAPACITY, L"No Recent Solutions");
    }
    DrawMenuBar(g_app.window);
}

static void recent_insert(String path) {
    if (!g_app.recent_paths || !path.len || path.len >= PATH_CAPACITY) return;
    u32 found = g_app.recent_count;
    for (u32 i = 0; i < g_app.recent_count; ++i) {
        if (strlen(g_app.recent_paths + (u64)i * PATH_CAPACITY) == path.len &&
            memcmp(g_app.recent_paths + (u64)i * PATH_CAPACITY, path.data, path.len) == 0) {
            found = i;
            break;
        }
    }
    if (found < g_app.recent_count) {
        for (u32 i = found; i > 0; --i) {
            memmove(g_app.recent_paths + (u64)i * PATH_CAPACITY,
                    g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY,
                    strlen(g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY) + 1);
        }
    } else if (g_app.recent_count < RECENT_CAPACITY) {
        ++g_app.recent_count;
        for (u32 i = g_app.recent_count - 1; i > 0; --i) {
            memmove(g_app.recent_paths + (u64)i * PATH_CAPACITY,
                    g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY,
                    strlen(g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY) + 1);
        }
    } else {
        for (u32 i = RECENT_CAPACITY - 1; i > 0; --i) {
            memmove(g_app.recent_paths + (u64)i * PATH_CAPACITY,
                    g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY,
                    strlen(g_app.recent_paths + (u64)(i - 1) * PATH_CAPACITY) + 1);
        }
    }
    char* first = g_app.recent_paths;
    memmove(first, path.data, path.len);
    first[path.len] = 0;
    update_recent_menu();
}

static void save_recent_solutions(void) {
    if (!g_app.recent_storage_ready) return;
    for (u32 i = 0; i < RECENT_CAPACITY; ++i) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + i);
        const wchar_t* value = 0;
        if (i < g_app.recent_count &&
            recent_path_to_wide(g_app.recent_paths + (u64)i * PATH_CAPACITY)) {
            value = g_app.wide_buffer;
        } else if (i < g_app.recent_count) {
            g_app.recent_storage_ready = 0;
            g_app.recent_storage_error = 1;
            SetWindowTextW(g_app.status, L"Unable to save recent solutions.");
            return;
        }
        if (!WritePrivateProfileStringW(L"Recent", key, value, g_app.recent_file_path)) {
            g_app.recent_storage_ready = 0;
            g_app.recent_storage_error = 1;
            SetWindowTextW(g_app.status, L"Unable to save recent solutions.");
            return;
        }
    }
    // Flushing the profile cache returns zero even on success.
    WritePrivateProfileStringW(0, 0, 0, g_app.recent_file_path);
}

static void recent_add(String path) {
    recent_insert(path);
    save_recent_solutions();
}

static void load_recent_solutions(void) {
    g_app.recent_paths = (char*)arena_push_zero(&g_app.memory.permanent,
                                                (u64)RECENT_CAPACITY * PATH_CAPACITY, 1);
    g_app.recent_file_path = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, PATH_CAPACITY);
    if (!g_app.recent_paths || !g_app.recent_file_path) {
        g_app.recent_storage_error = 1;
        return;
    }

    if (FAILED(SHGetFolderPathW(0, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, 0,
                                SHGFP_TYPE_CURRENT, g_app.wide_buffer))) {
        g_app.recent_storage_error = 1;
        return;
    }
    u32 base_len = (u32)wcslen(g_app.wide_buffer);
    if (base_len + (u32)wcslen(L"\\JooballinIDE\\recent.ini") >= PATH_CAPACITY) {
        g_app.recent_storage_error = 1;
        return;
    }
    memcpy(g_app.recent_file_path, g_app.wide_buffer, (base_len + 1) * sizeof(wchar_t));
    memcpy(g_app.recent_file_path + base_len, L"\\JooballinIDE", sizeof(L"\\JooballinIDE"));
    if (!CreateDirectoryW(g_app.recent_file_path, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        g_app.recent_storage_error = 1;
        return;
    }
    base_len = (u32)wcslen(g_app.recent_file_path);
    memcpy(g_app.recent_file_path + base_len, L"\\recent.ini", sizeof(L"\\recent.ini"));
    g_app.recent_storage_ready = 1;

    for (u32 n = RECENT_CAPACITY; n > 0; --n) {
        u32 i = n - 1;
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + i);
        DWORD length = GetPrivateProfileStringW(L"Recent", key, L"", g_app.wide_buffer,
                                                PATH_CAPACITY, g_app.recent_file_path);
        int bytes = length && length < (DWORD)(PATH_CAPACITY - 1)
                        ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, g_app.wide_buffer,
                                              (int)length + 1, g_app.path_utf8, PATH_CAPACITY,
                                              0, 0)
                        : 0;
        if (bytes > 0) {
            recent_insert(str_cstr(g_app.path_utf8));
        }
    }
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

static b32 finder_text_mode(void) {
    return g_app.finder_mode == SEARCH_FIND_CURRENT || g_app.finder_mode == SEARCH_FIND_ALL;
}

static b32 finder_reference_mode(void) {
    return g_app.finder_mode == SEARCH_REFERENCES;
}

static void finder_layout(void);

static void finder_reset_results(void) {
    g_app.finder_count = 0;
    g_app.finder_fresh = 1;
    if (g_app.finder_list) {
        ListView_SetItemCountEx(g_app.finder_list, 0, 0);
        InvalidateRect(g_app.finder_list, 0, TRUE);
    }
}

static void finder_set_status(const char* text) {
    if (!g_app.finder_status || strcmp(text, g_app.finder_status_text) == 0) return;
    snprintf(g_app.finder_status_text, sizeof(g_app.finder_status_text), "%s", text);
    set_window_text_utf8(g_app.finder_status, str_cstr(text));
    finder_layout();
}

static wchar_t finder_fold(wchar_t c) {
    return c >= L'A' && c <= L'Z' ? (wchar_t)(c + (L'a' - L'A')) : c;
}

static u32 finder_scan_current(const wchar_t* query, u32 query_len, u32 threshold, b32 forward,
                               u32* candidate, u32* first, u32* last) {
    u32 prefix[SEARCH_MAX_QUERY];
    *candidate = INVALID_INDEX;
    *first = INVALID_INDEX;
    *last = INVALID_INDEX;
    if (!query_len || query_len > SEARCH_MAX_QUERY || g_app.editor_node == INVALID_INDEX) return 0;
    g_app.syntax_length = (u32)GetWindowTextW(g_app.details, g_app.syntax_text, TEXT_PREVIEW_MAX_BYTES + 1);
    g_app.syntax_dirty = 1;
    prefix[0] = 0;
    u32 matched = 0;
    for (u32 i = 1; i < query_len; ++i) {
        while (matched && finder_fold(query[matched]) != finder_fold(query[i])) matched = prefix[matched - 1];
        if (finder_fold(query[matched]) == finder_fold(query[i])) ++matched;
        prefix[i] = matched;
    }
    u32 count = 0;
    matched = 0;
    for (u32 i = 0; i < g_app.syntax_length; ++i) {
        while (matched && finder_fold(query[matched]) != finder_fold(g_app.syntax_text[i])) {
            matched = prefix[matched - 1];
        }
        if (finder_fold(query[matched]) == finder_fold(g_app.syntax_text[i])) ++matched;
        if (matched == query_len) {
            u32 start = i + 1 - query_len;
            if (*first == INVALID_INDEX) *first = start;
            *last = start;
            if (forward) {
                if (*candidate == INVALID_INDEX && start >= threshold) *candidate = start;
            } else if (start < threshold) {
                *candidate = start;
            }
            ++count;
            matched = prefix[matched - 1];
        }
    }
    return count;
}

static u32 finder_current_query(wchar_t* query) {
    s32 length = GetWindowTextW(g_app.finder_edit, query, SEARCH_MAX_QUERY + 1);
    return length > 0 ? (u32)length : 0;
}

static void finder_update_current(void) {
    if (g_app.finder_mode != SEARCH_FIND_CURRENT) return;
    wchar_t query[SEARCH_MAX_QUERY + 1];
    u32 query_len = finder_current_query(query);
    u32 candidate, first, last;
    g_app.finder_count = finder_scan_current(query, query_len, INVALID_INDEX, 1,
                                             &candidate, &first, &last);
    (void)candidate;
    (void)first;
    (void)last;
    finder_update_status();
}

static void finder_navigate_current(b32 forward) {
    if (g_app.editor_node == INVALID_INDEX) return;
    wchar_t query[SEARCH_MAX_QUERY + 1];
    u32 query_len = finder_current_query(query);
    if (!query_len) return;
    DWORD selection_start = 0, selection_end = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&selection_start, (LPARAM)&selection_end);
    u32 threshold = (u32)selection_start;
    if (forward && selection_end > selection_start) ++threshold;
    u32 candidate, first, last;
    g_app.finder_count = finder_scan_current(query, query_len, threshold, forward,
                                             &candidate, &first, &last);
    if (candidate == INVALID_INDEX) candidate = forward ? first : last;
    finder_update_status();
    if (candidate == INVALID_INDEX) return;
    SendMessageW(g_app.details, EM_SETSEL, candidate, candidate + query_len);
    SendMessageW(g_app.details, EM_SCROLLCARET, 0, 0);
}

static void finder_update_status(void) {
    char text[256];
    if (g_app.finder_mode == SEARCH_FIND_CURRENT) {
        if (!g_app.loaded || g_app.editor_node == INVALID_INDEX) {
            finder_set_status("Open a file to search.");
        } else {
            snprintf(text, sizeof(text), "%u match%s", g_app.finder_count,
                     g_app.finder_count == 1 ? "" : "es");
            finder_set_status(text);
        }
        return;
    }
    if (!g_app.loaded) {
        snprintf(text, sizeof(text), "%s", g_app.loader ? "Loading solution..." : "No solution is open.");
        finder_set_status(text);
        return;
    }
    SearchProgress progress;
    search_progress(&g_app.search, &progress);
    if (finder_reference_mode()) {
        const SearchReferenceInfo* info = &g_app.finder_ref_info;
        char indexing[96];
        indexing[0] = 0;
        if (progress.state == SEARCH_STATE_INDEXING) {
            snprintf(indexing, sizeof(indexing), " | indexing %u of %u source files", progress.files_done,
                     progress.source_files);
        }
        if (!g_app.finder_query[0]) {
            snprintf(text, sizeof(text), "Put the caret on an identifier and press Alt+Shift+F, or type one%s",
                     indexing);
        } else if (info->total > g_app.finder_count) {
            snprintf(text, sizeof(text), "%u references in %u+ files%s (first %u shown) | scan %.2f ms%s%s",
                     info->total, info->files, g_app.finder_searching ? " so far" : "", g_app.finder_count,
                     info->scan_ms, indexing, progress.truncated ? " | TRUNCATED: index capacity exhausted" : "");
        } else {
            snprintf(text, sizeof(text), "%u reference%s in %u file%s%s | scan %.2f ms | %u identifiers indexed%s%s",
                     g_app.finder_count, g_app.finder_count == 1 ? "" : "s", info->files, info->files == 1 ? "" : "s",
                     g_app.finder_searching ? " so far" : "", info->scan_ms, progress.references, indexing,
                     progress.truncated ? " | TRUNCATED: index capacity exhausted" : "");
        }
        finder_set_status(text);
        return;
    }
    char matches[64];
    if (g_app.finder_count == SEARCH_MAX_RESULTS && finder_text_mode()) {
        snprintf(matches, sizeof(matches), "at least %u matches", g_app.finder_count);
    } else if (g_app.finder_count == SEARCH_MAX_RESULTS) {
        snprintf(matches, sizeof(matches), "best %u matches", g_app.finder_count);
    } else {
        snprintf(matches, sizeof(matches), "%u match%s", g_app.finder_count, g_app.finder_count == 1 ? "" : "es");
    }
    if (finder_text_mode()) {
        snprintf(text, sizeof(text), "%s%s | %s | %u files indexed",
                 matches, g_app.finder_searching ? " so far" : "",
                 g_app.finder_mode == SEARCH_FIND_CURRENT ? "current file" : "all files",
                 progress.files);
    } else if (progress.state == SEARCH_STATE_INDEXING) {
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
    if (g_app.finder_mode == SEARCH_FIND_CURRENT) {
        finder_update_current();
        return;
    }
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    s32 length = GetWindowTextLengthW(g_app.finder_edit);
    wchar_t* wide = ARENA_PUSH_ARRAY(ui, wchar_t, length + 1);
    if (wide) {
        GetWindowTextW(g_app.finder_edit, wide, length + 1);
        String text = wide_to_utf8(ui, wide);
        if (finder_reference_mode()) {
            if (!g_app.loaded) text = str_make("", 0);
            String name = str_trim(text);
            u32 copy = MIN(name.len, (u32)SEARCH_MAX_QUERY);
            if (copy) memcpy(g_app.finder_query, name.data, copy);
            g_app.finder_query[copy] = 0;
            finder_reset_results();
            memset(&g_app.finder_ref_info, 0, sizeof(g_app.finder_ref_info));
            g_app.finder_searching = copy != 0;
            search_references_query(&g_app.search, str_make(g_app.finder_query, copy));
        } else if (finder_text_mode()) {
            if (!g_app.loaded) text = str_make("", 0);
            u32 copy = MIN(text.len, (u32)SEARCH_MAX_QUERY);
            while (copy && copy < text.len && ((u8)text.data[copy] & 0xC0) == 0x80) --copy;
            if (copy) memcpy(g_app.finder_query, text.data, copy);
            g_app.finder_query[copy] = 0;
            finder_reset_results();
            g_app.finder_searching = text.len != 0;
            u32 file = g_app.finder_mode == SEARCH_FIND_CURRENT ? g_app.current_file : INVALID_INDEX;
            search_find_query(&g_app.search, (SearchMode)g_app.finder_mode, file, text);
        } else {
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

// Pulls new results from the search thread (called by the work timer).
static void finder_poll(void) {
    if (!finder_visible()) return;
    if (g_app.loaded && g_app.finder_mode != SEARCH_FIND_CURRENT) {
        u32 version = 0;
        b32 searching = 0;
        if (atomic_load_u32(&g_app.search.results_version) != g_app.finder_version || g_app.finder_searching) {
            s32 selected = ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED);
            u32 item = INVALID_INDEX, line = 0, column = 0;
            u64 key = ~(u64)0;
            b32 references = finder_reference_mode();
            if (selected >= 0 && (u32)selected < g_app.finder_count) {
                if (references) {
                    key = g_app.finder_refs[selected];
                } else {
                    SearchResult* result = &g_app.finder_results[selected];
                    item = result->item;
                    line = result->line;
                    column = result->column;
                }
            }
            u32 count = references
                ? search_reference_results(&g_app.search, g_app.finder_refs, SEARCH_MAX_REFERENCES, &version,
                                           &searching, &g_app.finder_ref_info)
                : search_results(&g_app.search, g_app.finder_results, SEARCH_MAX_RESULTS, &version, &searching);
            if (version != g_app.finder_version) {
                g_app.finder_version = version;
                g_app.finder_count = count;
                ListView_SetItemCountEx(g_app.finder_list, count, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
                InvalidateRect(g_app.finder_list, 0, FALSE);
                if (g_app.finder_fresh) {
                    finder_select(0);
                    if (count) g_app.finder_fresh = 0;
                } else {
                    s32 keep = -1;
                    for (u32 i = 0; i < count; ++i) {
                        b32 same;
                        if (references) {
                            same = g_app.finder_refs[i] == key;
                        } else {
                            SearchResult* result = &g_app.finder_results[i];
                            same = result->item == item && result->line == line && result->column == column;
                        }
                        if (same) {
                            keep = (s32)i;
                            break;
                        }
                    }
                    if (keep >= 0) finder_select(keep);
                    else ListView_SetItemState(g_app.finder_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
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
    if (g_app.finder_mode == SEARCH_FIND_CURRENT) {
        s32 button_width = finder_pixels(72);
        s32 button_height = MAX(finder_pixels(28), metrics.tmHeight + finder_pixels(8));
        s32 row_top = pad + edit_height + gap;
        MoveWindow(g_app.finder_edit, pad, pad, content_width, edit_height, TRUE);
        MoveWindow(g_app.finder_prev, width - pad - 2 * button_width - gap, row_top,
                   button_width, button_height, TRUE);
        MoveWindow(g_app.finder_next, width - pad - button_width, row_top,
                   button_width, button_height, TRUE);
        MoveWindow(g_app.finder_status, pad, row_top, content_width - 2 * button_width - 2 * gap,
                   button_height, TRUE);
        ShowWindow(g_app.finder_list, SW_HIDE);
        ShowWindow(g_app.finder_prev, SW_SHOW);
        ShowWindow(g_app.finder_next, SW_SHOW);
        return;
    }
    ShowWindow(g_app.finder_list, SW_SHOW);
    ShowWindow(g_app.finder_prev, SW_HIDE);
    ShowWindow(g_app.finder_next, SW_HIDE);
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
    s32 first_percent = g_app.finder_mode == SEARCH_FILES ? 28
                        : finder_text_mode() || finder_reference_mode() ? 20 : 38;
    s32 second_percent = g_app.finder_mode == SEARCH_FILES ? 20
                         : g_app.finder_mode == SEARCH_FIND_ALL || finder_reference_mode() ? 35 : 18;
    s32 first = list_width * first_percent / 100;
    s32 second = list_width * second_percent / 100;
    ListView_SetColumnWidth(g_app.finder_list, 0, first);
    ListView_SetColumnWidth(g_app.finder_list, 1, second);
    ListView_SetColumnWidth(g_app.finder_list, 2, list_width - first - second);
}

static void finder_hide(void) {
    if (finder_visible()) {
        ShowWindow(g_app.finder, SW_HIDE);
        InvalidateRect(g_app.details, 0, FALSE);
    }
}

// Shows the finder in `mode`. `text` (may be null) replaces the query; a
// mode switch without text clears it.
static void show_finder_text(SearchMode mode, const wchar_t* text) {
    if (!g_app.finder) return;
    b32 switched = g_app.finder_mode != (u32)mode;
    b32 compact_changed = (g_app.finder_mode == SEARCH_FIND_CURRENT) != (mode == SEARCH_FIND_CURRENT);
    g_app.finder_mode = (u32)mode;
    SendMessageW(g_app.finder_edit, EM_SETCUEBANNER, TRUE,
                 (LPARAM)(mode == SEARCH_FILES ? L"Open any file: type a name or part of a path"
                   : mode == SEARCH_SYMBOLS ? L"Go to symbol: type a name, or Type::member"
                   : mode == SEARCH_FIND_CURRENT ? L"Find in the active file"
                   : mode == SEARCH_REFERENCES ? L"Find all references: an exact identifier"
                                               : L"Find in all solution files"));
    if (text) SetWindowTextW(g_app.finder_edit, text); // EN_CHANGE posts the query
    else if (switched) SetWindowTextW(g_app.finder_edit, L"");
    const wchar_t* title = mode == SEARCH_FILES ? L"Open Any File"
                           : mode == SEARCH_SYMBOLS ? L"Go To Symbol"
                           : mode == SEARCH_FIND_CURRENT ? L"Find"
                           : mode == SEARCH_REFERENCES ? L"Find All References"
                                                       : L"Find in Files";
    SetWindowTextW(g_app.finder, title);
    b32 located = mode == SEARCH_FIND_ALL || mode == SEARCH_REFERENCES;
    const wchar_t* labels[3] = {
        mode == SEARCH_FILES || finder_text_mode() || located ? L"File" : L"Symbol",
        located ? L"Location" : mode == SEARCH_FILES ? L"Project"
                              : finder_text_mode() ? L"Location" : L"Kind",
        located ? L"Source" : mode == SEARCH_FILES ? L"Folder" : L"Location",
    };
    for (s32 column = 0; column < 3; ++column) {
        LVCOLUMNW info;
        ZeroMemory(&info, sizeof(info));
        info.mask = LVCF_TEXT;
        info.pszText = (wchar_t*)labels[column];
        ListView_SetColumn(g_app.finder_list, column, &info);
    }
    RECT owner_frame;
    GetWindowRect(g_app.window, &owner_frame);
    RECT work = finder_work_area(g_app.window);
    RECT desired = finder_frame(mode == SEARCH_FIND_CURRENT ? 520 : FINDER_WIDTH,
                                mode == SEARCH_FIND_CURRENT ? 126 : FINDER_HEIGHT);
    s32 width = desired.right - desired.left;
    s32 height = desired.bottom - desired.top;
    RECT frame = owner_frame;
    if (g_app.finder_positioned) {
        GetWindowRect(g_app.finder, &frame);
        if (!compact_changed) {
            width = frame.right - frame.left;
            height = frame.bottom - frame.top;
        }
    }
    s32 x = g_app.finder_positioned ? frame.left : owner_frame.left + (owner_frame.right - owner_frame.left - width) / 2;
    s32 y = g_app.finder_positioned ? frame.top : owner_frame.top + finder_pixels(60);
    width = MIN(width, work.right - work.left);
    height = MIN(height, work.bottom - work.top);
    x = MAX(work.left, MIN(x, work.right - width));
    y = MAX(work.top, MIN(y, work.bottom - height));
    SetWindowPos(g_app.finder, HWND_TOP, x, y, width, height, SWP_SHOWWINDOW);
    g_app.finder_positioned = 1;
    finder_layout();
    SetForegroundWindow(g_app.finder);
    SetFocus(g_app.finder_edit);
    SendMessageW(g_app.finder_edit, EM_SETSEL, 0, -1);
    finder_post_query();
    finder_poll();
    InvalidateRect(g_app.details, 0, FALSE);
}

static void show_finder(SearchMode mode) {
    show_finder_text(mode, 0);
}

// Find All References of the identifier at editor character `position`.
// Without one the finder still opens, keeping the previous query.
static void find_references_at(u32 position) {
    char name[SEARCH_MAX_QUERY + 1];
    wchar_t wide[SEARCH_MAX_QUERY + 1];
    if (editor_identifier_at(position, name, sizeof(name))) {
        utf8_to_wide(str_cstr(name), wide, (int)ARRAY_COUNT(wide));
        show_finder_text(SEARCH_REFERENCES, wide);
    } else {
        show_finder(SEARCH_REFERENCES);
    }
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
            s32 match_start = start;
            s32 match_end = start + length;
            if (g_app.reveal_match && g_app.finder_query[0] && g_app.reveal_column <= (u32)length) {
                wchar_t query[SEARCH_MAX_QUERY + 1];
                utf8_to_wide(str_cstr(g_app.finder_query), query, (int)ARRAY_COUNT(query));
                s32 query_len = lstrlenW(query);
                if (query_len > 0 && g_app.reveal_column + (u32)query_len <= (u32)length) {
                    match_start = start + (s32)g_app.reveal_column;
                    match_end = match_start + query_len;
                }
            }
            SendMessageW(g_app.details, EM_SETSEL, (WPARAM)match_start, (LPARAM)match_end);
            s32 first = (s32)SendMessageW(g_app.details, EM_GETFIRSTVISIBLELINE, 0, 0);
            s32 target = line > 5 ? line - 5 : 0;
            SendMessageW(g_app.details, EM_LINESCROLL, 0, (LPARAM)(target - first));
        }
    } else {
        SetFocus(g_app.treeview);
    }
    g_app.reveal_match = 0;
    return 1;
}

static void finder_open(s32 index) {
    if (!g_app.loaded || index < 0 || (u32)index >= g_app.finder_count) return;
    SearchIndex* x = &g_app.search;
    if (finder_reference_mode()) {
        u64 key = g_app.finder_refs[index];
        u32 file = search_reference_file(key);
        if (file >= x->file_count) return;
        finder_hide();
        SetForegroundWindow(g_app.window);
        g_app.reveal_node = x->file_node[file];
        g_app.reveal_line = search_reference_line(key);
        g_app.reveal_column = search_reference_column(key);
        // A saturated column is not exact: select the whole line instead.
        g_app.reveal_match = g_app.reveal_column < REFERENCE_MAX_COLUMN;
        g_app.reveal_start = platform_ticks();
        reveal_step();
        return;
    }
    u32 item = g_app.finder_results[index].item;
    u32 file = item;
    u32 line = 0;
    if (g_app.finder_mode == SEARCH_SYMBOLS) {
        if (item >= atomic_load_u32(&x->symbol_count)) return;
        file = x->symbol_file[item];
        line = x->symbol_line[item];
    } else if (finder_text_mode()) {
        line = g_app.finder_results[index].line;
    }
    if (file >= x->file_count) return;
    finder_hide();
    SetForegroundWindow(g_app.window);
    g_app.reveal_node = x->file_node[file];
    g_app.reveal_line = line;
    g_app.reveal_column = g_app.finder_results[index].column;
    g_app.reveal_match = finder_text_mode();
    g_app.reveal_start = platform_ticks();
    reveal_step();
}

// The kind of the symbol named finder_query that file `file` declares on
// `line` ("A::B" declares "B"), or null when the reference is a use.
static const char* reference_declaration_kind(SearchIndex* x, u32 file, u32 line) {
    u64 range = atomic_load_u64(&x->file_symbols[file]);
    u32 first = (u32)(range >> 32);
    u32 count = (u32)range;
    String want = str_cstr(g_app.finder_query);
    for (u32 s = first; s < first + count; ++s) {
        if (x->symbol_line[s] != line) continue;
        String name = search_symbol_name(x, s);
        if (name.len < want.len || memcmp(name.data + name.len - want.len, want.data, want.len) != 0) continue;
        char before = name.len > want.len ? name.data[name.len - want.len - 1] : ':';
        if (before == ':' || before == '.') return symbol_kind_name(x->symbol_kind[s]);
    }
    return 0;
}

static void finder_reference_text(u32 index, u32 column, wchar_t* out, int capacity) {
    SearchIndex* x = &g_app.search;
    u64 key = g_app.finder_refs[index];
    u32 file = search_reference_file(key);
    if (file >= x->file_count) return;
    char text[1024];
    if (column == 0) {
        String name = search_file_name(x, file);
        const char* kind = reference_declaration_kind(x, file, search_reference_line(key));
        snprintf(text, sizeof(text), "%.*s%s%s", (int)name.len, name.data, kind ? "  -  " : "", kind ? kind : "");
    } else if (column == 1) {
        String path = search_file_path(x, file);
        snprintf(text, sizeof(text), "%.*s:%u:%u", (int)path.len, path.data, search_reference_line(key),
                 search_reference_column(key) + 1);
    } else {
        char preview[SEARCH_REFERENCE_PREVIEW];
        search_reference_preview(x, g_app.finder_ref_info.generation, index, preview, sizeof(preview));
        wchar_t wide[SEARCH_REFERENCE_PREVIEW];
        utf8_to_wide(str_cstr(preview), wide, ARRAY_COUNT(wide));
        s32 length = MIN(lstrlenW(wide), capacity - 1);
        if (length && wide[length - 1] >= 0xD800 && wide[length - 1] <= 0xDBFF) --length;
        memcpy(out, wide, (u32)length * sizeof(wchar_t));
        out[length] = 0;
        return;
    }
    utf8_to_wide(str_cstr(text), out, capacity);
}

static void finder_display_text(u32 index, u32 column, wchar_t* out, int capacity) {
    if (capacity <= 0) return;
    out[0] = 0;
    if (!g_app.loaded || index >= g_app.finder_count) return;
    if (finder_reference_mode()) {
        finder_reference_text(index, column, out, capacity);
        return;
    }
    SearchIndex* x = &g_app.search;
    u32 item = g_app.finder_results[index].item;
    char text[1024];
    text[0] = 0;
    if (g_app.finder_mode == SEARCH_FILES) {
        if (item >= x->file_count) return;
        String value = column == 0 ? search_file_name(x, item)
                     : column == 1 ? search_file_project(x, item)
                                   : path_directory(search_file_path(x, item));
        utf8_to_wide(value, out, capacity);
        return;
    }
    if (finder_text_mode()) {
        if (item >= x->file_count) return;
        String name = search_file_name(x, item);
        if (column == 0) {
            utf8_to_wide(name, out, capacity);
        } else if (column == 1) {
            if (g_app.finder_mode == SEARCH_FIND_ALL) {
                String path = search_file_path(x, item);
                snprintf(text, sizeof(text), "%.*s:%u:%u", (int)path.len, path.data,
                         g_app.finder_results[index].line, g_app.finder_results[index].column + 1);
                utf8_to_wide(str_cstr(text), out, capacity);
            } else {
                utf8_to_wide(search_file_project(x, item), out, capacity);
            }
        } else {
            if (g_app.finder_mode == SEARCH_FIND_CURRENT) {
                snprintf(text, sizeof(text), "line %u", g_app.finder_results[index].line);
            } else {
                wchar_t preview[SEARCH_MAX_PREVIEW];
                utf8_to_wide(str_cstr(g_app.finder_results[index].preview), preview, ARRAY_COUNT(preview));
                s32 length = MIN(lstrlenW(preview), capacity - 1);
                if (length && preview[length - 1] >= 0xD800 && preview[length - 1] <= 0xDBFF) --length;
                memcpy(out, preview, (u32)length * sizeof(wchar_t));
                out[length] = 0;
                return;
            }
            utf8_to_wide(str_cstr(text), out, capacity);
        }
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
        if (g_app.finder_mode == SEARCH_FIND_CURRENT) {
            if (wparam == VK_RETURN) {
                finder_navigate_current(1);
                return 0;
            }
            if (wparam == VK_ESCAPE) {
                finder_hide();
                SetFocus(g_app.details);
                return 0;
            }
        }
        if (g_app.finder_mode != SEARCH_FIND_CURRENT) {
            s32 selected = ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED);
            s32 page = ListView_GetCountPerPage(g_app.finder_list);
            if (page < 1) page = 1;
            switch (wparam) {
                case VK_DOWN:  finder_select(selected + 1); return 0;
                case VK_UP:    finder_select(selected - 1); return 0;
                case VK_NEXT:  finder_select(selected + page); return 0;
                case VK_PRIOR: finder_select(selected - page); return 0;
                case VK_RETURN: finder_open(selected); return 0;
                case VK_ESCAPE: finder_hide(); SetFocus(g_app.treeview); return 0;
            }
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
            RECT frame = g_app.finder_mode == SEARCH_FIND_CURRENT ? finder_frame(420, 110)
                                                                  : finder_frame(720, 400);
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
            if (LOWORD(wparam) == WA_INACTIVE) {
                if (g_app.finder_mode != SEARCH_FIND_CURRENT) finder_hide();
            }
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
            if (LOWORD(wparam) == ID_FINDER_PREV && HIWORD(wparam) == BN_CLICKED) {
                finder_navigate_current(0);
                SetFocus(g_app.finder_edit);
                return 0;
            }
            if (LOWORD(wparam) == ID_FINDER_NEXT && HIWORD(wparam) == BN_CLICKED) {
                finder_navigate_current(1);
                SetFocus(g_app.finder_edit);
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
    g_app.finder_prev = CreateWindowExW(0, L"BUTTON", L"Prev", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
                                        0, 0, 0, 0, g_app.finder, (HMENU)(INT_PTR)ID_FINDER_PREV, g_app.instance, 0);
    g_app.finder_next = CreateWindowExW(0, L"BUTTON", L"Next", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
                                        0, 0, 0, 0, g_app.finder, (HMENU)(INT_PTR)ID_FINDER_NEXT, g_app.instance, 0);
    SendMessageW(g_app.finder_edit, EM_SETLIMITTEXT, SEARCH_MAX_QUERY, 0);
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
    set_font(g_app.finder_prev);
    set_font(g_app.finder_next);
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
    accels[5].fVirt = FVIRTKEY | FCONTROL; accels[5].key = 'F'; accels[5].cmd = CMD_FIND_CURRENT;
    accels[6].fVirt = FVIRTKEY | FCONTROL | FSHIFT; accels[6].key = 'F'; accels[6].cmd = CMD_FIND_ALL;
    accels[7].fVirt = FVIRTKEY | FCONTROL; accels[7].key = 'S'; accels[7].cmd = CMD_SAVE;
    accels[8].fVirt = FVIRTKEY | FCONTROL; accels[8].key = 'W'; accels[8].cmd = CMD_CLOSE_TAB;
    accels[9].fVirt = FVIRTKEY | FALT | FSHIFT; accels[9].key = 'F'; accels[9].cmd = CMD_FIND_REFERENCES;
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
    SetWindowSubclass(g_app.details, editor_proc, 1, 0);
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
    g_app.recent_menu = CreatePopupMenu();
    AppendMenuW(file_menu, MF_POPUP, (UINT_PTR)g_app.recent_menu, L"Open &Recent");
    AppendMenuW(file_menu, MF_STRING, CMD_RELOAD, L"&Reload Solution\tF5");
    AppendMenuW(file_menu, MF_STRING, CMD_REBUILD_INDEX, L"Re&build Symbol Index");
    AppendMenuW(file_menu, MF_STRING, CMD_DEFENDER_EXCLUDE, L"Exclude Solution Folders from &Defender...");
    AppendMenuW(file_menu, MF_STRING, CMD_CLOSE, L"&Close Solution");
    AppendMenuW(file_menu, MF_STRING, CMD_SAVE, L"&Save File\tCtrl+S");
    AppendMenuW(file_menu, MF_STRING, CMD_CLOSE_TAB, L"&Close Tab\tCtrl+W");
    AppendMenuW(file_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(file_menu, MF_STRING, CMD_GOTO_FILE, L"Open &Any File...\tAlt+Shift+O");
    AppendMenuW(file_menu, MF_STRING, CMD_GOTO_SYMBOL, L"Go To &Symbol...\tAlt+Shift+S");
    AppendMenuW(file_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(file_menu, MF_STRING, CMD_EXIT, L"E&xit\tAlt+F4");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)file_menu, L"&File");
    HMENU edit_menu = CreatePopupMenu();
    AppendMenuW(edit_menu, MF_STRING, CMD_FIND_CURRENT, L"&Find...\tCtrl+F");
    AppendMenuW(edit_menu, MF_STRING, CMD_FIND_ALL, L"Find in &Files...\tCtrl+Shift+F");
    AppendMenuW(edit_menu, MF_STRING, CMD_FIND_REFERENCES, L"Find All &References\tAlt+Shift+F");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)edit_menu, L"&Edit");
    HMENU view_menu = CreatePopupMenu();
    AppendMenuW(view_menu, MF_STRING, CMD_EXPAND_ALL, L"&Expand All");
    AppendMenuW(view_menu, MF_STRING, CMD_COLLAPSE_ALL, L"&Collapse All");
    AppendMenuW(view_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(view_menu, MF_STRING, CMD_DARK_MODE, L"&Dark Mode");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)view_menu, L"&View");
    HMENU help_menu = CreatePopupMenu();
    AppendMenuW(help_menu, MF_STRING, CMD_ABOUT, L"&About");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)help_menu, L"&Help");
    SetMenu(window, menu);
    update_recent_menu();
    if (g_app.recent_storage_error) {
        SetWindowTextW(g_app.status, L"Recent solutions could not be loaded or saved.");
    }
    g_app.editor_menu = CreatePopupMenu();
    if (g_app.editor_menu) {
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_FIND_REFERENCES, L"Find All &References\tAlt+Shift+F");
        AppendMenuW(g_app.editor_menu, MF_SEPARATOR, 0, 0);
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_UNDO, L"&Undo\tCtrl+Z");
        AppendMenuW(g_app.editor_menu, MF_SEPARATOR, 0, 0);
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_CUT, L"Cu&t\tCtrl+X");
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_COPY, L"&Copy\tCtrl+C");
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_PASTE, L"&Paste\tCtrl+V");
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_DELETE, L"&Delete\tDel");
        AppendMenuW(g_app.editor_menu, MF_SEPARATOR, 0, 0);
        AppendMenuW(g_app.editor_menu, MF_STRING, CMD_EDIT_SELECT_ALL, L"Select &All\tCtrl+A");
    }
    create_finder(window);
    apply_theme(0);

    DragAcceptFiles(window, TRUE);
}

static void select_search_file(u32 node) {
    g_app.current_file = INVALID_INDEX;
    if (!g_app.loaded || !g_app.search.initialized || node >= g_app.tree.count) return;
    u8 kind = g_app.tree.nodes[node].kind;
    if (kind != NODE_FILE && kind != NODE_SOLUTION_FILE) return;
    String path = tree_node_path(&g_app.tree, &g_app.sol, node);
    g_app.current_file = strmap_get(&g_app.search.file_map, path);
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
            } else if (selected >= 0) {
                finder_update_current();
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
            select_search_file(node);
            update_details(node);
            finder_update_current();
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
                case CMD_REBUILD_INDEX:
                    if (g_app.path_utf8[0]) {
                        b32 queued = g_app.rebuild_index;
                        g_app.rebuild_index = 1;
                        if (!load_solution(str_cstr(g_app.path_utf8))) g_app.rebuild_index = queued;
                    }
                    return 0;
                case CMD_DEFENDER_EXCLUDE: defender_offer(0); return 0;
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
                case CMD_FIND_CURRENT: show_finder(SEARCH_FIND_CURRENT); return 0;
                case CMD_FIND_ALL: show_finder(SEARCH_FIND_ALL); return 0;
                case CMD_FIND_REFERENCES: {
                    DWORD start = 0, end = 0;
                    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
                    find_references_at(start);
                    return 0;
                }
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
            if (LOWORD(wparam) >= CMD_RECENT_BASE &&
                LOWORD(wparam) < CMD_RECENT_BASE + RECENT_CAPACITY) {
                u32 index = (u32)(LOWORD(wparam) - CMD_RECENT_BASE);
                if (index < g_app.recent_count) {
                    load_solution(str_cstr(g_app.recent_paths + (u64)index * PATH_CAPACITY));
                }
                return 0;
            }
            if (LOWORD(wparam) == ID_DETAILS && HIWORD(wparam) == EN_CHANGE &&
                !g_app.updating_details && g_app.editor_node != INVALID_INDEX) {
                g_app.syntax_dirty = 1;
                InvalidateRect(g_app.details, 0, FALSE);
                g_app.editor_dirty = 1;
                if (g_app.active_editor_tab < g_app.editor_tab_count) {
                    g_app.editor_tab_list[g_app.active_editor_tab].dirty = 1;
                    editor_update_tab_label(g_app.active_editor_tab);
                }
                finder_update_current();
                update_title();
                return 0;
            }
            break;
        case WM_CLOSE:
            if (editor_confirm_changes()) DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            if (g_app.editor_menu) DestroyMenu(g_app.editor_menu);
            g_app.editor_menu = 0;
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
    load_recent_solutions();
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.active_editor_tab = INVALID_INDEX;
    g_app.editor_node = INVALID_INDEX;
    g_app.reveal_node = INVALID_INDEX;
    g_app.current_file = INVALID_INDEX;
    // Without an index the finder still opens; it just never finds anything.
    app_init_search();

    CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // Optional: buffered painting still works, just without cached buffers.
    HRESULT buffered_paint = BufferedPaintInit();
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
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"Jooballin IDE", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 1200, 800, 0, 0, instance, 0);
    if (!window) return 1;
    if (!SetTimer(window, WORK_TIMER, WORK_INTERVAL_MS, 0)) {
        DestroyWindow(window);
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
    if (g_app.loader) {
        WaitForSingleObject(g_app.loader, INFINITE);
        CloseHandle(g_app.loader);
    }
    // Indexing threads stop at the next file and save what they learned.
    app_shutdown_search();
    if (g_app.accelerators) DestroyAcceleratorTable(g_app.accelerators);
    if (g_app.font) DeleteObject(g_app.font);
    if (SUCCEEDED(buffered_paint)) BufferedPaintUnInit();
    CoUninitialize();
    jobs_shutdown();
    memory_shutdown(&g_app.memory);
    return (int)msg.wParam;
}
