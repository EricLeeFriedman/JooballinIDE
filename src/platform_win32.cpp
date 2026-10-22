// platform_win32.cpp - Windows implementation of the platform layer.
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <psapi.h>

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
static WCHAR* win32_wide_path(Arena* scratch, String path, b32 allow_prefix) {
    if (path.len == 0 || path.len > 32000) return 0;
    int needed = MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, 0, 0);
    if (needed <= 0) return 0;
    b32 drive_absolute = path.len >= 3 && path.data[1] == ':' && char_is_sep(path.data[2]);
    b32 unc = path.len >= 2 && char_is_sep(path.data[0]) && char_is_sep(path.data[1]) &&
              !(path.len >= 3 && (path.data[2] == '?' || path.data[2] == '.'));
    b32 add_prefix = allow_prefix && needed >= MAX_PATH - 12 && (drive_absolute || unc);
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

// Loading opens files and directories through ntdll directly: kernel32's
// DOS-to-NT path conversion allocates from the process heap, which would make
// every load grow the process outside our single memory block.
typedef LONG(NTAPI* Win32NtOpenFileFn)(HANDLE*, ACCESS_MASK, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, ULONG, ULONG);
typedef LONG(NTAPI* Win32NtQueryDirectoryFileFn)(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG, int,
                                                 BOOLEAN, UNICODE_STRING*, BOOLEAN);
struct Win32Nt {
    Win32NtOpenFileFn open_file;
    Win32NtQueryDirectoryFileFn query_directory;
};
static Win32Nt win32_nt;

#define WIN32_FILE_ID_BOTH_DIRECTORY_INFORMATION 37
#define WIN32_FILE_DIRECTORY_FILE 0x00000001
#define WIN32_FILE_SEQUENTIAL_ONLY 0x00000004
#define WIN32_FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define WIN32_FILE_NON_DIRECTORY_FILE 0x00000040
#define WIN32_FILE_OPEN_FOR_BACKUP_INTENT 0x00004000

static b32 win32_nt_resolve(void) {
    // Racing threads store identical values, so no synchronisation is needed.
    if (!win32_nt.query_directory) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return 0;
        win32_nt.open_file = (Win32NtOpenFileFn)(void*)GetProcAddress(ntdll, "NtOpenFile");
        win32_nt.query_directory = (Win32NtQueryDirectoryFileFn)(void*)GetProcAddress(ntdll, "NtQueryDirectoryFile");
    }
    return win32_nt.open_file && win32_nt.query_directory;
}

// Opens `path` for reading (or listing when `directory`) and returns 0 on
// failure. The path is made absolute and normalised by GetFullPathNameW, which
// works in caller buffers, then given the "\??\" NT prefix.
static HANDLE win32_nt_open(Arena* scratch, String path, b32 directory) {
    if (!win32_nt_resolve()) return 0;
    WCHAR* wpath = win32_wide_path(scratch, path, 0);
    if (!wpath) return 0;
    const u32 full_cap = 32768;
    WCHAR* full = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, full_cap + 8);
    if (!full) return 0;
    WCHAR* body = full + 8;
    DWORD got = GetFullPathNameW(wpath, full_cap, body, 0);
    if (got == 0 || got >= full_cap) return 0;
    WCHAR* start;
    if (body[0] == L'\\' && body[1] == L'\\' && (body[2] == L'?' || body[2] == L'.') && body[3] == L'\\') {
        body[1] = L'?';
        body[2] = L'?';
        start = body;
    } else if (body[0] == L'\\' && body[1] == L'\\') {
        start = body - 6;
        memcpy(start, L"\\??\\UNC", 7 * sizeof(WCHAR));
    } else {
        start = body - 4;
        memcpy(start, L"\\??\\", 4 * sizeof(WCHAR));
    }
    u32 len = (u32)(body + got - start);
    if (len * sizeof(WCHAR) > 0xFFFF) return 0;
    UNICODE_STRING name;
    name.Buffer = start;
    name.Length = (USHORT)(len * sizeof(WCHAR));
    name.MaximumLength = name.Length;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, 0, 0);
    IO_STATUS_BLOCK io;
    HANDLE handle = 0;
    ACCESS_MASK access = (directory ? FILE_LIST_DIRECTORY : FILE_READ_DATA) | SYNCHRONIZE;
    ULONG options = WIN32_FILE_SYNCHRONOUS_IO_NONALERT |
                    (directory ? WIN32_FILE_DIRECTORY_FILE | WIN32_FILE_OPEN_FOR_BACKUP_INTENT
                               : WIN32_FILE_NON_DIRECTORY_FILE | WIN32_FILE_SEQUENTIAL_ONLY);
    LONG status = win32_nt.open_file(&handle, access, &attributes, &io,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, options);
    return status < 0 ? 0 : handle;
}

b32 platform_read_file(Arena* dest, Arena* scratch, String path, String* out_contents) {
    out_contents->data = "";
    out_contents->len = 0;
    ArenaMark mark = arena_mark(scratch);
    HANDLE file = win32_nt_open(scratch, path, 0);
    arena_restore(mark);
    if (!file) return 0;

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
    WCHAR* wpath = win32_wide_path(scratch, path, 1);
    DWORD attributes = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
    arena_restore(mark);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user) {
    // NtQueryDirectoryFile fills a caller supplied buffer, unlike
    // FindFirstFileEx which allocates its buffer on the process heap.
    ArenaMark mark = arena_mark(scratch);
    const u32 buffer_size = KB(64);
    u8* buffer = (u8*)arena_push(scratch, buffer_size, 8);
    HANDLE handle = buffer ? win32_nt_open(scratch, dir, 1) : 0;
    if (!handle) { arena_restore(mark); return 0; }
    char name[MAX_PATH * 4];
    BOOLEAN restart = TRUE;
    for (;;) {
        IO_STATUS_BLOCK io;
        LONG status = win32_nt.query_directory(handle, 0, 0, 0, &io, buffer, buffer_size,
                                               WIN32_FILE_ID_BOTH_DIRECTORY_INFORMATION, FALSE, 0, restart);
        restart = FALSE;
        if (status < 0) break;
        u8* at = buffer;
        for (;;) {
            FILE_ID_BOTH_DIR_INFO* info = (FILE_ID_BOTH_DIR_INFO*)at;
            const WCHAR* n = info->FileName;
            int wlen = (int)(info->FileNameLength / sizeof(WCHAR));
            b32 dots = (wlen == 1 && n[0] == L'.') || (wlen == 2 && n[0] == L'.' && n[1] == L'.');
            b32 is_dir = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            // Do not follow junctions / symlinked directories to avoid cycles.
            b32 skip = dots || (is_dir && (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT));
            if (!skip && wlen > 0) {
                int len = WideCharToMultiByte(CP_UTF8, 0, n, wlen, name, (int)sizeof(name) - 1, 0, 0);
                if (len > 0) {
                    name[len] = 0;
                    visit(user, str_make(name, (u32)len), is_dir);
                }
            }
            if (!info->NextEntryOffset) break;
            at += info->NextEntryOffset;
        }
    }
    CloseHandle(handle);
    arena_restore(mark);
    return 1;
}

String platform_absolute_path(Arena* arena, Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    String result = str_copy(arena, path);
    WCHAR* wpath = win32_wide_path(scratch, path, 1);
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

u32 platform_logical_processor_count(void) {
    DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count ? (u32)count : 1;
}

static DWORD WINAPI win32_thread_main(void* data) {
    PlatformThread* thread = (PlatformThread*)data;
    thread->fn(thread->data);
    return 0;
}

b32 platform_thread_start(PlatformThread* thread, PlatformThreadFn fn, void* data) {
    thread->fn = fn;
    thread->data = data;
    // Commit the whole stack when the pool starts so a load never makes the
    // OS commit stack pages on its behalf. Workers never recurse deeply.
    HANDLE handle = CreateThread(0, KB(128), win32_thread_main, thread, 0, 0);
    thread->handle = (u64)(uintptr_t)handle;
    return handle != 0;
}

void platform_thread_join(PlatformThread* thread) {
    HANDLE handle = (HANDLE)(uintptr_t)thread->handle;
    if (!handle) return;
    WaitForSingleObject(handle, INFINITE);
    CloseHandle(handle);
    thread->handle = 0;
}

b32 platform_semaphore_init(PlatformSemaphore* semaphore) {
    HANDLE handle = CreateSemaphoreW(0, 0, 0x7FFFFFFF, 0);
    semaphore->handle = (u64)(uintptr_t)handle;
    return handle != 0;
}

void platform_semaphore_signal(PlatformSemaphore* semaphore, u32 count) {
    if (count) ReleaseSemaphore((HANDLE)(uintptr_t)semaphore->handle, (LONG)count, 0);
}

void platform_semaphore_wait(PlatformSemaphore* semaphore) {
    WaitForSingleObject((HANDLE)(uintptr_t)semaphore->handle, INFINITE);
}

void platform_semaphore_destroy(PlatformSemaphore* semaphore) {
    if (semaphore->handle) CloseHandle((HANDLE)(uintptr_t)semaphore->handle);
    semaphore->handle = 0;
}

void platform_yield(void) {
    SwitchToThread();
}

void platform_memory_counters(PlatformMemoryCounters* out) {
    memset(out, 0, sizeof(*out));
    PROCESS_MEMORY_COUNTERS_EX counters;
    memset(&counters, 0, sizeof(counters));
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&counters, sizeof(counters))) {
        out->private_bytes = counters.PrivateUsage;
    }
    HANDLE heap = GetProcessHeap();
    if (HeapLock(heap)) {
        PROCESS_HEAP_ENTRY entry;
        memset(&entry, 0, sizeof(entry));
        while (HeapWalk(heap, &entry)) {
            if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) out->heap_bytes += entry.cbData;
        }
        HeapUnlock(heap);
    }
}

#endif // _WIN32
