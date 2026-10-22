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

// Process memory counters used to verify that loading never asks the OS for
// memory: committed private bytes and the number of process heap bytes.
struct PlatformMemoryCounters {
    u64 private_bytes;
    u64 heap_bytes;
};
void platform_memory_counters(PlatformMemoryCounters* out);
