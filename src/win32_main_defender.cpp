// win32_main_defender.cpp - The offer to exclude the solution's folders from Microsoft Defender.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// Antivirus exclusion. Microsoft Defender scans every file the indexer opens;
// on a large solution that can cost more CPU than indexing itself. When a
// finished index run shows that (exclusion_worth_offering), the IDE offers
// once per solution to exclude the solution's source folders; File >
// Exclude Solution Folders from Defender offers it on demand. PowerShell's
// Add-MpPreference adds the exclusion, run elevated, so Windows asks for
// administrator approval. Declined offers are remembered next to the recent
// solutions.

// INI keys cannot hold arbitrary paths; a hash of the folded path can.
static void gpu_defender_key(wchar_t* key, u32 capacity) {
    u64 hash = 1469598103934665603ull;
    for (const char* c = g_gpu.workspace.path; *c; ++c) {
        char folded = *c >= 'A' && *c <= 'Z' ? (char)(*c + ('a' - 'A')) : *c == '/' ? '\\' : *c;
        hash = (hash ^ (u8)folded) * 1099511628211ull;
    }
    swprintf(key, capacity, L"%016llx", (unsigned long long)hash);
}

static b32 gpu_defender_declined(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return 0;
    wchar_t key[32], value[16];
    gpu_defender_key(key, ARRAY_COUNT(key));
    return GetPrivateProfileStringW(GPU_DEFENDER_SECTION, key, L"", value, ARRAY_COUNT(value), g_gpu.recent_file) != 0;
}

static void gpu_defender_decline(void) {
    if (!g_gpu.recent_file || !g_gpu.recent_file[0]) return;
    wchar_t key[32];
    gpu_defender_key(key, ARRAY_COUNT(key));
    WritePrivateProfileStringW(GPU_DEFENDER_SECTION, key, L"declined", g_gpu.recent_file);
}

// Folders that must never be excluded, nor any folder containing them.
static u32 gpu_defender_protected(Arena* arena, String* out, u32 capacity) {
    static const wchar_t* const variables[] = {
        L"USERPROFILE", L"SystemRoot", L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432",
        L"ProgramData", L"PUBLIC", L"TEMP", L"OneDrive",
    };
    static const wchar_t* const profile_folders[] = { L"Desktop", L"Documents", L"Downloads", L"OneDrive" };
    wchar_t path[1024];
    u32 count = 0;
    for (u32 i = 0; i < ARRAY_COUNT(variables) && count < capacity; ++i) {
        DWORD len = GetEnvironmentVariableW(variables[i], path, ARRAY_COUNT(path));
        if (len == 0 || len >= ARRAY_COUNT(path)) continue;
        String dir = gpu_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", path, ARRAY_COUNT(path));
    if (len == 0 || len + 16 >= ARRAY_COUNT(path)) return count;
    for (u32 i = 0; i < ARRAY_COUNT(profile_folders) && count < capacity; ++i) {
        swprintf(path + len, ARRAY_COUNT(path) - len, L"\\%ls", profile_folders[i]);
        String dir = gpu_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    return count;
}

// The folders holding the solution's source files (exclusions.h). The roots
// point into the index, the solution path and `arena`.
static void gpu_defender_roots(Arena* arena, ExclusionRoots* roots) {
    String* protected_dirs = ARENA_PUSH_ARRAY_NOZERO(arena, String, 16);
    u32 protected_count = protected_dirs ? gpu_defender_protected(arena, protected_dirs, 16) : 0;
    exclusion_roots_begin(roots, path_directory(str_cstr(g_gpu.workspace.path)), protected_dirs, protected_count);
    SearchIndex* x = &g_gpu.search;
    for (u32 f = 0; f < x->file_count; ++f) {
        if (x->file_lang[f] != SOURCE_NONE) exclusion_roots_add_file(roots, search_file_path(x, f));
    }
    exclusion_roots_finish(roots);
}

static void gpu_defender_append(u32* length, const char* text) {
    int n = snprintf(g_gpu.defender_text + *length, GPU_DEFENDER_BYTES - *length, "%s", text);
    if (n > 0) *length = MIN(*length + (u32)n, (u32)GPU_DEFENDER_BYTES - 1);
}

// Offers the exclusion: unprompted with the evidence of the index run that
// warranted it, or on request (evidence = 0).
static void gpu_defender_offer(const ExclusionEvidence* evidence) {
    if (!workspace_ready(&g_gpu.workspace) || !g_gpu.search_ready) return;
    if (g_gpu.defender_process) {
        gpu_show_error("Microsoft Defender exclusions are already being added.", STR(""));
        return;
    }
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    gpu_defender_roots(temp, &roots);
    if (!roots.count) {
        if (!evidence) {
            gpu_show_error("The solution's files are only in folders that should not be excluded (such as your user "
                           "profile, Downloads or Program Files), so no folders can be suggested.",
                           STR(""));
        }
        arena_restore(mark);
        return;
    }
    u32 length = 0;
    g_gpu.defender_text[0] = 0;
    if (evidence) {
        char line[512];
        snprintf(line, sizeof(line),
                 "Microsoft Defender used %.1f s of CPU time scanning files while Jooballin IDE indexed %u source "
                 "files (the IDE itself used %.1f s).\n\n",
                 (f64)evidence->antimalware_ms / 1000.0, evidence->files_parsed, (f64)evidence->process_ms / 1000.0);
        gpu_defender_append(&length, line);
    }
    gpu_defender_append(&length, "Excluding these folders from real-time scanning usually makes indexing (and "
                                 "building) much faster:\n\n");
    for (u32 i = 0; i < roots.count; ++i) {
        char line[1100];
        snprintf(line, sizeof(line), "    %.*s\n", (int)MIN(roots.roots[i].len, 1000u), roots.roots[i].data);
        gpu_defender_append(&length, line);
    }
    gpu_defender_append(&length, "\nFiles in excluded folders are no longer scanned for malware, so only exclude "
                                 "folders whose contents you trust. Windows will ask for administrator permission."
                                 "\n\nExclude these folders now?");
    if (evidence) {
        gpu_defender_append(&length, "\n\n(No stops asking for this solution. File > Exclude Solution Folders from "
                                     "Defender offers this again at any time.)");
    }
    arena_restore(mark);
    g_gpu.defender_open = 1;
    g_gpu.defender_unprompted = evidence != 0;
    gpu_dirty();
}

// Appends a UTF-8 path as a PowerShell single-quoted string. Doubling is the
// only escape such a string has; it applies to the typographic single quotes
// PowerShell also accepts as delimiters.
static b32 gpu_defender_quoted(wchar_t* out, u32 capacity, u32* len, String path) {
    wchar_t wide[1024];
    int n = path.len ? MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, wide, (int)ARRAY_COUNT(wide)) : 0;
    if (n <= 0) return 0;
    if (*len + 2 * (u32)n + 3 >= capacity) return 0;
    out[(*len)++] = L'\'';
    for (int i = 0; i < n; ++i) {
        wchar_t c = wide[i];
        if (c == L'\'' || c == 0x2018 || c == 0x2019 || c == 0x201A || c == 0x201B) out[(*len)++] = c;
        out[(*len)++] = c;
    }
    out[(*len)++] = L'\'';
    out[*len] = 0;
    return 1;
}

static b32 gpu_defender_wide(wchar_t* out, u32 capacity, u32* len, const wchar_t* text) {
    u32 n = (u32)wcslen(text);
    if (*len + n >= capacity) return 0;
    memcpy(out + *len, text, (n + 1) * sizeof(wchar_t));
    *len += n;
    return 1;
}

static void gpu_defender_exclude(void) {
    Arena* temp = &g_gpu.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    gpu_defender_roots(temp, &roots);
    const u32 capacity = GPU_DEFENDER_BYTES;
    wchar_t* params = ARENA_PUSH_ARRAY_NOZERO(temp, wchar_t, capacity);
    u32 len = 0;
    b32 ok = params != 0 && roots.count != 0 &&
             gpu_defender_wide(params, capacity, &len,
                               L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command \"try { "
                               L"Add-MpPreference -ExclusionPath ");
    for (u32 i = 0; ok && i < roots.count; ++i) {
        ok = (i == 0 || gpu_defender_wide(params, capacity, &len, L",")) &&
             gpu_defender_quoted(params, capacity, &len, roots.roots[i]);
    }
    ok = ok && gpu_defender_wide(params, capacity, &len, L" -ErrorAction Stop; exit 0 } catch { exit 1 }\"");
    if (!ok) {
        arena_restore(mark);
        gpu_show_error("The folder paths are too long to pass to Microsoft Defender.", STR(""));
        return;
    }
    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = g_gpu.window.hwnd;
    info.lpVerb = L"runas";
    info.lpFile = L"powershell.exe";
    info.lpParameters = params;
    info.nShow = SW_HIDE;
    b32 started = ShellExecuteExW(&info) && info.hProcess;
    DWORD error = started ? 0 : GetLastError();
    arena_restore(mark);
    if (started) {
        g_gpu.defender_process = info.hProcess;
        if (g_gpu.window.hwnd && !g_gpu.index_timer) {
            g_gpu.index_timer = SetTimer(g_gpu.window.hwnd, GPU_TIMER_INDEX, GPU_INDEX_TIMER_MS, 0) != 0;
        }
    } else if (error != ERROR_CANCELLED) {   // declining the elevation prompt is an answer, not an error
        gpu_show_error("Unable to start PowerShell to add the Microsoft Defender exclusions.", STR(""));
    }
}

// Reports the outcome of the elevated PowerShell once it exits.
static void gpu_defender_poll(void) {
    if (!g_gpu.defender_process || WaitForSingleObject(g_gpu.defender_process, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    if (!GetExitCodeProcess(g_gpu.defender_process, &code)) code = 1;
    CloseHandle(g_gpu.defender_process);
    g_gpu.defender_process = 0;
    if (code == 0) {
        gpu_show_error("The folders were excluded from Microsoft Defender real-time scanning.\n\nUse File > Rebuild "
                       "Symbol Index to index the solution again without scanning.",
                       STR(""));
    } else {
        gpu_show_error("Microsoft Defender did not accept the exclusions. Defender settings may be managed by your "
                       "organization; ask your administrator to exclude the solution folders.",
                       STR(""));
    }
}

// Judges a finished index run once and offers the exclusion when the
// antivirus scanner cost a lot.
static void gpu_defender_check_index(void) {
    ExclusionEvidence evidence;
    if (!workspace_take_index_evidence(&g_gpu.workspace, &g_gpu.ui_memory.temp, &evidence)) return;
    if (exclusion_worth_offering(&evidence) && !gpu_defender_declined()) gpu_defender_offer(&evidence);
}

