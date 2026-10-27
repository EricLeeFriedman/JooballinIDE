// debugger.cpp - finding raddbg, its command line and driving it over its
// IPC port (see debugger.h).
#include "debugger.h"

#include <stdio.h>

String debugger_executable_name(void) {
#if defined(_WIN32)
    return STR("raddbg.exe");
#else
    return STR("raddbg");
#endif
}

// `dir`\raddbg.exe when it exists.
static b32 debugger_try_dir(Arena* arena, Arena* scratch, String dir, String* out) {
    dir = str_trim(dir);
    if (dir.len >= 2 && dir.data[0] == '"' && dir.data[dir.len - 1] == '"') dir = str_make(dir.data + 1, dir.len - 2);
    while (dir.len > 1 && char_is_sep(dir.data[dir.len - 1])) --dir.len;
    if (dir.len == 0) return 0;
    ArenaMark mark = arena_mark(scratch);
    String path = str_concat3(scratch, dir, STR(PATH_SEP_STR), debugger_executable_name());
    b32 found = platform_file_exists(scratch, path);
    if (found) {
        String absolute = platform_absolute_path(arena, scratch, path);
        found = absolute.len != 0;
        if (found) *out = absolute;
    }
    if (!found) arena_restore(mark);
    return found;
}

b32 debugger_find(Arena* arena, Arena* scratch, String exe_dir, String path_list, String* out) {
    if (debugger_try_dir(arena, scratch, exe_dir, out)) return 1;
#if defined(_WIN32)
    const char separator = ';';
#else
    const char separator = ':';
#endif
    String dir;
    while (str_next_token(&path_list, separator, &dir)) {
        if (debugger_try_dir(arena, scratch, dir, out)) return 1;
    }
    return 0;
}

b32 debugger_command_line(char* line, u32* length, u32 capacity, String debugger, String program, String arguments) {
    u32 n = 0;
    if ((u64)debugger.len + 1 > capacity) return 0;
    memcpy(line, debugger.data, debugger.len);
    n = debugger.len;
    line[n] = 0;
    if (!platform_append_argument(line, &n, capacity, STR("--auto_run"))) return 0;
    if (!platform_append_argument(line, &n, capacity, program)) return 0;
    if (arguments.len) {
        if ((u64)n + 1 + arguments.len + 1 > capacity) return 0;
        line[n++] = ' ';
        memcpy(line + n, arguments.data, arguments.len);
        n += arguments.len;
        line[n] = 0;
    }
    *length = n;
    return 1;
}

static void debugger_put_u32(char* out, u32 v) {
    for (u32 i = 0; i < 4; ++i) out[i] = (char)(u8)(v >> (8 * i));
}

static void debugger_put_u64(char* out, u64 v) {
    for (u32 i = 0; i < 8; ++i) out[i] = (char)(u8)(v >> (8 * i));
}

u32 debugger_location_packet(char* out, u32 capacity, String path, u32 line, u32 column) {
    if (path.len == 0) return 0;
    for (u32 i = 0; i < path.len; ++i) {
        char c = path.data[i];
        if (c == ';' || c == '\n' || c == '\r' || c == 0) return 0;
        if (c == ' ' && i + 1 < path.len && path.data[i + 1] == ' ') return 0;
    }
    if (path.data[0] == ' ' || path.data[path.len - 1] == ' ') return 0;
    if (capacity <= DEBUGGER_IPC_HEADER) return 0;
    char* text = out + DEBUGGER_IPC_HEADER;
    u32 room = capacity - DEBUGGER_IPC_HEADER;
    int n = snprintf(text, room, "find_code_location %.*s:%u:%u", (int)path.len, path.data, line ? line : 1u,
                     column ? column : 1u);
    if (n <= 0 || (u32)n >= room) return 0;
    debugger_put_u32(out, DEBUGGER_IPC_MAGIC);
    debugger_put_u64(out + 4, (u64)n);
    return DEBUGGER_IPC_HEADER + (u32)n;
}

b32 debugger_packet_header(const char* data, u32 length, u64* size) {
    if (length < DEBUGGER_IPC_HEADER) return 0;
    u32 magic = 0;
    u64 n = 0;
    for (u32 i = 0; i < 4; ++i) magic |= (u32)(u8)data[i] << (8 * i);
    for (u32 i = 0; i < 8; ++i) n |= (u64)(u8)data[4 + i] << (8 * i);
    if (magic != DEBUGGER_IPC_MAGIC) return 0;
    *size = n;
    return 1;
}

// ---------------------------------------------------------------------------
// The sending thread.

static void sync_lock(DebuggerSync* s) {
    while (atomic_cas_u32(&s->lock, 0, 1) != 0) cpu_relax();
}

static void sync_unlock(DebuggerSync* s) {
    atomic_store_u32(&s->lock, 0);
}

// Sends one packet and waits (briefly) for raddbg's answer, so the next
// location goes out after raddbg handled this one. Returns 0 when no
// debugger took it.
static b32 sync_deliver(DebuggerSync* s, u32 size) {
    PlatformSocket socket;
    if (!platform_socket_connect_local(&socket, s->port, 1000)) return 0;
    b32 ok = platform_socket_send(&socket, s->packet, size);
    if (ok) {
        // raddbg answers once its next frame ran the command.
        const u32 capacity = (u32)sizeof(s->reply);
        u32 got = 0;
        u64 start = platform_ticks();
        while (got < capacity && platform_ticks_to_ms(platform_ticks() - start) < 2000.0) {
            b32 closed = 0;
            got += platform_socket_receive(&socket, s->reply + got, capacity - got, 50, &closed);
            u64 expected = 0;
            if (debugger_packet_header(s->reply, got, &expected) &&
                got - DEBUGGER_IPC_HEADER >= MIN(expected, (u64)(capacity - DEBUGGER_IPC_HEADER))) {
                break;
            }
            if (closed || atomic_load_u32(&s->quit)) break;
        }
    }
    platform_socket_close(&socket);
    return ok;
}

static void sync_thread(void* data) {
    DebuggerSync* s = (DebuggerSync*)data;
    u32 taken = 0;
    for (;;) {
        platform_semaphore_wait(&s->wake);
        if (atomic_load_u32(&s->quit)) break;
        for (;;) {
            sync_lock(s);
            u32 posted = atomic_load_u32(&s->posted);
            b32 enabled = atomic_load_u32(&s->enabled) != 0;
            u32 size = 0;
            if (posted != taken && enabled) {
                size = debugger_location_packet(s->packet, sizeof(s->packet), str_make(s->path, s->path_length),
                                                s->line, s->column);
            }
            taken = posted;
            sync_unlock(s);
            if (!size) break;
            // raddbg listens a moment after it starts: retry for a while
            // unless a newer location or the end of the session comes first.
            for (u32 attempt = 0; attempt < 40; ++attempt) {
                if (sync_deliver(s, size)) {
                    atomic_store_u32(&s->delivered, taken);
                    break;
                }
                atomic_add_u32(&s->failures, 1);
                platform_sleep_ms(250);
                if (atomic_load_u32(&s->quit) || !atomic_load_u32(&s->enabled) || atomic_load_u32(&s->posted) != taken) {
                    break;
                }
            }
            if (atomic_load_u32(&s->quit)) return;
        }
    }
}

b32 debugger_sync_init(DebuggerSync* s, u16 port) {
    memset(s, 0, sizeof(*s));
    s->port = port;
    if (!platform_semaphore_init(&s->wake)) return 0;
    if (!platform_thread_start(&s->thread, sync_thread, s)) {
        platform_semaphore_destroy(&s->wake);
        return 0;
    }
    s->started = 1;
    return 1;
}

void debugger_sync_shutdown(DebuggerSync* s) {
    if (!s->started) return;
    atomic_store_u32(&s->quit, 1);
    platform_semaphore_signal(&s->wake, 1);
    platform_thread_join(&s->thread);
    platform_semaphore_destroy(&s->wake);
    s->started = 0;
}

void debugger_sync_enable(DebuggerSync* s, b32 enabled) {
    sync_lock(s);
    if (enabled && !atomic_load_u32(&s->enabled)) s->path_length = 0;   // a new session sends again
    atomic_store_u32(&s->enabled, enabled ? 1u : 0u);
    sync_unlock(s);
}

b32 debugger_sync_post(DebuggerSync* s, String path, u32 line, u32 column) {
    if (!s->started || path.len == 0 || path.len > DEBUGGER_PATH_CAPACITY) return 0;
    sync_lock(s);
    b32 post = atomic_load_u32(&s->enabled) &&
               (str_make(s->path, s->path_length) != path || s->line != line || s->column != column);
    if (post) {
        memcpy(s->path, path.data, path.len);
        s->path_length = path.len;
        s->line = line;
        s->column = column;
        atomic_add_u32(&s->posted, 1);
    }
    sync_unlock(s);
    if (post) platform_semaphore_signal(&s->wake, 1);
    return post;
}
