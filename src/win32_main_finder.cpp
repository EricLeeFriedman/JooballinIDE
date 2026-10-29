// win32_main_finder.cpp - The finder (Open Any File, Go To Symbol, Find in Files) and the Find Results panel.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Finder.

static UiId gpu_finder_field_id(void) {
    return ui_id(&g_gpu.ui, STR("finder field"));
}

static void gpu_finder_post(void) {
    finder_query(&g_gpu.finder, &g_gpu.search, g_gpu.finder.mode, ui_text_field_string(&g_gpu.finder_field),
                 workspace_ready(&g_gpu.workspace));
    ui_list_view_init(&g_gpu.finder_list);
    gpu_dirty();
}

// Shows the finder in `mode`. `text` (may be null) replaces the query; a
// mode switch without text clears it; reopening keeps it, selected.
static void gpu_show_finder(u32 mode, const char* text) {
    if (!g_gpu.search_ready) return;
    b32 switched = g_gpu.finder.mode != mode;
    if (!g_gpu.finder_open) g_gpu.finder_return = g_gpu.ui.focus;
    g_gpu.finder_open = 1;
    g_gpu.finder.mode = mode;
    if (text) ui_text_field_set(&g_gpu.finder_field, str_cstr(text));
    else if (switched) ui_text_field_set(&g_gpu.finder_field, STR(""));
    else ui_text_field_set(&g_gpu.finder_field, ui_text_field_string(&g_gpu.finder_field));
    ui_set_focus(&g_gpu.ui, gpu_finder_field_id());
    gpu_finder_post();
    if (g_gpu.window.hwnd && !g_gpu.finder_timer) {
        g_gpu.finder_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_FINDER, GPU_FINDER_TIMER_MS, 0) != 0;
    }
}

static void gpu_close_finder(void) {
    if (!g_gpu.finder_open) return;
    g_gpu.finder_open = 0;
    if (ui_has_focus(&g_gpu.ui, gpu_finder_field_id())) ui_set_focus(&g_gpu.ui, g_gpu.finder_return);
    if (g_gpu.finder_timer && g_gpu.window.hwnd) KillTimer(g_gpu.window.hwnd, GPU_TIMER_FINDER);
    g_gpu.finder_timer = 0;
    gpu_dirty();
}

// Byte offset on `line` (UTF-8) of a UTF-16 column.
static u32 gpu_utf16_to_byte(String line, u32 column) {
    u32 units = 0;
    u32 i = 0;
    while (i < line.len && units < column) {
        u8 c = (u8)line.data[i];
        u32 length = c < 0x80 ? 1u : c < 0xE0 ? 2u : c < 0xF0 ? 3u : 4u;
        units += length == 4 ? 2u : 1u;
        i = MIN(i + length, line.len);
    }
    return i;
}

// Selects a result's file in the tree, opens it and shows the match.
// Returns where the keyboard should go: the document, else the tree.
static UiId gpu_open_target(const FinderTarget* target) {
    Workspace* ws = &g_gpu.workspace;
    if (!workspace_ready(ws) || target->node >= ws->tree.count) return g_gpu.ui.focus;
    u32 view = g_gpu.explorer_view;
    Explorer* explorer = gpu_view_explorer(view);
    if (explorer) {
        u32 row = explorer_reveal(explorer, target->node);
        g_gpu.explorers[view].tree.selected = row;
        g_gpu.explorers[view].tree.reveal = row;
        g_gpu.explorers[view].selected_node = target->node;
    }
    gpu_select_node(target->node);
    GpuDocument* doc = gpu_active_document();
    if (doc && doc->node == target->node && target->line) {
        EditorBuffer* e = &doc->editor;
        u32 line = MIN(target->line, e->line_count) - 1;
        String text = editor_line(e, line);
        u32 start = gpu_utf16_to_byte(text, target->column);
        String rest = str_make(text.data + start, text.len - start);
        u32 end = start + gpu_utf16_to_byte(rest, target->length);
        u32 base = editor_line_start(e, line);
        editor_set_caret(e, base + end, base + start);
        // The match shows a few lines below the top.
        f32 line_h = MAX(ceilf(g_gpu.ui.font[UI_FONT_CODE].line_height), 1.0f);
        doc->view.scroll_y = (f32)(line > 5 ? line - 5 : 0) * line_h;
        doc->view.reveal = 1;
        gpu_dirty();
        return gpu_document_id(doc);
    }
    gpu_dirty();
    return gpu_explorer_id(view);
}

static String gpu_finder_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    return finder_cell(&g_gpu.finder, &g_gpu.search, row, column, buffer, capacity);
}

static void gpu_finder(Ui* ui, UiRect screen) {
    if (!g_gpu.finder_open) return;
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    Finder* f = &g_gpu.finder;
    b32 loaded = workspace_ready(&g_gpu.workspace);
    // A press outside closes it; the press still reaches what is there.
    if (input->buttons_pressed && ui_width(g_gpu.finder_rect) > 0.0f &&
        !ui_contains(g_gpu.finder_rect, input->mouse_x, input->mouse_y)) {
        gpu_close_finder();
        return;
    }
    if (!loaded) finder_reset(f);
    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    f32 pad = m->padding;
    f32 w = MIN(floorf(1100.0f * m->scale), ui_width(screen) - 4.0f * pad);
    f32 top = screen.y0 + m->title_height + floorf(24.0f * m->scale);
    f32 h = MIN(floorf(640.0f * m->scale), screen.y1 - top - 2.0f * pad);
    f32 x = floorf(screen.x0 + (ui_width(screen) - w) * 0.5f);
    UiRect box = ui_rect(x, top, x + w, top + MAX(h, 0.0f));
    g_gpu.finder_rect = box;
    ui_register_hit(ui, ui_id(ui, STR("finder")), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->popup);

    UiRect caption = ui_cut_top(&inner, m->tab_height);
    UiRect close = ui_cut_right(&caption, m->tab_height);
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("finder close")), close, 0);
    if (close_resp.hovered) ui_fill(ui, close, c->hover);
    ui_icon(ui, close, UI_ICON_CLOSE, c->text);
    ui_cut_left(&caption, pad);
    ui_text(ui, UI_FONT_UI, caption, str_cstr(finder_title(f->mode)), c->text, UI_ALIGN_LEFT);
    UiRect body = ui_shrink(inner, pad);
    body.y0 = inner.y0;
    UiRect field = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, pad * 0.5f);
    UiRect status = ui_cut_bottom(&body, m->row_height);

    if (loaded && finder_poll(f, &g_gpu.search)) {
        g_gpu.finder_list.selected = f->selected;
        g_gpu.finder_list.reveal = f->selected;
    }
    u32 result = ui_text_field(ui, gpu_finder_field_id(), field, &g_gpu.finder_field,
                               str_cstr(finder_placeholder(f->mode)));
    if (result & UI_TEXT_CHANGED) gpu_finder_post();
    // The field keeps the keyboard; arrows and pages move through the results.
    if (ui_has_focus(ui, gpu_finder_field_id())) {
        s32 page = (s32)g_gpu.finder_list.page_rows;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(&g_gpu.finder_list, 1, f->count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(&g_gpu.finder_list, -1, f->count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(&g_gpu.finder_list, page, f->count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(&g_gpu.finder_list, -page, f->count);
    }
    UiListColumn columns[FINDER_COLUMNS];
    b32 located = f->mode == SEARCH_FIND_ALL || f->mode == SEARCH_REFERENCES;
    const f32 weights[3][FINDER_COLUMNS] = { { 28.0f, 20.0f, 52.0f }, { 38.0f, 18.0f, 44.0f }, { 20.0f, 35.0f, 45.0f } };
    const f32* weight = located ? weights[2] : f->mode == SEARCH_FILES ? weights[0] : weights[1];
    for (u32 i = 0; i < FINDER_COLUMNS; ++i) {
        columns[i].title = finder_column_title(f->mode, i);
        columns[i].weight = weight[i];
    }
    UiListResult list;
    ui_list_view(ui, ui_id(ui, STR("finder list")), body, &g_gpu.finder_list, f->count, columns, FINDER_COLUMNS,
                 gpu_finder_cell, 0, 0, &list);
    f->selected = g_gpu.finder_list.selected;
    char text[256];
    u32 length = finder_status(f, &g_gpu.search, loaded, g_gpu.workspace.state == WORKSPACE_LOADING, text,
                               sizeof(text));
    ui_text(ui, UI_FONT_UI, status, str_make(text, length), c->text_dim, UI_ALIGN_LEFT);
    ui_set_layer(ui, previous_layer);

    u32 open = INVALID_INDEX;
    if (list.activated != INVALID_INDEX) open = list.activated;
    else if ((result & UI_TEXT_SUBMITTED) && f->selected != INVALID_INDEX) open = f->selected;
    if (open != INVALID_INDEX) {
        FinderTarget target;
        if (finder_target(f, &g_gpu.search, open, &target)) {
            // The target decides where the keyboard goes once the finder closes.
            g_gpu.finder_return = gpu_open_target(&target);
            gpu_close_finder();
        }
    } else if ((result & UI_TEXT_CANCELLED) || close_resp.clicked) {
        gpu_close_finder();
    }
}

// ---------------------------------------------------------------------------
// Find Results: the results of Find All References in a tool panel docked
// with the Output panel. There is one; finding again replaces its results.

static u32 gpu_show_bottom_panel(u32 kind);

static UiId gpu_refs_field_id(void) {
    return ui_id(&g_gpu.ui, STR("references field"));
}

static UiId gpu_refs_list_id(void) {
    return ui_id(&g_gpu.ui, STR("references list"));
}

// Posts the field's identifier; results stream in on the timer.
static void gpu_refs_post(void) {
    g_gpu.refs_loaded = workspace_ready(&g_gpu.workspace);
    finder_query(&g_gpu.refs, &g_gpu.search, SEARCH_REFERENCES, ui_text_field_string(&g_gpu.refs_field),
                 g_gpu.refs_loaded);
    ui_list_view_init(&g_gpu.refs_list);
    if (g_gpu.window.hwnd && !g_gpu.refs_timer) {
        g_gpu.refs_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_REFERENCES, GPU_FINDER_TIMER_MS, 0) != 0;
    }
    gpu_dirty();
}

// Shows the Find Results panel (made with the Output panel and the terminal
// when missing).
// With `name`, finds its references and gives the keyboard to the results;
// without, the identifier field takes it.
static void gpu_show_references(const char* name) {
    if (!g_gpu.search_ready) return;
    if (gpu_show_bottom_panel(GPU_PANEL_FIND_RESULTS) == INVALID_INDEX) return;
    if (name) {
        ui_text_field_set(&g_gpu.refs_field, str_cstr(name));
        gpu_refs_post();
        ui_set_focus(&g_gpu.ui, gpu_refs_list_id());
    } else {
        ui_text_field_set(&g_gpu.refs_field, ui_text_field_string(&g_gpu.refs_field));
        ui_set_focus(&g_gpu.ui, gpu_refs_field_id());
    }
}

// Copies newer results; returns 1 when there is something to repaint. The
// timer stops once the results are final.
static b32 gpu_refs_poll(void) {
    if (!g_gpu.search_ready || !workspace_ready(&g_gpu.workspace)) return 0;
    b32 changed = finder_poll(&g_gpu.refs, &g_gpu.search);
    if (changed) {
        g_gpu.refs_list.selected = g_gpu.refs.selected;
        if (g_gpu.refs.selected != INVALID_INDEX) g_gpu.refs_list.reveal = g_gpu.refs.selected;
    }
    return changed || g_gpu.refs.searching;
}

static String gpu_refs_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    return finder_cell(&g_gpu.refs, &g_gpu.search, row, column, buffer, capacity);
}

static void gpu_references_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    Finder* f = &g_gpu.refs;
    b32 loaded = g_gpu.search_ready && workspace_ready(&g_gpu.workspace);
    ui_fill(ui, r, c->background);
    if (!g_gpu.search_ready) return;
    f->mode = SEARCH_REFERENCES;
    // The solution came or went since the query was posted: post it again.
    if (loaded != g_gpu.refs_loaded) gpu_refs_post();
    if (!loaded) finder_reset(f);
    else gpu_refs_poll();

    UiRect body = ui_shrink(r, m->padding * 0.5f);
    UiRect top = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    UiRect status = ui_cut_bottom(&body, m->row_height);
    UiRect label = ui_cut_left(&top, ui_text_width(ui, UI_FONT_UI, STR("References to")) + m->padding);
    ui_text(ui, UI_FONT_UI, label, STR("References to"), c->text_dim, UI_ALIGN_LEFT);
    UiRect field = ui_cut_left(&top, MIN(ui_width(top), floorf(360.0f * m->scale)));
    UiId field_id = gpu_refs_field_id();
    u32 edit = ui_text_field(ui, field_id, field, &g_gpu.refs_field, str_cstr(finder_placeholder(SEARCH_REFERENCES)));
    if (edit & UI_TEXT_CHANGED) gpu_refs_post();
    // The field keeps the keyboard; arrows and pages move through the results.
    if (ui_has_focus(ui, field_id)) {
        s32 page = (s32)g_gpu.refs_list.page_rows;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(&g_gpu.refs_list, 1, f->count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(&g_gpu.refs_list, -1, f->count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(&g_gpu.refs_list, page, f->count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(&g_gpu.refs_list, -page, f->count);
    }

    UiListColumn columns[FINDER_COLUMNS];
    const f32 weights[FINDER_COLUMNS] = { 20.0f, 35.0f, 45.0f };
    for (u32 i = 0; i < FINDER_COLUMNS; ++i) {
        columns[i].title = finder_column_title(SEARCH_REFERENCES, i);
        columns[i].weight = weights[i];
    }
    UiListResult list;
    ui_list_view(ui, gpu_refs_list_id(), body, &g_gpu.refs_list, f->count, columns, FINDER_COLUMNS, gpu_refs_cell, 0,
                 1, &list);
    f->selected = g_gpu.refs_list.selected;
    char text[256];
    u32 length = finder_status(f, &g_gpu.search, loaded, g_gpu.workspace.state == WORKSPACE_LOADING, text,
                               sizeof(text));
    ui_text(ui, UI_FONT_UI, status, str_make(text, length), c->text_dim, UI_ALIGN_LEFT);

    // Double click or Enter opens a result and gives the keyboard to it.
    u32 open = list.activated;
    if (open == INVALID_INDEX && (edit & UI_TEXT_SUBMITTED)) open = f->selected;
    FinderTarget target;
    if (open != INVALID_INDEX && finder_target(f, &g_gpu.search, open, &target)) {
        ui_set_focus(ui, gpu_open_target(&target));
    } else if (edit & UI_TEXT_CANCELLED) {
        GpuDocument* doc = gpu_active_document();
        if (doc) ui_set_focus(ui, gpu_document_id(doc));
    }
}

