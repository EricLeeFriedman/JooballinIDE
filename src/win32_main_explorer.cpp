// win32_main_explorer.cpp - The Solution Explorer views, and loading, reloading and watching the solution.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Solution Explorer.

// The Explorer of a view, or null while it has none.
static Explorer* gpu_view_explorer(u32 view) {
    Workspace* ws = &g_gpu.workspace;
    if (!workspace_ready(ws) || view >= GPU_EXPLORER_VIEWS) return 0;
    if (view == 0) return &ws->explorer;
    return g_gpu.explorers[view].ready ? &g_gpu.explorers[view].explorer : 0;
}

// Forgets every view's rows (a solution is about to load or close).
static void gpu_reset_views(void) {
    for (u32 v = 0; v < GPU_EXPLORER_VIEWS; ++v) {
        GpuExplorerView* view = &g_gpu.explorers[v];
        view->ready = 0;
        memset(&view->explorer, 0, sizeof(view->explorer));
        ui_tree_view_init(&view->tree);
        view->selected_node = INVALID_INDEX;
    }
    g_gpu.selected_node = INVALID_INDEX;
}

static void gpu_set_details(u32 node, const char* error) {
    g_gpu.details_node = node;
    g_gpu.details_error = error;
    g_gpu.details_scroll = 0.0f;
    ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
    String text = workspace_details(&g_gpu.workspace, &g_gpu.ui_memory.temp, node);
    g_gpu.details_length = MIN(text.len, (u32)GPU_DETAILS_BYTES);
    memcpy(g_gpu.details, text.data, g_gpu.details_length);
    arena_restore(mark);
    gpu_dirty();
}

// Shows a node: text files and project files open in a tab, anything else
// shows its details.
static void gpu_select_node(u32 node) {
    Workspace* ws = &g_gpu.workspace;
    g_gpu.selected_node = node;
    if (!workspace_ready(ws) || node >= ws->tree.count) return;
    TreeNode* n = &ws->tree.nodes[node];
    const char* error = 0;
    if (n->kind == NODE_FILE || n->kind == NODE_SOLUTION_FILE) {
        String path = tree_node_path(&ws->tree, &ws->sol, node);
        if (workspace_is_text_file(path) && gpu_open_file(path, node, &error)) return;
    } else if (n->kind == NODE_PROJECT || n->kind == NODE_PROJECT_UNAVAILABLE) {
        // Project files are MSBuild XML, whatever their extension.
        String path = tree_node_path(&ws->tree, &ws->sol, node);
        if (path.len && gpu_open_file(path, node, &error)) return;
    }
    gpu_set_details(node, error);
    gpu_show_document_panel(GPU_PANEL_DETAILS);
}

// Keeps a view's selected row on its selected node after rows changed.
static void gpu_sync_tree_selection(u32 view) {
    Explorer* e = gpu_view_explorer(view);
    GpuExplorerView* v = &g_gpu.explorers[view];
    v->tree.selected = e ? explorer_row(e, v->selected_node) : INVALID_INDEX;
    gpu_dirty();
}

static u32 gpu_node_icon(u32 node, b32 expanded) {
    Workspace* ws = &g_gpu.workspace;
    const TreeNode* n = &ws->tree.nodes[node];
    const u32* stock = g_gpu.icons.stock;
    switch (n->kind) {
    case NODE_SOLUTION: return stock[WIN32_ICON_SOLUTION];
    case NODE_SOLUTION_FOLDER:
    case NODE_FOLDER:
    case NODE_GROUP: return stock[expanded ? WIN32_ICON_FOLDER_OPEN : WIN32_ICON_FOLDER];
    case NODE_PROJECT: return stock[WIN32_ICON_PROJECT];
    case NODE_PROJECT_UNAVAILABLE:
    case NODE_DIAGNOSTIC: return stock[WIN32_ICON_WARNING];
    case NODE_REFERENCE: return stock[WIN32_ICON_REFERENCE];
    case NODE_SOLUTION_FILE:
    case NODE_FILE: return win32_icons_file(&g_gpu.icons, n->label, 0);
    default: return stock[WIN32_ICON_INFO];
    }
}

static void gpu_tree_row(void* user, u32 row, UiTreeRow* out) {
    const Explorer* e = (const Explorer*)user;
    u32 node = e->rows[row];
    const TreeNode* n = &g_gpu.workspace.tree.nodes[node];
    b32 expanded = e->expanded[node] != 0;
    out->label = n->label;
    out->depth = e->depths[row];
    out->flags = 0;
    if (n->child_count) out->flags |= UI_TREE_HAS_CHILDREN;
    if (expanded) out->flags |= UI_TREE_EXPANDED;
    if (n->kind == NODE_PROJECT_UNAVAILABLE) out->flags |= UI_TREE_DIM;
    out->icon = win32_icons_image(&g_gpu.icons, gpu_node_icon(node, expanded), &g_gpu.atlas,
                                  (u32)g_gpu.ui.m.icon_size);
}

static void gpu_build_targets_reset(void);
static b32 gpu_debugger_find(void);
static void gpu_terminal_follow_solution(void);

static void gpu_refs_post(void);

static void gpu_reveal_created(u32 node);

// Hands C# completion what the loaded solution's C# projects compile
// against: it reads their namespaces on its own thread.
static void gpu_post_references(void) {
    Workspace* ws = &g_gpu.workspace;
    if (!g_gpu.completion.worker) return;
    String spec = workspace_ready(ws) ? str_make(ws->dotnet_spec, ws->dotnet_spec_len) : str_make("", 0);
    completion_worker_references(g_gpu.completion.worker, spec, workspace_ready(ws) && ws->dotnet_spec_truncated);
}

// The first line of the message that says creating `kind` failed.
static const char* gpu_create_failure(u32 kind) {
    switch (kind) {
    case SCAFFOLD_SOLUTION: return "Unable to create the solution:\n";
    case SCAFFOLD_ITEM: return "Unable to add the file:\n";
    case SCAFFOLD_PACKAGE_REFERENCE:
    case SCAFFOLD_ASSEMBLY_REFERENCE: return "Unable to add the reference:\n";
    case SCAFFOLD_REMOVE_REFERENCE: return "Unable to remove the reference:\n";
    default: return "Unable to create the project:\n";
    }
}

static void gpu_workspace_loaded(void) {
    Workspace* ws = &g_gpu.workspace;
    u32 created = SCAFFOLD_NONE;
    const char* create_error = 0;
    u32 created_node = INVALID_INDEX;
    b32 creation = workspace_take_creation(ws, &created, &create_error, &created_node);
    u32 kept_node = INVALID_INDEX;
    b32 kept = workspace_take_kept(ws, &kept_node);
    gpu_build_targets_reset();
    gpu_post_references();
    // The loader watches the files of a solution it loaded (a load thrown
    // away may have too).
    if (ws->state != WORKSPACE_READY && g_gpu.watch_ready) watch_clear(&g_gpu.watch);
    if (ws->state == WORKSPACE_READY) {
        // Find Results finds its identifier in the solution loaded now.
        if (g_gpu.search_ready && g_gpu.refs_field.length) gpu_refs_post();
        recent_add(&g_gpu.recent, str_cstr(ws->path));
        gpu_recent_save();
        ++g_gpu.symbols_epoch;
        // A reload with documents open stays on the one being edited: its
        // node is selected (and shown) in the Solution Explorer and the
        // keyboard stays where it was. Otherwise the solution is selected
        // and its details show.
        GpuDocument* active = gpu_active_document();
        b32 stay = kept && active != 0;
        u32 node = stay && kept_node != INVALID_INDEX ? kept_node : 0;
        if (stay) active->node = kept_node;
        for (u32 v = 0; v < GPU_EXPLORER_VIEWS; ++v) {
            GpuExplorerView* view = &g_gpu.explorers[v];
            ui_tree_view_init(&view->tree);
            Explorer* e = gpu_view_explorer(v);
            u32 row = e && node ? explorer_reveal(e, node) : INVALID_INDEX;
            view->tree.selected = row != INVALID_INDEX ? row : 0;
            view->tree.reveal = row;
            view->selected_node = row != INVALID_INDEX ? node : 0;
        }
        g_gpu.selected_node = node;
        if (!stay) {
            gpu_set_details(0, 0);
            gpu_show_document_panel(GPU_PANEL_DETAILS);
            u32 explorer = dock_find(&g_gpu.dock, GPU_PANEL_EXPLORER, g_gpu.explorer_view);
            if (explorer == INVALID_INDEX) explorer = dock_find(&g_gpu.dock, GPU_PANEL_EXPLORER, 0);
            if (explorer != INVALID_INDEX) gpu_activate_panel(explorer);
            ui_set_focus(&g_gpu.ui, gpu_explorer_id(g_gpu.explorer_view));
        } else if (dock_find(&g_gpu.dock, GPU_PANEL_DETAILS, 0) != INVALID_INDEX) {
            gpu_set_details(node, 0);
        }
        if (g_gpu.window.hwnd && !g_gpu.index_timer) {
            g_gpu.index_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_INDEX, GPU_INDEX_TIMER_MS, 0) != 0;
        }
        if (creation && created_node != INVALID_INDEX) gpu_reveal_created(created_node);
        gpu_terminal_follow_solution();
    } else if (ws->state == WORKSPACE_FAILED && !(creation && create_error)) {
        gpu_show_error("Unable to open solution:\n", str_cstr(ws->path));
    } else if (ws->state == WORKSPACE_EMPTY && creation) {
        gpu_show_welcome();
    }
    if (creation && create_error) gpu_show_error(gpu_create_failure(created), str_cstr(create_error));
    gpu_dirty();
}

static void gpu_close_finder(void);

// Before a load of the solution that is open (Reload, Rebuild Index, a
// change on disk, adding or removing something): the documents stay open
// and the load keeps the user's place. What refers to the old tree goes;
// documents find their nodes again by path.
static void gpu_prepare_reload(void) {
    GpuDocument* active = gpu_active_document();
    workspace_keep(&g_gpu.workspace, active ? str_cstr(active->path) : str_make("", 0));
    gpu_close_finder();
    finder_reset(&g_gpu.finder);
    for (u32 i = 0; i < GPU_DOCUMENT_SLOTS; ++i) g_gpu.documents[i].node = INVALID_INDEX;
    gpu_reset_views();
    g_gpu.details_node = INVALID_INDEX;
    // The load's own writes are not news; the files are watched again once
    // it is done.
    if (g_gpu.watch_ready) watch_clear(&g_gpu.watch);
    g_gpu.watch_pending = 0;
}

// Reloads the solution when the watcher said its files changed, once no
// load, dialog or question is in the way.
static void gpu_reload_changed(void) {
    Workspace* ws = &g_gpu.workspace;
    if (!g_gpu.watch_pending || !workspace_ready(ws) || ws->thread_running) return;
    if (g_gpu.create.open || g_gpu.prompt_open || g_gpu.error_open) return;
    gpu_prepare_reload();
    workspace_reload(ws, 0);
    gpu_dirty();
}

// Runs on the watcher's thread.
static void gpu_watch_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_WATCH, 0, 0);
}

static void gpu_watch_poll(void) {
    if (!g_gpu.watch_ready || !watch_take_change(&g_gpu.watch)) return;
    // News from a load's own list while it runs (or from one thrown away)
    // is not about the solution shown.
    Workspace* ws = &g_gpu.workspace;
    if (!workspace_ready(ws) || ws->thread_running) return;
    g_gpu.watch_pending = 1;
    gpu_reload_changed();
}

static void gpu_poll_workspace(void) {
    if (workspace_poll(&g_gpu.workspace) && g_gpu.workspace.state != WORKSPACE_LOADING) gpu_workspace_loaded();
}

static void gpu_close_finder(void);

static void gpu_open_solution(String path) {
    if (g_gpu.watch_ready) watch_clear(&g_gpu.watch);
    g_gpu.watch_pending = 0;
    gpu_close_finder();
    finder_reset(&g_gpu.finder);
    gpu_close_all_documents();
    gpu_close_document(&g_gpu.welcome);
    gpu_reset_views();
    g_gpu.details_node = INVALID_INDEX;
    if (!workspace_open(&g_gpu.workspace, path)) gpu_show_error("Unable to open solution:\n", path);
    gpu_dirty();
}

static b32 gpu_is_solution_path(String path) {
    String ext = path_extension(path);
    return str_eq_nocase(ext, STR(".sln")) || str_eq_nocase(ext, STR(".slnx"));
}

// Opens a path given by the user: solutions load, other files open in tabs.
static void gpu_open_path(const wchar_t* path) {
    ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
    String utf8 = gpu_to_utf8(&g_gpu.ui_memory.temp, path);
    String absolute = utf8.len ? platform_absolute_path(&g_gpu.ui_memory.temp, &g_gpu.ui_memory.scratch, utf8) : utf8;
    if (absolute.len) {
        if (!gpu_is_solution_path(absolute)) {
            gpu_open_file_path(absolute);
        } else if (gpu_check_unsaved(GPU_CMD_OPEN_PENDING, -1)) {
            gpu_open_solution(absolute);
        } else if (path != g_gpu.pending_path) {
            // Kept for when the question is answered.
            u32 n = 0;
            while (path[n] && n + 1 < WORKSPACE_PATH_CAPACITY) {
                g_gpu.pending_path[n] = path[n];
                ++n;
            }
            g_gpu.pending_path[n] = 0;
        }
    }
    arena_restore(mark);
}

// Runs on the loader thread once the tree is built.
static void gpu_workspace_worker(Workspace* ws, void* user) {
    (void)user;
    win32_icons_add_solution(&g_gpu.icons, &ws->sol);
    // Another program changing the solution's files reloads it; the files
    // as they are now are what this load read.
    if (g_gpu.watch_ready) watch_solution(&g_gpu.watch, &ws->sol);
    // The other Solution Explorer views get their own expanded nodes.
    for (u32 v = 1; v < GPU_EXPLORER_VIEWS; ++v) {
        GpuExplorerView* view = &g_gpu.explorers[v];
        view->ready = explorer_init(&view->explorer, &ws->memory->scratch, &ws->tree);
    }
}

static void gpu_workspace_notify(Workspace* ws, void* user) {
    (void)ws;
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_WORKSPACE, 0, 0);
}

