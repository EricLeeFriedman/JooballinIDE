// win32_main.cpp - the Windows shell of the IDE.
//
// A main window with a menu, a Solution Explorer tree on the left, a read-only
// details pane on the right and a status bar. The tree view never owns any
// data: every item stores the index of its TreeNode in lParam, text and icons
// are supplied on demand (LPSTR_TEXTCALLBACK / I_IMAGECALLBACK) and children
// are inserted lazily in short batches when a node is expanded.
//
// Model loading runs on a worker; only the UI thread touches window handles.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <stdio.h>

#include "jobs.h"
#include "jobs.h"
#include "memory.h"
#include "platform.h"
#include "solution.h"
#include "tree.h"

enum {
    ID_TREE = 100,
    ID_DETAILS,
    ID_STATUS,
    CMD_OPEN = 200,
    CMD_RELOAD,
    CMD_CLOSE,
    CMD_EXIT,
    CMD_EXPAND_ALL,
    CMD_COLLAPSE_ALL,
    CMD_ABOUT,
    CMD_DARK_MODE,
};

#define PATH_CAPACITY 32768
#define ICON_CACHE_SIZE 256 // power of two
#define SPLITTER_WIDTH 5
#define HEADER_HEIGHT 22
#define TEXT_PREVIEW_MAX_BYTES KB(512)
#define WORK_TIMER 1
#define WORK_INTERVAL_MS 10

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

struct App {
    Memory   memory;
    Solution sol;
    Tree     tree;
    b32      loaded;
    f64      tree_ms;
    HANDLE   loader;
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
    HWND      details;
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
};

static App g_app;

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
        String title = str_concat(ui, path_file_name(g_app.sol.path), STR(" - Jooballin IDE"));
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

static String read_text_preview(Arena* arena, String path) {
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
    return str_make(data + start, size - start);
}

static void update_details(u32 node_index) {
    Arena* ui = &g_app.memory.ui;
    ArenaMark mark = arena_mark(ui);
    if (g_app.loaded && node_index < g_app.tree.count) {
        TreeNode* node = &g_app.tree.nodes[node_index];
        if ((node->kind == NODE_FILE || node->kind == NODE_SOLUTION_FILE)) {
            String path = tree_node_path(&g_app.tree, &g_app.sol, node_index);
            if (is_text_file(path)) {
                set_window_text_utf8(g_app.details, read_text_preview(ui, path));
                arena_restore(mark);
                return;
            }
        }
    }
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
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Loading.

static void close_solution(void) {
    g_app.loaded = 0;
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
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    g_app.load_ok = solution_load(&g_app.memory, str_cstr(g_app.worker_path),
                                 solution_default_capacity(), &g_app.sol);
    if (g_app.load_ok) {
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
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

static void start_load(void) {
    memcpy(g_app.worker_path, g_app.path_utf8, strlen(g_app.path_utf8) + 1);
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

static void load_solution(String path) {
    if (!path.len || path.len >= PATH_CAPACITY) return;
    g_app.request_start = platform_ticks();
    memmove(g_app.path_utf8, path.data, path.len);
    g_app.path_utf8[path.len] = 0;
    g_app.loaded = 0;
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
    CloseHandle(g_app.loader);
    g_app.loader = 0;
    if (g_app.pending_load) {
        start_load();
        return;
    }

    if (g_app.discard_load) {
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
    }
}

static void work_slice(void) {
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
    s32 tree_height = height - HEADER_HEIGHT;
    if (tree_height < 0) tree_height = 0;
    MoveWindow(g_app.header, 0, 0, left, HEADER_HEIGHT, TRUE);
    MoveWindow(g_app.treeview, 0, HEADER_HEIGHT, left, tree_height, TRUE);
    s32 right = left + SPLITTER_WIDTH;
    s32 right_width = width - right;
    if (right_width < 0) right_width = 0;
    MoveWindow(g_app.details, right, 0, right_width, height, TRUE);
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
    g_app.details = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY |
            ES_AUTOVSCROLL | ES_AUTOHSCROLL,
        0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_DETAILS, g_app.instance, 0);
    SendMessageW(g_app.details, EM_SETLIMITTEXT, (WPARAM)TEXT_PREVIEW_MAX_BYTES, 0);
    g_app.status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                                   0, 0, 0, 0, window, (HMENU)(INT_PTR)ID_STATUS, g_app.instance, 0);

    SetWindowTheme(g_app.treeview, L"Explorer", 0);
    TreeView_SetExtendedStyle(g_app.treeview, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    set_font(g_app.header);
    set_font(g_app.treeview);
    set_font(g_app.details);
    set_font(g_app.status);
    SetWindowSubclass(g_app.status, status_proc, 1, 0);
    init_icons();

    HMENU menu = CreateMenu();
    HMENU file_menu = CreatePopupMenu();
    AppendMenuW(file_menu, MF_STRING, CMD_OPEN, L"&Open Solution...\tCtrl+O");
    AppendMenuW(file_menu, MF_STRING, CMD_RELOAD, L"&Reload Solution\tF5");
    AppendMenuW(file_menu, MF_STRING, CMD_CLOSE, L"&Close Solution");
    AppendMenuW(file_menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(file_menu, MF_STRING, CMD_EXIT, L"E&xit\tAlt+F4");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)file_menu, L"&File");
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
    apply_theme(0);

    DragAcceptFiles(window, TRUE);
}

// ---------------------------------------------------------------------------
// Window procedure.

static LRESULT on_notify(NMHDR* header) {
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
            update_details((u32)tv->itemNew.lParam);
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
                case CMD_CLOSE:  close_solution(); return 0;
                case CMD_EXIT:   DestroyWindow(window); return 0;
                case CMD_DARK_MODE: apply_theme(!g_app.light_mode); return 0;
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
                                L"Jooballin IDE\n\nA fast, read-only solution explorer for .sln and .slnx files.",
                                L"About Jooballin IDE", MB_OK | MB_ICONINFORMATION);
                    return 0;
            }
            break;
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
    g_app.instance = instance;

    if (!memory_init(&g_app.memory, memory_default_budget())) {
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

    CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX controls;
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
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
        jobs_shutdown();
        memory_shutdown(&g_app.memory);
        return 1;
    }

    ACCEL accels[3];
    accels[0].fVirt = FVIRTKEY | FCONTROL; accels[0].key = 'O';    accels[0].cmd = CMD_OPEN;
    accels[1].fVirt = FVIRTKEY;            accels[1].key = VK_F5;  accels[1].cmd = CMD_RELOAD;
    accels[2].fVirt = FVIRTKEY | FCONTROL; accels[2].key = 'R';    accels[2].cmd = CMD_RELOAD;
    g_app.accelerators = CreateAcceleratorTableW(accels, 3);

    ShowWindow(window, show);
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
    if (g_app.accelerators) DestroyAcceleratorTable(g_app.accelerators);
    if (g_app.font) DeleteObject(g_app.font);
    CoUninitialize();
    jobs_shutdown();
    memory_shutdown(&g_app.memory);
    return (int)msg.wParam;
}
