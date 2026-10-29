// win32_main_layout.cpp - Strings and fonts, the recent solutions list and the saved docking layout.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Strings and fonts.

static u32 gpu_to_wide(String text, wchar_t* out, u32 capacity) {
    if (capacity == 0) return 0;
    int written = text.len ? MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, out, (int)capacity - 1) : 0;
    if (written < 0) written = 0;
    out[written] = 0;
    return (u32)written;
}

static String gpu_to_utf8(Arena* arena, const wchar_t* text) {
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, 0, 0, 0, 0);
    if (bytes <= 1) return str_make("", 0);
    char* out = (char*)arena_push(arena, (u64)bytes, 1);
    if (!out || !WideCharToMultiByte(CP_UTF8, 0, text, -1, out, bytes, 0, 0)) return str_make("", 0);
    return str_make(out, (u32)bytes - 1);
}

// Loads the first of `files` found in the Windows font directory.
static b32 gpu_load_font(u32 id, const char* const* files, u32 count) {
    wchar_t windows[MAX_PATH];
    UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return 0;
    char directory[MAX_PATH * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, windows, -1, directory, (int)sizeof(directory), 0, 0)) return 0;
    for (u32 i = 0; i < count; ++i) {
        char path[MAX_PATH * 3 + 64];
        snprintf(path, sizeof(path), "%s\\Fonts\\%s", directory, files[i]);
        ArenaMark mark = arena_mark(&g_gpu.ui_memory.fonts);
        String contents;
        if (platform_read_file(&g_gpu.ui_memory.fonts, &g_gpu.ui_memory.scratch, str_cstr(path), &contents) &&
            font_init(&g_gpu.fonts[id], contents.data, contents.len, 0)) {
            snprintf(g_gpu.font_files[id], sizeof(g_gpu.font_files[id]), "%s", files[i]);
            g_gpu.font_loaded[id] = 1;
            return 1;
        }
        arena_restore(mark);
    }
    return 0;
}

static Win32Window* gpu_window(u32 index) {
    return index == 0 ? &g_gpu.window : &g_gpu.floats[index];
}

// Everything shown may have changed: every window draws again.
static void gpu_dirty(void) {
    g_gpu.window.dirty = 1;
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        if (g_gpu.floats[i].hwnd) g_gpu.floats[i].dirty = 1;
    }
}

static void gpu_post_sync(void);
static void gpu_close_window(u32 index);
static u32 gpu_dock_area(Ui* ui, UiRect r, u32 window);
static u32 gpu_shortcuts(Ui* ui);

static void gpu_show_error(const char* first, String detail) {
    snprintf(g_gpu.error_text, sizeof(g_gpu.error_text), "%s%.*s", first, (int)MIN(detail.len, 900u), detail.data);
    g_gpu.error_open = 1;
    gpu_dirty();
}

// ---------------------------------------------------------------------------
// Recent solutions, kept in the user's local application data.

static void gpu_recent_save(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return;
    for (u32 i = 0; i < WORKSPACE_RECENT_CAPACITY; ++i) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + i);
        const wchar_t* value = 0;
        if (i < g_gpu.recent.count) {
            gpu_to_wide(recent_get(&g_gpu.recent, i), g_gpu.wide, WORKSPACE_PATH_CAPACITY);
            value = g_gpu.wide;
        }
        if (!WritePrivateProfileStringW(L"Recent", key, value, g_gpu.recent_file)) {
            g_gpu.recent_error = 1;
            return;
        }
    }
    // Flushing the profile cache returns zero even on success.
    WritePrivateProfileStringW(0, 0, 0, g_gpu.recent_file);
}

static void gpu_recent_load(void) {
    g_gpu.recent_file = ARENA_PUSH_ARRAY(&g_gpu.memory.permanent, wchar_t, MAX_PATH + 64);
    if (!g_gpu.recent_file) return;
    g_gpu.recent_file[0] = 0;
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(0, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, 0, SHGFP_TYPE_CURRENT, base))) {
        g_gpu.recent_error = 1;
        return;
    }
    swprintf(g_gpu.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE", base);
    if (!CreateDirectoryW(g_gpu.recent_file, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        g_gpu.recent_file[0] = 0;
        g_gpu.recent_error = 1;
        return;
    }
    swprintf(g_gpu.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\recent.ini", base);
    g_gpu.layout_file = ARENA_PUSH_ARRAY(&g_gpu.memory.permanent, wchar_t, MAX_PATH + 64);
    if (g_gpu.layout_file) swprintf(g_gpu.layout_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\layout.txt", base);
    g_gpu.toolchain_file = ARENA_PUSH_ARRAY(&g_gpu.memory.permanent, wchar_t, MAX_PATH + 64);
    if (g_gpu.toolchain_file) {
        swprintf(g_gpu.toolchain_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\toolchain.ini", base);
    }
    // Oldest first, so the newest ends up in front.
    for (u32 n = WORKSPACE_RECENT_CAPACITY; n > 0; --n) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + n - 1);
        DWORD length = GetPrivateProfileStringW(L"Recent", key, L"", g_gpu.wide, WORKSPACE_PATH_CAPACITY,
                                                g_gpu.recent_file);
        if (length == 0 || length >= WORKSPACE_PATH_CAPACITY - 1) continue;
        ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
        recent_add(&g_gpu.recent, gpu_to_utf8(&g_gpu.ui_memory.temp, g_gpu.wide));
        arena_restore(mark);
    }
}

// ---------------------------------------------------------------------------
// The docking layout, saved next to the recent list.

static void gpu_place_document_panels(void);

// The tab group the panel of `kind` is docked in, or INVALID_INDEX (none,
// or auto-hidden).
static u32 gpu_docked_group(u32 kind) {
    Dock* d = &g_gpu.dock;
    u32 panel = dock_find(d, kind, 0);
    return panel != INVALID_INDEX && dock_is_group(d, d->panel_node[panel]) ? d->panel_node[panel] : INVALID_INDEX;
}

// A new Terminal panel under the documents (where the Output panel goes
// too). Returns 0 (adding nothing) when the layout is full.
static b32 gpu_add_terminal_panel(void) {
    Dock* d = &g_gpu.dock;
    u32 documents = dock_document_group(d);
    u32 terminal = dock_panel_add(d, GPU_PANEL_TERMINAL, 0, 0);
    if (terminal == INVALID_INDEX) return 0;
    if (!dock_is_group(d, documents) || !dock_place(d, terminal, documents, DOCK_BOTTOM, 0, 0.3f)) {
        dock_panel_remove(d, terminal);
        return 0;
    }
    return 1;
}

// Explorer view 0 on the left, documents on the right with the terminal
// under them.
static void gpu_default_layout(void) {
    Dock* d = &g_gpu.dock;
    dock_init(d);
    u32 explorer = dock_panel_add(d, GPU_PANEL_EXPLORER, 0, 0);
    dock_place_edge(d, explorer, 0, DOCK_LEFT, 0.22f);
    gpu_add_terminal_panel();
}

// A layout saved before the IDE had a terminal gets one, once (closing it
// later is kept with the layout). Remembered next to the recent solutions.
static void gpu_layout_add_terminal_once(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return;
    if (GetPrivateProfileIntW(L"Layout", L"Terminal", 0, g_gpu.recent_file)) return;
    Dock* d = &g_gpu.dock;
    if (dock_find(d, GPU_PANEL_TERMINAL, 0) == INVALID_INDEX) {
        // With the Output or Find Results panel when one is docked.
        u32 group = gpu_docked_group(GPU_PANEL_OUTPUT);
        if (group == INVALID_INDEX) group = gpu_docked_group(GPU_PANEL_FIND_RESULTS);
        u32 terminal = group != INVALID_INDEX ? dock_panel_add(d, GPU_PANEL_TERMINAL, 0, 0) : INVALID_INDEX;
        if (terminal != INVALID_INDEX && !dock_place(d, terminal, group, DOCK_CENTER, INVALID_INDEX, 0.0f)) {
            dock_panel_remove(d, terminal);
            terminal = INVALID_INDEX;
        }
        if (terminal == INVALID_INDEX) gpu_add_terminal_panel();
    }
    WritePrivateProfileStringW(L"Layout", L"Terminal", L"1", g_gpu.recent_file);
    WritePrivateProfileStringW(0, 0, 0, g_gpu.recent_file);
}

// Saved layouts only hold tool panels; any this version cannot show go.
static void gpu_check_layout(void) {
    Dock* d = &g_gpu.dock;
    for (u32 p = 0; p < d->panel_count; ++p) {
        if (!dock_panel_used(d, p)) continue;
        u32 kind = d->panel_kind[p];
        b32 ok = (kind == GPU_PANEL_EXPLORER && d->panel_instance[p] < GPU_EXPLORER_VIEWS) ||
                 ((kind == GPU_PANEL_STATISTICS || kind == GPU_PANEL_OUTPUT || kind == GPU_PANEL_FIND_RESULTS ||
                   kind == GPU_PANEL_TERMINAL) &&
                  d->panel_instance[p] == 0);
        if (!ok) dock_panel_remove(d, p);
    }
}

static void gpu_layout_load(void) {
    gpu_default_layout();
    if (!g_gpu.layout_file || !g_gpu.layout_file[0] || !g_gpu.layout_text) return;
    HANDLE file = CreateFileW(g_gpu.layout_file, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD read = 0;
    BOOL ok = ReadFile(file, g_gpu.layout_text, GPU_LAYOUT_BYTES, &read, 0);
    CloseHandle(file);
    if (!ok || read == 0 || read >= GPU_LAYOUT_BYTES) return;
    if (dock_load(&g_gpu.dock, str_make(g_gpu.layout_text, read), g_panel_names, GPU_PANEL_KINDS)) {
        gpu_check_layout();
        dock_document_group(&g_gpu.dock);
        gpu_layout_add_terminal_once();
    } else {
        gpu_default_layout();
    }
}

static b32 gpu_layout_save(void) {
    if (!g_gpu.layout_file || !g_gpu.layout_file[0] || !g_gpu.layout_text) return 0;
    u32 length = dock_save(&g_gpu.dock, g_panel_names, GPU_PANEL_KINDS, g_gpu.layout_text, GPU_LAYOUT_BYTES);
    if (length >= GPU_LAYOUT_BYTES) return 0;
    HANDLE file = CreateFileW(g_gpu.layout_file, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    BOOL ok = WriteFile(file, g_gpu.layout_text, length, &written, 0);
    CloseHandle(file);
    return ok && written == length;
}

// View > Reset Layout: the default layout with the open documents in it.
static void gpu_reset_layout(void) {
    g_gpu.ui_dock.drag_panel = INVALID_INDEX;
    gpu_default_layout();
    gpu_place_document_panels();
    gpu_dirty();
}

