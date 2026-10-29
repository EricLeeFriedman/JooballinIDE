// win32_main_commands.cpp - Helpers of the editing and navigation commands.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Commands.

static void gpu_zoom(f32 points) {
    f32 size = points;
    if (size < GPU_MIN_CODE_POINTS) size = GPU_MIN_CODE_POINTS;
    if (size > GPU_MAX_CODE_POINTS) size = GPU_MAX_CODE_POINTS;
    g_gpu.code_points = size;
    g_gpu.ui.font_points[UI_FONT_CODE] = size;
    gpu_dirty();
}

// The editor the Edit menu acts on: the active document's tab, or the
// welcome page.
static GpuDocument* gpu_edit_document(void) {
    return gpu_panel_document(g_gpu.dock.active_document);
}

static void gpu_edit(u32 command) {
    GpuDocument* doc = gpu_edit_document();
    if (!doc) return;
    EditorBuffer* e = &doc->editor;
    b32 read_only = gpu_read_only(doc);
    switch (command) {
    case GPU_CMD_COPY: ui_editor_copy(&g_gpu.ui, e); break;
    case GPU_CMD_SELECT_ALL: editor_select_all(e); break;
    default:
        if (read_only) break;
        if (command == GPU_CMD_UNDO) editor_undo(e);
        else if (command == GPU_CMD_REDO) editor_redo(e);
        else if (command == GPU_CMD_CUT) {
            ui_editor_copy(&g_gpu.ui, e);
            editor_cut(e);
        } else if (command == GPU_CMD_PASTE) ui_editor_paste(&g_gpu.ui, e);
        else if (command == GPU_CMD_DELETE) editor_delete(e, 1, 0);
        break;
    }
    doc->view.reveal = 1;
    gpu_dirty();
}

// The identifier at the active document's caret, copied into `out`.
static b32 gpu_caret_word(char* out, u32 capacity) {
    out[0] = 0;
    GpuDocument* doc = gpu_active_document();
    if (!doc) return 0;
    EditorBuffer* e = &doc->editor;
    u32 from, to;
    editor_word_at(e, e->carets[e->primary].head, &from, &to);
    if (to == from || to - from >= capacity) return 0;
    editor_copy(e, from, to, out);
    out[to - from] = 0;
    if (out[0] >= '0' && out[0] <= '9') out[0] = 0;
    return out[0] != 0;
}

// Find in the active document.
static UiId gpu_find_field_id(void) {
    return ui_id(&g_gpu.ui, STR("find field"));
}

static void gpu_open_find(void) {
    GpuDocument* doc = gpu_active_document();
    if (!doc) return;
    EditorBuffer* e = &doc->editor;
    const EditorCaret* c = &e->carets[e->primary];
    // A one-line selection, else the word at the caret, becomes the query.
    char text[GPU_FIND_BYTES];
    u32 from = editor_caret_start(c), to = editor_caret_end(c);
    if (from == to || editor_line_of(e, from) != editor_line_of(e, to)) editor_word_at(e, c->head, &from, &to);
    if (to > from && to - from < sizeof(text)) {
        editor_copy(e, from, to, text);
        ui_text_field_set(&g_gpu.find_field, str_make(text, to - from));
    } else {
        ui_text_field_set(&g_gpu.find_field, ui_text_field_string(&g_gpu.find_field));
    }
    g_gpu.find_open = 1;
    g_gpu.find_document = 0;
    ui_set_focus(&g_gpu.ui, gpu_find_field_id());
    gpu_dirty();
}

static void gpu_close_find(void) {
    if (!g_gpu.find_open) return;
    g_gpu.find_open = 0;
    GpuDocument* doc = gpu_active_document();
    if (ui_has_focus(&g_gpu.ui, gpu_find_field_id()) && doc) ui_set_focus(&g_gpu.ui, gpu_document_id(doc));
    gpu_dirty();
}

// Selects the next (or previous) match after the primary caret.
static void gpu_find_step(b32 forward) {
    GpuDocument* doc = gpu_active_document();
    String needle = ui_text_field_string(&g_gpu.find_field);
    if (!doc || !needle.len) return;
    EditorBuffer* e = &doc->editor;
    const EditorCaret* c = &e->carets[e->primary];
    u32 at = editor_find(e, needle, forward ? editor_caret_end(c) : editor_caret_start(c), forward);
    if (at == INVALID_INDEX) return;
    editor_set_caret(e, at + needle.len, at);
    doc->view.reveal = 1;
    gpu_dirty();
}

// View > Renderer Statistics: shows the panel along the right edge, or
// closes it.
static void gpu_toggle_statistics(void) {
    Dock* d = &g_gpu.dock;
    u32 panel = dock_find(d, GPU_PANEL_STATISTICS, 0);
    if (panel != INVALID_INDEX) {
        dock_panel_remove(d, panel);
        return;
    }
    panel = dock_panel_add(d, GPU_PANEL_STATISTICS, 0, 0);
    if (panel != INVALID_INDEX && !dock_place_edge(d, panel, 0, DOCK_RIGHT, 0.22f)) dock_panel_remove(d, panel);
}

// View > Solution Explorer shows (or makes) the first view; New Solution
// Explorer View adds the next free one beside it.
static void gpu_show_explorer(b32 another) {
    Dock* d = &g_gpu.dock;
    u32 first = INVALID_INDEX;
    u32 free_view = INVALID_INDEX;
    for (u32 v = 0; v < GPU_EXPLORER_VIEWS; ++v) {
        u32 panel = dock_find(d, GPU_PANEL_EXPLORER, v);
        if (panel != INVALID_INDEX && first == INVALID_INDEX) first = panel;
        if (panel == INVALID_INDEX && free_view == INVALID_INDEX) free_view = v;
    }
    if (!another && first != INVALID_INDEX) {
        gpu_activate_panel(first);
        gpu_focus_panel(first);
        return;
    }
    if (free_view == INVALID_INDEX) return;
    u32 panel = dock_panel_add(d, GPU_PANEL_EXPLORER, free_view, 0);
    if (panel == INVALID_INDEX) return;
    b32 placed = first != INVALID_INDEX && d->panel_node[first] != INVALID_INDEX
                     ? dock_place(d, panel, d->panel_node[first], DOCK_BOTTOM, 0, 0.5f)
                     : dock_place_edge(d, panel, 0, DOCK_LEFT, 0.22f);
    if (!placed) {
        dock_panel_remove(d, panel);
        return;
    }
    // A new view starts like the first one: same expanded nodes and selection.
    GpuExplorerView* view = &g_gpu.explorers[free_view];
    Explorer* e = gpu_view_explorer(free_view);
    Explorer* source = gpu_view_explorer(0);
    if (e && source && e != source) {
        memcpy(e->expanded, source->expanded, g_gpu.workspace.tree.count);
        explorer_rebuild(e);
    }
    ui_tree_view_init(&view->tree);
    view->selected_node = g_gpu.selected_node;
    gpu_sync_tree_selection(free_view);
    gpu_activate_panel(panel);
    gpu_focus_panel(panel);
}

static b32 gpu_file_dialog(const wchar_t* title, const wchar_t* filter, wchar_t* path) {
    path[0] = 0;
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_gpu.window.hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = path;
    ofn.nMaxFile = WORKSPACE_PATH_CAPACITY;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&ofn) != 0;
}

