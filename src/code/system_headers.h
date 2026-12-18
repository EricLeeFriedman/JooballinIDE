// system_headers.h - the C and C++ headers outside the solution: the include
// directories of the MSVC toolset and the Windows SDK, and every file in
// them, so an #include line names a file with a lookup (Visual Studio's
// External Dependencies).
//
//   * system_headers_default_dirs finds the include directories, in search
//     order: the INCLUDE environment variable when it is set (a Developer
//     Command Prompt), else the newest MSVC toolset and Windows SDK in their
//     default folders under Program Files, as Visual Studio's VC++
//     Directories name them. Elsewhere there are none.
//   * system_headers_scan lists the files under the directories once into a
//     fixed table keyed by the path an #include writes (`windows.h`,
//     `winrt/base.h`), compared like file paths (case and separators do not
//     matter). The first directory that has a path wins, as a compiler's
//     search does.
//   * system_headers_find resolves an #include: a quoted include in a system
//     header looks next to that header first.
//
// The table is filled by one thread (the index's) and only read while it
// indexes. Nothing allocates; a full table keeps what fit (truncated).
#pragma once

#include "base/hash.h"
#include "base/platform.h"

#define SYSTEM_HEADER_MAX_DIRS  16
#define SYSTEM_HEADER_DIR_CHARS 8192
#define SYSTEM_HEADER_MAX       65536    // files under the directories
#define SYSTEM_HEADER_CHARS     MB(2)    // their relative paths
#define SYSTEM_HEADER_DEPTH     6        // folders below an include directory that are listed

struct SystemHeaders {
    u32    dir_count;
    String dirs[SYSTEM_HEADER_MAX_DIRS];   // in search order, in dir_chars
    char   dir_chars[SYSTEM_HEADER_DIR_CHARS];
    u32    dir_used;
    // Headers: each one's path relative to its directory, in chars.
    u32    count;
    u32*   rel;
    u16*   rel_len;
    u8*    dir;
    char*  chars;
    u32    chars_used;
    StrMap map;                            // relative path -> header
    b32    truncated;
};

u64  system_headers_memory_required(void);
b32  system_headers_init(SystemHeaders* h, Arena* arena);

// The include directories of the newest MSVC toolset and Windows SDK under
// `roots` (Program Files folders):
// <root>\Microsoft Visual Studio\<version>\<edition>\VC\Tools\MSVC\<toolset>\include
// (and atlmfc\include), then the ucrt, um, shared, winrt and cppwinrt
// folders of <root>\Windows Kits\10\Include\<sdk>. The newest Visual Studio wins (the year up to 2022, the major
// version from 2026 on), then Enterprise, Professional, Community, Build
// Tools and any other edition; the newest toolset and SDK version win.
// Copies the paths into `arena`; returns how many were written.
u32  system_headers_find_dirs(Arena* arena, Arena* scratch, const String* roots, u32 root_count, String* out,
                              u32 capacity);
// The directories to use (see above): INCLUDE, else system_headers_find_dirs
// under Program Files and Program Files (x86). None outside Windows.
u32  system_headers_default_dirs(Arena* arena, Arena* scratch, String* out, u32 capacity);

// Replaces the table with the files under `dirs` (SYSTEM_HEADER_DEPTH
// levels). `scratch` holds the listing temporarily.
void system_headers_scan(SystemHeaders* h, Arena* scratch, const String* dirs, u32 count);
void system_headers_clear(SystemHeaders* h);

// The header an #include names, or INVALID_INDEX: `name` as written between
// the quotes or angle brackets. A quoted include in header `from` (or
// INVALID_INDEX) looks in that header's folder first. Absolute paths and
// paths that climb out of their directory name nothing.
u32  system_headers_find(const SystemHeaders* h, String name, b32 quoted, u32 from);
// The header at `path` (one of its files, by full path), or INVALID_INDEX.
u32  system_headers_at_path(const SystemHeaders* h, String path);
// The full path of header `index` (directory, separator, relative path),
// written to `out`; returns its length, 0 when it does not fit.
u32  system_headers_path(const SystemHeaders* h, u32 index, char* out, u32 capacity);
