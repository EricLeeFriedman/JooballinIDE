// app_tests.cpp - Direct3D 11 renderer and application tests (Windows).
//
// Rendering runs on WARP, the Windows software rasterizer, so results do not
// depend on the GPU or driver of the machine running the tests. Pixels must
// match the golden images produced by the software reference renderer
// (render_cpu.h), which defines the rendering rules for every backend. The
// application's windows are driven with window messages.
//
// `jooballin_app_tests --benchmark path\to\Solution.slnx [runs]` measures
// opening a solution from the recent list instead (see docs/design.md).
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_dialogs;

static int test_message_box(HWND, LPCWSTR text, LPCWSTR, UINT) {
    ++g_dialogs;
    printf("Unexpected GUI dialog: %ls\n", text);
    return IDOK;
}

// Closing the IDE ends its process at once (WM_CLOSE); in the tests it is
// recorded instead.
static int g_terminations;

static BOOL test_terminate_process(HANDLE process, UINT code) {
    (void)process;
    (void)code;
    ++g_terminations;
    return TRUE;
}

#define MessageBoxW test_message_box
#define TerminateProcess test_terminate_process
#include "../src/win32/win32_main.cpp"
#undef TerminateProcess
#undef MessageBoxW

#include "render/render_cpu.h"
#include "test_font.h"
#include "test_png.h"
#include "test_scene.h"

static int g_checks;
static int g_failures;

#define CHECK(condition)                                                              \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(condition)) {                                                           \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);        \
        }                                                                             \
    } while (0)

static void require(b32 condition, const char* what) {
    if (!condition) {
        printf("FATAL: %s\n", what);
        fflush(stdout);
        ExitProcess(1);
    }
}

static Arena g_arena;
static u8 g_font_data[16384];
static Font g_font;

static void pump_messages(void) {
    MSG msg;
    while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static u32 count_differences(const u32* a, const u32* b, u32 count, u32 tolerance, u32* max_difference) {
    ImageDiff diff = image_compare_rgb(a, b, count, tolerance);
    *max_difference = diff.max_difference;
    return diff.differing_pixels;
}

// ---------------------------------------------------------------------------
// Renderer

static void test_warp_matches_reference_renderer(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Renderer* renderer = renderer_create(&g_arena, 1, 8192, 256, 256, 64, 64);
    require(renderer != 0, "WARP device");
    CHECK(renderer_info(renderer)->software);
    CHECK(renderer_info(renderer)->feature_level >= 0xa000);
    printf("adapter: %s\n", renderer_info(renderer)->adapter);
    RenderSurface* surface = renderer_create_offscreen_surface(renderer, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT);
    require(surface != 0, "offscreen surface");
    CHECK(renderer_surface_width(surface) == TEST_SCENE_WIDTH && renderer_surface_height(surface) == TEST_SCENE_HEIGHT);
    CHECK(renderer_surface_waitable(surface) == 0);

    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 256, 256, 256));
    CHECK(glyph_atlas_init_images(&atlas, &g_arena, 64, 64));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 8192, 64));
    Arena scratch;
    arena_init(&scratch, arena_push(&g_arena, MB(2), 64), MB(2), "scratch");
    u32 pixel_count = TEST_SCENE_WIDTH * TEST_SCENE_HEIGHT;
    u32* gpu = ARENA_PUSH_ARRAY(&g_arena, u32, pixel_count);
    u32* cpu = ARENA_PUSH_ARRAY(&g_arena, u32, pixel_count);
    require(gpu && cpu, "pixel memory");

    // Frame 1: the whole atlas is uploaded.
    glyph_atlas_begin_frame(&atlas);
    test_scene_basic(&list, &atlas, &scratch, &g_font);
    CHECK(renderer_draw(renderer, surface, &list, &atlas, TEST_SCENE_CLEAR, 0) == RENDER_OK);
    CHECK(atlas.dirty_x0 >= atlas.dirty_x1);
    CHECK(renderer_read_pixels(renderer, surface, gpu));
    render_cpu(&list, &atlas, cpu, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, TEST_SCENE_CLEAR);
    u32 max_difference = 0;
    u32 differing = count_differences(gpu, cpu, pixel_count, 2, &max_difference);
    printf("WARP vs reference: max channel difference %u, %u pixels over 2\n", max_difference, differing);
    CHECK(differing == 0);
    CHECK(golden_check(JOOBALLIN_GOLDEN_DIR, "basic_scene", gpu, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, 2, 0, &g_arena));

    // Frame 2: new glyphs arrive through a partial (dirty rectangle) upload.
    glyph_atlas_begin_frame(&atlas);
    draw_begin(&list, &atlas, &scratch, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT);
    DrawFont font;
    draw_font_init(&font, &g_font, 0, 31.0f);
    draw_text(&list, &font, 3.5f, 40.0f, STR("ABCDE"), DRAW_RGB(255, 255, 0));
    draw_font_init(&font, &g_font, 0, 17.0f);
    draw_text(&list, &font, 2.75f, 80.0f, STR("edcba"), DRAW_RGB(255, 255, 255));
    CHECK(atlas.dirty_x0 < atlas.dirty_x1);
    CHECK(renderer_draw(renderer, surface, &list, &atlas, DRAW_RGB(0, 0, 0), 0) == RENDER_OK);
    CHECK(renderer_read_pixels(renderer, surface, gpu));
    render_cpu(&list, &atlas, cpu, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, DRAW_RGB(0, 0, 0));
    CHECK(count_differences(gpu, cpu, pixel_count, 2, &max_difference) == 0);

    // Images come from the RGBA page, uploaded through its dirty rectangle.
    CHECK(test_scene_images(&list, &atlas, &scratch));
    RenderSurface* images = renderer_create_offscreen_surface(renderer, TEST_IMAGE_SCENE_WIDTH,
                                                              TEST_IMAGE_SCENE_HEIGHT);
    require(images != 0, "image surface");
    CHECK(renderer_draw(renderer, images, &list, &atlas, TEST_SCENE_CLEAR, 0) == RENDER_OK);
    CHECK(atlas.image_dirty_x0 >= atlas.image_dirty_x1);
    CHECK(renderer_read_pixels(renderer, images, gpu));
    render_cpu(&list, &atlas, cpu, TEST_IMAGE_SCENE_WIDTH, TEST_IMAGE_SCENE_HEIGHT, TEST_SCENE_CLEAR);
    u32 image_pixels = TEST_IMAGE_SCENE_WIDTH * TEST_IMAGE_SCENE_HEIGHT;
    differing = count_differences(gpu, cpu, image_pixels, 2, &max_difference);
    printf("WARP vs reference (images): max channel difference %u, %u pixels over 2\n", max_difference, differing);
    CHECK(differing == 0);
    CHECK(golden_check(JOOBALLIN_GOLDEN_DIR, "image_scene", gpu, TEST_IMAGE_SCENE_WIDTH, TEST_IMAGE_SCENE_HEIGHT, 2,
                       0, &g_arena));
    renderer_destroy_surface(renderer, images);

    // Resizing an offscreen surface keeps it usable.
    CHECK(renderer_resize_surface(renderer, surface, 64, 32) == RENDER_OK);
    CHECK(renderer_surface_width(surface) == 64);
    draw_begin(&list, &atlas, &scratch, 64, 32);
    draw_rect(&list, 0.0f, 0.0f, 32.0f, 32.0f, DRAW_RGB(255, 0, 0));
    CHECK(renderer_draw(renderer, surface, &list, &atlas, DRAW_RGB(0, 0, 255), 0) == RENDER_OK);
    CHECK(renderer_read_pixels(renderer, surface, gpu));
    CHECK(gpu[0] == DRAW_RGB(255, 0, 0) && gpu[63] == DRAW_RGB(0, 0, 255) && gpu[31 * 64 + 31] == DRAW_RGB(255, 0, 0));

    // A draw list larger than the renderer's quad capacity draws what fits.
    DrawList big;
    CHECK(draw_list_init(&big, &g_arena, 10000, 4));
    draw_begin(&big, &atlas, &scratch, 64, 32);
    for (u32 i = 0; i < 10000; ++i) draw_rect(&big, 0.0f, 0.0f, 64.0f, 32.0f, DRAW_RGB(0, i < 8192 ? 255 : 0, 0));
    CHECK(renderer_draw(renderer, surface, &big, &atlas, 0, 0) == RENDER_OK);
    CHECK(renderer_read_pixels(renderer, surface, gpu));
    CHECK(gpu[0] == DRAW_RGB(0, 255, 0));

    // Recovering re-creates the device and surfaces; the atlas is uploaded again.
    CHECK(renderer_recover(renderer));
    glyph_atlas_begin_frame(&atlas);
    test_scene_basic(&list, &atlas, &scratch, &g_font);
    CHECK(renderer_resize_surface(renderer, surface, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT) == RENDER_OK);
    CHECK(renderer_draw(renderer, surface, &list, &atlas, TEST_SCENE_CLEAR, 0) == RENDER_OK);
    CHECK(renderer_read_pixels(renderer, surface, gpu));
    render_cpu(&list, &atlas, cpu, TEST_SCENE_WIDTH, TEST_SCENE_HEIGHT, TEST_SCENE_CLEAR);
    CHECK(count_differences(gpu, cpu, pixel_count, 2, &max_difference) == 0);

    // Mismatched atlas sizes are rejected rather than drawn wrongly.
    GlyphAtlas other;
    CHECK(glyph_atlas_init(&other, &g_arena, 128, 128, 16));
    CHECK(renderer_draw(renderer, surface, &list, &other, 0, 0) == RENDER_FAILED);
    CHECK(glyph_atlas_init(&other, &g_arena, 256, 256, 16));
    CHECK(glyph_atlas_init_images(&other, &g_arena, 32, 32));
    CHECK(renderer_draw(renderer, surface, &list, &other, 0, 0) == RENDER_FAILED);
    CHECK(!renderer_create(&g_arena, 1, 16, 64, 64, 16, 0));
    renderer_destroy(renderer);
    arena_restore(mark);
}

static LRESULT CALLBACK test_plain_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(window, message, wparam, lparam);
}

static void test_window_surfaces(void) {
    ArenaMark mark = arena_mark(&g_arena);
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = test_plain_window_proc;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = L"JooballinTestWindow";
    RegisterClassExW(&wc);
    HWND windows[4];
    for (u32 i = 0; i < 4; ++i) {
        windows[i] = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200, 0, 0,
                                     wc.hInstance, 0);
        require(windows[i] != 0, "test window");
    }
    Renderer* renderer = renderer_create(&g_arena, 1, 1024, 64, 64, 0, 0);
    require(renderer != 0, "WARP device");
    GlyphAtlas atlas;
    CHECK(glyph_atlas_init(&atlas, &g_arena, 64, 64, 16));
    DrawList list;
    CHECK(draw_list_init(&list, &g_arena, 16, 4));

    // Several windows (the main window and floating panels) share one device.
    RenderSurface* surfaces[4];
    for (u32 i = 0; i < 4; ++i) {
        surfaces[i] = renderer_create_window_surface(renderer, windows[i], 300, 200);
        CHECK(surfaces[i] != 0);
    }
    CHECK(renderer_surface_waitable(surfaces[0]) != 0);
    for (u32 frame = 0; frame < 3; ++frame) {
        for (u32 i = 0; i < 4; ++i) {
            if (!surfaces[i]) continue;
            glyph_atlas_begin_frame(&atlas);
            draw_begin(&list, &atlas, &g_arena, 300, 200);
            draw_rect(&list, 10.0f, 10.0f, 100.0f, 50.0f, DRAW_RGB(200, 100, 0));
            HANDLE waitable = (HANDLE)renderer_surface_waitable(surfaces[i]);
            if (waitable) WaitForSingleObject(waitable, 100);
            RenderResult result = renderer_draw(renderer, surfaces[i], &list, &atlas, DRAW_RGB(0, 0, 0), 0);
            CHECK(result == RENDER_OK || result == RENDER_OCCLUDED);
        }
    }
    CHECK(renderer_resize_surface(renderer, surfaces[1], 640, 480) == RENDER_OK);
    CHECK(renderer_surface_width(surfaces[1]) == 640 && renderer_surface_height(surfaces[1]) == 480);
    CHECK(renderer_resize_surface(renderer, surfaces[1], 0, 0) == RENDER_OK); // minimized: kept at 1 x 1
    CHECK(renderer_surface_width(surfaces[1]) == 1);

    // Destroyed surfaces free their slot; the table has a fixed size.
    renderer_destroy_surface(renderer, surfaces[2]);
    RenderSurface* again = renderer_create_window_surface(renderer, windows[2], 300, 200);
    CHECK(again == surfaces[2]);
    u32 offscreen = 0;
    while (renderer_create_offscreen_surface(renderer, 8, 8)) ++offscreen;
    CHECK(offscreen == RENDER_MAX_SURFACES - 4);
    CHECK(!renderer_create_window_surface(renderer, 0, 10, 10));
    CHECK(!renderer_create_offscreen_surface(renderer, 0, 10));

    // Window surfaces survive device recovery.
    CHECK(renderer_recover(renderer));
    draw_begin(&list, &atlas, &g_arena, 300, 200);
    RenderResult result = renderer_draw(renderer, surfaces[0], &list, &atlas, 0, 0);
    CHECK(result == RENDER_OK || result == RENDER_OCCLUDED);

    renderer_destroy(renderer);
    for (u32 i = 0; i < 4; ++i) DestroyWindow(windows[i]);
    pump_messages();
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// The application

// Draws every window that needs it (the main one always).
static void render_shell(void) {
    win32_window_render(&g_app.window);
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        if (g_app.floats[i].hwnd && g_app.floats[i].dirty) win32_window_render(&g_app.floats[i]);
    }
    pump_messages();
}

static b32 shell_any_dirty(void) {
    for (u32 i = 0; i < DOCK_MAX_WINDOWS; ++i) {
        Win32Window* w = app_window(i);
        if (w->hwnd && w->dirty && !w->occluded) return 1;
    }
    return 0;
}

// Renders until the UI settles and posted commands ran.
static void settle_shell(void) {
    for (u32 i = 0; i < 16; ++i) {
        render_shell();
        if (!shell_any_dirty()) break;
    }
}

static void set_key_down(int vk, b32 down) {
    BYTE state[256];
    GetKeyboardState(state);
    state[vk] = down ? 0x80 : 0;
    SetKeyboardState(state);
}

static LPARAM client_lparam(s32 x, s32 y) {
    return MAKELPARAM((WORD)(s16)x, (WORD)(s16)y);
}

static LPARAM screen_lparam(s32 x, s32 y) {
    POINT pt = { x, y };
    ClientToScreen(g_app.window.hwnd, &pt);
    return MAKELPARAM((WORD)(s16)pt.x, (WORD)(s16)pt.y);
}

static void shell_click(s32 x, s32 y) {
    HWND hwnd = g_app.window.hwnd;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(x, y));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam(x, y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(x, y));
    settle_shell();
}

static void shell_key(WPARAM vk) {
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, vk, 0);
    settle_shell();
}

// Tab (Shift+Tab) with Ctrl held down. Peeking at the message queue can sync
// the key state with the real keyboard, where Ctrl is up, so Ctrl is set
// down again before each press.
static void shell_held_ctrl_tab(b32 shift) {
    set_key_down(VK_CONTROL, 1);
    set_key_down(VK_SHIFT, shift);
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, VK_TAB, 0);
    set_key_down(VK_SHIFT, 0);
    settle_shell();
}

// Center of item `index` of popup `level` as last drawn.
static void shell_popup_item(u32 level, const u32* heights, u32 index, s32* x, s32* y) {
    const UiPopup* popup = &g_app.window.viewport.popups[level];
    f32 top = popup->rect.y0 + g_app.ui.m.popup_padding;
    for (u32 i = 0; i < index; ++i) top += (f32)heights[i];
    *x = (s32)(0.5f * (popup->rect.x0 + popup->rect.x1));
    *y = (s32)(top + 0.5f * (f32)heights[index]);
}

// ---------------------------------------------------------------------------
// The application with a solution

static b32 shell_write_file(const wchar_t* dir, const wchar_t* name, const char* text) {
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\%ls", dir, name);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    BOOL ok = WriteFile(file, text, (DWORD)strlen(text), &written, 0);
    CloseHandle(file);
    return ok && written == strlen(text);
}

// Pumps messages until the solution load ends and its file icons are in place
// (or 20 seconds pass). The icons come after the solution shows, from the
// shell, which uses the heap: frames measured later must not see that.
// Waits until the newest save of the open tabs is written (session.h).
static b32 shell_wait_session_saved(void) {
    for (u32 i = 0; i < 500; ++i) {
        pump_messages();
        if (!g_app.session_ready || session_worker_saved(&g_app.session, g_app.session_save)) return 1;
        Sleep(10);
    }
    return 0;
}

// Waits until the tabs of the solution opened last came back.
static b32 shell_wait_session_restored(void) {
    for (u32 i = 0; i < 500; ++i) {
        pump_messages();
        if (!g_app.session_wanted && !g_app.session_request) {
            settle_shell();
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static b32 shell_wait_workspace(void) {
    for (u32 i = 0; i < 2000; ++i) {
        pump_messages();
        if (!g_app.workspace.thread_running && g_app.workspace.state != WORKSPACE_LOADING &&
            !atomic_load_u32(&g_app.icons.busy)) {
            settle_shell();
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static u32 shell_find_node(const char* label) {
    Tree* tree = &g_app.workspace.tree;
    for (u32 i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].label == str_cstr(label)) return i;
    }
    return INVALID_INDEX;
}

// The kind of the active document's panel (welcome, details or a file).
static u32 shell_active_kind(void) {
    u32 panel = g_app.dock.active_document;
    return dock_panel_used(&g_app.dock, panel) ? g_app.dock.panel_kind[panel] : INVALID_INDEX;
}

// The content rectangle of the group showing `panel`.
static UiRect shell_panel_rect(u32 panel) {
    return ui_dock_content(&g_app.ui, &g_app.ui_dock, g_app.dock.panel_node[panel]);
}

// The x of the middle of the first quarter of tab `index` of `panel`'s group.
static s32 shell_tab_x(u32 panel, u32 index) {
    const Dock* d = &g_app.dock;
    const UiMetrics* m = &g_app.ui.m;
    u32 node = d->panel_node[panel];
    f32 close_w = m->tab_height - MAX(app_round(2.0f * m->scale), 1.0f);
    f32 x = d->node_rect[node].x0;
    u32 panels[32];
    u32 count = dock_tabs(d, node, panels, 32);
    for (u32 i = 0; i < count; ++i) {
        UiDockPanel info;
        memset(&info, 0, sizeof(info));
        app_dock_panel_info(0, panels[i], &info);
        f32 w = m->padding + ui_text_width(&g_app.ui, UI_FONT_UI, info.label) + close_w;
        if (info.icon.width) w += m->icon_size + app_round(4.0f * m->scale);
        if (info.flags & UI_TAB_DIRTY) w += ui_text_width(&g_app.ui, UI_FONT_UI, STR("*"));
        w = app_round(MAX(w, app_round(64.0f * m->scale)));
        if (i == index) return (s32)(x + w * 0.25f);
        x += w;
    }
    return (s32)x;
}

static s32 shell_tab_y(u32 panel) {
    return (s32)(g_app.dock.node_rect[g_app.dock.panel_node[panel]].y0 + g_app.ui.m.tab_height * 0.5f);
}

// The tab menu's items: Close, Close Tabs to the Left, Close Tabs to the
// Right | New Vertical, New Horizontal Document Group | Auto Hide | Open
// Containing Folder in File Explorer, in Terminal.
enum ShellTabMenuItem {
    SHELL_TAB_CLOSE = 0,
    SHELL_TAB_CLOSE_LEFT = 1,
    SHELL_TAB_CLOSE_RIGHT = 2,
    SHELL_TAB_AUTO_HIDE = 7,
};

// Clicks item `index` of the open tab menu.
static void shell_tab_menu_click(u32 index) {
    const UiMetrics* m = &g_app.ui.m;
    u32 item = (u32)m->popup_item_height;
    u32 sep = (u32)m->separator_height;
    const u32 heights[] = { item, item, item, sep, item, item, sep, item, sep, item, item };
    s32 x = 0;
    s32 y = 0;
    shell_popup_item(0, heights, index, &x, &y);
    shell_click(x, y);
}

// Right clicks `panel`'s tab (its menu opens) and chooses item `index`.
static void shell_tab_command(u32 panel, u32 index) {
    HWND hwnd = g_app.window.hwnd;
    s32 x = shell_tab_x(panel, dock_tab_index(&g_app.dock, panel));
    s32 y = shell_tab_y(panel);
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(x, y));
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam(x, y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam(x, y));
    settle_shell();
    CHECK(g_app.window.viewport.popup_count == 1 && g_app.context_panel == panel);
    shell_tab_menu_click(index);
}

// Scrolls a tree row into view and returns its center in the window (the
// tree is under the view's toolbar).
static void shell_tree_row(u32 row, s32* x, s32* y) {
    AppExplorerView* view = &g_app.explorers[0];
    view->tree.reveal = row;
    g_app.window.dirty = 1;
    settle_shell();
    const UiMetrics* m = &g_app.ui.m;
    UiRect r = shell_panel_rect(dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0));
    r.y0 += app_explorer_bar_height(m);
    *x = (s32)(r.x0 + m->padding + 4.0f * m->indent);
    *y = (s32)(r.y0 + ((f32)row + 0.5f) * m->row_height - floorf(view->tree.scroll));
}

// The center of what the main window last drew under `id`.
static b32 shell_hit_id(UiId id, s32* x, s32* y) {
    const UiViewport* vp = &g_app.window.viewport;
    const UiHitList* list = &vp->hits[vp->hit_current];
    for (u32 i = 0; i < list->count; ++i) {
        if (list->ids[i] != id) continue;
        *x = (s32)(0.5f * (list->rects[i].x0 + list->rects[i].x1));
        *y = (s32)(0.5f * (list->rects[i].y0 + list->rects[i].y1));
        return 1;
    }
    return 0;
}

static char g_cell[1024];


static b32 shell_read_file(const wchar_t* dir, const wchar_t* name, char* out, u32 capacity) {
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\%ls", dir, name);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD read = 0;
    BOOL ok = ReadFile(file, out, capacity - 1, &read, 0);
    CloseHandle(file);
    out[ok ? read : 0] = 0;
    return ok;
}

static void shell_type(const char* text) {
    for (const char* c = text; *c; ++c) SendMessageW(g_app.window.hwnd, WM_CHAR, (WPARAM)(u8)*c, 0);
    settle_shell();
}

// Pumps until `finder` has at least `count` results and is done searching.
static b32 shell_wait_results(const Finder* finder, u32 count) {
    for (u32 i = 0; i < 1000; ++i) {
        pump_messages();
        g_app.window.dirty = 1;
        settle_shell();
        if (finder->count >= count && !finder->searching) return 1;
        Sleep(10);
    }
    return 0;
}

static b32 shell_wait_finder(u32 count) {
    return shell_wait_results(&g_app.finder, count);
}

// Pumps messages until no Toggle Header/Source request waits and `documents`
// are open (or 5 seconds pass).
static b32 shell_wait_counterpart(u32 documents) {
    for (u32 i = 0; i < 5000; ++i) {
        pump_messages();
        settle_shell();
        if (!g_app.counterpart_request && app_document_count() == documents) return 1;
        Sleep(1);
    }
    return 0;
}

// Waits until Go To Definition's answer was taken: the completion worker
// posts APP_WM_DEFINITION when it is there (nothing polls for it).
static b32 shell_wait_definition(void) {
    for (u32 i = 0; i < 5000; ++i) {
        pump_messages();
        settle_shell();
        if (!g_app.definition_seq) return 1;
        Sleep(1);
    }
    return 0;
}

static u32 shell_panels_of_kind(u32 kind) {
    u32 count = 0;
    for (u32 p = 0; p < g_app.dock.panel_count; ++p) {
        if (dock_panel_used(&g_app.dock, p) && g_app.dock.panel_kind[p] == kind) ++count;
    }
    return count;
}

// Whether the terminal's screen or scrollback shows `text` (lines that
// wrapped count as one).
static b32 shell_terminal_shows(const char* text) {
    const TerminalScreen* s = &g_app.terminal_screen;
    static char line[8192];
    u32 n = 0;
    u32 total = terminal_scrollback_count(s) + s->rows;
    for (u32 i = 0; i < total; ++i) {
        u8 flags = 0;
        if (!terminal_line(s, i, &flags)) break;
        n += terminal_line_text(s, i, 0, s->columns, line + n, (u32)sizeof(line) - n);
        if ((flags & TERMINAL_LINE_WRAPPED) && n + 4 * s->columns < sizeof(line)) continue;
        if (str_find(str_make(line, n), str_cstr(text), 0) != INVALID_INDEX) return 1;
        n = 0;
    }
    return 0;
}

// Pumps messages until the terminal shows `text` (or 15 seconds pass).
static b32 shell_wait_terminal(const char* text) {
    for (u32 i = 0; i < 1500; ++i) {
        pump_messages();
        settle_shell();
        if (shell_terminal_shows(text)) return 1;
        Sleep(10);
    }
    return 0;
}

static void test_shell_solution(void) {
    Win32Window* w = &g_app.window;
    HWND hwnd = w->hwnd;
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_app_solution_%llu", (unsigned long long)platform_ticks());
    wcscat_s(dir, MAX_PATH, name);
    require(CreateDirectoryW(dir, 0) != 0, "solution directory");
    static char project[64 * 1024];
    u32 length = (u32)snprintf(project, sizeof(project), "<Project><ItemGroup>");
    for (u32 i = 0; i < 300; ++i) {
        length += (u32)snprintf(project + length, sizeof(project) - length, "<ClCompile Include=\"src\\file_%03u.cpp\" />", i);
    }
    length += (u32)snprintf(project + length, sizeof(project) - length,
                            "<ClInclude Include=\"Widget.h\" /><None Include=\"notes.txt\" /><Image Include=\"logo.png\" />"
                            "</ItemGroup></Project>");
    CHECK(shell_write_file(dir, L"Game.vcxproj", project));
    CHECK(shell_write_file(dir, L"Game.slnx", "<Solution><Project Path=\"Game.vcxproj\" /></Solution>"));
    CHECK(shell_write_file(dir, L"Widget.h", "#pragma once\nstruct Widget {\n    int width;\n};\n"));
    // Next to the header but not in the project: Toggle Header/Source finds it on disk.
    CHECK(shell_write_file(dir, L"Widget.cpp", "#include \"Widget.h\"\n"));
    CHECK(shell_write_file(dir, L"notes.txt", "notes\n"));
    CHECK(shell_write_file(dir, L"logo.png", "not really a png"));
    // The one project source file that exists, for Rename.
    wchar_t src_dir[MAX_PATH];
    swprintf(src_dir, MAX_PATH, L"%ls\\src", dir);
    require(CreateDirectoryW(src_dir, 0) != 0, "src directory");
    CHECK(shell_write_file(dir, L"src\\file_000.cpp", "int rename_me = 0;\nint twice() { return rename_me + rename_me; }\n"));
    wchar_t sln[MAX_PATH];
    swprintf(sln, MAX_PATH, L"%ls\\Game.slnx", dir);

    printf("shell: load a solution\n");
    app_open_path(sln);
    CHECK(g_app.workspace.state == WORKSPACE_LOADING);
    settle_shell();
    require(shell_wait_workspace(), "solution load");
    Workspace* ws = &g_app.workspace;
    CHECK(workspace_ready(ws) && ws->tree.count > 300);
    AppExplorerView* view = &g_app.explorers[0];
    CHECK(ws->explorer.row_count >= 2 && view->tree.selected == 0 && view->selected_node == 0);
    CHECK(g_app.recent.count >= 1 && str_find(recent_get(&g_app.recent, 0), STR("Game.slnx"), 0) != INVALID_INDEX);
    CHECK(GetFileAttributesW(g_app.recent_file) != INVALID_FILE_ATTRIBUTES);
    char status[512];
    workspace_status(ws, status, sizeof(status));
    CHECK(strncmp(status, "1 of 1 projects loaded", 22) == 0);
    // The solution's details show (in place of the welcome page) until
    // something else is selected.
    CHECK(shell_active_kind() == APP_PANEL_DETAILS && g_app.details_node == 0);
    CHECK(dock_find(&g_app.dock, APP_PANEL_WELCOME, 0) == INVALID_INDEX);
    CHECK(str_find(str_make(g_app.details, g_app.details_length), STR("Kind: Solution"), 0) != INVALID_INDEX);
    CHECK(!g_app.overflowed);
    // The file icons arrived on their own (no input) and the window drew them:
    // every file type of the solution has an icon, nothing waits to be drawn.
    CHECK(!atomic_load_u32(&g_app.icons.busy) && !shell_any_dirty());
    const char* const types[] = { "file_000.cpp", "Widget.h", "notes.txt", "logo.png" };
    for (u32 i = 0; i < ARRAY_COUNT(types); ++i) {
        u32 node = shell_find_node(types[i]);
        CHECK(node != INVALID_INDEX);
        u32 slot = node != INVALID_INDEX ? app_node_icon(node, 0) : INVALID_INDEX;
        CHECK(slot != INVALID_INDEX && slot < g_app.icons.slot_count);
    }

    printf("shell: explorer keyboard\n");
    // The explorer has the focus: Down selects the project (the solution's
    // only child), Up the solution again and shows its details, End the
    // project, Right expands it.
    shell_key(VK_DOWN);
    CHECK(view->tree.selected == 1 && ws->tree.nodes[g_app.selected_node].kind == NODE_PROJECT);
    shell_key(VK_UP);
    CHECK(view->tree.selected == 0 && ws->tree.nodes[g_app.selected_node].kind == NODE_SOLUTION);
    CHECK(str_find(str_make(g_app.details, g_app.details_length), STR("Kind: Solution"), 0) != INVALID_INDEX);
    shell_key(VK_END);
    CHECK(view->tree.selected == ws->explorer.row_count - 1 && ws->tree.nodes[g_app.selected_node].kind == NODE_PROJECT);
    // A project opens its project file as text, like a file; the keys stay
    // in the explorer.
    u32 project_node = g_app.selected_node;
    CHECK(shell_active_kind() == APP_PANEL_DOCUMENT && app_document_count() == 1);
    AppDocument* project_doc = app_active_document();
    CHECK(project_doc && project_doc->node == project_node &&
          str_ends_with_nocase(str_cstr(project_doc->path), STR("\\Game.vcxproj")));
    CHECK(project_doc && editor_text(&project_doc->editor) == str_make(project, length));
    CHECK(ui_has_focus(&g_app.ui, app_explorer_id(0)));
    u32 rows = ws->explorer.row_count;
    if (!explorer_is_expanded(&ws->explorer, g_app.selected_node)) {
        shell_key(VK_RIGHT);
        CHECK(ws->explorer.row_count > rows);
    }
    if (project_doc) app_request_close_panel(project_doc->panel);
    settle_shell();
    CHECK(app_document_count() == 0);

    printf("shell: open a file from the tree\n");
    app_execute(APP_CMD_EXPAND_ALL);
    settle_shell();
    CHECK(ws->explorer.row_count == ws->tree.count);
    u32 header = shell_find_node("Widget.h");
    require(header != INVALID_INDEX, "Widget.h node");
    s32 rx, ry;
    shell_tree_row(explorer_row(&ws->explorer, header), &rx, &ry);
    shell_click(rx, ry);
    CHECK(g_app.selected_node == header && app_document_count() == 1 && shell_active_kind() == APP_PANEL_DOCUMENT);
    AppDocument* doc = app_active_document();
    CHECK(doc && doc->node == header && doc->editor.line_count == 5);
    CHECK(doc && editor_text(&doc->editor) == STR("#pragma once\nstruct Widget {\n    int width;\n};\n"));
    // Selecting it again keeps the one tab.
    shell_click(rx, ry);
    CHECK(app_document_count() == 1);
    // Alt+O (Toggle Header/Source) opens the source file next to the header:
    // it is not in the solution, so the counterpart finder's thread looks on
    // disk and the UI opens it when the answer comes.
    set_key_down(VK_MENU, 1);
    SendMessageW(hwnd, WM_SYSKEYDOWN, 'O', 0);
    set_key_down(VK_MENU, 0);
    CHECK(shell_wait_counterpart(2));
    AppDocument* source = app_active_document();
    CHECK(app_document_count() == 2 && source && source != doc && source->node == INVALID_INDEX);
    CHECK(source && path_file_name(str_cstr(source->path)) == STR("Widget.cpp"));
    CHECK(source && editor_text(&source->editor) == STR("#include \"Widget.h\"\n"));
    CHECK(source && ui_has_focus(&g_app.ui, app_document_id(source)) && w->viewport.menu_bar_focus < 0);
    // Back: the header is the solution's file in the same folder, which the
    // index's file names give at once, without the disk.
    for (u32 i = 0; i < 5000 && !atomic_load_u32(&g_app.search.stems_ready); ++i) Sleep(1);
    CHECK(atomic_load_u32(&g_app.search.stems_ready));
    set_key_down(VK_MENU, 1);
    SendMessageW(hwnd, WM_SYSKEYDOWN, 'O', 0);
    set_key_down(VK_MENU, 0);
    settle_shell();
    pump_messages();
    settle_shell();
    CHECK(g_app.counterpart_request == 0);
    CHECK(app_document_count() == 2 && app_active_document() == doc);
    CHECK(doc && ui_has_focus(&g_app.ui, app_document_id(doc)));
    if (source) app_close_document(source);
    settle_shell();
    CHECK(app_document_count() == 1);

    printf("shell: go to definition\n");
    // F12 on a member (as in Visual Studio; Alt+G is the Git menu's): the
    // completion worker finds Widget::width in the header, whose tab is
    // open already, and the caret goes to the name.
    const char* use = "#include \"Widget.h\"\nint area(Widget w) { return w.width; }\n";
    const char* error = 0;
    CHECK(app_open_text(STR("C:\\use.cpp"), INVALID_INDEX, str_cstr(use), &error));
    AppDocument* user = app_active_document();
    CHECK(user && user != doc && app_document_count() == 2);
    if (user) {
        u32 at = (u32)(strstr(use, "w.width") - use) + 4;
        editor_set_caret(&user->editor, at, at);
        SendMessageW(hwnd, WM_KEYDOWN, VK_F12, 0);
        // The key becomes the command in the next frame, which the wait builds.
        CHECK(shell_wait_definition());
        CHECK(g_app.last_command == APP_CMD_GO_TO_DEFINITION && w->viewport.menu_bar_open == -1);
        CHECK(app_active_document() == doc && app_document_count() == 2);
        EditorBuffer* e = &doc->editor;
        u32 head = e->carets[e->primary].head;
        CHECK(editor_line_of(e, head) == 2 && head - editor_line_start(e, 2) == 8);
        CHECK(ui_has_focus(&g_app.ui, app_document_id(doc)));
        // The mouse's back button returns to the tab F12 left and its
        // forward button comes back, each with the keyboard focus. Past the
        // end of the tab history nothing changes.
        SendMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(0, XBUTTON1), client_lparam(10, 10));
        SendMessageW(hwnd, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON1), client_lparam(10, 10));
        settle_shell();
        CHECK(g_app.last_command == APP_CMD_NAVIGATE_BACKWARD && app_active_document() == user);
        CHECK(ui_has_focus(&g_app.ui, app_document_id(user)) && app_document_count() == 2);
        SendMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(0, XBUTTON2), client_lparam(10, 10));
        SendMessageW(hwnd, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), client_lparam(10, 10));
        settle_shell();
        CHECK(g_app.last_command == APP_CMD_NAVIGATE_FORWARD && app_active_document() == doc);
        CHECK(ui_has_focus(&g_app.ui, app_document_id(doc)));
        SendMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(0, XBUTTON2), client_lparam(10, 10));
        SendMessageW(hwnd, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), client_lparam(10, 10));
        settle_shell();
        CHECK(app_active_document() == doc && app_document_count() == 2);
        // Mice whose drivers send WM_APPCOMMAND go back the same way.
        SendMessageW(hwnd, WM_APPCOMMAND, (WPARAM)hwnd, MAKELPARAM(0, APPCOMMAND_BROWSER_BACKWARD | FAPPCOMMAND_MOUSE));
        settle_shell();
        CHECK(app_active_document() == user);
        // Ctrl+Tab goes to the document used before, with the keyboard
        // focus, and a second Ctrl+Tab comes back, as in Visual Studio.
        set_key_down(VK_CONTROL, 1);
        SendMessageW(hwnd, WM_KEYDOWN, VK_TAB, 0);
        set_key_down(VK_CONTROL, 0);
        SendMessageW(hwnd, WM_KEYUP, VK_CONTROL, 0);
        settle_shell();
        CHECK(g_app.last_command == APP_CMD_NEXT_DOCUMENT && app_active_document() == doc);
        CHECK(ui_has_focus(&g_app.ui, app_document_id(doc)) && !g_app.dock.recent_cycling);
        set_key_down(VK_CONTROL, 1);
        SendMessageW(hwnd, WM_KEYDOWN, VK_TAB, 0);
        set_key_down(VK_CONTROL, 0);
        SendMessageW(hwnd, WM_KEYUP, VK_CONTROL, 0);
        settle_shell();
        CHECK(app_active_document() == user && ui_has_focus(&g_app.ui, app_document_id(user)));
        // Holding Ctrl, each Tab goes one further back in the order the
        // documents were used (the third is the tab opened before them), and
        // the cycle lasts until Ctrl is released.
        CHECK(g_app.dock.recent_count >= 3);
        u32 third = g_app.dock.recent[2];
        shell_held_ctrl_tab(0);
        CHECK(app_active_document() == doc && g_app.dock.recent_cycling);
        shell_held_ctrl_tab(0);
        CHECK(g_app.dock.active_document == third && g_app.dock.recent_cycling);
        shell_held_ctrl_tab(1);
        CHECK(g_app.last_command == APP_CMD_PREVIOUS_DOCUMENT && app_active_document() == doc);
        CHECK(g_app.dock.recent_cycling);
        set_key_down(VK_CONTROL, 0);
        SendMessageW(hwnd, WM_KEYUP, VK_CONTROL, 0);
        settle_shell();
        CHECK(!g_app.dock.recent_cycling && app_active_document() == doc && app_document_count() == 2);
        CHECK(g_app.dock.recent[0] == doc->panel && g_app.dock.recent[1] == user->panel);
        // Where there is nothing to go to, nothing changes.
        app_activate_panel(user->panel);
        editor_set_caret(&user->editor, 2, 2);   // in "#include"
        app_execute(APP_CMD_GO_TO_DEFINITION);
        CHECK(shell_wait_definition() && app_active_document() == user && app_document_count() == 2);
        app_close_document(user);
        app_activate_panel(doc->panel);
        settle_shell();
    }
    CHECK(app_document_count() == 1 && app_active_document() == doc);
    // A file that is not text shows its details instead.
    u32 logo = shell_find_node("logo.png");
    require(logo != INVALID_INDEX, "logo.png node");
    shell_tree_row(explorer_row(&ws->explorer, logo), &rx, &ry);
    shell_click(rx, ry);
    CHECK(g_app.selected_node == logo && shell_active_kind() == APP_PANEL_DETAILS && app_document_count() == 1);
    CHECK(str_find(str_make(g_app.details, g_app.details_length), STR("Item Type: Image"), 0) != INVALID_INDEX);
    // A listed file that does not exist explains why it is not shown.
    u32 missing = shell_find_node("file_007.cpp");
    require(missing != INVALID_INDEX, "file_007.cpp node");
    shell_tree_row(explorer_row(&ws->explorer, missing), &rx, &ry);
    shell_click(rx, ry);
    CHECK(shell_active_kind() == APP_PANEL_DETAILS && g_app.details_node == missing && g_app.details_error != 0);
    // Clicking the tab shows the document again (Details is the first tab);
    // Ctrl+W closes it.
    const UiMetrics* m = &g_app.ui.m;
    doc = &g_app.documents[0];
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (g_app.documents[i].used) doc = &g_app.documents[i];
    }
    CHECK(dock_tab_index(&g_app.dock, doc->panel) == 1);
    shell_click(shell_tab_x(doc->panel, 1), shell_tab_y(doc->panel));
    CHECK(shell_active_kind() == APP_PANEL_DOCUMENT && app_active_document() == doc);
    CHECK(ui_has_focus(&g_app.ui, app_document_id(doc)));
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(app_document_count() == 0 && shell_active_kind() == APP_PANEL_DETAILS);

    printf("shell: finder\n");
    // Wait for the symbol index so every finder mode has its data.
    for (u32 i = 0; i < 2000; ++i) {
        SearchProgress progress;
        search_progress(&g_app.search, &progress);
        if (progress.state == SEARCH_STATE_READY) break;
        Sleep(10);
    }
    // Alt+Shift+O: Open Any File; typing filters, Enter opens the selection.
    set_key_down(VK_MENU, 1);
    set_key_down(VK_SHIFT, 1);
    SendMessageW(hwnd, WM_SYSKEYDOWN, 'O', 0);
    set_key_down(VK_SHIFT, 0);
    set_key_down(VK_MENU, 0);
    settle_shell();
    CHECK(g_app.finder_open && g_app.finder.mode == SEARCH_FILES && w->viewport.menu_bar_open < 0);
    CHECK(ui_has_focus(&g_app.ui, app_finder_field_id()));
    shell_type("widg");
    CHECK(ui_text_field_string(&g_app.finder_field) == STR("widg"));
    CHECK(shell_wait_finder(1));
    CHECK(finder_cell(&g_app.finder, &g_app.search, 0, 0, g_cell, sizeof(g_cell)) == STR("Widget.h"));
    shell_key(VK_RETURN);
    CHECK(!g_app.finder_open && app_document_count() == 1 && g_app.selected_node == header);
    CHECK(view->tree.selected == explorer_row(&ws->explorer, header));
    // Find in Files: the match is highlighted and scrolled into view.
    app_execute(APP_CMD_FIND_IN_FILES);
    settle_shell();
    CHECK(g_app.finder_open && g_app.finder.mode == SEARCH_FIND_ALL && g_app.finder_field.length == 0);
    shell_type("int width");
    CHECK(shell_wait_finder(1));
    shell_key(VK_RETURN);
    doc = app_active_document();
    // The match is selected: "int width" on line 3.
    CHECK(doc && doc->node == header && doc->editor.carets[0].anchor == 33 && doc->editor.carets[0].head == 42);
    // Find All References from the document's context menu on "Widget".
    UiRect code_rect = shell_panel_rect(doc->panel);
    s32 code_x = (s32)code_rect.x0;
    const DrawFont* code = &g_app.ui.font[UI_FONT_CODE];
    f32 line_h = ceilf(code->line_height);
    f32 gutter = app_round(3.0f * ui_text_width(&g_app.ui, UI_FONT_CODE, STR("0")) + 2.0f * m->padding);
    f32 word_x = (f32)code_x + gutter + m->padding * 0.5f + ui_text_width(&g_app.ui, UI_FONT_CODE, STR("struct Wid"));
    f32 word_y = code_rect.y0 + m->padding * 0.5f + 1.5f * line_h;
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam((s32)word_x, (s32)word_y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam((s32)word_x, (s32)word_y));
    settle_shell();
    char word[64];
    CHECK(app_caret_word(word, sizeof(word)) && strcmp(word, "Widget") == 0 && w->viewport.popup_count == 1);
    // Go To Definition, then Find All References.
    const u32 first_items[] = { (u32)m->popup_item_height, (u32)m->popup_item_height };
    s32 fx, fy;
    shell_popup_item(0, first_items, 1, &fx, &fy);
    shell_click(fx, fy);
    // The results come up in the Find Results panel, docked with the
    // terminal under the documents, and the keyboard goes to them.
    CHECK(!g_app.finder_open);
    u32 results = dock_find(&g_app.dock, APP_PANEL_FIND_RESULTS, 0);
    CHECK(results != INVALID_INDEX && dock_panel_shown(&g_app.dock, results));
    CHECK(dock_panel_window(&g_app.dock, results) == 0);
    UiRect results_rect = shell_panel_rect(results);
    CHECK(results_rect.y0 > code_rect.y0 && results_rect.x0 <= code_rect.x0);
    CHECK(g_app.dock.panel_node[results] == g_app.dock.panel_node[dock_find(&g_app.dock, APP_PANEL_TERMINAL, 0)]);
    CHECK(ui_text_field_string(&g_app.refs_field) == STR("Widget"));
    CHECK(ui_has_focus(&g_app.ui, app_refs_list_id()));
    CHECK(shell_wait_results(&g_app.refs, 1));
    CHECK(g_app.refs.count == 1 && g_app.refs.selected == 0);
    CHECK(finder_cell(&g_app.refs, &g_app.search, 0, 0, g_cell, sizeof(g_cell)) == STR("Widget.h  -  struct"));
    // Enter opens the result with the identifier selected (line 2) and gives
    // the keyboard to the document.
    shell_key(VK_RETURN);
    CHECK(app_active_document() == doc && ui_has_focus(&g_app.ui, app_document_id(doc)));
    CHECK(doc->editor.carets[0].anchor == 20 && doc->editor.carets[0].head == 26);
    // The finder and its searches leave the results alone.
    app_execute(APP_CMD_GOTO_SYMBOL);
    settle_shell();
    CHECK(g_app.finder_open && g_app.finder.mode == SEARCH_SYMBOLS);
    shell_type("widg");
    CHECK(shell_wait_finder(1));
    // Escape closes it and gives the keyboard back to the document.
    shell_key(VK_ESCAPE);
    CHECK(!g_app.finder_open && ui_has_focus(&g_app.ui, app_document_id(doc)));
    CHECK(shell_wait_results(&g_app.refs, 1) && g_app.refs.count == 1);
    // Finding again (Alt+Shift+F) reuses the one panel.
    set_key_down(VK_MENU, 1);
    set_key_down(VK_SHIFT, 1);
    SendMessageW(hwnd, WM_SYSKEYDOWN, 'F', 0);
    set_key_down(VK_SHIFT, 0);
    set_key_down(VK_MENU, 0);
    settle_shell();
    CHECK(shell_panels_of_kind(APP_PANEL_FIND_RESULTS) == 1 && dock_find(&g_app.dock, APP_PANEL_FIND_RESULTS, 0) == results);
    CHECK(ui_text_field_string(&g_app.refs_field) == STR("Widget") && shell_wait_results(&g_app.refs, 1));
    // The Output panel opens where the results are, as another tab.
    app_execute(APP_CMD_SHOW_OUTPUT);
    settle_shell();
    u32 output = dock_find(&g_app.dock, APP_PANEL_OUTPUT, 0);
    CHECK(output != INVALID_INDEX && g_app.dock.panel_node[output] == g_app.dock.panel_node[results]);
    // An identifier typed into the panel is found as it is typed; one that
    // does not occur finds nothing.
    app_execute(APP_CMD_SHOW_FIND_RESULTS);
    settle_shell();
    CHECK(dock_panel_shown(&g_app.dock, results) && ui_has_focus(&g_app.ui, app_refs_field_id()));
    shell_type("Gadget");   // replaces the selected identifier
    CHECK(ui_text_field_string(&g_app.refs_field) == STR("Gadget"));
    CHECK(shell_wait_results(&g_app.refs, 0) && g_app.refs.count == 0);
    app_request_close_panel(output);
    app_request_close_panel(results);
    settle_shell();
    CHECK(dock_find(&g_app.dock, APP_PANEL_FIND_RESULTS, 0) == INVALID_INDEX);
    // A click outside the finder closes it too.
    app_execute(APP_CMD_GOTO_SYMBOL);
    settle_shell();
    CHECK(g_app.finder_open && g_app.finder.mode == SEARCH_SYMBOLS);
    shell_click(5, (s32)w->height - (s32)m->status_height / 2);   // the status bar
    CHECK(!g_app.finder_open);
    app_execute(APP_CMD_CLOSE_TAB);
    settle_shell();
    CHECK(app_document_count() == 0);

    printf("shell: expanded tree frame\n");
    // Every node visible: frames still cost only the visible rows.
    shell_tree_row(ws->explorer.row_count - 1, &rx, &ry);
    CHECK(view->tree.scroll > 0.0f && !g_app.overflowed && g_app.quads < 20000);
    printf("expanded tree: %u rows, frame build %.3f ms (%u quads)\n", ws->explorer.row_count, g_app.build_ms,
           g_app.quads);

    printf("shell: explorer views\n");
    // Another Solution Explorer view starts like the first and then expands
    // on its own.
    app_execute(APP_CMD_NEW_EXPLORER);
    settle_shell();
    u32 second = dock_find(&g_app.dock, APP_PANEL_EXPLORER, 1);
    CHECK(second != INVALID_INDEX && g_app.explorers[1].ready && g_app.explorer_view == 1);
    CHECK(app_view_explorer(1) && app_view_explorer(1)->row_count == ws->explorer.row_count);
    app_execute(APP_CMD_COLLAPSE_ALL);
    settle_shell();
    CHECK(app_view_explorer(1)->row_count < 10 && ws->explorer.row_count == ws->tree.count);
    app_request_close_panel(second);
    settle_shell();
    CHECK(dock_find(&g_app.dock, APP_PANEL_EXPLORER, 1) == INVALID_INDEX && g_app.explorer_view == 0);
    app_execute(APP_CMD_COLLAPSE_ALL);
    settle_shell();
    CHECK(ws->explorer.row_count < 10 && view->tree.selected != INVALID_INDEX);

    printf("shell: track active item\n");
    // Every view's Track Active Item is on unless the settings say otherwise.
    app_track_load();
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) CHECK(g_app.explorers[v].track);
    {
        u32 notes = shell_find_node("notes.txt");
        require(notes != INVALID_INDEX, "notes.txt node");
        u32 game = ws->tree.nodes[header].parent;   // the project (or folder) the header is in
        require(game < ws->tree.count, "Widget.h's parent");
        // Opening a file selects it in the collapsed tree.
        app_select_node(header);
        settle_shell();
        AppDocument* header_doc = app_active_document();
        require(header_doc && header_doc->node == header, "Widget.h tab to track");
        CHECK(explorer_is_expanded(&ws->explorer, game) && view->selected_node == header &&
              view->tree.selected == explorer_row(&ws->explorer, header));
        app_select_node(notes);
        settle_shell();
        AppDocument* notes_doc = app_active_document();
        require(notes_doc && notes_doc->node == notes && notes_doc != header_doc, "notes.txt tab to track");
        // Only a change is followed: collapsing hides the active file.
        app_execute(APP_CMD_COLLAPSE_ALL);
        settle_shell();
        CHECK(explorer_row(&ws->explorer, notes) == INVALID_INDEX && ws->explorer.row_count < 10);
        // Clicking the other file's tab expands its project, selects it and
        // scrolls it into view; the keyboard goes to the document.
        shell_click(shell_tab_x(header_doc->panel, dock_tab_index(&g_app.dock, header_doc->panel)),
                    shell_tab_y(header_doc->panel));
        CHECK(app_active_document() == header_doc && ui_has_focus(&g_app.ui, app_document_id(header_doc)));
        u32 row = explorer_row(&ws->explorer, header);
        CHECK(row != INVALID_INDEX && view->tree.selected == row && view->selected_node == header);
        CHECK(g_app.selected_node == header && explorer_is_expanded(&ws->explorer, game));
        f32 tree_h = shell_panel_rect(dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0)).y1 -
                     shell_panel_rect(dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0)).y0 - app_explorer_bar_height(m);
        f32 row_y = (f32)row * m->row_height - view->tree.scroll;
        CHECK(row_y >= 0.0f && row_y + m->row_height <= tree_h);
        // The button turns it off: switching tabs leaves the tree alone.
        s32 bx, by;
        CHECK(shell_hit_id(app_track_button_id(0), &bx, &by));
        shell_click(bx, by);
        CHECK(!view->track && app_active_document() == header_doc);
        app_execute(APP_CMD_COLLAPSE_ALL);
        settle_shell();
        u32 before = view->selected_node;
        shell_click(shell_tab_x(notes_doc->panel, dock_tab_index(&g_app.dock, notes_doc->panel)),
                    shell_tab_y(notes_doc->panel));
        CHECK(app_active_document() == notes_doc);
        CHECK(explorer_row(&ws->explorer, notes) == INVALID_INDEX && view->selected_node == before);
        // Turning it on follows the active file at once.
        CHECK(shell_hit_id(app_track_button_id(0), &bx, &by));
        shell_click(bx, by);
        CHECK(view->track && view->selected_node == notes &&
              view->tree.selected == explorer_row(&ws->explorer, notes) && view->tree.selected != INVALID_INDEX);
        // The explorer's context menu toggles it too.
        g_app.explorer_view = 0;
        app_execute(APP_CMD_TRACK_ACTIVE);
        CHECK(!view->track);
        // It is kept for the next run (written when the IDE closes, with the
        // layout).
        app_track_save();
        CHECK(GetPrivateProfileIntW(L"Solution Explorer", L"TrackActiveItem1", 1, g_app.recent_file) == 0u);
        app_track_load();
        CHECK(!view->track && g_app.explorers[1].track);
        app_execute(APP_CMD_TRACK_ACTIVE);
        CHECK(view->track);
        app_track_save();
        CHECK(GetPrivateProfileIntW(L"Solution Explorer", L"TrackActiveItem1", 0, g_app.recent_file) == 1u);
        app_close_document(notes_doc);
        app_close_document(header_doc);
        app_execute(APP_CMD_COLLAPSE_ALL);
        settle_shell();
        CHECK(app_document_count() == 0);
    }

    printf("shell: edit and save\n");
    // Editing marks the document; Ctrl+S writes it.
    app_select_node(header);
    settle_shell();
    doc = app_active_document();
    require(doc && doc->node == header, "Widget.h tab");
    ui_set_focus(&g_app.ui, app_document_id(doc));
    editor_set_caret(&doc->editor, 0, 0);
    shell_type("// edited");
    shell_key(VK_RETURN);
    CHECK(editor_dirty(&doc->editor) && app_any_unsaved());
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'S', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(!editor_dirty(&doc->editor) && !g_app.error_open);
    char saved[256];
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) &&
          strcmp(saved, "// edited\n#pragma once\nstruct Widget {\n    int width;\n};\n") == 0);
    // Closing a changed tab asks: Cancel keeps it, Don't Save closes it.
    shell_type("x");
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.prompt_open && g_app.prompt_document == (s32)(doc - g_app.documents) && w->viewport.modal != 0);
    shell_key(VK_ESCAPE);
    CHECK(!g_app.prompt_open && app_document_count() == 1);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    shell_key(VK_LEFT);   // from Cancel to Don't Save
    shell_key(VK_RETURN);
    CHECK(!g_app.prompt_open && app_document_count() == 0);
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) && saved[0] == '/' && !strchr(saved, 'x'));
    // Reloading and rebuilding the index keep the tabs, unsaved changes and
    // all, without asking, and stay on the file being edited: its new node
    // is selected in the explorer and the keys stay in the editor.
    app_select_node(header);
    settle_shell();
    doc = app_active_document();
    require(doc != 0, "Widget.h tab again");
    ui_set_focus(&g_app.ui, app_document_id(doc));
    editor_set_caret(&doc->editor, 0, 0);
    shell_type("y");
    const u32 reloads[] = { APP_CMD_RELOAD, APP_CMD_REBUILD_INDEX };
    for (u32 i = 0; i < ARRAY_COUNT(reloads); ++i) {
        app_execute(reloads[i]);
        settle_shell();
        CHECK(!g_app.prompt_open && w->viewport.modal == 0);
        require(shell_wait_workspace(), "reload with a changed tab");
        CHECK(workspace_ready(ws) && app_document_count() == 1 && app_active_document() == doc);
        CHECK(editor_dirty(&doc->editor) && editor_text(&doc->editor).len && editor_text(&doc->editor).data[0] == 'y');
        CHECK(doc->node < ws->tree.count && ws->tree.nodes[doc->node].label == STR("Widget.h"));
        CHECK(g_app.selected_node == doc->node && view->selected_node == doc->node &&
              explorer_row(&ws->explorer, doc->node) == view->tree.selected);
        CHECK(shell_active_kind() == APP_PANEL_DOCUMENT && ui_has_focus(&g_app.ui, app_document_id(doc)));
    }
    // The tab still knows its node: selecting the file again keeps one tab.
    app_select_node(doc->node);
    settle_shell();
    CHECK(app_document_count() == 1 && app_active_document() == doc);

    printf("shell: live symbols\n");
    // What is typed reaches the symbol index without a save, and so does a
    // file another program changes on disk.
    {
        for (u32 i = 0; i < 2000; ++i) {
            pump_messages();
            SearchProgress progress;
            memset(&progress, 0, sizeof(progress));
            search_progress(&g_app.search, &progress);
            if (progress.state == SEARCH_STATE_READY) break;
            Sleep(10);
        }
        String typed_name = STR("live_typed_symbol");
        CHECK(search_declared_name(&g_app.search, typed_name.data, typed_name.len) == INVALID_INDEX);
        u32 before = editor_text(&doc->editor).len;
        editor_set_caret(&doc->editor, before, before);
        CHECK(editor_insert(&doc->editor, STR("int live_typed_symbol;\n")));
        g_app.window.dirty = 1;
        settle_shell();
        b32 typed = 0;
        for (u32 i = 0; i < 500 && !typed; ++i) {
            pump_messages();
            settle_shell();
            typed = search_declared_name(&g_app.search, typed_name.data, typed_name.len) != INVALID_INDEX;
            if (!typed) Sleep(10);
        }
        CHECK(typed && doc->live_text && editor_dirty(&doc->editor));
        // The folders of the source files are watched once the index is in place.
        CHECK(g_app.source_watch_ready);
        SourceWatcher* watcher = &g_app.source_watch;
        for (u32 i = 0; i < 500; ++i) {
            pump_messages();
            settle_shell();
            if (atomic_load_u32(&watcher->armed) == atomic_load_u32(&watcher->posted)) break;
            Sleep(10);
        }
        CHECK(atomic_load_u32(&watcher->armed) == atomic_load_u32(&watcher->posted));
        CHECK(atomic_load_u32(&watcher->watched) >= 1 && atomic_load_u32(&watcher->unwatched) == 0);
        wchar_t live_src_dir[MAX_PATH];
        swprintf(live_src_dir, MAX_PATH, L"%ls\\src", dir);
        CreateDirectoryW(live_src_dir, 0);
        CHECK(shell_write_file(dir, L"src\\file_007.cpp", "int changed_on_disk = 1;\n"));
        String disk_name = STR("changed_on_disk");
        b32 seen = 0;
        for (u32 i = 0; i < 500 && !seen; ++i) {
            pump_messages();
            seen = search_declared_name(&g_app.search, disk_name.data, disk_name.len) != INVALID_INDEX;
            if (!seen) Sleep(10);
        }
        CHECK(seen && atomic_load_u32(&watcher->changes) >= 1);
        // A file another program holds open exclusively can't be read: its
        // symbols stay until it can be.
        {
            wchar_t locked_path[MAX_PATH];
            swprintf(locked_path, MAX_PATH, L"%ls\\file_007.cpp", live_src_dir);
            HANDLE locked = CreateFileW(locked_path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
            CHECK(locked != INVALID_HANDLE_VALUE);
            if (locked != INVALID_HANDLE_VALUE) {
                const char locked_text[] = "int changed_again = 2;\n";
                DWORD wrote = 0;
                CHECK(WriteFile(locked, locked_text, (DWORD)(sizeof(locked_text) - 1), &wrote, 0));
                for (u32 i = 0; i < 50; ++i) {
                    pump_messages();
                    Sleep(10);
                }
                CHECK(search_declared_name(&g_app.search, disk_name.data, disk_name.len) != INVALID_INDEX);
                CloseHandle(locked);
            }
        }
        // Undoing the edit takes the symbol away again.
        CHECK(editor_undo(&doc->editor) && editor_text(&doc->editor).len == before);
        g_app.window.dirty = 1;
        b32 gone = 0;
        for (u32 i = 0; i < 500 && !gone; ++i) {
            pump_messages();
            settle_shell();
            gone = search_declared_name(&g_app.search, typed_name.data, typed_name.len) == INVALID_INDEX;
            if (!gone) Sleep(10);
        }
        CHECK(gone);
        wchar_t written[MAX_PATH];
        swprintf(written, MAX_PATH, L"%ls\\file_007.cpp", live_src_dir);
        DeleteFileW(written);
        RemoveDirectoryW(live_src_dir);
    }

    printf("shell: project changed on disk\n");
    // Another program adds a file to the project: the solution reloads by
    // itself, keeping the tab and its changes. The IDE stops checking in
    // the background; coming back checks at once.
    watch_set_active(&g_app.watch, 1);
    static char changed_project[64 * 1024];
    memcpy(changed_project, project, length);
    const char* added = "<ItemGroup><ClCompile Include=\"Added.cpp\" /></ItemGroup></Project>";
    u32 tail = length - (u32)strlen("</Project>");
    snprintf(changed_project + tail, sizeof(changed_project) - tail, "%s", added);
    CHECK(shell_write_file(dir, L"Game.vcxproj", changed_project));
    b32 reloaded = 0;
    for (u32 i = 0; i < 1000 && !reloaded; ++i) {
        pump_messages();
        settle_shell();
        reloaded = workspace_ready(ws) && !ws->thread_running && shell_find_node("Added.cpp") != INVALID_INDEX;
        if (!reloaded) Sleep(10);
    }
    CHECK(reloaded && !g_app.error_open);
    CHECK(app_document_count() == 1 && app_active_document() == doc && editor_dirty(&doc->editor));
    CHECK(doc->node < ws->tree.count && ws->tree.nodes[doc->node].label == STR("Widget.h"));
    CHECK(shell_wait_workspace());
    // Putting it back is noticed too.
    CHECK(shell_write_file(dir, L"Game.vcxproj", project));
    reloaded = 0;
    for (u32 i = 0; i < 1000 && !reloaded; ++i) {
        pump_messages();
        settle_shell();
        reloaded = workspace_ready(ws) && !ws->thread_running && shell_find_node("Added.cpp") == INVALID_INDEX;
        if (!reloaded) Sleep(10);
    }
    CHECK(reloaded);
    // A change noticed while a dialog is open waits for it to close.
    app_show_error("Test\n", STR(""));
    settle_shell();
    g_app.watch_pending = 1;
    app_reload_changed();
    CHECK(workspace_ready(ws) && !ws->thread_running && g_app.watch_pending);
    shell_key(VK_RETURN);
    CHECK(!g_app.error_open);
    require(shell_wait_workspace(), "reload after the dialog");
    CHECK(g_app.last_command == APP_CMD_RELOAD_CHANGED && !g_app.watch_pending && workspace_ready(ws));
    CHECK(app_active_document() == doc && editor_dirty(&doc->editor));
    // Ctrl+S saves the kept changes.
    ui_set_focus(&g_app.ui, app_document_id(doc));
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'S', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(!editor_dirty(&doc->editor));
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) && saved[0] == 'y');
    app_request_close_panel(doc->panel);
    settle_shell();
    CHECK(app_document_count() == 0);

    printf("shell: close tabs to the left or right\n");
    // A tab's menu closes the tabs to its right or to its left in its group
    // and shows that tab. A tab with unsaved changes asks first: Cancel keeps
    // it and the tabs after it; Don't Save closes it and goes on with the rest.
    {
        const char* const names[] = { "Widget.h", "notes.txt", "Widget.cpp", "Game.slnx" };
        AppDocument* tabs[ARRAY_COUNT(names)];
        for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
            char path[MAX_PATH * 3];
            snprintf(path, sizeof(path), "%ls\\%s", dir, names[i]);
            error = 0;
            CHECK(app_open_file(str_cstr(path), INVALID_INDEX, &error));
            tabs[i] = app_active_document();
            require(tabs[i] != 0, "a tab to close");
        }
        settle_shell();
        Dock* d = &g_app.dock;
        CHECK(app_document_count() == 4);
        for (u32 i = 1; i < ARRAY_COUNT(names); ++i) {
            CHECK(d->panel_node[tabs[i]->panel] == d->panel_node[tabs[0]->panel]);
            CHECK(dock_tab_index(d, tabs[i - 1]->panel) + 1 == dock_tab_index(d, tabs[i]->panel));
        }
        // The third tab has unsaved changes.
        app_activate_panel(tabs[2]->panel);
        settle_shell();
        ui_set_focus(&g_app.ui, app_document_id(tabs[2]));
        editor_set_caret(&tabs[2]->editor, 0, 0);
        shell_type("z");
        CHECK(editor_dirty(&tabs[2]->editor));
        s32 changed = (s32)(tabs[2] - g_app.documents);
        // Close Tabs to the Right of the second tab asks about the third.
        shell_tab_command(tabs[1]->panel, SHELL_TAB_CLOSE_RIGHT);
        CHECK(g_app.prompt_open && g_app.prompt_document == changed && w->viewport.modal != 0);
        shell_key(VK_ESCAPE);
        CHECK(!g_app.prompt_open && app_document_count() == 4);
        CHECK(tabs[2]->used && tabs[3]->used && editor_dirty(&tabs[2]->editor));
        shell_tab_command(tabs[1]->panel, SHELL_TAB_CLOSE_RIGHT);
        CHECK(g_app.prompt_open && g_app.prompt_document == changed);
        shell_key(VK_LEFT);   // from Cancel to Don't Save
        shell_key(VK_RETURN);
        CHECK(!g_app.prompt_open && app_document_count() == 2);
        CHECK(tabs[0]->used && tabs[1]->used && !tabs[2]->used && !tabs[3]->used);
        CHECK(app_active_document() == tabs[1] && ui_has_focus(&g_app.ui, app_document_id(tabs[1])));
        CHECK(shell_read_file(dir, L"Widget.cpp", saved, sizeof(saved)) && strcmp(saved, "#include \"Widget.h\"\n") == 0);
        // With nothing to its right the item does nothing (the menu stays);
        // Close Tabs to the Left closes the first tab.
        shell_tab_command(tabs[1]->panel, SHELL_TAB_CLOSE_RIGHT);
        CHECK(w->viewport.popup_count == 1 && app_document_count() == 2);
        shell_tab_menu_click(SHELL_TAB_CLOSE_LEFT);
        CHECK(w->viewport.popup_count == 0 && !g_app.prompt_open && app_document_count() == 1);
        CHECK(!tabs[0]->used && tabs[1]->used && app_active_document() == tabs[1]);
        CHECK(dock_tab_index(d, tabs[1]->panel) == 0 && dock_validate(d));
        app_request_close_panel(tabs[1]->panel);
        settle_shell();
        CHECK(app_document_count() == 0);
    }

    printf("shell: tabs kept with the solution\n");
    // The open tabs are kept next to the solution: opening it again opens
    // them again, in the same order, with the one that was active active
    // (and the keyboard in it) and the caret where it was.
    {
        char widget_path[MAX_PATH * 3], notes_path[MAX_PATH * 3];
        snprintf(widget_path, sizeof(widget_path), "%ls\\Widget.h", dir);
        snprintf(notes_path, sizeof(notes_path), "%ls\\notes.txt", dir);
        error = 0;
        CHECK(app_open_file(str_cstr(widget_path), INVALID_INDEX, &error));
        AppDocument* widget = app_active_document();
        require(widget && widget->editor.line_count > 2, "Widget.h tab to keep");
        u32 caret = editor_line_start(&widget->editor, 2) + 3;
        editor_set_caret(&widget->editor, caret, caret);
        CHECK(app_open_file(str_cstr(notes_path), INVALID_INDEX, &error));
        CHECK(app_document_count() == 2 && app_active_document() != widget);
        app_activate_panel(widget->panel);
        settle_shell();
        CHECK(shell_wait_session_saved());
        wchar_t list[MAX_PATH];
        swprintf(list, MAX_PATH, L"%ls\\.jooballin\\Game.slnx.tabs", dir);
        CHECK(GetFileAttributesW(list) != INVALID_FILE_ATTRIBUTES);
        app_open_path(sln);
        CHECK(app_document_count() == 0);
        require(shell_wait_workspace(), "solution load with tabs");
        CHECK(shell_wait_session_restored());
        CHECK(app_document_count() == 2 && !g_app.error_open);
        AppDocument* active = app_active_document();
        CHECK(active && str_ends_with_nocase(str_cstr(active->path), STR("\\Widget.h")));
        CHECK(active && active->editor.carets[active->editor.primary].head == caret);
        CHECK(active && ui_has_focus(&g_app.ui, app_document_id(active)));
        AppDocument* notes = 0;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            AppDocument* d = &g_app.documents[i];
            if (d->used && d != active) notes = d;
        }
        CHECK(notes && str_ends_with_nocase(str_cstr(notes->path), STR("\\notes.txt")));
        CHECK(active && notes && dock_tab_index(&g_app.dock, active->panel) < dock_tab_index(&g_app.dock, notes->panel));
        // Reloading keeps the tabs as they are; nothing is opened twice.
        app_execute(APP_CMD_RELOAD);
        require(shell_wait_workspace(), "reload with kept tabs");
        CHECK(app_document_count() == 2 && app_active_document() == active);
        // Closing a tab is kept too, and closing every tab removes the list.
        if (notes) app_request_close_panel(notes->panel);
        settle_shell();
        CHECK(shell_wait_session_saved());
        app_open_path(sln);
        require(shell_wait_workspace(), "solution load with one tab");
        CHECK(shell_wait_session_restored());
        CHECK(app_document_count() == 1);
        active = app_active_document();
        if (active) app_request_close_panel(active->panel);
        settle_shell();
        CHECK(app_document_count() == 0 && shell_wait_session_saved());
        CHECK(GetFileAttributesW(list) == INVALID_FILE_ATTRIBUTES);
    }

    printf("shell: rename\n");
    // Alt+Shift+R on an identifier renames it in the open document (as one
    // undo step) and in the solution's files that are not open (on disk).
    for (u32 i = 0; i < 2000; ++i) {
        SearchProgress progress;
        memset(&progress, 0, sizeof(progress));
        search_progress(&g_app.search, &progress);
        if (progress.state == SEARCH_STATE_READY) break;
        Sleep(10);
    }
    {
        const char* rename_source = "int x = rename_me;\n";
        const char* rename_error = 0;
        CHECK(app_open_text(STR("C:\\rename_use.cpp"), INVALID_INDEX, str_cstr(rename_source), &rename_error));
        AppDocument* renaming = app_active_document();
        CHECK(renaming != 0);
        if (renaming) {
            ui_set_focus(&g_app.ui, app_document_id(renaming));
            editor_set_caret(&renaming->editor, 10, 10);   // in "rename_me"
            // Visual Studio's Ctrl+R, Ctrl+R opens it too; one Ctrl+R does not.
            set_key_down(VK_CONTROL, 1);
            SendMessageW(hwnd, WM_KEYDOWN, 'R', 0);
            settle_shell();
            CHECK(!g_app.rename_open && g_app.rename_chord);
            SendMessageW(hwnd, WM_KEYDOWN, 'R', 0);
            set_key_down(VK_CONTROL, 0);
            settle_shell();
            CHECK(g_app.rename_open && g_app.rename_doc == renaming && !g_app.rename_chord);
            app_close_rename();
            settle_shell();
            ui_set_focus(&g_app.ui, app_document_id(renaming));
            set_key_down(VK_MENU, 1);
            set_key_down(VK_SHIFT, 1);
            SendMessageW(hwnd, WM_SYSKEYDOWN, 'R', 0);
            set_key_down(VK_SHIFT, 0);
            set_key_down(VK_MENU, 0);
            settle_shell();
            CHECK(g_app.last_command == APP_CMD_RENAME && g_app.rename_open && g_app.rename_doc == renaming);
            CHECK(ui_has_focus(&g_app.ui, app_rename_field_id()));
            CHECK(ui_text_field_string(&g_app.rename_field) == STR("rename_me"));
            // The Find Results panel shows the references that will change.
            CHECK(ui_text_field_string(&g_app.refs_field) == STR("rename_me"));
            CHECK(shell_wait_results(&g_app.refs, 3) && g_app.refs.count == 3);
            // A name that is not an identifier is refused and the bar stays.
            shell_type("2bad");
            shell_key(VK_RETURN);
            CHECK(g_app.rename_open && g_app.rename_problem != 0 && editor_text(&renaming->editor) == str_cstr(rename_source));
            set_key_down(VK_CONTROL, 1);
            SendMessageW(hwnd, WM_KEYDOWN, 'A', 0);
            set_key_down(VK_CONTROL, 0);
            settle_shell();
            shell_type("renamed");
            shell_key(VK_RETURN);
            CHECK(!g_app.rename_open && ui_has_focus(&g_app.ui, app_document_id(renaming)));
            CHECK(editor_text(&renaming->editor) == STR("int x = renamed;\n") && editor_dirty(&renaming->editor));
            // The file that is not open is rewritten on the renamer's thread.
            for (u32 i = 0; i < 1000; ++i) {
                pump_messages();
                settle_shell();
                if (g_app.rename_report.job && !g_app.rename_report.running &&
                    g_app.rename_reported == g_app.rename_report.job) {
                    break;
                }
                Sleep(10);
            }
            CHECK(!g_app.rename_report.running && g_app.rename_report.files_renamed == 1);
            CHECK(g_app.rename_report.references == 3 && g_app.rename_report.files_failed == 0 && !g_app.error_open);
            char renamed[256];
            CHECK(shell_read_file(dir, L"src\\file_000.cpp", renamed, sizeof(renamed)) &&
                  strcmp(renamed, "int renamed = 0;\nint twice() { return renamed + renamed; }\n") == 0);
            char status_text[128];
            CHECK(app_rename_status(status_text, sizeof(status_text)) > 0 &&
                  strcmp(status_text, "Renamed 4 references in 2 files") == 0);
            // One undo step puts the document back.
            CHECK(editor_undo(&renaming->editor) && editor_text(&renaming->editor) == str_cstr(rename_source));
            app_close_document(renaming);
            settle_shell();
        }
    }

    printf("shell: failed load\n");
    // A solution that cannot be loaded says so in a dialog.
    app_open_path(L"C:\\definitely\\missing\\Nothing.slnx");
    require(shell_wait_workspace(), "failed load");
    CHECK(ws->state == WORKSPACE_FAILED && g_app.error_open && w->viewport.modal != 0);
    shell_key(VK_RETURN);
    CHECK(!g_app.error_open);

    printf("shell: recent solution\n");
    // File > Open Recent reopens it.
    app_execute(APP_CMD_RECENT_BASE);
    require(shell_wait_workspace(), "recent load");
    CHECK(workspace_ready(ws) && ws->tree.count > 300);
    app_execute(APP_CMD_CLOSE_SOLUTION);
    settle_shell();
    CHECK(ws->state == WORKSPACE_EMPTY && app_edit_document() == &g_app.welcome);

    printf("shell: terminal\n");
    // The terminal (a stand-in shell, see fake_shell) started again in the
    // solution's folder when the solution loaded, since nothing had been
    // typed into it; closing the solution left it there.
    UiId focus = g_app.ui.focus;
    char folder[64];
    snprintf(folder, sizeof(folder), "%ls", name);
    CHECK(g_app.terminal_ready && shell_wait_terminal(folder));
    // Ctrl+` gives it the keyboard; what is typed reaches the shell.
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_OEM_3, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.last_command == APP_CMD_SHOW_TERMINAL && ui_has_focus(&g_app.ui, app_terminal_id()));
    shell_type("hello");
    shell_key(VK_RETURN);
    CHECK(shell_wait_terminal("you typed: hello"));
    // Its end shows; the folder is free again.
    shell_type("exit");
    shell_key(VK_RETURN);
    CHECK(shell_wait_terminal("exited with code 7"));
    CHECK(terminal_runner_state(&g_app.terminal) == TERMINAL_EXITED);
    ui_set_focus(&g_app.ui, focus);
    settle_shell();

    const wchar_t* files[] = { L"Game.vcxproj", L"Game.slnx", L"Widget.h", L"Widget.cpp", L"notes.txt", L"logo.png",
                               L"src\\file_000.cpp" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\%ls", dir, files[i]);
        DeleteFileW(path);
    }
    // The symbol index cache lives in a hidden directory next to the solution.
    wchar_t cache[MAX_PATH];
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin\\Game.slnx.index", dir);
    DeleteFileW(cache);
    // And the open tabs next to it, once their last save is written.
    CHECK(shell_wait_session_saved());
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin\\Game.slnx.tabs", dir);
    DeleteFileW(cache);
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin", dir);
    RemoveDirectoryW(cache);
    RemoveDirectoryW(src_dir);
    RemoveDirectoryW(dir);
    DeleteFileW(g_app.recent_file);
}

// ---------------------------------------------------------------------------
// Open Folder

static void shell_remove_tree(const wchar_t* dir);

// A folder opens in the Folder Explorer: its files in a tree, the targets of
// its CMakeLists.txt on the toolbar, and Track Active Item follows the
// active file as it does in the Solution Explorer.
static void test_shell_folder(void) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_folder_%llu", (unsigned long long)platform_ticks());
    wcscat_s(dir, MAX_PATH, name);
    require(CreateDirectoryW(dir, 0) != 0, "folder");
    swprintf(path, MAX_PATH, L"%ls\\src", dir);
    CHECK(CreateDirectoryW(path, 0) != 0);
    swprintf(path, MAX_PATH, L"%ls\\src\\util", dir);
    CHECK(CreateDirectoryW(path, 0) != 0);
    CHECK(shell_write_file(dir, L"CMakeLists.txt",
                           "cmake_minimum_required(VERSION 3.20)\nproject(Game)\n"
                           "add_library(util STATIC src/util/helper.cpp)\nadd_executable(Game src/main.cpp)\n"));
    CHECK(shell_write_file(dir, L"src\\main.cpp", "int main() { return 0; }\n"));
    CHECK(shell_write_file(dir, L"src\\util\\helper.h", "int helper();\n"));
    CHECK(shell_write_file(dir, L"src\\util\\helper.cpp", "int helper() { return 1; }\n"));
    CHECK(shell_write_file(dir, L"notes.txt", "notes\n"));

    printf("shell: open a folder\n");
    // File > Open Folder gives the folder with a trailing separator.
    swprintf(path, MAX_PATH, L"%ls\\", dir);
    app_open_path(path);
    CHECK(g_app.workspace.state == WORKSPACE_LOADING && app_folder_open());
    settle_shell();
    require(shell_wait_workspace(), "folder load");
    Workspace* ws = &g_app.workspace;
    CHECK(workspace_ready(ws) && ws->sol.format == SOLUTION_FORMAT_FOLDER && !g_app.error_open);
    CHECK(app_folder_open() && solution_path_is_folder(str_cstr(ws->path)));
    // The explorer's tab is the Folder Explorer.
    u32 explorer = dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0);
    require(explorer != INVALID_INDEX, "explorer panel");
    UiDockPanel info;
    memset(&info, 0, sizeof(info));
    app_dock_panel_info(0, explorer, &info);
    CHECK(info.label == STR("Folder Explorer"));
    // The toolbar builds the CMake targets: the program first, Debug.
    CHECK(g_app.build_project_count == 2 && g_app.build_name_count == 4 && g_app.build_platform_count == 1);
    u32 startup = g_app.build_selection.project;
    CHECK(startup < ws->sol.project_count && ws->sol.projects[startup].name == STR("Game"));
    CHECK(g_app.build_selection.config < ws->sol.config_count &&
          ws->sol.configs[g_app.build_selection.config].configuration == STR("Debug"));
    char status[512];
    workspace_status(ws, status, sizeof(status));
    CHECK(strncmp(status, "2 CMake targets | 5 files", 25) == 0);

    printf("shell: folder explorer tracks the active item\n");
    AppExplorerView* view = &g_app.explorers[0];
    CHECK(view->track);
    u32 helper = shell_find_node("helper.h");
    u32 notes = shell_find_node("notes.txt");
    require(helper != INVALID_INDEX && notes != INVALID_INDEX, "folder files");
    u32 util = ws->tree.nodes[helper].parent;
    u32 src = util < ws->tree.count ? ws->tree.nodes[util].parent : INVALID_INDEX;
    require(src < ws->tree.count && ws->tree.nodes[src].label == STR("src"), "src folder");
    app_select_node(helper);
    settle_shell();
    AppDocument* helper_doc = app_active_document();
    require(helper_doc && helper_doc->node == helper, "helper.h tab");
    CHECK(explorer_is_expanded(&ws->explorer, util) && explorer_is_expanded(&ws->explorer, src));
    CHECK(view->selected_node == helper && view->tree.selected == explorer_row(&ws->explorer, helper));
    app_select_node(notes);
    settle_shell();
    AppDocument* notes_doc = app_active_document();
    require(notes_doc && notes_doc->node == notes && notes_doc != helper_doc, "notes.txt tab");
    // Collapsed, then the other file's tab: its folders open and it is selected.
    app_execute(APP_CMD_COLLAPSE_ALL);
    settle_shell();
    CHECK(explorer_row(&ws->explorer, helper) == INVALID_INDEX);
    shell_click(shell_tab_x(helper_doc->panel, dock_tab_index(&g_app.dock, helper_doc->panel)),
                shell_tab_y(helper_doc->panel));
    CHECK(app_active_document() == helper_doc);
    u32 row = explorer_row(&ws->explorer, helper);
    CHECK(row != INVALID_INDEX && view->tree.selected == row && view->selected_node == helper);
    CHECK(explorer_is_expanded(&ws->explorer, util) && explorer_is_expanded(&ws->explorer, src));
    app_close_document(notes_doc);
    app_close_document(helper_doc);
    settle_shell();

    app_execute(APP_CMD_CLOSE_SOLUTION);
    settle_shell();
    CHECK(ws->state == WORKSPACE_EMPTY && !app_folder_open());
    memset(&info, 0, sizeof(info));
    app_dock_panel_info(0, explorer, &info);
    CHECK(info.label == STR("Solution Explorer"));
    CHECK(shell_wait_session_saved());
    shell_remove_tree(dir);
    DeleteFileW(g_app.recent_file);
}

// ---------------------------------------------------------------------------
// New Blank Solution, Add New Project and Add New Item

// Deletes a directory and everything in it.
static void shell_remove_tree(const wchar_t* dir) {
    wchar_t pattern[MAX_PATH];
    swprintf(pattern, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW(pattern, &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
            wchar_t path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%ls\\%ls", dir, found.cFileName);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) shell_remove_tree(path);
            else DeleteFileW(path);
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    RemoveDirectoryW(dir);
}

static void shell_shift_tab(void) {
    set_key_down(VK_SHIFT, 1);
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, VK_TAB, 0);
    set_key_down(VK_SHIFT, 0);
    settle_shell();
}

// Waits (pumping messages) until `done` holds, at most 10 seconds.
static b32 shell_wait_until(b32 (*done)(void)) {
    for (u32 i = 0; i < 1000; ++i) {
        pump_messages();
        if (done()) {
            settle_shell();
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static b32 shell_git_found(void) {
    return g_app.git_state.found && !git_worker_busy(&g_app.git);
}

static b32 shell_git_idle(void) {
    return !git_worker_busy(&g_app.git) && g_app.git_report.op == GIT_OP_DIFF;
}

static b32 shell_git_changes_idle(void) {
    return !git_worker_busy(&g_app.git) && g_app.git_report.op == GIT_OP_CHANGES;
}

static b32 shell_git_on_dev(void) {
    return str_make(g_app.git_state.head, g_app.git_state.head_len) == STR("dev") && !git_worker_busy(&g_app.git) &&
           !g_app.git_read_request;
}

// A solution in a Git repository: the branch shows on the status bar and
// in the Git menu, read from the repository's files alone (no Git runs for
// that); a branch checked out by another program shows when the IDE becomes
// active again, and the open documents are read again.
static void test_shell_git(void) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_git_%llu", (unsigned long long)platform_ticks());
    wcscat_s(dir, MAX_PATH, name);
    require(CreateDirectoryW(dir, 0) != 0, "git solution directory");
    const wchar_t* folders[] = { L".git", L".git\\refs", L".git\\refs\\heads", L".git\\refs\\remotes",
                                 L".git\\refs\\remotes\\origin" };
    for (u32 i = 0; i < ARRAY_COUNT(folders); ++i) {
        swprintf(path, MAX_PATH, L"%ls\\%ls", dir, folders[i]);
        CHECK(CreateDirectoryW(path, 0) != 0);
    }
    CHECK(shell_write_file(dir, L".git\\HEAD", "ref: refs/heads/main\n"));
    CHECK(shell_write_file(dir, L".git\\config", "[remote \"origin\"]\n\turl = https://github.com/octo/game.git\n"));
    CHECK(shell_write_file(dir, L".git\\refs\\heads\\main", "1111111111111111111111111111111111111111\n"));
    CHECK(shell_write_file(dir, L".git\\refs\\heads\\dev", "2222222222222222222222222222222222222222\n"));
    CHECK(shell_write_file(dir, L".git\\refs\\remotes\\origin\\main", "1111111111111111111111111111111111111111\n"));
    CHECK(shell_write_file(dir, L"Game.vcxproj", "<Project><ItemGroup><ClCompile Include=\"Game.cpp\" /></ItemGroup></Project>"));
    CHECK(shell_write_file(dir, L"Game.slnx", "<Solution><Project Path=\"Game.vcxproj\" /></Solution>"));
    CHECK(shell_write_file(dir, L"Game.cpp", "int main() { return 1; }\n"));
    wchar_t sln[MAX_PATH];
    swprintf(sln, MAX_PATH, L"%ls\\Game.slnx", dir);

    printf("shell: git repository\n");
    app_open_path(sln);
    require(shell_wait_workspace(), "git solution load");
    CHECK(shell_wait_until(shell_git_found));
    const GitState* git = &g_app.git_state;
    CHECK(str_make(git->head, git->head_len) == STR("main") && git->github);
    // dev, main | origin/main; main is checked.
    CHECK(git->branch_count == 3 && g_app.git_branch_item_count == 4);
    CHECK(g_app.git_branch_items[1].label == STR("main") && (g_app.git_branch_items[1].flags & UI_MENU_CHECKED));
    CHECK(g_app.git_branch_items[2].flags & UI_MENU_SEPARATOR);
    CHECK(g_app.git_branch_items[3].label == STR("origin/main"));

    // Another program checks out dev (and changes the open file): coming
    // back to the IDE shows it, and the document shows the file's new text.
    char game[GIT_PATH_CAPACITY + 16];
    snprintf(game, sizeof(game), "%s\\Game.cpp", g_app.git_folder);
    const char* error = 0;
    CHECK(app_open_file(str_cstr(game), INVALID_INDEX, &error));
    AppDocument* doc = app_active_document();
    CHECK(doc && editor_text(&doc->editor) == STR("int main() { return 1; }\n"));
    CHECK(shell_write_file(dir, L"Game.cpp", "int main() { return 2; }\n"));
    CHECK(shell_write_file(dir, L".git\\HEAD", "ref: refs/heads/dev\n"));
    u32 changes = g_app.git_tree_changes;
    SendMessageW(g_app.window.hwnd, WM_ACTIVATEAPP, 1, 0);
    CHECK(shell_wait_until(shell_git_on_dev));
    CHECK(g_app.git_tree_changes == changes + 1);
    CHECK(doc->used && editor_text(&doc->editor) == STR("int main() { return 2; }\n") && !editor_dirty(&doc->editor));
    // ... and the solution loaded again, keeping the document open.
    CHECK(shell_wait_workspace() && workspace_ready(&g_app.workspace) && doc->used);
    app_close_document(doc);
    settle_shell();

    // Compare with Remote opens its panel; dev has no remote branch, which
    // the panel says (no dialog) without running Git.
    app_execute(APP_CMD_GIT_COMPARE);
    u32 panel = dock_find(&g_app.dock, APP_PANEL_GIT_DIFF, 0);
    CHECK(panel != INVALID_INDEX && g_app.git_diff_asked);
    CHECK(shell_wait_until(shell_git_idle));
    CHECK(g_app.git_report.op == GIT_OP_DIFF && g_app.git_report.code == GIT_RESULT_REFUSED);
    CHECK(!g_app.error_open && g_app.git_diff_version == 0 && g_app.git_diff.file_count == 0);
    app_request_close_panel(panel);
    settle_shell();
    CHECK(dock_find(&g_app.dock, APP_PANEL_GIT_DIFF, 0) == INVALID_INDEX);

    // Git Changes opens its panel and lists the changes in the background;
    // whatever Git makes of this repository, no dialog opens for it.
    app_execute(APP_CMD_GIT_CHANGES);
    panel = dock_find(&g_app.dock, APP_PANEL_GIT_CHANGES, 0);
    CHECK(panel != INVALID_INDEX && g_app.git_changes_asked);
    CHECK(shell_wait_until(shell_git_changes_idle));
    CHECK(!g_app.error_open);
    // Undo Changes asks first, with Cancel the default: Enter keeps the file
    // and runs no Git.
    {
        GitDiffList* list = &g_app.git_changes;
        memcpy(list->paths, "Game.cpp", 8);
        list->paths_used = 8;
        list->path_start[0] = 0;
        list->path_len[0] = 8;
        list->orig_len[0] = 0;
        list->text_len[0] = 0;
        list->flags[0] = GIT_DIFF_UNSTAGED;
        list->file_count = 1;
    }
    u32 git_version = g_app.git_version;
    app_git_undo_ask(0);
    settle_shell();
    CHECK(g_app.git_undo_open && strstr(g_app.git_undo_text, "Game.cpp") && g_app.window.viewport.modal != 0);
    CHECK(!git_worker_busy(&g_app.git));
    shell_key(VK_RETURN);
    CHECK(!g_app.git_undo_open && !git_worker_busy(&g_app.git) && g_app.git_version == git_version);
    char kept[64];
    CHECK(shell_read_file(dir, L"Game.cpp", kept, sizeof(kept)) && strcmp(kept, "int main() { return 2; }\n") == 0);
    app_request_close_panel(panel);
    settle_shell();
    CHECK(dock_find(&g_app.dock, APP_PANEL_GIT_CHANGES, 0) == INVALID_INDEX);

    printf("shell: clone repository\n");
    // Git > Clone Repository asks for a URL and a path; the path follows the
    // repository's name until it is edited, and what is not a URL keeps the
    // dialog open with the reason. Nothing waits: the clone is posted.
    app_execute(APP_CMD_GIT_CLONE);
    settle_shell();
    UiCreateDialog* d = &g_app.create;
    CHECK(d->open && g_app.create_kind == APP_CREATE_CLONE && g_app.window.viewport.modal != 0 && d->option);
    String base = str_cstr(g_app.clone_base);
    CHECK(ui_text_field_string(&d->name).len == 0 && ui_text_field_string(&d->location) == base);
    shell_type("octo/Game");
    if (base.len) {
        CHECK(str_ends_with_nocase(ui_text_field_string(&d->location), STR("\\Game")));
        CHECK(str_starts_with_nocase(ui_text_field_string(&d->location), base));
    }
    ui_text_field_set(&d->location, STR("C:\\Elsewhere\\Mine"));
    app_dirty();
    settle_shell();
    ui_text_field_set(&d->name, STR("https://github.com/octo/Other.git"));
    app_dirty();
    settle_shell();
    CHECK(ui_text_field_string(&d->location) == STR("C:\\Elsewhere\\Mine"));
    ui_text_field_set(&d->name, STR("not a url"));
    app_dirty();
    settle_shell();
    u32 git_posted = atomic_load_u32(&g_app.git.posted);
    shell_key(VK_RETURN);
    CHECK(d->open && d->error[0] != 0 && atomic_load_u32(&g_app.git.posted) == git_posted);
    shell_key(VK_ESCAPE);
    CHECK(!d->open && g_app.window.viewport.modal == 0);
}

static void test_shell_create(void) {
    Workspace* ws = &g_app.workspace;
    Win32Window* w = &g_app.window;
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_app_create_%llu", (unsigned long long)platform_ticks());
    wcscat_s(dir, MAX_PATH, name);
    String location = app_to_utf8(&g_arena, dir);
    require(location.len != 0, "create location");

    printf("shell: new blank solution\n");
    // File > New > Blank Solution asks for a name and a location (which does
    // not exist yet); a bad name keeps the dialog open and says why.
    app_execute(APP_CMD_NEW_SOLUTION);
    settle_shell();
    CHECK(g_app.create.open && w->viewport.modal != 0);
    CHECK(ui_text_field_string(&g_app.create.name) == STR("Solution1"));
    shell_type("a/b");
    shell_key(VK_RETURN);
    CHECK(g_app.create.open && g_app.create.error[0] != 0 && ws->state == WORKSPACE_EMPTY);
    ui_text_field_set(&g_app.create.name, STR("Fresh"));
    ui_text_field_set(&g_app.create.location, location);
    // The .sln format: from the name, Shift+Tab reaches the formats.
    shell_shift_tab();
    shell_key(VK_DOWN);
    CHECK(g_app.create.choice == 1);
    shell_key(VK_RETURN);
    CHECK(!g_app.create.open);
    require(shell_wait_workspace(), "new solution");
    CHECK(workspace_ready(ws) && ws->sol.project_count == 0 && ws->sol.format == SOLUTION_FORMAT_SLN);
    CHECK(str_ends_with_nocase(str_cstr(ws->path), STR("\\Fresh\\Fresh.sln")) && !g_app.error_open);
    CHECK(strcmp(g_app.create_location, location.data) == 0);

    printf("shell: add new project\n");
    // Add > New Project: a C++ project in the solution's folder, selected in
    // the Solution Explorer once the solution shows it.
    app_execute(APP_CMD_ADD_PROJECT);
    settle_shell();
    CHECK(g_app.create.open && g_app.create.choice == 0);
    CHECK(ui_text_field_string(&g_app.create.name) == STR("Project1"));
    CHECK(ui_text_field_string(&g_app.create.location) == ws->sol.dir);
    shell_type("Core");
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "C++ project");
    CHECK(workspace_ready(ws) && ws->sol.project_count == 1 && !g_app.error_open);
    if (ws->sol.project_count == 1) {
        CHECK(ws->sol.projects[0].kind == PROJECT_KIND_CPP && (ws->sol.projects[0].flags & PROJECT_FLAG_LOADED));
    }
    u32 selected = g_app.explorers[g_app.explorer_view].selected_node;
    CHECK(selected < ws->tree.count && ws->tree.nodes[selected].label == STR("Core"));
    // A C# project, chosen with the keys. Project1 is still free: the first
    // one was named Core.
    app_execute(APP_CMD_ADD_PROJECT);
    settle_shell();
    CHECK(ui_text_field_string(&g_app.create.name) == STR("Project1"));
    shell_shift_tab();
    shell_key(VK_DOWN);
    shell_key(VK_DOWN);
    CHECK(g_app.create.choice == 2);
    SendMessageW(w->hwnd, WM_KEYDOWN, VK_TAB, 0);
    settle_shell();
    shell_type("Tools");
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "C# project");
    CHECK(workspace_ready(ws) && ws->sol.project_count == 2 && !g_app.error_open);
    if (ws->sol.project_count == 2) CHECK(ws->sol.projects[1].kind == PROJECT_KIND_CSHARP);
    // Like Visual Studio's Console App it starts with its Program.cs, open.
    CHECK(app_edit_document() &&
          str_ends_with_nocase(str_cstr(app_edit_document()->path), STR("\\Tools\\" SCAFFOLD_PROGRAM_FILE)));
    // A C++ static library: a project that builds a .lib, shown in the
    // Solution Explorer like the others.
    app_execute(APP_CMD_ADD_PROJECT);
    settle_shell();
    CHECK(g_app.create.choice == 2);   // the template chosen last
    shell_shift_tab();
    shell_key(VK_UP);
    CHECK(g_app.create.choice == 1);
    SendMessageW(w->hwnd, WM_KEYDOWN, VK_TAB, 0);
    settle_shell();
    shell_type("Engine");
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "C++ static library");
    CHECK(workspace_ready(ws) && ws->sol.project_count == 3 && !g_app.error_open);
    if (ws->sol.project_count == 3) {
        const Project* engine = &ws->sol.projects[2];
        CHECK(engine->name == STR("Engine") && engine->kind == PROJECT_KIND_CPP && (engine->flags & PROJECT_FLAG_LOADED));
        String engine_text = str_make("", 0);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, engine->abs_path, &engine_text) &&
              str_find(engine_text, STR("<ConfigurationType>StaticLibrary</ConfigurationType>"), 0) != INVALID_INDEX &&
              str_find(engine_text, STR("<ConfigurationType>Application</ConfigurationType>"), 0) == INVALID_INDEX);
    }
    selected = g_app.explorers[g_app.explorer_view].selected_node;
    CHECK(selected < ws->tree.count && ws->tree.nodes[selected].label == STR("Engine"));
    // A name the solution has is refused in the dialog; Escape cancels.
    app_execute(APP_CMD_ADD_PROJECT);
    settle_shell();
    CHECK(g_app.create.choice == 1);   // the template chosen last
    shell_type("core");
    shell_key(VK_RETURN);
    CHECK(g_app.create.open && strstr(g_app.create.error, "already has a project") != 0);
    shell_key(VK_ESCAPE);
    CHECK(!g_app.create.open && w->viewport.modal == 0 && ws->sol.project_count == 3);

    printf("shell: add C++ project reference\n");
    // Add Reference on a C++ project suggests the solution's static library;
    // Enter adds it and the solution shows it under Core's References.
    {
        u32 core_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core_node = i;
        }
        require(core_node != INVALID_INDEX, "Core node");
        g_app.explorers[g_app.explorer_view].selected_node = core_node;
        app_execute(APP_CMD_ADD_REFERENCE);
        settle_shell();
        CHECK(g_app.create.open && g_app.create_kind == SCAFFOLD_PROJECT_REFERENCE);
        CHECK(ui_text_field_string(&g_app.create.name) == STR("Engine"));
        shell_key(VK_RETURN);
        CHECK(!g_app.create.open);
        require(shell_wait_workspace(), "C++ project reference");
        CHECK(workspace_ready(ws) && !g_app.error_open && ws->sol.project_count == 3);
        u32 reference_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            const TreeNode* n = &ws->tree.nodes[i];
            if (n->kind == NODE_REFERENCE && n->label == STR("Engine") && n->ref < ws->sol.reference_count &&
                ws->sol.references[n->ref].kind == REFERENCE_PROJECT) {
                reference_node = i;
            }
        }
        CHECK(reference_node != INVALID_INDEX);
        String core_path = ws->sol.projects[0].abs_path;
        String core_text = str_make("", 0);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, core_path, &core_text) &&
              str_find(core_text, STR("<ProjectReference Include=\"..\\Engine\\Engine.vcxproj\">"), 0) !=
                  INVALID_INDEX);
        // Engine's folder is one of Core's include directories now.
        CHECK(str_find(core_text, STR("<AdditionalIncludeDirectories>..\\Engine;%(AdditionalIncludeDirectories)"),
                       0) != INVALID_INDEX);
        // The other way round would make a cycle: refused on the loader
        // thread, which says why in a dialog once the solution has loaded.
        u32 engine_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Engine")) engine_node = i;
        }
        require(engine_node != INVALID_INDEX, "Engine node");
        g_app.explorers[g_app.explorer_view].selected_node = engine_node;
        app_execute(APP_CMD_ADD_REFERENCE);
        settle_shell();
        CHECK(g_app.create.open && g_app.create_kind == SCAFFOLD_PROJECT_REFERENCE);
        CHECK(ui_text_field_string(&g_app.create.name) == STR("Core"));
        shell_key(VK_RETURN);
        CHECK(!g_app.create.open);
        require(shell_wait_workspace(), "cyclic C++ project reference");
        CHECK(workspace_ready(ws) && g_app.error_open && strstr(g_app.error_text, "cycle") != 0);
        shell_key(VK_RETURN);
        CHECK(!g_app.error_open);
        // Neither the project itself nor a C# project can be referenced.
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Engine")) engine_node = i;
        }
        g_app.explorers[g_app.explorer_view].selected_node = engine_node;
        app_execute(APP_CMD_ADD_REFERENCE);
        settle_shell();
        CHECK(g_app.create.open && g_app.create_kind == SCAFFOLD_PROJECT_REFERENCE);
        ui_text_field_set(&g_app.create.name, STR("Engine"));
        shell_key(VK_RETURN);
        CHECK(g_app.create.open && strstr(g_app.create.error, "itself") != 0);
        ui_text_field_set(&g_app.create.name, STR("Tools"));
        shell_key(VK_RETURN);
        CHECK(g_app.create.open && strstr(g_app.create.error, "loaded C++ project") != 0);
        shell_key(VK_ESCAPE);
        CHECK(!g_app.create.open && w->viewport.modal == 0);
        // Remove (Del) on the reference takes it out of Core again (the
        // solution loaded again since it was found).
        reference_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            const TreeNode* n = &ws->tree.nodes[i];
            if (n->kind == NODE_REFERENCE && n->label == STR("Engine") && n->ref < ws->sol.reference_count &&
                ws->sol.references[n->ref].kind == REFERENCE_PROJECT) {
                reference_node = i;
            }
        }
        require(reference_node != INVALID_INDEX, "Engine reference node");
        g_app.explorers[g_app.explorer_view].selected_node = reference_node;
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_DELETE);
        require(shell_wait_workspace(), "remove C++ project reference");
        CHECK(workspace_ready(ws) && !g_app.error_open && g_app.last_command == APP_CMD_REMOVE_REFERENCE);
        b32 still = 0;
        for (u32 i = 0; i < ws->sol.reference_count; ++i) {
            if (ws->sol.references[i].kind == REFERENCE_PROJECT) still = 1;
        }
        CHECK(!still && ws->sol.project_count == 3);
        // ... and Engine's folder with it.
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, ws->sol.projects[0].abs_path, &core_text) &&
              str_find(core_text, STR("AdditionalIncludeDirectories"), 0) == INVALID_INDEX);
    }

    printf("shell: add new item\n");
    // Ctrl+Shift+A adds an empty file to the project holding the selection:
    // a C++ file in Core, named like Visual Studio's, in the project's folder.
    u32 core = INVALID_INDEX;
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core = i;
    }
    require(core != INVALID_INDEX, "Core node");
    g_app.explorers[g_app.explorer_view].selected_node = core;
    set_key_down(VK_CONTROL, 1);
    set_key_down(VK_SHIFT, 1);
    SendMessageW(w->hwnd, WM_KEYDOWN, 'A', 0);
    set_key_down(VK_SHIFT, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.create.open && g_app.create.choice == 0);
    CHECK(ui_text_field_string(&g_app.create.name) == STR("Source.cpp"));
    CHECK(ws->sol.project_count == 3 && ui_text_field_string(&g_app.create.location) == ws->sol.projects[0].dir);
    // Another template brings its own name, and back.
    shell_shift_tab();
    shell_key(VK_DOWN);
    CHECK(g_app.create.choice == 1 && ui_text_field_string(&g_app.create.name) == STR("Header.h"));
    shell_key(VK_UP);
    CHECK(g_app.create.choice == 0 && ui_text_field_string(&g_app.create.name) == STR("Source.cpp"));
    shell_key(VK_RETURN);
    CHECK(!g_app.create.open);
    require(shell_wait_workspace(), "C++ file");
    CHECK(workspace_ready(ws) && !g_app.error_open);
    // The file is selected and open.
    selected = g_app.explorers[g_app.explorer_view].selected_node;
    CHECK(selected < ws->tree.count && ws->tree.nodes[selected].label == STR("Source.cpp"));
    CHECK(app_edit_document() && str_ends_with_nocase(str_cstr(app_edit_document()->path), STR("\\Core\\Source.cpp")));
    // A C# project gets a code file (from the context menu's command).
    u32 tools = INVALID_INDEX;
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Tools")) tools = i;
    }
    require(tools != INVALID_INDEX, "Tools node");
    g_app.explorers[g_app.explorer_view].selected_node = tools;
    app_execute(APP_CMD_ADD_ITEM);
    settle_shell();
    CHECK(g_app.create.open && ui_text_field_string(&g_app.create.name) == STR("CodeFile1.cs"));
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "C# file");
    CHECK(workspace_ready(ws) && !g_app.error_open);
    selected = g_app.explorers[g_app.explorer_view].selected_node;
    CHECK(selected < ws->tree.count && ws->tree.nodes[selected].label == STR("CodeFile1.cs"));
    // Add Reference: a NuGet package at its latest version.
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Tools")) tools = i;
    }
    g_app.explorers[g_app.explorer_view].selected_node = tools;
    app_execute(APP_CMD_ADD_REFERENCE);
    settle_shell();
    CHECK(g_app.create.open && g_app.create_kind == SCAFFOLD_PACKAGE_REFERENCE && g_app.create.choice == 0);
    shell_type("Anthropic");
    shell_key(VK_RETURN);
    CHECK(!g_app.create.open);
    require(shell_wait_workspace(), "package reference");
    CHECK(workspace_ready(ws) && !g_app.error_open);
    b32 referenced = 0;
    for (u32 i = 0; i < ws->sol.reference_count; ++i) {
        const ProjectReference* r = &ws->sol.references[i];
        referenced |= r->kind == REFERENCE_PACKAGE && r->name == STR("Anthropic") && r->detail == STR("*");
    }
    CHECK(referenced);
    // Adding kept the open tabs; the file being edited stays active.
    AppDocument* editing = app_edit_document();
    CHECK(editing && str_ends_with_nocase(str_cstr(editing->path), STR("\\CodeFile1.cs")) && app_document_count() >= 3);
    u32 open_documents = app_document_count();

    printf("shell: remove a reference\n");
    // Del on the reference in the Solution Explorer removes it from the
    // project; the solution shows again with the tabs still open.
    u32 reference = INVALID_INDEX;
    for (u32 i = 0; i < ws->tree.count; ++i) {
        const TreeNode* n = &ws->tree.nodes[i];
        if (n->kind == NODE_REFERENCE && n->ref < ws->sol.reference_count &&
            ws->sol.references[n->ref].name == STR("Anthropic")) {
            reference = i;
        }
    }
    require(reference != INVALID_INDEX, "Anthropic reference node");
    g_app.explorers[g_app.explorer_view].selected_node = reference;
    u32 owner = INVALID_INDEX;
    CHECK(app_selected_reference(&owner) != INVALID_INDEX && owner < ws->sol.project_count &&
          ws->sol.projects[owner].name == STR("Tools"));
    ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
    shell_key(VK_DELETE);
    require(shell_wait_workspace(), "remove reference");
    CHECK(workspace_ready(ws) && !g_app.error_open && g_app.last_command == APP_CMD_REMOVE_REFERENCE);
    referenced = 0;
    for (u32 i = 0; i < ws->sol.reference_count; ++i) {
        if (ws->sol.references[i].name == STR("Anthropic")) referenced = 1;
    }
    CHECK(!referenced && app_document_count() == open_documents && app_edit_document() == editing);
    String tools_path = str_make("", 0);
    for (u32 i = 0; i < ws->sol.project_count; ++i) {
        if (ws->sol.projects[i].name == STR("Tools")) tools_path = ws->sol.projects[i].abs_path;
    }
    String tools_text = str_make("", 0);
    CHECK(tools_path.len && platform_read_file(&g_arena, &g_app.ui_memory.scratch, tools_path, &tools_text) &&
          str_find(tools_text, STR("PackageReference"), 0) == INVALID_INDEX);
    // Only references can be removed: on a project nothing happens.
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Tools")) tools = i;
    }
    g_app.explorers[g_app.explorer_view].selected_node = tools;
    CHECK(app_selected_reference(&owner) == INVALID_INDEX);
    app_execute(APP_CMD_REMOVE_REFERENCE);
    settle_shell();
    CHECK(workspace_ready(ws) && !ws->thread_running && !g_app.error_open);
    // A C++ project gets the C++ Add Reference: another C++ project, not a
    // package or an assembly.
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core = i;
    }
    g_app.explorers[g_app.explorer_view].selected_node = core;
    app_execute(APP_CMD_ADD_REFERENCE);
    settle_shell();
    CHECK(g_app.create.open && g_app.create_kind == SCAFFOLD_PROJECT_REFERENCE && !g_app.error_open);
    shell_key(VK_ESCAPE);
    CHECK(!g_app.create.open && !g_app.error_open);
    // The next name is free once the item name finder has looked at the
    // folder; a file that exists (named without its extension, in another
    // case) is refused when creating, and the solution stays loaded.
    for (u32 i = 0; i < ws->tree.count; ++i) {
        if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core = i;
    }
    g_app.explorers[g_app.explorer_view].selected_node = core;
    app_execute(APP_CMD_ADD_ITEM);
    settle_shell();
    for (u32 i = 0; i < 200 && g_app.item_request; ++i) {
        Sleep(5);
        settle_shell();
    }
    CHECK(g_app.item_request == 0 && ui_text_field_string(&g_app.create.name) == STR("Source1.cpp"));
    shell_type("source");
    shell_key(VK_RETURN);
    CHECK(!g_app.create.open);
    require(shell_wait_workspace(), "existing file");
    CHECK(workspace_ready(ws) && g_app.error_open && strstr(g_app.error_text, "already exists") != 0);
    shell_key(VK_RETURN);
    CHECK(!g_app.error_open && w->viewport.modal == 0);

    printf("shell: rename in the Solution Explorer\n");
    // F2 in the Solution Explorer edits the file's name in place with the
    // part before the extension selected; Enter renames it on disk and in
    // the project, and its tab follows it. Escape cancels.
    {
        u32 source_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            const TreeNode* n = &ws->tree.nodes[i];
            if (n->kind == NODE_FILE && n->label == STR("Source.cpp")) source_node = i;
        }
        require(source_node != INVALID_INDEX, "Source.cpp node");
        String core_project = str_make("", 0);
        for (u32 i = 0; i < ws->sol.project_count; ++i) {
            if (ws->sol.projects[i].name == STR("Core")) core_project = ws->sol.projects[i].abs_path;
        }
        char core_path[1024];
        snprintf(core_path, sizeof(core_path), "%.*s", (int)core_project.len, core_project.data);
        u32 documents_before = app_document_count();
        g_app.explorers[g_app.explorer_view].selected_node = source_node;
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_F2);
        CHECK(g_app.file_rename_open && ui_text_field_string(&g_app.file_rename_field) == STR("Source.cpp"));
        CHECK(g_app.file_rename_field.anchor == 0 && g_app.file_rename_field.cursor == 6);
        shell_key(VK_ESCAPE);
        CHECK(!g_app.file_rename_open && !ws->thread_running);
        shell_key(VK_F2);
        CHECK(g_app.file_rename_open);
        shell_type("Engine");
        CHECK(ui_text_field_string(&g_app.file_rename_field) == STR("Engine.cpp"));
        shell_key(VK_RETURN);
        CHECK(!g_app.file_rename_open);
        require(shell_wait_workspace(), "rename file");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        u32 renamed = g_app.explorers[g_app.explorer_view].selected_node;
        CHECK(renamed < ws->tree.count && ws->tree.nodes[renamed].label == STR("Engine.cpp"));
        b32 tab_moved = 0, tab_left = 0;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            const AppDocument* doc = &g_app.documents[i];
            if (!doc->used) continue;
            tab_moved |= str_ends_with_nocase(str_cstr(doc->path), STR("\\Core\\Engine.cpp"));
            tab_left |= str_ends_with_nocase(str_cstr(doc->path), STR("\\Core\\Source.cpp"));
        }
        CHECK(tab_moved && !tab_left && app_document_count() == documents_before);
        String renamed_text = str_make("", 0);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, str_cstr(core_path), &renamed_text) &&
              str_find(renamed_text, STR("Include=\"Engine.cpp\""), 0) != INVALID_INDEX &&
              str_find(renamed_text, STR("Source.cpp"), 0) == INVALID_INDEX);
        // A name that cannot be a file's says why and changes nothing.
        app_execute(APP_CMD_RENAME_SELECTED);
        settle_shell();
        CHECK(g_app.file_rename_open);
        ui_text_field_set(&g_app.file_rename_field, STR("a?b.cpp"));
        shell_key(VK_RETURN);
        CHECK(!g_app.file_rename_open && g_app.error_open && !ws->thread_running);
        shell_key(VK_RETURN);
        CHECK(!g_app.error_open);
        // ... and back, for what follows.
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_F2);
        CHECK(g_app.file_rename_open);
        ui_text_field_set(&g_app.file_rename_field, STR("Source.cpp"));
        shell_key(VK_RETURN);
        require(shell_wait_workspace(), "rename file back");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        renamed = g_app.explorers[g_app.explorer_view].selected_node;
        CHECK(renamed < ws->tree.count && ws->tree.nodes[renamed].label == STR("Source.cpp"));
        // A project: its name (without the extension) is edited; the
        // solution shows it under the new name.
        u32 tools_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Tools")) tools_node = i;
        }
        require(tools_node != INVALID_INDEX, "Tools node");
        g_app.explorers[g_app.explorer_view].selected_node = tools_node;
        app_execute(APP_CMD_RENAME_SELECTED);
        settle_shell();
        CHECK(g_app.file_rename_open && ui_text_field_string(&g_app.file_rename_field) == STR("Tools"));
        ui_text_field_set(&g_app.file_rename_field, STR("Utilities"));
        shell_key(VK_RETURN);
        require(shell_wait_workspace(), "rename project");
        CHECK(workspace_ready(ws) && !g_app.error_open && ws->sol.project_count == 3);
        b32 utilities = 0;
        for (u32 i = 0; i < ws->sol.project_count; ++i) {
            utilities |= ws->sol.projects[i].name == STR("Utilities") &&
                         str_ends_with_nocase(ws->sol.projects[i].abs_path, STR("\\Utilities.csproj"));
        }
        CHECK(utilities);
        tools_node = g_app.explorers[g_app.explorer_view].selected_node;
        CHECK(tools_node < ws->tree.count && ws->tree.nodes[tools_node].label == STR("Utilities"));
        app_execute(APP_CMD_RENAME_SELECTED);
        settle_shell();
        ui_text_field_set(&g_app.file_rename_field, STR("Tools"));
        shell_key(VK_RETURN);
        require(shell_wait_workspace(), "rename project back");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        tools_node = g_app.explorers[g_app.explorer_view].selected_node;
        CHECK(tools_node < ws->tree.count && ws->tree.nodes[tools_node].label == STR("Tools"));
    }

    printf("shell: delete in the Solution Explorer\n");
    // Del on a file asks: Remove (from the project), Delete (off the disk)
    // or Cancel. Escape cancels; Enter deletes and closes its tab.
    {
        String core_project = str_make("", 0);
        for (u32 i = 0; i < ws->sol.project_count; ++i) {
            if (ws->sol.projects[i].name == STR("Core")) core_project = ws->sol.projects[i].abs_path;
        }
        char core_path[1024];
        snprintf(core_path, sizeof(core_path), "%.*s", (int)core_project.len, core_project.data);
        char doomed_path[1024];
        snprintf(doomed_path, sizeof(doomed_path), "%.*s\\Doomed.cpp", (int)path_directory(core_project).len,
                 core_project.data);
        char kept_path[1024];
        snprintf(kept_path, sizeof(kept_path), "%.*s\\Kept.cpp", (int)path_directory(core_project).len,
                 core_project.data);
        const char* names[2] = { "Doomed.cpp", "Kept.cpp" };
        for (u32 k = 0; k < 2; ++k) {
            u32 core_node = INVALID_INDEX;
            for (u32 i = 0; i < ws->tree.count; ++i) {
                if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core_node = i;
            }
            require(core_node != INVALID_INDEX, "Core node");
            g_app.explorers[g_app.explorer_view].selected_node = core_node;
            app_execute(APP_CMD_ADD_ITEM);
            settle_shell();
            CHECK(g_app.create.open);
            ui_text_field_set(&g_app.create.name, str_cstr(names[k]));
            shell_key(VK_RETURN);
            require(shell_wait_workspace(), "file to delete");
            CHECK(workspace_ready(ws) && !g_app.error_open);
        }
        // Without the Recycle Bin helper nothing is deleted...
        CHECK(g_app.workspace.recycle.len == 0);
        u32 documents_before = app_document_count();
        u32 doomed = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_FILE && ws->tree.nodes[i].label == STR("Doomed.cpp")) doomed = i;
        }
        require(doomed != INVALID_INDEX, "Doomed.cpp node");
        g_app.explorers[g_app.explorer_view].selected_node = doomed;
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_DELETE);
        CHECK(g_app.delete_open && g_app.delete_choice_count == 3 && strstr(g_app.delete_text, "Recycle Bin") != 0);
        shell_key(VK_ESCAPE);
        CHECK(!g_app.delete_open && !ws->thread_running && GetFileAttributesA(doomed_path) != INVALID_FILE_ATTRIBUTES);
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_DELETE);
        CHECK(g_app.delete_open);
        shell_key(VK_RETURN);
        CHECK(!g_app.delete_open && g_app.error_open && !ws->thread_running &&
              strstr(g_app.error_text, "Recycle Bin") != 0);
        shell_key(VK_RETURN);
        CHECK(!g_app.error_open && GetFileAttributesA(doomed_path) != INVALID_FILE_ATTRIBUTES);
        // ... and a test that says so deletes for good.
        g_app.delete_for_good = 1;
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        shell_key(VK_DELETE);
        CHECK(g_app.delete_open);
        shell_key(VK_RETURN);
        require(shell_wait_workspace(), "delete file");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        CHECK(GetFileAttributesA(doomed_path) == INVALID_FILE_ATTRIBUTES);
        b32 tab_left = 0;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            const AppDocument* doc = &g_app.documents[i];
            if (doc->used && str_ends_with_nocase(str_cstr(doc->path), STR("\\Doomed.cpp"))) tab_left = 1;
        }
        CHECK(!tab_left && app_document_count() + 1 == documents_before);
        String core_text = str_make("", 0);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, str_cstr(core_path), &core_text) &&
              str_find(core_text, STR("Doomed.cpp"), 0) == INVALID_INDEX &&
              str_find(core_text, STR("Kept.cpp"), 0) != INVALID_INDEX);
        // Remove takes it out of the project and leaves the file.
        u32 kept = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_FILE && ws->tree.nodes[i].label == STR("Kept.cpp")) kept = i;
        }
        require(kept != INVALID_INDEX, "Kept.cpp node");
        g_app.explorers[g_app.explorer_view].selected_node = kept;
        app_execute(APP_CMD_DELETE_SELECTED);
        settle_shell();
        CHECK(g_app.delete_open && g_app.delete_choices[0] == APP_DELETE_REMOVE);
        g_app.delete_open = 0;
        app_delete_run(APP_DELETE_REMOVE);
        require(shell_wait_workspace(), "remove file");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        CHECK(GetFileAttributesA(kept_path) != INVALID_FILE_ATTRIBUTES);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, str_cstr(core_path), &core_text) &&
              str_find(core_text, STR("Kept.cpp"), 0) == INVALID_INDEX);
        for (u32 i = 0; i < ws->tree.count; ++i) CHECK(ws->tree.nodes[i].label != STR("Kept.cpp"));
        g_app.delete_for_good = 0;
    }

    printf("shell: windows application and subsystem\n");
    // The Solution Explorer's context menu switches Core (an Empty Project,
    // a console program) to the Windows subsystem and back.
    {
        u32 core_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Core")) core_node = i;
        }
        require(core_node != INVALID_INDEX, "Core node");
        g_app.explorers[g_app.explorer_view].selected_node = core_node;
        String core_path = str_make("", 0);
        for (u32 i = 0; i < ws->sol.project_count; ++i) {
            if (ws->sol.projects[i].name == STR("Core")) core_path = ws->sol.projects[i].abs_path;
        }
        char core_file[1024];
        snprintf(core_file, sizeof(core_file), "%.*s", (int)core_path.len, core_path.data);
        u32 projects = ws->sol.project_count;
        app_execute(APP_CMD_SUBSYSTEM_WINDOWS);
        require(shell_wait_workspace(), "subsystem windows");
        CHECK(workspace_ready(ws) && !g_app.error_open && ws->sol.project_count == projects);
        String core_text = str_make("", 0);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, str_cstr(core_file), &core_text) &&
              str_find(core_text, STR("<SubSystem>Windows</SubSystem>"), 0) != INVALID_INDEX &&
              str_find(core_text, STR("<SubSystem>Console</SubSystem>"), 0) == INVALID_INDEX);
        u32 selected_core = g_app.explorers[g_app.explorer_view].selected_node;
        CHECK(selected_core < ws->tree.count && ws->tree.nodes[selected_core].label == STR("Core"));
        app_execute(APP_CMD_SUBSYSTEM_CONSOLE);
        require(shell_wait_workspace(), "subsystem console");
        CHECK(workspace_ready(ws) && !g_app.error_open);
        CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, str_cstr(core_file), &core_text) &&
              str_find(core_text, STR("<SubSystem>Windows</SubSystem>"), 0) == INVALID_INDEX &&
              str_find(core_text, STR("<SubSystem>Console</SubSystem>"), 0) != INVALID_INDEX);
        // A static library has no subsystem: the command says why.
        u32 engine_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Engine")) engine_node = i;
        }
        require(engine_node != INVALID_INDEX, "Engine node");
        g_app.explorers[g_app.explorer_view].selected_node = engine_node;
        app_execute(APP_CMD_SUBSYSTEM_WINDOWS);
        require(shell_wait_workspace(), "subsystem of a library");
        CHECK(workspace_ready(ws) && g_app.error_open && strstr(g_app.error_text, "does not build a program") != 0);
        shell_key(VK_RETURN);
        CHECK(!g_app.error_open);

        // Add New Project > Windows Desktop Application: the project opens
        // its wWinMain file.
        app_execute(APP_CMD_ADD_PROJECT);
        settle_shell();
        CHECK(g_app.create.open);
        g_app.create.choice = 3;
        ui_text_field_set(&g_app.create.name, STR("Viewer"));
        shell_key(VK_RETURN);
        CHECK(!g_app.create.open);
        require(shell_wait_workspace(), "windows application");
        CHECK(workspace_ready(ws) && !g_app.error_open && ws->sol.project_count == projects + 1);
        CHECK(app_edit_document() && str_ends_with_nocase(str_cstr(app_edit_document()->path), STR("\\Viewer\\Viewer.cpp")));
        String viewer_text = str_make("", 0);
        for (u32 i = 0; i < ws->sol.project_count; ++i) {
            if (ws->sol.projects[i].name != STR("Viewer")) continue;
            CHECK(platform_read_file(&g_arena, &g_app.ui_memory.scratch, ws->sol.projects[i].abs_path, &viewer_text) &&
                  str_find(viewer_text, STR("<SubSystem>Windows</SubSystem>"), 0) != INVALID_INDEX);
        }
        // Remove it again, so what follows sees the solution it expects.
        u32 viewer_node = INVALID_INDEX;
        for (u32 i = 0; i < ws->tree.count; ++i) {
            if (ws->tree.nodes[i].kind == NODE_PROJECT && ws->tree.nodes[i].label == STR("Viewer")) viewer_node = i;
        }
        require(viewer_node != INVALID_INDEX, "Viewer node");
        g_app.explorers[g_app.explorer_view].selected_node = viewer_node;
        app_execute(APP_CMD_DELETE_SELECTED);
        settle_shell();
        CHECK(g_app.delete_open && g_app.delete_choices[0] == APP_DELETE_REMOVE);
        g_app.delete_open = 0;
        app_delete_run(APP_DELETE_REMOVE);
        require(shell_wait_workspace(), "remove windows application");
        CHECK(workspace_ready(ws) && !g_app.error_open && ws->sol.project_count == projects);
    }

    printf("shell: create fails\n");
    // Ctrl+Shift+N; a solution that exists is not overwritten: nothing is
    // open afterwards and a dialog says why.
    set_key_down(VK_CONTROL, 1);
    set_key_down(VK_SHIFT, 1);
    SendMessageW(w->hwnd, WM_KEYDOWN, 'N', 0);
    set_key_down(VK_SHIFT, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.create.open && ui_text_field_string(&g_app.create.location) == location);
    ui_text_field_set(&g_app.create.name, STR("Fresh"));
    g_app.create.choice = 1;
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "existing solution");
    CHECK(ws->state == WORKSPACE_EMPTY && g_app.error_open && strstr(g_app.error_text, "already exists") != 0);
    shell_key(VK_RETURN);
    CHECK(!g_app.error_open && app_edit_document() == &g_app.welcome);

    app_execute(APP_CMD_CLOSE_SOLUTION);
    settle_shell();
    CHECK(shell_wait_session_saved());
    shell_remove_tree(dir);
    DeleteFileW(g_app.recent_file);
}

// ---------------------------------------------------------------------------
// The toolbar: building and starting the startup project

// The test executable stands in for MSBuild (JOOBALLIN_MSBUILD) and for the
// program the build makes.
static void fake_json_string(const char* text) {
    putchar('"');
    for (const char* c = text; *c; ++c) {
        if (*c == '"' || *c == '\\') putchar('\\');
        putchar(*c);
    }
    putchar('"');
}

static int fake_msbuild(int argc, char** argv) {
    const char* configuration = "";
    b32 query = 0;
    for (int i = 2; i < argc; ++i) {
        if (strncmp(argv[i], "-p:Configuration=", 17) == 0) configuration = argv[i] + 17;
        if (strncmp(argv[i], "-getProperty:", 13) == 0) query = 1;
    }
    if (query) {
        char arguments[1024];
        snprintf(arguments, sizeof(arguments), "--fake-program \"%s.ran\"", argv[2]);
        char self[MAX_PATH];
        GetModuleFileNameA(0, self, MAX_PATH);
        printf("{\n  \"Properties\": {\n    \"LocalDebuggerCommand\": ");
        fake_json_string(self);
        printf(",\n    \"LocalDebuggerCommandArguments\": ");
        fake_json_string(arguments);
        printf("\n  }\n}\n");
        return 0;
    }
    for (int i = 2; i < argc; ++i) printf("arg: %s\r\n", argv[i]);
    if (strcmp(configuration, "Broken") == 0) {
        // MSBuild runs in the project's folder; the warning comes twice, as
        // a header's does from every source file that includes it.
        char dir[MAX_PATH];
        if (!GetCurrentDirectoryA(MAX_PATH, dir)) dir[0] = 0;
        printf("Game.cpp(2,12): error C2065: 'y': undeclared identifier [%s\\Game.vcxproj]\r\n", dir);
        printf("Game.cpp(1): warning C4100: 'argc': unreferenced parameter\r\n");
        printf("Game.cpp(1): warning C4100: 'argc': unreferenced parameter\r\n");
        return 1;
    }
    printf("  Game.vcxproj -> Game.exe\r\n");
    return 0;
}

static int fake_program(int argc, char** argv) {
    if (argc < 3) return 2;
    FILE* file = fopen(argv[2], "wb");
    if (!file) return 3;
    fputs("ran", file);
    fclose(file);
    return 0;
}

// Stands in for raddbg: `--auto_run program arguments...` runs the
// program's fake_program in-process, then stays up like a debugger would.
static int fake_raddbg(int argc, char** argv) {
    if (argc < 4 || strcmp(argv[2], "--auto_run") != 0) return 4;
    int code = fake_program(argc - 3, argv + 3);
    if (code != 0) return code;
    Sleep(30000);
    return 0;
}

// Stands in for the terminal's shell (JOOBALLIN_TERMINAL): says where it
// runs, then answers each line typed; "exit" ends it with code 7.
static int fake_shell(void) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    wchar_t dir[MAX_PATH];
    if (!GetCurrentDirectoryW(MAX_PATH, dir)) dir[0] = 0;
    char text[2048];
    int n = snprintf(text, sizeof(text), "fake shell in %ls\r\n", dir);
    DWORD written = 0;
    if (n > 0) WriteFile(out, text, (DWORD)n, &written, 0);
    char line[1024];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, line, sizeof(line) - 1, &got, 0) || got == 0) return 1;
        while (got && (line[got - 1] == '\n' || line[got - 1] == '\r')) --got;
        line[got] = 0;
        if (strcmp(line, "exit") == 0) return 7;
        n = snprintf(text, sizeof(text), "you typed: %s\r\n", line);
        if (n > 0) WriteFile(out, text, (DWORD)n, &written, 0);
    }
}

// Center of the hit rectangle `label` registered in the last frame.
static b32 shell_hit(const char* label, s32* x, s32* y) {
    return shell_hit_id(ui_id(&g_app.ui, str_cstr(label)), x, y);
}

// Pumps messages until the build (and the Start that follows it) ends.
static b32 shell_wait_build(void) {
    for (u32 i = 0; i < 3000; ++i) {
        pump_messages();
        settle_shell();
        if (!build_runner_busy(&g_app.build)) {
            app_build_poll();
            settle_shell();
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static b32 shell_output_has(const char* text) {
    return str_find(editor_text(&g_app.output.editor), str_cstr(text), 0) != INVALID_INDEX;
}

static void test_shell_build(void) {
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_build_%llu", (unsigned long long)platform_ticks());
    wcscat_s(dir, MAX_PATH, name);
    require(CreateDirectoryW(dir, 0) != 0, "build solution directory");
    static const char project[] =
        "<Project><ItemGroup>"
        "<ProjectConfiguration Include=\"Debug|x64\" /><ProjectConfiguration Include=\"Release|x64\" />"
        "<ProjectConfiguration Include=\"Broken|x64\" /><ClCompile Include=\"Game.cpp\" />"
        "</ItemGroup></Project>";
    CHECK(shell_write_file(dir, L"Game.vcxproj", project));
    CHECK(shell_write_file(dir, L"Tool.vcxproj", project));
    CHECK(shell_write_file(dir, L"Game.cpp", "int main() {\n    return y;\n}\n"));
    CHECK(shell_write_file(dir, L"Game.sln",
        "Microsoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Tool\", \"Tool.vcxproj\", \"{A1}\"\r\nEndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Game\", \"Game.vcxproj\", \"{B2}\"\r\nEndProject\r\n"
        "Global\r\n\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\r\n"
        "\t\tDebug|x64 = Debug|x64\r\n\t\tRelease|x64 = Release|x64\r\n\t\tBroken|x64 = Broken|x64\r\n"
        "\tEndGlobalSection\r\n\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\r\n"
        "\t\t{B2}.Debug|x64.ActiveCfg = Debug|x64\r\n\t\t{B2}.Debug|x64.Build.0 = Debug|x64\r\n"
        "\t\t{B2}.Release|x64.ActiveCfg = Release|x64\r\n\t\t{B2}.Release|x64.Build.0 = Release|x64\r\n"
        "\t\t{B2}.Broken|x64.ActiveCfg = Broken|x64\r\n\t\t{B2}.Broken|x64.Build.0 = Broken|x64\r\n"
        "\tEndGlobalSection\r\nEndGlobal\r\n"));
    wchar_t sln[MAX_PATH];
    swprintf(sln, MAX_PATH, L"%ls\\Game.sln", dir);

    printf("shell: toolbar\n");
    // Before a solution loads, the toolbar has nothing to offer.
    s32 x, y;
    CHECK(shell_hit("build start", &x, &y) == 0);
    app_open_path(sln);
    require(shell_wait_workspace(), "build solution load");
    Solution* sol = &g_app.workspace.sol;
    require(workspace_ready(&g_app.workspace) && g_app.build_ready, "toolbar ready");
    // The project named like the solution starts; Debug|x64 is chosen.
    BuildSelection* selection = &g_app.build_selection;
    CHECK(selection->project < sol->project_count && sol->projects[selection->project].name == STR("Game"));
    CHECK(selection->config < sol->config_count && sol->configs[selection->config].configuration == STR("Debug"));
    CHECK(g_app.build_project_count == 2 && g_app.build_name_count == 3 && g_app.build_platform_count == 1);
    // The configuration list: Debug, Release, Broken; choosing Release.
    require(shell_hit("build configuration", &x, &y), "configuration box");
    shell_click(x, y);
    UiId configuration_id = ui_id(&g_app.ui, STR("build configuration"));
    CHECK(g_app.window.viewport.popup_count == 1 && g_app.window.viewport.popups[0].owner == configuration_id);
    const UiPopup* popup = &g_app.window.viewport.popups[0];
    s32 row_x = (s32)(popup->rect.x0 + 20.0f);
    s32 row_y = (s32)(popup->rect.y0 + g_app.ui.m.popup_padding + 1.5f * g_app.ui.m.popup_item_height);
    shell_click(row_x, row_y);
    CHECK(sol->configs[selection->config].configuration == STR("Release"));
    CHECK(g_app.window.viewport.popup_count == 0);
    // The choice is remembered next to the solution.
    wchar_t settings[MAX_PATH];
    swprintf(settings, MAX_PATH, L"%ls\\.jooballin\\Game.sln.build", dir);
    CHECK(GetFileAttributesW(settings) != INVALID_FILE_ATTRIBUTES);

    printf("shell: start\n");
    // Start builds with MSBuild, shows the output and runs the program.
    wchar_t marker[MAX_PATH];
    swprintf(marker, MAX_PATH, L"%ls\\Game.vcxproj.ran", dir);
    DeleteFileW(marker);
    require(shell_hit("build start", &x, &y), "start button");
    shell_click(x, y);
    CHECK(build_runner_busy(&g_app.build) || g_app.build.phase == BUILD_PHASE_DONE);
    CHECK(dock_find(&g_app.dock, APP_PANEL_OUTPUT, 0) != INVALID_INDEX);
    require(shell_wait_build(), "build and start");
    CHECK(g_app.build.result == BUILD_RESULT_SUCCEEDED);
    CHECK(shell_output_has("------ Build started: Project: Game, Configuration: Release x64 ------"));
    CHECK(shell_output_has("arg: -p:Configuration=Release"));
    CHECK(shell_output_has("arg: -p:SolutionName=Game"));
    CHECK(shell_output_has("========== Build succeeded"));
    CHECK(shell_output_has("Starting "));
    CHECK(!shell_output_has("\r"));   // line breaks are "\n" in the panel
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES;
        if (!ran) Sleep(10);
    }
    CHECK(ran);
    // The console program waits for a key; the Stop button ends it.
    CHECK(build_runner_program_running(&g_app.build));
    settle_shell();
    require(shell_hit("build stop", &x, &y), "stop button");
    shell_click(x, y);
    for (u32 i = 0; i < 500 && build_runner_program_running(&g_app.build); ++i) Sleep(10);
    CHECK(!build_runner_program_running(&g_app.build));
    DeleteFileW(marker);

    printf("shell: debug\n");
    // Debug builds and starts the program under raddbg, which then follows
    // the active document.
    CHECK(g_app.debugger[0] != 0);
    require(shell_hit("build debug", &x, &y), "debug button");
    // F5 is Start Debugging (Reload Solution has no key).
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, VK_F5, 0);
    require(shell_wait_build(), "build and debug");
    CHECK(g_app.build.result == BUILD_RESULT_SUCCEEDED);
    CHECK(shell_output_has("--fake-raddbg --auto_run "));
    ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES;
        if (!ran) Sleep(10);
    }
    CHECK(ran);
    CHECK(build_runner_debugger_running(&g_app.build));
    char game_cpp[MAX_PATH * 3];
    wchar_t game_wide[MAX_PATH];
    swprintf(game_wide, MAX_PATH, L"%ls\\Game.cpp", dir);
    int game_len = WideCharToMultiByte(CP_UTF8, 0, game_wide, -1, game_cpp, (int)sizeof(game_cpp), 0, 0);
    require(game_len > 0, "Game.cpp path");
    u32 posted = atomic_load_u32(&g_app.debugger_sync.posted);
    app_open_file_path(str_cstr(game_cpp));
    settle_shell();
    CHECK(g_app.debugger_following);
    CHECK(atomic_load_u32(&g_app.debugger_sync.posted) != posted);
    CHECK(str_ends_with_nocase(str_make(g_app.debugger_sync.path, g_app.debugger_sync.path_length), STR("Game.cpp")));
    CHECK(g_app.debugger_sync.line == 1 && g_app.debugger_sync.column == 1);
    // F9 toggles a breakpoint on the caret's line in raddbg.
    u32 toggles = atomic_load_u32(&g_app.debugger_sync.toggles_posted);
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, VK_F9, 0);
    settle_shell();
    CHECK(atomic_load_u32(&g_app.debugger_sync.toggles_posted) == toggles + 1);
    CHECK(shell_output_has("raddbg: toggle breakpoint at ") && shell_output_has("Game.cpp(1)"));
    // Stop ends the debugger; nothing is followed any more.
    app_execute(APP_CMD_BUILD_STOP);
    for (u32 i = 0; i < 500 && build_runner_program_running(&g_app.build); ++i) Sleep(10);
    CHECK(!build_runner_debugger_running(&g_app.build));
    settle_shell();
    CHECK(!g_app.debugger_following);
    app_execute(APP_CMD_CLOSE_TAB);
    settle_shell();
    DeleteFileW(marker);

    printf("shell: failed build\n");
    // Ctrl+Shift+B builds; errors are counted and the result is shown.
    selection->config = build_find_config(sol, STR("Broken"), STR("x64"));
    set_key_down(VK_CONTROL, 1);
    set_key_down(VK_SHIFT, 1);
    SendMessageW(g_app.window.hwnd, WM_KEYDOWN, 'B', 0);
    set_key_down(VK_SHIFT, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    require(shell_wait_build(), "failed build");
    CHECK(g_app.build.result == BUILD_RESULT_FAILED && g_app.build.errors == 1);
    CHECK(shell_output_has("error C2065") && shell_output_has("========== Build failed: 1 error"));
    CHECK(GetFileAttributesW(marker) == INVALID_FILE_ATTRIBUTES);   // nothing was started

    printf("shell: error list\n");
    // The build ended with errors: the Error List shows them, each once,
    // docked with the Output panel.
    u32 errors_panel = dock_find(&g_app.dock, APP_PANEL_ERROR_LIST, 0);
    CHECK(errors_panel != INVALID_INDEX && dock_panel_shown(&g_app.dock, errors_panel));
    CHECK(errors_panel != INVALID_INDEX &&
          g_app.dock.panel_node[errors_panel] == g_app.dock.panel_node[dock_find(&g_app.dock, APP_PANEL_OUTPUT, 0)]);
    CHECK(g_app.error_row_count == 2 && g_app.error_located == 2 && g_app.error_errors == 1 && g_app.error_warnings == 1);
    char cell[64];
    CHECK(app_error_cell(0, 0, 0, cell, sizeof(cell)) == STR("Error"));
    CHECK(app_error_cell(0, 0, 1, cell, sizeof(cell)) == STR("C2065"));
    CHECK(app_error_cell(0, 0, 2, cell, sizeof(cell)) == STR("'y': undeclared identifier"));
    CHECK(app_error_cell(0, 0, 3, cell, sizeof(cell)) == STR("Game"));
    CHECK(app_error_cell(0, 0, 4, cell, sizeof(cell)) == STR("Game.cpp"));
    CHECK(app_error_cell(0, 0, 5, cell, sizeof(cell)) == STR("2"));
    CHECK(app_error_cell(0, 1, 0, cell, sizeof(cell)) == STR("Warning"));
    // Enter (like a double click) opens the file at the error's line and
    // column, with the keyboard.
    settle_shell();
    ui_set_focus(&g_app.ui, app_error_list_id());
    g_app.errors_list.selected = 0;
    shell_key(VK_RETURN);
    AppDocument* game = app_active_document();
    CHECK(game && str_ends_with_nocase(str_cstr(game->path), STR("Game.cpp")));
    CHECK(game && game->editor.carets[0].head == 24 && ui_has_focus(&g_app.ui, app_document_id(game)));
    // F8 goes to the next entry, Shift+F8 back.
    shell_key(VK_F8);
    CHECK(g_app.errors_list.selected == 1 && game && game->editor.carets[0].head == 0);
    set_key_down(VK_SHIFT, 1);
    shell_key(VK_F8);
    set_key_down(VK_SHIFT, 0);
    CHECK(g_app.errors_list.selected == 0 && game && game->editor.carets[0].head == 24);
    // The filter buttons hide and show warnings.
    app_show_error_list(0);
    settle_shell();
    require(shell_hit("error list warnings", &x, &y), "warnings filter");
    shell_click(x, y);
    CHECK(g_app.error_row_count == 1 && g_app.error_hide_warnings);
    shell_click(x, y);
    CHECK(g_app.error_row_count == 2 && !g_app.error_hide_warnings);
    // A double click on the error in the Output panel opens it there too.
    if (game) editor_set_caret(&game->editor, 0, 0);
    String output_text = editor_text(&g_app.output.editor);
    u32 error_at = str_find(output_text, STR("Game.cpp(2,12)"), 0);
    CHECK(error_at != INVALID_INDEX);
    if (error_at != INVALID_INDEX) {
        editor_set_caret(&g_app.output.editor, error_at + 3, error_at + 3);
        app_output_open_line();
        settle_shell();
        CHECK(app_active_document() == game && game && game->editor.carets[0].head == 24);
    }
    app_execute(APP_CMD_CLOSE_TAB);
    settle_shell();

    printf("shell: toolbar choices persist\n");
    selection->config = build_find_config(sol, STR("Release"), STR("x64"));
    app_build_save();
    app_execute(APP_CMD_RELOAD);
    require(shell_wait_workspace(), "reload");
    CHECK(sol->configs[g_app.build_selection.config].configuration == STR("Release"));
    app_execute(APP_CMD_CLOSE_SOLUTION);
    settle_shell();
    CHECK(!app_build_possible());

    CHECK(shell_wait_session_saved());
    const wchar_t* files[] = { L"Game.vcxproj", L"Tool.vcxproj", L"Game.cpp", L"Game.sln", L".jooballin\\Game.sln.build",
                               L".jooballin\\Game.sln.index", L".jooballin\\Game.sln.tabs" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\%ls", dir, files[i]);
        DeleteFileW(path);
    }
    wchar_t cache[MAX_PATH];
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin", dir);
    RemoveDirectoryW(cache);
    RemoveDirectoryW(dir);
}

static void test_shell_window(void) {
    // MSBuild is this executable (see fake_msbuild).
    wchar_t msbuild[MAX_PATH + 32];
    msbuild[0] = L'"';
    DWORD self_length = GetModuleFileNameW(0, msbuild + 1, MAX_PATH);
    swprintf(msbuild + 1 + self_length, 32, L"\" --fake-msbuild");
    SetEnvironmentVariableW(L"JOOBALLIN_MSBUILD", msbuild);
    // And raddbg too (see fake_raddbg).
    swprintf(msbuild + 1 + self_length, 32, L"\" --fake-raddbg");
    SetEnvironmentVariableW(L"JOOBALLIN_RADDBG", msbuild);
    // And the terminal's shell (see fake_shell).
    swprintf(msbuild + 1 + self_length, 32, L"\" --fake-shell");
    SetEnvironmentVariableW(L"JOOBALLIN_TERMINAL", msbuild);
    // A visible window: hidden windows may never retire presented frames.
    require(app_init(GetModuleHandleW(0), 1, 0, SW_SHOWNOACTIVATE), "application");
    printf("shell: created\n");
    Win32Window* w = &g_app.window;
    HWND hwnd = w->hwnd;
    CHECK(hwnd && g_app.renderer && w->surface);
    CHECK(renderer_info(g_app.renderer)->software);
    CHECK(g_app.font_files[UI_FONT_UI][0] && g_app.font_files[UI_FONT_CODE][0]);
    CHECK(g_app.welcome.editor.line_count > 10 && w->frames > 0);
    CHECK(g_app.workspace.state == WORKSPACE_EMPTY && g_app.icons.slot_count > 0);
    // Projects load in parallel on every core but one.
    u32 cores = platform_logical_processor_count();
    CHECK(jobs_worker_count() == MIN(MAX(cores, 1u), (u32)JOBS_MAX_WORKERS));
    // Keep the user's recent solutions out of the tests.
    wchar_t temp_dir[MAX_PATH];
    GetTempPathW(MAX_PATH, temp_dir);
    swprintf(g_app.recent_file, MAX_PATH + 64, L"%lsjooballin_app_tests_recent.ini", temp_dir);
    DeleteFileW(g_app.recent_file);
    // And their layout: the tests start from the default one.
    swprintf(g_app.layout_file, MAX_PATH + 64, L"%lsjooballin_app_tests_layout.txt", temp_dir);
    DeleteFileW(g_app.layout_file);
    app_execute(APP_CMD_RESET_LAYOUT);
    CHECK(shell_active_kind() == APP_PANEL_WELCOME && dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0) != INVALID_INDEX);
    // The terminal is under the documents.
    {
        u32 terminal = dock_find(&g_app.dock, APP_PANEL_TERMINAL, 0);
        u32 welcome = dock_find(&g_app.dock, APP_PANEL_WELCOME, 0);
        CHECK(terminal != INVALID_INDEX && welcome != INVALID_INDEX && dock_panel_shown(&g_app.dock, terminal));
        settle_shell();
        if (terminal != INVALID_INDEX && welcome != INVALID_INDEX) {
            UiRect terminal_rect = shell_panel_rect(terminal);
            UiRect documents_rect = shell_panel_rect(welcome);
            CHECK(terminal_rect.y0 > documents_rect.y1 && terminal_rect.x0 == documents_rect.x0 &&
                  terminal_rect.x1 == documents_rect.x1);
        }
    }
    printf("symbol font: %s\n", g_app.font_loaded[UI_FONT_ICON] ? g_app.font_files[UI_FONT_ICON] : "(none)");

    // The taskbar and Alt+Tab show the title bar's mark: an accent square
    // filling the icon with the initial on it, not a stock icon.
    for (u32 i = 0; i < 2; ++i) {
        HICON icon = (HICON)SendMessageW(hwnd, WM_GETICON, i == 0 ? ICON_SMALL : ICON_BIG, 0);
        CHECK(icon != 0);
        ICONINFO info;
        if (!icon || !GetIconInfo(icon, &info)) continue;
        BITMAP bitmap;
        memset(&bitmap, 0, sizeof(bitmap));
        CHECK(info.hbmColor && GetObjectW(info.hbmColor, sizeof(bitmap), &bitmap) == (int)sizeof(bitmap));
        u32 size = info.hbmColor ? (u32)bitmap.bmWidth : 0;
        CHECK(size >= 16 && (u32)bitmap.bmHeight == size);
        ArenaMark pixels_mark = arena_mark(&g_arena);
        u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)size * size);
        if (pixels && size) {
            BITMAPINFO bits;
            ZeroMemory(&bits, sizeof(bits));
            bits.bmiHeader.biSize = sizeof(bits.bmiHeader);
            bits.bmiHeader.biWidth = (LONG)size;
            bits.bmiHeader.biHeight = -(LONG)size;
            bits.bmiHeader.biPlanes = 1;
            bits.bmiHeader.biBitCount = 32;
            bits.bmiHeader.biCompression = BI_RGB;
            HDC dc = GetDC(0);
            CHECK(GetDIBits(dc, info.hbmColor, 0, size, pixels, &bits, DIB_RGB_COLORS) == (int)size);
            ReleaseDC(0, dc);
            u32 accent = g_app.ui.colors.accent;
            u32 accent_bgr = ((accent & 0xFFu) << 16) | (accent & 0xFF00u) | ((accent >> 16) & 0xFFu);
            u32 initial = 0;
            for (u32 p = 0; p < size * size; ++p) initial += (pixels[p] & 0xFFFFFFu) != accent_bgr;
            CHECK((pixels[0] & 0xFFFFFFu) == accent_bgr && (pixels[size * size - 1] & 0xFFFFFFu) == accent_bgr);
            CHECK(initial > 0 && initial < size * size / 2);
        }
        arena_restore(pixels_mark);
        if (info.hbmColor) DeleteObject(info.hbmColor);
        if (info.hbmMask) DeleteObject(info.hbmMask);
    }

    // The layout below is checked at 100%, whatever the monitor's scale (a
    // 250% monitor leaves no room for the whole toolbar at 1000 pixels).
    RECT unscaled = { 0, 0, 900, 600 };
    SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(96, 96), (LPARAM)&unscaled);
    settle_shell();
    CHECK(w->dpi == 96 && w->viewport.scale == 1.0f);

    // Resizing draws immediately.
    u32 frames = w->frames;
    SetWindowPos(hwnd, 0, 0, 0, 1000, 640, SWP_NOZORDER | SWP_NOACTIVATE);
    pump_messages();
    CHECK(w->frames > frames);
    CHECK(!w->render_failed && w->width > 0 && w->height > 0);
    CHECK(renderer_surface_width(w->surface) == w->width);
    settle_shell();
    CHECK(!g_app.overflowed && g_app.quads > 100);

    // No native caption: the client area starts at the top of the window.
    RECT window_rect;
    GetWindowRect(hwnd, &window_rect);
    POINT origin = { 0, 0 };
    ClientToScreen(hwnd, &origin);
    CHECK(origin.y == window_rect.top);
    CHECK(w->height < (u32)(window_rect.bottom - window_rect.top));

    printf("shell: hit tests\n");
    // Non-client hit tests come from the UI's last frame.
    const UiMetrics* m = &g_app.ui.m;
    s32 title_y = (s32)(m->title_height * 0.5f);
    s32 button_w = (s32)m->caption_button_width;
    s32 width = (s32)w->width;
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width - button_w / 2, title_y)) == HTCLOSE);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width - button_w - button_w / 2, title_y)) == HTMAXBUTTON);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width - 2 * button_w - button_w / 2, title_y)) == HTMINBUTTON);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width / 2 + 150, title_y)) == HTCAPTION);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width / 2, 1)) == HTTOP);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(width / 2, (s32)w->height / 2)) == HTCLIENT);
    // The first menu title is part of the client area.
    s32 file_x = (s32)(m->title_height + m->menu_title_padding + 4.0f);
    CHECK(SendMessageW(hwnd, WM_NCHITTEST, 0, screen_lparam(file_x, title_y)) == HTCLIENT);

    printf("shell: menus by mouse\n");
    // Menus with the mouse: View > Dark Mode switches to the light theme.
    UiId bar = w->viewport.menu_bar_id;
    CHECK(bar != 0);
    s32 view_x = 0;
    {
        const UiHitList* hits = &w->viewport.hits[w->viewport.hit_current];
        g_app.ui.id_depth = 0;
        UiId view_id = ui_id_int(&g_app.ui, bar + 2);   // File, Edit, View
        for (u32 i = 0; i < hits->count; ++i) {
            if (hits->ids[i] == view_id) view_x = (s32)(0.5f * (hits->rects[i].x0 + hits->rects[i].x1));
        }
    }
    CHECK(view_x > file_x);
    shell_click(view_x, title_y);
    CHECK(w->viewport.menu_bar_open == 2 && w->viewport.popup_count == 1);
    s32 item = (s32)m->popup_item_height;
    s32 sep = (s32)m->separator_height;
    // Solution Explorer, New Solution Explorer View, Error List, Output,
    // Terminal, Find Results, Git Changes | Navigate Backward, Navigate
    // Forward, Next Document, Previous Document | Expand All, Collapse All |
    // Zoom In, Zoom Out, Reset Zoom | Renderer Statistics, Dark Mode | Reset
    // Layout.
    const u32 view_heights[] = { (u32)item, (u32)item, (u32)item, (u32)item, (u32)item, (u32)item, (u32)item,
                                 (u32)sep,  (u32)item, (u32)item, (u32)item, (u32)item, (u32)sep,
                                 (u32)item, (u32)item, (u32)sep,  (u32)item, (u32)item, (u32)item,
                                 (u32)sep,  (u32)item, (u32)item, (u32)sep,  (u32)item };
    s32 ix, iy;
    shell_popup_item(0, view_heights, 21, &ix, &iy);
    CHECK(!g_app.ui.light);
    shell_click(ix, iy);
    CHECK(g_app.ui.light && g_app.last_command == APP_CMD_DARK_MODE);
    CHECK(w->viewport.popup_count == 0);

    printf("shell: menus by keyboard\n");
    // Menus with the keyboard: Alt, then Escape; Alt+H opens Help and Enter
    // chooses About, which shows a dialog that Enter closes.
    SendMessageW(hwnd, WM_SYSKEYDOWN, VK_MENU, 0);
    SendMessageW(hwnd, WM_SYSKEYUP, VK_MENU, 0);
    settle_shell();
    CHECK(w->viewport.menu_bar_focus == 0);
    shell_key(VK_ESCAPE);
    CHECK(w->viewport.menu_bar_focus == -1);
    set_key_down(VK_MENU, 1);
    SendMessageW(hwnd, WM_SYSKEYDOWN, 'H', 0);
    set_key_down(VK_MENU, 0);
    settle_shell();
    CHECK(w->viewport.menu_bar_open == 5);   // File, Edit, View, Git, Build, Help
    shell_key(VK_RETURN);
    CHECK(g_app.about_open && w->viewport.modal != 0);
    shell_key(VK_RETURN);
    CHECK(!g_app.about_open && w->viewport.modal == 0);

    printf("shell: shortcuts\n");
    // Shortcuts.
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_OEM_PLUS, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.code_points == 11.0f);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, '0', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.code_points == 10.0f);

    printf("shell: large document\n");
    // A large document: only visible lines are drawn; the wheel scrolls it.
    static char document[1 << 20];
    u32 length = 0;
    for (u32 line = 0; line < 20000; ++line) {
        length += (u32)snprintf(document + length, sizeof(document) - length, "line %u\tvalue = %u;\n", line, line * 7);
    }
    const char* error = 0;
    CHECK(app_open_text(STR("C:\\big.txt"), INVALID_INDEX, str_make(document, length), &error));
    AppDocument* big = app_active_document();
    CHECK(big && big->editor.line_count == 20001 && app_document_count() == 1 && !editor_dirty(&big->editor));
    settle_shell();
    CHECK(g_app.quads > 100 && g_app.quads < 20000);
    f32 line_h = ceilf(g_app.ui.font[UI_FONT_CODE].line_height);
    s32 doc_x = width - 100;
    s32 doc_y = (s32)w->height / 2;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(doc_x, doc_y));
    settle_shell();
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)(0x10000 - WHEEL_DELTA)), screen_lparam(doc_x, doc_y));
    settle_shell();
    CHECK(big->view.scroll_y == 3.0f * line_h);
    // A click puts the caret there; Page Down and Ctrl+End move it and the view.
    shell_click(doc_x, doc_y);
    CHECK(ui_has_focus(&g_app.ui, app_document_id(big)));
    u32 clicked_line = editor_line_of(&big->editor, big->editor.carets[0].head);
    CHECK(clicked_line > 3);
    shell_key(VK_NEXT);
    CHECK(editor_line_of(&big->editor, big->editor.carets[0].head) > clicked_line && big->view.scroll_y > 3.0f * line_h);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_END, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(big->editor.carets[0].head == editor_length(&big->editor) && big->view.scroll_y > 19900.0f * line_h);
    CHECK(g_app.quads < 20000);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), screen_lparam(doc_x, doc_y));
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.code_points == 11.0f);
    app_zoom(10.0f);
    // Typing edits; the tab and the title show unsaved changes; Ctrl+Z undoes.
    SendMessageW(hwnd, WM_CHAR, 'Q', 0);
    settle_shell();
    CHECK(editor_dirty(&big->editor) && editor_byte(&big->editor, editor_length(&big->editor) - 1) == 'Q');
    CHECK(app_any_unsaved());
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'Z', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(!editor_dirty(&big->editor));

    printf("shell: context menu\n");
    // Right click: the document's context menu. Go To Definition is disabled
    // in plain text, Find All References without a solution; Select All is
    // the last item.
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam(doc_x - 200, doc_y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam(doc_x - 200, doc_y));
    settle_shell();
    CHECK(w->viewport.popup_count == 1 && w->viewport.menu_bar_open == -1);
    // Go To Definition, Find All References, Rename..., Toggle Header/Source
    // File | Undo, Redo | Cut, Copy, Paste, Delete | Select All.
    const u32 context_heights[] = { (u32)item, (u32)item, (u32)item, (u32)item, (u32)sep, (u32)item, (u32)item,
                                    (u32)sep, (u32)item, (u32)item, (u32)item, (u32)item, (u32)sep, (u32)item };
    shell_popup_item(0, context_heights, 0, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 1 && g_app.definition_seq == 0);
    shell_popup_item(0, context_heights, 1, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 1 && !g_app.finder_open);
    // Rename needs a solution too.
    shell_popup_item(0, context_heights, 2, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 1 && !g_app.rename_open);
    shell_popup_item(0, context_heights, 13, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 0 && g_app.last_command == APP_CMD_SELECT_ALL);
    CHECK(editor_caret_start(&big->editor.carets[0]) == 0 && editor_caret_end(&big->editor.carets[0]) == length);
    // Ctrl+F finds in the document; Enter goes to the next match.
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'F', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_app.find_open && ui_has_focus(&g_app.ui, app_find_field_id()));
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'A', 0);
    set_key_down(VK_CONTROL, 0);
    for (const char* c = "value = 70;"; *c; ++c) SendMessageW(hwnd, WM_CHAR, (WPARAM)(u8)*c, 0);
    settle_shell();
    CHECK(ui_text_field_string(&g_app.find_field) == STR("value = 70;") && g_app.find_count == 1);
    shell_key(VK_RETURN);
    u32 found_line = editor_line_of(&big->editor, big->editor.carets[0].head);
    CHECK(found_line == 10 && editor_caret_end(&big->editor.carets[0]) - editor_caret_start(&big->editor.carets[0]) == 11);
    shell_key(VK_ESCAPE);
    CHECK(!g_app.find_open && ui_has_focus(&g_app.ui, app_document_id(big)));

    printf("shell: docking\n");
    // Dragging the Solution Explorer's tab to the window's right edge guide
    // moves it there.
    Dock* d = &g_app.dock;
    UiDock* ud = &g_app.ui_dock;
    u32 explorer = dock_find(d, APP_PANEL_EXPLORER, 0);
    s32 ex = shell_tab_x(explorer, 0);
    s32 ey = shell_tab_y(explorer);
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(ex, ey));
    settle_shell();
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam(ex, ey));
    settle_shell();
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, client_lparam(width / 2, (s32)w->height / 2));
    settle_shell();
    CHECK(ui_dock_dragging(ud) && ud->drag_panel == explorer);
    UiRect area = d->window_area[0];
    f32 guide = app_round(32.0f * m->scale);
    f32 guide_gap = app_round(4.0f * m->scale);
    s32 gx = (s32)(area.x1 - guide_gap - guide * 0.5f);
    s32 gy = (s32)app_round((area.y0 + area.y1) * 0.5f);
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, client_lparam(gx, gy));
    settle_shell();
    CHECK(ud->drop.kind == UI_DOCK_DROP_EDGE && ud->drop.side == DOCK_RIGHT);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(gx, gy));
    settle_shell();
    CHECK(!ui_dock_dragging(ud) && d->node_child[d->window_root[0]][1] == d->panel_node[explorer]);
    CHECK(shell_panel_rect(explorer).x0 > (f32)width / 2.0f && dock_validate(d));
    // View > Reset Layout puts it back, keeping the open document.
    app_execute(APP_CMD_RESET_LAYOUT);
    settle_shell();
    explorer = dock_find(d, APP_PANEL_EXPLORER, 0);
    CHECK(explorer != INVALID_INDEX && shell_panel_rect(explorer).x0 == 0.0f);
    CHECK(app_document_count() == 1 && app_active_document() == big && big->panel != INVALID_INDEX);
    CHECK(dock_find(d, APP_PANEL_WELCOME, 0) != INVALID_INDEX && dock_validate(d));
    // Renderer Statistics is a panel on the right; Auto Hide from its tab
    // menu moves it to the right strip, and the menu item closes it.
    app_execute(APP_CMD_STATISTICS);
    settle_shell();
    u32 stats = dock_find(d, APP_PANEL_STATISTICS, 0);
    CHECK(stats != INVALID_INDEX && shell_panel_rect(stats).x1 == (f32)width);
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(shell_tab_x(stats, 0), shell_tab_y(stats)));
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam(shell_tab_x(stats, 0), shell_tab_y(stats)));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam(shell_tab_x(stats, 0), shell_tab_y(stats)));
    settle_shell();
    CHECK(w->viewport.popup_count == 1 && g_app.context_panel == stats);
    shell_tab_menu_click(SHELL_TAB_AUTO_HIDE);
    CHECK(d->panel_hidden[stats] == DOCK_RIGHT + 1 && d->window_area[0].x1 < (f32)width && dock_validate(d));
    app_execute(APP_CMD_STATISTICS);
    settle_shell();
    CHECK(dock_find(d, APP_PANEL_STATISTICS, 0) == INVALID_INDEX && d->window_area[0].x1 == (f32)width);
    // The layout is saved and loaded with the tool panels where they were.
    CHECK(dock_place_edge(d, explorer, 0, DOCK_BOTTOM, 0.3f));
    CHECK(app_layout_save());
    app_execute(APP_CMD_RESET_LAYOUT);
    app_layout_load();
    app_place_document_panels();
    settle_shell();
    explorer = dock_find(d, APP_PANEL_EXPLORER, 0);
    CHECK(explorer != INVALID_INDEX && shell_panel_rect(explorer).y0 > (f32)w->height / 2.0f);
    CHECK(app_active_document() == big && dock_validate(d));
    app_execute(APP_CMD_RESET_LAYOUT);
    settle_shell();

    printf("shell: floating windows\n");
    // A tab dropped where nothing docks floats in a window of its own: just
    // below the main window (moved to the screen's corner first).
    SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    settle_shell();
    RECT main_rect;
    GetWindowRect(hwnd, &main_rect);
    POINT drop_point = { main_rect.left + 150, main_rect.bottom + 30 };
    POINT drop_client = drop_point;
    ScreenToClient(hwnd, &drop_client);
    app_execute(APP_CMD_STATISTICS);
    settle_shell();
    stats = dock_find(d, APP_PANEL_STATISTICS, 0);
    s32 sx = shell_tab_x(stats, 0);
    s32 sy = shell_tab_y(stats);
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(sx, sy));
    settle_shell();
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam(sx, sy));
    settle_shell();
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, client_lparam(drop_client.x, drop_client.y));
    settle_shell();
    CHECK(ui_dock_dragging(ud) && !ud->drag_inside);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(drop_client.x, drop_client.y));
    settle_shell();
    u32 floating = dock_panel_window(d, stats);
    CHECK(floating != INVALID_INDEX && floating != 0 && d->window_used[floating] && dock_validate(d));
    Win32Window* fw = floating < DOCK_MAX_WINDOWS ? &g_app.floats[floating] : &g_app.window;
    CHECK(fw->hwnd && GetWindow(fw->hwnd, GW_OWNER) == hwnd && fw->frames > 0 && !fw->render_failed);
    RECT frect;
    GetWindowRect(fw->hwnd, &frect);
    CHECK(frect.left < drop_point.x && frect.top <= drop_point.y && frect.right > drop_point.x);
    CHECK(d->window_x[floating] == frect.left && d->window_y[floating] == frect.top);
    // Its tab dragged back over the main window docks it into the documents
    // group there (the drag crosses windows; the window under the mouse
    // shows the guides).
    if (fw->hwnd) {
        HWND fh = fw->hwnd;
        s32 fx2 = shell_tab_x(stats, 0);
        s32 fy2 = shell_tab_y(stats);
        SendMessageW(fh, WM_MOUSEMOVE, 0, client_lparam(fx2, fy2));
        settle_shell();
        SendMessageW(fh, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam(fx2, fy2));
        settle_shell();
        u32 group = big->panel != INVALID_INDEX ? d->panel_node[big->panel] : INVALID_INDEX;
        require(group != INVALID_INDEX, "documents group");
        UiRect gr = d->node_rect[group];
        POINT target = { (LONG)app_round((gr.x0 + gr.x1) * 0.5f), (LONG)app_round((gr.y0 + gr.y1) * 0.5f) };
        ClientToScreen(hwnd, &target);
        ScreenToClient(fh, &target);
        SendMessageW(fh, WM_MOUSEMOVE, MK_LBUTTON, client_lparam(target.x, target.y));
        settle_shell();
        CHECK(ui_dock_dragging(ud) && ud->drag_window == 0 && g_app.drag_target == 0);
        CHECK(ud->drop.kind == UI_DOCK_DROP_GROUP && ud->drop.node == group && ud->drop.side == DOCK_CENTER);
        SendMessageW(fh, WM_LBUTTONUP, 0, client_lparam(target.x, target.y));
        settle_shell();
        CHECK(!ui_dock_dragging(ud) && d->panel_node[stats] == group && !d->window_used[floating]);
        CHECK(g_app.floats[floating].hwnd == 0 && g_app.drag_target == INVALID_INDEX && dock_validate(d));
    }
    // Moving a floating window by its caption over a guide docks it.
    floating = dock_float(d, stats, drop_point.x, drop_point.y, 400, 300);
    app_sync_windows();
    settle_shell();
    CHECK(floating != INVALID_INDEX && g_app.floats[floating].hwnd != 0);
    if (floating != INVALID_INDEX && g_app.floats[floating].hwnd) {
        POINT left_guide = { (LONG)(d->window_area[0].x0 + guide_gap + guide * 0.5f),
                             (LONG)app_round((d->window_area[0].y0 + d->window_area[0].y1) * 0.5f) };
        ClientToScreen(hwnd, &left_guide);
        app_float_move(floating, left_guide);
        CHECK(ud->drag_window == 0 && ud->drop.kind == UI_DOCK_DROP_EDGE && ud->drop.side == DOCK_LEFT);
        app_float_move_end(floating);
        settle_shell();
        CHECK(dock_panel_window(d, stats) == 0 && shell_panel_rect(stats).x0 == 0.0f && !d->window_used[floating]);
        CHECK(g_app.floats[floating].hwnd == 0 && !ui_dock_dragging(ud) && dock_validate(d));
    }
    // Floating windows are part of the saved layout.
    floating = dock_float(d, stats, drop_point.x, drop_point.y, 420, 310);
    app_sync_windows();
    settle_shell();
    CHECK(app_layout_save());
    app_execute(APP_CMD_RESET_LAYOUT);
    settle_shell();
    CHECK(floating != INVALID_INDEX && g_app.floats[floating].hwnd == 0);
    app_layout_load();
    app_place_document_panels();
    app_sync_windows();
    settle_shell();
    stats = dock_find(d, APP_PANEL_STATISTICS, 0);
    floating = dock_panel_window(d, stats);
    CHECK(floating != INVALID_INDEX && floating != 0 && g_app.floats[floating].hwnd != 0);
    CHECK(floating != INVALID_INDEX && d->window_w[floating] == 420 && d->window_h[floating] == 310);
    // Closing a floating window closes its tool panels.
    if (floating != INVALID_INDEX && floating != 0) {
        SendMessageW(g_app.floats[floating].hwnd, WM_CLOSE, 0, 0);
        settle_shell();
        CHECK(dock_find(d, APP_PANEL_STATISTICS, 0) == INVALID_INDEX && g_app.floats[floating].hwnd == 0);
    }
    app_execute(APP_CMD_RESET_LAYOUT);
    settle_shell();
    DeleteFileW(g_app.layout_file);

    test_shell_solution();
    test_shell_folder();
    test_shell_build();
    test_shell_create();
    test_shell_git();

    printf("shell: dpi change\n");
    // Moving to a 150% monitor rescales the layout and resizes the window.
    RECT suggested = { 0, 0, 1350, 900 };
    SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(144, 144), (LPARAM)&suggested);
    settle_shell();
    CHECK(w->dpi == 144 && w->viewport.scale == 1.5f);
    CHECK(g_app.ui.m.title_height == 48.0f);
    CHECK(!w->render_failed);

    printf("shell: steady state\n");
    // Steady state: once glyphs are cached, building frames rasterizes
    // nothing, uses the same memory and never touches the heap.
    settle_shell();
    u32 rasterized = 0;
    f64 best_build = 1e9;
    u64 frame_bytes = 0;
    for (u32 i = 0; i < 22; ++i) {
        if (i == 2) rasterized = g_app.atlas.stats.rasterized;
        u64 start = platform_ticks();
        Arena* frame = ui_memory_next_frame(&g_app.ui_memory);
        glyph_atlas_begin_frame(&g_app.atlas);
        CHECK(ui_begin_frame(&g_app.ui, &w->viewport, &g_app.atlas, &g_app.ui_memory.scratch, frame, APP_QUAD_CAPACITY));
        app_build_ui(&g_app.ui, ui_rect(0.0f, 0.0f, (f32)w->width, (f32)w->height));
        ui_end_frame(&g_app.ui);
        f64 ms = platform_ticks_to_ms(platform_ticks() - start);
        if (i < 2) continue;
        if (ms < best_build) best_build = ms;
        if (i == 2) frame_bytes = frame->used;
        CHECK(frame->used == frame_bytes);
    }
    CHECK(g_app.atlas.stats.rasterized == rasterized);
    // The window is visible, so Direct3D and DWM threads may be allocating
    // on the process heap while this runs. Frame building allocating would
    // show in every attempt; their background work does not.
    b32 heap_steady = 0;
    for (u32 attempt = 0; attempt < 5 && !heap_steady; ++attempt) {
        Sleep(100);
        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        for (u32 i = 0; i < 10; ++i) {
            Arena* frame = ui_memory_next_frame(&g_app.ui_memory);
            glyph_atlas_begin_frame(&g_app.atlas);
            CHECK(ui_begin_frame(&g_app.ui, &w->viewport, &g_app.atlas, &g_app.ui_memory.scratch, frame,
                                 APP_QUAD_CAPACITY));
            app_build_ui(&g_app.ui, ui_rect(0.0f, 0.0f, (f32)w->width, (f32)w->height));
            ui_end_frame(&g_app.ui);
        }
        platform_memory_counters(&after);
        heap_steady = after.heap_bytes == before.heap_bytes;
    }
    CHECK(heap_steady);
    printf("shell frame build: best %.3f ms (%u quads)\n", best_build, g_app.quads);
#if defined(NDEBUG)
    CHECK(best_build < 2.0);
#endif

    printf("shell: minimize\n");
    // Minimizing stops drawing until the window is shown again.
    ShowWindow(hwnd, SW_MINIMIZE);
    pump_messages();
    CHECK(w->occluded);
    ShowWindow(hwnd, SW_RESTORE);
    pump_messages();
    CHECK(!w->occluded);

    printf("shell: maximize button\n");
    // A press on a caption button takes the mouse, and Windows then reports
    // that it left the caption. A frame drawn before the button goes up must
    // still see the press on the button, wherever the window is.
    SetWindowPos(hwnd, 0, 300, 200, 1000, 640, SWP_NOZORDER | SWP_NOACTIVATE);
    pump_messages();
    settle_shell();
    CHECK(!IsZoomed(hwnd));
    width = (s32)w->width;
    title_y = (s32)(g_app.ui.m.title_height * 0.5f);
    button_w = (s32)g_app.ui.m.caption_button_width;
    s32 maximize_x = width - button_w - button_w / 2;
    SendMessageW(hwnd, WM_NCMOUSEMOVE, HTMAXBUTTON, screen_lparam(maximize_x, title_y));
    settle_shell();
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTMAXBUTTON, screen_lparam(maximize_x, title_y));
    SendMessageW(hwnd, WM_NCMOUSELEAVE, 0, 0);
    settle_shell();
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(maximize_x, title_y));
    settle_shell();
    pump_messages();
    CHECK(g_app.last_command == APP_CMD_MAXIMIZE);
    CHECK(IsZoomed(hwnd));
    ShowWindow(hwnd, SW_RESTORE);
    pump_messages();
    CHECK(!IsZoomed(hwnd));

    printf("shell: release outside\n");
    // A press dragged out of the window and released there leaves the
    // window, though the leave that came while it held the mouse was ignored.
    settle_shell();
    RECT outside_rect;
    GetWindowRect(hwnd, &outside_rect);
    POINT outside = { outside_rect.left - 40, outside_rect.top + 100 };
    POINT cursor = {};
    SetCursorPos(outside.x, outside.y);
    GetCursorPos(&cursor);
    if (cursor.x == outside.x && cursor.y == outside.y && WindowFromPoint(cursor) != hwnd) {
        s32 status_y = (s32)w->height - 3;
        POINT outside_client = outside;
        ScreenToClient(hwnd, &outside_client);
        SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam((s32)w->width / 2, status_y));
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam((s32)w->width / 2, status_y));
        settle_shell();
        CHECK(GetCapture() == hwnd);
        // Every leave that comes while the window holds the mouse is ignored.
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, client_lparam(outside_client.x, outside_client.y));
        pump_messages();
        CHECK(w->viewport.input.mouse_inside);
        SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(outside_client.x, outside_client.y));
        CHECK(GetCapture() != hwnd);
        // Windows works out which window the mouse is over on its own input
        // thread, so the leave can come a little after the button goes up.
        for (u32 i = 0; i < 200 && w->viewport.input.mouse_inside; ++i) {
            pump_messages();
            if (w->viewport.input.mouse_inside) Sleep(10);
        }
        settle_shell();
        CHECK(!w->viewport.input.mouse_inside);
    } else {
        printf("shell: release outside skipped (the cursor cannot be moved off the window)\n");
    }

    printf("shell: close button\n");
    // The close button closes the window through the app: the layout is
    // saved and the process ends once the open tabs are saved (on the
    // session thread; the window keeps working meanwhile), with nothing torn
    // down first.
    settle_shell();
    width = (s32)w->width;
    title_y = (s32)(g_app.ui.m.title_height * 0.5f);
    button_w = (s32)g_app.ui.m.caption_button_width;
    s32 close_x = width - button_w / 2;
    SendMessageW(hwnd, WM_NCMOUSEMOVE, HTCLOSE, screen_lparam(close_x, title_y));
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCLOSE, screen_lparam(close_x, title_y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(close_x, title_y));
    settle_shell();
    pump_messages();
    CHECK(g_app.last_command == APP_CMD_CLOSE);
    for (u32 i = 0; i < 500 && g_terminations == 0; ++i) {
        pump_messages();
        Sleep(10);
    }
    CHECK(g_terminations == 1 && !g_app.exit_pending);
    CHECK(GetFileAttributesW(g_app.layout_file) != INVALID_FILE_ATTRIBUTES);
    DeleteFileW(g_app.layout_file);
    DeleteFileW(g_app.recent_file);
}

// Opens a solution from the recent list `runs` times in a visible window
// (hardware renderer) and reports how long each open took until the
// solution was shown; each must take less than 500 ms. The user's recent list
// and layout are left alone.
static void benchmark_solution(const char* path, u32 runs) {
    require(app_init(GetModuleHandleW(0), 0, 0, SW_SHOWNOACTIVATE), "application");
    wchar_t temp_dir[MAX_PATH];
    GetTempPathW(MAX_PATH, temp_dir);
    swprintf(g_app.recent_file, MAX_PATH + 64, L"%lsjooballin_benchmark_recent.ini", temp_dir);
    swprintf(g_app.layout_file, MAX_PATH + 64, L"%lsjooballin_benchmark_layout.txt", temp_dir);
    Workspace* ws = &g_app.workspace;
    f64 sum = 0.0, minimum = 0.0, maximum = 0.0;
    for (u32 i = 0; i < runs; ++i) {
        if (i && g_app.search_ready) search_index_wait(&g_app.search);
        recent_add(&g_app.recent, str_cstr(path));
        app_execute(APP_CMD_RECENT_BASE);
        require(shell_wait_workspace() && workspace_ready(ws), "solution load");
        CHECK(!ws->sol.truncated && !ws->tree.truncated);
        f64 ready = ws->ready_ms;
        if (!i || ready < minimum) minimum = ready;
        if (!i || ready > maximum) maximum = ready;
        sum += ready;
        printf("open %u: ready %.2f ms (load %.2f, tree %.2f, index setup %.2f)\n", i + 1, ready, ws->sol.load_ms,
               ws->tree_ms, ws->index_setup_ms);
        CHECK(ready < 500.0);
    }
    printf("%u recent-list opens: ready min %.2f avg %.2f max %.2f ms (budget <500 ms)\n", runs, minimum,
           sum / (f64)MAX(runs, 1u), maximum);
    DeleteFileW(g_app.recent_file);
    DeleteFileW(g_app.layout_file);
}

// The IDE opens maximized however it was started: from Visual Studio's
// debugger (SW_SHOWDEFAULT), the Start menu shortcut or Explorer
// (SW_SHOWNORMAL), or anything else asking for a normal window. A launcher
// that asks for a minimized or hidden start gets it.
static void test_start_maximized(void) {
    CHECK(app_start_show(SW_SHOWDEFAULT) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOWNORMAL) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOW) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOWNA) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOWNOACTIVATE) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_RESTORE) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOWMAXIMIZED) == SW_SHOWMAXIMIZED);
    CHECK(app_start_show(SW_SHOWMINNOACTIVE) == SW_SHOWMINNOACTIVE);
    CHECK(app_start_show(SW_SHOWMINIMIZED) == SW_SHOWMINIMIZED);
    CHECK(app_start_show(SW_MINIMIZE) == SW_MINIMIZE);
    CHECK(app_start_show(SW_HIDE) == SW_HIDE);
}

// The exe carries the app mark as its first icon, the one Explorer, the
// Start menu shortcut and a taskbar button started from that shortcut show:
// the accent square with the light initial, at the small, large and jumbo
// sizes, with an alpha channel.
static void test_exe_icon(void) {
    HMODULE exe = LoadLibraryExA(JOOBALLIN_IDE_EXE, 0, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    CHECK(exe != 0);
    if (!exe) return;
    HRSRC group_info = FindResourceW(exe, MAKEINTRESOURCEW(1), RT_GROUP_ICON);
    HGLOBAL group_data = group_info ? LoadResource(exe, group_info) : 0;
    const u8* group = group_data ? (const u8*)LockResource(group_data) : 0;
    DWORD group_size = group_info ? SizeofResource(exe, group_info) : 0;
    CHECK(group && group_size >= 6);
    if (group && group_size >= 6) {
        // GRPICONDIR: reserved, type 1, count; 14 byte entries follow.
        u32 count = (u32)group[4] | ((u32)group[5] << 8);
        CHECK(group[2] == 1 && group[3] == 0 && count > 0 && 6 + 14 * count <= group_size);
        b32 sizes[3] = { 0, 0, 0 };   // 16, 32, 256
        for (u32 i = 0; i < count && 6 + 14 * (i + 1) <= group_size; ++i) {
            const u8* e = group + 6 + 14 * i;
            u32 bits = (u32)e[6] | ((u32)e[7] << 8);
            CHECK(bits == 32);
            if (e[0] == 16) sizes[0] = 1;
            if (e[0] == 32) sizes[1] = 1;
            if (e[0] == 0) sizes[2] = 1;
        }
        CHECK(sizes[0] && sizes[1] && sizes[2]);
        int id = LookupIconIdFromDirectoryEx((PBYTE)group, TRUE, 32, 32, LR_DEFAULTCOLOR);
        HRSRC icon_info = id ? FindResourceW(exe, MAKEINTRESOURCEW(id), RT_ICON) : 0;
        HGLOBAL icon_data = icon_info ? LoadResource(exe, icon_info) : 0;
        const u8* icon = icon_data ? (const u8*)LockResource(icon_data) : 0;
        DWORD icon_size = icon_info ? SizeofResource(exe, icon_info) : 0;
        CHECK(icon && icon_size >= sizeof(BITMAPINFOHEADER) + 32 * 32 * 4);
        if (icon && icon_size >= sizeof(BITMAPINFOHEADER) + 32 * 32 * 4) {
            BITMAPINFOHEADER header;
            memcpy(&header, icon, sizeof(header));
            CHECK(header.biSize == sizeof(header) && header.biWidth == 32 && header.biHeight == 64 &&
                  header.biBitCount == 32);
            static Ui ui;
            ui_set_theme(&ui, 0);
            u32 accent = ui.colors.accent;
            const u8* rows = icon + sizeof(header);
            u32 initial = 0, opaque = 0;
            for (u32 p = 0; p < 32 * 32; ++p) {
                const u8* q = rows + p * 4;
                b32 is_accent = (u32)q[0] == ((accent >> 16) & 0xFF) && (u32)q[1] == ((accent >> 8) & 0xFF) &&
                                (u32)q[2] == (accent & 0xFF);
                initial += !is_accent;
                opaque += q[3] == 255;
            }
            // The square fills the icon edge to edge; the initial covers part of it.
            CHECK((u32)rows[0] == ((accent >> 16) & 0xFF) && (u32)rows[1] == ((accent >> 8) & 0xFF) &&
                  (u32)rows[2] == (accent & 0xFF));
            CHECK(initial > 0 && initial < 32 * 32 / 2);
            CHECK(opaque == 32 * 32);
        }
    }
    FreeLibrary(exe);
}

// Runs the IDE's Jump List helper with `input`; returns its exit code (-1
// when it did not run) and its output in `output`.
static int test_jump_list_helper_run(const char* input, char* output, u32 capacity, u32* length) {
    *length = 0;
    char line[4096];
    u32 n = 0;
    line[0] = 0;
    // An AppUserModelID of the tests' own: the list of the IDE the user runs
    // is never written, and nobody can remove items from this one.
    if (!platform_append_argument(line, &n, sizeof(line), STR(JOOBALLIN_IDE_EXE)) ||
        !platform_append_argument(line, &n, sizeof(line), STR("--jump-list")) ||
        !platform_append_argument(line, &n, sizeof(line), STR("Jooballin.Tests.JumpList"))) {
        return -1;
    }
    static u8 scratch_block[KB(64)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "jump list");
    PlatformProcess process;
    memset(&process, 0, sizeof(process));
    if (!platform_process_start(&process, &scratch, str_make(line, n), STR(""),
                                PLATFORM_PROCESS_CAPTURE | PLATFORM_PROCESS_INPUT)) {
        return -1;
    }
    u32 input_length = (u32)strlen(input);
    if (input_length) platform_process_write(&process, input, input_length);
    platform_process_close_input(&process);
    u64 start = platform_ticks();
    for (;;) {
        b32 finished = 0;
        char buffer[4096];
        u32 got = platform_process_read(&process, buffer, sizeof(buffer), 100, &finished);
        u32 room = capacity - *length;
        u32 take = MIN(got, room);
        memcpy(output + *length, buffer, take);
        *length += take;
        if (finished) break;
        if (platform_ticks_to_ms(platform_ticks() - start) > 30000) platform_process_kill(&process);
    }
    s32 code = -1;
    if (!platform_process_wait(&process, 0xFFFFFFFFu, &code)) code = -1;
    platform_process_close(&process);
    return code;
}

// The taskbar's Jump List: the IDE's exe writes it in its helper mode
// (jumplist.h), here for an AppUserModelID no taskbar button has, so the
// user's own list is left alone. Nothing was removed from it, so nothing is
// reported; an empty list (what the IDE writes with no recent solutions) is
// written too, which also leaves the test's list empty.
static void test_jump_list_helper(void) {
    printf("jump list helper\n");
    char output[4096];
    u32 length = 0;
    CHECK(test_jump_list_helper_run("C:\\Code\\Game\\Game.slnx\nD:\\Old.sln\nrelative.sln\n", output,
                                    sizeof(output), &length) == 0);
    CHECK(length == 0);
    CHECK(test_jump_list_helper_run("", output, sizeof(output), &length) == 0);
    CHECK(length == 0);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--fake-msbuild") == 0) return fake_msbuild(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-program") == 0) return fake_program(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-raddbg") == 0) return fake_raddbg(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--fake-shell") == 0) return fake_shell();
    // Unbuffered, so a test that hangs still shows how far it got.
    setvbuf(stdout, 0, _IONBF, 0);
    const u64 size = MB(96);
    void* block = platform_alloc_block(size);
    require(block != 0, "test memory");
    arena_init(&g_arena, block, size, "app tests");
    if (argc > 2 && strcmp(argv[1], "--benchmark") == 0) {
        u32 runs = argc > 3 ? (u32)MAX(atoi(argv[3]), 1) : 10u;
        benchmark_solution(argv[2], runs);
        platform_free_block(block, size);
        printf("%d checks, %d failures\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }
    u32 font_size = test_font_build(g_font_data, sizeof(g_font_data));
    require(font_size > 0 && font_init(&g_font, g_font_data, font_size, 0), "test font");

    test_warp_matches_reference_renderer();
    test_window_surfaces();
    test_shell_window();
    test_exe_icon();
    test_start_maximized();
    test_jump_list_helper();

    platform_free_block(block, size);
    CHECK(g_dialogs == 0);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
