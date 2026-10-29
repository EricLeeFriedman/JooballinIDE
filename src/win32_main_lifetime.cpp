// win32_main_lifetime.cpp - Start-up, the window procedure hooks and WinMain.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Lifetime.

static void gpu_error(const wchar_t* text) {
    MessageBoxW(g_gpu.window.hwnd, text, L"Jooballin IDE", MB_OK | MB_ICONERROR);
}

static u64 gpu_document_memory(void) {
    u64 editors = (u64)GPU_DOCUMENT_SLOTS *
                  (editor_memory_required(GPU_EDITOR_TEXT, GPU_EDITOR_LINES, GPU_EDITOR_UNDO_RECORDS, GPU_EDITOR_UNDO_TEXT) +
                   GPU_DOCUMENT_PATH + 64);
    u64 welcome = editor_memory_required(sizeof(g_welcome_text), 64, 0, 0);
    u64 kinds = (u64)GPU_EDITOR_TEXT * (GPU_KINDS_CACHE + 1 + sizeof(wchar_t)) + (GPU_KINDS_CACHE + 2) * 64 +
                (u64)WORKSPACE_PATH_CAPACITY * sizeof(wchar_t) + GPU_LAYOUT_BYTES + 64;
    u64 build = editor_memory_required(GPU_OUTPUT_TEXT, GPU_OUTPUT_LINES, 0, 0) + GPU_OUTPUT_CHUNK +
                sizeof(BuildRequest) + build_runner_memory_required() +
                ((u64)solution_default_capacity().projects + 2 * GPU_BUILD_CONFIGS) * sizeof(u32) + 8 * 64;
    u64 terminal = terminal_runner_memory_required() +
                   terminal_screen_memory_required(GPU_TERMINAL_COLUMNS, GPU_TERMINAL_ROWS, GPU_TERMINAL_SCROLLBACK) +
                   GPU_TERMINAL_CHUNK + GPU_TERMINAL_INPUT + GPU_DOCUMENT_PATH + 4 * 64;
    return editors + welcome + kinds + build + terminal + 64;
}

static b32 gpu_init_documents(void) {
    Arena* arena = &g_gpu.memory.permanent;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        GpuDocument* doc = &g_gpu.documents[i];
        doc->path = (char*)arena_push_zero(arena, GPU_DOCUMENT_PATH, 64);
        if (!doc->path || !editor_init(&doc->editor, arena, GPU_EDITOR_TEXT, GPU_EDITOR_LINES, GPU_EDITOR_UNDO_RECORDS,
                                       GPU_EDITOR_UNDO_TEXT)) {
            return 0;
        }
    }
    // The welcome page is a small read-only document without undo.
    GpuDocument* welcome = &g_gpu.welcome;
    welcome->path = (char*)"Welcome";
    welcome->node = INVALID_INDEX;
    welcome->language = SYNTAX_LANG_PLAIN;
    String text = str_make(g_welcome_text, (u32)sizeof(g_welcome_text) - 1);
    if (!editor_init(&welcome->editor, arena, text.len, 64, 0, 0) || !editor_set_text(&welcome->editor, text)) return 0;
    ui_editor_view_init(&welcome->view);
    // The Output panel: the build's log, read only and without undo.
    GpuDocument* output = &g_gpu.output;
    output->path = (char*)"Output";
    output->node = INVALID_INDEX;
    output->language = SYNTAX_LANG_PLAIN;
    if (!editor_init(&output->editor, arena, GPU_OUTPUT_TEXT, GPU_OUTPUT_LINES, 0, 0)) return 0;
    ui_editor_view_init(&output->view);
    output->view.read_only = 1;
    g_gpu.output_chunk = (char*)arena_push(arena, GPU_OUTPUT_CHUNK, 64);
    // The terminal's screen and buffers (its runner is made in gpu_init).
    g_gpu.terminal_chunk = (char*)arena_push(arena, GPU_TERMINAL_CHUNK, 64);
    g_gpu.terminal_input = (char*)arena_push(arena, GPU_TERMINAL_INPUT, 64);
    g_gpu.terminal_dir = (char*)arena_push_zero(arena, GPU_DOCUMENT_PATH, 64);
    if (!g_gpu.terminal_chunk || !g_gpu.terminal_input || !g_gpu.terminal_dir ||
        !terminal_screen_init(&g_gpu.terminal_screen, arena, GPU_TERMINAL_COLUMNS, GPU_TERMINAL_ROWS,
                              GPU_TERMINAL_SCROLLBACK, 120, 30)) {
        return 0;
    }
    ui_terminal_view_init(&g_gpu.terminal_view);
    g_gpu.build_request = ARENA_PUSH_STRUCT(arena, BuildRequest);
    g_gpu.build_projects = ARENA_PUSH_ARRAY_NOZERO(arena, u32, solution_default_capacity().projects);
    g_gpu.build_names = ARENA_PUSH_ARRAY_NOZERO(arena, u32, GPU_BUILD_CONFIGS);
    g_gpu.build_platforms = ARENA_PUSH_ARRAY_NOZERO(arena, u32, GPU_BUILD_CONFIGS);
    if (!g_gpu.output_chunk || !g_gpu.build_request || !g_gpu.build_projects || !g_gpu.build_names ||
        !g_gpu.build_platforms) {
        return 0;
    }
    b32 kinds_ok = 1;
    for (u32 i = 0; i < GPU_KINDS_CACHE; ++i) {
        g_gpu.kinds[i].kinds = (u8*)arena_push(arena, GPU_EDITOR_TEXT, 64);
        kinds_ok = kinds_ok && g_gpu.kinds[i].kinds;
    }
    g_gpu.layout_text = (char*)arena_push(arena, GPU_LAYOUT_BYTES, 64);
    g_gpu.kinds_wide = ARENA_PUSH_ARRAY_NOZERO(arena, wchar_t, GPU_EDITOR_TEXT);
    g_gpu.kinds_scratch = (u8*)arena_push(arena, GPU_EDITOR_TEXT, 64);
    g_gpu.details = (char*)arena_push(arena, GPU_DETAILS_BYTES, 64);
    g_gpu.wide = ARENA_PUSH_ARRAY(arena, wchar_t, WORKSPACE_PATH_CAPACITY);
    g_gpu.pending_path = ARENA_PUSH_ARRAY(arena, wchar_t, WORKSPACE_PATH_CAPACITY);
    g_gpu.create_solution = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_gpu.create_project = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_gpu.create_item = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_gpu.defender_text = (char*)arena_push_zero(arena, GPU_DEFENDER_BYTES, 64);
    ui_text_field_init(&g_gpu.finder_field, g_gpu.finder_text, sizeof(g_gpu.finder_text));
    ui_text_field_init(&g_gpu.refs_field, g_gpu.refs_text, sizeof(g_gpu.refs_text));
    ui_list_view_init(&g_gpu.refs_list);
    ui_text_field_init(&g_gpu.find_field, g_gpu.find_text, sizeof(g_gpu.find_text));
    ui_list_view_init(&g_gpu.finder_list);
    return kinds_ok && g_gpu.layout_text && g_gpu.kinds_wide && g_gpu.kinds_scratch && g_gpu.details && g_gpu.wide && g_gpu.pending_path &&
           g_gpu.create_solution && g_gpu.create_project && g_gpu.create_item &&
           g_gpu.defender_text && finder_init(&g_gpu.finder, arena) && finder_init(&g_gpu.refs, arena);
}

// Creates the window and everything it draws with. `path` may name a
// solution or a file to open, or be null.
static b32 gpu_init(HINSTANCE instance, b32 force_software, const wchar_t* path, int show) {
    memset(&g_gpu, 0, sizeof(g_gpu));
    g_gpu.instance = instance;
    g_gpu.force_software = force_software;
    g_gpu.code_points = 10.0f;
    g_gpu.details_node = INVALID_INDEX;
    g_gpu.welcome.panel = INVALID_INDEX;
    g_gpu.output.panel = INVALID_INDEX;
    g_gpu.build_selection.project = INVALID_INDEX;
    g_gpu.build_selection.config = INVALID_INDEX;
    g_gpu.context_panel = INVALID_INDEX;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) g_gpu.documents[i].panel = INVALID_INDEX;
    gpu_reset_views();
    ui_dock_init(&g_gpu.ui_dock, &g_gpu.dock, gpu_dock_panel_info, 0);
    g_gpu.ui_dock.locate = gpu_dock_locate;
    g_gpu.drag_target = INVALID_INDEX;
    g_gpu.moving_panel = INVALID_INDEX;
    gpu_default_layout();
    (void)CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    MemoryBudget budget = memory_default_budget();
    UiBudget ui_budget = ui_default_budget();
    budget.ui = ui_budget_total(ui_budget);
    budget.permanent += gpu_document_memory() + win32_icons_memory_required() +
                        (u64)WORKSPACE_RECENT_CAPACITY * WORKSPACE_PATH_CAPACITY + 11 * WORKSPACE_PATH_CAPACITY +
                        2 * ((u64)SEARCH_MAX_RESULTS * sizeof(SearchResult) + (u64)SEARCH_MAX_REFERENCES * sizeof(u64)) +
                        GPU_DEFENDER_BYTES + completion_worker_memory_required((u32)GPU_EDITOR_TEXT) + MB(1);
    if (!memory_init(&g_gpu.memory, budget) || !ui_memory_init(&g_gpu.ui_memory, &g_gpu.memory.ui, ui_budget) ||
        !glyph_atlas_init(&g_gpu.atlas, &g_gpu.ui_memory.glyphs, GPU_ATLAS_SIZE, GPU_ATLAS_SIZE, GPU_GLYPH_SLOTS) ||
        !glyph_atlas_init_images(&g_gpu.atlas, &g_gpu.ui_memory.glyphs, GPU_IMAGE_PAGE_SIZE, GPU_IMAGE_PAGE_SIZE) ||
        !ui_init(&g_gpu.ui, &g_gpu.ui_memory.widgets, GPU_STATE_CAPACITY) || !gpu_init_documents() ||
        !recent_init(&g_gpu.recent, &g_gpu.memory.permanent) ||
        !win32_icons_init(&g_gpu.icons, &g_gpu.memory.permanent)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        return 0;
    }
    // Loading fans out over every core but one; the UI thread stays free.
    u32 cores = platform_logical_processor_count();
    jobs_init(&g_gpu.memory.permanent, cores > 1 ? cores - 1 : 0);
    SearchConfig search = search_default_config(cores);
    g_gpu.search_ready = search_memory_required(search) <= arena_remaining(&g_gpu.memory.search) &&
                         search_init(&g_gpu.search, &g_gpu.memory.search, search);
    // Completion works on its own thread (without it nothing completes).
    b32 completion = completion_worker_init(&g_gpu.completion_worker, &g_gpu.memory.permanent,
                                            g_gpu.search_ready ? &g_gpu.search : 0, (u32)GPU_EDITOR_TEXT,
                                            gpu_dotnet_colors_notify, 0);
    ui_completion_init(&g_gpu.completion, completion ? &g_gpu.completion_worker : 0);
    if (!workspace_init(&g_gpu.workspace, &g_gpu.memory, g_gpu.search_ready ? &g_gpu.search : 0,
                        gpu_workspace_worker, gpu_workspace_notify, 0)) {
        gpu_error(L"Unable to reserve the memory required to start.");
        return 0;
    }
    gpu_recent_load();
    // MSBuild is looked for now, on the build thread, and kept in the
    // toolchain file. JOOBALLIN_MSBUILD replaces it (a command line prefix).
    // Without the runner the toolbar stays disabled.
    ArenaMark temp_mark = arena_mark(&g_gpu.ui_memory.temp);
    String msbuild = str_make("", 0);
    platform_environment(&g_gpu.ui_memory.temp, &g_gpu.ui_memory.scratch, "JOOBALLIN_MSBUILD", &msbuild);
    String toolchain = g_gpu.toolchain_file && g_gpu.toolchain_file[0]
                           ? gpu_to_utf8(&g_gpu.ui_memory.temp, g_gpu.toolchain_file) : str_make("", 0);
    g_gpu.build_ready = build_runner_init(&g_gpu.build, &g_gpu.memory.permanent, msbuild, toolchain,
                                          gpu_build_notify, 0);
    arena_restore(temp_mark);
    // The terminal's threads; the shell starts when its panel first shows.
    g_gpu.terminal_ready = terminal_runner_init(&g_gpu.terminal, &g_gpu.memory.permanent, gpu_terminal_notify, 0);
    g_gpu.debugger_sync_ready = debugger_sync_init(&g_gpu.debugger_sync, DEBUGGER_IPC_PORT);
    g_gpu.counterpart_ready = counterpart_finder_init(&g_gpu.counterpart, gpu_counterpart_notify, 0);
    g_gpu.item_names_ready = item_name_finder_init(&g_gpu.item_names, gpu_item_names_notify, 0);
    g_gpu.revealer_ready = revealer_init(&g_gpu.revealer, gpu_reveal_notify, 0);
    g_gpu.watch_ready = watch_init(&g_gpu.watch, &g_gpu.memory.permanent, WATCH_INTERVAL_MS, gpu_watch_notify, 0);
    gpu_debugger_find();
    gpu_layout_load();
    gpu_show_welcome();

    static const char* const ui_fonts[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf" };
    static const char* const code_fonts[] = { "consola.ttf", "cour.ttf", "lucon.ttf" };
    static const char* const icon_fonts[] = { "SegoeIcons.ttf", "segmdl2.ttf" };
    if (!gpu_load_font(UI_FONT_UI, ui_fonts, ARRAY_COUNT(ui_fonts)) ||
        !gpu_load_font(UI_FONT_CODE, code_fonts, ARRAY_COUNT(code_fonts))) {
        gpu_error(L"No usable TrueType font was found in the Windows font directory.");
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
        return 0;
    }
    // Every window's hit lists are carved now: floating windows come and go
    // without allocating.
    b32 reserved = win32_window_reserve(&g_gpu.window, &g_gpu.ui_memory.widgets, GPU_MAIN_HITS);
    for (u32 i = 1; reserved && i < DOCK_MAX_WINDOWS; ++i) {
        reserved = win32_window_reserve(&g_gpu.floats[i], &g_gpu.ui_memory.widgets, GPU_FLOAT_HITS);
    }
    if (!reserved ||
        !win32_window_create(&g_gpu.window, instance, g_gpu.renderer, 0, L"Jooballin IDE",
                             CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, gpu_frame, gpu_hook, 0)) {
        gpu_error(L"Unable to create the window.");
        return 0;
    }
    DragAcceptFiles(g_gpu.window.hwnd, TRUE);
    // No solution has loaded yet, so the icon thread has not looked at these.
    g_gpu.icons.window = g_gpu.window.hwnd;
    g_gpu.icons.message = GPU_WM_ICONS;
    // The taskbar and Alt+Tab show the title bar's mark. Made once, here at
    // start-up (no GDI objects later): on a monitor of another DPI Windows
    // scales these.
    win32_window_set_mark_icons(&g_gpu.window, g_gpu.window.dpi, &g_gpu.fonts[UI_FONT_UI], g_gpu.ui.colors.accent,
                                g_gpu.ui.colors.accent_text, &g_gpu.ui_memory.temp);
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
    gpu_sync_windows();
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
    if (!gpu_init(instance, force_software, path, show == SW_SHOWDEFAULT ? SW_SHOWMAXIMIZED : show)) return 1;
    Win32Window* windows[DOCK_MAX_WINDOWS];
    for (u32 i = 0; i < DOCK_MAX_WINDOWS; ++i) windows[i] = gpu_window(i);
    return win32_run(windows, DOCK_MAX_WINDOWS);
}
