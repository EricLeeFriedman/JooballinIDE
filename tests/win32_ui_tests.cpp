// Exercise the real window procedure and native tree control without wWinMain.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static DWORD g_ui_thread;
static volatile LONG g_ui_shell_calls;
static volatile LONG g_worker_shell_calls;
static int g_dialogs;
static HANDLE g_shell_blocked;
static HANDLE g_shell_release;

static void record_shell_call(void) {
    if (GetCurrentThreadId() == g_ui_thread) InterlockedIncrement(&g_ui_shell_calls);
    else InterlockedIncrement(&g_worker_shell_calls);
}

static DWORD_PTR test_file_info(LPCWSTR path, DWORD attributes, SHFILEINFOW* info,
                               UINT size, UINT flags) {
    record_shell_call();
    if (g_shell_blocked && g_shell_release) {
        SetEvent(g_shell_blocked);
        WaitForSingleObject(g_shell_release, 15000);
    }
    return SHGetFileInfoW(path, attributes, info, size, flags);
}

static HRESULT test_stock_icon(SHSTOCKICONID id, UINT flags, SHSTOCKICONINFO* info) {
    record_shell_call();
    return SHGetStockIconInfo(id, flags, info);
}

// A test that expects a dialog sets g_dialog_answer; the dialog's text is
// kept in g_dialog_text and the answer returned. Any other dialog fails.
static int g_dialog_answer;
static wchar_t g_dialog_text[8192];

static int test_message_box(HWND, LPCWSTR text, LPCWSTR, UINT) {
    if (g_dialog_answer) {
        int answer = g_dialog_answer;
        g_dialog_answer = 0;
        wcsncpy(g_dialog_text, text, sizeof(g_dialog_text) / sizeof(g_dialog_text[0]) - 1);
        return answer;
    }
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
    CHECK(g_app.editor_tab_count == 0);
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

static void test_slow_icons_do_not_serialize_index_setup(void) {
    clear_solution();
    search_index_clear(&g_app.search);
    memset(g_app.icon_cache, 0, ICON_CACHE_SIZE * sizeof(IconCacheEntry));
    g_shell_blocked = CreateEventW(0, TRUE, FALSE, 0);
    g_shell_release = CreateEventW(0, TRUE, FALSE, 0);
    require(g_shell_blocked != 0 && g_shell_release != 0);
    char path[PATH_CAPACITY];
    fixture_path(path, sizeof(path), "Sample.sln");
    load_solution(str_cstr(path));
    ULONGLONG deadline = GetTickCount64() + 5000;
    while (WaitForSingleObject(g_shell_blocked, 0) != WAIT_OBJECT_0 && GetTickCount64() < deadline) {
        pump_messages();
        work_slice();
        Sleep(1);
    }
    CHECK(WaitForSingleObject(g_shell_blocked, 0) == WAIT_OBJECT_0);
    deadline = GetTickCount64() + 5000;
    while (atomic_load_u32(&g_app.search.state) == SEARCH_STATE_EMPTY && GetTickCount64() < deadline) {
        pump_messages();
        work_slice();
        Sleep(1);
    }
    CHECK(atomic_load_u32(&g_app.search.state) != SEARCH_STATE_EMPTY);
    CHECK(!g_app.loaded && g_app.loader != 0);
    CHECK(TreeView_GetCount(g_app.treeview) == 0);
    u32 pings = g_pings;
    CHECK(PostMessageW(g_app.window, TEST_PING, 0, 0));
    pump_messages();
    CHECK(g_pings == pings + 1);
    SetEvent(g_shell_release);
    settle();
    require(g_app.loaded);
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        TreeNode* node = &g_app.tree.nodes[i];
        if (node->kind != NODE_FILE && node->kind != NODE_SOLUTION_FILE) continue;
        IconCacheEntry* entry = file_icon_entry(node->label);
        CHECK(entry && entry->used);
        if (entry) CHECK(file_icon(node->label) == entry->image);
    }
    CloseHandle(g_shell_blocked);
    CloseHandle(g_shell_release);
    g_shell_blocked = g_shell_release = 0;
    LONG calls = g_worker_shell_calls;
    load_solution(str_cstr(path));
    settle();
    CHECK(g_worker_shell_calls == calls);
    clear_solution();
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

static void test_recent_solution_menu(void) {
    char path[PATH_CAPACITY];
    fixture_path(path, sizeof(path), "Sample.slnx");
    u64 permanent_used = g_app.memory.permanent.used;
    g_app.recent_count = 0;
    memset(g_app.recent_paths, 0, (u64)RECENT_CAPACITY * PATH_CAPACITY);
    update_recent_menu();
    char recent_path[32];
    for (u32 i = 1; i <= RECENT_CAPACITY + 1; ++i) {
        snprintf(recent_path, sizeof(recent_path), "solution-%u", i);
        recent_insert(str_cstr(recent_path));
    }
    CHECK(g_app.recent_count == RECENT_CAPACITY);
    CHECK(strcmp(g_app.recent_paths, "solution-9") == 0);
    CHECK(strcmp(g_app.recent_paths + (u64)(RECENT_CAPACITY - 1) * PATH_CAPACITY,
                 "solution-2") == 0);
    recent_insert(STR("solution-5"));
    CHECK(strcmp(g_app.recent_paths, "solution-5") == 0);
    CHECK(strcmp(g_app.recent_paths + PATH_CAPACITY, "solution-9") == 0);
    g_app.recent_count = 0;
    memset(g_app.recent_paths, 0, (u64)RECENT_CAPACITY * PATH_CAPACITY);
    update_recent_menu();
    UINT state = GetMenuState(g_app.recent_menu, CMD_RECENT_BASE + RECENT_CAPACITY, MF_BYCOMMAND);
    CHECK(state != (UINT)-1);
    CHECK(state & (MF_DISABLED | MF_GRAYED));
    CHECK(GetMenuState(g_app.recent_menu, CMD_RECENT_BASE, MF_BYCOMMAND) == (UINT)-1);

    recent_insert(str_cstr(path));
    CHECK(g_app.memory.permanent.used == permanent_used);
    CHECK(g_app.recent_count == 1);
    CHECK(strcmp(g_app.recent_paths, path) == 0);
    CHECK(GetMenuState(g_app.recent_menu, CMD_RECENT_BASE + RECENT_CAPACITY, MF_BYCOMMAND) == (UINT)-1);
    state = GetMenuState(g_app.recent_menu, CMD_RECENT_BASE, MF_BYCOMMAND);
    CHECK(state != (UINT)-1);
    CHECK((state & (MF_DISABLED | MF_GRAYED)) == 0);

    SendMessageW(g_app.window, WM_COMMAND, CMD_RECENT_BASE, 0);
    settle();
    CHECK(g_app.loaded);
    CHECK(strcmp(g_app.path_utf8, path) == 0);
    CHECK(g_app.memory.permanent.used == permanent_used);
    clear_solution();
}

static void test_recent_solution_save(void) {
    wchar_t temp[MAX_PATH];
    wchar_t file[MAX_PATH];
    require(GetTempPathW(ARRAY_COUNT(temp), temp) != 0);
    require(GetTempFileNameW(temp, L"jbr", 0, file) != 0);
    wchar_t* previous_file = g_app.recent_file_path;
    g_app.recent_file_path = file;
    g_app.recent_storage_ready = 1;
    g_app.recent_storage_error = 0;
    g_app.recent_count = 0;
    SetWindowTextW(g_app.status, L"Ready");

    recent_add(STR("first.sln"));
    CHECK(g_app.recent_storage_ready);
    CHECK(!g_app.recent_storage_error);
    wchar_t saved[64];
    CHECK(GetPrivateProfileStringW(L"Recent", L"Recent0", L"", saved,
                                  ARRAY_COUNT(saved), file) != 0);
    CHECK(wcscmp(saved, L"first.sln") == 0);
    GetWindowTextW(g_app.status, saved, ARRAY_COUNT(saved));
    CHECK(wcscmp(saved, L"Ready") == 0);

    recent_add(STR("second.slnx"));
    CHECK(g_app.recent_storage_ready);
    CHECK(!g_app.recent_storage_error);
    CHECK(GetPrivateProfileStringW(L"Recent", L"Recent0", L"", saved,
                                  ARRAY_COUNT(saved), file) != 0);
    CHECK(wcscmp(saved, L"second.slnx") == 0);
    CHECK(GetPrivateProfileStringW(L"Recent", L"Recent1", L"", saved,
                                  ARRAY_COUNT(saved), file) != 0);
    CHECK(wcscmp(saved, L"first.sln") == 0);

    g_app.recent_file_path = previous_file;
    g_app.recent_storage_ready = 0;
    CHECK(DeleteFileW(file));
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

// ---------------------------------------------------------------------------
// Open Any File (Alt+Shift+O) and Go To Symbol (Alt+Shift+S).

static b32 finder_status_has(const char* text) {
    return strstr(g_app.finder_status_text, text) != 0;
}

static void finder_type(const wchar_t* text) {
    SetWindowTextW(g_app.finder_edit, text); // EN_CHANGE posts the query
}

static void finder_key(WPARAM key) {
    SendMessageW(g_app.finder_edit, WM_KEYDOWN, key, 0);
}

static void finder_text(u32 row, u32 column, char* out, u32 capacity) {
    wchar_t wide[1024];
    finder_display_text(row, column, wide, ARRAY_COUNT(wide));
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)capacity, 0, 0);
}

static b32 finder_has_row(u32 column, const char* text) {
    for (u32 i = 0; i < g_app.finder_count; ++i) {
        char row[1024];
        finder_text(i, column, row, sizeof(row));
        if (strcmp(row, text) == 0) return 1;
    }
    return 0;
}

static s32 finder_selected(void) {
    return ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED);
}

// Waits (pumping the UI like the real message loop) until results satisfy
// `column == text` for the top row, or the deadline passes.
static b32 wait_for_top(u32 column, const char* text) {
    ULONGLONG deadline = GetTickCount64() + 15000;
    for (;;) {
        pump_messages();
        work_slice();
        char row[1024];
        row[0] = 0;
        if (g_app.finder_count) finder_text(0, column, row, sizeof(row));
        if (strcmp(row, text) == 0) return 1;
        if (GetTickCount64() > deadline) {
            printf("top result is '%s', wanted '%s' (%s)\n", row, text, g_app.finder_status_text);
            return 0;
        }
        Sleep(1);
    }
}

static void wait_for_index(void) {
    ULONGLONG deadline = GetTickCount64() + 15000;
    SearchProgress progress;
    do {
        pump_messages();
        work_slice();
        search_progress(&g_app.search, &progress);
        Sleep(1);
    } while (progress.state != SEARCH_STATE_READY && GetTickCount64() < deadline);
    CHECK(progress.state == SEARCH_STATE_READY);
    search_index_wait(&g_app.search); // also waits for the cache write
}

static void wait_for_reveal(void) {
    ULONGLONG deadline = GetTickCount64() + 15000;
    while ((g_app.reveal_node != INVALID_INDEX || busy()) && GetTickCount64() < deadline) {
        pump_messages();
        work_slice();
        Sleep(1);
    }
    CHECK(g_app.reveal_node == INVALID_INDEX);
}

static u32 selected_tree_node(void) {
    HTREEITEM item = TreeView_GetSelection(g_app.treeview);
    if (!item) return INVALID_INDEX;
    TVITEMW native;
    ZeroMemory(&native, sizeof(native));
    native.mask = TVIF_PARAM;
    native.hItem = item;
    if (!TreeView_GetItem(g_app.treeview, &native)) return INVALID_INDEX;
    return (u32)native.lParam;
}

static void test_explorer_header_layout(void) {
    LOGFONTW description;
    require(GetObjectW(g_app.font, sizeof(description), &description) != 0);
    description.lfHeight *= 2;
    HFONT large_font = CreateFontIndirectW(&description);
    require(large_font != 0);
    HFONT fonts[] = { g_app.font, large_font };
    for (u32 i = 0; i < ARRAY_COUNT(fonts); ++i) {
        SendMessageW(g_app.header, WM_SETFONT, (WPARAM)fonts[i], TRUE);
        layout();
        HDC dc = GetDC(g_app.header);
        HGDIOBJ old_font = SelectObject(dc, fonts[i]);
        TEXTMETRICW metrics;
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, old_font);
        ReleaseDC(g_app.header, dc);
        RECT header, tree;
        GetClientRect(g_app.header, &header);
        CHECK(header.bottom >= metrics.tmHeight + 8);
        GetWindowRect(g_app.header, &header);
        GetWindowRect(g_app.treeview, &tree);
        CHECK(tree.top == header.bottom);
    }
    set_font(g_app.header);
    layout();
    DeleteObject(large_font);
}

static void test_finder_shortcuts(void) {
    // Both shortcuts are on the accelerator table the message loop uses.
    HACCEL table = create_accelerators();
    require(table != 0);
    ACCEL accels[16];
    int count = CopyAcceleratorTableW(table, accels, ARRAY_COUNT(accels));
    b32 files = 0, symbols = 0, find_current = 0, find_all = 0, references = 0;
    for (int i = 0; i < count; ++i) {
        b32 alt_shift = (accels[i].fVirt & (FVIRTKEY | FALT | FSHIFT | FCONTROL)) == (FVIRTKEY | FALT | FSHIFT);
        b32 control = (accels[i].fVirt & (FVIRTKEY | FCONTROL | FSHIFT)) == (FVIRTKEY | FCONTROL);
        b32 control_shift = (accels[i].fVirt & (FVIRTKEY | FCONTROL | FSHIFT)) ==
                            (FVIRTKEY | FCONTROL | FSHIFT);
        if (alt_shift && accels[i].key == 'O' && accels[i].cmd == CMD_GOTO_FILE) files = 1;
        if (alt_shift && accels[i].key == 'S' && accels[i].cmd == CMD_GOTO_SYMBOL) symbols = 1;
        if (control && accels[i].key == 'F' && accels[i].cmd == CMD_FIND_CURRENT) find_current = 1;
        if (control_shift && accels[i].key == 'F' && accels[i].cmd == CMD_FIND_ALL) find_all = 1;
        if (alt_shift && accels[i].key == 'F' && accels[i].cmd == CMD_FIND_REFERENCES) references = 1;
    }
    CHECK(references);
    // The editor's context menu offers it too.
    require(g_app.editor_menu != 0);
    CHECK(GetMenuState(g_app.editor_menu, CMD_FIND_REFERENCES, MF_BYCOMMAND) != (UINT)-1);
    CHECK(files);
    CHECK(symbols);
    CHECK(find_current);
    CHECK(find_all);
    DestroyAcceleratorTable(table);
}

static void check_finder_readability(void) {
    RECT client, edit, status, list;
    GetClientRect(g_app.finder, &client);
    GetClientRect(g_app.finder_edit, &edit);
    GetClientRect(g_app.finder_status, &status);
    GetClientRect(g_app.finder_list, &list);
    HDC dc = GetDC(g_app.finder_edit);
    HGDIOBJ old_font = SelectObject(dc, g_app.font);
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);
    CHECK(edit.bottom >= metrics.tmHeight + 4);
    wchar_t cue[256];
    SendMessageW(g_app.finder_edit, EM_GETCUEBANNER, (WPARAM)cue, ARRAY_COUNT(cue));
    SIZE cue_size;
    GetTextExtentPoint32W(dc, cue, lstrlenW(cue), &cue_size);
    CHECK(edit.right >= cue_size.cx + 8);
    wchar_t text[256];
    GetWindowTextW(g_app.finder_status, text, ARRAY_COUNT(text));
    RECT required = { 0, 0, status.right, 0 };
    DrawTextW(dc, text, -1, &required, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    CHECK(status.bottom >= required.bottom);
    SelectObject(dc, old_font);
    ReleaseDC(g_app.finder_edit, dc);
    CHECK(ListView_GetCountPerPage(g_app.finder_list) >= 10);
    CHECK(IsWindowVisible(ListView_GetHeader(g_app.finder_list)));
    s32 columns = 0;
    for (s32 i = 0; i < 3; ++i) {
        columns += ListView_GetColumnWidth(g_app.finder_list, i);
        wchar_t label[64] = {};
        HDITEMW item;
        ZeroMemory(&item, sizeof(item));
        item.mask = HDI_TEXT;
        item.pszText = label;
        item.cchTextMax = ARRAY_COUNT(label);
        CHECK(Header_GetItem(ListView_GetHeader(g_app.finder_list), i, &item));
        CHECK(label[0] != 0);
    }
    CHECK(columns == list.right);
    RECT frame;
    GetWindowRect(g_app.finder, &frame);
    RECT work = finder_work_area(g_app.window);
    CHECK(frame.left >= work.left && frame.top >= work.top);
    CHECK(frame.right <= work.right && frame.bottom <= work.bottom);
    CHECK(client.right > 0);
}

static void test_finder_layout(void) {
    show_finder(SEARCH_FILES);
    check_finder_readability();
    RECT original;
    GetWindowRect(g_app.finder, &original);
    // A narrow owner must not force the search window to become unreadable.
    RECT owner;
    GetWindowRect(g_app.window, &owner);
    SetWindowPos(g_app.window, 0, 0, 0, 450, 350, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    finder_hide();
    show_finder(SEARCH_SYMBOLS);
    check_finder_readability();
    RECT reopened;
    GetWindowRect(g_app.finder, &reopened);
    CHECK(EqualRect(&original, &reopened));

    MINMAXINFO limits;
    ZeroMemory(&limits, sizeof(limits));
    SendMessageW(g_app.finder, WM_GETMINMAXINFO, 0, (LPARAM)&limits);
    SetWindowPos(g_app.finder, 0, 0, 0, limits.ptMinTrackSize.x, limits.ptMinTrackSize.y,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    finder_set_status("best 256 matches so far | indexing 123456 of 999999 source files | "
                      "999999 files, 9999999 symbols | TRUNCATED: index capacity exhausted");
    check_finder_readability();
    GetWindowRect(g_app.finder, &reopened);
    finder_hide();
    show_finder(SEARCH_FILES);
    RECT retained;
    GetWindowRect(g_app.finder, &retained);
    CHECK(EqualRect(&reopened, &retained));
    SetWindowPos(g_app.finder, 0, original.left, original.top,
                 original.right - original.left, original.bottom - original.top, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_app.window, 0, owner.left, owner.top,
                 owner.right - owner.left, owner.bottom - owner.top, SWP_NOZORDER | SWP_NOACTIVATE);
    finder_hide();
}

static void test_finder_opens_instantly(void) {
    CHECK(!g_app.loaded);
    CHECK(!finder_visible());
    // No solution at all: the finder still opens immediately and says why it
    // is empty.
    u64 start = platform_ticks();
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_FILE, 0);
    double elapsed = platform_ticks_to_ms(platform_ticks() - start);
    CHECK(finder_visible());
    CHECK(elapsed < 250.0);
    CHECK(g_app.finder_mode == SEARCH_FILES);
    CHECK(g_app.finder_count == 0);
    CHECK(finder_status_has("No solution"));
    finder_type(L"engine");
    work_slice();
    CHECK(g_app.finder_count == 0);
    // Escape closes it.
    finder_key(VK_ESCAPE);
    CHECK(!finder_visible());

    // While the solution is still loading the finder opens immediately too,
    // and results appear by themselves once the index has data.
    char path[PATH_CAPACITY];
    fixture_path(path, sizeof(path), "Sample.slnx");
    load_solution(str_cstr(path));
    CHECK(g_app.loader != 0);
    start = platform_ticks();
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_FILE, 0);
    elapsed = platform_ticks_to_ms(platform_ticks() - start);
    CHECK(finder_visible());
    CHECK(elapsed < 250.0);
    if (g_app.loader) CHECK(finder_status_has("Loading"));
    finder_type(L"engine.cpp");
    CHECK(wait_for_top(0, "Engine.cpp"));
    CHECK(wait_for_top(1, "Engine"));
    CHECK(finder_selected() == 0);
    settle();

    // Typing narrows results; the file name ranks above partial matches.
    finder_type(L"vector");
    CHECK(wait_for_top(0, "Vector.h") || wait_for_top(0, "Vector.cpp"));
    wait_for_index();
    work_slice();
    CHECK(finder_has_row(0, "Vector.h"));
    CHECK(finder_has_row(0, "Vector.cpp"));
    CHECK(!finder_has_row(0, "Engine.cpp"));
    CHECK(finder_status_has("2 matches"));
    // A query with a separator matches against the path.
    finder_type(L"math/vector.cpp");
    CHECK(wait_for_top(0, "Vector.cpp"));
    // Projects and the solution itself are files that can be opened too.
    finder_type(L"sample.slnx");
    CHECK(wait_for_top(0, "Sample.slnx"));

    // Enter reveals the selected file in the tree, expanding folders as
    // needed, and closes the finder.
    SendMessageW(g_app.window, WM_COMMAND, CMD_COLLAPSE_ALL, 0);
    settle();
    finder_type(L"vector.cpp");
    CHECK(wait_for_top(0, "Vector.cpp"));
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_FILE, 0); // reopen keeps the query
    CHECK(GetWindowTextLengthW(g_app.finder_edit) == 10);
    CHECK(wait_for_top(0, "Vector.cpp"));
    u32 file = g_app.finder_results[0].item;
    finder_key(VK_RETURN);
    CHECK(!finder_visible());
    wait_for_reveal();
    u32 node = selected_tree_node();
    require(node < g_app.tree.count);
    CHECK(node == g_app.search.file_node[file]);
    CHECK(g_app.tree.nodes[node].label == STR("Vector.cpp"));

    // Closing the solution clears the results immediately.
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_FILE, 0);
    close_solution();
    work_slice();
    CHECK(g_app.finder_count == 0);
    CHECK(ListView_GetItemCount(g_app.finder_list) == 0);
    CHECK(finder_status_has("No solution"));
    finder_hide();
    clear_solution();
    CHECK(!finder_visible());
}

struct UiFixture {
    char dir[MAX_PATH];
    char sln[MAX_PATH + 32];
};

static b32 ui_write(const UiFixture* fx, const char* rel, const char* text) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s\\%s", fx->dir, rel);
    FILE* file = fopen(path, "wb");
    if (!file) return 0;
    fputs(text, file);
    return fclose(file) == 0;
}

static void ui_fixture_destroy(UiFixture* fx) {
    const char* files[] = { "Game.slnx", "Game.vcxproj", "src\\deep\\Widget.h", "src\\deep\\Widget.cpp",
                            "src\\Tools.cs", ".jooballin\\Game.slnx.index" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        char path[MAX_PATH + 64];
        snprintf(path, sizeof(path), "%s\\%s", fx->dir, files[i]);
        DeleteFileA(path);
    }
    const char* dirs[] = { "src\\deep", "src", ".jooballin", "" };
    for (u32 i = 0; i < ARRAY_COUNT(dirs); ++i) {
        char path[MAX_PATH + 64];
        snprintf(path, sizeof(path), "%s\\%s", fx->dir, dirs[i]);
        RemoveDirectoryA(path);
    }
}

static b32 ui_fixture_create(UiFixture* fx) {
    char temp[MAX_PATH];
    if (!GetTempPathA(sizeof(temp), temp)) return 0;
    snprintf(fx->dir, sizeof(fx->dir), "%sjooballin_ui_search_%lu_%llu", temp, GetCurrentProcessId(),
             (unsigned long long)GetTickCount64());
    snprintf(fx->sln, sizeof(fx->sln), "%s\\Game.slnx", fx->dir);
    char path[MAX_PATH + 64];
    if (!CreateDirectoryA(fx->dir, 0)) return 0;
    snprintf(path, sizeof(path), "%s\\src", fx->dir);
    CreateDirectoryA(path, 0);
    snprintf(path, sizeof(path), "%s\\src\\deep", fx->dir);
    CreateDirectoryA(path, 0);
    b32 ok = ui_write(fx, "Game.slnx", "<Solution><Project Path=\"Game.vcxproj\" /></Solution>");
    ok &= ui_write(fx, "Game.vcxproj",
                   "<Project><ItemGroup>"
                   "<ClInclude Include=\"src\\deep\\Widget.h\" /><ClCompile Include=\"src\\deep\\Widget.cpp\" />"
                   "<None Include=\"src\\Tools.cs\" />"
                   "</ItemGroup></Project>");
    ok &= ui_write(fx, "src\\deep\\Widget.h",
                   "#pragma once\n"         // 1
                   "\n"                     // 2
                   "namespace ui {\n"       // 3
                   "\n"                     // 4
                   "struct Widget {\n"      // 5
                   "    int width;\n"       // 6
                   "    int height;\n"      // 7
                   "    void update(float dt);\n" // 8
                   "};\n"                   // 9
                   "\n"                     // 10
                   "extern int g_widget_count;\n" // 11
                   "enum WidgetFlags { WIDGET_VISIBLE = 1 };\n" // 12
                   "}\n");
    ok &= ui_write(fx, "src\\deep\\Widget.cpp",
                   "#include \"Widget.h\"\n"
                   "int ui::g_widget_count = 0;\n"
                   "void ui::Widget::update(float dt) { int ignored_local = 0; (void)ignored_local; }\n"
                   "static void refresh_widgets(void) {}\n");
    ok &= ui_write(fx, "src\\Tools.cs",
                   "namespace Tools {\n"
                   "    public class ToolRunner {\n"
                   "        public int Speed { get; set; }\n"
                   "        public void Run() {}\n"
                   "    }\n"
                   "}\n");
    return ok;
}

static void check_symbol_row(u32 row, const char* name, const char* kind) {
    char text[1024];
    finder_text(row, 0, text, sizeof(text));
    CHECK(strcmp(text, name) == 0);
    finder_text(row, 1, text, sizeof(text));
    CHECK(strcmp(text, kind) == 0);
}

static void test_preview_line_endings(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    const char* contents[] = {
        "\xEF\xBB\xBF// caf\xC3\xA9\n\nint value;\n",
        "// caf\xC3\xA9\r\n\r\nint value;\r\n",
        "// caf\xC3\xA9\r\n\nint value;\r\n",
    };
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s\\src\\deep\\Widget.h", fx.dir);
    for (u32 i = 0; i < ARRAY_COUNT(contents); ++i) {
        require(ui_write(&fx, "src\\deep\\Widget.h", contents[i]));
        ArenaMark mark = arena_mark(&g_app.memory.ui);
        b32 editable = 0;
        String preview = read_text_preview(&g_app.memory.ui, str_cstr(path), &editable);
        CHECK(editable);
        set_window_text_utf8(g_app.details, preview);
        arena_restore(mark);
        wchar_t text[128];
        GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
        CHECK(lstrcmpW(text, L"// caf\u00E9\r\n\r\nint value;\r\n") == 0);
        CHECK(SendMessageW(g_app.details, EM_GETLINECOUNT, 0, 0) == 4);
        s32 begin = (s32)SendMessageW(g_app.details, EM_LINEINDEX, 2, 0);
        CHECK(begin >= 0);
        CHECK(SendMessageW(g_app.details, EM_LINELENGTH, (WPARAM)begin, 0) == 10);
        CHECK(SendMessageW(g_app.details, EM_LINEFROMCHAR, (WPARAM)begin, 0) == 2);
    }
    ui_fixture_destroy(&fx);
}

static void test_text_editor_save(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    load_solution(str_cstr(fx.sln));
    settle();

    u32 source = INVALID_INDEX;
    u32 second = INVALID_INDEX;
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        if (g_app.tree.nodes[i].label == STR("Widget.h")) source = i;
        if (g_app.tree.nodes[i].label == STR("Widget.cpp")) second = i;
    }
    require(source != INVALID_INDEX && second != INVALID_INDEX);
    update_details(source);
    CHECK(g_app.editor_tab_count == 1);
    u64 editor_memory_used = g_app.memory.ui.used;
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"// editable\r\n");
    wchar_t text[64];
    GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
    CHECK(lstrcmpW(text, L"// editable\r\n") == 0);
    SetWindowTextW(g_app.details, L"// saved caf\u00E9\r\n");
    CHECK(g_app.editor_dirty);
    update_details(second);
    CHECK(g_app.memory.ui.used == editor_memory_used);
    CHECK(g_app.editor_tab_count == 2);
    CHECK(TabCtrl_GetItemCount(g_app.editor_tabs) == 2);
    CHECK(g_app.editor_node == second);
    CHECK(!g_app.updating_details);
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"// second file\r\n");
    CHECK(g_app.editor_dirty);
    update_details(source);
    CHECK(g_app.memory.ui.used == editor_memory_used);
    CHECK(g_app.editor_tab_list[1].dirty);
    CHECK(g_app.editor_tab_list[1].snapshot != 0);
    CHECK(lstrcmpW(g_app.editor_tab_list[1].snapshot, L"// second file\r\n") == 0);
    GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
    CHECK(lstrcmpW(text, L"// saved caf\u00E9\r\n") == 0);
    update_details(second);
    GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
    CHECK(lstrcmpW(text, L"// second file\r\n") == 0);
    SendMessageW(g_app.window, WM_COMMAND, CMD_SAVE, 0);
    CHECK(!g_app.editor_dirty);
    update_details(source);
    SendMessageW(g_app.window, WM_COMMAND, CMD_SAVE, 0);
    CHECK(!g_app.editor_dirty);

    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s\\src\\deep\\Widget.h", fx.dir);
    FILE* file = fopen(path, "rb");
    require(file != 0);
    char saved[64];
    size_t length = fread(saved, 1, sizeof(saved) - 1, file);
    CHECK(fclose(file) == 0);
    saved[length] = 0;
    CHECK(strcmp(saved, "// saved caf\xC3\xA9\r\n") == 0);
    snprintf(path, sizeof(path), "%s\\src\\deep\\Widget.cpp", fx.dir);
    file = fopen(path, "rb");
    require(file != 0);
    length = fread(saved, 1, sizeof(saved) - 1, file);
    CHECK(fclose(file) == 0);
    saved[length] = 0;
    CHECK(strcmp(saved, "// second file\r\n") == 0);

    update_details(source);
    GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
    CHECK(lstrcmpW(text, L"// saved caf\u00E9\r\n") == 0);
    update_details(0);
    GetWindowTextW(g_app.details, text, ARRAY_COUNT(text));
    SendMessageW(g_app.details, EM_SETSEL, 0, 0);
    SendMessageW(g_app.details, WM_CHAR, 'x', 0);
    wchar_t after[64];
    GetWindowTextW(g_app.details, after, ARRAY_COUNT(after));
    CHECK(lstrcmpW(text, after) == 0);
    clear_solution();
    ui_fixture_destroy(&fx);
}

static u32 check_editor_kind(const wchar_t* token, u8 kind, u32 length = 0) {
    editor_classify();
    const wchar_t* found = wcsstr(g_app.syntax_text, token);
    require(found != 0);
    u32 at = (u32)(found - g_app.syntax_text);
    if (!length) length = (u32)lstrlenW(token);
    require(at + length <= g_app.syntax_length);
    for (u32 i = 0; i < length; ++i) CHECK(g_app.syntax_kinds[at + i] == kind);
    return at;
}

static void check_editor_arenas(const Memory* before) {
    const Arena* old_arenas[] = {
        &before->permanent, &before->files, &before->strings, &before->model,
        &before->tree, &before->scratch, &before->ui, &before->search,
    };
    const Arena* arenas[] = {
        &g_app.memory.permanent, &g_app.memory.files, &g_app.memory.strings, &g_app.memory.model,
        &g_app.memory.tree, &g_app.memory.scratch, &g_app.memory.ui, &g_app.memory.search,
    };
    for (u32 i = 0; i < ARRAY_COUNT(arenas); ++i) CHECK(arenas[i]->used == old_arenas[i]->used);
}

static void check_editor_pixels(const wchar_t* token, u8 kind, u32 length = 0) {
    u32 at = check_editor_kind(token, kind, length);
    if (!length) length = (u32)lstrlenW(token);
    CHECK(RedrawWindow(g_app.details, 0, 0, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE));
    LRESULT position = SendMessageW(g_app.details, EM_POSFROMCHAR, at, 0);
    require(position != -1);
    int x = (s16)LOWORD((DWORD)position);
    int y = (s16)HIWORD((DWORD)position);
    HDC dc = GetDC(g_app.details);
    require(dc != 0);
    HFONT font = (HFONT)SendMessageW(g_app.details, WM_GETFONT, 0, 0);
    HGDIOBJ previous = SelectObject(dc, font);
    TEXTMETRICW metrics;
    SIZE extent;
    require(GetTextMetricsW(dc, &metrics));
    require(GetTextExtentPoint32W(dc, token, (int)length, &extent));
    RECT format;
    SendMessageW(g_app.details, EM_GETRECT, 0, (LPARAM)&format);
    b32 colored = 0;
    COLORREF expected = editor_syntax_color(kind);
    CHECK(expected != g_app.text_color && expected != g_app.background_color);
    for (int row = y; !colored && row < y + metrics.tmHeight && row < format.bottom; ++row) {
        for (int column = x; column < x + extent.cx && column < format.right; ++column) {
            if (column >= format.left && row >= format.top && GetPixel(dc, column, row) == expected) {
                colored = 1;
                break;
            }
        }
    }
    if (!colored) {
        printf("No syntax pixels for '%ls' at character %lu (%d,%d), color %06lX\n",
               token, (unsigned long)at, x, y, (unsigned long)expected);
        LRESULT line = SendMessageW(g_app.details, EM_LINEFROMCHAR, at, 0);
        LRESULT first = SendMessageW(g_app.details, EM_LINEINDEX, (WPARAM)line, 0);
        if (first >= 0 && (u32)first <= at) {
            DWORD origin = (DWORD)SendMessageW(g_app.details, EM_POSFROMCHAR, (WPARAM)first, 0);
            SIZE prefix = {};
            GetTextExtentPoint32W(dc, g_app.syntax_text + first, (int)(at - (u32)first), &prefix);
            printf("Line %ld starts at %ld: packed origin=(%d,%d), measured origin x=%ld, "
                   "prefix width=%ld, horizontal scroll=%d\n",
                   (long)line, (long)first, (int)(s16)LOWORD(origin), (int)(s16)HIWORD(origin),
                   (long)x - prefix.cx, prefix.cx, GetScrollPos(g_app.details, SB_HORZ));
            SCROLLINFO scroll = {};
            scroll.cbSize = sizeof(scroll);
            scroll.fMask = SIF_ALL;
            if (GetScrollInfo(g_app.details, SB_HORZ, &scroll)) {
                printf("Horizontal scroll info: position=%d, track=%d, maximum=%d, page=%u\n",
                       scroll.nPos, scroll.nTrackPos, scroll.nMax, scroll.nPage);
            }
        }
    }
    CHECK(colored);
    SelectObject(dc, previous);
    ReleaseDC(g_app.details, dc);
}

static void test_editor_highlighting(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    load_solution(str_cstr(fx.sln));
    settle();
    search_index_wait(&g_app.search);
    u32 published = atomic_load_u32(&g_app.search.symbol_count);
    require(published != 0);
    do {
        u32 previous = g_app.syntax_symbol_cursor;
        editor_index_slice();
        require(g_app.syntax_symbol_cursor == published || g_app.syntax_symbol_cursor > previous);
    } while (g_app.syntax_symbol_cursor != published);

    u32 source = INVALID_INDEX, second = INVALID_INDEX;
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        if (g_app.tree.nodes[i].label == STR("Widget.h")) source = i;
        if (g_app.tree.nodes[i].label == STR("Widget.cpp")) second = i;
    }
    require(source != INVALID_INDEX && second != INVALID_INDEX);
    update_details(source);
    require(g_app.editor_node == source);

    // A real, visible WM_PAINT must use the syntax colors, not just cache them.
    // Disable font smoothing only for this test so pixel colors are deterministic.
    HFONT original_font = (HFONT)SendMessageW(g_app.details, WM_GETFONT, 0, 0);
    LOGFONTW font_info;
    require(GetObjectW(original_font, (int)sizeof(font_info), &font_info) == (int)sizeof(font_info));
    font_info.lfHeight = -20;
    font_info.lfQuality = NONANTIALIASED_QUALITY;
    HFONT test_font = CreateFontIndirectW(&font_info);
    require(test_font != 0);
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)test_font, TRUE);
    ShowWindow(g_app.window, SW_SHOWNORMAL);
    SetForegroundWindow(g_app.window);
    UpdateWindow(g_app.window);
    SetFocus(g_app.details);
    Memory before = g_app.memory;

    const wchar_t* text =
        L"int value = 7;\r\n"
        L"const char* message = \"int Widget\";\r\n"
        L"// int Widget\r\n"
        L"/* first\r\nWidget int\r\nlast */\r\n"
        L"Widget item;\r\n"
        L"auto callback = refresh_widgets;\r\n";
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)text);
    CHECK(g_app.editor_dirty);
    check_editor_kind(L"int value", SYNTAX_TYPE, 3);
    check_editor_kind(L"const char", SYNTAX_KEYWORD, 5);
    check_editor_kind(L"7", SYNTAX_NUMBER);
    check_editor_kind(L"\"int Widget\"", SYNTAX_STRING);
    check_editor_kind(L"// int Widget", SYNTAX_COMMENT);
    u32 block = check_editor_kind(L"/* first\r\nWidget int\r\nlast */", SYNTAX_COMMENT);
    check_editor_kind(L"Widget item", SYNTAX_TYPE, 6);
    check_editor_kind(L"refresh_widgets", SYNTAX_FUNCTION);
    CHECK(g_app.syntax_length == (u32)lstrlenW(text));

    // Removing a block opener must recolor subsequent lines; native undo must
    // restore both their text and their comment classification.
    SendMessageW(g_app.details, EM_EMPTYUNDOBUFFER, 0, 0);
    SendMessageW(g_app.details, EM_SETSEL, block, block + 2);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"  ");
    check_editor_kind(L"Widget int", SYNTAX_TYPE, 6);
    CHECK(SendMessageW(g_app.details, EM_CANUNDO, 0, 0));
    CHECK(SendMessageW(g_app.details, EM_UNDO, 0, 0));
    check_editor_kind(L"Widget int", SYNTAX_COMMENT);
    CHECK(lstrcmpW(g_app.syntax_text, text) == 0);

    SendMessageW(g_app.details, EM_SETSEL, 4, 9);
    POINT caret = {};
    CHECK(GetCaretPos(&caret));
    LRESULT can_undo = SendMessageW(g_app.details, EM_CANUNDO, 0, 0);
    COLORREF dark_keyword = editor_syntax_color(SYNTAX_KEYWORD);
    COLORREF dark_string = editor_syntax_color(SYNTAX_STRING);
    COLORREF dark_comment = editor_syntax_color(SYNTAX_COMMENT);
    b32 original_light = g_app.light_mode;
    for (u32 i = 0; i < 4; ++i) {
        if (i) SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
        // Force cache rebuilding too: repeated classification/painting must not
        // consume any application arena or disturb native selection/undo.
        g_app.syntax_dirty = 1;
        check_editor_pixels(L"const char", SYNTAX_KEYWORD, 5);
        check_editor_pixels(L"int value", SYNTAX_TYPE, 3);
        check_editor_pixels(L"\"int Widget\"", SYNTAX_STRING);
        check_editor_pixels(L"// int Widget", SYNTAX_COMMENT);
        check_editor_pixels(L"Widget item", SYNTAX_TYPE, 6);
        check_editor_pixels(L"refresh_widgets", SYNTAX_FUNCTION);
        DWORD start = 0, end = 0;
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
        CHECK(start == 4 && end == 9);
        POINT painted_caret = {};
        CHECK(GetCaretPos(&painted_caret));
        CHECK(painted_caret.x == caret.x && painted_caret.y == caret.y);
        CHECK(SendMessageW(g_app.details, EM_CANUNDO, 0, 0) == can_undo);
        CHECK(lstrcmpW(g_app.syntax_text, text) == 0);
        CHECK(g_app.editor_dirty);
        check_editor_arenas(&before);
        if (i == 1) {
            CHECK(editor_syntax_color(SYNTAX_KEYWORD) != dark_keyword);
            CHECK(editor_syntax_color(SYNTAX_STRING) != dark_string);
            CHECK(editor_syntax_color(SYNTAX_COMMENT) != dark_comment);
        }
    }
    if (g_app.light_mode != original_light) SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);

    // Dragging a selection across one line, including back past the anchor,
    // must select like the native EDIT, keep the caret on the moving end and
    // leave the rest of the line syntax colored.
    SetFocus(g_app.details);
    CHECK(GetFocus() == g_app.details);
    {
        u32 anchor = (u32)(wcsstr(text, L"\"int Widget\"") - text);
        u32 line_start = (u32)(wcsstr(text, L"const char") - text);
        u32 targets[] = { anchor + 12, line_start + 6, anchor + 4 };
        u32 expected_start[] = { anchor, line_start + 6, anchor };
        u32 expected_end[] = { anchor + 12, anchor, anchor + 4 };
        DWORD packed = (DWORD)SendMessageW(g_app.details, EM_POSFROMCHAR, anchor, 0);
        SendMessageW(g_app.details, WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM((s16)LOWORD(packed) + 1, (s16)HIWORD(packed) + 2));
        for (u32 i = 0; i < ARRAY_COUNT(targets); ++i) {
            packed = (DWORD)SendMessageW(g_app.details, EM_POSFROMCHAR, targets[i], 0);
            LPARAM point = MAKELPARAM((s16)LOWORD(packed) + 1, (s16)HIWORD(packed) + 2);
            SendMessageW(g_app.details, WM_MOUSEMOVE, MK_LBUTTON, point);
            if (i + 1 == ARRAY_COUNT(targets)) SendMessageW(g_app.details, WM_LBUTTONUP, 0, point);
            CHECK(GetWindowLongPtrW(g_app.details, GWL_STYLE) & WS_VISIBLE);
            DWORD start = 0, end = 0;
            SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
            CHECK(start == expected_start[i] && end == expected_end[i]);
            POINT dragged = {}, reference = {};
            CHECK(GetCaretPos(&dragged));
            DWORD active = targets[i];
            SendMessageW(g_app.details, EM_SETSEL, anchor, active);
            CHECK(GetCaretPos(&reference));
            if (dragged.x != reference.x || dragged.y != reference.y) {
                printf("Drag step %lu caret (%ld,%ld), expected (%ld,%ld)\n", (unsigned long)i,
                       (long)dragged.x, (long)dragged.y, (long)reference.x, (long)reference.y);
            }
            CHECK(dragged.x == reference.x && dragged.y == reference.y);
            check_editor_pixels(L"const char", SYNTAX_KEYWORD, 5);
        }
        CHECK(GetCapture() != g_app.details);
        CHECK(lstrcmpW(g_app.syntax_text, text) == 0);
        check_editor_arenas(&before);
    }

    update_details(second);
    require(g_app.editor_node == second);
    check_editor_kind(L"#include", SYNTAX_PREPROCESSOR);
    check_editor_kind(L"\"Widget.h\"", SYNTAX_STRING);
    CHECK(g_app.editor_tab_count == 2);
    TabCtrl_SetCurSel(g_app.editor_tabs, 0);
    NMHDR notification = {};
    notification.hwndFrom = g_app.editor_tabs;
    notification.idFrom = ID_EDITOR_TABS;
    notification.code = TCN_SELCHANGE;
    SendMessageW(g_app.window, WM_NOTIFY, ID_EDITOR_TABS, (LPARAM)&notification);
    CHECK(g_app.editor_node == source);
    check_editor_kind(L"Widget int", SYNTAX_COMMENT);
    CHECK(lstrcmpW(g_app.syntax_text, text) == 0);
    CHECK(g_app.editor_dirty);
    check_editor_arenas(&before);

    // Non-file details use the native read-only path, not stale source colors.
    update_details(0);
    CHECK(g_app.editor_node == INVALID_INDEX);
    CHECK(GetWindowLongPtrW(g_app.details, GWL_STYLE) & ES_READONLY);
    wchar_t details[2048], after[2048];
    GetWindowTextW(g_app.details, details, ARRAY_COUNT(details));
    CHECK(wcsstr(details, L"Name") != 0);
    CHECK(RedrawWindow(g_app.details, 0, 0, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE));
    SendMessageW(g_app.details, EM_SETSEL, 0, 0);
    SendMessageW(g_app.details, WM_CHAR, 'x', 0);
    GetWindowTextW(g_app.details, after, ARRAY_COUNT(after));
    CHECK(lstrcmpW(details, after) == 0);
    check_editor_arenas(&before);

    update_details(source);
    check_editor_kind(L"Widget int", SYNTAX_COMMENT);
    CHECK(lstrcmpW(g_app.syntax_text, text) == 0);
    SendMessageW(g_app.window, WM_COMMAND, CMD_SAVE, 0);
    CHECK(!g_app.editor_dirty);
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)original_font, TRUE);
    CHECK(DeleteObject(test_font));
    ShowWindow(g_app.window, SW_HIDE);
    clear_solution();
    ui_fixture_destroy(&fx);
}

static void test_editor_large_text_paint(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    load_solution(str_cstr(fx.sln));
    settle();
    search_index_wait(&g_app.search);
    u32 source = INVALID_INDEX;
    for (u32 i = 0; i < g_app.tree.count; ++i) {
        if (g_app.tree.nodes[i].label == STR("Widget.cpp")) source = i;
    }
    require(source != INVALID_INDEX);
    update_details(source);
    require(g_app.editor_node == source);

    HFONT original_font = (HFONT)SendMessageW(g_app.details, WM_GETFONT, 0, 0);
    LOGFONTW font_info;
    require(GetObjectW(original_font, (int)sizeof(font_info), &font_info) == (int)sizeof(font_info));
    font_info.lfHeight = -20;
    font_info.lfQuality = NONANTIALIASED_QUALITY;
    HFONT test_font = CreateFontIndirectW(&font_info);
    require(test_font != 0);
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)test_font, TRUE);
    ShowWindow(g_app.window, SW_SHOWNORMAL);
    SetForegroundWindow(g_app.window);
    UpdateWindow(g_app.window);
    SetFocus(g_app.details);
    Memory before = g_app.memory;

    static wchar_t large_text[160 * 1024];
    const wchar_t* line = L"int pad;\r\n";
    u32 line_length = (u32)lstrlenW(line);
    u32 length = 0;
    for (u32 i = 0; i < 7000; ++i) {
        memcpy(large_text + length, line, line_length * sizeof(wchar_t));
        length += line_length;
    }
    const wchar_t* tail = L"const char* large_marker = \"tail string\";\r\n";
    u32 tail_length = (u32)lstrlenW(tail);
    require(length + tail_length < ARRAY_COUNT(large_text));
    memcpy(large_text + length, tail, (tail_length + 1) * sizeof(wchar_t));
    length += tail_length;
    require(length > 65535);
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)large_text);
    CHECK(GetWindowTextLengthW(g_app.details) == (int)length);
    SendMessageW(g_app.details, EM_SETSEL, length - 2, length - 2);
    SendMessageW(g_app.details, EM_SCROLLCARET, 0, 0);
    CHECK(SendMessageW(g_app.details, EM_GETFIRSTVISIBLELINE, 0, 0) > 6000);
    for (u32 i = 0; i < 3; ++i) {
        g_app.syntax_dirty = 1;
        CHECK(check_editor_kind(L"large_marker", SYNTAX_TEXT) > 65535);
        check_editor_pixels(L"const char", SYNTAX_KEYWORD, 5);
        check_editor_pixels(L"\"tail string\"", SYNTAX_STRING);
        CHECK(g_app.syntax_length == length);
        CHECK(lstrcmpW(g_app.syntax_text, large_text) == 0);
        DWORD start = 0, end = 0;
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
        CHECK(start == length - 2 && end == length - 2);
        check_editor_arenas(&before);
    }

    // A visible token far along one unwrapped line must remain visible even
    // when off-screen character positions exceed signed packed coordinates.
    // Trailing spaces must not wrap back and paint over the visible token.
    // Windows EDIT splits long logical lines, so use wide glyphs instead.
    font_info.lfWidth = 160;
    font_info.lfHeight = 20;
    font_info.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    lstrcpyW(font_info.lfFaceName, L"Consolas");
    HFONT wide_font = CreateFontIndirectW(&font_info);
    require(wide_font != 0);
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)wide_font, TRUE);
    const u32 padding = 450;
    for (u32 i = 0; i < padding; ++i) large_text[i] = L' ';
    tail = L"const int scroll_marker=7;";
    tail_length = (u32)lstrlenW(tail);
    u32 marker_end = padding + tail_length;
    length = marker_end + padding;
    require(length < 1024 && length < ARRAY_COUNT(large_text));
    memcpy(large_text + padding, tail, tail_length * sizeof(wchar_t));
    for (u32 i = marker_end; i < length; ++i) large_text[i] = L' ';
    large_text[length] = 0;
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)large_text);
    CHECK(GetWindowTextLengthW(g_app.details) == (int)length);
    CHECK(SendMessageW(g_app.details, EM_GETLINECOUNT, 0, 0) == 1);
    SendMessageW(g_app.details, EM_SETSEL, marker_end, marker_end);
    // Native ScrollCaret can itself wrap packed positions. Scroll explicitly
    // in average-character units so this exercises painting, not that native bug.
    HDC dc = GetDC(g_app.details);
    require(dc != 0);
    HGDIOBJ previous_font = SelectObject(dc, wide_font);
    TEXTMETRICW metrics;
    SIZE prefix;
    require(GetTextMetricsW(dc, &metrics));
    require(GetTextExtentPoint32W(dc, large_text, (int)padding, &prefix));
    require(metrics.tmAveCharWidth > 0 && prefix.cx > 65535 + 80);
    const wchar_t* tokens[] = { L"const int", L"int scroll_marker", L"7" };
    const u8 kinds[] = { SYNTAX_KEYWORD, SYNTAX_TYPE, SYNTAX_NUMBER };
    const u32 token_lengths[] = { 5, 3, 1 };
    const wchar_t* token_text[ARRAY_COUNT(tokens)];
    SIZE token_prefixes[ARRAY_COUNT(tokens)][5] = {};
    for (u32 token = 0; token < ARRAY_COUNT(tokens); ++token) {
        token_text[token] = wcsstr(large_text, tokens[token]);
        require(token_text[token] != 0);
        for (u32 character = 0; character < token_lengths[token]; ++character) {
            require(GetTextExtentPoint32W(dc, large_text,
                (int)(token_text[token] - large_text) + (int)character,
                &token_prefixes[token][character]));
        }
    }
    SelectObject(dc, previous_font);
    ReleaseDC(g_app.details, dc);
    SendMessageW(g_app.details, EM_LINESCROLL, (WPARAM)(INT_PTR)-1000000, 0);
    SendMessageW(g_app.details, EM_LINESCROLL,
                 (WPARAM)((prefix.cx - 80) / metrics.tmAveCharWidth), 0);
    int horizontal_offset = GetScrollPos(g_app.details, SB_HORZ);
    printf("Long-line viewport offset: %d pixels (prefix %ld, average width %ld)\n",
           horizontal_offset, prefix.cx, metrics.tmAveCharWidth);
    CHECK(horizontal_offset > 65535);
    for (u32 i = 0; i < 3; ++i) {
        g_app.syntax_dirty = 1;
        CHECK(check_editor_kind(L"scroll_marker", SYNTAX_TEXT) == padding + 10);
        for (u32 token = 0; token < ARRAY_COUNT(tokens); ++token) {
            check_editor_kind(tokens[token], kinds[token], token_lengths[token]);
            // Even one wide token can exceed the viewport. Check every glyph
            // at its native position without moving the selection/caret.
            for (u32 character = 0; character < token_lengths[token]; ++character) {
                SendMessageW(g_app.details, EM_LINESCROLL, (WPARAM)(INT_PTR)-1000000, 0);
                SendMessageW(g_app.details, EM_LINESCROLL,
                    (WPARAM)((token_prefixes[token][character].cx - 80) / metrics.tmAveCharWidth), 0);
                CHECK(GetScrollPos(g_app.details, SB_HORZ) > 65535);
                check_editor_pixels(token_text[token] + character, kinds[token], 1);
            }
        }
        CHECK(g_app.syntax_length == length);
        CHECK(lstrcmpW(g_app.syntax_text, large_text) == 0);
        DWORD start = 0, end = 0;
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
        CHECK(start == marker_end && end == marker_end);
        check_editor_arenas(&before);
    }

    // Native EDIT may split a logical line without inserting newlines. Its
    // final character position then belongs to the next visual line.
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)test_font, TRUE);
    const u32 long_padding = 70000;
    for (u32 i = 0; i < long_padding; ++i) large_text[i] = L' ';
    marker_end = long_padding + tail_length;
    length = marker_end + long_padding;
    require(length < ARRAY_COUNT(large_text));
    memcpy(large_text + long_padding, tail, tail_length * sizeof(wchar_t));
    for (u32 i = marker_end; i < length; ++i) large_text[i] = L' ';
    large_text[length] = 0;
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)large_text);
    CHECK(GetWindowTextLengthW(g_app.details) == (int)length);
    SendMessageW(g_app.details, EM_SETSEL, marker_end, marker_end);
    LRESULT marker_line = SendMessageW(g_app.details, EM_LINEFROMCHAR, long_padding, 0);
    LRESULT line_start = SendMessageW(g_app.details, EM_LINEINDEX, (WPARAM)marker_line, 0);
    require(marker_line >= 0 && line_start >= 0 && (u32)line_start <= long_padding);
    SendMessageW(g_app.details, EM_LINESCROLL, 0, -1000000);
    SendMessageW(g_app.details, EM_LINESCROLL, 0, marker_line);
    CHECK(SendMessageW(g_app.details, EM_GETFIRSTVISIBLELINE, 0, 0) == marker_line);
    dc = GetDC(g_app.details);
    require(dc != 0);
    previous_font = SelectObject(dc, test_font);
    require(GetTextMetricsW(dc, &metrics));
    require(GetTextExtentPoint32W(dc, large_text + line_start,
                                (int)(long_padding - (u32)line_start), &prefix));
    require(metrics.tmAveCharWidth > 0 && prefix.cx > 80);
    SelectObject(dc, previous_font);
    ReleaseDC(g_app.details, dc);
    SendMessageW(g_app.details, EM_LINESCROLL, (WPARAM)(INT_PTR)-1000000, 0);
    SendMessageW(g_app.details, EM_LINESCROLL,
                 (WPARAM)((prefix.cx - 80) / metrics.tmAveCharWidth), 0);
    LRESULT next_line = SendMessageW(g_app.details, EM_LINEINDEX, (WPARAM)(marker_line + 1), 0);
    if (next_line >= 0) {
        require((u32)next_line > marker_end && (u32)next_line < length);
        LRESULT last_position = SendMessageW(g_app.details, EM_POSFROMCHAR, (WPARAM)(next_line - 1), 0);
        LRESULT after_position = SendMessageW(g_app.details, EM_POSFROMCHAR, (WPARAM)next_line, 0);
        require(last_position != -1 && after_position != -1);
        CHECK(HIWORD((DWORD)last_position) != HIWORD((DWORD)after_position));
    }
    for (u32 i = 0; i < 3; ++i) {
        g_app.syntax_dirty = 1;
        CHECK(check_editor_kind(L"scroll_marker", SYNTAX_TEXT) > 65535);
        check_editor_pixels(L"const int", SYNTAX_KEYWORD, 5);
        check_editor_pixels(L"int scroll_marker", SYNTAX_TYPE, 3);
        check_editor_pixels(L"7", SYNTAX_NUMBER);
        CHECK(g_app.syntax_length == length);
        CHECK(lstrcmpW(g_app.syntax_text, large_text) == 0);
        DWORD start = 0, end = 0;
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
        CHECK(start == marker_end && end == marker_end);
        check_editor_arenas(&before);
    }

    SendMessageW(g_app.window, WM_COMMAND, CMD_SAVE, 0);
    CHECK(!g_app.editor_dirty);
    SendMessageW(g_app.details, WM_SETFONT, (WPARAM)original_font, TRUE);
    CHECK(DeleteObject(wide_font));
    CHECK(DeleteObject(test_font));
    ShowWindow(g_app.window, SW_HIDE);
    clear_solution();
    ui_fixture_destroy(&fx);
}

static void test_go_to_symbol(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    // Keyboard focus requires a visible owner, just as in the application.
    ShowWindow(g_app.window, SW_SHOWNORMAL);
    SetForegroundWindow(g_app.window);
    // Open the finder first, then load: results must arrive on their own as
    // the index fills in.
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_SYMBOL, 0);
    CHECK(finder_visible());
    CHECK(g_app.finder_mode == SEARCH_SYMBOLS);
    finder_type(L"widget");
    load_solution(str_cstr(fx.sln));
    CHECK(wait_for_top(0, "ui::Widget"));
    settle();
    wait_for_index();
    work_slice();
    check_symbol_row(0, "ui::Widget", "struct");
    CHECK(finder_has_row(0, "ui::WidgetFlags"));
    CHECK(finder_has_row(0, "ui::g_widget_count"));
    CHECK(finder_has_row(0, "refresh_widgets"));
    // Every kind of symbol is searchable.
    finder_type(L"height");
    CHECK(wait_for_top(0, "Widget::height"));
    check_symbol_row(0, "Widget::height", "member variable");
    finder_type(L"update");
    CHECK(wait_for_top(0, "Widget::update"));
    finder_type(L"WIDGET_VISIBLE");
    CHECK(wait_for_top(1, "enumerator"));
    finder_type(L"speed");
    CHECK(wait_for_top(0, "ToolRunner::Speed"));
    finder_type(L"ToolRunner.Run");
    CHECK(wait_for_top(0, "ToolRunner::Run"));
    // Locals are not symbols.
    finder_type(L"ignored_local");
    work_slice();
    wait_for_index();
    for (u32 i = 0; i < 50; ++i) { pump_messages(); work_slice(); Sleep(1); }
    CHECK(g_app.finder_count == 0);
    // Switching between modes clears the query.
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_FILE, 0);
    CHECK(g_app.finder_mode == SEARCH_FILES);
    CHECK(GetWindowTextLengthW(g_app.finder_edit) == 0);
    finder_type(L"widget.h");
    CHECK(wait_for_top(0, "Widget.h"));
    char location[1024];
    finder_text(0, 2, location, sizeof(location));
    CHECK(strstr(location, "deep") != 0);

    // Arrow keys move the selection; Enter opens the selected symbol at its
    // line, inside a folder that has never been expanded.
    SendMessageW(g_app.window, WM_COMMAND, CMD_COLLAPSE_ALL, 0);
    settle();
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_SYMBOL, 0);
    finder_type(L"g_widget");
    wait_for_top(0, "ui::g_widget_count");
    CHECK(finder_has_row(0, "ui::g_widget_count"));
    require(g_app.finder_count >= 2);
    u32 header = INVALID_INDEX;
    for (u32 i = 0; i < g_app.finder_count; ++i) {
        u32 symbol = g_app.finder_results[i].item;
        if (search_file_name(&g_app.search, g_app.search.symbol_file[symbol]) == STR("Widget.h")) header = i;
    }
    require(header != INVALID_INDEX);
    finder_select(0);
    for (u32 i = 0; i < header; ++i) finder_key(VK_DOWN);
    CHECK(finder_selected() == (s32)header);
    finder_key(VK_DOWN);
    finder_key(VK_UP);
    CHECK(finder_selected() == (s32)header);
    u32 symbol = g_app.finder_results[header].item;
    CHECK(g_app.search.symbol_line[symbol] == 11);
    finder_key(VK_RETURN);
    CHECK(!finder_visible());
    wait_for_reveal();
    u32 node = selected_tree_node();
    require(node < g_app.tree.count);
    CHECK(g_app.tree.nodes[node].label == STR("Widget.h"));
    DWORD begin = 0, end = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
    CHECK((s32)SendMessageW(g_app.details, EM_LINEFROMCHAR, begin, 0) == 10);
    CHECK(end > begin);
    CHECK(GetFocus() == g_app.details);

    // Reloading reuses the saved index instead of rescanning every file.
    clear_solution();
    load_solution(str_cstr(fx.sln));
    settle();
    wait_for_index();
    SearchProgress progress;
    search_progress(&g_app.search, &progress);
    CHECK(progress.cache_loaded);
    CHECK(progress.files_reused == 3);
    CHECK(progress.files_parsed == 0);
    SendMessageW(g_app.window, WM_COMMAND, CMD_GOTO_SYMBOL, 0);
    finder_type(L"widget");
    CHECK(wait_for_top(0, "ui::Widget"));
    finder_hide();
    clear_solution();
    ui_fixture_destroy(&fx);
    ShowWindow(g_app.window, SW_HIDE);
}

static void check_find_selection_pixels(u32 first, u32 end, b32 visible) {
    // Paint the real editor window, not just the native EDIT selection state.
    UpdateWindow(g_app.details);
    HDC dc = GetDC(g_app.details);
    require(dc != 0);
    HFONT font = (HFONT)SendMessageW(g_app.details, WM_GETFONT, 0, 0);
    HGDIOBJ previous = SelectObject(dc, font);
    TEXTMETRICW metrics;
    require(GetTextMetricsW(dc, &metrics));
    SIZE extent;
    require(GetTextExtentPoint32W(dc, L"a", 1, &extent));
    CHECK(GetSysColor(COLOR_HIGHLIGHT) != g_app.background_color);
    for (u32 at = 0; at < 4; ++at) {
        DWORD position = (DWORD)SendMessageW(g_app.details, EM_POSFROMCHAR, at, 0);
        int x = (s16)LOWORD(position), y = (s16)HIWORD(position);
        int width = extent.cx;
        require(width > 0);
        COLORREF expected = (visible && at >= first && at < end)
                            ? GetSysColor(COLOR_HIGHLIGHT) : g_app.background_color;
        COLORREF opposite = expected == g_app.background_color
                            ? GetSysColor(COLOR_HIGHLIGHT) : g_app.background_color;
        u32 matching = 0, opposing = 0;
        for (int row = y; row < y + metrics.tmHeight; ++row) {
            for (int column = x; column < x + width; ++column) {
                COLORREF pixel = GetPixel(dc, column, row);
                if (pixel == expected) ++matching;
                if (pixel == opposite) ++opposing;
            }
        }
        CHECK(matching > (u32)(width * metrics.tmHeight) / 4);
        CHECK(matching > opposing);
    }
    SelectObject(dc, previous);
    ReleaseDC(g_app.details, dc);
}

static void publish_finder_test_results(SearchResult* results, u32 count) {
    SearchIndex* index = &g_app.search;
    while (atomic_cas_u32(&index->results_lock, 0, 1) != 0) cpu_relax();
    memcpy(index->results, results, count * sizeof(SearchResult));
    index->result_count = count;
    index->result_seq = atomic_load_u32(&index->query_seq);
    atomic_add_u32(&index->results_version, 1);
    atomic_store_u32(&index->results_lock, 0);
    finder_poll();
}

// File > Rebuild Symbol Index reloads the solution and scans every source
// file again even though the cache is valid; the rewritten cache is reused.
static void test_rebuild_symbol_index(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    load_solution(str_cstr(fx.sln));
    settle();
    wait_for_index();
    SearchProgress progress;
    search_progress(&g_app.search, &progress);
    CHECK(progress.files_parsed == 3);
    char cache[MAX_PATH + 64];
    snprintf(cache, sizeof(cache), "%s\\.jooballin\\Game.slnx.index", fx.dir);
    CHECK(GetFileAttributesA(cache) != INVALID_FILE_ATTRIBUTES);

    SendMessageW(g_app.window, WM_COMMAND, CMD_RELOAD, 0);
    settle();
    wait_for_index();
    search_progress(&g_app.search, &progress);
    CHECK(progress.cache_loaded && progress.files_reused == 3 && progress.files_parsed == 0);

    SendMessageW(g_app.window, WM_COMMAND, CMD_REBUILD_INDEX, 0);
    settle();
    CHECK(g_app.loaded);
    CHECK(!g_app.rebuild_index); // handed to the loader
    wait_for_index();
    search_progress(&g_app.search, &progress);
    CHECK(!progress.cache_loaded);
    CHECK(progress.files_reused == 0 && progress.files_parsed == 3);
    CHECK(GetFileAttributesA(cache) != INVALID_FILE_ATTRIBUTES);

    // Only the requested load rebuilds.
    SendMessageW(g_app.window, WM_COMMAND, CMD_RELOAD, 0);
    settle();
    wait_for_index();
    search_progress(&g_app.search, &progress);
    CHECK(progress.cache_loaded && progress.files_reused == 3 && progress.files_parsed == 0);
    clear_solution();
    ui_fixture_destroy(&fx);
}

// The Defender exclusion lists the solution folder and asks first; declining
// adds nothing, and declining the unprompted offer is remembered.
static void test_defender_exclusion_offer(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    load_solution(str_cstr(fx.sln));
    settle();
    wait_for_index();
    wchar_t dir[MAX_PATH];
    require(MultiByteToWideChar(CP_UTF8, 0, fx.dir, -1, dir, MAX_PATH) > 0);

    g_dialog_answer = IDNO;
    g_dialog_text[0] = 0;
    SendMessageW(g_app.window, WM_COMMAND, CMD_DEFENDER_EXCLUDE, 0);
    CHECK(g_dialog_answer == 0); // the question was asked
    CHECK(wcsstr(g_dialog_text, dir) != 0);
    CHECK(wcsstr(g_dialog_text, L"administrator") != 0);
    CHECK(g_app.defender_process == 0);

    wchar_t temp[MAX_PATH];
    wchar_t file[MAX_PATH];
    require(GetTempPathW(ARRAY_COUNT(temp), temp) != 0);
    require(GetTempFileNameW(temp, L"jbd", 0, file) != 0);
    wchar_t* previous_file = g_app.recent_file_path;
    b32 previous_ready = g_app.recent_storage_ready;
    g_app.recent_file_path = file;
    g_app.recent_storage_ready = 1;
    CHECK(!defender_prompt_declined());
    ExclusionEvidence evidence;
    evidence.files_parsed = 50000;
    evidence.process_ms = 4000;
    evidence.antimalware_ms = 30000;
    evidence.antimalware_running = 1;
    g_dialog_answer = IDNO;
    g_dialog_text[0] = 0;
    defender_offer(&evidence);
    CHECK(g_dialog_answer == 0);
    CHECK(wcsstr(g_dialog_text, L"30.0 s") != 0);
    CHECK(wcsstr(g_dialog_text, dir) != 0);
    CHECK(defender_prompt_declined());
    CHECK(g_app.defender_process == 0);
    g_app.recent_file_path = previous_file;
    g_app.recent_storage_ready = previous_ready;
    CHECK(DeleteFileW(file));
    clear_solution();
    ui_fixture_destroy(&fx);
}

static void test_find_in_current_and_all_files(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    ShowWindow(g_app.window, SW_SHOWNORMAL);
    SetForegroundWindow(g_app.window);
    load_solution(str_cstr(fx.sln));
    settle();
    wait_for_index();

    u32 header = INVALID_INDEX;
    u32 source = INVALID_INDEX;
    for (u32 i = 0; i < g_app.search.file_count; ++i) {
        String name = search_file_name(&g_app.search, i);
        if (name == STR("Widget.h")) header = i;
        if (name == STR("Widget.cpp")) source = i;
    }
    require(header != INVALID_INDEX && source != INVALID_INDEX);
    g_app.reveal_node = g_app.search.file_node[header];
    g_app.reveal_start = platform_ticks();
    wait_for_reveal();
    CHECK(g_app.current_file == header);

    SendMessageW(g_app.window, WM_COMMAND, CMD_FIND_CURRENT, 0);
    CHECK(finder_visible());
    CHECK(g_app.finder_mode == SEARCH_FIND_CURRENT);
    CHECK(!IsWindowVisible(g_app.finder_list));
    CHECK(IsWindowVisible(g_app.finder_prev));
    CHECK(IsWindowVisible(g_app.finder_next));
    RECT find_frame;
    GetWindowRect(g_app.finder, &find_frame);
    CHECK(find_frame.bottom - find_frame.top < finder_frame(FINDER_WIDTH, FINDER_HEIGHT).bottom -
                                                finder_frame(FINDER_WIDTH, FINDER_HEIGHT).top);
    finder_type(L"INT WIDTH;");
    CHECK(g_app.finder_count == 1);
    CHECK(strcmp(g_app.finder_status_text, "1 match") == 0);
    SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_NEXT, BN_CLICKED),
                 (LPARAM)g_app.finder_next);
    DWORD begin = 0, end = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
    CHECK((s32)SendMessageW(g_app.details, EM_LINEFROMCHAR, begin, 0) == 5);
    CHECK(end - begin == 10);

    SetActiveWindow(g_app.window);
    SetFocus(g_app.details);
    pump_messages();
    CHECK(finder_visible()); // Editing must not dismiss the live find dialog.
    SendMessageW(g_app.details, EM_SETREADONLY, FALSE, 0);
    s32 text_end = GetWindowTextLengthW(g_app.details);
    SendMessageW(g_app.details, EM_SETSEL, text_end, text_end);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"\r\nint width;");
    SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);
    CHECK(g_app.finder_count == 2);
    CHECK(strcmp(g_app.finder_status_text, "2 matches") == 0);
    SendMessageW(g_app.details, EM_SETSEL, begin, end);
    SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_NEXT, BN_CLICKED),
                 (LPARAM)g_app.finder_next);
    DWORD appended = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&appended, (LPARAM)&end);
    CHECK(appended > begin);
    SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_NEXT, BN_CLICKED),
                 (LPARAM)g_app.finder_next);
    DWORD wrapped = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&wrapped, (LPARAM)&end);
    CHECK(wrapped == begin);
    SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_PREV, BN_CLICKED),
                 (LPARAM)g_app.finder_prev);
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&wrapped, (LPARAM)&end);
    CHECK(wrapped == appended);

    SendMessageW(g_app.details, EM_SETREADONLY, FALSE, 0);
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"aaaa");
    finder_type(L"aa");
    CHECK(g_app.finder_count == 3);
    SendMessageW(g_app.details, EM_SETSEL, 0, 0);
    const u32 next_positions[] = { 0, 1, 2, 0 };
    for (u32 i = 0; i < ARRAY_COUNT(next_positions); ++i) {
        finder_key(VK_RETURN);
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
        CHECK(begin == next_positions[i] && end == begin + 2);
    }
    const u32 prev_positions[] = { 2, 1, 0, 2 };
    for (u32 i = 0; i < ARRAY_COUNT(prev_positions); ++i) {
        SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_PREV, BN_CLICKED),
                     (LPARAM)g_app.finder_prev);
        SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
        CHECK(begin == prev_positions[i] && end == begin + 2);
    }
    // Keep the modeless dialog away from the first editor line being sampled.
    RECT owner;
    GetWindowRect(g_app.window, &owner);
    SetWindowPos(g_app.finder, 0, owner.left, owner.bottom - 160, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    b32 original_light = g_app.light_mode;
    for (u32 theme = 0; theme < 2; ++theme) {
        if (theme) SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
        SetActiveWindow(g_app.finder);
        SetFocus(g_app.finder_edit);
        SendMessageW(g_app.details, EM_SETSEL, 0, 0);
        finder_key(VK_RETURN);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(0, 2, 1);
        SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_PREV, BN_CLICKED),
                     (LPARAM)g_app.finder_prev);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(2, 4, 1);
        finder_key(VK_RETURN);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(0, 2, 1);

        SetFocus(g_app.finder_next);
        SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_NEXT, BN_CLICKED),
                     (LPARAM)g_app.finder_next);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(1, 3, 1);
        SetFocus(g_app.finder_next);
        CHECK(GetFocus() == g_app.finder_next);
        check_find_selection_pixels(1, 3, 1);
        SetFocus(g_app.finder_prev);
        SendMessageW(g_app.finder, WM_COMMAND, MAKEWPARAM(ID_FINDER_PREV, BN_CLICKED),
                     (LPARAM)g_app.finder_prev);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(0, 2, 1);
        SetFocus(g_app.finder_prev);
        CHECK(GetFocus() == g_app.finder_prev);
        check_find_selection_pixels(0, 2, 1);

        finder_hide();
        SetActiveWindow(g_app.window);
        SetFocus(g_app.treeview);
        check_find_selection_pixels(0, 2, 0); // Ordinary unfocused selections stay hidden.
        show_finder(SEARCH_FIND_CURRENT);
        check_find_selection_pixels(0, 2, 1);
        show_finder(SEARCH_FILES);
        CHECK(GetFocus() == g_app.finder_edit);
        check_find_selection_pixels(0, 2, 0); // Switching finder modes repaints too.
        show_finder(SEARCH_FIND_CURRENT);
        finder_type(L"aa");
    }
    if (g_app.light_mode != original_light) SendMessageW(g_app.window, WM_COMMAND, CMD_DARK_MODE, 0);
    SetActiveWindow(g_app.window);
    SetFocus(g_app.details);
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)L"none");
    CHECK(finder_visible());
    CHECK(g_app.finder_count == 0);
    CHECK(strcmp(g_app.finder_status_text, "0 matches") == 0);
    wchar_t many[601];
    for (u32 i = 0; i < 600; ++i) many[i] = L'a';
    many[600] = 0;
    SendMessageW(g_app.details, EM_SETSEL, 0, -1);
    SendMessageW(g_app.details, EM_REPLACESEL, TRUE, (LPARAM)many);
    CHECK(g_app.finder_count == 599); // Counts are not capped at the results-list capacity.
    finder_type(L"");
    CHECK(g_app.finder_count == 0);
    SendMessageW(g_app.details, EM_SETREADONLY, TRUE, 0);

    SendMessageW(g_app.window, WM_COMMAND, CMD_FIND_ALL, 0);
    CHECK(g_app.finder_mode == SEARCH_FIND_ALL);
    CHECK(IsWindowVisible(g_app.finder_list));
    CHECK(!IsWindowVisible(g_app.finder_prev));
    finder_type(L"refresh_widgets");
    CHECK(wait_for_top(0, "Widget.cpp"));
    CHECK(g_app.finder_count == 1);
    CHECK(g_app.finder_results[0].item == source);
    CHECK(g_app.finder_results[0].line == 4);
    String source_path = search_file_path(&g_app.search, source);
    char path_text[1024];
    finder_text(0, 1, path_text, sizeof(path_text));
    char location[64];
    snprintf(location, sizeof(location), ":%u:%u", g_app.finder_results[0].line,
             g_app.finder_results[0].column + 1);
    CHECK(strlen(path_text) == source_path.len + strlen(location));
    CHECK(memcmp(path_text, source_path.data, source_path.len) == 0);
    CHECK(strcmp(path_text + source_path.len, location) == 0);
    CHECK(finder_has_row(2, "static void refresh_widgets(void) {}"));
    CHECK(!finder_has_row(1, "Game"));
    char saved_preview[SEARCH_MAX_PREVIEW];
    memcpy(saved_preview, g_app.finder_results[0].preview, sizeof(saved_preview));
    memset(g_app.finder_results[0].preview, 'a', SEARCH_MAX_PREVIEW - 1);
    g_app.finder_results[0].preview[SEARCH_MAX_PREVIEW - 1] = 0;
    wchar_t short_preview[9];
    for (u32 i = 0; i < ARRAY_COUNT(short_preview); ++i) short_preview[i] = L'x';
    finder_display_text(0, 2, short_preview, 8);
    CHECK(lstrcmpW(short_preview, L"aaaaaaa") == 0);
    CHECK(short_preview[8] == L'x');
    memcpy(g_app.finder_results[0].preview, "A\xF0\x9F\x98\x80" "B", 7);
    finder_display_text(0, 2, short_preview, 3);
    CHECK(lstrcmpW(short_preview, L"A") == 0); // Do not leave a lone high surrogate.
    finder_display_text(0, 2, short_preview, 4);
    CHECK(lstrcmpW(short_preview, L"A\xD83D\xDE00") == 0);
    finder_display_text(0, 2, short_preview, 1);
    CHECK(short_preview[0] == 0);
    short_preview[0] = L'x';
    finder_display_text(0, 2, short_preview, 0);
    CHECK(short_preview[0] == L'x');
    memcpy(g_app.finder_results[0].preview, saved_preview, sizeof(saved_preview));
    search_wait_results(&g_app.search);
    SearchResult original = g_app.finder_results[0];
    SearchResult provisional[2] = { original, { header, 0, 3, 4, 0, {} } };
    finder_select(0);
    publish_finder_test_results(provisional, 2);
    CHECK(ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED) == 0);
    provisional[0] = provisional[1];
    provisional[1] = original;
    publish_finder_test_results(provisional, 2);
    CHECK(ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED) == 1);
    publish_finder_test_results(provisional, 1); // Selected match was evicted by the cap.
    CHECK(ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED) == -1);
    finder_key(VK_RETURN);
    CHECK(finder_visible()); // Enter cannot silently open another match after eviction.
    publish_finder_test_results(provisional, 2);
    CHECK(ListView_GetNextItem(g_app.finder_list, -1, LVNI_SELECTED) == -1);
    g_app.finder_fresh = 1;
    publish_finder_test_results(&original, 1);
    finder_key(VK_RETURN);
    wait_for_reveal();
    CHECK(selected_tree_node() == g_app.search.file_node[source]);
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
    CHECK((s32)SendMessageW(g_app.details, EM_LINEFROMCHAR, begin, 0) == 3);
    CHECK(end - begin == 15);

    g_app.editor_dirty = 0;
    for (u32 i = 0; i < g_app.editor_tab_count; ++i) g_app.editor_tab_list[i].dirty = 0;
    clear_solution();
    ui_fixture_destroy(&fx);
    ShowWindow(g_app.window, SW_HIDE);
}

// Pumps the UI until the reference query is complete with `count` results.
static b32 wait_for_references(u32 count) {
    ULONGLONG deadline = GetTickCount64() + 15000;
    for (;;) {
        pump_messages();
        work_slice();
        if (!g_app.finder_searching && g_app.finder_count == count) return 1;
        if (GetTickCount64() > deadline) {
            printf("%u references, wanted %u (%s)\n", g_app.finder_count, count, g_app.finder_status_text);
            return 0;
        }
        Sleep(1);
    }
}

static s32 finder_row_with(u32 column, const char* text) {
    for (u32 i = 0; i < g_app.finder_count; ++i) {
        char row[1024];
        finder_text(i, column, row, sizeof(row));
        if (strcmp(row, text) == 0) return (s32)i;
    }
    return -1;
}

static void test_find_all_references(void) {
    UiFixture fx;
    require(ui_fixture_create(&fx));
    ShowWindow(g_app.window, SW_SHOWNORMAL);
    SetForegroundWindow(g_app.window);
    load_solution(str_cstr(fx.sln));
    settle();
    wait_for_index();
    u32 header = INVALID_INDEX, source = INVALID_INDEX;
    for (u32 i = 0; i < g_app.search.file_count; ++i) {
        String name = search_file_name(&g_app.search, i);
        if (name == STR("Widget.h")) header = i;
        if (name == STR("Widget.cpp")) source = i;
    }
    require(header != INVALID_INDEX && source != INVALID_INDEX);
    g_app.reveal_node = g_app.search.file_node[header];
    g_app.reveal_line = 0;
    g_app.reveal_start = platform_ticks();
    wait_for_reveal();
    require(g_app.editor_node == g_app.search.file_node[header]);

    // The identifier under the caret: inside it, right after it, not on a blank.
    s32 line = (s32)SendMessageW(g_app.details, EM_LINEINDEX, 4, 0); // "struct Widget {"
    require(line >= 0);
    char name[SEARCH_MAX_QUERY + 1];
    CHECK(editor_identifier_at((u32)line + 9, name, sizeof(name)) == 6 && strcmp(name, "Widget") == 0);
    CHECK(editor_identifier_at((u32)line + 13, name, sizeof(name)) == 6 && strcmp(name, "Widget") == 0);
    CHECK(editor_identifier_at((u32)line + 14, name, sizeof(name)) == 0);
    CHECK(editor_identifier_at((u32)line, name, sizeof(name)) == 6 && strcmp(name, "struct") == 0);
    // A right-click position maps to the full character index.
    DWORD position = (DWORD)SendMessageW(g_app.details, EM_POSFROMCHAR, (WPARAM)(line + 9), 0);
    POINT client = { (s16)LOWORD(position) + 1, (s16)HIWORD(position) + 1 };
    CHECK(editor_char_from_point(g_app.details, client) == (u32)line + 9);

    // Alt+Shift+F with the caret on "Widget": every occurrence, at once.
    SendMessageW(g_app.details, EM_SETSEL, (WPARAM)(line + 9), (LPARAM)(line + 9));
    u64 start = platform_ticks();
    SendMessageW(g_app.window, WM_COMMAND, CMD_FIND_REFERENCES, 0);
    CHECK(platform_ticks_to_ms(platform_ticks() - start) < 250.0);
    CHECK(finder_visible());
    CHECK(g_app.finder_mode == SEARCH_REFERENCES);
    wchar_t query[64];
    GetWindowTextW(g_app.finder_edit, query, ARRAY_COUNT(query));
    CHECK(lstrcmpW(query, L"Widget") == 0);
    CHECK(wait_for_references(2));
    s32 declaration = finder_row_with(0, "Widget.h  -  struct");
    s32 use = finder_row_with(0, "Widget.cpp");
    CHECK(declaration >= 0 && use >= 0);
    CHECK(finder_status_has("2 references in 2 files"));
    if (use >= 0) {
        char text[1024];
        finder_text((u32)use, 1, text, sizeof(text));
        String path = search_file_path(&g_app.search, source);
        CHECK(strlen(text) == path.len + 5 && memcmp(text, path.data, path.len) == 0 &&
              strcmp(text + path.len, ":3:10") == 0);
        finder_text((u32)use, 2, text, sizeof(text));
        CHECK(strcmp(text, "void ui::Widget::update(float dt) { int ignored_local = 0; (void)ignored_local; }") == 0);
    }
    if (declaration >= 0) {
        char text[1024];
        finder_text((u32)declaration, 2, text, sizeof(text));
        CHECK(strcmp(text, "struct Widget {") == 0);
    }

    // Typing searches another exact identifier, locals included.
    finder_type(L"ignored_local");
    CHECK(wait_for_references(2));
    CHECK(finder_row_with(0, "Widget.cpp") == 0);
    finder_type(L"ignored");
    CHECK(wait_for_references(0));
    CHECK(finder_status_has("0 references"));
    finder_type(L"");
    CHECK(wait_for_references(0));
    CHECK(finder_status_has("Alt+Shift+F"));

    // Enter opens the selected reference with the identifier selected.
    finder_type(L"Widget");
    CHECK(wait_for_references(2));
    use = finder_row_with(0, "Widget.cpp");
    require(use >= 0);
    finder_select(use);
    finder_key(VK_RETURN);
    CHECK(!finder_visible());
    wait_for_reveal();
    CHECK(selected_tree_node() == g_app.search.file_node[source]);
    DWORD begin = 0, end = 0;
    SendMessageW(g_app.details, EM_GETSEL, (WPARAM)&begin, (LPARAM)&end);
    CHECK((s32)SendMessageW(g_app.details, EM_LINEFROMCHAR, begin, 0) == 2);
    s32 line_start = (s32)SendMessageW(g_app.details, EM_LINEINDEX, 2, 0);
    CHECK((s32)begin - line_start == 9 && end - begin == 6);
    CHECK(GetFocus() == g_app.details);

    // From there, the caret is on "Widget" again; no identifier keeps the query.
    SendMessageW(g_app.window, WM_COMMAND, CMD_FIND_REFERENCES, 0);
    CHECK(wait_for_references(2));
    finder_hide();
    SendMessageW(g_app.details, EM_SETSEL, (WPARAM)(line_start + 8), (LPARAM)(line_start + 8)); // "::"
    SendMessageW(g_app.window, WM_COMMAND, CMD_FIND_REFERENCES, 0);
    GetWindowTextW(g_app.finder_edit, query, ARRAY_COUNT(query));
    CHECK(lstrcmpW(query, L"void") != 0 && lstrcmpW(query, L"Widget") == 0);
    CHECK(wait_for_references(2));

    // Closing the solution clears the results.
    close_solution();
    work_slice();
    CHECK(g_app.finder_count == 0);
    finder_hide();
    clear_solution();
    ui_fixture_destroy(&fx);
    ShowWindow(g_app.window, SW_HIDE);
}

static void benchmark_solution(const char* path, u32 runs) {
    f64 sum = 0, minimum = 0, maximum = 0;
    ShowWindow(g_app.window, SW_SHOW);
    UpdateWindow(g_app.window);
    for (u32 i = 0; i < runs; ++i) {
        if (i) search_index_wait(&g_app.search);
        // Leave native tree retirement inside the measured recent-menu open.
        recent_insert(str_cstr(path));
        SendMessageW(g_app.window, WM_COMMAND, CMD_RECENT_BASE, 0);
        ULONGLONG deadline = GetTickCount64() + 30000;
        while ((g_app.loader || g_app.pending_load || g_app.retiring) && GetTickCount64() < deadline) {
            pump_messages();
            Sleep(1);
        }
        require(g_app.loaded && !g_app.loader && !g_app.pending_load && !g_app.retiring);
        CHECK(!g_app.sol.truncated && !g_app.tree.truncated);
        f64 ready = g_app.ready_ms;
        if (!i || ready < minimum) minimum = ready;
        if (!i || ready > maximum) maximum = ready;
        sum += ready;
        printf("open %u: ready %.2f ms (load %.2f, tree %.2f, view %.2f, index setup %.2f; parallel icons %.2f)\n",
               i + 1, ready, g_app.sol.load_ms, g_app.tree_ms, g_app.view_ms, g_app.index_setup_ms, g_app.icons_ms);
        fflush(stdout);
        CHECK(ready < 500.0);
    }
    printf("%u recent-menu opens: ready min %.2f avg %.2f max %.2f ms (budget <500 ms)\n",
           runs, minimum, sum / runs, maximum);
    clear_solution();
}

int main(int argc, char** argv) {
    b32 benchmark = argc > 1 && str_cstr(argv[1]) == STR("--benchmark");
    u32 runs = 10;
    if (argc > 1) {
        if (!benchmark || argc < 3 || argc > 4) {
            fprintf(stderr, "usage: jooballin_ui_tests [--benchmark solution [runs]]\n");
            return 2;
        }
        if (argc == 4) {
            char* end = 0;
            unsigned long count = strtoul(argv[3], &end, 10);
            if (!count || count > 10000 || *end) {
                fprintf(stderr, "error: runs must be between 1 and 10000\n");
                return 2;
            }
            runs = (u32)count;
        }
    }
    g_ui_thread = GetCurrentThreadId();
    g_app.instance = GetModuleHandleW(0);
    require(memory_init(&g_app.memory, memory_default_budget()));
    require(editor_init_buffers());
    for (u32 i = 0; i < EDITOR_TAB_CAPACITY; ++i) {
        require(g_app.editor_buffers[i] != 0);
        if (i) require(g_app.editor_buffers[i] ==
                       g_app.editor_buffers[i - 1] + TEXT_PREVIEW_MAX_BYTES + 1);
    }
    require(g_app.syntax_text != 0 && g_app.syntax_kinds != 0 && g_app.syntax_symbols != 0);
    CHECK(g_app.memory.ui.used >=
          (u64)EDITOR_TAB_CAPACITY * (TEXT_PREVIEW_MAX_BYTES + 1) * sizeof(wchar_t));
    // Exercise the threaded loader the app uses.
    u32 cores = platform_logical_processor_count();
    jobs_init(&g_app.memory.permanent, benchmark && cores > 1 ? cores - 1 : 3);
    g_app.path_utf8 = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.worker_path = (char*)arena_push_zero(&g_app.memory.permanent, PATH_CAPACITY, 1);
    g_app.wide_buffer = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, PATH_CAPACITY);
    g_app.icon_cache = ARENA_PUSH_ARRAY(&g_app.memory.permanent, IconCacheEntry, ICON_CACHE_SIZE);
    g_app.recent_paths = (char*)arena_push_zero(&g_app.memory.permanent,
                                                (u64)RECENT_CAPACITY * PATH_CAPACITY, 1);
    require(g_app.path_utf8 && g_app.worker_path && g_app.wide_buffer && g_app.icon_cache &&
            g_app.recent_paths);
    g_app.pending_head = g_app.pending_tail = INVALID_INDEX;
    g_app.active_editor_tab = INVALID_INDEX;
    g_app.editor_node = INVALID_INDEX;
    g_app.reveal_node = INVALID_INDEX;
    g_app.current_file = INVALID_INDEX;
    require(app_init_search());
    HRESULT com = CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    require(SUCCEEDED(com));
    INITCOMMONCONTROLSEX controls;
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_TREEVIEW_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES |
                     ICC_STANDARD_CLASSES | ICC_TAB_CLASSES;
    require(InitCommonControlsEx(&controls));
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = test_window_proc;
    wc.hInstance = g_app.instance;
    wc.lpszClassName = L"JooballinUIRegressionTests";
    require(RegisterClassExW(&wc) != 0);
    g_app.splitter_x = 380;
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"UI tests", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                  0, 0, 900, 600, 0, 0, g_app.instance, 0);
    require(window != 0 && g_app.treeview && g_app.editor_tabs && g_app.details && g_app.status);
    CHECK(!IsWindowVisible(window));
    if (benchmark) {
        require(SetTimer(window, WORK_TIMER, WORK_INTERVAL_MS, 0) != 0);
        InterlockedExchange(&g_ui_shell_calls, 0);
        benchmark_solution(argv[2], runs);
    } else {
        test_preview_line_endings();
        test_text_editor_save();
        test_editor_highlighting();
        test_editor_large_text_paint();
        test_recent_solution_menu();
        test_recent_solution_save();
        // Startup icon-list setup is allowed; subsequent model/display work is not.
        InterlockedExchange(&g_ui_shell_calls, 0);
        test_slow_icons_do_not_serialize_index_setup();
        test_theme_switch();
        test_explorer_header_layout();
        test_background_open();
        test_latest_open_and_close();
        test_wide_population_and_retirement();
        test_collapse_interrupts_population();
        test_queued_folders_make_progress();
        test_open_during_retirement();
        test_finder_shortcuts();
        test_finder_layout();
        test_finder_opens_instantly();
        test_find_in_current_and_all_files();
        test_find_all_references();
        test_go_to_symbol();
        test_rebuild_symbol_index();
        test_defender_exclusion_offer();
    }
    CHECK(g_ui_shell_calls == 0);
    CHECK(g_dialogs == 0);
    DestroyWindow(window);
    CHECK(g_app.background_brush == 0);
    CHECK(g_app.surface_brush == 0);
    if (g_app.font) DeleteObject(g_app.font);
    UnregisterClassW(wc.lpszClassName, g_app.instance);
    CoUninitialize();
    app_shutdown_search();
    jobs_shutdown();
    memory_shutdown(&g_app.memory);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
