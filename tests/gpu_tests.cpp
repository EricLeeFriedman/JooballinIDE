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
    Renderer* renderer = renderer_create(&g_arena, 1, 8192, 256, 256);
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
    Renderer* renderer = renderer_create(&g_arena, 1, 1024, 64, 64);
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

static void test_shell_window(void) {
    // A visible window: hidden windows may never retire presented frames.
    require(gpu_init(GetModuleHandleW(0), 1, 0, SW_SHOWNOACTIVATE), "GPU shell");
    printf("shell: created\n");
    Win32Window* w = &g_gpu.window;
    HWND hwnd = w->hwnd;
    CHECK(hwnd && g_gpu.renderer && w->surface);
    CHECK(renderer_info(g_gpu.renderer)->software);
    CHECK(g_gpu.font_files[UI_FONT_UI][0] && g_gpu.font_files[UI_FONT_CODE][0]);
    CHECK(g_gpu.line_count > 10 && w->frames > 0);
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
        UiId view_id = ui_id_int(&g_gpu.ui, bar + 1);
        for (u32 i = 0; i < hits->count; ++i) {
            if (hits->ids[i] == view_id) view_x = (s32)(0.5f * (hits->rects[i].x0 + hits->rects[i].x1));
        }
    }
    CHECK(view_x > file_x);
    shell_click(view_x, title_y);
    CHECK(w->viewport.menu_bar_open == 1 && w->viewport.popup_count == 1);
    s32 item = (s32)m->popup_item_height;
    s32 sep = (s32)m->separator_height;
    const u32 view_heights[] = { (u32)item, (u32)item, (u32)item, (u32)sep, (u32)item, (u32)sep, (u32)item };
    s32 ix, iy;
    shell_popup_item(0, view_heights, 6, &ix, &iy);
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
    CHECK(w->viewport.menu_bar_open == 2);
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
    CHECK(gpu_set_document(document, length, "big.txt"));
    CHECK(g_gpu.line_count == 20001);
    settle_shell();
    CHECK(g_gpu.quads > 100 && g_gpu.quads < 20000);
    s32 doc_x = width - 100;
    s32 doc_y = (s32)w->height / 2;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, client_lparam(doc_x, doc_y));
    settle_shell();
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)(0x10000 - WHEEL_DELTA)), screen_lparam(doc_x, doc_y));
    settle_shell();
    CHECK(g_gpu.scroll == 3.0f);
    shell_key(VK_NEXT);
    CHECK(g_gpu.scroll > 3.0f);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_END, 0);
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.scroll > 19900.0f && g_gpu.scroll <= 20001.0f);
    set_key_down(VK_CONTROL, 1);
    SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), screen_lparam(doc_x, doc_y));
    set_key_down(VK_CONTROL, 0);
    settle_shell();
    CHECK(g_gpu.code_points == 11.0f);
    gpu_zoom(10.0f);

    printf("shell: context menu\n");
    // Right click: the document's context menu; its first item zooms in.
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, client_lparam(doc_x - 200, doc_y));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, client_lparam(doc_x - 200, doc_y));
    settle_shell();
    CHECK(w->viewport.popup_count == 1 && w->viewport.menu_bar_open == -1);
    const u32 context_heights[] = { (u32)item };
    shell_popup_item(0, context_heights, 0, &ix, &iy);
    shell_click(ix, iy);
    CHECK(g_gpu.code_points == 11.0f && w->viewport.popup_count == 0);
    gpu_zoom(10.0f);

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
