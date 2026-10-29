// win32_main_documents.cpp - Panels and documents: opening, activating and closing tabs.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Panels and documents.

// Focus ids of panel contents (stable whatever group shows them).
static UiId gpu_document_id(const GpuDocument* doc) {
    u64 slot = doc == &g_gpu.welcome  ? (u64)GPU_DOCUMENT_SLOTS
             : doc == &g_gpu.output ? (u64)GPU_DOCUMENT_SLOTS + 1
                                    : (u64)(doc - g_gpu.documents);
    return ui_part_id(0x646F63756D656E74ull, slot);
}

static UiId gpu_explorer_id(u32 view) {
    return ui_part_id(0x6578706C6F726572ull, view);
}

static UiId gpu_terminal_id(void) {
    return ui_part_id(0x7465726D696E616Cull, 0);
}

// The document a panel shows (a file, the welcome page or the build's
// output), or null.
static GpuDocument* gpu_panel_document(u32 panel) {
    Dock* d = &g_gpu.dock;
    if (!dock_panel_used(d, panel)) return 0;
    if (d->panel_kind[panel] == GPU_PANEL_DOCUMENT) return &g_gpu.documents[d->panel_instance[panel]];
    if (d->panel_kind[panel] == GPU_PANEL_WELCOME) return &g_gpu.welcome;
    if (d->panel_kind[panel] == GPU_PANEL_OUTPUT) return &g_gpu.output;
    return 0;
}

// The document of a panel that shows a file on disk, or null.
static GpuDocument* gpu_file_panel_document(u32 panel) {
    Dock* d = &g_gpu.dock;
    if (!dock_panel_used(d, panel) || d->panel_kind[panel] != GPU_PANEL_DOCUMENT) return 0;
    return &g_gpu.documents[d->panel_instance[panel]];
}

// Documents nothing edits: the welcome page and the build's output.
static b32 gpu_read_only(const GpuDocument* doc) {
    return doc == &g_gpu.welcome || doc == &g_gpu.output;
}

// The file activated last (not the welcome page), or null.
static GpuDocument* gpu_active_document(void) {
    u32 panel = g_gpu.dock.active_document;
    if (!dock_panel_used(&g_gpu.dock, panel) || g_gpu.dock.panel_kind[panel] != GPU_PANEL_DOCUMENT) return 0;
    return &g_gpu.documents[g_gpu.dock.panel_instance[panel]];
}

static u32 gpu_document_count(void) {
    u32 count = 0;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) count += g_gpu.documents[i].used ? 1u : 0u;
    return count;
}

// Moves the keyboard focus into a panel.
static void gpu_focus_panel(u32 panel) {
    Dock* d = &g_gpu.dock;
    if (!dock_panel_used(d, panel)) return;
    GpuDocument* doc = gpu_panel_document(panel);
    if (doc) ui_set_focus(&g_gpu.ui, gpu_document_id(doc));
    else if (d->panel_kind[panel] == GPU_PANEL_EXPLORER) ui_set_focus(&g_gpu.ui, gpu_explorer_id(d->panel_instance[panel]));
    else if (d->panel_kind[panel] == GPU_PANEL_TERMINAL) ui_set_focus(&g_gpu.ui, gpu_terminal_id());
}

static void gpu_activate_panel(u32 panel) {
    dock_activate(&g_gpu.dock, panel);
    GpuDocument* doc = gpu_panel_document(panel);
    if (doc) doc->last_used = ++g_gpu.document_clock;
    if (dock_panel_used(&g_gpu.dock, panel) && g_gpu.dock.panel_kind[panel] == GPU_PANEL_EXPLORER) {
        g_gpu.explorer_view = g_gpu.dock.panel_instance[panel];
    }
    gpu_dirty();
}

// A panel of a kind placed where documents go (made when missing).
static u32 gpu_show_document_panel(u32 kind) {
    Dock* d = &g_gpu.dock;
    u32 panel = dock_find(d, kind, 0);
    if (panel == INVALID_INDEX) {
        panel = dock_panel_add(d, kind, 0, DOCK_PANEL_DOCUMENT);
        if (panel == INVALID_INDEX) return INVALID_INDEX;
        if (!dock_place_document(d, panel)) {
            dock_panel_remove(d, panel);
            return INVALID_INDEX;
        }
    }
    gpu_activate_panel(panel);
    return panel;
}

static void gpu_remove_kind(u32 kind) {
    for (u32 panel = dock_find(&g_gpu.dock, kind, 0); panel != INVALID_INDEX; panel = dock_find(&g_gpu.dock, kind, 0)) {
        dock_panel_remove(&g_gpu.dock, panel);
    }
    gpu_dirty();
}

static void gpu_show_welcome(void) {
    g_gpu.welcome.panel = gpu_show_document_panel(GPU_PANEL_WELCOME);
}

static void gpu_close_document(GpuDocument* doc) {
    if (doc == &g_gpu.welcome) {
        gpu_remove_kind(GPU_PANEL_WELCOME);
        g_gpu.welcome.panel = INVALID_INDEX;
        return;
    }
    dock_panel_remove(&g_gpu.dock, doc->panel);
    doc->used = 0;
    doc->panel = INVALID_INDEX;
    if (g_gpu.find_document == doc) g_gpu.find_document = 0;
    gpu_dirty();
}

static void gpu_close_all_documents(void) {
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        if (g_gpu.documents[i].used) gpu_close_document(&g_gpu.documents[i]);
    }
    gpu_remove_kind(GPU_PANEL_DETAILS);
}

// A free document slot, closing the least recently used document without
// unsaved changes when all are taken. INVALID_INDEX when every one has changes.
static u32 gpu_free_slot(void) {
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        if (!g_gpu.documents[i].used) return i;
    }
    u32 oldest = INVALID_INDEX;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        GpuDocument* doc = &g_gpu.documents[i];
        if (editor_dirty(&doc->editor)) continue;
        if (oldest == INVALID_INDEX || doc->last_used < g_gpu.documents[oldest].last_used) oldest = i;
    }
    if (oldest == INVALID_INDEX) return INVALID_INDEX;
    gpu_close_document(&g_gpu.documents[oldest]);
    return oldest;
}

static b32 gpu_any_unsaved(void) {
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        if (g_gpu.documents[i].used && editor_dirty(&g_gpu.documents[i].editor)) return 1;
    }
    return 0;
}

static u32 gpu_file_icon(String path) {
    // The icon table belongs to the loader while it runs.
    if (g_gpu.workspace.thread_running) return g_gpu.icons.stock[WIN32_ICON_FILE];
    return win32_icons_file(&g_gpu.icons, path, 1);
}

// Opens `text` (copied) in a new tab named `path`.
static b32 gpu_open_text(String path, u32 node, String text, const char** error) {
    *error = 0;
    if (text.len > GPU_DOCUMENT_BYTES) {
        *error = "File is too large to open here.";
        return 0;
    }
    u32 slot = gpu_free_slot();
    if (slot == INVALID_INDEX) {
        *error = "Every tab has unsaved changes; save or close one first.";
        return 0;
    }
    GpuDocument* doc = &g_gpu.documents[slot];
    if (!editor_set_text(&doc->editor, text)) {
        *error = "File has too many lines to open here.";
        return 0;
    }
    Dock* d = &g_gpu.dock;
    u32 panel = dock_panel_add(d, GPU_PANEL_DOCUMENT, slot, DOCK_PANEL_DOCUMENT);
    if (panel != INVALID_INDEX && !dock_place_document(d, panel)) {
        dock_panel_remove(d, panel);
        panel = INVALID_INDEX;
    }
    if (panel == INVALID_INDEX) {
        *error = "There is no room for another tab.";
        return 0;
    }
    u32 path_len = MIN(path.len, (u32)GPU_DOCUMENT_PATH - 1);
    memcpy(doc->path, path.data, path_len);
    doc->path[path_len] = 0;
    doc->node = node;
    doc->language = (u32)syntax_language_from_path(path);
    ui_editor_view_init(&doc->view);
    doc->icon = gpu_file_icon(path);
    doc->used = 1;
    doc->panel = panel;
    gpu_activate_panel(panel);
    return 1;
}

// Opens a file in a tab (or activates the tab already showing it).
static b32 gpu_open_file(String path, u32 node, const char** error) {
    *error = 0;
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        GpuDocument* doc = &g_gpu.documents[i];
        if (doc->used && ((node != INVALID_INDEX && doc->node == node) || str_cstr(doc->path) == path)) {
            // A reload forgot the node: the path finds it again.
            if (node != INVALID_INDEX) doc->node = node;
            gpu_activate_panel(doc->panel);
            return 1;
        }
    }
    if (path.len >= GPU_DOCUMENT_PATH) {
        *error = "The path of this file is too long.";
        return 0;
    }
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String text;
    b32 ok = workspace_read_text(temp, &g_gpu.ui_memory.scratch, path, GPU_DOCUMENT_BYTES, &text, error) &&
             gpu_open_text(path, node, text, error);
    arena_restore(mark);
    return ok;
}

// Toggle Header/Source opens the header of the active C/C++ source file, or
// the source file of the active header: a solution file in the same folder
// at once, else (after the counterpart finder looked on disk) the file next
// to it on disk, else the solution's nearest one.
static void gpu_open_counterpart(String path, u32 node) {
    const char* error = 0;
    if (gpu_open_file(path, node, &error)) {
        gpu_focus_panel(g_gpu.dock.active_document);
    } else {
        char first[160];
        snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
        gpu_show_error(first, path);
    }
    gpu_dirty();
}

// The solution's file that pairs with `path`, or INVALID_INDEX.
static u32 gpu_solution_counterpart(String path) {
    if (!workspace_ready(&g_gpu.workspace) || !g_gpu.search_ready) return INVALID_INDEX;
    return search_find_counterpart(&g_gpu.search, path);
}

// Opens the solution's file that pairs with `path`; beeps when there is none.
static void gpu_open_solution_counterpart(String path) {
    u32 file = gpu_solution_counterpart(path);
    if (file == INVALID_INDEX) {
        MessageBeep(MB_OK);
        return;
    }
    gpu_open_counterpart(search_file_path(&g_gpu.search, file), g_gpu.search.file_node[file]);
}

static void gpu_toggle_header_source(void) {
    GpuDocument* doc = gpu_active_document();
    if (!doc) return;
    String path = str_cstr(doc->path);
    if (!tree_counterpart_kind(path)) {
        MessageBeep(MB_OK);
        return;
    }
    u32 file = gpu_solution_counterpart(path);
    String found = file != INVALID_INDEX ? search_file_path(&g_gpu.search, file) : str_make("", 0);
    if (file != INVALID_INDEX && path_eq(path_directory(found), path_directory(path))) {
        g_gpu.counterpart_request = 0;
        gpu_open_counterpart(found, g_gpu.search.file_node[file]);
        return;
    }
    u32 request = g_gpu.counterpart_ready ? counterpart_finder_post(&g_gpu.counterpart, path) : 0;
    if (request && path.len < sizeof(g_gpu.counterpart_file)) {
        g_gpu.counterpart_request = request;
        memcpy(g_gpu.counterpart_file, path.data, path.len);
        g_gpu.counterpart_file[path.len] = 0;
        return;
    }
    g_gpu.counterpart_request = 0;
    gpu_open_solution_counterpart(path);
}

// Runs on the revealer's thread when a folder could not be opened.
static void gpu_reveal_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_REVEAL, 0, 0);
}

static void gpu_reveal_poll(void) {
    u32 kind = 0;
    if (!revealer_take_failure(&g_gpu.revealer, &kind)) return;
    gpu_show_error(kind == REVEAL_TERMINAL ? "Unable to open a terminal in the folder." :
                                            "Unable to open the folder in File Explorer.", STR(""));
}

// Opens the folder that holds `path` (a file, project or solution) in File
// Explorer or a terminal, on the revealer's thread.
static void gpu_reveal(u32 kind, String path) {
    if (!path.len) return;
    if (!g_gpu.revealer_ready || !revealer_post(&g_gpu.revealer, kind, path)) {
        gpu_show_error("The folder cannot be opened: ", path);
    }
}

// Runs on the counterpart finder's thread when it has an answer.
static void gpu_counterpart_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_COUNTERPART, 0, 0);
}

// The answer to the waiting request, for the file it was asked for while it
// is still the active one.
static void gpu_counterpart_poll(void) {
    if (!g_gpu.counterpart_request) return;
    char found[GPU_DOCUMENT_PATH];
    u32 length = 0;
    if (!counterpart_finder_answer(&g_gpu.counterpart, g_gpu.counterpart_request, found, sizeof(found), &length)) {
        return;
    }
    g_gpu.counterpart_request = 0;
    GpuDocument* doc = gpu_active_document();
    if (!doc || strcmp(doc->path, g_gpu.counterpart_file) != 0) return;
    if (length) gpu_open_counterpart(str_make(found, length), INVALID_INDEX);
    else gpu_open_solution_counterpart(str_cstr(doc->path));
}

// Opens a file chosen outside the solution (dialog, drop, command line).
static void gpu_open_file_path(String path) {
    const char* error = 0;
    if (gpu_open_file(path, INVALID_INDEX, &error)) return;
    char first[160];
    snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
    gpu_show_error(first, path);
}

// Writes a document to its file: to a temporary file next to it first, which
// then replaces the original, so a failed save never leaves half a file.
static b32 gpu_save_document(GpuDocument* doc) {
    String text = editor_text(&doc->editor);
    Arena* temp = &g_gpu.ui_memory.temp;
    Arena* scratch = &g_gpu.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String path = str_cstr(doc->path);
    String saving = str_concat(temp, path, STR(".jooballin-save"));
    PlatformFile file;
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = saving.len && platform_file_create(scratch, saving, &file);
    if (ok) {
        ok = platform_file_write(&file, text.data, text.len);
        platform_file_close(&file);
        ok = ok && platform_replace_file(scratch, saving, path);
        if (!ok) platform_delete_file(scratch, saving);
    }
    arena_restore(scratch_mark);
    arena_restore(mark);
    if (!ok) {
        gpu_show_error("Unable to save\n", path);
        return 0;
    }
    editor_mark_saved(&doc->editor);
    gpu_dirty();
    return 1;
}

static b32 gpu_save_all(void) {
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) {
        GpuDocument* doc = &g_gpu.documents[i];
        if (doc->used && editor_dirty(&doc->editor) && !gpu_save_document(doc)) return 0;
    }
    return 1;
}

// Asks before closing document `slot` (command 0), or before `command`
// closes every document, throws away unsaved changes. Returns 1 when it may
// go ahead now; otherwise the question is shown and the answer continues it.
static b32 gpu_check_unsaved(u32 command, s32 slot) {
    if (g_gpu.unsaved_answered) return 1;
    b32 dirty = slot >= 0 ? editor_dirty(&g_gpu.documents[slot].editor) : gpu_any_unsaved();
    if (!dirty) return 1;
    g_gpu.prompt_open = 1;
    g_gpu.prompt_document = slot;
    g_gpu.prompt_command = command;
    if (slot >= 0) {
        String name = path_file_name(str_cstr(g_gpu.documents[slot].path));
        snprintf(g_gpu.prompt_text, sizeof(g_gpu.prompt_text), "Save changes to %.*s before closing it?",
                 (int)MIN(name.len, 400u), name.data);
    } else {
        snprintf(g_gpu.prompt_text, sizeof(g_gpu.prompt_text), "Save changes to open files before continuing?");
    }
    gpu_dirty();
    return 0;
}

// Closes a panel's tab: documents ask about unsaved changes first.
static void gpu_request_close_panel(u32 panel) {
    Dock* d = &g_gpu.dock;
    if (!dock_panel_used(d, panel)) return;
    u32 kind = d->panel_kind[panel];
    if (kind == GPU_PANEL_DOCUMENT) {
        s32 slot = (s32)d->panel_instance[panel];
        if (gpu_check_unsaved(0, slot)) gpu_close_document(&g_gpu.documents[slot]);
    } else if (kind == GPU_PANEL_WELCOME) {
        gpu_close_document(&g_gpu.welcome);
    } else {
        if (kind == GPU_PANEL_EXPLORER && g_gpu.explorer_view == d->panel_instance[panel]) g_gpu.explorer_view = 0;
        dock_panel_remove(d, panel);
        gpu_dirty();
    }
}

static void gpu_post_command(u32 command);
static void gpu_intellisense(u32 command);

// The answer to the unsaved changes question: 1 Save, 2 Don't Save, 3 Cancel.
static void gpu_answer_unsaved(u32 answer) {
    g_gpu.prompt_open = 0;
    if (answer == 3 || answer == 0) return;
    s32 slot = g_gpu.prompt_document;
    if (slot >= 0 && slot < GPU_DOCUMENT_SLOTS && g_gpu.documents[slot].used) {
        if (answer == 1 && !gpu_save_document(&g_gpu.documents[slot])) return;
        gpu_close_document(&g_gpu.documents[slot]);
        return;
    }
    if (answer == 1 && !gpu_save_all()) return;
    // The command runs from the message loop (it may show dialogs).
    g_gpu.unsaved_answered = 1;
    if (g_gpu.prompt_command == GPU_CMD_EXIT || g_gpu.prompt_command == GPU_CMD_CLOSE) g_gpu.exit_confirmed = 1;
    gpu_post_command(g_gpu.prompt_command);
}

