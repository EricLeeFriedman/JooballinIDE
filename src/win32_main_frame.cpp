// win32_main_frame.cpp - The toolbar, status bar, menus, shortcuts and the frame itself.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// The toolbar: configuration, platform, startup project, Start, Build, Stop.

static String gpu_build_name_item(void* user, u32 index) {
    (void)user;
    return g_gpu.workspace.sol.configs[g_gpu.build_names[index]].configuration;
}

static String gpu_build_platform_item(void* user, u32 index) {
    (void)user;
    return g_gpu.workspace.sol.configs[g_gpu.build_platforms[index]].platform;
}

static String gpu_build_project_item(void* user, u32 index) {
    (void)user;
    return g_gpu.workspace.sol.projects[g_gpu.build_projects[index]].name;
}

// Wide enough for the widest item (and the chevron), within limits.
static f32 gpu_combo_width(Ui* ui, u32 count, UiComboItemFn item, f32 min_width, f32 max_width) {
    f32 w = 0.0f;
    for (u32 i = 0; i < MIN(count, 256u); ++i) w = MAX(w, ui_text_width(ui, UI_FONT_UI, item(0, i)));
    w += ui->m.button_height + 1.5f * ui->m.padding;
    return gpu_round(MIN(MAX(w, min_width * ui->m.scale), max_width * ui->m.scale));
}

enum GpuToolIcon {
    GPU_TOOL_NONE = 0,
    GPU_TOOL_PLAY,    // a green triangle
    GPU_TOOL_STOP,    // a red square
};

static f32 gpu_toolbar_height(const UiMetrics* m) {
    return gpu_round(m->button_height + 0.75f * m->padding);
}

// A flat toolbar button with an icon and/or a label. Returns 1 when clicked.
static b32 gpu_tool_button(Ui* ui, UiRect* row, UiId id, u32 icon, String label, b32 enabled) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    f32 h = ui_height(*row);
    f32 w = (icon ? h : m->padding) + (label.len ? ui_text_width(ui, UI_FONT_UI, label) + m->padding : 0.0f);
    UiRect b = ui_cut_left(row, gpu_round(w));
    UiResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (enabled) resp = ui_interact(ui, id, b, 0);
    if (resp.held) ui_fill(ui, b, c->pressed);
    else if (resp.hovered) ui_fill(ui, b, c->hover);
    UiRect content = b;
    if (icon) {
        UiRect glyph = ui_cut_left(&content, h);
        u32 color = !enabled ? c->text_disabled
                  : icon == GPU_TOOL_PLAY ? (ui->light ? DRAW_RGB(0x38, 0x8A, 0x34) : DRAW_RGB(0x89, 0xD1, 0x85))
                                          : (ui->light ? DRAW_RGB(0xC5, 0x0F, 0x1F) : DRAW_RGB(0xF4, 0x87, 0x71));
        if (icon == GPU_TOOL_PLAY) {
            // Rows of a triangle pointing right.
            f32 size = gpu_round(12.0f * m->scale);
            f32 x = gpu_round(glyph.x0 + (h - size * 0.8f) * 0.5f);
            f32 y = gpu_round(glyph.y0 + (h - size) * 0.5f);
            for (u32 i = 0; i < (u32)size; ++i) {
                f32 t = ((f32)i + 0.5f) / size;
                f32 span = gpu_round(size * 0.8f * (1.0f - fabsf(2.0f * t - 1.0f)));
                if (span > 0.0f) ui_fill(ui, ui_rect(x, y + (f32)i, x + span, y + (f32)i + 1.0f), color);
            }
        } else {
            f32 size = gpu_round(9.0f * m->scale);
            f32 x = gpu_round(glyph.x0 + (h - size) * 0.5f);
            f32 y = gpu_round(glyph.y0 + (h - size) * 0.5f);
            ui_fill(ui, ui_rect(x, y, x + size, y + size), color);
        }
    } else {
        content.x0 += m->padding;
    }
    if (label.len) ui_text(ui, UI_FONT_UI, content, label, enabled ? c->text : c->text_disabled, UI_ALIGN_LEFT);
    return resp.clicked;
}

static u32 gpu_toolbar(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    u32 command = 0;
    ui_fill(ui, r, c->title_bar);
    ui_fill(ui, ui_rect(r.x0, r.y1 - m->border, r.x1, r.y1), c->border);
    Solution* sol = gpu_build_solution();
    BuildSelection* selection = &g_gpu.build_selection;
    BuildRunner* runner = &g_gpu.build;
    b32 busy = g_gpu.build_ready && build_runner_busy(runner);
    b32 running = g_gpu.build_ready && build_runner_program_running(runner);
    b32 choose = sol != 0 && !busy;
    f32 inset = gpu_round((ui_height(r) - m->button_height) * 0.5f);
    UiRect row = ui_rect(r.x0 + m->padding, r.y0 + inset, r.x1 - m->padding, r.y0 + inset + m->button_height);
    f32 gap = gpu_round(m->padding * 0.5f);

    // Configuration and platform.
    u32 names = sol ? g_gpu.build_name_count : 0;
    u32 platforms = sol ? g_gpu.build_platform_count : 0;
    s32 name = -1, platform = -1;
    if (sol && selection->config < sol->config_count) {
        const SolutionConfig* current = &sol->configs[selection->config];
        for (u32 i = 0; i < names && name < 0; ++i) {
            if (str_eq_nocase(sol->configs[g_gpu.build_names[i]].configuration, current->configuration)) name = (s32)i;
        }
        for (u32 i = 0; i < platforms && platform < 0; ++i) {
            if (str_eq_nocase(sol->configs[g_gpu.build_platforms[i]].platform, current->platform)) platform = (s32)i;
        }
    }
    UiRect box = ui_cut_left(&row, gpu_combo_width(ui, names, gpu_build_name_item, 96.0f, 220.0f));
    s32 chosen = ui_combo(ui, ui_id(ui, STR("build configuration")), box, names, name, gpu_build_name_item, 0,
                          choose && names > 0);
    if (chosen >= 0 && sol) {
        selection->config = build_pick_configuration(sol, selection->config,
                                                     sol->configs[g_gpu.build_names[chosen]].configuration);
        gpu_build_save();
    }
    ui_cut_left(&row, gap);
    box = ui_cut_left(&row, gpu_combo_width(ui, platforms, gpu_build_platform_item, 72.0f, 160.0f));
    chosen = ui_combo(ui, ui_id(ui, STR("build platform")), box, platforms, platform, gpu_build_platform_item, 0,
                      choose && platforms > 0);
    if (chosen >= 0 && sol) {
        selection->config = build_pick_platform(sol, selection->config,
                                                sol->configs[g_gpu.build_platforms[chosen]].platform);
        gpu_build_save();
    }
    ui_cut_left(&row, 3.0f * gap);

    // The startup project and what to do with it.
    u32 projects = sol ? g_gpu.build_project_count : 0;
    s32 project = -1;
    for (u32 i = 0; i < projects && project < 0; ++i) {
        if (g_gpu.build_projects[i] == selection->project) project = (s32)i;
    }
    box = ui_cut_left(&row, gpu_combo_width(ui, projects, gpu_build_project_item, 140.0f, 280.0f));
    chosen = ui_combo(ui, ui_id(ui, STR("build project")), box, projects, project, gpu_build_project_item, 0,
                      choose && projects > 0);
    if (chosen >= 0) {
        selection->project = g_gpu.build_projects[chosen];
        gpu_build_save();
    }
    ui_cut_left(&row, gap);
    b32 possible = gpu_build_possible();
    if (gpu_tool_button(ui, &row, ui_id(ui, STR("build debug")), GPU_TOOL_PLAY, STR("Debug"),
                        possible && g_gpu.debugger[0])) {
        command = GPU_CMD_BUILD_DEBUG;
    }
    ui_cut_left(&row, gap);
    if (gpu_tool_button(ui, &row, ui_id(ui, STR("build start")), GPU_TOOL_PLAY, STR("Start"), possible)) {
        command = GPU_CMD_BUILD_START;
    }
    ui_cut_left(&row, gap);
    if (gpu_tool_button(ui, &row, ui_id(ui, STR("build build")), GPU_TOOL_NONE, STR("Build"), possible)) {
        command = GPU_CMD_BUILD;
    }
    ui_cut_left(&row, gap);
    if (gpu_tool_button(ui, &row, ui_id(ui, STR("build stop")), GPU_TOOL_STOP, STR(""), busy || running)) {
        command = GPU_CMD_BUILD_STOP;
    }
    ui_cut_left(&row, m->padding);

    // What the build is doing; a click shows its output.
    char text[BUILD_MESSAGE_CAPACITY + 2 * BUILD_NAME_CAPACITY + 64];
    int n = 0;
    u32 color = c->text_dim;
    if (g_gpu.build_ready) {
        u32 phase = atomic_load_u32(&runner->phase);
        const BuildRequest* q = &runner->request;
        const char* verb = q->action == BUILD_ACTION_CLEAN ? "Cleaning" : q->action == BUILD_ACTION_REBUILD ? "Rebuilding" : "Building";
        if (phase == BUILD_PHASE_LOCATING) {
            n = snprintf(text, sizeof(text), "Finding MSBuild...");
        } else if (phase == BUILD_PHASE_PREPARING || phase == BUILD_PHASE_BUILDING) {
            u32 errors = atomic_load_u32(&runner->errors);
            n = errors ? snprintf(text, sizeof(text), "%s %s (%s|%s)... %u error%s", verb, q->project_name,
                                  q->configuration, q->platform, errors, errors == 1 ? "" : "s")
                       : snprintf(text, sizeof(text), "%s %s (%s|%s)...", verb, q->project_name, q->configuration,
                                  q->platform);
        } else if (phase == BUILD_PHASE_QUERYING) {
            n = snprintf(text, sizeof(text), "Starting %s...", q->project_name);
        } else if (phase == BUILD_PHASE_DONE) {
            u32 result = atomic_load_u32(&runner->result);
            n = running ? snprintf(text, sizeof(text), atomic_load_u32(&runner->debugging) ? "Debugging %s in raddbg"
                                                                                            : "Running %s",
                                   runner->program_name)
                        : snprintf(text, sizeof(text), "%s", runner->message);
            if (!running && (result == BUILD_RESULT_FAILED || result == BUILD_RESULT_ERROR)) {
                color = ui->light ? DRAW_RGB(0xC5, 0x0F, 0x1F) : DRAW_RGB(0xF4, 0x87, 0x71);
            }
        }
    }
    if (n > 0 && ui_width(row) > 0.0f) {
        String label = str_make(text, MIN((u32)n, (u32)sizeof(text) - 1));
        UiRect status = row;
        status.x1 = MIN(status.x1, status.x0 + ui_text_width(ui, UI_FONT_UI, label) + m->padding);
        UiResponse resp = ui_interact(ui, ui_id(ui, STR("build status")), status, 0);
        if (resp.clicked) command = GPU_CMD_SHOW_OUTPUT;
        ui_set_clip(ui, row);
        ui_text(ui, UI_FONT_UI, row, label, resp.hovered ? c->text : color, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    return command;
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
        // Line and character column of the primary caret.
        EditorBuffer* e = &doc->editor;
        u32 head = e->carets[e->primary].head;
        u32 line = editor_line_of(e, head);
        u32 column = 1;
        for (u32 p = editor_line_start(e, line); p < head; p = editor_next_char(e, p)) ++column;
        int n = e->caret_count > 1
                    ? snprintf(right + used, sizeof(right) - used, "%u carets   Ln %u   Col %u", e->caret_count, line + 1, column)
                    : snprintf(right + used, sizeof(right) - used, "Ln %u   Col %u", line + 1, column);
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
    u32 unless_tab = gpu_active_document() ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_panel = dock_panel_used(&g_gpu.dock, g_gpu.dock.active_document) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_search = g_gpu.search_ready ? 0u : (u32)UI_MENU_DISABLED;
    GpuDocument* edited = gpu_active_document();
    u32 unless_cpp = edited && tree_counterpart_kind(str_cstr(edited->path)) ? 0u : (u32)UI_MENU_DISABLED;

    UiMenuItem recent_items[WORKSPACE_RECENT_CAPACITY];
    u32 recent_count = 0;
    for (u32 i = 0; i < g_gpu.recent.count; ++i) {
        gpu_menu_item(&recent_items[recent_count++], recent_get(&g_gpu.recent, i), GPU_CMD_RECENT_BASE + i, 0);
    }
    if (recent_count == 0) gpu_menu_item(&recent_items[recent_count++], STR("No Recent Solutions"), 0, UI_MENU_DISABLED);
    const UiMenuItem new_items[] = {
        { STR("Blank &Solution..."), STR("Ctrl+Shift+N"), GPU_CMD_NEW_SOLUTION, 0, 0, 0 },
    };
    const UiMenuItem add_items[] = {
        { STR("New &Project..."), STR(""), GPU_CMD_ADD_PROJECT, unless_loaded, 0, 0 },
        { STR("New &Item..."), STR("Ctrl+Shift+A"), GPU_CMD_ADD_ITEM, unless_loaded, 0, 0 },
        { STR("&Reference..."), STR(""), GPU_CMD_ADD_REFERENCE, unless_loaded, 0, 0 },
    };
    const UiMenuItem file_items[] = {
        { STR("&New"), STR(""), 0, 0, new_items, ARRAY_COUNT(new_items) },
        { STR("A&dd"), STR(""), 0, 0, add_items, ARRAY_COUNT(add_items) },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Open Solution..."), STR("Ctrl+O"), GPU_CMD_OPEN_SOLUTION, 0, 0, 0 },
        { STR("Open &File..."), STR(""), GPU_CMD_OPEN_FILE, 0, 0, 0 },
        { STR("Open &Recent"), STR(""), 0, 0, recent_items, recent_count },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Reload Solution"), STR(""), GPU_CMD_RELOAD, unless_solution, 0, 0 },
        { STR("Re&build Symbol Index"), STR(""), GPU_CMD_REBUILD_INDEX, unless_solution, 0, 0 },
        { STR("&Close Solution"), STR(""), GPU_CMD_CLOSE_SOLUTION, unless_solution, 0, 0 },
        { STR("&Save"), STR("Ctrl+S"), GPU_CMD_SAVE, unless_tab, 0, 0 },
        { STR("Save A&ll"), STR("Ctrl+Shift+S"), GPU_CMD_SAVE_ALL, gpu_document_count() ? 0u : (u32)UI_MENU_DISABLED,
          0, 0 },
        { STR("Close &Tab"), STR("Ctrl+W"), GPU_CMD_CLOSE_TAB, unless_panel, 0, 0 },
        { STR("Exclude Solution Folders from &Defender..."), STR(""), GPU_CMD_DEFENDER_EXCLUDE, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Open &Any File..."), STR("Alt+Shift+O"), GPU_CMD_OPEN_ANY_FILE, unless_search, 0, 0 },
        { STR("Go To &Symbol..."), STR("Alt+Shift+S"), GPU_CMD_GOTO_SYMBOL, unless_search, 0, 0 },
        { STR("Toggle &Header/Source File"), STR("Alt+O"), GPU_CMD_TOGGLE_HEADER_SOURCE, unless_cpp, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("E&xit"), STR("Alt+F4"), GPU_CMD_EXIT, 0, 0, 0 },
    };
    u32 unless_undo = edited && edited->editor.undo_position > 0 ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_redo = edited && edited->editor.undo_position < edited->editor.undo_count ? 0u : (u32)UI_MENU_DISABLED;
    const UiMenuItem intellisense_items[] = {
        { STR("List &Members"), STR("Ctrl+J"), GPU_CMD_LIST_MEMBERS, unless_tab, 0, 0 },
        { STR("&Parameter Info"), STR("Ctrl+Shift+Space"), GPU_CMD_PARAMETER_INFO, unless_tab, 0, 0 },
        { STR("Complete &Word"), STR("Ctrl+Space"), GPU_CMD_COMPLETE_WORD, unless_tab, 0, 0 },
    };
    const UiMenuItem edit_items[] = {
        { STR("&Undo"), STR("Ctrl+Z"), GPU_CMD_UNDO, unless_undo, 0, 0 },
        { STR("&Redo"), STR("Ctrl+Y"), GPU_CMD_REDO, unless_redo, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Cu&t"), STR("Ctrl+X"), GPU_CMD_CUT, unless_tab, 0, 0 },
        { STR("&Copy"), STR("Ctrl+C"), GPU_CMD_COPY, 0, 0, 0 },
        { STR("&Paste"), STR("Ctrl+V"), GPU_CMD_PASTE, unless_tab, 0, 0 },
        { STR("Select &All"), STR("Ctrl+A"), GPU_CMD_SELECT_ALL, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Find..."), STR("Ctrl+F"), GPU_CMD_FIND, unless_tab, 0, 0 },
        { STR("Find &Next"), STR("F3"), GPU_CMD_FIND_NEXT, unless_tab, 0, 0 },
        { STR("Find Pre&vious"), STR("Shift+F3"), GPU_CMD_FIND_PREVIOUS, unless_tab, 0, 0 },
        { STR("Find in F&iles..."), STR("Ctrl+Shift+F"), GPU_CMD_FIND_IN_FILES, unless_search, 0, 0 },
        { STR("Find All Re&ferences"), STR("Alt+Shift+F"), GPU_CMD_FIND_REFERENCES_AT, unless_search, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("I&ntelliSense"), STR(""), 0, 0, intellisense_items, ARRAY_COUNT(intellisense_items) },
    };
    b32 every_view = 1;
    for (u32 v = 0; v < GPU_EXPLORER_VIEWS; ++v) {
        if (dock_find(&g_gpu.dock, GPU_PANEL_EXPLORER, v) == INVALID_INDEX) every_view = 0;
    }
    b32 statistics = dock_find(&g_gpu.dock, GPU_PANEL_STATISTICS, 0) != INVALID_INDEX;
    const UiMenuItem view_items[] = {
        { STR("Solution E&xplorer"), STR("Ctrl+Alt+L"), GPU_CMD_SHOW_EXPLORER, 0, 0, 0 },
        { STR("&New Solution Explorer View"), STR(""), GPU_CMD_NEW_EXPLORER, every_view ? (u32)UI_MENU_DISABLED : 0u,
          0, 0 },
        { STR("O&utput"), STR("Ctrl+Alt+O"), GPU_CMD_SHOW_OUTPUT, 0, 0, 0 },
        { STR("&Terminal"), STR("Ctrl+`"), GPU_CMD_SHOW_TERMINAL, 0, 0, 0 },
        { STR("&Find Results"), STR(""), GPU_CMD_SHOW_FIND_RESULTS, unless_search, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Expand All"), STR(""), GPU_CMD_EXPAND_ALL, unless_loaded, 0, 0 },
        { STR("&Collapse All"), STR(""), GPU_CMD_COLLAPSE_ALL, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Zoom &In"), STR("Ctrl++"), GPU_CMD_ZOOM_IN, 0, 0, 0 },
        { STR("Zoom &Out"), STR("Ctrl+-"), GPU_CMD_ZOOM_OUT, 0, 0, 0 },
        { STR("&Reset Zoom"), STR("Ctrl+0"), GPU_CMD_ZOOM_RESET, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Renderer &Statistics"), STR(""), GPU_CMD_STATISTICS, statistics ? (u32)UI_MENU_CHECKED : 0u, 0, 0 },
        { STR("&Dark Mode"), STR(""), GPU_CMD_DARK_MODE, ui->light ? 0u : (u32)UI_MENU_CHECKED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Reset &Layout"), STR(""), GPU_CMD_RESET_LAYOUT, 0, 0, 0 },
    };
    // Build.
    Solution* build_sol = gpu_build_solution();
    String startup = build_sol && g_gpu.build_selection.project < build_sol->project_count
                         ? build_sol->projects[g_gpu.build_selection.project].name
                         : STR("Startup Project");
    char build_label[BUILD_NAME_CAPACITY + 16], rebuild_label[BUILD_NAME_CAPACITY + 16], clean_label[BUILD_NAME_CAPACITY + 16];
    int build_n = snprintf(build_label, sizeof(build_label), "&Build %.*s", (int)MIN(startup.len, 200u), startup.data);
    int rebuild_n = snprintf(rebuild_label, sizeof(rebuild_label), "&Rebuild %.*s", (int)MIN(startup.len, 200u), startup.data);
    int clean_n = snprintf(clean_label, sizeof(clean_label), "&Clean %.*s", (int)MIN(startup.len, 200u), startup.data);
    b32 build_busy = g_gpu.build_ready && build_runner_busy(&g_gpu.build);
    b32 program_running = g_gpu.build_ready && build_runner_program_running(&g_gpu.build);
    u32 unless_build = gpu_build_possible() ? 0u : (u32)UI_MENU_DISABLED;
    const UiMenuItem build_items[] = {
        { STR("Start &Debugging (raddbg)"), STR("F5"), GPU_CMD_BUILD_DEBUG,
          g_gpu.debugger[0] ? unless_build : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("&Start Without Debugging"), STR("Ctrl+F5"), GPU_CMD_BUILD_START, unless_build, 0, 0 },
        { STR("Toggle Brea&kpoint (raddbg)"), STR("F9"), GPU_CMD_TOGGLE_BREAKPOINT,
          g_gpu.debugger_following && gpu_active_document() ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { str_make(build_label, (u32)MAX(build_n, 0)), STR("Ctrl+Shift+B"), GPU_CMD_BUILD, unless_build, 0, 0 },
        { str_make(rebuild_label, (u32)MAX(rebuild_n, 0)), STR(""), GPU_CMD_BUILD_REBUILD, unless_build, 0, 0 },
        { str_make(clean_label, (u32)MAX(clean_n, 0)), STR(""), GPU_CMD_BUILD_CLEAN, unless_build, 0, 0 },
        { build_busy ? STR("Cance&l Build") : STR("S&top Program"), STR("Shift+F5"), GPU_CMD_BUILD_STOP,
          build_busy || program_running ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Output"), STR("Ctrl+Alt+O"), GPU_CMD_SHOW_OUTPUT, 0, 0, 0 },
    };
    static const UiMenuItem help_items[] = {
        { STR("&About Jooballin IDE"), STR(""), GPU_CMD_ABOUT, 0, 0, 0 },
    };
    const UiMenu menus[] = {
        { STR("&File"), file_items, ARRAY_COUNT(file_items) },
        { STR("&Edit"), edit_items, ARRAY_COUNT(edit_items) },
        { STR("&View"), view_items, ARRAY_COUNT(view_items) },
        { STR("&Build"), build_items, ARRAY_COUNT(build_items) },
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
    const char* changed = gpu_any_unsaved() ? " *" : "";
    int title_length = name.len ? snprintf(title, sizeof(title), "%.*s%s - Jooballin IDE", (int)MIN(name.len, 400u),
                                           name.data, changed)
                                : snprintf(title, sizeof(title), "Jooballin IDE");
    u32 menu_command = 0;
    u32 action = ui_title_bar(ui, title_bar, str_make(title, (u32)MAX(title_length, 0)), menus, ARRAY_COUNT(menus),
                              &menu_command);
    if (menu_command) command = menu_command;
    if (action == UI_CHROME_MINIMIZE) command = GPU_CMD_MINIMIZE;
    else if (action == UI_CHROME_MAXIMIZE) command = GPU_CMD_MAXIMIZE;
    else if (action == UI_CHROME_RESTORE) command = GPU_CMD_RESTORE;
    else if (action == UI_CHROME_CLOSE) command = GPU_CMD_CLOSE;

    u32 tool_command = gpu_toolbar(ui, ui_cut_top(&rest, gpu_toolbar_height(m)));
    if (tool_command) command = tool_command;
    gpu_status(ui, ui_cut_bottom(&rest, m->status_height));
    u32 dock_command = gpu_dock_area(ui, rest, 0);
    if (dock_command) command = dock_command;

    static const String ok[] = { STR("OK") };
    if (g_gpu.create.open) {
        u32 create_command = g_gpu.create_kind == SCAFFOLD_ITEM                ? gpu_add_item_frame(ui)
                             : g_gpu.create_kind == SCAFFOLD_PACKAGE_REFERENCE ? gpu_add_reference_frame(ui)
                                                                               : gpu_create_frame(ui);
        if (create_command) command = create_command;
    } else if (g_gpu.about_open) {
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("about")), STR("About Jooballin IDE"),
                                    STR("Jooballin IDE\n\nEverything here is drawn by the IDE's "
                                        "own renderer, font rasterizer and user interface."),
                                    ok, 1, 0);
        if (chosen) g_gpu.about_open = 0;
    } else if (g_gpu.prompt_open) {
        static const String answers[] = { STR("Save"), STR("Don't Save"), STR("Cancel") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("unsaved")), STR("Unsaved Changes"), str_cstr(g_gpu.prompt_text),
                                    answers, 3, 2);
        if (chosen) gpu_answer_unsaved(chosen);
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

    u32 shortcut = gpu_shortcuts(ui);
    if (shortcut) command = shortcut;
    // A change on disk that waited for a dialog reloads once it is closed.
    if (!command && g_gpu.watch_pending && workspace_ready(ws) && !ws->thread_running && !g_gpu.create.open &&
        !g_gpu.prompt_open && !g_gpu.error_open) {
        command = GPU_CMD_RELOAD_CHANGED;
    }
    return command;
}

// Shortcuts get the keys nothing else used (in every window).
static u32 gpu_shortcuts(Ui* ui) {
    u32 command = 0;
    if (ui_key(ui, 'O', UI_MOD_CTRL)) command = GPU_CMD_OPEN_SOLUTION;
    if (ui_key(ui, 'W', UI_MOD_CTRL)) command = GPU_CMD_CLOSE_TAB;
    if (ui_key(ui, 'O', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_OPEN_ANY_FILE;
    if (ui_key(ui, 'O', UI_MOD_ALT)) command = GPU_CMD_TOGGLE_HEADER_SOURCE;
    if (ui_key(ui, 'S', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_GOTO_SYMBOL;
    if (ui_key(ui, 'F', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_FIND_IN_FILES;
    if (ui_key(ui, 'F', UI_MOD_ALT | UI_MOD_SHIFT)) command = GPU_CMD_FIND_REFERENCES_AT;
    if (ui_key(ui, 'S', UI_MOD_CTRL)) command = GPU_CMD_SAVE;
    if (ui_key(ui, 'S', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_SAVE_ALL;
    if (ui_key(ui, 'N', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_NEW_SOLUTION;
    if (ui_key(ui, 'A', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_ADD_ITEM;
    if (ui_key(ui, 'F', UI_MOD_CTRL)) command = GPU_CMD_FIND;
    if (ui_key(ui, UI_KEY_F1 + 2, 0)) command = GPU_CMD_FIND_NEXT;
    if (ui_key(ui, UI_KEY_F1 + 2, UI_MOD_SHIFT)) command = GPU_CMD_FIND_PREVIOUS;
    if (ui_key(ui, UI_KEY_ESCAPE, 0) && g_gpu.find_open) gpu_close_find();
    if (ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL) || ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL | UI_MOD_SHIFT)) {
        command = GPU_CMD_ZOOM_IN;
    }
    if (ui_key(ui, UI_KEY_MINUS, UI_MOD_CTRL)) command = GPU_CMD_ZOOM_OUT;
    if (ui_key(ui, '0', UI_MOD_CTRL)) command = GPU_CMD_ZOOM_RESET;
    if (ui_key(ui, 'L', UI_MOD_CTRL | UI_MOD_ALT)) command = GPU_CMD_SHOW_EXPLORER;
    if (ui_key(ui, UI_KEY_F1 + 4, UI_MOD_CTRL)) command = GPU_CMD_BUILD_START;
    if (ui_key(ui, UI_KEY_F1 + 4, 0)) command = GPU_CMD_BUILD_DEBUG;
    if (ui_key(ui, UI_KEY_F1 + 8, 0)) command = GPU_CMD_TOGGLE_BREAKPOINT;
    if (ui_key(ui, UI_KEY_F1 + 4, UI_MOD_SHIFT)) command = GPU_CMD_BUILD_STOP;
    if (ui_key(ui, 'B', UI_MOD_CTRL | UI_MOD_SHIFT)) command = GPU_CMD_BUILD;
    if (ui_key(ui, 'O', UI_MOD_CTRL | UI_MOD_ALT)) command = GPU_CMD_SHOW_OUTPUT;
    if (ui_key(ui, UI_KEY_BACKQUOTE, UI_MOD_CTRL)) command = GPU_CMD_SHOW_TERMINAL;
    return command;
}

static void gpu_frame(Win32Window* window, void* user) {
    u32 index = (u32)(uintptr_t)user;
    u64 start = platform_ticks();
    Arena* frame = ui_memory_next_frame(&g_gpu.ui_memory);
    glyph_atlas_begin_frame(&g_gpu.atlas);
    Ui* ui = &g_gpu.ui;
    if (!ui_begin_frame(ui, &window->viewport, &g_gpu.atlas, &g_gpu.ui_memory.scratch, frame, GPU_QUAD_CAPACITY)) {
        return;
    }
    // Index threads enter declared names as they publish them (the index
    // timer keeps frames coming while they do); documents color again when
    // the names changed.
    if (g_gpu.search_ready) {
        u32 names = atomic_load_u32(&g_gpu.search.names_version);
        if (names != g_gpu.names_seen) {
            g_gpu.names_seen = names;
            ++g_gpu.symbols_epoch;
        }
    }
    UiRect screen = ui_rect(0.0f, 0.0f, window->viewport.width, window->viewport.height);
    u32 command = index == 0 ? gpu_build_ui(ui, screen) : gpu_build_float(ui, screen, index);
    gpu_debugger_follow();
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
    if (index == 0) {
        g_gpu.build_ms = platform_ticks_to_ms(built - start);
        g_gpu.submit_ms = platform_ticks_to_ms(done - built);
        g_gpu.quads = quads;
        g_gpu.overflowed = overflowed;
        g_gpu.frame_bytes = frame->used;
    }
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
    // The layout gained or lost a floating window.
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        if ((g_gpu.dock.window_used[i] != 0) != (g_gpu.floats[i].hwnd != 0)) gpu_post_sync();
    }
}

// Messages of floating windows.
static b32 gpu_float_hook(Win32Window* window, u32 index, UINT message, LRESULT* result) {
    switch (message) {
    case WM_CLOSE:
        gpu_close_window(index);
        *result = 0;
        return 1;
    case WM_MOVING: {
        POINT pt;
        GetCursorPos(&pt);
        gpu_float_move(index, pt);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        gpu_float_move_end(index);
        return 0;
    case WM_WINDOWPOSCHANGED:
        // The layout remembers where the window is.
        if (window->hwnd && !IsIconic(window->hwnd) && !IsZoomed(window->hwnd) && g_gpu.dock.window_used[index]) {
            RECT r;
            GetWindowRect(window->hwnd, &r);
            g_gpu.dock.window_x[index] = r.left;
            g_gpu.dock.window_y[index] = r.top;
            g_gpu.dock.window_w[index] = r.right - r.left;
            g_gpu.dock.window_h[index] = r.bottom - r.top;
        }
        return 0;
    default:
        return 0;
    }
}

static b32 gpu_hook(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result, void* user) {
    (void)lparam;
    u32 index = (u32)(uintptr_t)user;
    if (index != 0) return gpu_float_hook(window, index, message, result);
    switch (message) {
    case GPU_WM_SYNC_WINDOWS:
        gpu_sync_windows();
        *result = 0;
        return 1;
    case GPU_WM_COMMAND:
        gpu_execute((u32)wparam);
        *result = 0;
        return 1;
    case GPU_WM_WORKSPACE:
        gpu_poll_workspace();
        *result = 0;
        return 1;
    case GPU_WM_BUILD:
        gpu_build_poll();
        *result = 0;
        return 1;
    case GPU_WM_TERMINAL:
        gpu_terminal_poll();
        *result = 0;
        return 1;
    case GPU_WM_COUNTERPART:
        gpu_counterpart_poll();
        *result = 0;
        return 1;
    case GPU_WM_ITEM_NAMES:
        gpu_item_names_poll();
        *result = 0;
        return 1;
    case GPU_WM_REVEAL:
        gpu_reveal_poll();
        *result = 0;
        return 1;
    case GPU_WM_DOTNET_COLORS:
        gpu_dotnet_colors_poll();
        *result = 0;
        return 1;
    case GPU_WM_ICONS:
        gpu_dirty();
        *result = 0;
        return 1;
    case GPU_WM_WATCH:
        gpu_watch_poll();
        *result = 0;
        return 1;
    case WM_ACTIVATEAPP:
        // Files are checked while the IDE is the active application; coming
        // back checks at once. The window handles the message too.
        if (g_gpu.watch_ready) watch_set_active(&g_gpu.watch, wparam != 0);
        return 0;
    case WM_TIMER:
        if (wparam == GPU_TIMER_BUILD) {
            gpu_build_poll();
            *result = 0;
            return 1;
        }
        if (wparam == GPU_TIMER_REFERENCES) {
            // Results stream into the Find Results panel; the timer stops with them.
            if (gpu_refs_poll()) gpu_dirty();
            if (!g_gpu.refs.searching || !workspace_ready(&g_gpu.workspace)) {
                KillTimer(window->hwnd, GPU_TIMER_REFERENCES);
                g_gpu.refs_timer = 0;
            }
            *result = 0;
            return 1;
        }
        if (wparam == GPU_TIMER_COMPLETION) {
            // The frame takes the newest result and stops the timer when none are expected.
            gpu_dirty();
            *result = 0;
            return 1;
        }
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
        // Unsaved changes are asked about first; the answer closes again.
        // Then the layout is saved and the process ends at once: the OS
        // reclaims memory, threads, handles and windows faster than tearing
        // them down would, and the index cache is only ever replaced whole.
        if (g_gpu.exit_confirmed || gpu_check_unsaved(GPU_CMD_CLOSE, -1)) {
            gpu_layout_save();
            TerminateProcess(GetCurrentProcess(), 0);
        }
        *result = 0;
        return 1;
    default:
        return 0;
    }
}

