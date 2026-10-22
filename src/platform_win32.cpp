// platform_win32.cpp - Windows implementation of the platform layer.
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "platform.h"

void* platform_alloc_block(u64 size) {
    return VirtualAlloc(0, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void platform_free_block(void* block, u64 size) {
    (void)size;
    if (block) VirtualFree(block, 0, MEM_RELEASE);
}

// Converts a UTF-8 path to a null terminated wide path in `scratch`. Long
// absolute paths get the "\\?\" prefix so MAX_PATH is not a limit.
static WCHAR* win32_wide_path(Arena* scratch, String path) {
    if (path.len == 0 || path.len > 32000) return 0;
    int needed = MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, 0, 0);
    if (needed <= 0) return 0;
    b32 drive_absolute = path.len >= 3 && path.data[1] == ':' && char_is_sep(path.data[2]);
    b32 unc = path.len >= 2 && char_is_sep(path.data[0]) && char_is_sep(path.data[1]) &&
              !(path.len >= 3 && (path.data[2] == '?' || path.data[2] == '.'));
    b32 add_prefix = needed >= MAX_PATH - 12 && (drive_absolute || unc);
    u32 prefix_len = add_prefix ? (unc ? 8 : 4) : 0; // "\\?\" or "\\?\UNC\"
    WCHAR* out = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, (u64)needed + prefix_len + 1);
    if (!out) return 0;
    if (add_prefix) {
        const WCHAR* prefix = unc ? L"\\\\?\\UNC\\" : L"\\\\?\\";
        memcpy(out, prefix, prefix_len * sizeof(WCHAR));
    }
    String source = unc && add_prefix ? str_skip(path, 2) : path;
    int written = MultiByteToWideChar(CP_UTF8, 0, source.data, (int)source.len, out + prefix_len, needed);
    if (written <= 0) return 0;
    u32 total = prefix_len + (u32)written;
    out[total] = 0;
    if (add_prefix) {
        for (u32 i = prefix_len; i < total; ++i) if (out[i] == L'/') out[i] = L'\\';
    }
    return out;
}

b32 platform_read_file(Arena* dest, Arena* scratch, String path, String* out_contents) {
    out_contents->data = "";
    out_contents->len = 0;
    ArenaMark mark = arena_mark(scratch);
    WCHAR* wpath = win32_wide_path(scratch, path);
    if (!wpath) { arena_restore(mark); return 0; }
    HANDLE file = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, 0);
    arena_restore(mark);
    if (file == INVALID_HANDLE_VALUE) return 0;

    b32 ok = 0;
    LARGE_INTEGER size;
    if (GetFileSizeEx(file, &size) && size.QuadPart >= 0 && size.QuadPart < 0x7FFFFFFF) {
        u32 len = (u32)size.QuadPart;
        char* buffer = (char*)arena_push(dest, (u64)len + 1, 16);
        if (buffer) {
            u32 total = 0;
            while (total < len) {
                DWORD got = 0;
                if (!ReadFile(file, buffer + total, len - total, &got, 0) || got == 0) break;
                total += got;
            }
            buffer[total] = 0;
            if (total == len) {
                out_contents->data = buffer;
                out_contents->len = total;
                ok = 1;
            }
        }
    }
    CloseHandle(file);
    return ok;
}

b32 platform_file_exists(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    WCHAR* wpath = win32_wide_path(scratch, path);
    DWORD attributes = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
    arena_restore(mark);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user) {
    ArenaMark mark = arena_mark(scratch);
    String pattern = str_concat(scratch, dir, STR("\\*"));
    WCHAR* wpattern = win32_wide_path(scratch, pattern);
    if (!wpattern) { arena_restore(mark); return 0; }
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileExW(wpattern, FindExInfoBasic, &data, FindExSearchNameMatch, 0, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) { arena_restore(mark); return 0; }
    char name[MAX_PATH * 4];
    do {
        const WCHAR* n = data.cFileName;
        if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
        int len = WideCharToMultiByte(CP_UTF8, 0, n, -1, name, (int)sizeof(name), 0, 0);
        if (len <= 1) continue;
        b32 is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        // Do not follow junctions / symlinked directories to avoid cycles.
        if (is_dir && (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        visit(user, str_make(name, (u32)(len - 1)), is_dir);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    arena_restore(mark);
    return 1;
}

String platform_absolute_path(Arena* arena, Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    String result = str_copy(arena, path);
    WCHAR* wpath = win32_wide_path(scratch, path);
    if (wpath) {
        DWORD needed = GetFullPathNameW(wpath, 0, 0, 0);
        WCHAR* full = needed ? ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, needed + 1) : 0;
        if (full) {
            DWORD got = GetFullPathNameW(wpath, needed + 1, full, 0);
            if (got && got <= needed) {
                const WCHAR* w = full;
                if (got >= 4 && w[0] == L'\\' && w[1] == L'\\' && w[2] == L'?' && w[3] == L'\\') w += 4;
                int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
                char* utf8 = len > 0 ? (char*)arena_push(arena, (u64)len, 1) : 0;
                if (utf8 && WideCharToMultiByte(CP_UTF8, 0, w, -1, utf8, len, 0, 0) == len) {
                    result = str_make(utf8, (u32)(len - 1));
                }
            }
        }
    }
    arena_restore(mark);
    return result;
}

u64 platform_ticks(void) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (u64)counter.QuadPart;
}

f64 platform_ticks_to_ms(u64 ticks) {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return (f64)ticks * 1000.0 / (f64)frequency.QuadPart;
}

#endif // _WIN32
