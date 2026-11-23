// platform_win32.cpp - Windows implementation of the platform layer.
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winsock2.h>
#ifndef TCP_NODELAY
#define TCP_NODELAY 0x0001
#endif
#ifndef INADDR_LOOPBACK
#define INADDR_LOOPBACK 0x7f000001
#endif
#include <winternl.h>
#include <psapi.h>

#include "base/platform.h"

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
typedef LONG(NTAPI* Win32NtCreateFileFn)(HANDLE*, ACCESS_MASK, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, LARGE_INTEGER*,
                                         ULONG, ULONG, ULONG, ULONG, void*, ULONG);
typedef LONG(NTAPI* Win32NtQueryDirectoryFileFn)(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG, int,
                                                 BOOLEAN, UNICODE_STRING*, BOOLEAN);
typedef LONG(NTAPI* Win32NtQueryFullAttributesFileFn)(OBJECT_ATTRIBUTES*, void*);
typedef LONG(NTAPI* Win32NtSetInformationFileFn)(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, int);
struct Win32Nt {
    Win32NtOpenFileFn open_file;
    Win32NtCreateFileFn create_file;
    Win32NtQueryDirectoryFileFn query_directory;
    Win32NtQueryFullAttributesFileFn query_attributes;
    Win32NtSetInformationFileFn set_information;
};
static Win32Nt win32_nt;

#define WIN32_FILE_ID_BOTH_DIRECTORY_INFORMATION 37
#define WIN32_FILE_RENAME_INFORMATION 10
#define WIN32_FILE_DIRECTORY_FILE 0x00000001
#define WIN32_FILE_SEQUENTIAL_ONLY 0x00000004
#define WIN32_FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define WIN32_FILE_NON_DIRECTORY_FILE 0x00000040
#define WIN32_FILE_DELETE_ON_CLOSE 0x00001000
#define WIN32_FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#define WIN32_FILE_OPEN_IF 3
#define WIN32_FILE_OVERWRITE_IF 5

struct Win32NetworkOpenInformation {
    LARGE_INTEGER creation_time;
    LARGE_INTEGER last_access_time;
    LARGE_INTEGER last_write_time;
    LARGE_INTEGER change_time;
    LARGE_INTEGER allocation_size;
    LARGE_INTEGER end_of_file;
    ULONG         attributes;
};

struct Win32RenameInformation {
    BOOLEAN replace_if_exists;
    HANDLE  root_directory;
    ULONG   name_length;
    WCHAR   name[1];
};

static b32 win32_nt_resolve(void) {
    // Racing threads store identical values, so no synchronisation is needed.
    if (!win32_nt.set_information) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return 0;
        win32_nt.open_file = (Win32NtOpenFileFn)(void*)GetProcAddress(ntdll, "NtOpenFile");
        win32_nt.create_file = (Win32NtCreateFileFn)(void*)GetProcAddress(ntdll, "NtCreateFile");
        win32_nt.query_directory = (Win32NtQueryDirectoryFileFn)(void*)GetProcAddress(ntdll, "NtQueryDirectoryFile");
        win32_nt.query_attributes =
            (Win32NtQueryFullAttributesFileFn)(void*)GetProcAddress(ntdll, "NtQueryFullAttributesFile");
        win32_nt.set_information = (Win32NtSetInformationFileFn)(void*)GetProcAddress(ntdll, "NtSetInformationFile");
    }
    return win32_nt.open_file && win32_nt.create_file && win32_nt.query_directory && win32_nt.query_attributes &&
           win32_nt.set_information;
}

// Builds the NT name ("\??\C:\...") of `path` in `scratch`. The path is made
// absolute and normalised by GetFullPathNameW, which works in caller buffers.
static b32 win32_nt_name(Arena* scratch, String path, UNICODE_STRING* name) {
    if (!win32_nt_resolve()) return 0;
    WCHAR* wpath = win32_wide_path(scratch, path, 0);
    if (!wpath) return 0;
    // Room for the absolute path, sized by the path (callers' scratch arenas
    // can be small): an absolute path only shrinks, a relative one grows by
    // the current directory. A drive-relative one ("C:a") can grow by any
    // drive's current directory.
    u32 length = (u32)wcslen(wpath);
    b32 absolute = (length >= 3 && wpath[1] == L':' && (wpath[2] == L'\\' || wpath[2] == L'/')) ||
                   (length >= 2 && (wpath[0] == L'\\' || wpath[0] == L'/') && (wpath[1] == L'\\' || wpath[1] == L'/'));
    b32 drive_relative = !absolute && length >= 2 && wpath[1] == L':';
    u32 full_cap = absolute         ? length + 1
                   : drive_relative ? 32768u
                                    : length + 2 + (u32)GetCurrentDirectoryW(0, 0);
    full_cap = MIN(full_cap, 32768u);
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
    name->Buffer = start;
    name->Length = (USHORT)(len * sizeof(WCHAR));
    name->MaximumLength = name->Length;
    return 1;
}

static HANDLE win32_nt_open_access(Arena* scratch, String path, ACCESS_MASK access, ULONG options) {
    UNICODE_STRING name;
    if (!win32_nt_name(scratch, path, &name)) return 0;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, 0, 0);
    IO_STATUS_BLOCK io;
    HANDLE handle = 0;
    LONG status = win32_nt.open_file(&handle, access | SYNCHRONIZE, &attributes, &io,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     options | WIN32_FILE_SYNCHRONOUS_IO_NONALERT);
    return status < 0 ? 0 : handle;
}

// Opens `path` for reading (or listing when `directory`) and returns 0 on
// failure.
static HANDLE win32_nt_open(Arena* scratch, String path, b32 directory) {
    return directory ? win32_nt_open_access(scratch, path, FILE_LIST_DIRECTORY,
                                            WIN32_FILE_DIRECTORY_FILE | WIN32_FILE_OPEN_FOR_BACKUP_INTENT)
                     : win32_nt_open_access(scratch, path, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                                            WIN32_FILE_NON_DIRECTORY_FILE | WIN32_FILE_SEQUENTIAL_ONLY);
}

static HANDLE win32_nt_create(Arena* scratch, String path, b32 directory, b32 hidden) {
    UNICODE_STRING name;
    if (!win32_nt_name(scratch, path, &name)) return 0;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, 0, 0);
    IO_STATUS_BLOCK io;
    HANDLE handle = 0;
    ACCESS_MASK access = (directory ? FILE_LIST_DIRECTORY : FILE_GENERIC_WRITE) | SYNCHRONIZE;
    ULONG options = WIN32_FILE_SYNCHRONOUS_IO_NONALERT |
                    (directory ? WIN32_FILE_DIRECTORY_FILE : WIN32_FILE_NON_DIRECTORY_FILE | WIN32_FILE_SEQUENTIAL_ONLY);
    LONG status = win32_nt.create_file(&handle, access, &attributes, &io, 0,
                                       hidden ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL,
                                       FILE_SHARE_READ | (directory ? FILE_SHARE_WRITE | FILE_SHARE_DELETE : 0),
                                       directory ? WIN32_FILE_OPEN_IF : WIN32_FILE_OVERWRITE_IF, options, 0, 0);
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

b32 platform_directory_exists(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    WCHAR* wpath = win32_wide_path(scratch, path, 1);
    DWORD attributes = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
    arena_restore(mark);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

b32 platform_file_info(Arena* scratch, String path, PlatformFileInfo* out) {
    memset(out, 0, sizeof(*out));
    ArenaMark mark = arena_mark(scratch);
    UNICODE_STRING name;
    b32 ok = 0;
    if (win32_nt_name(scratch, path, &name)) {
        OBJECT_ATTRIBUTES attributes;
        InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, 0, 0);
        Win32NetworkOpenInformation info;
        if (win32_nt.query_attributes(&attributes, &info) >= 0 && !(info.attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            out->size = (u64)info.end_of_file.QuadPart;
            out->modified = (u64)info.last_write_time.QuadPart;
            ok = 1;
        }
    }
    arena_restore(mark);
    return ok;
}

b32 platform_file_open_read(Arena* scratch, String path, PlatformFile* out, PlatformFileInfo* info) {
    out->handle = 0;
    ArenaMark mark = arena_mark(scratch);
    HANDLE file = win32_nt_open(scratch, path, 0);
    arena_restore(mark);
    if (!file) return 0;
    if (info) {
        BY_HANDLE_FILE_INFORMATION by_handle;
        if (!GetFileInformationByHandle(file, &by_handle)) {
            CloseHandle(file);
            return 0;
        }
        info->size = ((u64)by_handle.nFileSizeHigh << 32) | by_handle.nFileSizeLow;
        info->modified = ((u64)by_handle.ftLastWriteTime.dwHighDateTime << 32) | by_handle.ftLastWriteTime.dwLowDateTime;
    }
    out->handle = (u64)(uintptr_t)file;
    return 1;
}

b32 platform_file_create(Arena* scratch, String path, PlatformFile* out) {
    ArenaMark mark = arena_mark(scratch);
    HANDLE file = win32_nt_create(scratch, path, 0, 0);
    arena_restore(mark);
    out->handle = (u64)(uintptr_t)file;
    return file != 0;
}

b32 platform_file_read(PlatformFile* file, void* dest, u64 size) {
    if (!file->handle) return 0;
    u8* at = (u8*)dest;
    while (size) {
        DWORD chunk = size > MB(256) ? (DWORD)MB(256) : (DWORD)size;
        DWORD got = 0;
        if (!ReadFile((HANDLE)(uintptr_t)file->handle, at, chunk, &got, 0) || got == 0) return 0;
        at += got;
        size -= got;
    }
    return 1;
}

b32 platform_file_read_at(PlatformFile* file, u64 offset, void* dest, u64 size) {
    LARGE_INTEGER to;
    to.QuadPart = (LONGLONG)offset;
    if (!file->handle || !SetFilePointerEx((HANDLE)(uintptr_t)file->handle, to, 0, FILE_BEGIN)) return 0;
    return platform_file_read(file, dest, size);
}

b32 platform_file_write(PlatformFile* file, const void* data, u64 size) {
    if (!file->handle) return 0;
    const u8* at = (const u8*)data;
    while (size) {
        DWORD chunk = size > MB(256) ? (DWORD)MB(256) : (DWORD)size;
        DWORD put = 0;
        if (!WriteFile((HANDLE)(uintptr_t)file->handle, at, chunk, &put, 0) || put == 0) return 0;
        at += put;
        size -= put;
    }
    return 1;
}

void platform_file_close(PlatformFile* file) {
    if (file->handle) CloseHandle((HANDLE)(uintptr_t)file->handle);
    file->handle = 0;
}

b32 platform_create_directory(Arena* scratch, String path, b32 hidden) {
    ArenaMark mark = arena_mark(scratch);
    HANDLE dir = win32_nt_create(scratch, path, 1, hidden);
    arena_restore(mark);
    if (dir) CloseHandle(dir);
    return dir != 0;
}

b32 platform_replace_file(Arena* scratch, String from, String to) {
    ArenaMark mark = arena_mark(scratch);
    b32 ok = 0;
    HANDLE file = win32_nt_open_access(scratch, from, DELETE, WIN32_FILE_NON_DIRECTORY_FILE);
    UNICODE_STRING target;
    if (file && win32_nt_name(scratch, to, &target)) {
        u64 size = sizeof(Win32RenameInformation) + target.Length;
        Win32RenameInformation* info = (Win32RenameInformation*)arena_push_zero(scratch, size, 8);
        if (info) {
            info->replace_if_exists = TRUE;
            info->root_directory = 0;
            info->name_length = target.Length;
            memcpy(info->name, target.Buffer, target.Length);
            IO_STATUS_BLOCK io;
            ok = win32_nt.set_information(file, &io, info, (ULONG)size, WIN32_FILE_RENAME_INFORMATION) >= 0;
        }
    }
    if (file) CloseHandle(file);
    arena_restore(mark);
    return ok;
}

b32 platform_delete_file(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    HANDLE file = win32_nt_open_access(scratch, path, DELETE,
                                       WIN32_FILE_NON_DIRECTORY_FILE | WIN32_FILE_DELETE_ON_CLOSE);
    arena_restore(mark);
    if (file) CloseHandle(file);
    PlatformFileInfo info;
    return !platform_file_info(scratch, path, &info);
}

b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user) {
    // NtQueryDirectoryFile fills a caller supplied buffer, unlike
    // FindFirstFileEx which allocates its buffer on the process heap.
    // The name is not needed once the directory is open, so listings inside
    // `visit` (nested folders) find the scratch they need.
    ArenaMark mark = arena_mark(scratch);
    HANDLE handle = win32_nt_open(scratch, dir, 1);
    arena_restore(mark);
    if (!handle) return 0;
    const u32 buffer_size = KB(64);
    u8* buffer = (u8*)arena_push(scratch, buffer_size, 8);
    if (!buffer) {
        CloseHandle(handle);
        return 0;
    }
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

b32 platform_semaphore_wait_ms(PlatformSemaphore* semaphore, u32 timeout_ms) {
    return WaitForSingleObject((HANDLE)(uintptr_t)semaphore->handle, timeout_ms) == WAIT_OBJECT_0;
}

void platform_semaphore_destroy(PlatformSemaphore* semaphore) {
    if (semaphore->handle) CloseHandle((HANDLE)(uintptr_t)semaphore->handle);
    semaphore->handle = 0;
}

void platform_yield(void) {
    SwitchToThread();
}

void platform_sleep_ms(u32 ms) {
    Sleep(ms);
}

void platform_thread_lower_priority(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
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

// The leading fields of SYSTEM_PROCESS_INFORMATION (winternl.h hides the
// times in reserved bytes).
struct Win32ProcessInformation {
    ULONG          next_entry_offset;
    ULONG          thread_count;
    LARGE_INTEGER  reserved[3];  // private working set, fault/thread counts, cycle time
    LARGE_INTEGER  create_time;
    LARGE_INTEGER  user_time;    // 100 ns units
    LARGE_INTEGER  kernel_time;
    UNICODE_STRING image_name;
};
typedef LONG(NTAPI* Win32NtQuerySystemInformationFn)(int, void*, ULONG, ULONG*);
#define WIN32_SYSTEM_PROCESS_INFORMATION 5
#define WIN32_STATUS_INFO_LENGTH_MISMATCH ((LONG)0xC0000004)

static u64 win32_filetime_ms(FILETIME t) {
    return ((((u64)t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000;
}

b32 platform_cpu_usage(Arena* scratch, PlatformCpuUsage* out) {
    memset(out, 0, sizeof(*out));
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    out->process_ms = win32_filetime_ms(kernel) + win32_filetime_ms(user);
    // The process list is what Task Manager reads: it needs no handle to the
    // (protected) antimalware service, so it works without elevation.
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    Win32NtQuerySystemInformationFn query =
        ntdll ? (Win32NtQuerySystemInformationFn)(void*)GetProcAddress(ntdll, "NtQuerySystemInformation") : 0;
    if (!query) return 0;
    ArenaMark mark = arena_mark(scratch);
    b32 ok = 0;
    for (u64 size = KB(512); size <= MB(8) && !ok; size *= 2) {
        arena_restore(mark);
        if (arena_remaining(scratch) < size + 8) break; // never mark the arena overflowed
        u8* buffer = (u8*)arena_push(scratch, size, 8);
        if (!buffer) break;
        ULONG needed = 0;
        LONG status = query(WIN32_SYSTEM_PROCESS_INFORMATION, buffer, (ULONG)size, &needed);
        if (status == WIN32_STATUS_INFO_LENGTH_MISMATCH) continue;
        if (status < 0) break;
        ok = 1;
        static const WCHAR name[] = L"MsMpEng.exe";
        const USHORT name_bytes = (USHORT)(sizeof(name) - sizeof(WCHAR));
        for (u64 offset = 0; offset + sizeof(Win32ProcessInformation) <= size;) {
            Win32ProcessInformation* p = (Win32ProcessInformation*)(buffer + offset);
            if (p->image_name.Length == name_bytes && p->image_name.Buffer &&
                CompareStringOrdinal(p->image_name.Buffer, name_bytes / 2, name, name_bytes / 2, TRUE) ==
                    CSTR_EQUAL) {
                out->antimalware_running = 1;
                out->antimalware_ms += (u64)(p->user_time.QuadPart + p->kernel_time.QuadPart) / 10000;
            }
            if (!p->next_entry_offset) break;
            offset += p->next_entry_offset;
        }
    }
    arena_restore(mark);
    return ok;
}


b32 platform_environment(Arena* arena, Arena* scratch, const char* name, String* out) {
    ArenaMark mark = arena_mark(scratch);
    WCHAR wname[128];
    int name_len = MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, (int)ARRAY_COUNT(wname));
    b32 ok = 0;
    if (name_len > 0) {
        DWORD needed = GetEnvironmentVariableW(wname, 0, 0);
        WCHAR* value = needed ? ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, (u64)needed + 1) : 0;
        DWORD got = value ? GetEnvironmentVariableW(wname, value, needed + 1) : 0;
        if (value && got < needed + 1) {
            int bytes = got ? WideCharToMultiByte(CP_UTF8, 0, value, (int)got, 0, 0, 0, 0) : 0;
            char* utf8 = (char*)arena_push(arena, (u64)bytes + 1, 1);
            if (utf8 && (got == 0 || WideCharToMultiByte(CP_UTF8, 0, value, (int)got, utf8, bytes, 0, 0) == bytes)) {
                utf8[bytes] = 0;
                *out = str_make(utf8, (u32)bytes);
                ok = 1;
            }
        }
    }
    // With one arena for both, restoring would free the value too: the wide
    // copy then stays until the caller restores its own mark.
    if (!ok || arena != scratch) arena_restore(mark);
    return ok;
}

// The Microsoft C runtime's rules (CommandLineToArgvW): quotes around
// arguments with spaces, tabs or quotes; backslashes double only before a
// quote, and a quote inside is \".
b32 platform_append_argument(char* line, u32* length, u32 capacity, String argument) {
    b32 quote = argument.len == 0;
    for (u32 i = 0; i < argument.len; ++i) {
        char c = argument.data[i];
        if (c == ' ' || c == '\t' || c == '"') quote = 1;
    }
    u32 len = *length;
    u32 at = len + (len ? 1 : 0);
    // Worst case: every byte doubles, plus quotes and the terminator.
    if ((u64)at + (u64)argument.len * 2 + 3 > capacity) return 0;
    if (len) line[len] = ' ';
    if (!quote) {
        memcpy(line + at, argument.data, argument.len);
        at += argument.len;
    } else {
        line[at++] = '"';
        u32 slashes = 0;
        for (u32 i = 0; i < argument.len; ++i) {
            char c = argument.data[i];
            if (c == '\\') {
                ++slashes;
                line[at++] = c;
                continue;
            }
            if (c == '"') {
                for (u32 k = 0; k < slashes + 1; ++k) line[at++] = '\\';
            }
            slashes = 0;
            line[at++] = c;
        }
        for (u32 k = 0; k < slashes; ++k) line[at++] = '\\';
        line[at++] = '"';
    }
    line[at] = 0;
    *length = at;
    return 1;
}

// A null terminated wide copy of UTF-8 text in `scratch` (empty text: "").
static WCHAR* win32_wide_text(Arena* scratch, String text, u32 extra) {
    int needed = text.len ? MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, 0, 0) : 0;
    if (text.len && needed <= 0) return 0;
    WCHAR* out = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, (u64)needed + extra + 1);
    if (!out) return 0;
    if (needed && MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, out, needed) != needed) return 0;
    out[needed] = 0;
    return out;
}

b32 platform_process_start(PlatformProcess* p, Arena* scratch, String command_line, String working_dir, u32 flags) {
    memset(p, 0, sizeof(*p));
    ArenaMark mark = arena_mark(scratch);
    b32 capture = (flags & PLATFORM_PROCESS_CAPTURE) != 0;
    WCHAR* command = 0;
    if (flags & PLATFORM_PROCESS_PAUSE) {
        // cmd /s strips the outer quotes and runs the rest as typed; pause
        // keeps the console open after the program ends.
        static const WCHAR prefix[] = L"cmd.exe /d /s /c \"";
        static const WCHAR suffix[] = L" & pause\"";
        const u32 prefix_len = ARRAY_COUNT(prefix) - 1;
        const u32 suffix_len = ARRAY_COUNT(suffix) - 1;
        WCHAR* body = win32_wide_text(scratch, command_line, 0);
        if (body) {
            u32 body_len = (u32)lstrlenW(body);
            command = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, (u64)prefix_len + body_len + suffix_len + 1);
            if (command) {
                memcpy(command, prefix, prefix_len * sizeof(WCHAR));
                memcpy(command + prefix_len, body, body_len * sizeof(WCHAR));
                memcpy(command + prefix_len + body_len, suffix, (suffix_len + 1) * sizeof(WCHAR));
            }
        }
    } else {
        command = win32_wide_text(scratch, command_line, 0);
    }
    WCHAR* dir = working_dir.len ? win32_wide_path(scratch, working_dir, 0) : 0;
    if (!command || (working_dir.len && !dir)) {
        arena_restore(mark);
        return 0;
    }

    HANDLE job = CreateJobObjectW(0, 0);
    if (!job) {
        arena_restore(mark);
        return 0;
    }
    if (capture) {
        // The build and everything it started end with the handle.
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
        ZeroMemory(&limits, sizeof(limits));
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    HANDLE read_end = 0, write_end = 0, null_input = INVALID_HANDLE_VALUE, input_write = 0;
    b32 ok = 1;
    if (capture) {
        SECURITY_ATTRIBUTES sa;
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = 0;
        sa.bInheritHandle = TRUE;
        ok = CreatePipe(&read_end, &write_end, &sa, 0) && SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
        if (ok && (flags & PLATFORM_PROCESS_INPUT)) {
            // The child reads the pipe's read end as its input; the write end
            // stays here (not inherited).
            ok = CreatePipe(&null_input, &input_write, &sa, 65536) &&
                 SetHandleInformation(input_write, HANDLE_FLAG_INHERIT, 0);
            if (!ok && null_input == 0) null_input = INVALID_HANDLE_VALUE;
        } else if (ok) {
            null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, 0);
            ok = null_input != INVALID_HANDLE_VALUE;
        }
    }

    // Only the pipe and NUL are inherited, so processes started meanwhile
    // elsewhere do not keep the pipe open.
    STARTUPINFOEXW info;
    ZeroMemory(&info, sizeof(info));
    info.StartupInfo.cb = capture ? (DWORD)sizeof(info) : (DWORD)sizeof(info.StartupInfo);
    HANDLE inherited[2] = { write_end, null_input };
    if (ok && capture) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(0, 1, 0, &size);
        info.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)arena_push(scratch, size, 16);
        ok = info.lpAttributeList && InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &size);
        if (ok && !UpdateProcThreadAttribute(info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                             sizeof(inherited), 0, 0)) {
            DeleteProcThreadAttributeList(info.lpAttributeList);
            info.lpAttributeList = 0;
            ok = 0;
        }
        info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        info.StartupInfo.hStdInput = null_input;
        info.StartupInfo.hStdOutput = write_end;
        info.StartupInfo.hStdError = write_end;
    }

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    DWORD creation = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    if (capture) creation |= (DWORD)(CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT);
    else if (!(flags & PLATFORM_PROCESS_GUI)) creation |= (DWORD)CREATE_NEW_CONSOLE;
    if (ok) {
        // A file that is not a Windows program (no MZ header) fails here
        // instead of raising a hard-error box ("Unsupported 16-Bit
        // Application") this thread would wait on until someone closed it.
        DWORD old_mode = 0;
        b32 moded = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old_mode);
        ok = CreateProcessW(0, command, 0, 0, capture ? TRUE : FALSE, creation, 0, dir, &info.StartupInfo, &pi);
        if (moded) SetThreadErrorMode(old_mode, 0);
    }
    if (info.lpAttributeList) DeleteProcThreadAttributeList(info.lpAttributeList);
    if (write_end) CloseHandle(write_end);
    if (null_input != INVALID_HANDLE_VALUE) CloseHandle(null_input);
    arena_restore(mark);
    if (!ok) {
        if (read_end) CloseHandle(read_end);
        if (input_write) CloseHandle(input_write);
        CloseHandle(job);
        return 0;
    }
    // In the job before it runs, so everything it starts is in it too.
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        CloseHandle(job);
        job = 0;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->process = (u64)(uintptr_t)pi.hProcess;
    p->output = (u64)(uintptr_t)read_end;
    p->input = (u64)(uintptr_t)input_write;
    p->group = (u64)(uintptr_t)job;
    p->flags = flags;
    return 1;
}

b32 platform_process_write(PlatformProcess* p, const void* data, u32 size) {
    if (!p->input) return 0;
    const u8* at = (const u8*)data;
    while (size) {
        DWORD put = 0;
        if (!WriteFile((HANDLE)(uintptr_t)p->input, at, size, &put, 0) || put == 0) return 0;
        at += put;
        size -= put;
    }
    return 1;
}

void platform_process_close_input(PlatformProcess* p) {
    if (p->input) CloseHandle((HANDLE)(uintptr_t)p->input);
    p->input = 0;
}

static void win32_process_reap(PlatformProcess* p, DWORD timeout_ms) {
    if (p->exited || !p->process) return;
    HANDLE process = (HANDLE)(uintptr_t)p->process;
    if (WaitForSingleObject(process, timeout_ms) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    if (!GetExitCodeProcess(process, &code)) code = 1;
    p->exited = 1;
    p->exit_code = (s32)code;
}

u32 platform_process_read(PlatformProcess* p, void* buffer, u32 capacity, u32 timeout_ms, b32* finished) {
    *finished = 0;
    HANDLE output = (HANDLE)(uintptr_t)p->output;
    for (u32 attempt = 0; attempt < 2; ++attempt) {
        DWORD available = 0;
        BOOL connected = output && PeekNamedPipe(output, 0, 0, 0, &available, 0);
        if (connected && available) {
            DWORD got = 0;
            if (ReadFile(output, buffer, MIN((DWORD)capacity, available), &got, 0) && got) return (u32)got;
        }
        if (!connected) {
            // Every writer is gone.
            win32_process_reap(p, INFINITE);
            *finished = 1;
            return 0;
        }
        if (attempt == 0) {
            // Nothing yet: wait for the process to end (or the timeout),
            // then look at the pipe once more.
            win32_process_reap(p, timeout_ms);
            if (!p->exited) return 0;
        }
    }
    // Exited and drained: processes it started (mspdbsrv.exe, build servers)
    // may hold the pipe open for minutes; they are not waited for.
    *finished = 1;
    return 0;
}

b32 platform_process_wait(PlatformProcess* p, u32 timeout_ms, s32* exit_code) {
    win32_process_reap(p, timeout_ms);
    if (!p->exited) return 0;
    if (exit_code) *exit_code = p->exit_code;
    return 1;
}

void platform_process_kill(PlatformProcess* p) {
    if (p->group) TerminateJobObject((HANDLE)(uintptr_t)p->group, 1);
    else if (p->process) TerminateProcess((HANDLE)(uintptr_t)p->process, 1);
}

void platform_process_close(PlatformProcess* p) {
    if (p->input) CloseHandle((HANDLE)(uintptr_t)p->input);
    if (p->output) CloseHandle((HANDLE)(uintptr_t)p->output);
    if (p->process) CloseHandle((HANDLE)(uintptr_t)p->process);
    if (p->group) CloseHandle((HANDLE)(uintptr_t)p->group);
    memset(p, 0, sizeof(*p));
}

// Pseudo terminals: ConPTY, looked up at run time (Windows 10 1809 and
// later; the SDK declares it only for those targets).
typedef HRESULT(WINAPI* Win32CreatePseudoConsoleFn)(COORD, HANDLE, HANDLE, DWORD, void**);
typedef HRESULT(WINAPI* Win32ResizePseudoConsoleFn)(void*, COORD);
typedef void(WINAPI* Win32ClosePseudoConsoleFn)(void*);
#define WIN32_PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016

static struct {
    Win32CreatePseudoConsoleFn create;
    Win32ResizePseudoConsoleFn resize;
    Win32ClosePseudoConsoleFn  close;
} win32_conpty;

static b32 win32_conpty_resolve(void) {
    // Racing threads store identical values.
    if (!win32_conpty.close) {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (!kernel32) return 0;
        win32_conpty.create = (Win32CreatePseudoConsoleFn)(void*)GetProcAddress(kernel32, "CreatePseudoConsole");
        win32_conpty.resize = (Win32ResizePseudoConsoleFn)(void*)GetProcAddress(kernel32, "ResizePseudoConsole");
        win32_conpty.close = (Win32ClosePseudoConsoleFn)(void*)GetProcAddress(kernel32, "ClosePseudoConsole");
    }
    return win32_conpty.create && win32_conpty.resize && win32_conpty.close;
}

static COORD win32_console_size(u32 columns, u32 rows) {
    COORD size;
    size.X = (SHORT)MIN(MAX(columns, 1u), 32767u);
    size.Y = (SHORT)MIN(MAX(rows, 1u), 32767u);
    return size;
}

b32 platform_terminal_start(PlatformTerminal* t, Arena* scratch, String command_line, String working_dir,
                            u32 columns, u32 rows) {
    memset(t, 0, sizeof(*t));
    if (!win32_conpty_resolve()) return 0;
    ArenaMark mark = arena_mark(scratch);
    WCHAR* command = win32_wide_text(scratch, command_line, 0);
    WCHAR* dir = working_dir.len ? win32_wide_path(scratch, working_dir, 0) : 0;
    if (!command || (working_dir.len && !dir)) {
        arena_restore(mark);
        return 0;
    }
    // The console reads input_read and writes output_write; it keeps its own
    // copies, so ours close once it has them.
    HANDLE input_read = 0, input_write = 0, output_read = 0, output_write = 0;
    void* console = 0;
    b32 ok = CreatePipe(&input_read, &input_write, 0, 0) && CreatePipe(&output_read, &output_write, 0, 0);
    ok = ok && SUCCEEDED(win32_conpty.create(win32_console_size(columns, rows), input_read, output_write, 0, &console));
    if (input_read) CloseHandle(input_read);
    if (output_write) CloseHandle(output_write);
    HANDLE job = ok ? CreateJobObjectW(0, 0) : 0;
    if (job) {
        // The shell and everything it started end with the IDE.
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
        ZeroMemory(&limits, sizeof(limits));
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    STARTUPINFOEXW info;
    ZeroMemory(&info, sizeof(info));
    info.StartupInfo.cb = sizeof(info);
    // No standard handles of ours (the IDE's may be redirected): the console
    // gives the program its own.
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    if (ok && job) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(0, 1, 0, &size);
        info.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)arena_push(scratch, size, 16);
        ok = info.lpAttributeList && InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &size);
        if (ok && !UpdateProcThreadAttribute(info.lpAttributeList, 0, WIN32_PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                             console, sizeof(console), 0, 0)) {
            DeleteProcThreadAttributeList(info.lpAttributeList);
            info.lpAttributeList = 0;
            ok = 0;
        }
    } else {
        ok = 0;
    }
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (ok) {
        DWORD old_mode = 0;
        b32 moded = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old_mode);
        ok = CreateProcessW(0, command, 0, 0, FALSE,
                            CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, 0, dir,
                            &info.StartupInfo, &pi);
        if (moded) SetThreadErrorMode(old_mode, 0);
    }
    if (info.lpAttributeList) DeleteProcThreadAttributeList(info.lpAttributeList);
    arena_restore(mark);
    if (!ok) {
        // Our pipe ends first: a console closing with nobody reading its
        // output would wait for it.
        if (input_write) CloseHandle(input_write);
        if (output_read) CloseHandle(output_read);
        if (console) win32_conpty.close(console);
        if (job) CloseHandle(job);
        return 0;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        CloseHandle(job);
        job = 0;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    t->process = (u64)(uintptr_t)pi.hProcess;
    t->input = (u64)(uintptr_t)input_write;
    t->output = (u64)(uintptr_t)output_read;
    t->console = (u64)(uintptr_t)console;
    t->group = (u64)(uintptr_t)job;
    return 1;
}

u32 platform_terminal_read(PlatformTerminal* t, void* buffer, u32 capacity) {
    HANDLE output = (HANDLE)(uintptr_t)t->output;
    if (!output) return 0;
    for (;;) {
        DWORD got = 0;
        // Fails once the console is closed and its output drained.
        if (!ReadFile(output, buffer, (DWORD)capacity, &got, 0)) return 0;
        if (got) return (u32)got;
    }
}

b32 platform_terminal_write(PlatformTerminal* t, const void* data, u32 size) {
    HANDLE input = (HANDLE)(uintptr_t)t->input;
    if (!input) return 0;
    const char* bytes = (const char*)data;
    while (size) {
        DWORD put = 0;
        if (!WriteFile(input, bytes, size, &put, 0) || put == 0) return 0;
        bytes += put;
        size -= (u32)put;
    }
    return 1;
}

void platform_terminal_resize(PlatformTerminal* t, u32 columns, u32 rows) {
    if (t->console && win32_conpty_resolve()) {
        win32_conpty.resize((void*)(uintptr_t)t->console, win32_console_size(columns, rows));
    }
}

s32 platform_terminal_wait(PlatformTerminal* t) {
    HANDLE process = (HANDLE)(uintptr_t)t->process;
    if (!process || WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0) return -1;
    DWORD code = 1;
    if (!GetExitCodeProcess(process, &code)) code = 1;
    return (s32)code;
}

void platform_terminal_kill(PlatformTerminal* t) {
    if (t->group) TerminateJobObject((HANDLE)(uintptr_t)t->group, 1);
    else if (t->process) TerminateProcess((HANDLE)(uintptr_t)t->process, 1);
}

void platform_terminal_hangup(PlatformTerminal* t) {
    if (t->group) TerminateJobObject((HANDLE)(uintptr_t)t->group, 1);
    // The console writes what it still has and closes the output pipe.
    if (t->console && win32_conpty_resolve()) win32_conpty.close((void*)(uintptr_t)t->console);
    t->console = 0;
}

void platform_terminal_close(PlatformTerminal* t) {
    if (t->console && win32_conpty_resolve()) win32_conpty.close((void*)(uintptr_t)t->console);
    if (t->input) CloseHandle((HANDLE)(uintptr_t)t->input);
    if (t->output) CloseHandle((HANDLE)(uintptr_t)t->output);
    if (t->process) CloseHandle((HANDLE)(uintptr_t)t->process);
    if (t->group) CloseHandle((HANDLE)(uintptr_t)t->group);
    memset(t, 0, sizeof(*t));
}

// The running executable's path as UTF-8 in `scratch` (released by the
// caller's mark), without the \\?\ prefix.
static String win32_executable_path(Arena* scratch) {
    const DWORD capacity = 32768;
    WCHAR* wide = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, capacity);
    DWORD got = wide ? GetModuleFileNameW(0, wide, capacity) : 0;
    if (!got || got >= capacity) return str_make("", 0);
    const WCHAR* w = wide;
    if (got >= 4 && w[0] == L'\\' && w[1] == L'\\' && w[2] == L'?' && w[3] == L'\\') w += 4;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
    char* utf8 = len > 1 ? (char*)arena_push(scratch, (u64)len, 1) : 0;
    if (!utf8 || WideCharToMultiByte(CP_UTF8, 0, w, -1, utf8, len, 0, 0) != len) return str_make("", 0);
    return str_make(utf8, (u32)(len - 1));
}

// Copies `part` of the path in scratch to `arena` (which may be `scratch`:
// the copy is made through a buffer that outlives the mark).
static b32 win32_executable_copy(Arena* arena, Arena* scratch, ArenaMark mark, String part, String* out) {
    if (!part.len) {
        arena_restore(mark);
        return 0;
    }
    if (arena != scratch) {
        String copy = str_copy(arena, part);
        arena_restore(mark);
        *out = copy;
        return copy.len == part.len;
    }
    // Same arena: move the text to where the mark was, then keep it.
    arena_restore(mark);
    char* dest = (char*)arena_push(arena, (u64)part.len + 1, 1);
    if (!dest) return 0;
    memmove(dest, part.data, part.len);
    dest[part.len] = 0;
    *out = str_make(dest, part.len);
    return 1;
}

b32 platform_executable_directory(Arena* arena, Arena* scratch, String* out) {
    ArenaMark mark = arena_mark(scratch);
    String path = win32_executable_path(scratch);
    return win32_executable_copy(arena, scratch, mark, path.len ? path_directory(path) : path, out);
}

b32 platform_executable_path(Arena* arena, Arena* scratch, String* out) {
    ArenaMark mark = arena_mark(scratch);
    String path = win32_executable_path(scratch);
    return win32_executable_copy(arena, scratch, mark, path, out);
}

// Winsock is started per socket (WSAStartup counts), so sockets need no
// global setup.
static b32 win32_socket_new(SOCKET* out) {
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return 0;
    }
    *out = s;
    return 1;
}

static void win32_socket_free(SOCKET s) {
    closesocket(s);
    WSACleanup();
}

static void win32_loopback(sockaddr_in* addr, u16 port) {
    ZeroMemory(addr, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

// Waits until a socket can be read (or written); returns 1 when it can.
static b32 win32_socket_wait(SOCKET s, b32 write, u32 timeout_ms, b32* failed) {
    // One socket per set; select leaves it in the sets whose condition holds.
    fd_set ready, error;
    ready.fd_count = 1;
    ready.fd_array[0] = s;
    error.fd_count = 1;
    error.fd_array[0] = s;
    timeval timeout;
    timeout.tv_sec = (long)(timeout_ms / 1000);
    timeout.tv_usec = (long)((timeout_ms % 1000) * 1000);
    int r = select(0, write ? 0 : &ready, write ? &ready : 0, &error, &timeout);
    if (failed) *failed = r < 0 || (r > 0 && error.fd_count != 0);
    return r > 0 && ready.fd_count != 0;
}

b32 platform_socket_connect_local(PlatformSocket* s, u16 port, u32 timeout_ms) {
    memset(s, 0, sizeof(*s));
    SOCKET sock;
    if (!win32_socket_new(&sock)) return 0;
    // Connect without blocking: Windows retries a refused connection for
    // about two seconds, the timeout bounds that.
    u_long nonblocking = 1;
    ioctlsocket(sock, FIONBIO, &nonblocking);
    sockaddr_in addr;
    win32_loopback(&addr, port);
    b32 ok = connect(sock, (sockaddr*)&addr, (int)sizeof(addr)) == 0;
    if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
        b32 failed = 0;
        ok = win32_socket_wait(sock, 1, timeout_ms, &failed) && !failed;
    }
    if (!ok) {
        win32_socket_free(sock);
        return 0;
    }
    nonblocking = 0;
    ioctlsocket(sock, FIONBIO, &nonblocking);
    BOOL one = TRUE;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, (int)sizeof(one));
    s->handle = (u64)sock;
    s->open = 1;
    return 1;
}

b32 platform_socket_listen_local(PlatformSocket* s, u16 port, u16* bound) {
    memset(s, 0, sizeof(*s));
    SOCKET sock;
    if (!win32_socket_new(&sock)) return 0;
    sockaddr_in addr;
    win32_loopback(&addr, port);
    int length = (int)sizeof(addr);
    if (bind(sock, (sockaddr*)&addr, (int)sizeof(addr)) != 0 || listen(sock, 8) != 0 ||
        getsockname(sock, (sockaddr*)&addr, &length) != 0) {
        win32_socket_free(sock);
        return 0;
    }
    if (bound) *bound = ntohs(addr.sin_port);
    s->handle = (u64)sock;
    s->open = 1;
    return 1;
}

b32 platform_socket_accept(PlatformSocket* listener, PlatformSocket* out, u32 timeout_ms) {
    memset(out, 0, sizeof(*out));
    if (!listener->open || !win32_socket_wait((SOCKET)listener->handle, 0, timeout_ms, 0)) return 0;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
    SOCKET sock = accept((SOCKET)listener->handle, 0, 0);
    if (sock == INVALID_SOCKET) {
        WSACleanup();
        return 0;
    }
    out->handle = (u64)sock;
    out->open = 1;
    return 1;
}

b32 platform_socket_send(PlatformSocket* s, const void* data, u32 size) {
    if (!s->open) return 0;
    const char* at = (const char*)data;
    while (size) {
        int n = send((SOCKET)s->handle, at, (int)MIN(size, 0x40000000u), 0);
        if (n <= 0) return 0;
        at += n;
        size -= (u32)n;
    }
    return 1;
}

u32 platform_socket_receive(PlatformSocket* s, void* buffer, u32 capacity, u32 timeout_ms, b32* closed) {
    *closed = 0;
    if (!s->open) {
        *closed = 1;
        return 0;
    }
    b32 failed = 0;
    if (capacity == 0 || !win32_socket_wait((SOCKET)s->handle, 0, timeout_ms, &failed)) {
        *closed = failed;
        return 0;
    }
    int n = recv((SOCKET)s->handle, (char*)buffer, (int)MIN(capacity, 0x40000000u), 0);
    if (n <= 0) {
        *closed = 1;
        return 0;
    }
    return (u32)n;
}

void platform_socket_close(PlatformSocket* s) {
    if (s->open) win32_socket_free((SOCKET)s->handle);
    memset(s, 0, sizeof(*s));
}

// ---------------------------------------------------------------------------
// Directory change notifications: each watched tree is a directory opened
// for asynchronous I/O through ntdll (no heap use) with one notification
// request pending on it at a time, completing into its event.

typedef LONG(NTAPI* Win32NtNotifyChangeDirectoryFileFn)(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG,
                                                        ULONG, BOOLEAN);
static Win32NtNotifyChangeDirectoryFileFn win32_notify_change;

#define WIN32_STATUS_PENDING 0x00000103L
#define WIN32_STATUS_NOTIFY_ENUM_DIR 0x0000010CL
#define WIN32_DIR_WATCH_FILTER (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE)

static_assert(sizeof(IO_STATUS_BLOCK) <= sizeof(((PlatformDirWatch*)0)->io[0]), "I/O status block does not fit");

u64 platform_dir_watch_memory_required(void) {
    return (u64)PLATFORM_DIR_WATCH_MAX * PLATFORM_DIR_WATCH_BUFFER + 64;
}

b32 platform_dir_watch_init(PlatformDirWatch* w, Arena* arena) {
    memset(w, 0, sizeof(*w));
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll && !win32_notify_change) {
        win32_notify_change =
            (Win32NtNotifyChangeDirectoryFileFn)(void*)GetProcAddress(ntdll, "NtNotifyChangeDirectoryFile");
    }
    w->buffers = (u8*)arena_push(arena, (u64)PLATFORM_DIR_WATCH_MAX * PLATFORM_DIR_WATCH_BUFFER, 64);
    if (!w->buffers || !platform_semaphore_init(&w->wake)) return 0;
    for (u32 i = 0; i < PLATFORM_DIR_WATCH_MAX; ++i) {
        HANDLE event = CreateEventW(0, TRUE, FALSE, 0);
        if (!event) return 0;
        w->events[i] = (u64)(uintptr_t)event;
    }
    return 1;
}

// Starts the next notification request of slot `i`.
static b32 win32_dir_watch_arm(PlatformDirWatch* w, u32 i) {
    if (!win32_notify_change || !w->dirs[i]) return 0;
    IO_STATUS_BLOCK* io = (IO_STATUS_BLOCK*)(void*)w->io[i];
    memset(io, 0, sizeof(*io));
    LONG status = win32_notify_change((HANDLE)(uintptr_t)w->dirs[i], (HANDLE)(uintptr_t)w->events[i], 0, 0, io,
                                      w->buffers + (u64)i * PLATFORM_DIR_WATCH_BUFFER, PLATFORM_DIR_WATCH_BUFFER,
                                      WIN32_DIR_WATCH_FILTER, TRUE);
    return status >= 0;
}

// Cancels slot `i`'s request, waits until it completed and closes it.
static void win32_dir_watch_close(PlatformDirWatch* w, u32 i) {
    if (!w->dirs[i]) return;
    HANDLE dir = (HANDLE)(uintptr_t)w->dirs[i];
    // Cancelling completes the request at once; the wait only keeps its buffer
    // from being reused while the OS could still write it.
    if (CancelIoEx(dir, 0)) WaitForSingleObject((HANDLE)(uintptr_t)w->events[i], 100);
    CloseHandle(dir);
    w->dirs[i] = 0;
}

u32 platform_dir_watch_set(PlatformDirWatch* w, Arena* scratch, const String* dirs, u32 count) {
    for (u32 i = 0; i < w->count; ++i) win32_dir_watch_close(w, i);
    w->count = 0;
    if (!win32_notify_change || !w->buffers) return 0;
    count = MIN(count, (u32)PLATFORM_DIR_WATCH_MAX);
    u32 watched = 0;
    for (u32 i = 0; i < count; ++i) {
        ArenaMark mark = arena_mark(scratch);
        UNICODE_STRING name;
        memset(&name, 0, sizeof(name));
        HANDLE dir = 0;
        if (win32_nt_name(scratch, dirs[i], &name)) {
            OBJECT_ATTRIBUTES attributes;
            InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, 0, 0);
            IO_STATUS_BLOCK io;
            memset(&io, 0, sizeof(io));
            LONG status = win32_nt.open_file(&dir, FILE_LIST_DIRECTORY, &attributes, &io,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             WIN32_FILE_DIRECTORY_FILE | WIN32_FILE_OPEN_FOR_BACKUP_INTENT);
            if (status < 0) dir = 0;
        }
        arena_restore(mark);
        w->dirs[i] = (u64)(uintptr_t)dir;
        if (dir && !win32_dir_watch_arm(w, i)) {
            CloseHandle(dir);
            w->dirs[i] = 0;
        }
        if (w->dirs[i]) ++watched;
    }
    w->count = count;
    return watched;
}

// Reports the changes slot `i` collected.
static void win32_dir_watch_report(PlatformDirWatch* w, u32 i, Arena* scratch, PlatformDirChangeFn fn, void* user) {
    IO_STATUS_BLOCK* io = (IO_STATUS_BLOCK*)(void*)w->io[i];
    u64 size = MIN((u64)io->Information, (u64)PLATFORM_DIR_WATCH_BUFFER);
    if (io->Status == WIN32_STATUS_NOTIFY_ENUM_DIR || io->Status < 0 || size == 0) {
        fn(user, i, str_make("", 0));
        return;
    }
    const u8* buffer = w->buffers + (u64)i * PLATFORM_DIR_WATCH_BUFFER;
    u64 at = 0;
    for (;;) {
        // FILE_NOTIFY_INFORMATION: next offset, action, name bytes, name.
        if (at + 12 > size) break;
        DWORD next = 0, name_bytes = 0;
        memcpy(&next, buffer + at, 4);
        memcpy(&name_bytes, buffer + at + 8, 4);
        if (name_bytes && at + 12 + name_bytes <= size) {
            // A name that can't be passed on is reported like a lost
            // notification: the caller doesn't know which file changed.
            b32 reported = 0;
            if (name_bytes / 2 < 32768) {
                ArenaMark mark = arena_mark(scratch);
                int wlen = (int)(name_bytes / 2);
                WCHAR* wide = ARENA_PUSH_ARRAY_NOZERO(scratch, WCHAR, (u32)wlen);
                char* utf8 = (char*)arena_push(scratch, (u64)wlen * 3 + 1, 1);
                if (wide && utf8) {
                    memcpy(wide, buffer + at + 12, (u64)wlen * 2);
                    int len = WideCharToMultiByte(CP_UTF8, 0, wide, wlen, utf8, wlen * 3, 0, 0);
                    if (len > 0) {
                        fn(user, i, str_make(utf8, (u32)len));
                        reported = 1;
                    }
                }
                arena_restore(mark);
            }
            if (!reported) fn(user, i, str_make("", 0));
        }
        if (next == 0 || next % 4 != 0) break;
        at += next;
    }
}

b32 platform_dir_watch_wait(PlatformDirWatch* w, Arena* scratch, PlatformDirChangeFn fn, void* user, u32 timeout_ms) {
    HANDLE handles[PLATFORM_DIR_WATCH_MAX + 1];
    u32 slots[PLATFORM_DIR_WATCH_MAX];
    u32 n = 0;
    for (u32 i = 0; i < w->count; ++i) {
        if (!w->dirs[i]) continue;
        slots[n] = i;
        handles[n++] = (HANDLE)(uintptr_t)w->events[i];
    }
    handles[n] = (HANDLE)(uintptr_t)w->wake.handle;
    DWORD got = WaitForMultipleObjects(n + 1, handles, FALSE, timeout_ms == PLATFORM_WAIT_FOREVER ? INFINITE : timeout_ms);
    if (got == WAIT_FAILED) Sleep(100);   // never spin
    if (got >= WAIT_OBJECT_0 + n) return 0;   // woken, timed out (or the wait failed)
    // Every slot that completed reports, then asks again.
    for (u32 k = got - WAIT_OBJECT_0; k < n; ++k) {
        u32 i = slots[k];
        if (WaitForSingleObject(handles[k], 0) != WAIT_OBJECT_0) continue;
        win32_dir_watch_report(w, i, scratch, fn, user);
        if (!win32_dir_watch_arm(w, i)) {
            // The tree is gone (deleted or renamed): its files may have changed.
            ResetEvent(handles[k]);
            CloseHandle((HANDLE)(uintptr_t)w->dirs[i]);
            w->dirs[i] = 0;
            fn(user, i, str_make("", 0));
        }
    }
    return 1;
}

void platform_dir_watch_wake(PlatformDirWatch* w) {
    platform_semaphore_signal(&w->wake, 1);
}

void platform_dir_watch_destroy(PlatformDirWatch* w) {
    for (u32 i = 0; i < w->count; ++i) win32_dir_watch_close(w, i);
    w->count = 0;
    for (u32 i = 0; i < PLATFORM_DIR_WATCH_MAX; ++i) {
        if (w->events[i]) CloseHandle((HANDLE)(uintptr_t)w->events[i]);
        w->events[i] = 0;
    }
    platform_semaphore_destroy(&w->wake);
}

#endif // _WIN32
