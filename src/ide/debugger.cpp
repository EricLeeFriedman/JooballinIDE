// debugger.cpp - finding raddbg, its command line and driving the running
// raddbg with its text commands (see debugger.h).
#include "ide/debugger.h"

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

u32 debugger_location_text(char* out, u32 capacity, String verb, String path, u32 line, u32 column) {
    if (path.len == 0 || path.data[0] == ' ' || path.data[path.len - 1] == ' ') return 0;
    for (u32 i = 0; i < path.len; ++i) {
        char c = path.data[i];
        if (c == ';' || c == '\n' || c == '\r' || c == 0) return 0;
        if (c == ' ' && i + 1 < path.len && path.data[i + 1] == ' ') return 0;
    }
    int n = column ? snprintf(out, capacity, "%.*s %.*s:%u:%u", (int)verb.len, verb.data, (int)path.len, path.data,
                              line ? line : 1u, column)
                   : snprintf(out, capacity, "%.*s %.*s:%u", (int)verb.len, verb.data, (int)path.len, path.data,
                              line ? line : 1u);
    if (n <= 0 || (u32)n >= capacity) return 0;
    return (u32)n;
}

u32 debugger_packet(char* out, u32 capacity, String text) {
    if ((u64)DEBUGGER_IPC_HEADER + text.len > capacity) return 0;
    debugger_put_u32(out, DEBUGGER_IPC_MAGIC);
    debugger_put_u64(out + 4, (u64)text.len);
    memcpy(out + DEBUGGER_IPC_HEADER, text.data, text.len);
    return DEBUGGER_IPC_HEADER + text.len;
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

b32 debugger_ipc_command_line(char* line, u32* length, u32 capacity, String debugger, String text) {
    if ((u64)debugger.len + 1 > capacity) return 0;
    memcpy(line, debugger.data, debugger.len);
    u32 n = debugger.len;
    line[n] = 0;
    // The sender joins its arguments with spaces, so the text may be one.
    if (!platform_append_argument(line, &n, capacity, STR("--ipc")) ||
        !platform_append_argument(line, &n, capacity, text)) {
        return 0;
    }
    *length = n;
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

// Sends `size` bytes on the session's connection (connecting when there is
// none, see debugger.h) and reads raddbg's answer into s->reply (it answers
// once its next frame ran the command). Returns 0 when nothing listens or
// the connection closed before an answer; *reply_length is 0 when no answer
// came.
static b32 sync_exchange(DebuggerSync* s, const char* data, u32 size, u32* reply_length) {
    *reply_length = 0;
    b32 sent = 0;
    for (u32 attempt = 0; attempt < 2 && !sent; ++attempt) {
        if (!s->connection.open) {
            if (!platform_socket_connect_local(&s->connection, s->port, 1000)) return 0;
            atomic_add_u32(&s->connections, 1);
        }
        // Drops what is left of a late answer, and notices a raddbg that
        // went away (then connects again).
        b32 closed = 0;
        while (platform_socket_receive(&s->connection, s->reply, sizeof(s->reply), 0, &closed)) {}
        sent = !closed && platform_socket_send(&s->connection, data, size);
        if (!sent) platform_socket_close(&s->connection);
    }
    if (!sent) return 0;
    const u32 capacity = (u32)sizeof(s->reply);
    u32 got = 0;
    b32 closed = 0;
    u64 start = platform_ticks();
    while (got < capacity && platform_ticks_to_ms(platform_ticks() - start) < 2000.0) {
        u32 n = platform_socket_receive(&s->connection, s->reply + got, capacity - got, 50, &closed);
        got += n;
        u64 expected = 0;
        if (debugger_packet_header(s->reply, got, &expected)) {
            if (got - DEBUGGER_IPC_HEADER >= MIN(expected, (u64)(capacity - DEBUGGER_IPC_HEADER))) break;
        } else if (got >= DEBUGGER_IPC_HEADER || (got && n == 0)) {
            break;   // an unframed answer arrives in one piece
        }
        if (closed || atomic_load_u32(&s->quit)) break;
    }
    *reply_length = got;
    if (closed) platform_socket_close(&s->connection);
    return got != 0 || !closed;
}

// Runs `raddbg --ipc <text>` and waits for it (it gives up after 10 s).
static b32 sync_run_sender(DebuggerSync* s, String text) {
    u32 length = 0;
    if (!debugger_ipc_command_line(s->command, &length, sizeof(s->command), str_cstr(s->sender_debugger), text)) return 0;
    arena_reset(&s->scratch);
    PlatformProcess process;
    if (!platform_process_start(&process, &s->scratch, str_make(s->command, length), STR(""), PLATFORM_PROCESS_CAPTURE)) {
        return 0;
    }
    u64 start = platform_ticks();
    for (;;) {
        b32 finished = 0;
        platform_process_read(&process, s->reply, sizeof(s->reply), 50, &finished);
        if (finished) break;
        if (atomic_load_u32(&s->quit) || platform_ticks_to_ms(platform_ticks() - start) > 15000.0) {
            platform_process_kill(&process);
        }
    }
    platform_process_wait(&process, 0xFFFFFFFFu, 0);
    platform_process_close(&process);
    return 1;
}

// Delivers s->text (`length` bytes) the way this session's raddbg takes it.
// Returns 0 when no debugger took it (yet).
static b32 sync_deliver(DebuggerSync* s, u32 length, u64 session_start) {
    String text = str_make(s->text, length);
    u32 transport = atomic_load_u32(&s->transport);
    if (transport == DEBUGGER_TRANSPORT_SENDER) return sync_run_sender(s, text);
    u32 reply = 0;
    if (transport == DEBUGGER_TRANSPORT_FRAMED) {
        u32 size = debugger_packet(s->packet, sizeof(s->packet), text);
        return size && sync_exchange(s, s->packet, size, &reply);
    }
    if (!sync_exchange(s, s->text, length, &reply)) {
        // Nothing listens: raddbg is starting, or it is a version without
        // the port.
        if (transport == DEBUGGER_TRANSPORT_UNKNOWN &&
            platform_ticks_to_ms(platform_ticks() - session_start) >= (f64)s->sender_after_ms) {
            atomic_store_u32(&s->transport, DEBUGGER_TRANSPORT_SENDER);
            return sync_run_sender(s, text);
        }
        return 0;
    }
    u64 size = 0;
    if (!debugger_packet_header(s->reply, reply, &size)) {
        if (reply) atomic_store_u32(&s->transport, DEBUGGER_TRANSPORT_TEXT);
        return 1;
    }
    // A framed raddbg dropped the bare text: send it framed.
    atomic_store_u32(&s->transport, DEBUGGER_TRANSPORT_FRAMED);
    u32 framed = debugger_packet(s->packet, sizeof(s->packet), text);
    return framed && sync_exchange(s, s->packet, framed, &reply);
}

static void sync_thread(void* data) {
    DebuggerSync* s = (DebuggerSync*)data;
    u32 taken = 0;
    u32 session = 0;
    u64 session_start = platform_ticks();
    for (;;) {
        platform_semaphore_wait(&s->wake);
        if (atomic_load_u32(&s->quit)) break;
        for (;;) {
            // Toggles first, in order; then the newest location.
            sync_lock(s);
            b32 enabled = atomic_load_u32(&s->enabled) != 0;
            b32 hang_up = !enabled;
            if (atomic_load_u32(&s->session) != session) {
                session = atomic_load_u32(&s->session);
                session_start = platform_ticks();
                memcpy(s->sender_debugger, s->debugger, sizeof(s->debugger));
                hang_up = 1;
            }
            u32 length = 0;
            b32 toggle = 0;
            if (enabled && s->toggle_tail != s->toggle_head) {
                const DebuggerBreakpoint* b = &s->toggles[s->toggle_tail % DEBUGGER_QUEUE_CAPACITY];
                length = debugger_location_text(s->text, sizeof(s->text), STR("toggle_breakpoint"),
                                                str_make(b->path, b->path_length), b->line, 0);
                ++s->toggle_tail;
                toggle = 1;
            } else {
                u32 posted = atomic_load_u32(&s->posted);
                if (posted != taken && enabled) {
                    length = debugger_location_text(s->text, sizeof(s->text), STR("find_code_location"),
                                                    str_make(s->path, s->path_length), s->line, s->column);
                }
                taken = posted;
            }
            sync_unlock(s);
            // The session's connection ends with it.
            if (hang_up) platform_socket_close(&s->connection);
            if (!length) {
                if (toggle) continue;
                break;
            }
            // raddbg listens a moment after it starts: retry for a while
            // unless the session ends (or, for a location, a newer one
            // comes).
            for (u32 attempt = 0; attempt < 40; ++attempt) {
                if (sync_deliver(s, length, session_start)) {
                    if (toggle) atomic_add_u32(&s->toggles_delivered, 1);
                    else atomic_store_u32(&s->delivered, taken);
                    break;
                }
                atomic_add_u32(&s->failures, 1);
                platform_sleep_ms(250);
                if (atomic_load_u32(&s->quit) || !atomic_load_u32(&s->enabled) ||
                    atomic_load_u32(&s->session) != session) {
                    break;
                }
                if (!toggle && atomic_load_u32(&s->posted) != taken) break;
            }
            if (atomic_load_u32(&s->quit)) return;
        }
    }
}

b32 debugger_sync_init(DebuggerSync* s, u16 port) {
    memset(s, 0, sizeof(*s));
    s->port = port;
    s->sender_after_ms = 4000;
    arena_init(&s->scratch, s->scratch_block, sizeof(s->scratch_block), "debugger");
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
    platform_socket_close(&s->connection);
    platform_semaphore_destroy(&s->wake);
    s->started = 0;
}

void debugger_sync_enable(DebuggerSync* s, b32 enabled, String debugger) {
    sync_lock(s);
    if (enabled && !atomic_load_u32(&s->enabled)) {
        // A new session: it sends again, and finds out how anew.
        s->path_length = 0;
        s->toggle_tail = s->toggle_head;
        u32 n = MIN(debugger.len, (u32)sizeof(s->debugger) - 1);
        memcpy(s->debugger, debugger.data, n);
        s->debugger[n] = 0;
        atomic_store_u32(&s->transport, DEBUGGER_TRANSPORT_UNKNOWN);
        atomic_add_u32(&s->session, 1);
    }
    if (!enabled) s->toggle_tail = s->toggle_head;
    atomic_store_u32(&s->enabled, enabled ? 1u : 0u);
    sync_unlock(s);
    platform_semaphore_signal(&s->wake, 1);   // disabling hangs up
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

b32 debugger_sync_toggle_breakpoint(DebuggerSync* s, String path, u32 line) {
    char text[DEBUGGER_TEXT_CAPACITY];
    if (!s->started || path.len > DEBUGGER_PATH_CAPACITY ||
        !debugger_location_text(text, sizeof(text), STR("toggle_breakpoint"), path, line, 0)) {
        return 0;
    }
    sync_lock(s);
    b32 queued = atomic_load_u32(&s->enabled) && s->toggle_head - s->toggle_tail < DEBUGGER_QUEUE_CAPACITY;
    if (queued) {
        DebuggerBreakpoint* b = &s->toggles[s->toggle_head % DEBUGGER_QUEUE_CAPACITY];
        memcpy(b->path, path.data, path.len);
        b->path_length = path.len;
        b->line = line;
        ++s->toggle_head;
        atomic_add_u32(&s->toggles_posted, 1);
    }
    sync_unlock(s);
    if (queued) platform_semaphore_signal(&s->wake, 1);
    return queued;
}
