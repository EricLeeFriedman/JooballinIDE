// platform.h - the thin OS layer. Paths are UTF-8 Strings; implementations
// convert them to the native representation using caller supplied scratch
// memory, so the platform layer never allocates on its own.
#pragma once

#include "arena.h"

#if defined(_WIN32)
#define PATH_SEP '\\'
#define PATH_SEP_STR "\\"
#else
#define PATH_SEP '/'
#define PATH_SEP_STR "/"
#endif

// Reserves and commits one block of zeroed memory. Called once at start-up.
void* platform_alloc_block(u64 size);
void  platform_free_block(void* block, u64 size);

// Reads the whole file into `dest`. `scratch` is used temporarily for path
// conversion. Returns 0 if the file cannot be read or `dest` is full.
b32 platform_read_file(Arena* dest, Arena* scratch, String path, String* out_contents);
b32 platform_file_exists(Arena* scratch, String path);

// File size and an opaque last-write timestamp (equal timestamps mean the
// file was not modified, nothing more).
struct PlatformFileInfo {
    u64 size;
    u64 modified;
};
b32 platform_file_info(Arena* scratch, String path, PlatformFileInfo* out);

// Streaming file access for files that are read or written in pieces (the
// symbol cache). Reads and writes transfer exactly `size` bytes or fail.
struct PlatformFile { u64 handle; };
b32  platform_file_open_read(Arena* scratch, String path, PlatformFile* out, PlatformFileInfo* info);
// Creates or truncates `path` for writing.
b32  platform_file_create(Arena* scratch, String path, PlatformFile* out);
b32  platform_file_read(PlatformFile* file, void* dest, u64 size);
b32  platform_file_write(PlatformFile* file, const void* data, u64 size);
void platform_file_close(PlatformFile* file);
// Creates a directory (hidden on Windows); succeeds if it already exists.
b32  platform_create_directory(Arena* scratch, String path);
// Renames `from` to `to`, replacing `to` if it exists.
b32  platform_replace_file(Arena* scratch, String from, String to);
// Deletes a file; succeeds if it does not exist.
b32  platform_delete_file(Arena* scratch, String path);

typedef void (*PlatformDirVisitFn)(void* user, String name, b32 is_directory);
// Calls `visit` for every entry of `dir` except "." and "..". The `name`
// passed to `visit` is only valid during the call. All temporary memory
// (including the OS listing buffer) comes from `scratch`.
b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user);

// Converts a possibly relative path to an absolute one (copied into `arena`).
String platform_absolute_path(Arena* arena, Arena* scratch, String path);

u64 platform_ticks(void);
f64 platform_ticks_to_ms(u64 ticks);

// Threads and semaphores. They are created once at start-up (thread stacks and
// kernel objects are the only OS resources besides the memory block), never
// while loading.
typedef void (*PlatformThreadFn)(void* data);
// The struct must stay alive (at a fixed address) until the thread is joined.
struct PlatformThread    { u64 handle; PlatformThreadFn fn; void* data; };
struct PlatformSemaphore { u64 handle; };
u32  platform_logical_processor_count(void);
b32  platform_thread_start(PlatformThread* thread, PlatformThreadFn fn, void* data);
void platform_thread_join(PlatformThread* thread);
b32  platform_semaphore_init(PlatformSemaphore* semaphore);
void platform_semaphore_signal(PlatformSemaphore* semaphore, u32 count);
void platform_semaphore_wait(PlatformSemaphore* semaphore);
void platform_semaphore_destroy(PlatformSemaphore* semaphore);
void platform_yield(void);
void platform_sleep_ms(u32 ms);
// Lowers the priority of the calling thread (background content search).
void platform_thread_lower_priority(void);

// Process memory counters used to verify that loading never asks the OS for
// memory: committed private bytes and the number of process heap bytes.
struct PlatformMemoryCounters {
    u64 private_bytes;
    u64 heap_bytes;
};
void platform_memory_counters(PlatformMemoryCounters* out);

// CPU time (user + kernel) consumed so far by this process and by the
// Microsoft Defender antimalware service (MsMpEng.exe), which scans every
// file a process opens. Differences between two samples show how much work
// the scanner did meanwhile. `scratch` holds the OS process list
// temporarily. Returns 0 when the times are unavailable; antimalware_running
// is 0 when the service is not running (or on platforms without it).
struct PlatformCpuUsage {
    u64 process_ms;
    u64 antimalware_ms;
    b32 antimalware_running;
};
b32 platform_cpu_usage(Arena* scratch, PlatformCpuUsage* out);
