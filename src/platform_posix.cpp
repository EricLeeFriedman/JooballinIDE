// platform_posix.cpp - POSIX implementation of the platform layer. Windows is
// the only product target; this exists so the core can be built and tested on
// Linux CI machines.
#if !defined(_WIN32)

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

void* platform_alloc_block(u64 size) {
    void* block = mmap(0, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return block == MAP_FAILED ? 0 : block;
}

void platform_free_block(void* block, u64 size) {
    if (block) munmap(block, (size_t)size);
}

// Null terminated copy of `path` with Windows separators converted.
static char* posix_path(Arena* scratch, String path) {
    if (path.len == 0) return 0;
    char* out = (char*)arena_push(scratch, (u64)path.len + 1, 1);
    if (!out) return 0;
    for (u32 i = 0; i < path.len; ++i) out[i] = path.data[i] == '\\' ? '/' : path.data[i];
    out[path.len] = 0;
    return out;
}

b32 platform_read_file(Arena* dest, Arena* scratch, String path, String* out_contents) {
    out_contents->data = "";
    out_contents->len = 0;
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    int fd = cpath ? open(cpath, O_RDONLY) : -1;
    arena_restore(mark);
    if (fd < 0) return 0;
    b32 ok = 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size < 0x7FFFFFFF) {
        u32 len = (u32)st.st_size;
        char* buffer = (char*)arena_push(dest, (u64)len + 1, 16);
        if (buffer) {
            u32 total = 0;
            while (total < len) {
                ssize_t got = read(fd, buffer + total, len - total);
                if (got <= 0) break;
                total += (u32)got;
            }
            buffer[total] = 0;
            if (total == len) {
                out_contents->data = buffer;
                out_contents->len = total;
                ok = 1;
            }
        }
    }
    close(fd);
    return ok;
}

b32 platform_file_exists(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    struct stat st;
    b32 exists = cpath && stat(cpath, &st) == 0 && S_ISREG(st.st_mode);
    arena_restore(mark);
    return exists;
}

b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user) {
    ArenaMark mark = arena_mark(scratch);
    char* cdir = posix_path(scratch, dir);
    DIR* d = cdir ? opendir(cdir) : 0;
    if (!d) { arena_restore(mark); return 0; }
    struct dirent* entry;
    while ((entry = readdir(d)) != 0) {
        const char* n = entry->d_name;
        if (n[0] == '.' && (n[1] == 0 || (n[1] == '.' && n[2] == 0))) continue;
        b32 is_dir = 0;
        if (entry->d_type == DT_DIR) {
            is_dir = 1;
        } else if (entry->d_type == DT_UNKNOWN) {
            ArenaMark inner = arena_mark(scratch);
            String full = str_concat3(scratch, str_cstr(cdir), STR("/"), str_cstr(n));
            struct stat st;
            is_dir = full.len && lstat(full.data, &st) == 0 && S_ISDIR(st.st_mode);
            arena_restore(inner);
        }
        // DT_LNK entries are not followed, avoiding directory cycles.
        visit(user, str_cstr(n), is_dir);
    }
    closedir(d);
    arena_restore(mark);
    return 1;
}

String platform_absolute_path(Arena* arena, Arena* scratch, String path) {
    if (path_is_absolute(path)) return path_join_normalize(arena, str_make(0, 0), path, PATH_SEP);
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return str_copy(arena, path);
    (void)scratch;
    return path_join_normalize(arena, str_cstr(cwd), path, PATH_SEP);
}

u64 platform_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

f64 platform_ticks_to_ms(u64 ticks) {
    return (f64)ticks / 1000000.0;
}

#endif // !_WIN32
