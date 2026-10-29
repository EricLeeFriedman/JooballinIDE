// win32_main_terminal.cpp - The Terminal panel.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// The terminal.

// Runs on a terminal thread when output arrives or the shell's state changes.
static void gpu_terminal_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_TERMINAL, 0, 0);
}

// Starts a session (ending the one that runs) in the solution's folder, or
// the user's profile without a solution. JOOBALLIN_TERMINAL replaces the
// shell (a command line).
static void gpu_terminal_start(void) {
    if (!g_gpu.terminal_ready) return;
    Workspace* ws = &g_gpu.workspace;
    Arena* temp = &g_gpu.ui_memory.temp;
    Arena* scratch = &g_gpu.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String dir = str_make("", 0);
    if (workspace_ready(ws)) dir = path_directory(str_cstr(ws->path));
    else platform_environment(temp, scratch, "USERPROFILE", &dir);
    if (dir.len >= GPU_DOCUMENT_PATH) dir = str_make("", 0);
    String command = str_make("", 0);
    platform_environment(temp, scratch, "JOOBALLIN_TERMINAL", &command);
    UiTerminalView* view = &g_gpu.terminal_view;
    u32 columns = view->columns ? view->columns : 120;
    u32 rows = view->rows ? view->rows : 30;
    if (terminal_runner_start(&g_gpu.terminal, command, dir, columns, rows)) {
        g_gpu.terminal_started = 1;
        g_gpu.terminal_waiting = 1;
        g_gpu.terminal_typed = 0;
        g_gpu.terminal_ended = 0;
        memcpy(g_gpu.terminal_dir, dir.data, dir.len);
        g_gpu.terminal_dir[dir.len] = 0;
    }
    arena_restore(mark);
    gpu_dirty();
}

// A solution loaded: a session nothing was typed into moves to its folder.
static void gpu_terminal_follow_solution(void) {
    Workspace* ws = &g_gpu.workspace;
    if (!g_gpu.terminal_started || g_gpu.terminal_typed || !workspace_ready(ws)) return;
    if (str_eq_nocase(path_directory(str_cstr(ws->path)), str_cstr(g_gpu.terminal_dir))) return;
    gpu_terminal_start();
}

// Feeds the shell's output to the screen. A step reads at most
// GPU_TERMINAL_CHUNK bytes a few times; more output comes back after the
// next frame, so a flood never holds up the UI.
static void gpu_terminal_poll(void) {
    if (!g_gpu.terminal_ready) return;
    TerminalRunner* r = &g_gpu.terminal;
    TerminalScreen* s = &g_gpu.terminal_screen;
    terminal_runner_notified(r);
    b32 changed = 0;
    for (u32 step = 0; step < 4; ++step) {
        b32 restarted = 0;
        u32 n = terminal_runner_read(r, g_gpu.terminal_chunk, GPU_TERMINAL_CHUNK, &g_gpu.terminal_session, &restarted);
        if (restarted) {
            // A new session starts on a clean screen.
            terminal_screen_reset(s);
            g_gpu.terminal_view.scroll_back = 0;
            g_gpu.terminal_view.selected = 0;
            g_gpu.terminal_waiting = 0;
            g_gpu.terminal_ended = 0;
            changed = 1;
        }
        if (n == 0) break;
        terminal_screen_feed(s, g_gpu.terminal_chunk, n);
        // Answers to the shell's queries (cursor position, ...).
        if (s->answer_length) terminal_runner_write(r, s->answer, s->answer_length);
        s->answer_length = 0;
        changed = 1;
    }
    b32 pending = terminal_runner_pending(r);
    if (pending && g_gpu.window.hwnd) PostMessageW(g_gpu.window.hwnd, GPU_WM_TERMINAL, 0, 0);
    // A session that ended says so under its output, once.
    u32 state = terminal_runner_state(r);
    if (!pending && !g_gpu.terminal_waiting && !g_gpu.terminal_ended &&
        (state == TERMINAL_EXITED || state == TERMINAL_FAILED)) {
        char text[160];
        int n = state == TERMINAL_EXITED
                    ? snprintf(text, sizeof(text),
                               "\r\n\x1b[0m[Process exited with code %d. Press Enter to start a new session.]\r\n",
                               (s32)atomic_load_u32(&r->exit_code))
                    : snprintf(text, sizeof(text), "\r\n\x1b[0m[Press Enter to try again.]\r\n");
        if (n > 0) terminal_screen_feed(s, text, MIN((u32)n, (u32)sizeof(text) - 1));
        g_gpu.terminal_ended = 1;
        changed = 1;
    }
    if (changed) gpu_dirty();
}

// Shows the Terminal panel (made where the Output panel is when missing).
static void gpu_show_terminal(b32 focus) {
    u32 panel = gpu_show_bottom_panel(GPU_PANEL_TERMINAL);
    if (panel != INVALID_INDEX && focus) gpu_focus_panel(panel);
}

static void gpu_terminal_view(Ui* ui, UiRect r) {
    if (!g_gpu.terminal_ready) {
        ui_fill(ui, r, ui->colors.background);
        UiRect text = ui_shrink(r, ui->m.padding);
        text.y1 = text.y0 + ui->m.row_height;
        ui_text(ui, UI_FONT_UI, text, STR("The terminal could not be started."), ui->colors.text_dim, UI_ALIGN_LEFT);
        return;
    }
    UiTerminalView* view = &g_gpu.terminal_view;
    u32 length = 0;
    UiTerminalResult result;
    ui_terminal(ui, gpu_terminal_id(), r, &g_gpu.terminal_screen, view, g_gpu.terminal_input, &length,
                (u32)GPU_TERMINAL_INPUT, &result);
    // The shell starts the first time the panel shows (once a solution that
    // is loading has loaded, so it starts in its folder).
    if (!g_gpu.terminal_started && g_gpu.workspace.state != WORKSPACE_LOADING) gpu_terminal_start();
    else if (result.resized && g_gpu.terminal_started) terminal_runner_resize(&g_gpu.terminal, view->columns, view->rows);
    if (!length) return;
    if (g_gpu.terminal_ended) {
        // Enter starts a new session.
        for (u32 i = 0; i < length; ++i) {
            if (g_gpu.terminal_input[i] == '\r') {
                gpu_terminal_start();
                break;
            }
        }
    } else if (g_gpu.terminal_started && !g_gpu.terminal_waiting) {
        if (terminal_runner_write(&g_gpu.terminal, g_gpu.terminal_input, length)) g_gpu.terminal_typed = 1;
    }
}

