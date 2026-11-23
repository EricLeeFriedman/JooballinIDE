// platform_posix.cpp - POSIX implementation of the platform layer. Windows is
// the only product target; this exists so the core can be built and tested on
// Linux CI machines.
#if !defined(_WIN32)

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "base/platform.h"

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

b32 platform_directory_exists(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    struct stat st;
    b32 exists = cpath && stat(cpath, &st) == 0 && S_ISDIR(st.st_mode);
    arena_restore(mark);
    return exists;
}

static void posix_info(struct stat* st, PlatformFileInfo* out) {
    out->size = (u64)st->st_size;
    out->modified = (u64)st->st_mtim.tv_sec * 1000000000ull + (u64)st->st_mtim.tv_nsec;
}

b32 platform_file_info(Arena* scratch, String path, PlatformFileInfo* out) {
    memset(out, 0, sizeof(*out));
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    struct stat st;
    b32 ok = cpath && stat(cpath, &st) == 0 && S_ISREG(st.st_mode);
    arena_restore(mark);
    if (ok) posix_info(&st, out);
    return ok;
}

b32 platform_file_open_read(Arena* scratch, String path, PlatformFile* out, PlatformFileInfo* info) {
    out->handle = 0;
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    int fd = cpath ? open(cpath, O_RDONLY) : -1;
    arena_restore(mark);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return 0;
    }
    if (info) posix_info(&st, info);
    out->handle = (u64)fd + 1;
    return 1;
}

b32 platform_file_create(Arena* scratch, String path, PlatformFile* out) {
    out->handle = 0;
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    int fd = cpath ? open(cpath, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    arena_restore(mark);
    if (fd < 0) return 0;
    out->handle = (u64)fd + 1;
    return 1;
}

b32 platform_file_read(PlatformFile* file, void* dest, u64 size) {
    if (!file->handle) return 0;
    u8* at = (u8*)dest;
    while (size) {
        ssize_t got = read((int)(file->handle - 1), at, size > MB(256) ? MB(256) : (size_t)size);
        if (got <= 0) return 0;
        at += got;
        size -= (u64)got;
    }
    return 1;
}

b32 platform_file_read_at(PlatformFile* file, u64 offset, void* dest, u64 size) {
    if (!file->handle || lseek((int)(file->handle - 1), (off_t)offset, SEEK_SET) == (off_t)-1) return 0;
    return platform_file_read(file, dest, size);
}

b32 platform_file_write(PlatformFile* file, const void* data, u64 size) {
    if (!file->handle) return 0;
    const u8* at = (const u8*)data;
    while (size) {
        ssize_t put = write((int)(file->handle - 1), at, size > MB(256) ? MB(256) : (size_t)size);
        if (put <= 0) return 0;
        at += put;
        size -= (u64)put;
    }
    return 1;
}

void platform_file_close(PlatformFile* file) {
    if (file->handle) close((int)(file->handle - 1));
    file->handle = 0;
}

b32 platform_create_directory(Arena* scratch, String path, b32 hidden) {
    (void)hidden;   // dot names are hidden here
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    b32 ok = 0;
    if (cpath) {
        struct stat st;
        ok = mkdir(cpath, 0755) == 0 || (stat(cpath, &st) == 0 && S_ISDIR(st.st_mode));
    }
    arena_restore(mark);
    return ok;
}

b32 platform_replace_file(Arena* scratch, String from, String to) {
    ArenaMark mark = arena_mark(scratch);
    char* cfrom = posix_path(scratch, from);
    char* cto = posix_path(scratch, to);
    b32 ok = cfrom && cto && rename(cfrom, cto) == 0;
    arena_restore(mark);
    return ok;
}

b32 platform_delete_file(Arena* scratch, String path) {
    ArenaMark mark = arena_mark(scratch);
    char* cpath = posix_path(scratch, path);
    b32 ok = cpath && (unlink(cpath) == 0 || errno == ENOENT);
    arena_restore(mark);
    return ok;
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

u32 platform_logical_processor_count(void) {
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 ? (u32)count : 1;
}

static void* posix_thread_main(void* data) {
    PlatformThread* thread = (PlatformThread*)data;
    thread->fn(thread->data);
    return 0;
}

b32 platform_thread_start(PlatformThread* thread, PlatformThreadFn fn, void* data) {
    thread->fn = fn;
    thread->data = data;
    pthread_t handle;
    if (pthread_create(&handle, 0, posix_thread_main, thread) != 0) { thread->handle = 0; return 0; }
    thread->handle = (u64)handle;
    return 1;
}

void platform_thread_join(PlatformThread* thread) {
    if (!thread->handle) return;
    pthread_join((pthread_t)thread->handle, 0);
    thread->handle = 0;
}

// Semaphores live in a small static pool so that no heap memory is needed.
// Destroyed slots are reused. The search index needs one per content worker
// (SEARCH_MAX_THREADS) plus a few; the job pool needs one.
static sem_t g_semaphores[64];
static volatile u32 g_semaphore_used[64];

b32 platform_semaphore_init(PlatformSemaphore* semaphore) {
    semaphore->handle = 0;
    for (u32 index = 0; index < ARRAY_COUNT(g_semaphores); ++index) {
        if (atomic_cas_u32(&g_semaphore_used[index], 0, 1) != 0) continue;
        if (sem_init(&g_semaphores[index], 0, 0) != 0) {
            atomic_store_u32(&g_semaphore_used[index], 0);
            return 0;
        }
        semaphore->handle = (u64)index + 1;
        return 1;
    }
    return 0;
}

void platform_semaphore_signal(PlatformSemaphore* semaphore, u32 count) {
    if (!semaphore->handle) return;
    for (u32 i = 0; i < count; ++i) sem_post(&g_semaphores[semaphore->handle - 1]);
}

void platform_semaphore_wait(PlatformSemaphore* semaphore) {
    if (!semaphore->handle) return;
    while (sem_wait(&g_semaphores[semaphore->handle - 1]) != 0) {}
}

b32 platform_semaphore_wait_ms(PlatformSemaphore* semaphore, u32 timeout_ms) {
    if (!semaphore->handle) return 0;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec += 1;
        until.tv_nsec -= 1000000000L;
    }
    for (;;) {
        if (sem_timedwait(&g_semaphores[semaphore->handle - 1], &until) == 0) return 1;
        if (errno != EINTR) return 0;
    }
}

void platform_semaphore_destroy(PlatformSemaphore* semaphore) {
    if (semaphore->handle) {
        sem_destroy(&g_semaphores[semaphore->handle - 1]);
        atomic_store_u32(&g_semaphore_used[semaphore->handle - 1], 0);
    }
    semaphore->handle = 0;
}

void platform_yield(void) {
    sched_yield();
}

void platform_sleep_ms(u32 ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) {}
}

void platform_thread_lower_priority(void) {
    // Only the Windows build ships; CI threads keep the default priority.
}

void platform_memory_counters(PlatformMemoryCounters* out) {
    memset(out, 0, sizeof(*out));
    // /proc/self/statm: size resident shared text lib data dt (in pages).
    int fd = open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return;
    char buffer[256];
    ssize_t n = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (n <= 0) return;
    buffer[n] = 0;
    u64 fields[7] = {0};
    u32 field = 0;
    for (ssize_t i = 0; i < n && field < 7; ++i) {
        char c = buffer[i];
        if (c >= '0' && c <= '9') fields[field] = fields[field] * 10 + (u64)(c - '0');
        else if (c == ' ') ++field;
    }
    out->private_bytes = fields[5] * (u64)sysconf(_SC_PAGESIZE);
}

b32 platform_cpu_usage(Arena* scratch, PlatformCpuUsage* out) {
    (void)scratch;
    memset(out, 0, sizeof(*out));
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    out->process_ms = (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
    return 1;
}

b32 platform_environment(Arena* arena, Arena* scratch, const char* name, String* out) {
    (void)scratch;
    const char* value = getenv(name);
    if (!value) return 0;
    *out = str_copy(arena, str_cstr(value));
    return out->len == (u32)strlen(value);
}

// Single quotes keep everything literal; a quote inside becomes '\''.
b32 platform_append_argument(char* line, u32* length, u32 capacity, String argument) {
    u32 len = *length;
    u32 needed = len + (len ? 1 : 0) + 2 + 1;
    for (u32 i = 0; i < argument.len; ++i) needed += argument.data[i] == '\'' ? 4 : 1;
    if (needed > capacity) return 0;
    if (len) line[len++] = ' ';
    line[len++] = '\'';
    for (u32 i = 0; i < argument.len; ++i) {
        if (argument.data[i] == '\'') {
            memcpy(line + len, "'\\''", 4);
            len += 4;
        } else {
            line[len++] = argument.data[i];
        }
    }
    line[len++] = '\'';
    line[len] = 0;
    *length = len;
    return 1;
}

static void posix_reap(PlatformProcess* p, b32 block) {
    if (p->exited || !p->process) return;
    int status = 0;
    pid_t pid = (pid_t)p->process;
    pid_t got = waitpid(pid, &status, block ? 0 : WNOHANG);
    if (got == pid) {
        p->exited = 1;
        p->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    } else if (got < 0 && errno != EINTR) {
        p->exited = 1;
        p->exit_code = -1;
    }
}

b32 platform_process_start(PlatformProcess* p, Arena* scratch, String command_line, String working_dir, u32 flags) {
    memset(p, 0, sizeof(*p));
    ArenaMark mark = arena_mark(scratch);
    String command = str_copy(scratch, command_line);
    char* dir = working_dir.len ? posix_path(scratch, working_dir) : 0;
    if (command.len != command_line.len || (working_dir.len && !dir)) {
        arena_restore(mark);
        return 0;
    }
    int pipe_fds[2] = { -1, -1 };
    int input_fds[2] = { -1, -1 };
    b32 capture = (flags & PLATFORM_PROCESS_CAPTURE) != 0;
    b32 input = capture && (flags & PLATFORM_PROCESS_INPUT) != 0;
    if (capture && pipe(pipe_fds) != 0) {
        arena_restore(mark);
        return 0;
    }
    if (input) {
        if (pipe(input_fds) != 0) {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
            arena_restore(mark);
            return 0;
        }
        // Children started later must not hold the write end (the program
        // would never see the end of its input). A program that stops
        // reading makes writes fail instead of raising SIGPIPE.
        fcntl(input_fds[1], F_SETFD, FD_CLOEXEC);
        signal(SIGPIPE, SIG_IGN);
    }
    pid_t pid = fork();
    if (pid == 0) {
        // Only async-signal-safe calls until exec.
        setpgid(0, 0);
        int null_fd = open("/dev/null", O_RDWR);
        if (input) {
            dup2(input_fds[0], 0);
            close(input_fds[0]);
            close(input_fds[1]);
        } else if (null_fd >= 0) {
            dup2(null_fd, 0);
        }
        if (capture) {
            dup2(pipe_fds[1], 1);
            dup2(pipe_fds[1], 2);
            close(pipe_fds[0]);
            close(pipe_fds[1]);
        }
        if (dir && chdir(dir) != 0) _exit(127);
        execl("/bin/sh", "sh", "-c", command.data, (char*)0);
        _exit(127);
    }
    arena_restore(mark);
    if (capture) close(pipe_fds[1]);
    if (input) close(input_fds[0]);
    if (pid < 0) {
        if (capture) close(pipe_fds[0]);
        if (input) close(input_fds[1]);
        return 0;
    }
    setpgid(pid, pid);
    p->process = (u64)pid;
    p->group = (u64)pid;
    p->output = capture ? (u64)(pipe_fds[0] + 1) : 0;   // 0 means none
    p->input = input ? (u64)(input_fds[1] + 1) : 0;
    p->flags = flags;
    return 1;
}

b32 platform_process_write(PlatformProcess* p, const void* data, u32 size) {
    if (!p->input) return 0;
    const u8* at = (const u8*)data;
    while (size) {
        ssize_t put = write((int)p->input - 1, at, size);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return 0;
        at += put;
        size -= (u32)put;
    }
    return 1;
}

void platform_process_close_input(PlatformProcess* p) {
    if (p->input) close((int)p->input - 1);
    p->input = 0;
}

u32 platform_process_read(PlatformProcess* p, void* buffer, u32 capacity, u32 timeout_ms, b32* finished) {
    *finished = 0;
    if (!p->output) {
        posix_reap(p, 0);
        *finished = p->exited;
        if (!p->exited) platform_sleep_ms(timeout_ms);
        return 0;
    }
    int fd = (int)p->output - 1;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int ready = poll(&pfd, 1, (int)timeout_ms);
    if (ready > 0) {
        ssize_t got = read(fd, buffer, capacity);
        if (got > 0) return (u32)got;
        if (got == 0) {
            // Every writer is gone.
            posix_reap(p, 1);
            *finished = 1;
            return 0;
        }
        if (errno == EINTR || errno == EAGAIN) return 0;
        posix_reap(p, 1);
        *finished = 1;
        return 0;
    }
    // No output: done once the process itself has exited, even when
    // processes it started still hold the pipe.
    posix_reap(p, 0);
    if (p->exited) {
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0) {
            ssize_t got = read(fd, buffer, capacity);
            if (got > 0) return (u32)got;
        }
        *finished = 1;
    }
    return 0;
}

b32 platform_process_wait(PlatformProcess* p, u32 timeout_ms, s32* exit_code) {
    u64 start = platform_ticks();
    for (;;) {
        posix_reap(p, 0);
        if (p->exited) break;
        if (platform_ticks_to_ms(platform_ticks() - start) >= (f64)timeout_ms) return 0;
        platform_sleep_ms(1);
    }
    if (exit_code) *exit_code = p->exit_code;
    return 1;
}

void platform_process_kill(PlatformProcess* p) {
    if (p->group) kill(-(pid_t)p->group, SIGKILL);
}

void platform_process_close(PlatformProcess* p) {
    platform_process_close_input(p);
    if (p->flags & PLATFORM_PROCESS_CAPTURE) platform_process_kill(p);
    if (p->output) close((int)p->output - 1);
    if (p->process && !p->exited && (p->flags & PLATFORM_PROCESS_CAPTURE)) posix_reap(p, 1);
    memset(p, 0, sizeof(*p));
}

// Pseudo terminals. The master is both handles (stored + 1, 0 for none).
b32 platform_terminal_start(PlatformTerminal* t, Arena* scratch, String command_line, String working_dir,
                            u32 columns, u32 rows) {
    memset(t, 0, sizeof(*t));
    ArenaMark mark = arena_mark(scratch);
    String command = str_copy(scratch, command_line);
    char* dir = working_dir.len ? posix_path(scratch, working_dir) : 0;
    if (command.len != command_line.len || (working_dir.len && !dir)) {
        arena_restore(mark);
        return 0;
    }
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    char name[256];
    b32 ok = master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0;
#if defined(__APPLE__)
    const char* slave_name = ok ? ptsname(master) : 0;
    ok = ok && slave_name && strlen(slave_name) < sizeof(name);
    if (ok) memcpy(name, slave_name, strlen(slave_name) + 1);
#else
    ok = ok && ptsname_r(master, name, sizeof(name)) == 0;
#endif
    // The slave stays open here until the child has it, so reads never see
    // a terminal nobody holds.
    int slave = ok ? open(name, O_RDWR | O_NOCTTY) : -1;
    if (slave < 0) {
        if (master >= 0) close(master);
        arena_restore(mark);
        return 0;
    }
    fcntl(master, F_SETFD, FD_CLOEXEC);
    struct winsize size;
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)MIN(MAX(columns, 1u), 65535u);
    size.ws_row = (unsigned short)MIN(MAX(rows, 1u), 65535u);
    ioctl(slave, TIOCSWINSZ, &size);
    pid_t pid = fork();
    if (pid == 0) {
        // Only async-signal-safe calls until exec.
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) close(slave);
        close(master);
        if (dir && chdir(dir) != 0) _exit(127);
        execl("/bin/sh", "sh", "-c", command.data, (char*)0);
        _exit(127);
    }
    arena_restore(mark);
    close(slave);
    if (pid < 0) {
        close(master);
        return 0;
    }
    t->process = (u64)pid;
    t->group = (u64)pid;
    t->input = (u64)master + 1;
    t->output = (u64)master + 1;
    return 1;
}

u32 platform_terminal_read(PlatformTerminal* t, void* buffer, u32 capacity) {
    if (!t->output) return 0;
    for (;;) {
        ssize_t got = read((int)t->output - 1, buffer, capacity);
        if (got > 0) return (u32)got;
        // EIO: nothing holds the terminal any more.
        if (got < 0 && errno == EINTR) continue;
        return 0;
    }
}

b32 platform_terminal_write(PlatformTerminal* t, const void* data, u32 size) {
    if (!t->input) return 0;
    const char* bytes = (const char*)data;
    while (size) {
        ssize_t put = write((int)t->input - 1, bytes, size);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return 0;
        bytes += put;
        size -= (u32)put;
    }
    return 1;
}

void platform_terminal_resize(PlatformTerminal* t, u32 columns, u32 rows) {
    if (!t->input) return;
    struct winsize size;
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)MIN(MAX(columns, 1u), 65535u);
    size.ws_row = (unsigned short)MIN(MAX(rows, 1u), 65535u);
    ioctl((int)t->input - 1, TIOCSWINSZ, &size);
}

s32 platform_terminal_wait(PlatformTerminal* t) {
    if (!t->process) return -1;
    int status = 0;
    for (;;) {
        pid_t got = waitpid((pid_t)t->process, &status, 0);
        if (got == (pid_t)t->process) break;
        if (got < 0 && errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

void platform_terminal_kill(PlatformTerminal* t) {
    if (t->group) kill(-(pid_t)t->group, SIGKILL);
}

void platform_terminal_hangup(PlatformTerminal* t) {
    // Processes left in the session hold the terminal open.
    if (t->group) kill(-(pid_t)t->group, SIGKILL);
}

void platform_terminal_close(PlatformTerminal* t) {
    if (t->input) close((int)t->input - 1);
    memset(t, 0, sizeof(*t));
}

b32 platform_executable_path(Arena* arena, Arena* scratch, String* out) {
    (void)scratch;
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return 0;
    *out = str_copy(arena, str_make(path, (u32)n));
    return out->len == (u32)n;
}

b32 platform_executable_directory(Arena* arena, Arena* scratch, String* out) {
    (void)scratch;
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return 0;
    String dir = path_directory(str_make(path, (u32)n));
    if (dir.len == 0) return 0;
    *out = str_copy(arena, dir);
    return out->len == dir.len;
}

static void posix_loopback(struct sockaddr_in* addr, u16 port) {
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

// Waits for `events` on a socket; returns 1 when they came.
static b32 posix_socket_wait(int fd, short events, u32 timeout_ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = events;
    p.revents = 0;
    int r;
    do r = poll(&p, 1, (int)MIN(timeout_ms, 0x7FFFFFFFu));
    while (r < 0 && errno == EINTR);
    return r > 0;
}

b32 platform_socket_connect_local(PlatformSocket* s, u16 port, u32 timeout_ms) {
    memset(s, 0, sizeof(*s));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    // Connect without blocking so a dead peer costs at most the timeout.
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    struct sockaddr_in addr;
    posix_loopback(&addr, port);
    b32 ok = connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
    if (!ok && errno == EINPROGRESS && posix_socket_wait(fd, POLLOUT, timeout_ms)) {
        int error = 0;
        socklen_t length = sizeof(error);
        ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0;
    }
    if (!ok) {
        close(fd);
        return 0;
    }
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    s->handle = (u64)fd;
    s->open = 1;
    return 1;
}

b32 platform_socket_listen_local(PlatformSocket* s, u16 port, u16* bound) {
    memset(s, 0, sizeof(*s));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    posix_loopback(&addr, port);
    socklen_t length = sizeof(addr);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0 ||
        getsockname(fd, (struct sockaddr*)&addr, &length) != 0) {
        close(fd);
        return 0;
    }
    if (bound) *bound = ntohs(addr.sin_port);
    s->handle = (u64)fd;
    s->open = 1;
    return 1;
}

b32 platform_socket_accept(PlatformSocket* listener, PlatformSocket* out, u32 timeout_ms) {
    memset(out, 0, sizeof(*out));
    if (!listener->open || !posix_socket_wait((int)listener->handle, POLLIN, timeout_ms)) return 0;
    int fd = accept((int)listener->handle, 0, 0);
    if (fd < 0) return 0;
    out->handle = (u64)fd;
    out->open = 1;
    return 1;
}

b32 platform_socket_send(PlatformSocket* s, const void* data, u32 size) {
    if (!s->open) return 0;
    const char* at = (const char*)data;
#if defined(MSG_NOSIGNAL)
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    while (size) {
        ssize_t n = send((int)s->handle, at, size, flags);
        if (n < 0 && errno == EINTR) continue;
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
    if (capacity == 0 || !posix_socket_wait((int)s->handle, POLLIN, timeout_ms)) return 0;
    ssize_t n;
    do n = recv((int)s->handle, buffer, capacity, 0);
    while (n < 0 && errno == EINTR);
    if (n <= 0) {
        *closed = 1;
        return 0;
    }
    return (u32)n;
}

void platform_socket_close(PlatformSocket* s) {
    if (s->open) close((int)s->handle);
    memset(s, 0, sizeof(*s));
}

#endif // !_WIN32

// Directory change notifications are a Windows feature here: nothing is
// watched, and the wait only wakes.
u64 platform_dir_watch_memory_required(void) {
    return 0;
}

b32 platform_dir_watch_init(PlatformDirWatch* w, Arena* arena) {
    (void)arena;
    memset(w, 0, sizeof(*w));
    return platform_semaphore_init(&w->wake);
}

u32 platform_dir_watch_set(PlatformDirWatch* w, Arena* scratch, const String* dirs, u32 count) {
    (void)scratch;
    (void)dirs;
    (void)count;
    w->count = 0;
    return 0;
}

b32 platform_dir_watch_wait(PlatformDirWatch* w, Arena* scratch, PlatformDirChangeFn fn, void* user, u32 timeout_ms) {
    (void)scratch;
    (void)fn;
    (void)user;
    if (timeout_ms == PLATFORM_WAIT_FOREVER) platform_semaphore_wait(&w->wake);
    else platform_semaphore_wait_ms(&w->wake, timeout_ms);
    return 0;
}

void platform_dir_watch_wake(PlatformDirWatch* w) {
    platform_semaphore_signal(&w->wake, 1);
}

void platform_dir_watch_destroy(PlatformDirWatch* w) {
    platform_semaphore_destroy(&w->wake);
}
