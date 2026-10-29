// win32_main_execute.cpp - gpu_execute: what every GpuCommand does.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

static void gpu_execute(u32 command) {
    g_gpu.last_command = command;
    HWND hwnd = g_gpu.window.hwnd;
    Workspace* ws = &g_gpu.workspace;
    if (command > GPU_CMD_CLOSE_WINDOW_BASE && command < GPU_CMD_CLOSE_WINDOW_BASE + DOCK_MAX_WINDOWS) {
        gpu_close_window(command - GPU_CMD_CLOSE_WINDOW_BASE);
        return;
    }
    if (command >= GPU_CMD_RECENT_BASE && command < GPU_CMD_RECENT_BASE + WORKSPACE_RECENT_CAPACITY) {
        u32 index = command - GPU_CMD_RECENT_BASE;
        if (index < g_gpu.recent.count && gpu_check_unsaved(command, -1)) {
            // The list changes when the solution loads; open a copy.
            ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
            String path = recent_get(&g_gpu.recent, index);
            char* copy = (char*)arena_push(&g_gpu.ui_memory.temp, (u64)path.len + 1, 1);
            if (copy) {
                memcpy(copy, path.data, path.len);
                copy[path.len] = 0;
                gpu_open_solution(str_make(copy, path.len));
            }
            arena_restore(mark);
        }
        g_gpu.unsaved_answered = 0;
        gpu_dirty();
        return;
    }
    switch (command) {
    case GPU_CMD_OPEN_SOLUTION:
        if (!gpu_check_unsaved(command, -1)) break;
        if (gpu_file_dialog(L"Open Solution", L"Solution Files (*.sln;*.slnx)\0*.sln;*.slnx\0All Files (*.*)\0*.*\0",
                            g_gpu.wide)) {
            gpu_open_path(g_gpu.wide);
        }
        break;
    case GPU_CMD_NEW_SOLUTION: gpu_show_create(SCAFFOLD_SOLUTION); break;
    case GPU_CMD_ADD_PROJECT: gpu_show_create(SCAFFOLD_CPP_PROJECT); break;
    case GPU_CMD_ADD_ITEM: gpu_show_add_item(); break;
    case GPU_CMD_ADD_REFERENCE: gpu_show_add_reference(); break;
    case GPU_CMD_CREATE_RUN:
        // Only a new solution closes the documents.
        if (g_gpu.create_request == SCAFFOLD_SOLUTION && !gpu_check_unsaved(command, -1)) break;
        if (g_gpu.create_request != SCAFFOLD_NONE) gpu_create_run();
        break;
    case GPU_CMD_REMOVE_REFERENCE: gpu_remove_reference(); break;
    case GPU_CMD_RELOAD_CHANGED: gpu_reload_changed(); break;
    case GPU_CMD_OPEN_FILE:
        if (gpu_file_dialog(L"Open File", L"All Files (*.*)\0*.*\0", g_gpu.wide)) gpu_open_path(g_gpu.wide);
        break;
    case GPU_CMD_RELOAD:
    case GPU_CMD_REBUILD_INDEX:
        // The documents stay open, unsaved changes and all.
        if (ws->path[0]) {
            gpu_prepare_reload();
            workspace_reload(ws, command == GPU_CMD_REBUILD_INDEX);
        }
        break;
    case GPU_CMD_CLOSE_SOLUTION:
        if (!gpu_check_unsaved(command, -1)) break;
        if (g_gpu.watch_ready) watch_clear(&g_gpu.watch);
        g_gpu.watch_pending = 0;
        gpu_close_finder();
        finder_reset(&g_gpu.finder);
        gpu_close_all_documents();
        workspace_close(ws);
        gpu_reset_views();
        g_gpu.details_node = INVALID_INDEX;
        gpu_show_welcome();
        break;
    case GPU_CMD_CLOSE_TAB:
        gpu_request_close_panel(g_gpu.dock.active_document);
        break;
    case GPU_CMD_SAVE:
        if (gpu_active_document()) gpu_save_document(gpu_active_document());
        break;
    case GPU_CMD_SAVE_ALL: gpu_save_all(); break;
    case GPU_CMD_UNDO:
    case GPU_CMD_REDO:
    case GPU_CMD_CUT:
    case GPU_CMD_COPY:
    case GPU_CMD_PASTE:
    case GPU_CMD_DELETE:
    case GPU_CMD_SELECT_ALL: gpu_edit(command); break;
    case GPU_CMD_FIND: gpu_open_find(); break;
    case GPU_CMD_LIST_MEMBERS:
    case GPU_CMD_PARAMETER_INFO:
    case GPU_CMD_COMPLETE_WORD: gpu_intellisense(command); break;
    case GPU_CMD_FIND_NEXT: gpu_find_step(1); break;
    case GPU_CMD_FIND_PREVIOUS: gpu_find_step(0); break;
    case GPU_CMD_OPEN_PENDING:
        if (g_gpu.pending_path[0]) gpu_open_path(g_gpu.pending_path);
        g_gpu.pending_path[0] = 0;
        break;
    case GPU_CMD_EXPAND_ALL:
    case GPU_CMD_COLLAPSE_ALL: {
        u32 view = g_gpu.explorer_view;
        Explorer* e = gpu_view_explorer(view);
        if (!e) break;
        GpuExplorerView* v = &g_gpu.explorers[view];
        if (command == GPU_CMD_EXPAND_ALL) {
            explorer_expand_all(e);
        } else {
            explorer_collapse_all(e);
            if (explorer_row(e, v->selected_node) == INVALID_INDEX) v->selected_node = 0;
        }
        gpu_sync_tree_selection(view);
        v->tree.reveal = v->tree.selected;
        break;
    }
    case GPU_CMD_OPEN_SELECTED: {
        u32 node = g_gpu.explorers[g_gpu.explorer_view].selected_node;
        if (workspace_ready(ws) && node != INVALID_INDEX) gpu_select_node(node);
        break;
    }
    case GPU_CMD_RESET_LAYOUT:
        gpu_reset_layout();
        gpu_post_sync();
        break;
    case GPU_CMD_SHOW_EXPLORER:
    case GPU_CMD_NEW_EXPLORER: gpu_show_explorer(command == GPU_CMD_NEW_EXPLORER); break;
    case GPU_CMD_PANEL_CLOSE: gpu_request_close_panel(g_gpu.context_panel); break;
    case GPU_CMD_PANEL_AUTO_HIDE:
        if (dock_panel_used(&g_gpu.dock, g_gpu.context_panel)) dock_auto_hide(&g_gpu.dock, g_gpu.dock.panel_node[g_gpu.context_panel]);
        break;
    case GPU_CMD_PANEL_DOCK: dock_restore(&g_gpu.dock, g_gpu.context_panel); break;
    case GPU_CMD_PANEL_REVEAL_EXPLORER:
    case GPU_CMD_PANEL_REVEAL_TERMINAL: {
        GpuDocument* doc = gpu_file_panel_document(g_gpu.context_panel);
        if (doc) {
            gpu_reveal(command == GPU_CMD_PANEL_REVEAL_EXPLORER ? REVEAL_EXPLORER : REVEAL_TERMINAL,
                       str_cstr(doc->path));
        }
        break;
    }
    case GPU_CMD_REVEAL_EXPLORER:
    case GPU_CMD_REVEAL_TERMINAL: {
        u32 node = g_gpu.explorers[g_gpu.explorer_view].selected_node;
        if (workspace_ready(ws) && node < ws->tree.count) {
            gpu_reveal(command == GPU_CMD_REVEAL_EXPLORER ? REVEAL_EXPLORER : REVEAL_TERMINAL,
                       tree_node_path(&ws->tree, &ws->sol, node));
        }
        break;
    }
    case GPU_CMD_PANEL_GROUP_RIGHT:
    case GPU_CMD_PANEL_GROUP_BELOW: {
        u32 panel = g_gpu.context_panel;
        if (dock_panel_used(&g_gpu.dock, panel) && g_gpu.dock.panel_node[panel] != INVALID_INDEX) {
            dock_place(&g_gpu.dock, panel, g_gpu.dock.panel_node[panel],
                       command == GPU_CMD_PANEL_GROUP_RIGHT ? DOCK_RIGHT : DOCK_BOTTOM, 0, 0.5f);
            gpu_focus_panel(panel);
        }
        break;
    }
    case GPU_CMD_EXIT:
    case GPU_CMD_CLOSE:
        if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        break;
    case GPU_CMD_ZOOM_IN: gpu_zoom(g_gpu.code_points + 1.0f); break;
    case GPU_CMD_ZOOM_OUT: gpu_zoom(g_gpu.code_points - 1.0f); break;
    case GPU_CMD_ZOOM_RESET: gpu_zoom(10.0f); break;
    case GPU_CMD_DARK_MODE: ui_set_theme(&g_gpu.ui, !g_gpu.ui.light); break;
    case GPU_CMD_STATISTICS: gpu_toggle_statistics(); break;
    case GPU_CMD_ABOUT: g_gpu.about_open = 1; break;
    case GPU_CMD_OPEN_ANY_FILE: gpu_show_finder(SEARCH_FILES, 0); break;
    case GPU_CMD_GOTO_SYMBOL: gpu_show_finder(SEARCH_SYMBOLS, 0); break;
    case GPU_CMD_FIND_IN_FILES: gpu_show_finder(SEARCH_FIND_ALL, 0); break;
    case GPU_CMD_FIND_REFERENCES:
    case GPU_CMD_SHOW_FIND_RESULTS: gpu_show_references(0); break;
    case GPU_CMD_FIND_REFERENCES_AT: {
        char word[SEARCH_MAX_QUERY + 1];
        gpu_close_finder();
        gpu_show_references(gpu_caret_word(word, sizeof(word)) ? word : 0);
        break;
    }
    case GPU_CMD_TOGGLE_HEADER_SOURCE: gpu_toggle_header_source(); break;
    case GPU_CMD_BUILD_START: gpu_build_run(BUILD_ACTION_RUN); break;
    case GPU_CMD_BUILD_DEBUG: gpu_build_run(BUILD_ACTION_DEBUG); break;
    case GPU_CMD_TOGGLE_BREAKPOINT: gpu_toggle_breakpoint(); break;
    case GPU_CMD_BUILD: gpu_build_run(BUILD_ACTION_BUILD); break;
    case GPU_CMD_BUILD_REBUILD: gpu_build_run(BUILD_ACTION_REBUILD); break;
    case GPU_CMD_BUILD_CLEAN: gpu_build_run(BUILD_ACTION_CLEAN); break;
    case GPU_CMD_BUILD_STOP: gpu_build_stop(); break;
    case GPU_CMD_SHOW_OUTPUT: gpu_show_output(1); break;
    case GPU_CMD_SHOW_TERMINAL: gpu_show_terminal(1); break;
    case GPU_CMD_DEFENDER_EXCLUDE: gpu_defender_offer(0); break;
    case GPU_CMD_DEFENDER_RUN:
        if (workspace_ready(ws)) gpu_defender_exclude();
        break;
    case GPU_CMD_MINIMIZE: ShowWindow(hwnd, SW_MINIMIZE); break;
    case GPU_CMD_MAXIMIZE: ShowWindow(hwnd, SW_MAXIMIZE); break;
    case GPU_CMD_RESTORE: ShowWindow(hwnd, SW_RESTORE); break;
    default: break;
    }
    g_gpu.unsaved_answered = 0;
    gpu_dirty();
}

// Commands chosen while building a frame run after it, from the message loop,
// so they can show native dialogs or resize the window.
static void gpu_post_command(u32 command) {
    if (command && g_gpu.window.hwnd) PostMessageW(g_gpu.window.hwnd, GPU_WM_COMMAND, command, 0);
}

