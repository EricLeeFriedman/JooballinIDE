// jumplist.cpp - the recent solutions in the taskbar's Jump List.
#include "ide/jumplist.h"

b32 jump_list_path_usable(String path) {
    if (path.len < 3 || path.len > JUMP_LIST_PATH_MAX) return 0;
    for (u32 i = 0; i < path.len; ++i) {
        u8 c = (u8)path.data[i];
        if (c < 0x20 || c == 0x7F || c == '"') return 0;
    }
    // "C:\..." or "\\server\share\...".
    b32 drive = path.data[1] == ':' && (path.data[2] == '\\' || path.data[2] == '/');
    b32 unc = (path.data[0] == '\\' || path.data[0] == '/') && (path.data[1] == '\\' || path.data[1] == '/');
    return drive || unc;
}

b32 jump_list_next_line(String text, u32* offset, String* line) {
    *line = str_make(text.data, 0);
    while (*offset < text.len) {
        u32 start = *offset;
        u32 end = str_find_char(text, '\n', start);
        if (end == INVALID_INDEX) {
            *offset = text.len;
            return 0;
        }
        *offset = end + 1;
        u32 stop = end;
        if (stop > start && text.data[stop - 1] == '\r') --stop;
        if (stop == start) continue;
        *line = str_make(text.data + start, stop - start);
        return 1;
    }
    return 0;
}

b32 jump_list_has_line(String text, String line) {
    u32 offset = 0;
    String next;
    while (jump_list_next_line(text, &offset, &next)) {
        if (next == line) return 1;
    }
    return 0;
}

u32 jump_list_format(const String* paths, u32 count, char* out, u32 capacity) {
    u32 length = 0;
    u32 listed = 0;
    for (u32 i = 0; i < count && listed < JUMP_LIST_MAX_ITEMS; ++i) {
        String path = paths[i];
        if (!jump_list_path_usable(path) || jump_list_has_line(str_make(out, length), path)) continue;
        if ((u64)length + path.len + 1 > capacity) break;
        memcpy(out + length, path.data, path.len);
        length += path.len;
        out[length++] = '\n';
        ++listed;
    }
    return length;
}

u32 jump_list_apply_removed(RecentList* list, String removed, String keep, b32* kept) {
    *kept = 0;
    u32 count = 0;
    u32 offset = 0;
    String line;
    while (jump_list_next_line(removed, &offset, &line)) {
        if (!jump_list_path_usable(line)) continue;
        for (u32 i = 0; i < list->count; ++i) {
            if (recent_get(list, i) != line) continue;
            if (keep.len && line == keep) {
                *kept = 1;
            } else {
                recent_remove(list, i);
                ++count;
            }
            break;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// The worker.

static void jump_list_lock(JumpListWorker* w) {
    while (atomic_cas_u32(&w->lock, 0, 1) != 0) cpu_relax();
}

static void jump_list_unlock(JumpListWorker* w) {
    atomic_store_u32(&w->lock, 0);
}

// Runs the helper with w->input. Returns the length of its output when it
// finished with exit code 0, else 0.
static u32 jump_list_run(JumpListWorker* w, u32 input_length) {
    ArenaMark mark = arena_mark(&w->scratch);
    u32 flags = PLATFORM_PROCESS_CAPTURE | PLATFORM_PROCESS_INPUT;
    b32 started = platform_process_start(&w->process, &w->scratch, str_make(w->command, w->command_length),
                                         str_make("", 0), flags);
    arena_restore(mark);
    if (!started) return 0;
    atomic_store_u32(&w->process_live, 1);
    b32 written = input_length == 0 || platform_process_write(&w->process, w->input, input_length);
    platform_process_close_input(&w->process);
    u64 start = platform_ticks();
    u32 length = 0;
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        u32 got = platform_process_read(&w->process, buffer, sizeof(buffer), 100, &finished);
        if (got) {
            // What does not fit is dropped; the whole lines before it count.
            u32 n = MIN(got, (u32)sizeof(w->output) - length);
            memcpy(w->output + length, buffer, n);
            length += n;
        }
        if (finished) break;
        if (atomic_load_u32(&w->quit) || platform_ticks_to_ms(platform_ticks() - start) > JUMP_LIST_TIMEOUT_MS) {
            platform_process_kill(&w->process);
        }
    }
    s32 code = 1;
    b32 exited = platform_process_wait(&w->process, 0xFFFFFFFFu, &code);
    platform_process_close(&w->process);
    atomic_store_u32(&w->process_live, 0);
    // A helper that failed (or was ended) reports nothing.
    return written && exited && code == 0 ? length : 0;
}

static void jump_list_thread(void* data) {
    JumpListWorker* w = (JumpListWorker*)data;
    for (;;) {
        platform_semaphore_wait(&w->wake);
        if (atomic_load_u32(&w->quit)) break;
        jump_list_lock(w);
        u32 request = w->posted;
        b32 fresh = request != w->taken;
        w->taken = request;
        u32 input_length = w->request_length;
        memcpy(w->input, w->request, input_length);
        jump_list_unlock(w);
        if (!fresh) continue;
        u32 length = jump_list_run(w, input_length);
        String output = str_make(w->output, length);
        b32 added = 0;
        jump_list_lock(w);
        u32 offset = 0;
        String line;
        while (jump_list_next_line(output, &offset, &line)) {
            if (!jump_list_path_usable(line)) continue;
            String removed = str_make(w->removed, w->removed_length);
            if (jump_list_has_line(removed, line)) continue;
            // Full: the rest stays in the recent list (the Jump List still
            // leaves it out until it is written again).
            if ((u64)w->removed_length + line.len + 1 > sizeof(w->removed)) break;
            memcpy(w->removed + w->removed_length, line.data, line.len);
            w->removed_length += line.len;
            w->removed[w->removed_length++] = '\n';
            added = 1;
        }
        ++w->runs;
        jump_list_unlock(w);
        if (added && w->notify) w->notify(w->user);
    }
}

b32 jump_list_worker_init(JumpListWorker* w, String command_line, void (*notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    if (!command_line.len || command_line.len >= sizeof(w->command)) return 0;
    memcpy(w->command, command_line.data, command_line.len);
    w->command_length = command_line.len;
    w->notify = notify;
    w->user = user;
    arena_init(&w->scratch, w->scratch_block, sizeof(w->scratch_block), "jump list");
    if (!platform_semaphore_init(&w->wake)) return 0;
    if (!platform_thread_start(&w->thread, jump_list_thread, w)) {
        platform_semaphore_destroy(&w->wake);
        return 0;
    }
    w->started = 1;
    return 1;
}

void jump_list_worker_shutdown(JumpListWorker* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->started = 0;
}

b32 jump_list_worker_post(JumpListWorker* w, const String* paths, u32 count) {
    if (!w->started) return 0;
    jump_list_lock(w);
    w->request_length = jump_list_format(paths, count, w->request, sizeof(w->request));
    if (!++w->posted) ++w->posted;   // 0 means "none taken yet"
    jump_list_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return 1;
}

u32 jump_list_worker_take_removed(JumpListWorker* w, char* out, u32 capacity) {
    if (!w->started) return 0;
    jump_list_lock(w);
    String removed = str_make(w->removed, w->removed_length);
    u32 length = 0;
    u32 offset = 0;
    String line;
    while (jump_list_next_line(removed, &offset, &line)) {
        if ((u64)length + line.len + 1 > capacity) break;
        memcpy(out + length, line.data, line.len);
        length += line.len;
        out[length++] = '\n';
    }
    w->removed_length = 0;
    jump_list_unlock(w);
    return length;
}

u32 jump_list_worker_runs(JumpListWorker* w) {
    jump_list_lock(w);
    u32 runs = w->runs;
    jump_list_unlock(w);
    return runs;
}
