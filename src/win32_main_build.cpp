// win32_main_build.cpp - Building: the toolbar's choices, MSBuild runs and the Output panel.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Building: the toolbar's choices, MSBuild runs and the Output panel.

static Solution* gpu_build_solution(void) {
    return g_gpu.build_ready && workspace_ready(&g_gpu.workspace) ? &g_gpu.workspace.sol : 0;
}

// The toolbar's lists and choices for the solution that just loaded: the
// choices saved for it, else the defaults.
static void gpu_build_targets_reset(void) {
    g_gpu.build_project_count = 0;
    g_gpu.build_name_count = 0;
    g_gpu.build_platform_count = 0;
    g_gpu.build_selection.project = INVALID_INDEX;
    g_gpu.build_selection.config = INVALID_INDEX;
    Solution* sol = gpu_build_solution();
    if (!sol) return;
    gpu_debugger_find();
    g_gpu.build_project_count = build_projects(sol, g_gpu.build_projects, solution_default_capacity().projects);
    g_gpu.build_name_count = build_configuration_names(sol, g_gpu.build_names, GPU_BUILD_CONFIGS);
    g_gpu.build_platform_count = build_platform_names(sol, g_gpu.build_platforms, GPU_BUILD_CONFIGS);
    build_selection_load(sol, &g_gpu.ui_memory.temp, &g_gpu.build_selection);
}

// A choice that cannot be saved (a read-only folder) is simply not
// remembered.
static void gpu_build_save(void) {
    Solution* sol = gpu_build_solution();
    if (sol) build_selection_save(sol, &g_gpu.ui_memory.temp, &g_gpu.build_selection);
    gpu_dirty();
}

static b32 gpu_build_possible(void) {
    Solution* sol = gpu_build_solution();
    return sol && !build_runner_busy(&g_gpu.build) && g_gpu.build_selection.project < sol->project_count &&
           g_gpu.build_selection.config < sol->config_count;
}

static void gpu_build_timer(u32 ms) {
    HWND hwnd = g_gpu.window.hwnd;
    if (!hwnd || ms == g_gpu.build_timer) return;
    if (ms) {
        g_gpu.build_timer = SetTimer(hwnd, GPU_TIMER_BUILD, ms, 0) != 0 ? ms : 0;
    } else {
        KillTimer(hwnd, GPU_TIMER_BUILD);
        g_gpu.build_timer = 0;
    }
}

// The one panel of a bottom tool kind (Output, Find Results, Terminal),
// shown. A missing one is made where another of them is docked, as another
// tab of its group, else along the bottom of the main window (the terminal:
// under the documents, as in the default layout). INVALID_INDEX when the
// layout is full.
static u32 gpu_show_bottom_panel(u32 kind) {
    Dock* d = &g_gpu.dock;
    u32 panel = dock_find(d, kind, 0);
    if (panel == INVALID_INDEX && kind == GPU_PANEL_TERMINAL && gpu_docked_group(GPU_PANEL_OUTPUT) == INVALID_INDEX &&
        gpu_docked_group(GPU_PANEL_FIND_RESULTS) == INVALID_INDEX && gpu_add_terminal_panel()) {
        panel = dock_find(d, kind, 0);
    }
    if (panel == INVALID_INDEX) {
        panel = dock_panel_add(d, kind, 0, 0);
        if (panel == INVALID_INDEX) return INVALID_INDEX;
        static const u32 companions[] = { GPU_PANEL_TERMINAL, GPU_PANEL_OUTPUT, GPU_PANEL_FIND_RESULTS };
        u32 group = INVALID_INDEX;
        for (u32 i = 0; i < ARRAY_COUNT(companions) && group == INVALID_INDEX; ++i) {
            if (companions[i] != kind) group = gpu_docked_group(companions[i]);
        }
        b32 placed = dock_is_group(d, group) ? dock_place(d, panel, group, DOCK_CENTER, INVALID_INDEX, 0.0f)
                                             : dock_place_edge(d, panel, 0, DOCK_BOTTOM, 0.3f);
        if (!placed) {
            dock_panel_remove(d, panel);
            return INVALID_INDEX;
        }
    }
    gpu_activate_panel(panel);
    gpu_dirty();
    return panel;
}

// Shows the Output panel.
static void gpu_show_output(b32 focus) {
    u32 panel = gpu_show_bottom_panel(GPU_PANEL_OUTPUT);
    if (panel != INVALID_INDEX && focus) gpu_focus_panel(panel);
}

// Moves the build's output into the Output panel (which follows the end
// while its caret is there) and keeps the timer going while there is
// something to watch.
static void gpu_build_poll(void) {
    if (!g_gpu.build_ready) return;
    BuildRunner* r = &g_gpu.build;
    GpuDocument* out = &g_gpu.output;
    EditorBuffer* e = &out->editor;
    char* chunk = g_gpu.output_chunk;
    b32 changed = 0;
    for (u32 step = 0; step < 64; ++step) {
        u32 n = build_runner_read(r, chunk, GPU_OUTPUT_CHUNK);
        if (n == 0) break;
        // Line breaks become "\n"; a carriage return on its own ends a line.
        u32 kept = 0;
        b32 cr = g_gpu.output_cr;
        for (u32 i = 0; i < n; ++i) {
            char ch = chunk[i];
            b32 skip = ch == '\n' && cr;
            cr = ch == '\r';
            if (!skip) chunk[kept++] = cr ? '\n' : ch;
        }
        g_gpu.output_cr = cr;
        u32 length = editor_length(e);
        b32 follow = e->caret_count == 1 && e->carets[0].head == length && e->carets[0].anchor == length;
        editor_append(e, str_make(chunk, kept));
        if (follow) {
            u32 end = editor_length(e);
            editor_set_caret(e, end, end);
            out->view.reveal = 1;
        }
        changed = 1;
    }
    b32 busy = build_runner_busy(r);
    b32 running = build_runner_program_running(r);
    u32 seen = atomic_load_u32(&r->phase) | (atomic_load_u32(&r->result) << 8) | (running ? 1u << 16 : 0u) |
               (atomic_load_u32(&r->errors) << 17);
    if (seen != g_gpu.build_seen) changed = 1;
    g_gpu.build_seen = seen;
    // A build restores NuGet packages: their namespaces can now be read.
    if (g_gpu.build_was_busy && !busy) gpu_post_references();
    g_gpu.build_was_busy = busy;
    gpu_build_timer(busy ? GPU_BUILD_TIMER_MS : running ? 250 : 0);
    if (changed) gpu_dirty();
}

// Runs on the build thread when its phase changes.
static void gpu_build_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_BUILD, 0, 0);
}

// Finds raddbg (JOOBALLIN_RADDBG, a command line prefix, comes first; then
// raddbg.exe next to the IDE, then on PATH) and keeps its command line
// prefix in g_gpu.debugger. Looked for again until it is found, so one
// installed while the IDE runs is picked up.
static b32 gpu_debugger_find(void) {
    if (g_gpu.debugger[0]) return 1;
    Arena* temp = &g_gpu.ui_memory.temp;
    Arena* scratch = &g_gpu.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String command = str_make("", 0);
    b32 found = platform_environment(temp, scratch, "JOOBALLIN_RADDBG", &command) && command.len;
    if (found) {
        found = command.len < sizeof(g_gpu.debugger);
        if (found) memcpy(g_gpu.debugger, command.data, command.len);
    } else {
        String exe_dir = str_make("", 0), path_list = str_make("", 0), path = str_make("", 0);
        platform_executable_directory(temp, scratch, &exe_dir);
        platform_environment(temp, scratch, "PATH", &path_list);
        found = debugger_find(temp, scratch, exe_dir, path_list, &path);
        u32 length = 0;
        if (found) found = platform_append_argument(g_gpu.debugger, &length, sizeof(g_gpu.debugger), path);
    }
    if (!found) g_gpu.debugger[0] = 0;
    arena_restore(mark);
    return found;
}

static void gpu_build_run(u32 action) {
    Solution* sol = gpu_build_solution();
    BuildRunner* r = &g_gpu.build;
    if (!sol || build_runner_busy(r)) return;
    BuildSelection* selection = &g_gpu.build_selection;
    if (selection->project >= sol->project_count) {
        gpu_show_error("No project of this solution can be built with MSBuild.", STR(""));
        return;
    }
    if (selection->config >= sol->config_count) {
        gpu_show_error("The solution has no configurations to build.", STR(""));
        return;
    }
    if (action == BUILD_ACTION_DEBUG && !gpu_debugger_find()) {
        gpu_show_error("The RAD Debugger was not found. Put raddbg.exe next to JooballinIDE.exe or in a folder "
                       "on PATH (or set JOOBALLIN_RADDBG to its command).", STR(""));
        return;
    }
    // Like Visual Studio, building saves the changed documents first.
    if (!gpu_save_all()) return;
    if (!build_request_init(g_gpu.build_request, sol, selection->project, selection->config, action)) {
        gpu_show_error("The project's path or configuration name is too long to build:\n",
                       sol->projects[selection->project].abs_path);
        return;
    }
    if (action == BUILD_ACTION_DEBUG) {
        memcpy(g_gpu.build_request->debugger, g_gpu.debugger, sizeof(g_gpu.debugger));
    }
    gpu_build_poll();   // what is left of the last run
    editor_set_text(&g_gpu.output.editor, STR(""));
    ui_editor_view_init(&g_gpu.output.view);
    g_gpu.output.view.read_only = 1;
    g_gpu.output_cr = 0;
    gpu_show_output(0);
    if (build_runner_start(r, g_gpu.build_request)) gpu_build_timer(GPU_BUILD_TIMER_MS);
    gpu_dirty();
}

// While the raddbg Start Debugging ran runs, it shows what the active
// document shows: the file, at the primary caret when the caret is on
// screen, else at the line in the middle of the view (so scrolling moves
// raddbg too). Called after every frame; only changes are sent.
static void gpu_debugger_follow(void) {
    if (!g_gpu.debugger_sync_ready || !g_gpu.build_ready) return;
    b32 debugging = build_runner_debugger_running(&g_gpu.build);
    if (debugging != g_gpu.debugger_following) {
        debugger_sync_enable(&g_gpu.debugger_sync, debugging, str_cstr(g_gpu.build.request.debugger));
        g_gpu.debugger_following = debugging;
    }
    if (!debugging) return;
    GpuDocument* doc = gpu_active_document();
    if (!doc || !doc->used || !doc->path[0]) return;
    EditorBuffer* e = &doc->editor;
    f32 line_h = MAX(ceilf(g_gpu.ui.font[UI_FONT_CODE].line_height), 1.0f);
    u32 top = (u32)MAX(doc->view.scroll_y / line_h, 0.0f);
    u32 visible = MAX(doc->view.visible_lines, 1u);
    u32 head = e->carets[e->primary].head;
    u32 line = editor_line_of(e, head);
    u32 column = head - editor_line_start(e, line) + 1;
    if (line < top || line >= top + visible) {
        line = MIN(top + visible / 2, e->line_count ? e->line_count - 1 : 0);
        column = 1;
    }
    debugger_sync_post(&g_gpu.debugger_sync, str_cstr(doc->path), line + 1, column);
}

// F9: places or removes a breakpoint in the raddbg Start Debugging ran, on
// the line of the active document's primary caret. The Output panel says
// what was sent (raddbg shows the breakpoint).
static void gpu_toggle_breakpoint(void) {
    GpuDocument* doc = gpu_active_document();
    if (!doc || !doc->path[0] || !g_gpu.debugger_following) return;
    EditorBuffer* e = &doc->editor;
    u32 line = editor_line_of(e, e->carets[e->primary].head) + 1;
    String path = str_cstr(doc->path);
    char text[BUILD_PATH_CAPACITY + 96];
    int n;
    if (debugger_sync_toggle_breakpoint(&g_gpu.debugger_sync, path, line)) {
        n = snprintf(text, sizeof(text), "raddbg: toggle breakpoint at %.*s(%u)\n", (int)MIN(path.len, 4000u), path.data, line);
    } else {
        n = snprintf(text, sizeof(text), "raddbg: unable to toggle a breakpoint at %.*s(%u)\n", (int)MIN(path.len, 4000u),
                     path.data, line);
    }
    if (n <= 0) return;
    EditorBuffer* out = &g_gpu.output.editor;
    u32 length = editor_length(out);
    b32 follow = out->caret_count == 1 && out->carets[0].head == length && out->carets[0].anchor == length;
    editor_append(out, str_make(text, MIN((u32)n, (u32)sizeof(text) - 1)));
    if (follow) {
        u32 end = editor_length(out);
        editor_set_caret(out, end, end);
        g_gpu.output.view.reveal = 1;
    }
    gpu_dirty();
}

// Cancels the build, or else stops the program Start ran.
static void gpu_build_stop(void) {
    if (!g_gpu.build_ready) return;
    if (build_runner_busy(&g_gpu.build)) build_runner_cancel(&g_gpu.build);
    else build_runner_stop_program(&g_gpu.build);
    gpu_build_poll();
}

