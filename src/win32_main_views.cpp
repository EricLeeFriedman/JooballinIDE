// win32_main_views.cpp - Drawing the panels: documents, the find bar, details, Explorer views, statistics.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Frame.

static f32 gpu_round(f32 value) {
    return floorf(value + 0.5f);
}

static void gpu_panel_line(Ui* ui, UiRect* area, u32 color, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h), str_cstr(text), color, UI_ALIGN_LEFT);
}

static void gpu_panel_heading(Ui* ui, UiRect* area, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_cut_top(area, h * 0.5f);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h * 1.3f), str_cstr(text), ui->colors.accent, UI_ALIGN_LEFT);
}

static void gpu_stats_panel(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->panel);
    ui_set_clip(ui, r);
    UiRect area = ui_shrink(r, ui->m.padding);
    const RendererInfo* info = renderer_info(g_gpu.renderer);
    const GlyphAtlasStats* glyphs = &g_gpu.atlas.stats;
    char line[256];
    gpu_panel_heading(ui, &area, "RENDERER");
    gpu_panel_line(ui, &area, c->text, info->software ? "Direct3D 11 (WARP software)" : "Direct3D 11 (hardware)");
    gpu_panel_line(ui, &area, c->text_dim, info->adapter);
    snprintf(line, sizeof(line), "Feature level %u_%u", info->feature_level >> 12, (info->feature_level >> 8) & 0xF);
    gpu_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "DPI %u (%u%%)", g_gpu.window.dpi, (u32)gpu_round(ui->m.scale * 100.0f));
    gpu_panel_line(ui, &area, c->text_dim, line);

    gpu_panel_heading(ui, &area, "LAST FRAME");
    snprintf(line, sizeof(line), "Build %.3f ms, submit %.3f ms", g_gpu.build_ms, g_gpu.submit_ms);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u quads", g_gpu.quads);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "Frame memory %.1f of %u KB", (f64)g_gpu.frame_bytes / 1024.0,
             (u32)(ui_memory_frame(&g_gpu.ui_memory)->capacity / 1024));
    gpu_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "%u frames drawn", g_gpu.window.frames);
    gpu_panel_line(ui, &area, c->text_dim, line);
    if (g_gpu.overflowed) gpu_panel_line(ui, &area, c->close_hover, "Draw list full: quads dropped");

    gpu_panel_heading(ui, &area, "GLYPH ATLAS");
    snprintf(line, sizeof(line), "%u x %u, 8-bit coverage", g_gpu.atlas.width, g_gpu.atlas.height);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u glyphs cached, %u rasterized", glyphs->glyphs, glyphs->rasterized);
    gpu_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u shelves evicted, %u failures", glyphs->evicted_shelves, glyphs->failures);
    gpu_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "%u icons, image page %u x %u", g_gpu.icons.slot_count, g_gpu.atlas.image_width,
             g_gpu.atlas.image_height);
    gpu_panel_line(ui, &area, c->text_dim, line);

    gpu_panel_heading(ui, &area, "FONTS");
    gpu_panel_line(ui, &area, c->text, g_gpu.font_files[UI_FONT_UI]);
    snprintf(line, sizeof(line), "%s, %.0f pt", g_gpu.font_files[UI_FONT_CODE], (f64)g_gpu.code_points);
    gpu_panel_line(ui, &area, c->text, line);
    gpu_panel_line(ui, &area, c->text_dim,
                   g_gpu.font_loaded[UI_FONT_ICON] ? g_gpu.font_files[UI_FONT_ICON] : "(no symbol font)");
    ui_reset_clip(ui);
}

static const UiMenuItem g_document_context[] = {
    { STR("Find All &References"), STR("Alt+Shift+F"), GPU_CMD_FIND_REFERENCES_AT, 0, 0, 0 },
    { STR("Toggle &Header/Source File"), STR("Alt+O"), GPU_CMD_TOGGLE_HEADER_SOURCE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Undo"), STR("Ctrl+Z"), GPU_CMD_UNDO, 0, 0, 0 },
    { STR("&Redo"), STR("Ctrl+Y"), GPU_CMD_REDO, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Cu&t"), STR("Ctrl+X"), GPU_CMD_CUT, 0, 0, 0 },
    { STR("&Copy"), STR("Ctrl+C"), GPU_CMD_COPY, 0, 0, 0 },
    { STR("&Paste"), STR("Ctrl+V"), GPU_CMD_PASTE, 0, 0, 0 },
    { STR("&Delete"), STR("Del"), GPU_CMD_DELETE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Select &All"), STR("Ctrl+A"), GPU_CMD_SELECT_ALL, 0, 0, 0 },
};

static_assert(UI_CODE_COLORS == SYNTAX_KIND_COUNT, "the editor palette needs a color per SyntaxKind");

// Syntax colors of a document drawn this frame (made again only when its
// text, the solution's declared names or the .NET colors changed).
static const GpuKinds* gpu_classify(GpuDocument* doc) {
    GpuKinds* entry = 0;
    for (u32 i = 0; i < GPU_KINDS_CACHE; ++i) {
        GpuKinds* k = &g_gpu.kinds[i];
        if (k->document == doc) {
            entry = k;
            break;
        }
        if (!entry || k->used < entry->used) entry = k;
    }
    entry->used = ++g_gpu.kinds_clock;
    if (entry->document == doc && entry->version == doc->editor.version && entry->epoch == g_gpu.symbols_epoch) {
        return entry;
    }
    String text = editor_text(&doc->editor);
    syntax_classify_utf8(text.data, text.len, (SyntaxLanguage)doc->language, g_gpu.kinds_wide, g_gpu.kinds_scratch,
                         entry->kinds);
    b32 code = doc->language == SYNTAX_LANG_C || doc->language == SYNTAX_LANG_CSHARP;
    if (code && g_gpu.search_ready && workspace_ready(&g_gpu.workspace)) {
        symbol_colors_apply(&g_gpu.search, text.data, text.len, entry->kinds);
    }
    // C# colors the types of its assemblies once the worker read them.
    if (doc->language == SYNTAX_LANG_CSHARP && g_gpu.completion.worker) {
        completion_worker_want_dotnet(g_gpu.completion.worker);
        symbol_colors_apply_dotnet(g_gpu.dotnet_colors, text.data, text.len, entry->kinds);
    }
    entry->document = doc;
    entry->version = doc->editor.version;
    entry->epoch = g_gpu.symbols_epoch;
    entry->length = text.len;
    return entry;
}

static f32 gpu_button(Ui* ui, UiRect* row, const char* label, UiId id, b32* clicked) {
    const UiColors* c = &ui->colors;
    f32 w = ui_text_width(ui, UI_FONT_UI, str_cstr(label)) + 2.0f * ui->m.padding;
    UiRect b = ui_cut_left(row, w);
    UiResponse resp = ui_interact(ui, id, b, 0);
    ui_fill(ui, b, resp.held ? c->pressed : resp.hovered ? c->hover : c->button);
    ui_text(ui, UI_FONT_UI, b, str_cstr(label), resp.held ? c->accent_text : c->text, UI_ALIGN_CENTER);
    *clicked = resp.clicked;
    return w;
}

static void gpu_dotnet_colors_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_DOTNET_COLORS, 0, 0);
}

// Takes the worker's newest .NET colors: C# documents color again.
static void gpu_dotnet_colors_poll(void) {
    const DotnetColors* colors = g_gpu.completion.worker ? completion_worker_colors(g_gpu.completion.worker) : 0;
    if (!colors) return;
    g_gpu.dotnet_colors = colors;
    ++g_gpu.symbols_epoch;
    gpu_dirty();
}

// Tells completion about the document drawn next (the one with the focus
// uses it). Code gets symbol completion; other text the document's words.
static void gpu_completion_configure(GpuDocument* doc) {
    UiCompletion* c = &g_gpu.completion;
    b32 editable = doc != &g_gpu.output && !gpu_read_only(doc);
    u32 lang = doc->language;
    c->enabled = editable && lang != SYNTAX_LANG_PLAIN && lang != SYNTAX_LANG_JSON && lang != SYNTAX_LANG_MARKUP;
    c->language = lang == SYNTAX_LANG_C ? SOURCE_C_FAMILY : lang == SYNTAX_LANG_CSHARP ? SOURCE_CSHARP : SOURCE_NONE;
    c->use_index = g_gpu.search_ready && workspace_ready(&g_gpu.workspace);
    c->file = c->use_index ? search_file_index(&g_gpu.search, str_cstr(doc->path)) : INVALID_INDEX;
    doc->view.completion = editable ? c : 0;
}

// Repaints while the completion worker still has results coming.
static void gpu_completion_timer(b32 waiting) {
    HWND hwnd = g_gpu.window.hwnd;
    if (waiting && !g_gpu.completion_timer && hwnd) {
        g_gpu.completion_timer = SetTimer(hwnd, GPU_TIMER_COMPLETION, GPU_COMPLETION_TIMER_MS, 0) != 0;
    } else if (!waiting && g_gpu.completion_timer) {
        KillTimer(hwnd, GPU_TIMER_COMPLETION);
        g_gpu.completion_timer = 0;
    }
}

// Edit > IntelliSense.
static void gpu_intellisense(u32 command) {
    GpuDocument* doc = gpu_active_document();
    if (!doc) return;
    gpu_completion_configure(doc);
    if (command == GPU_CMD_LIST_MEMBERS) ui_completion_list_members(&g_gpu.completion, &doc->editor);
    else if (command == GPU_CMD_COMPLETE_WORD) ui_completion_complete_word(&g_gpu.completion, &doc->editor);
    else ui_completion_parameter_info(&g_gpu.completion, &doc->editor);
    ui_set_focus(&g_gpu.ui, gpu_document_id(doc));
    gpu_dirty();
}

// The find bar over the active document.
static void gpu_find_bar(Ui* ui, UiRect r, GpuDocument* doc) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    ui_fill(ui, r, c->panel);
    UiRect row = ui_shrink(r, m->padding * 0.5f);
    UiRect field = ui_cut_left(&row, MIN(floorf(320.0f * m->scale), ui_width(row) * 0.5f));
    u32 result = ui_text_field(ui, gpu_find_field_id(), field, &g_gpu.find_field, STR("Find"));
    b32 focused = ui_has_focus(ui, gpu_find_field_id());
    if (focused && ui_key(ui, UI_KEY_ENTER, UI_MOD_SHIFT)) gpu_find_step(0);
    else if (result & UI_TEXT_SUBMITTED) gpu_find_step(1);
    if (result & UI_TEXT_CANCELLED) {
        gpu_close_find();
        return;
    }
    String needle = ui_text_field_string(&g_gpu.find_field);
    if ((result & UI_TEXT_CHANGED) || g_gpu.find_document != doc || g_gpu.find_version != doc->editor.version) {
        g_gpu.find_count = editor_count_matches(&doc->editor, needle, 100000);
        g_gpu.find_document = doc;
        g_gpu.find_version = doc->editor.version;
    }
    ui_cut_left(&row, m->padding);
    b32 previous = 0, next = 0, close = 0;
    gpu_button(ui, &row, "Previous", ui_id(ui, STR("find previous")), &previous);
    ui_cut_left(&row, m->padding * 0.5f);
    gpu_button(ui, &row, "Next", ui_id(ui, STR("find next")), &next);
    ui_cut_left(&row, m->padding);
    UiRect close_rect = ui_cut_right(&row, ui_height(row));
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("find close")), close_rect, 0);
    if (close_resp.hovered) ui_fill(ui, close_rect, c->hover);
    ui_icon(ui, close_rect, UI_ICON_CLOSE, c->text);
    close = close_resp.clicked;
    char status[64];
    int n = !needle.len ? 0
            : g_gpu.find_count == 0 ? snprintf(status, sizeof(status), "No results")
            : snprintf(status, sizeof(status), "%u match%s", g_gpu.find_count, g_gpu.find_count == 1 ? "" : "es");
    ui_text(ui, UI_FONT_UI, row, str_make(status, (u32)MAX(n, 0)), c->text_dim, UI_ALIGN_LEFT);
    if (previous) gpu_find_step(0);
    if (next) gpu_find_step(1);
    if (close) gpu_close_find();
}

static u32 gpu_document_view(Ui* ui, UiRect r, GpuDocument* doc) {
    UiInput* input = &ui->vp->input;
    UiId id = gpu_document_id(doc);
    b32 read_only = gpu_read_only(doc);
    b32 active = doc == gpu_active_document();
    // Ctrl + wheel over the text zooms.
    if (input->wheel != 0.0f && (input->modifiers & UI_MOD_CTRL) && ui_mouse_over(ui, r)) {
        gpu_zoom(g_gpu.code_points + input->wheel);
        input->wheel = 0.0f;
    }
    // Find works on the active document.
    b32 find = g_gpu.find_open && active;
    if (find) gpu_find_bar(ui, ui_cut_top(&r, ui->m.button_height + ui->m.padding), doc);
    // The build's output is plain text that changes while it streams in.
    const GpuKinds* kinds = doc == &g_gpu.output ? 0 : gpu_classify(doc);
    doc->view.find = find ? ui_text_field_string(&g_gpu.find_field) : str_make("", 0);
    doc->view.read_only = read_only;
    gpu_completion_configure(doc);
    UiEditorResult result;
    ui_editor(ui, id, r, &doc->editor, &doc->view, kinds ? kinds->kinds : 0, kinds ? kinds->length : 0, &result);
    if (ui_has_focus(ui, id)) {
        ui_completion_frame(&g_gpu.completion, ui, &doc->editor, &result);
        gpu_completion_timer(ui_completion_waiting(&g_gpu.completion));
    } else if (g_gpu.completion.editor == &doc->editor) {
        ui_completion_close(&g_gpu.completion);
        gpu_completion_timer(0);
    }
    if (result.changed) gpu_dirty();
    if (result.context) ui_open_context_menu(ui, id, result.context_x, result.context_y, 0);
    if (ui_has_focus(ui, id) && ui_key(ui, UI_KEY_MENU, 0)) {
        ui_open_context_menu(ui, id, r.x0 + ui->m.padding * 4.0f, r.y0 + ui->m.padding * 4.0f, 1);
    }
    UiMenuItem items[ARRAY_COUNT(g_document_context)];
    memcpy(items, g_document_context, sizeof(items));
    char word[SEARCH_MAX_QUERY + 1];
    if (read_only || !workspace_ready(&g_gpu.workspace) || !gpu_caret_word(word, sizeof(word))) {
        items[0].flags = UI_MENU_DISABLED;
    }
    if (read_only || !tree_counterpart_kind(str_cstr(doc->path))) items[1].flags = UI_MENU_DISABLED;
    if (read_only) {
        for (u32 i = 3; i < ARRAY_COUNT(items); ++i) {
            u32 command = items[i].command;
            if (command && command != GPU_CMD_COPY && command != GPU_CMD_SELECT_ALL) items[i].flags = UI_MENU_DISABLED;
        }
    }
    return ui_context_menu(ui, id, items, ARRAY_COUNT(items));
}

// "Name: value" lines of the selected node, names in one column.
static void gpu_details_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->background);
    UiRect area = ui_shrink(r, ui->m.padding);
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height * 1.25f);
    String text = str_make(g_gpu.details, g_gpu.details_length);
    u32 lines = g_gpu.details_error ? 2u : 0u;
    f32 name_w = 0.0f;
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        u32 colon = str_find(str_make(text.data + i, end - i), STR(": "), 0);
        if (colon != INVALID_INDEX) name_w = MAX(name_w, ui_text_width(ui, UI_FONT_UI, str_make(text.data + i, colon)));
        ++lines;
        i = end + 1;
    }
    name_w += ui->m.padding * 2.0f;
    f32 content = (f32)lines * line_h;
    ui_wheel_scroll(ui, r, 3.0f * line_h, content - ui_height(area), &g_gpu.details_scroll);
    ui_set_clip(ui, r);
    f32 y = area.y0 - floorf(g_gpu.details_scroll);
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        String line = str_make(text.data + i, end - i);
        u32 colon = str_find(line, STR(": "), 0);
        UiRect row = ui_rect(area.x0, y, area.x1, y + line_h);
        if (y + line_h > r.y0 && y < r.y1) {
            if (colon != INVALID_INDEX) {
                ui_text(ui, UI_FONT_UI, row, str_make(line.data, colon), c->text_dim, UI_ALIGN_LEFT);
                ui_text(ui, UI_FONT_UI, ui_rect(row.x0 + name_w, row.y0, row.x1, row.y1),
                        str_make(line.data + colon + 2, line.len - colon - 2), c->text, UI_ALIGN_LEFT);
            } else {
                ui_text(ui, UI_FONT_UI, row, line, c->text, UI_ALIGN_LEFT);
            }
        }
        y += line_h;
        i = end + 1;
    }
    if (g_gpu.details_error) {
        y += line_h;
        ui_text(ui, UI_FONT_UI, ui_rect(area.x0, y, area.x1, y + line_h), str_cstr(g_gpu.details_error), c->text_dim,
                UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);
}

static const UiMenuItem g_explorer_context[] = {
    { STR("&Open"), STR("Enter"), GPU_CMD_OPEN_SELECTED, 0, 0, 0 },
    { STR("Add New &Project..."), STR(""), GPU_CMD_ADD_PROJECT, 0, 0, 0 },
    { STR("Add New &Item..."), STR("Ctrl+Shift+A"), GPU_CMD_ADD_ITEM, 0, 0, 0 },
    { STR("Add &Reference..."), STR(""), GPU_CMD_ADD_REFERENCE, 0, 0, 0 },
    { STR("Re&move"), STR("Del"), GPU_CMD_REMOVE_REFERENCE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Expand All"), STR(""), GPU_CMD_EXPAND_ALL, 0, 0, 0 },
    { STR("&Collapse All"), STR(""), GPU_CMD_COLLAPSE_ALL, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Open Containing Folder in File E&xplorer"), STR(""), GPU_CMD_REVEAL_EXPLORER, 0, 0, 0 },
    { STR("Open Containing Folder in &Terminal"), STR(""), GPU_CMD_REVEAL_TERMINAL, 0, 0, 0 },
};

static u32 gpu_explorer(Ui* ui, UiRect r, u32 view) {
    const UiColors* c = &ui->colors;
    Workspace* ws = &g_gpu.workspace;
    ui_fill(ui, r, c->panel);
    Explorer* e = gpu_view_explorer(view);
    if (!e) {
        UiRect text = ui_shrink(r, ui->m.padding);
        text.y1 = text.y0 + ui->m.row_height;
        const char* message = ws->state == WORKSPACE_LOADING ? "Loading..."
                              : workspace_ready(ws)          ? "Not enough memory for another view"
                                                             : "No solution open";
        ui_text(ui, UI_FONT_UI, text, str_cstr(message), c->text_dim, UI_ALIGN_LEFT);
        return 0;
    }
    GpuExplorerView* v = &g_gpu.explorers[view];
    UiId id = gpu_explorer_id(view);
    UiTreeResult result;
    ui_tree_view(ui, id, r, &v->tree, e->row_count, gpu_tree_row, e, &result);
    if (result.selected != INVALID_INDEX) {
        v->selected_node = e->rows[result.selected];
        g_gpu.explorer_view = view;
        gpu_select_node(v->selected_node);
    }
    if (result.toggled != INVALID_INDEX) {
        explorer_toggle(e, e->rows[result.toggled]);
        gpu_sync_tree_selection(view);
    }
    if (result.activated != INVALID_INDEX) {
        u32 node = e->rows[result.activated];
        if (ws->tree.nodes[node].child_count) {
            explorer_toggle(e, node);
            gpu_sync_tree_selection(view);
        } else {
            gpu_select_node(node);
        }
    }
    if (result.context != INVALID_INDEX) {
        g_gpu.explorer_view = view;
        ui_open_context_menu(ui, id, result.context_x, result.context_y, result.context_keyboard);
    }
    if (!ui_context_menu_open(ui, id)) {
        // Del removes the selected reference, like Visual Studio's.
        if (ui_has_focus(ui, id) && ui_key(ui, UI_KEY_DELETE, 0)) {
            g_gpu.explorer_view = view;
            return GPU_CMD_REMOVE_REFERENCE;
        }
        return 0;
    }
    // Nodes without a file of their own (folders, references, ...) have no
    // containing folder to open; only references can be removed.
    UiMenuItem items[ARRAY_COUNT(g_explorer_context)];
    memcpy(items, g_explorer_context, sizeof(items));
    u32 node = v->selected_node;
    b32 no_path = node >= ws->tree.count || tree_node_path(&ws->tree, &ws->sol, node).len == 0;
    u32 owner = INVALID_INDEX;
    b32 removable = gpu_selected_reference(&owner) != INVALID_INDEX;
    for (u32 i = 0; i < ARRAY_COUNT(items); ++i) {
        u32 command = items[i].command;
        if ((no_path && (command == GPU_CMD_REVEAL_EXPLORER || command == GPU_CMD_REVEAL_TERMINAL)) ||
            (!removable && command == GPU_CMD_REMOVE_REFERENCE)) {
            items[i].flags = UI_MENU_DISABLED;
        }
    }
    return ui_context_menu(ui, id, items, ARRAY_COUNT(items));
}

// Draws a panel's content; returns the command chosen in it.
static u32 gpu_panel_view(Ui* ui, u32 panel, UiRect r) {
    Dock* d = &g_gpu.dock;
    u32 command = 0;
    u32 kind = d->panel_kind[panel];
    UiId focus_id = 0;
    GpuDocument* doc = gpu_panel_document(panel);
    if (doc) {
        command = gpu_document_view(ui, r, doc);
        focus_id = gpu_document_id(doc);
    } else if (kind == GPU_PANEL_EXPLORER) {
        command = gpu_explorer(ui, r, d->panel_instance[panel]);
        focus_id = gpu_explorer_id(d->panel_instance[panel]);
    } else if (kind == GPU_PANEL_DETAILS) {
        if (workspace_ready(&g_gpu.workspace) && g_gpu.details_node != INVALID_INDEX) gpu_details_view(ui, r);
        else ui_fill(ui, r, ui->colors.background);
    } else if (kind == GPU_PANEL_FIND_RESULTS) {
        gpu_references_view(ui, r);
        focus_id = ui_has_focus(ui, gpu_refs_field_id()) ? gpu_refs_field_id() : gpu_refs_list_id();
    } else if (kind == GPU_PANEL_TERMINAL) {
        gpu_terminal_view(ui, r);
        focus_id = gpu_terminal_id();
    } else {
        gpu_stats_panel(ui, r);
    }
    // Working in a panel makes it the active one.
    if (focus_id && ui_has_focus(ui, focus_id) && d->active_panel != panel) gpu_activate_panel(panel);
    return command;
}

// Re-adds the open documents' panels where documents go (after the layout
// was replaced), most recently used last so it is shown.
static void gpu_place_document_panels(void) {
    Dock* d = &g_gpu.dock;
    if (g_gpu.workspace.state == WORKSPACE_EMPTY) gpu_show_welcome();
    if (g_gpu.details_node != INVALID_INDEX && workspace_ready(&g_gpu.workspace)) gpu_show_document_panel(GPU_PANEL_DETAILS);
    u32 order[GPU_DOCUMENT_SLOTS];
    u32 count = 0;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        if (!g_gpu.documents[i].used) continue;
        u32 at = count++;
        while (at > 0 && g_gpu.documents[order[at - 1]].last_used > g_gpu.documents[i].last_used) {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = i;
    }
    for (u32 i = 0; i < count; ++i) {
        GpuDocument* doc = &g_gpu.documents[order[i]];
        u32 panel = dock_panel_add(d, GPU_PANEL_DOCUMENT, order[i], DOCK_PANEL_DOCUMENT);
        if (panel != INVALID_INDEX && dock_place_document(d, panel)) {
            doc->panel = panel;
            dock_activate(d, panel);
        } else {
            // No room: the document closes (the layout has room for every slot).
            if (panel != INVALID_INDEX) dock_panel_remove(d, panel);
            doc->used = 0;
            doc->panel = INVALID_INDEX;
        }
    }
}

static void gpu_dock_panel_info(void* user, u32 panel, UiDockPanel* out) {
    (void)user;
    Dock* d = &g_gpu.dock;
    Ui* ui = &g_gpu.ui;
    switch (d->panel_kind[panel]) {
    case GPU_PANEL_DOCUMENT: {
        GpuDocument* doc = &g_gpu.documents[d->panel_instance[panel]];
        out->label = path_file_name(str_cstr(doc->path));
        out->icon = win32_icons_image(&g_gpu.icons, doc->icon, &g_gpu.atlas, (u32)ui->m.icon_size);
        out->flags = editor_dirty(&doc->editor) ? (u32)UI_TAB_DIRTY : 0u;
        break;
    }
    case GPU_PANEL_WELCOME: out->label = STR("Welcome"); break;
    case GPU_PANEL_DETAILS: out->label = STR("Details"); break;
    case GPU_PANEL_OUTPUT: out->label = STR("Output"); break;
    case GPU_PANEL_FIND_RESULTS: out->label = STR("Find Results"); break;
    case GPU_PANEL_TERMINAL: out->label = STR("Terminal"); break;
    case GPU_PANEL_EXPLORER: {
        static const String names[GPU_EXPLORER_VIEWS] = {
            STR("Solution Explorer"), STR("Solution Explorer (2)"), STR("Solution Explorer (3)"),
            STR("Solution Explorer (4)"),
        };
        out->label = names[MIN(d->panel_instance[panel], (u32)GPU_EXPLORER_VIEWS - 1)];
        break;
    }
    default: out->label = STR("Renderer Statistics"); break;
    }
}

