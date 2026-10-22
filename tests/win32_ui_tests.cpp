// Exercise the real window procedure and native tree control without wWinMain.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <stdio.h>

static DWORD g_ui_thread;
static volatile LONG g_ui_shell_calls;
static volatile LONG g_worker_shell_calls;
static int g_dialogs;

static void record_shell_call(void) {
    if (GetCurrentThreadId() == g_ui_thread) InterlockedIncrement(&g_ui_shell_calls);
    else InterlockedIncrement(&g_worker_shell_calls);
}

static DWORD_PTR test_file_info(LPCWSTR path, DWORD attributes, SHFILEINFOW* info,
                               UINT size, UINT flags) {
    record_shell_call();
    return SHGetFileInfoW(path, attributes, info, size, flags);
}

static HRESULT test_stock_icon(SHSTOCKICONID id, UINT flags, SHSTOCKICONINFO* info) {
    record_shell_call();
    return SHGetStockIconInfo(id, flags, info);
}

static int test_message_box(HWND, LPCWSTR text, LPCWSTR, UINT) {
    ++g_dialogs;
    printf("Unexpected GUI dialog: %ls\n", text);
    return IDOK;
}

#define SHGetFileInfoW test_file_info
#define SHGetStockIconInfo test_stock_icon
#define MessageBoxW test_message_box
#include "../src/win32_main.cpp"
#undef MessageBoxW
#undef SHGetStockIconInfo
#undef SHGetFileInfoW

static int g_checks;
static int g_failures;
static u32 g_pings;
static u32 g_ping_inserted_count;
static const UINT TEST_PING = WM_APP + 73;

#define CHECK(condition)                                                              \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(condition)) {                                                           \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);        \
        }                                                                             \
    } while (0)

static void require(b32 condition) {
    CHECK(condition);
    if (!condition) {
        fflush(stdout);
        ExitProcess(1);
    }
}

static LRESULT CALLBACK test_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == TEST_PING) {
        ++g_pings;
        g_ping_inserted_count = g_app.inserted_count;
        return 0;
    }
    return window_proc(window, message, wparam, lparam);
}

static void pump_messages(void) {
    MSG message;
    // Bound the drain too: a continuously busy queue must not defeat deadlines.
    for (u32 i = 0; i < 128 && PeekMessageW(&message, 0, 0, 0, PM_REMOVE); ++i) {
        if (message.message == WM_QUIT) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

static b32 busy(void) {
    return g_app.loader || g_app.pending_load || g_app.retiring ||
           g_app.expanding_all || g_app.collapsing_all ||
           g_app.pending_head != INVALID_INDEX;
}

static void settle(void) {
    ULONGLONG deadline = GetTickCount64() + 15000;
    while (busy() && GetTickCount64() < deadline) {
        pump_messages();
        work_slice();
        Sleep(1);
    }
    require(!busy());
    CHECK(g_dialogs == 0);
}

static void clear_solution(void) {
    close_solution();
    settle();
    CHECK(!g_app.loaded);
    CHECK(!g_app.loader);
    CHECK(!g_app.retiring);
    CHECK(g_app.view_nodes == 0);
    CHECK(g_app.inserted_nodes == 0);
    CHECK(g_app.inserted_count == 0);
    CHECK(TreeView_GetCount(g_app.treeview) == 0);
    CHECK(g_app.memory.scratch.used == 0);
    CHECK(g_app.memory.model.used == 0);
    CHECK(g_app.memory.tree.used == 0);
}

static void fixture_path(char* out, u32 capacity, const char* file) {
    int count = snprintf(out, capacity, "%s/Sample/%s", JOOBALLIN_TEST_DATA_DIR, file);
    require(count > 0 && (u32)count < capacity);
}

static void check_solution_path(const char* path) {
    static u8 buffer[KB(256)];
    Arena scratch;
    arena_init(&scratch, buffer, sizeof(buffer), "test path");
    ArenaMark mark = arena_mark(&g_app.memory.ui);
    String expected = platform_absolute_path(&g_app.memory.ui, &scratch, str_cstr(path));
    CHECK(g_app.sol.path == expected);
    arena_restore(mark);
}

static void check_native_order(void) {
    CHECK(TreeView_GetCount(g_app.treeview) == g_app.tree.count);
    CHECK(g_app.inserted_count == g_app.tree.count);
    CHECK(TreeView_GetRoot(g_app.treeview) == g_app.view_nodes[0].item);
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        HTREEITEM item = g_app.view_nodes[i].item;
        require(item != 0);
        HTREEITEM child = TreeView_GetChild(g_app.treeview, item);
        u32 index = g_app.tree.nodes[i].first_child;
        u32 count = 0;
        while (index != INVALID_INDEX && count < g_app.tree.count) {
            require(index < g_app.tree.count);
            CHECK(child == g_app.view_nodes[index].item);
            if (!child) break;
            TVITEMW native;
            ZeroMemory(&native, sizeof(native));
            native.mask = TVIF_PARAM;
            native.hItem = child;
            CHECK(TreeView_GetItem(g_app.treeview, &native));
            CHECK((u32)native.lParam == index);
            CHECK(TreeView_GetParent(g_app.treeview, child) == item);
            child = TreeView_GetNextSibling(g_app.treeview, child);
            index = g_app.tree.nodes[index].next_sibling;
            ++count;
        }
        CHECK(index == INVALID_INDEX);
        CHECK(child == 0);
        CHECK(count == g_app.tree.nodes[i].child_count);
    }
}

static void expand_all(void) {
    SendMessageW(g_app.window, WM_COMMAND, CMD_EXPAND_ALL, 0);
    settle();
    check_native_order();
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        if (g_app.tree.nodes[i].child_count) {
            CHECK(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[i].item,
                                       TVIS_EXPANDED) & TVIS_EXPANDED);
        }
    }
}

static void check_sample(void) {
    require(g_app.loaded && g_app.tree.count != 0);
    CHECK(g_app.sol.project_count == 4);
    CHECK(g_app.tree.loaded_projects == 3);
    CHECK(g_app.tree.file_count == 18);
    CHECK(g_app.tree.nodes[0].label == STR("Solution 'Sample' (3 of 4 projects)"));
    CHECK(tree_find_child(&g_app.tree, 0, STR("Solution Items")) != INVALID_INDEX);
    u32 src = tree_find_child(&g_app.tree, 0, STR("src"));
    require(src != INVALID_INDEX);
    CHECK(tree_find_child(&g_app.tree, src, STR("Libraries")) != INVALID_INDEX);
    CHECK(tree_find_child(&g_app.tree, src, STR("App")) != INVALID_INDEX);
    CHECK(tree_find_child(&g_app.tree, src, STR("Legacy")) != INVALID_INDEX);
    expand_all();
    SendMessageW(g_app.window, WM_COMMAND, CMD_COLLAPSE_ALL, 0);
    settle();
    for (u32 i = 1; i < g_app.tree.count; ++i) {
        CHECK(!(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[i].item,
                                     TVIS_EXPANDED) & TVIS_EXPANDED));
    }
    // Collapse does not throw away nodes; expanding again cannot duplicate them.
    expand_all();
}

static void check_theme(b32 light_mode) {
    CHECK(g_app.light_mode == light_mode);
    UINT menu_state = GetMenuState(GetMenu(g_app.window), CMD_DARK_MODE, MF_BYCOMMAND);
    CHECK(menu_state != (UINT)-1);
    CHECK((menu_state & MF_CHECKED) == (light_mode ? 0u : (UINT)MF_CHECKED));
    COLORREF background = TreeView_GetBkColor(g_app.treeview);
    COLORREF text = TreeView_GetTextColor(g_app.treeview);
    if (light_mode) {
        CHECK(background == GetSysColor(COLOR_WINDOW));
        CHECK(text == GetSysColor(COLOR_WINDOWTEXT));
    } else {
        CHECK(GetRValue(background) < 64 && GetGValue(background) < 64 && GetBValue(background) < 64);
        CHECK(GetRValue(text) > 192 && GetGValue(text) > 192 && GetBValue(text) > 192);
    }
    HWND panes[] = { g_app.header, g_app.details };
    for (u32 i = 0; i < ARRAY_COUNT(panes); ++i) {
        HDC dc = GetDC(panes[i]);
        require(dc != 0);
        HBRUSH brush = (HBRUSH)SendMessageW(g_app.window, WM_CTLCOLORSTATIC,
                                           (WPARAM)dc, (LPARAM)panes[i]);
        LOGBRUSH info;
        ZeroMemory(&info, sizeof(info));
        CHECK(GetObjectW(brush, (int)sizeof(info), &info) == (int)sizeof(info));
        CHECK(info.lbColor == GetBkColor(dc));
        CHECK(GetTextColor(dc) == text);
        if (panes[i] == g_app.details) CHECK(info.lbColor == background);
        else if (!light_mode) {
            CHECK(GetRValue(info.lbColor) < 64 && GetGValue(info.lbColor) < 64 && GetBValue(info.lbColor) < 64);
        }
        ReleaseDC(panes[i], dc);
    }
}

static void test_theme_switch(void) {
    check_theme(0);
    char path[PATH_CAPACITY];
    fixture_path(path, sizeof(path), "Sample.sln");
    load_solution(str_cstr(path));
    CHECK(g_app.loader != 0);
    SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
    check_theme(1);
    settle();
    check_sample();
    HTREEITEM selected = TreeView_GetSelection(g_app.treeview);
    UINT count = TreeView_GetCount(g_app.treeview);
    wchar_t before[4096];
    wchar_t after[4096];
    GetWindowTextW(g_app.details, before, (int)ARRAY_COUNT(before));
    require(before[0] != 0);
    wchar_t status_before[1024];
    wchar_t status_after[1024];
    require(LOWORD(SendMessageW(g_app.status, SB_GETTEXTLENGTHW, 0, 0)) < ARRAY_COUNT(status_before));
    SendMessageW(g_app.status, SB_GETTEXTW, 0, (LPARAM)status_before);
    for (u32 i = 0; i < 20; ++i) {
        SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
        check_theme((i & 1) != 0);
        CHECK(TreeView_GetCount(g_app.treeview) == count);
        CHECK(TreeView_GetSelection(g_app.treeview) == selected);
        GetWindowTextW(g_app.details, after, (int)ARRAY_COUNT(after));
        CHECK(lstrcmpW(before, after) == 0);
        SendMessageW(g_app.status, SB_GETTEXTW, 0, (LPARAM)status_after);
        CHECK(lstrcmpW(status_before, status_after) == 0);
        CHECK(g_app.loaded);
    }
    SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
    check_theme(0);
    SendMessageW(g_app.window, WM_THEMECHANGED, 0, 0);
    check_theme(0);
    clear_solution();
    check_theme(0);
}

static void check_text_preview(void) {
    u32 source = INVALID_INDEX;
    u32 image = INVALID_INDEX;
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        TreeNode* node = &g_app.tree.nodes[i];
        if (node->kind != NODE_FILE) continue;
        if (node->label == STR("Engine.cpp")) source = i;
        if (node->label == STR("a.png")) image = i;
    }
    require(source != INVALID_INDEX && image != INVALID_INDEX);

    wchar_t text[256];
    update_details(source);
    CHECK(GetWindowTextW(g_app.details, text, ARRAY_COUNT(text)) > 0);
    CHECK(text[0] == L'/' && text[1] == L'/');

    update_details(image);
    CHECK(GetWindowTextW(g_app.details, text, ARRAY_COUNT(text)) > 0);
    CHECK(text[0] == L'N' && text[1] == L'a' && text[2] == L'm' &&
          text[3] == L'e' && text[4] == L':');
    update_details(0);
}

static void test_background_open(void) {
    const char* names[] = { "Sample.sln", "Sample.slnx" };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        char path[PATH_CAPACITY];
        fixture_path(path, sizeof(path), names[i]);
        load_solution(str_cstr(path));
        CHECK(g_app.loader != 0);
        CHECK(!g_app.loaded);
        CHECK(TreeView_GetCount(g_app.treeview) == 0);
        u32 pings = g_pings;
        CHECK(PostMessageW(g_app.window, TEST_PING, 0, 0));
        pump_messages();
        CHECK(g_pings == pings + 1);
        settle();
        check_solution_path(path);
        CHECK(g_worker_shell_calls > 0);
        CHECK(g_ui_shell_calls == 0);
        check_sample();
        if (i == 0) check_text_preview();
        CHECK(g_ui_shell_calls == 0);
        clear_solution();
    }
}

static void test_latest_open_and_close(void) {
    char sln[PATH_CAPACITY];
    char slnx[PATH_CAPACITY];
    fixture_path(sln, sizeof(sln), "Sample.sln");
    fixture_path(slnx, sizeof(slnx), "Sample.slnx");
    load_solution(str_cstr(sln));
    HANDLE first = g_app.loader;
    require(first != 0);
    load_solution(str_cstr(slnx));
    load_solution(str_cstr(sln));
    CHECK(g_app.loader == first);
    CHECK(g_app.pending_load);
    CHECK(!g_app.loaded);
    CHECK(str_cstr(g_app.path_utf8) == str_cstr(sln));
    settle();
    check_solution_path(sln);
    check_sample();
    clear_solution();

    load_solution(str_cstr(sln));
    load_solution(str_cstr(slnx));
    require(g_app.loader != 0);
    close_solution();
    CHECK(!g_app.loaded);
    CHECK(!g_app.pending_load);
    CHECK(g_app.path_utf8[0] == 0);
    settle();
    for (u32 i = 0; i < 8; ++i) {
        pump_messages();
        work_slice();
        Sleep(1);
        CHECK(!g_app.loaded);
        CHECK(TreeView_GetRoot(g_app.treeview) == 0);
    }
    clear_solution();
    // Cancellation must also leave the application usable for the next open.
    load_solution(str_cstr(slnx));
    settle();
    check_solution_path(slnx);
    check_sample();
    clear_solution();
}

static void make_wide_tree(u32 files, b32 nested = 0) {
    require(!busy() && !g_app.loaded && !g_app.inserted_count);
    ZeroMemory(&g_app.sol, sizeof(g_app.sol));
    ZeroMemory(&g_app.tree, sizeof(g_app.tree));
    u32 count = files + 2 + (nested ? files : 0);
    g_app.tree.nodes = ARENA_PUSH_ARRAY(&g_app.memory.tree, TreeNode, count);
    g_app.view_nodes = ARENA_PUSH_ARRAY(&g_app.memory.scratch, ViewNode, count);
    g_app.inserted_nodes = ARENA_PUSH_ARRAY(&g_app.memory.scratch, u32, count);
    require(g_app.tree.nodes && g_app.view_nodes && g_app.inserted_nodes);
    require(arena_push(&g_app.memory.model, 64, 8) != 0);
    g_app.tree.count = g_app.tree.capacity = count;
    g_app.tree.file_count = files + (nested ? files - 1 : 0);
    for (u32 i = 0; i < count; ++i) {
        TreeNode* node = &g_app.tree.nodes[i];
        node->label = STR("file.cs");
        node->parent = i ? 1 : INVALID_INDEX;
        node->first_child = node->last_child = node->next_sibling = INVALID_INDEX;
        node->ref = INVALID_INDEX;
        node->kind = NODE_FILE;
        ViewNode* view = &g_app.view_nodes[i];
        view->previous_sibling = view->next_child = view->next_pending = INVALID_INDEX;
    }
    TreeNode* root = &g_app.tree.nodes[0];
    root->label = STR("Synthetic solution");
    root->kind = NODE_SOLUTION;
    root->first_child = root->last_child = 1;
    root->child_count = 1;
    TreeNode* folder = &g_app.tree.nodes[1];
    folder->label = STR("Wide folder");
    folder->kind = NODE_FOLDER;
    folder->parent = 0;
    folder->first_child = 2;
    folder->last_child = files + 1;
    folder->child_count = files;
    g_app.view_nodes[0].next_child = 1;
    g_app.view_nodes[1].next_child = folder->last_child;
    for (u32 i = 2; i <= folder->last_child; ++i) {
        g_app.tree.nodes[i].next_sibling = i < folder->last_child ? i + 1 : INVALID_INDEX;
        g_app.view_nodes[i].previous_sibling = i == 2 ? INVALID_INDEX : i - 1;
    }
    if (nested) {
        u32 index = folder->last_child;
        TreeNode* inner = &g_app.tree.nodes[index];
        inner->label = STR("Nested wide folder");
        inner->kind = NODE_FOLDER;
        inner->first_child = index + 1;
        inner->last_child = count - 1;
        inner->child_count = files;
        g_app.view_nodes[index].next_child = inner->last_child;
        for (u32 i = index + 1; i < count; ++i) {
            g_app.tree.nodes[i].parent = index;
            g_app.tree.nodes[i].next_sibling = i + 1 < count ? i + 1 : INVALID_INDEX;
            g_app.view_nodes[i].previous_sibling = i == index + 1 ? INVALID_INDEX : i - 1;
        }
    }
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.loaded = 1;
    show_tree();
    settle();
    require(g_app.view_nodes[1].item != 0);
    CHECK(g_app.inserted_count == 2);
}

static void test_collapse_interrupts_population(void) {
    make_wide_tree(3000, 1);
    u32 nested = g_app.tree.nodes[1].last_child;
    SendMessageW(g_app.window, WM_COMMAND, CMD_EXPAND_ALL, 0);
    work_slice();
    CHECK(g_app.expanding_all);
    CHECK(g_app.inserted_count < g_app.tree.count);
    CHECK(g_app.pending_head != INVALID_INDEX);
    require(g_app.view_nodes[nested].item != 0);
    CHECK(g_app.view_nodes[nested].queued);
    CHECK(g_app.view_nodes[nested].expand_requested);
    // Expand All requested this folder while its parent was being populated.
    // No children exist yet, so native Collapse sends no collapsing notification.
    CHECK(!(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[nested].item,
                                 TVIS_EXPANDED) & TVIS_EXPANDED));
    SendMessageW(g_app.window, WM_COMMAND, CMD_COLLAPSE_ALL, 0);
    settle();
    check_native_order();
    CHECK(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[0].item,
                               TVIS_EXPANDED) & TVIS_EXPANDED);
    for (u32 i = 1; i < g_app.tree.count; ++i) {
        CHECK(!g_app.view_nodes[i].expand_requested);
        CHECK(!(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[i].item,
                                     TVIS_EXPANDED) & TVIS_EXPANDED));
    }
    // Additional work must not revive an expansion after the queue drains.
    for (u32 i = 0; i < 8; ++i) {
        pump_messages();
        work_slice();
        Sleep(1);
        CHECK(!(TreeView_GetItemState(g_app.treeview, g_app.view_nodes[nested].item,
                                     TVIS_EXPANDED) & TVIS_EXPANDED));
    }
    expand_all();
    clear_solution();
}

static void test_queued_folders_make_progress(void) {
    make_wide_tree(3000, 1);
    u32 nested = g_app.tree.nodes[1].last_child;
    SendMessageW(g_app.window, WM_COMMAND, CMD_EXPAND_ALL, 0);
    work_slice();
    require(g_app.view_nodes[1].queued && g_app.view_nodes[nested].queued);
    u32 outer_child = g_app.view_nodes[1].next_child;
    u32 inner_child = g_app.view_nodes[nested].next_child;
    require(outer_child != INVALID_INDEX && inner_child != INVALID_INDEX);
    // Two bounded slices must advance both lists, not finish the first before
    // servicing the second. Two calls also cover a slice yielding after one item.
    populate_slice();
    populate_slice();
    CHECK(g_app.view_nodes[1].next_child != outer_child);
    CHECK(g_app.view_nodes[nested].next_child != inner_child);
    CHECK(g_app.view_nodes[1].next_child != INVALID_INDEX);
    CHECK(g_app.view_nodes[nested].next_child != INVALID_INDEX);
    u32 pings = g_pings;
    CHECK(PostMessageW(g_app.window, TEST_PING, 0, 0));
    pump_messages();
    CHECK(g_pings == pings + 1);
    CHECK(g_ping_inserted_count < g_app.tree.count);
    clear_solution();
}

static void test_wide_population_and_retirement(void) {
    make_wide_tree(10000);
    u32 count = g_app.tree.count;
    expand_item(g_app.view_nodes[1].item);
    CHECK(g_app.inserted_count > 2);
    CHECK(g_app.inserted_count < count);
    CHECK(g_app.pending_head != INVALID_INDEX);
    u32 pings = g_pings;
    CHECK(PostMessageW(g_app.window, TEST_PING, 0, 0));
    pump_messages();
    CHECK(g_pings == pings + 1);
    CHECK(g_ping_inserted_count < count);
    settle();
    check_native_order();
    expand_all();

    u64 scratch = g_app.memory.scratch.used;
    u64 model = g_app.memory.model.used;
    u64 tree = g_app.memory.tree.used;
    ViewNode* views = g_app.view_nodes;
    TreeNode* nodes = g_app.tree.nodes;
    close_solution();
    CHECK(!g_app.loaded);
    CHECK(g_app.retiring);
    CHECK(g_app.inserted_count == count);
    CHECK(g_app.view_nodes == views && g_app.tree.nodes == nodes);
    CHECK(g_app.memory.scratch.used == scratch);
    CHECK(g_app.memory.model.used == model);
    CHECK(g_app.memory.tree.used == tree);
    work_slice();
    CHECK(g_app.retiring);
    CHECK(g_app.inserted_count > 0 && g_app.inserted_count < count);
    CHECK(g_app.memory.scratch.used == scratch);
    CHECK(g_app.memory.model.used == model);
    CHECK(g_app.memory.tree.used == tree);
    pings = g_pings;
    CHECK(PostMessageW(g_app.window, TEST_PING, 0, 0));
    pump_messages();
    CHECK(g_pings == pings + 1);
    CHECK(g_ping_inserted_count > 0 && g_ping_inserted_count < count);
    settle();
    clear_solution();
    CHECK(g_ui_shell_calls == 0);
}

static void test_open_during_retirement(void) {
    make_wide_tree(10000);
    expand_all();
    char sln[PATH_CAPACITY];
    char slnx[PATH_CAPACITY];
    fixture_path(sln, sizeof(sln), "Sample.sln");
    fixture_path(slnx, sizeof(slnx), "Sample.slnx");
    u64 scratch = g_app.memory.scratch.used;
    u64 model = g_app.memory.model.used;
    load_solution(str_cstr(sln));
    load_solution(str_cstr(slnx));
    CHECK(g_app.retiring);
    CHECK(g_app.pending_load);
    CHECK(!g_app.loader);
    CHECK(!g_app.loaded);
    CHECK(g_app.memory.scratch.used == scratch);
    CHECK(g_app.memory.model.used == model);
    work_slice();
    CHECK(g_app.retiring);
    CHECK(!g_app.loader);
    CHECK(g_app.memory.scratch.used == scratch);
    CHECK(g_app.memory.model.used == model);
    settle();
    check_solution_path(slnx);
    check_sample();
    clear_solution();
}

int main(void) {
    g_ui_thread = GetCurrentThreadId();
    g_app.instance = GetModuleHandleW(0);
    require(memory_init(&g_app.memory, memory_default_budget()));
    // Exercise the threaded loader the app uses.
    jobs_init(&g_app.memory.permanent, 3);
    g_app.path_utf8 = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.worker_path = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.wide_buffer = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, PATH_CAPACITY);
    g_app.icon_cache = ARENA_PUSH_ARRAY(&g_app.memory.permanent, IconCacheEntry, ICON_CACHE_SIZE);
    require(g_app.path_utf8 && g_app.worker_path && g_app.wide_buffer && g_app.icon_cache);
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    require(SUCCEEDED(com));
    INITCOMMONCONTROLSEX controls;
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    require(InitCommonControlsEx(&controls));
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = test_window_proc;
    wc.hInstance = g_app.instance;
    wc.lpszClassName = L"JooballinUIRegressionTests";
    require(RegisterClassExW(&wc) != 0);
    g_app.splitter_x = 380;
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"UI tests", WS_OVERLAPPEDWINDOW,
                                  0, 0, 900, 600, 0, 0, g_app.instance, 0);
    require(window != 0 && g_app.treeview && g_app.details && g_app.status);
    CHECK(!IsWindowVisible(window));
    // Startup icon-list setup is allowed; subsequent model/display work is not.
    InterlockedExchange(&g_ui_shell_calls, 0);
    test_theme_switch();
    test_background_open();
    test_latest_open_and_close();
    test_wide_population_and_retirement();
    test_collapse_interrupts_population();
    test_queued_folders_make_progress();
    test_open_during_retirement();
    CHECK(g_ui_shell_calls == 0);
    CHECK(g_dialogs == 0);
    DestroyWindow(window);
    CHECK(g_app.background_brush == 0);
    CHECK(g_app.surface_brush == 0);
    if (g_app.font) DeleteObject(g_app.font);
    UnregisterClassW(wc.lpszClassName, g_app.instance);
    CoUninitialize();
    jobs_shutdown();
    memory_shutdown(&g_app.memory);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
