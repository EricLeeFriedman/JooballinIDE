// win32_main_windows.cpp - Floating windows: one OS window per floating dock window.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Floating windows: each dock window but the main one is an OS window owned
// by the main window, made and destroyed as the layout gains and loses them.

static void gpu_post_sync(void) {
    if (g_gpu.sync_posted || !g_gpu.window.hwnd) return;
    g_gpu.sync_posted = PostMessageW(g_gpu.window.hwnd, GPU_WM_SYNC_WINDOWS, 0, 0) != 0;
}

// Our window under a screen point (topmost first), or INVALID_INDEX.
static u32 gpu_window_at(POINT pt, u32 exclude) {
    for (HWND h = GetTopWindow(0); h; h = GetWindow(h, GW_HWNDNEXT)) {
        for (u32 w = 0; w < DOCK_MAX_WINDOWS; ++w) {
            Win32Window* window = gpu_window(w);
            if (w == exclude || window->hwnd != h) continue;
            if (!IsWindowVisible(h) || IsIconic(h)) break;
            RECT client;
            GetClientRect(h, &client);
            MapWindowPoints(h, 0, (POINT*)&client, 2);
            if (PtInRect(&client, pt)) return w;
            break;
        }
    }
    return INVALID_INDEX;
}

// Tells the window that showed the guides and the one that shows them now
// to draw again.
static void gpu_set_drag_target(u32 target) {
    if (target == g_gpu.drag_target) return;
    if (g_gpu.drag_target != INVALID_INDEX) gpu_window(g_gpu.drag_target)->dirty = 1;
    if (target != INVALID_INDEX) gpu_window(target)->dirty = 1;
    g_gpu.drag_target = target;
}

// UiDock's locate function: dragged tabs can cross between windows.
static b32 gpu_dock_locate(void* user, u32 source, f32 x, f32 y, u32* window, f32* window_x, f32* window_y) {
    (void)user;
    Win32Window* from = gpu_window(source);
    POINT pt = { (LONG)floorf(x), (LONG)floorf(y) };
    if (!from->hwnd) return 0;
    ClientToScreen(from->hwnd, &pt);
    u32 target = gpu_window_at(pt, INVALID_INDEX);
    gpu_set_drag_target(target);
    if (target == INVALID_INDEX) return 0;
    ScreenToClient(gpu_window(target)->hwnd, &pt);
    *window = target;
    *window_x = (f32)pt.x + (x - floorf(x));
    *window_y = (f32)pt.y + (y - floorf(y));
    return 1;
}

// A panel dropped where nothing docks: it floats in its own window under the
// mouse (point `x`, `y` of window `source`), as large as its group was.
static void gpu_float_panel(u32 panel, u32 source, f32 x, f32 y) {
    Dock* d = &g_gpu.dock;
    Win32Window* from = gpu_window(source);
    if (!dock_panel_used(d, panel) || !from->hwnd) return;
    f32 scale = from->viewport.scale;
    UiRect r = d->panel_node[panel] != INVALID_INDEX ? d->node_rect[d->panel_node[panel]] : ui_rect(0, 0, 0, 0);
    s32 w = (s32)MAX(ui_width(r), 360.0f * scale);
    s32 h = (s32)MAX(ui_height(r) + g_gpu.ui.m.title_height, 260.0f * scale);
    POINT pt = { (LONG)x, (LONG)y };
    ClientToScreen(from->hwnd, &pt);
    s32 left = pt.x - (s32)(60.0f * scale);
    s32 top = pt.y - (s32)(12.0f * scale);
    if (dock_float(d, panel, left, top, w, h) != INVALID_INDEX) {
        gpu_post_sync();
        gpu_dirty();
    }
}

// A saved position that is on no monitor anymore moves next to the main window.
static void gpu_float_rect(u32 index, RECT* out) {
    Dock* d = &g_gpu.dock;
    RECT r = { d->window_x[index], d->window_y[index], d->window_x[index] + MAX(d->window_w[index], 200),
               d->window_y[index] + MAX(d->window_h[index], 150) };
    if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL) && g_gpu.window.hwnd) {
        RECT main;
        GetWindowRect(g_gpu.window.hwnd, &main);
        OffsetRect(&r, main.left + 80 - r.left, main.top + 80 - r.top);
    }
    *out = r;
}

static void gpu_frame(Win32Window* window, void* user);
static b32 gpu_hook(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result, void* user);

// Makes the OS windows match the layout's floating windows.
static void gpu_sync_windows(void) {
    g_gpu.sync_posted = 0;
    Dock* d = &g_gpu.dock;
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        Win32Window* window = &g_gpu.floats[i];
        if (!d->window_used[i] && window->hwnd) {
            if (g_gpu.drag_target == i) g_gpu.drag_target = INVALID_INDEX;
            win32_window_destroy(window);
            continue;
        }
        if (!d->window_used[i]) continue;
        RECT r;
        gpu_float_rect(i, &r);
        if (!window->hwnd) {
            if (!g_gpu.window.hwnd ||
                !win32_window_create(window, g_gpu.instance, g_gpu.renderer, g_gpu.window.hwnd, L"Jooballin IDE", r.left,
                                     r.top, r.right - r.left, r.bottom - r.top, gpu_frame, gpu_hook,
                                     (void*)(uintptr_t)i)) {
                // No window for it: its panels go back to the main window.
                for (u32 p = 0; p < d->panel_count; ++p) {
                    if (dock_panel_window(d, p) == i) dock_place_document(d, p);
                }
                continue;
            }
            BOOL dark = TRUE;
            DwmSetWindowAttribute(window->hwnd, 20, &dark, sizeof(dark));
            ShowWindow(window->hwnd, SW_SHOWNOACTIVATE);
        } else {
            RECT now;
            GetWindowRect(window->hwnd, &now);
            if (now.left != r.left || now.top != r.top || now.right != r.right || now.bottom != r.bottom) {
                SetWindowPos(window->hwnd, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        window->dirty = 1;
    }
}

// The caption of a floating window: the shown panel's name and a close
// button; dragging it moves the window (and can dock it, gpu_float_move).
static u32 gpu_float_caption(Ui* ui, UiRect r, u32 index) {
    const UiColors* c = &ui->colors;
    Dock* d = &g_gpu.dock;
    ui_fill(ui, r, c->title_bar);
    ui_register_hit(ui, ui_id(ui, STR("##caption")), r, UI_HIT_CAPTION);
    UiRect close = ui_cut_right(&r, ui->m.caption_button_width);
    UiResponse resp = ui_interact(ui, ui_id(ui, STR("##close")), close, UI_HIT_CLOSE);
    if (resp.hovered) ui_fill(ui, close, c->close_hover);
    ui_icon(ui, close, UI_ICON_CLOSE, resp.hovered ? DRAW_RGB(255, 255, 255) : c->title_text);
    u32 root = d->window_root[index];
    String title = STR("Jooballin IDE");
    if (dock_is_group(d, root) && d->node_active[root] != INVALID_INDEX) {
        UiDockPanel info;
        memset(&info, 0, sizeof(info));
        gpu_dock_panel_info(0, d->node_active[root], &info);
        title = info.label;
    }
    ui_cut_left(&r, ui->m.padding);
    ui_text(ui, UI_FONT_UI, r, title, ui->vp->active ? c->title_text : c->title_text_inactive, UI_ALIGN_LEFT);
    return resp.clicked ? (u32)GPU_CMD_CLOSE_WINDOW_BASE + index : 0u;
}

static u32 gpu_build_float(Ui* ui, UiRect screen, u32 index) {
    UiRect rest = screen;
    u32 command = gpu_float_caption(ui, ui_cut_top(&rest, ui->m.title_height), index);
    u32 dock_command = gpu_dock_area(ui, rest, index);
    if (dock_command) command = dock_command;
    u32 shortcut = gpu_shortcuts(ui);
    if (shortcut) command = shortcut;
    return command;
}

// Closing a floating window closes its panels (documents ask about unsaved
// changes; the window stays while one is asked about).
static void gpu_close_window(u32 index) {
    Dock* d = &g_gpu.dock;
    if (index == 0 || index >= DOCK_MAX_WINDOWS) return;
    for (u32 p = 0; p < d->panel_count && !g_gpu.prompt_open; ++p) {
        if (dock_panel_window(d, p) == index) gpu_request_close_panel(p);
    }
    gpu_post_sync();
    gpu_dirty();
}

// Moving a floating window by its caption shows the drop guides of the
// window under the mouse; releasing over a guide docks the window's panels
// there (Visual Studio's way of docking a floating window).
static void gpu_float_move(u32 index, POINT pt) {
    Dock* d = &g_gpu.dock;
    UiDock* ud = &g_gpu.ui_dock;
    u32 root = d->window_root[index];
    if (!dock_is_group(d, root) || d->node_active[root] == INVALID_INDEX) return;
    g_gpu.moving_window = index;
    g_gpu.moving_panel = d->node_active[root];
    u32 target = gpu_window_at(pt, index);
    gpu_set_drag_target(target);
    ud->drag_panel = g_gpu.moving_panel;
    ud->drag_window = target;
    ud->drag_inside = target != INVALID_INDEX;
    if (target != INVALID_INDEX) {
        ScreenToClient(gpu_window(target)->hwnd, &pt);
        ud->drag_x = (f32)pt.x;
        ud->drag_y = (f32)pt.y;
        // The modal move loop does not return to the message loop: draw now.
        win32_window_render(gpu_window(target));
    } else {
        memset(&ud->drop, 0, sizeof(ud->drop));
    }
}

static void gpu_float_move_end(u32 index) {
    Dock* d = &g_gpu.dock;
    UiDock* ud = &g_gpu.ui_dock;
    if (g_gpu.moving_window != index) return;
    u32 panel = g_gpu.moving_panel;
    UiDockDrop drop = ud->drop;
    u32 target = ud->drag_inside ? ud->drag_window : INVALID_INDEX;
    g_gpu.moving_window = 0;
    g_gpu.moving_panel = INVALID_INDEX;
    ud->drag_panel = INVALID_INDEX;
    ud->drag_window = INVALID_INDEX;
    ud->drag_inside = 0;
    memset(&ud->drop, 0, sizeof(ud->drop));
    gpu_set_drag_target(INVALID_INDEX);
    if (target != INVALID_INDEX && dock_panel_used(d, panel) && drop.kind != UI_DOCK_DROP_NONE) {
        // Every tab of the window goes along, the shown one first.
        u32 panels[DOCK_MAX_PANELS];
        u32 count = dock_tabs(d, d->panel_node[panel], panels, DOCK_MAX_PANELS);
        b32 placed = drop.kind == UI_DOCK_DROP_GROUP
                         ? dock_place(d, panel, drop.node, drop.side, INVALID_INDEX, drop.share)
                         : dock_place_edge(d, panel, target, drop.side, drop.share);
        for (u32 i = 0; placed && i < count; ++i) {
            if (panels[i] != panel) dock_place(d, panels[i], d->panel_node[panel], DOCK_CENTER, INVALID_INDEX, 0.0f);
        }
        if (placed) dock_activate(d, panel);
    }
    gpu_post_sync();
    gpu_dirty();
}

// The main window's panels: the dock, each group's shown panel, the
// auto-hidden panel that slid out and the drop guides while dragging.
static u32 gpu_dock_area(Ui* ui, UiRect r, u32 window) {
    Dock* d = &g_gpu.dock;
    UiDock* ud = &g_gpu.ui_dock;
    u32 command = 0;
    UiDockResult out;
    ui_dock_result_init(&out);
    ui_dock(ui, ud, window, r, &out);
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_kind[n] != DOCK_NODE_TABS || d->node_window[n] != window) continue;
        UiRect content = ui_dock_content(ui, ud, n);
        u32 panel = d->node_active[n];
        if (panel == INVALID_INDEX) {
            ui_fill(ui, content, ui->colors.background);
            continue;
        }
        u32 chosen = gpu_panel_view(ui, panel, content);
        if (chosen) command = chosen;
    }
    UiRect flyout;
    u32 shown = ui_dock_flyout(ui, ud, window, &flyout, &out);
    if (shown != INVALID_INDEX) {
        u32 chosen = gpu_panel_view(ui, shown, flyout);
        if (chosen) command = chosen;
    }
    ui_dock_overlay(ui, ud, window, &out);
    if (out.float_panel != INVALID_INDEX) gpu_float_panel(out.float_panel, window, out.float_x, out.float_y);
    // A drag that ended leaves no guides behind in the window it was over.
    if (!ui_dock_dragging(ud) && g_gpu.drag_target != INVALID_INDEX) gpu_set_drag_target(INVALID_INDEX);
    if (out.closed != INVALID_INDEX) gpu_request_close_panel(out.closed);
    if (out.activated != INVALID_INDEX && dock_panel_used(d, out.activated)) {
        gpu_activate_panel(out.activated);
        gpu_focus_panel(out.activated);
    }
    if (out.changed) gpu_dirty();
    // The tab menu.
    UiId menu = ui_id(ui, STR("tab menu"));
    if (out.context != INVALID_INDEX && dock_panel_used(d, out.context)) {
        g_gpu.context_panel = out.context;
        ui_open_context_menu(ui, menu, out.context_x, out.context_y, 0);
    }
    u32 panel = g_gpu.context_panel;
    if (dock_panel_used(d, panel)) {
        b32 document = dock_is_document(d, panel);
        b32 hidden = d->panel_hidden[panel] != 0;
        b32 alone = d->panel_node[panel] == INVALID_INDEX || dock_tab_count(d, d->panel_node[panel]) < 2;
        u32 unless_split = document && !alone ? 0u : (u32)UI_MENU_DISABLED;
        GpuDocument* doc = gpu_file_panel_document(panel);
        u32 unless_file = doc && doc->path[0] ? 0u : (u32)UI_MENU_DISABLED;
        UiMenuItem items[] = {
            { STR("&Close"), document ? STR("Ctrl+W") : STR(""), GPU_CMD_PANEL_CLOSE, 0, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { STR("New &Vertical Document Group"), STR(""), GPU_CMD_PANEL_GROUP_RIGHT, unless_split, 0, 0 },
            { STR("New &Horizontal Document Group"), STR(""), GPU_CMD_PANEL_GROUP_BELOW, unless_split, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { hidden ? STR("&Dock") : STR("&Auto Hide"), STR(""),
              hidden ? (u32)GPU_CMD_PANEL_DOCK : (u32)GPU_CMD_PANEL_AUTO_HIDE,
              !hidden && dock_group_has_documents(d, d->panel_node[panel]) ? (u32)UI_MENU_DISABLED : 0u, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { STR("Open Containing Folder in File E&xplorer"), STR(""), GPU_CMD_PANEL_REVEAL_EXPLORER,
              unless_file, 0, 0 },
            { STR("Open Containing Folder in &Terminal"), STR(""), GPU_CMD_PANEL_REVEAL_TERMINAL,
              unless_file, 0, 0 },
        };
        u32 chosen = ui_context_menu(ui, menu, items, ARRAY_COUNT(items));
        if (chosen) command = chosen;
    }
    return command;
}

