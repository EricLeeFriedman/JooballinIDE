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
// passed to `visit` is only valid during the call.
b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user);

// Converts a possibly relative path to an absolute one (copied into `arena`).
String platform_absolute_path(Arena* arena, Arena* scratch, String path);

u64 platform_ticks(void);
f64 platform_ticks_to_ms(u64 ticks);
