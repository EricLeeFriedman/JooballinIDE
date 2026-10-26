// gpu_tests.cpp - Direct3D 11 renderer and GPU shell tests (Windows).
//
// Rendering runs on WARP, the Windows software rasterizer, so results do not
// depend on the GPU or driver of the machine running the tests. Pixels must
// match the golden images produced by the software reference renderer
// (render_cpu.h), which defines the rendering rules for every backend.
#include <windows.h>
#include <stdio.h>

static int g_dialogs;

static int test_message_box(HWND, LPCWSTR text, LPCWSTR, UINT) {
    ++g_dialogs;
    printf("Unexpected GUI dialog: %ls\n", text);
    return IDOK;
}

#define MessageBoxW test_message_box
#include "../src/gpu_main.cpp"
#undef MessageBoxW

#include "render_cpu.h"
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
    wc.lpszClassName = L"JooballinGpuTestWindow";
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
// GPU shell

static void render_shell(void) {
    win32_window_render(&g_gpu.window);
    pump_messages();
}

// Renders until the UI settles and posted commands ran.
static void settle_shell(void) {
    for (u32 i = 0; i < 16; ++i) {
        render_shell();
        if (!g_gpu.window.dirty) break;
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
    ClientToScreen(g_gpu.window.hwnd, &pt);
    return MAKELPARAM((WORD)(s16)pt.x, (WORD)(s16)pt.y);
}

static void shell_click(s32 x, s32 y) {
    HWND hwnd = g_gpu.window.hwnd;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(x, y));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, client_lparam(x, y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(x, y));
    settle_shell();
}

static void shell_key(WPARAM vk) {
    SendMessageW(g_gpu.window.hwnd, WM_KEYDOWN, vk, 0);
    settle_shell();
}

// Center of item `index` of popup `level` as last drawn.
static void shell_popup_item(u32 level, const u32* heights, u32 index, s32* x, s32* y) {
    const UiPopup* popup = &g_gpu.window.viewport.popups[level];
    f32 top = popup->rect.y0 + g_gpu.ui.m.popup_padding;
    for (u32 i = 0; i < index; ++i) top += (f32)heights[i];
    *x = (s32)(0.5f * (popup->rect.x0 + popup->rect.x1));
    *y = (s32)(top + 0.5f * (f32)heights[index]);
}

// ---------------------------------------------------------------------------
// GPU shell with a solution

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

// Pumps messages until the solution load ends (or 20 seconds pass).
static b32 shell_wait_workspace(void) {
    for (u32 i = 0; i < 2000; ++i) {
        pump_messages();
        if (!g_gpu.workspace.thread_running && g_gpu.workspace.state != WORKSPACE_LOADING) {
            settle_shell();
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static u32 shell_find_node(const char* label) {
    Tree* tree = &g_gpu.workspace.tree;
    for (u32 i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].label == str_cstr(label)) return i;
    }
    return INVALID_INDEX;
}

// Scrolls a tree row into view and returns its center in the window.
static void shell_tree_row(u32 row, s32* x, s32* y) {
    g_gpu.tree.reveal = row;
    g_gpu.window.dirty = 1;
    settle_shell();
    const UiMetrics* m = &g_gpu.ui.m;
    f32 top = m->title_height + m->tab_height;
    *x = (s32)(m->padding + 4.0f * m->indent);
    *y = (s32)(top + ((f32)row + 0.5f) * m->row_height - floorf(g_gpu.tree.scroll));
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
    for (const char* c = text; *c; ++c) SendMessageW(g_gpu.window.hwnd, WM_CHAR, (WPARAM)(u8)*c, 0);
    settle_shell();
}

// Pumps until the finder has at least `count` results and is done searching.
static b32 shell_wait_finder(u32 count) {
    for (u32 i = 0; i < 1000; ++i) {
        pump_messages();
        g_gpu.window.dirty = 1;
        settle_shell();
        if (g_gpu.finder.count >= count && !g_gpu.finder.searching) return 1;
        Sleep(10);
    }
    return 0;
}

static void test_shell_solution(void) {
    Win32Window* w = &g_gpu.window;
    HWND hwnd = w->hwnd;
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wchar_t name[64];
    swprintf(name, 64, L"jooballin_gpu_solution_%llu", (unsigned long long)platform_ticks());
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
    CHECK(shell_write_file(dir, L"notes.txt", "notes\n"));
    CHECK(shell_write_file(dir, L"logo.png", "not really a png"));
    wchar_t sln[MAX_PATH];
    swprintf(sln, MAX_PATH, L"%ls\\Game.slnx", dir);

    printf("shell: load a solution\n");
    gpu_open_path(sln);
    CHECK(g_gpu.workspace.state == WORKSPACE_LOADING);
    settle_shell();
    require(shell_wait_workspace(), "solution load");
    Workspace* ws = &g_gpu.workspace;
    CHECK(workspace_ready(ws) && ws->tree.count > 300);
    CHECK(ws->explorer.row_count >= 2 && g_gpu.tree.selected == 0 && g_gpu.selected_node == 0);
    CHECK(g_gpu.recent.count >= 1 && str_find(recent_get(&g_gpu.recent, 0), STR("Game.slnx"), 0) != INVALID_INDEX);
    CHECK(GetFileAttributesW(g_gpu.recent_file) != INVALID_FILE_ATTRIBUTES);
    char status[512];
    workspace_status(ws, status, sizeof(status));
    CHECK(strncmp(status, "1 of 1 projects loaded", 22) == 0);
    // The solution's details show until something else is selected.
    CHECK(g_gpu.active_tab == -1 && g_gpu.details_node == 0);
    CHECK(str_find(str_make(g_gpu.details, g_gpu.details_length), STR("Kind: Solution"), 0) != INVALID_INDEX);
    CHECK(!g_gpu.overflowed);

    printf("shell: explorer keyboard\n");
    // The explorer has the focus: Down selects the configurations group,
    // End the project, Right expands it.
    shell_key(VK_DOWN);
    CHECK(g_gpu.tree.selected == 1 && ws->tree.nodes[g_gpu.selected_node].kind == NODE_GROUP);
    CHECK(str_find(str_make(g_gpu.details, g_gpu.details_length), STR("Kind: Group"), 0) != INVALID_INDEX);
    shell_key(VK_END);
    CHECK(g_gpu.tree.selected == ws->explorer.row_count - 1 && ws->tree.nodes[g_gpu.selected_node].kind == NODE_PROJECT);
    CHECK(str_find(str_make(g_gpu.details, g_gpu.details_length), STR("Kind: Project"), 0) != INVALID_INDEX);
    u32 rows = ws->explorer.row_count;
    if (!explorer_is_expanded(&ws->explorer, g_gpu.selected_node)) {
        shell_key(VK_RIGHT);
        CHECK(ws->explorer.row_count > rows);
    }

    printf("shell: open a file from the tree\n");
    gpu_execute(GPU_CMD_EXPAND_ALL);
    settle_shell();
    CHECK(ws->explorer.row_count == ws->tree.count);
    u32 header = shell_find_node("Widget.h");
    require(header != INVALID_INDEX, "Widget.h node");
    s32 rx, ry;
    shell_tree_row(explorer_row(&ws->explorer, header), &rx, &ry);
    shell_click(rx, ry);
    CHECK(g_gpu.selected_node == header && g_gpu.tab_count == 1 && g_gpu.active_tab == 0);
    GpuDocument* doc = gpu_active_document();
    CHECK(doc && doc->node == header && doc->editor.line_count == 5);
    CHECK(doc && editor_text(&doc->editor) == STR("#pragma once\nstruct Widget {\n    int width;\n};\n"));
    // Selecting it again keeps the one tab.
    shell_click(rx, ry);
    CHECK(g_gpu.tab_count == 1);
    // A file that is not text shows its details instead.
    u32 logo = shell_find_node("logo.png");
    require(logo != INVALID_INDEX, "logo.png node");
    shell_tree_row(explorer_row(&ws->explorer, logo), &rx, &ry);
    shell_click(rx, ry);
    CHECK(g_gpu.selected_node == logo && g_gpu.active_tab == -1 && g_gpu.tab_count == 1);
    CHECK(str_find(str_make(g_gpu.details, g_gpu.details_length), STR("Item Type: Image"), 0) != INVALID_INDEX);
    // A listed file that does not exist explains why it is not shown.
    u32 missing = shell_find_node("file_007.cpp");
    require(missing != INVALID_INDEX, "file_007.cpp node");
    shell_tree_row(explorer_row(&ws->explorer, missing), &rx, &ry);
    shell_click(rx, ry);
    CHECK(g_gpu.active_tab == -1 && g_gpu.details_node == missing && g_gpu.details_error != 0);
    // Clicking the tab shows the document again; Ctrl+W closes it.
    const UiMetrics* m = &g_gpu.ui.m;
    s32 tab_x = (s32)(gpu_round(g_gpu.explorer_width * m->scale) + m->splitter + m->padding + m->icon_size);
    s32 tab_y = (s32)(m->title_height + m->tab_height * 0.5f);
    shell_click(tab_x, tab_y);
    CHECK(g_gpu.active_tab == 0);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.tab_count == 0 && g_gpu.active_tab == -1);

    printf("shell: finder\n");
    // Wait for the symbol index so every finder mode has its data.
    for (u32 i = 0; i < 2000; ++i) {
        SearchProgress progress;
        search_progress(&g_gpu.search, &progress);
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
    CHECK(g_gpu.finder_open && g_gpu.finder.mode == SEARCH_FILES && w->viewport.menu_bar_open < 0);
    CHECK(ui_has_focus(&g_gpu.ui, gpu_finder_field_id()));
    shell_type("widg");
    CHECK(ui_text_field_string(&g_gpu.finder_field) == STR("widg"));
    CHECK(shell_wait_finder(1));
    CHECK(finder_cell(&g_gpu.finder, &g_gpu.search, 0, 0, g_cell, sizeof(g_cell)) == STR("Widget.h"));
    shell_key(VK_RETURN);
    CHECK(!g_gpu.finder_open && g_gpu.tab_count == 1 && g_gpu.selected_node == header);
    CHECK(g_gpu.tree.selected == explorer_row(&ws->explorer, header));
    // Find in Files: the match is highlighted and scrolled into view.
    gpu_execute(GPU_CMD_FIND_IN_FILES);
    settle_shell();
    CHECK(g_gpu.finder_open && g_gpu.finder.mode == SEARCH_FIND_ALL && g_gpu.finder_field.length == 0);
    shell_type("int width");
    CHECK(shell_wait_finder(1));
    shell_key(VK_RETURN);
    doc = gpu_active_document();
    // The match is selected: "int width" on line 3.
    CHECK(doc && doc->node == header && doc->editor.carets[0].anchor == 33 && doc->editor.carets[0].head == 42);
    // Find All References from the document's context menu on "Widget".
    s32 code_x = (s32)(gpu_round(g_gpu.explorer_width * m->scale) + m->splitter);
    const DrawFont* code = &g_gpu.ui.font[UI_FONT_CODE];
    f32 line_h = ceilf(code->line_height);
    f32 gutter = gpu_round(3.0f * ui_text_width(&g_gpu.ui, UI_FONT_CODE, STR("0")) + 2.0f * m->padding);
    f32 word_x = (f32)code_x + gutter + m->padding * 0.5f + ui_text_width(&g_gpu.ui, UI_FONT_CODE, STR("struct Wid"));
    f32 word_y = m->title_height + m->tab_height + m->padding * 0.5f + 1.5f * line_h;
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam((s32)word_x, (s32)word_y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam((s32)word_x, (s32)word_y));
    settle_shell();
    char word[64];
    CHECK(gpu_caret_word(word, sizeof(word)) && strcmp(word, "Widget") == 0 && w->viewport.popup_count == 1);
    const u32 first_item[] = { (u32)m->popup_item_height };
    s32 fx, fy;
    shell_popup_item(0, first_item, 0, &fx, &fy);
    shell_click(fx, fy);
    CHECK(g_gpu.finder_open && g_gpu.finder.mode == SEARCH_REFERENCES &&
          ui_text_field_string(&g_gpu.finder_field) == STR("Widget"));
    CHECK(shell_wait_finder(1));
    // Escape closes it and gives the keyboard back to the document.
    shell_key(VK_ESCAPE);
    CHECK(!g_gpu.finder_open && ui_has_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("document"))));
    // A click outside closes it too.
    gpu_execute(GPU_CMD_GOTO_SYMBOL);
    settle_shell();
    CHECK(g_gpu.finder_open && g_gpu.finder.mode == SEARCH_SYMBOLS);
    shell_click(5, (s32)w->height - (s32)m->status_height / 2);   // the status bar
    CHECK(!g_gpu.finder_open);
    gpu_execute(GPU_CMD_CLOSE_TAB);
    settle_shell();
    CHECK(g_gpu.tab_count == 0);

    printf("shell: expanded tree frame\n");
    // Every node visible: frames still cost only the visible rows.
    shell_tree_row(ws->explorer.row_count - 1, &rx, &ry);
    CHECK(g_gpu.tree.scroll > 0.0f && !g_gpu.overflowed && g_gpu.quads < 20000);
    printf("expanded tree: %u rows, frame build %.3f ms (%u quads)\n", ws->explorer.row_count, g_gpu.build_ms,
           g_gpu.quads);
    gpu_execute(GPU_CMD_COLLAPSE_ALL);
    settle_shell();
    CHECK(ws->explorer.row_count < 10 && g_gpu.tree.selected != INVALID_INDEX);

    printf("shell: edit and save\n");
    // Editing marks the document; Ctrl+S writes it.
    gpu_select_node(header);
    settle_shell();
    doc = gpu_active_document();
    require(doc && doc->node == header, "Widget.h tab");
    ui_set_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("document")));
    editor_set_caret(&doc->editor, 0, 0);
    shell_type("// edited");
    shell_key(VK_RETURN);
    CHECK(editor_dirty(&doc->editor) && gpu_any_unsaved());
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'S', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(!editor_dirty(&doc->editor) && !g_gpu.error_open);
    char saved[256];
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) &&
          strcmp(saved, "// edited\n#pragma once\nstruct Widget {\n    int width;\n};\n") == 0);
    // Closing a changed tab asks: Cancel keeps it, Don't Save closes it.
    shell_type("x");
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.prompt_open && g_gpu.prompt_tab == 0 && w->viewport.modal != 0);
    shell_key(VK_ESCAPE);
    CHECK(!g_gpu.prompt_open && g_gpu.tab_count == 1);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    shell_key(VK_LEFT);   // from Cancel to Don't Save
    shell_key(VK_RETURN);
    CHECK(!g_gpu.prompt_open && g_gpu.tab_count == 0);
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) && saved[0] == '/' && !strchr(saved, 'x'));
    // Reloading with changes asks once for every tab: Save writes them first.
    gpu_select_node(header);
    settle_shell();
    doc = gpu_active_document();
    require(doc != 0, "Widget.h tab again");
    ui_set_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("document")));
    editor_set_caret(&doc->editor, 0, 0);
    shell_type("y");
    gpu_execute(GPU_CMD_RELOAD);
    settle_shell();
    CHECK(g_gpu.prompt_open && g_gpu.prompt_tab == -1 && ws->state == WORKSPACE_READY);
    shell_key(VK_LEFT);
    shell_key(VK_LEFT);   // Save
    shell_key(VK_RETURN);
    require(shell_wait_workspace(), "reload after saving");
    CHECK(!g_gpu.prompt_open && workspace_ready(ws) && g_gpu.tab_count == 0);
    CHECK(shell_read_file(dir, L"Widget.h", saved, sizeof(saved)) && saved[0] == 'y');

    printf("shell: failed load\n");
    // A solution that cannot be loaded says so in a dialog.
    gpu_open_path(L"C:\\definitely\\missing\\Nothing.slnx");
    require(shell_wait_workspace(), "failed load");
    CHECK(ws->state == WORKSPACE_FAILED && g_gpu.error_open && w->viewport.modal != 0);
    shell_key(VK_RETURN);
    CHECK(!g_gpu.error_open);

    printf("shell: recent solution\n");
    // File > Open Recent reopens it.
    gpu_execute(GPU_CMD_RECENT_BASE);
    require(shell_wait_workspace(), "recent load");
    CHECK(workspace_ready(ws) && ws->tree.count > 300);
    gpu_execute(GPU_CMD_CLOSE_SOLUTION);
    settle_shell();
    CHECK(ws->state == WORKSPACE_EMPTY && gpu_shown_document() == &g_gpu.welcome);

    const wchar_t* files[] = { L"Game.vcxproj", L"Game.slnx", L"Widget.h", L"notes.txt", L"logo.png" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\%ls", dir, files[i]);
        DeleteFileW(path);
    }
    // The symbol index cache lives in a hidden directory next to the solution.
    wchar_t cache[MAX_PATH];
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin\\Game.slnx.index", dir);
    DeleteFileW(cache);
    swprintf(cache, MAX_PATH, L"%ls\\.jooballin", dir);
    RemoveDirectoryW(cache);
    RemoveDirectoryW(dir);
    DeleteFileW(g_gpu.recent_file);
}

static void test_shell_window(void) {
    // A visible window: hidden windows may never retire presented frames.
    require(gpu_init(GetModuleHandleW(0), 1, 0, SW_SHOWNOACTIVATE), "GPU shell");
    printf("shell: created\n");
    Win32Window* w = &g_gpu.window;
    HWND hwnd = w->hwnd;
    CHECK(hwnd && g_gpu.renderer && w->surface);
    CHECK(renderer_info(g_gpu.renderer)->software);
    CHECK(g_gpu.font_files[UI_FONT_UI][0] && g_gpu.font_files[UI_FONT_CODE][0]);
    CHECK(g_gpu.welcome.editor.line_count > 10 && w->frames > 0);
    CHECK(g_gpu.workspace.state == WORKSPACE_EMPTY && g_gpu.icons.slot_count > 0);
    // Keep the user's recent solutions out of the tests.
    wchar_t temp_dir[MAX_PATH];
    GetTempPathW(MAX_PATH, temp_dir);
    swprintf(g_gpu.recent_file, MAX_PATH + 64, L"%lsjooballin_gpu_tests_recent.ini", temp_dir);
    DeleteFileW(g_gpu.recent_file);
    printf("symbol font: %s\n", g_gpu.font_loaded[UI_FONT_ICON] ? g_gpu.font_files[UI_FONT_ICON] : "(none)");

    // Resizing draws immediately.
    u32 frames = w->frames;
    SetWindowPos(hwnd, 0, 0, 0, 1000, 640, SWP_NOZORDER | SWP_NOACTIVATE);
    pump_messages();
    CHECK(w->frames > frames);
    CHECK(!w->render_failed && w->width > 0 && w->height > 0);
    CHECK(renderer_surface_width(w->surface) == w->width);
    settle_shell();
    CHECK(!g_gpu.overflowed && g_gpu.quads > 100);

    // No native caption: the client area starts at the top of the window.
    RECT window_rect;
    GetWindowRect(hwnd, &window_rect);
    POINT origin = { 0, 0 };
    ClientToScreen(hwnd, &origin);
    CHECK(origin.y == window_rect.top);
    CHECK(w->height < (u32)(window_rect.bottom - window_rect.top));

    printf("shell: hit tests\n");
    // Non-client hit tests come from the UI's last frame.
    const UiMetrics* m = &g_gpu.ui.m;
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
        g_gpu.ui.id_depth = 0;
        UiId view_id = ui_id_int(&g_gpu.ui, bar + 2);   // File, Edit, View
        for (u32 i = 0; i < hits->count; ++i) {
            if (hits->ids[i] == view_id) view_x = (s32)(0.5f * (hits->rects[i].x0 + hits->rects[i].x1));
        }
    }
    CHECK(view_x > file_x);
    shell_click(view_x, title_y);
    CHECK(w->viewport.menu_bar_open == 2 && w->viewport.popup_count == 1);
    s32 item = (s32)m->popup_item_height;
    s32 sep = (s32)m->separator_height;
    const u32 view_heights[] = { (u32)item, (u32)item, (u32)sep, (u32)item, (u32)item,
                                 (u32)item, (u32)sep, (u32)item, (u32)item };
    s32 ix, iy;
    shell_popup_item(0, view_heights, 8, &ix, &iy);
    CHECK(!g_gpu.ui.light);
    shell_click(ix, iy);
    CHECK(g_gpu.ui.light && g_gpu.last_command == GPU_CMD_DARK_MODE);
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
    CHECK(w->viewport.menu_bar_open == 3);
    shell_key(VK_RETURN);
    CHECK(g_gpu.about_open && w->viewport.modal != 0);
    shell_key(VK_RETURN);
    CHECK(!g_gpu.about_open && w->viewport.modal == 0);

    printf("shell: shortcuts\n");
    // Shortcuts.
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_OEM_PLUS, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.code_points == 11.0f);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, '0', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.code_points == 10.0f);

    printf("shell: large document\n");
    // A large document: only visible lines are drawn; the wheel scrolls it.
    static char document[1 << 20];
    u32 length = 0;
    for (u32 line = 0; line < 20000; ++line) {
        length += (u32)snprintf(document + length, sizeof(document) - length, "line %u\tvalue = %u;\n", line, line * 7);
    }
    const char* error = 0;
    CHECK(gpu_open_text(STR("C:\\big.txt"), INVALID_INDEX, str_make(document, length), &error));
    GpuDocument* big = gpu_active_document();
    CHECK(big && big->editor.line_count == 20001 && g_gpu.tab_count == 1 && !editor_dirty(&big->editor));
    settle_shell();
    CHECK(g_gpu.quads > 100 && g_gpu.quads < 20000);
    f32 line_h = ceilf(g_gpu.ui.font[UI_FONT_CODE].line_height);
    s32 doc_x = width - 100;
    s32 doc_y = (s32)w->height / 2;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(doc_x, doc_y));
    settle_shell();
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)(0x10000 - WHEEL_DELTA)), screen_lparam(doc_x, doc_y));
    settle_shell();
    CHECK(big->view.scroll_y == 3.0f * line_h);
    // A click puts the caret there; Page Down and Ctrl+End move it and the view.
    shell_click(doc_x, doc_y);
    CHECK(ui_has_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("document"))));
    u32 clicked_line = editor_line_of(&big->editor, big->editor.carets[0].head);
    CHECK(clicked_line > 3);
    shell_key(VK_NEXT);
    CHECK(editor_line_of(&big->editor, big->editor.carets[0].head) > clicked_line && big->view.scroll_y > 3.0f * line_h);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_END, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(big->editor.carets[0].head == editor_length(&big->editor) && big->view.scroll_y > 19900.0f * line_h);
    CHECK(g_gpu.quads < 20000);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), screen_lparam(doc_x, doc_y));
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.code_points == 11.0f);
    gpu_zoom(10.0f);
    // Typing edits; the tab and the title show unsaved changes; Ctrl+Z undoes.
    SendMessageW(hwnd, WM_CHAR, 'Q', 0);
    settle_shell();
    CHECK(editor_dirty(&big->editor) && editor_byte(&big->editor, editor_length(&big->editor) - 1) == 'Q');
    CHECK(gpu_any_unsaved());
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'Z', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(!editor_dirty(&big->editor));

    printf("shell: context menu\n");
    // Right click: the document's context menu. Find All References is
    // disabled without a solution; Select All is the last item.
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam(doc_x - 200, doc_y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam(doc_x - 200, doc_y));
    settle_shell();
    CHECK(w->viewport.popup_count == 1 && w->viewport.menu_bar_open == -1);
    const u32 context_heights[] = { (u32)item, (u32)sep, (u32)item, (u32)item, (u32)sep, (u32)item,
                                    (u32)item, (u32)item, (u32)item, (u32)sep, (u32)item };
    shell_popup_item(0, context_heights, 0, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 1 && !g_gpu.finder_open);
    shell_popup_item(0, context_heights, 10, &ix, &iy);
    shell_click(ix, iy);
    CHECK(w->viewport.popup_count == 0 && g_gpu.last_command == GPU_CMD_SELECT_ALL);
    CHECK(editor_caret_start(&big->editor.carets[0]) == 0 && editor_caret_end(&big->editor.carets[0]) == length);
    // Ctrl+F finds in the document; Enter goes to the next match.
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'F', 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.find_open && ui_has_focus(&g_gpu.ui, gpu_find_field_id()));
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, 'A', 0);
    set_key_down(VK_CONTROL, 0);
    for (const char* c = "value = 70;"; *c; ++c) SendMessageW(hwnd, WM_CHAR, (WPARAM)(u8)*c, 0);
    settle_shell();
    CHECK(ui_text_field_string(&g_gpu.find_field) == STR("value = 70;") && g_gpu.find_count == 1);
    shell_key(VK_RETURN);
    u32 found_line = editor_line_of(&big->editor, big->editor.carets[0].head);
    CHECK(found_line == 10 && editor_caret_end(&big->editor.carets[0]) - editor_caret_start(&big->editor.carets[0]) == 11);
    shell_key(VK_ESCAPE);
    CHECK(!g_gpu.find_open && ui_has_focus(&g_gpu.ui, ui_id(&g_gpu.ui, STR("document"))));

    test_shell_solution();

    printf("shell: dpi change\n");
    // Moving to a 150% monitor rescales the layout and resizes the window.
    RECT suggested = { 0, 0, 1350, 900 };
    SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(144, 144), (LPARAM)&suggested);
    settle_shell();
    CHECK(w->dpi == 144 && w->viewport.scale == 1.5f);
    CHECK(g_gpu.ui.m.title_height == 48.0f);
    CHECK(!w->render_failed);

    printf("shell: steady state\n");
    // Steady state: once glyphs are cached, building frames rasterizes
    // nothing, uses the same memory and never touches the heap.
    settle_shell();
    u32 rasterized = 0;
    f64 best_build = 1e9;
    u64 frame_bytes = 0;
    for (u32 i = 0; i < 22; ++i) {
        if (i == 2) rasterized = g_gpu.atlas.stats.rasterized;
        u64 start = platform_ticks();
        Arena* frame = ui_memory_next_frame(&g_gpu.ui_memory);
        glyph_atlas_begin_frame(&g_gpu.atlas);
        CHECK(ui_begin_frame(&g_gpu.ui, &w->viewport, &g_gpu.atlas, &g_gpu.ui_memory.scratch, frame, GPU_QUAD_CAPACITY));
        gpu_build_ui(&g_gpu.ui, ui_rect(0.0f, 0.0f, (f32)w->width, (f32)w->height));
        ui_end_frame(&g_gpu.ui);
        f64 ms = platform_ticks_to_ms(platform_ticks() - start);
        if (i < 2) continue;
        if (ms < best_build) best_build = ms;
        if (i == 2) frame_bytes = frame->used;
        CHECK(frame->used == frame_bytes);
    }
    CHECK(g_gpu.atlas.stats.rasterized == rasterized);
    // The window is visible, so Direct3D and DWM threads may be allocating
    // on the process heap while this runs. Frame building allocating would
    // show in every attempt; their background work does not.
    b32 heap_steady = 0;
    for (u32 attempt = 0; attempt < 5 && !heap_steady; ++attempt) {
        Sleep(100);
        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        for (u32 i = 0; i < 10; ++i) {
            Arena* frame = ui_memory_next_frame(&g_gpu.ui_memory);
            glyph_atlas_begin_frame(&g_gpu.atlas);
            CHECK(ui_begin_frame(&g_gpu.ui, &w->viewport, &g_gpu.atlas, &g_gpu.ui_memory.scratch, frame,
                                 GPU_QUAD_CAPACITY));
            gpu_build_ui(&g_gpu.ui, ui_rect(0.0f, 0.0f, (f32)w->width, (f32)w->height));
            ui_end_frame(&g_gpu.ui);
        }
        platform_memory_counters(&after);
        heap_steady = after.heap_bytes == before.heap_bytes;
    }
    CHECK(heap_steady);
    printf("shell frame build: best %.3f ms (%u quads)\n", best_build, g_gpu.quads);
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

    printf("shell: close button\n");
    // The close button closes the window through the app.
    settle_shell();
    width = (s32)w->width;
    title_y = (s32)(g_gpu.ui.m.title_height * 0.5f);
    button_w = (s32)g_gpu.ui.m.caption_button_width;
    s32 close_x = width - button_w / 2;
    SendMessageW(hwnd, WM_NCMOUSEMOVE, HTCLOSE, screen_lparam(close_x, title_y));
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCLOSE, screen_lparam(close_x, title_y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, client_lparam(close_x, title_y));
    settle_shell();
    pump_messages();
    CHECK(g_gpu.last_command == GPU_CMD_CLOSE);
    CHECK(w->hwnd == 0);

    gpu_shutdown();
    CHECK(!g_gpu.window.hwnd && !g_gpu.renderer);
    pump_messages();
}

int main(void) {
    // Unbuffered, so a test that hangs still shows how far it got.
    setvbuf(stdout, 0, _IONBF, 0);
    const u64 size = MB(96);
    void* block = platform_alloc_block(size);
    require(block != 0, "test memory");
    arena_init(&g_arena, block, size, "gpu tests");
    u32 font_size = test_font_build(g_font_data, sizeof(g_font_data));
    require(font_size > 0 && font_init(&g_font, g_font_data, font_size, 0), "test font");

    test_warp_matches_reference_renderer();
    test_window_surfaces();
    test_shell_window();

    platform_free_block(block, size);
    CHECK(g_dialogs == 0);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
