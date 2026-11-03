// session.cpp - the documents a solution had open (see session.h).
#include "ide/session.h"
#include "ide/workspace.h"
#include "base/text.h"

#include <string.h>

#define SESSION_HEADER "JooballinTabs 1"
#define SESSION_SCRATCH_BYTES KB(64)

String session_file_path(Arena* arena, String solution) {
    String dir = path_directory(solution);
    String name = path_file_name(solution);
    if (!dir.len || !name.len) return str_make("", 0);
    String path = str_concat3(arena, dir, STR(PATH_SEP_STR ".jooballin" PATH_SEP_STR), name);
    return path.len ? str_concat(arena, path, STR(".tabs")) : path;
}

// ---------------------------------------------------------------------------
// The list's text.

static b32 session_append(char* out, u32 capacity, u32* length, String s) {
    if (s.len > capacity - *length) return 0;
    memcpy(out + *length, s.data, s.len);
    *length += s.len;
    return 1;
}

static b32 session_append_u32(char* out, u32 capacity, u32* length, u32 value) {
    char digits[10];
    u32 count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    char text[11];
    for (u32 i = 0; i < count; ++i) text[i] = digits[count - 1 - i];
    text[count] = ' ';
    return session_append(out, capacity, length, str_make(text, count + 1));
}

// A path that can be written on one line and read back as it was.
static b32 session_path_ok(String path) {
    if (!path.len || path.len >= SESSION_PATH_CAPACITY) return 0;
    for (u32 i = 0; i < path.len; ++i) {
        if ((u8)path.data[i] < 0x20) return 0;
    }
    return !char_is_space(path.data[0]) && !char_is_space(path.data[path.len - 1]);
}

u32 session_format(String solution, const SessionTabs* tabs, char* out, u32 capacity) {
    String dir = path_directory(solution);
    u32 length = 0;
    if (!session_append(out, capacity, &length, STR(SESSION_HEADER "\n"))) return 0;
    // The active tab's index among the tabs written.
    u32 active = INVALID_INDEX;
    u32 written = 0;
    u32 count = MIN(tabs->count, (u32)SESSION_MAX_TABS);
    for (u32 i = 0; i < count; ++i) {
        if (!session_path_ok(tabs->tabs[i].path)) continue;
        if (i == tabs->active) active = written;
        ++written;
    }
    if (active != INVALID_INDEX) {
        if (!session_append(out, capacity, &length, STR("active ")) ||
            !session_append_u32(out, capacity, &length, active)) {
            return 0;
        }
        out[length - 1] = '\n';
    }
    for (u32 i = 0; i < count; ++i) {
        const SessionTab* tab = &tabs->tabs[i];
        String path = tab->path;
        if (!session_path_ok(path)) continue;
        // Inside the solution's folder: relative, so the list survives the
        // folder being moved.
        if (dir.len && path.len > dir.len + 1 && char_is_sep(path.data[dir.len]) &&
            str_starts_with_nocase(path, dir)) {
            path = str_skip(path, dir.len + 1);
        }
        if (!session_append(out, capacity, &length, STR("tab ")) ||
            !session_append_u32(out, capacity, &length, tab->line) ||
            !session_append_u32(out, capacity, &length, tab->column) ||
            !session_append_u32(out, capacity, &length, tab->top) ||
            !session_append(out, capacity, &length, path) || !session_append(out, capacity, &length, STR("\n"))) {
            return 0;
        }
    }
    return length;
}

// The next number of `s` (digits only, then a space), or 0 when there is
// none or it overflows.
static b32 session_parse_u32(String* s, u32* out) {
    u64 value = 0;
    u32 i = 0;
    while (i < s->len && s->data[i] >= '0' && s->data[i] <= '9') {
        value = value * 10 + (u64)(s->data[i] - '0');
        if (value > 0xFFFFFFFFull) return 0;
        ++i;
    }
    if (i == 0 || i > 10) return 0;
    *out = (u32)value;
    *s = str_skip(*s, i);
    // One space after it, unless it ends the line.
    if (s->len) {
        if (s->data[0] != ' ') return 0;
        *s = str_skip(*s, 1);
    }
    return 1;
}

b32 session_parse(Arena* arena, String solution, String text, SessionTabs* out) {
    out->count = 0;
    out->active = INVALID_INDEX;
    if (!text_valid_utf8((const u8*)text.data, text.len)) return 0;
    String dir = path_directory(solution);
    String rest = text;
    String line;
    if (!str_next_token(&rest, '\n', &line)) return 0;
    if (line.len && line.data[line.len - 1] == '\r') line.len--;
    if (line != STR(SESSION_HEADER)) return 0;
    u32 active = INVALID_INDEX;
    while (str_next_token(&rest, '\n', &line)) {
        if (line.len && line.data[line.len - 1] == '\r') line.len--;
        if (str_starts_with(line, STR("active "))) {
            String s = str_skip(line, 7);
            u32 value = 0;
            if (session_parse_u32(&s, &value) && !s.len) active = value;
            continue;
        }
        if (!str_starts_with(line, STR("tab "))) continue;   // unknown or damaged: skipped
        if (out->count == SESSION_MAX_TABS) continue;        // full: the rest are dropped
        String s = str_skip(line, 4);
        SessionTab tab;
        memset(&tab, 0, sizeof(tab));
        if (!session_parse_u32(&s, &tab.line) || !session_parse_u32(&s, &tab.column) ||
            !session_parse_u32(&s, &tab.top) || !session_path_ok(s)) {
            continue;
        }
        if (path_is_absolute(s)) {
            tab.path = s;
        } else {
            if (!dir.len) continue;
            tab.path = path_join_normalize(arena, dir, s, PATH_SEP);
            if (!tab.path.len || tab.path.len >= SESSION_PATH_CAPACITY) continue;
        }
        out->tabs[out->count++] = tab;
    }
    // `active` counts the tab lines written, which are the ones read back
    // unless the file was damaged; then it is only a hint.
    out->active = active < out->count ? active : INVALID_INDEX;
    return 1;
}

// ---------------------------------------------------------------------------
// The thread.

static void session_lock(SessionWorker* w) {
    while (atomic_cas_u32(&w->lock, 0, 1) != 0) cpu_relax();
}

static void session_unlock(SessionWorker* w) {
    atomic_store_u32(&w->lock, 0);
}

// Writes (or, for an empty list, deletes) the list of a save's solution: to
// a temporary file first, which then replaces the list, so a failure never
// leaves half a list.
static void session_write(SessionWorker* w, const SessionSave* save) {
    Arena* scratch = &w->scratch;
    ArenaMark mark = arena_mark(scratch);
    String solution = str_make(save->solution, save->solution_len);
    String path = session_file_path(scratch, solution);
    if (path.len) {
        if (!save->len) {
            platform_delete_file(scratch, path);
        } else {
            String saving = str_concat(scratch, path, STR(".jooballin-save"));
            PlatformFile file;
            memset(&file, 0, sizeof(file));
            b32 ok = saving.len && platform_create_directory(scratch, path_directory(path), 1) &&
                     platform_file_create(scratch, saving, &file);
            if (ok) {
                ok = platform_file_write(&file, save->text, save->len);
                platform_file_close(&file);
                ok = ok && platform_replace_file(scratch, saving, path);
                if (!ok) platform_delete_file(scratch, saving);
            }
        }
    }
    arena_restore(mark);
}

// Reads the list of the solution in thread_solution into `list`.
static void session_read_list(SessionWorker* w) {
    arena_reset(&w->list_arena);
    w->list.count = 0;
    w->list.active = INVALID_INDEX;
    Arena* scratch = &w->scratch;
    ArenaMark mark = arena_mark(scratch);
    String solution = str_make(w->thread_solution, w->thread_solution_len);
    String path = session_file_path(scratch, solution);
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    String text = str_make("", 0);
    // A list larger than any written is not one.
    b32 ok = path.len && platform_file_info(scratch, path, &info) && info.size <= SESSION_TEXT_CAPACITY &&
             platform_read_file(&w->list_arena, scratch, path, &text);
    arena_restore(mark);
    if (!ok) return;
    // The paths are copied: the solution's name in thread_solution changes
    // with the next restore, the list's text does not.
    char* copy = (char*)arena_push(&w->list_arena, (u64)solution.len + 1, 1);
    if (!copy) return;
    memcpy(copy, solution.data, solution.len);
    session_parse(&w->list_arena, str_make(copy, solution.len), text, &w->list);
}

// Reads the next tab of `list` that can be opened into the ready fields
// (only while `ready` is 0). Returns 0 when none is left.
static b32 session_read_tab(SessionWorker* w, b32* active) {
    while (w->cursor < w->list.count) {
        u32 index = w->cursor++;
        const SessionTab* tab = &w->list.tabs[index];
        // The same file twice is opened once.
        b32 seen = 0;
        for (u32 i = 0; i < index && !seen; ++i) seen = path_eq(w->list.tabs[i].path, tab->path);
        if (seen || tab->path.len >= SESSION_PATH_CAPACITY) continue;
        arena_reset(&w->text_arena);
        String text;
        const char* error = 0;
        if (!workspace_read_text(&w->text_arena, &w->scratch, tab->path, w->max_file_bytes, &text, &error)) continue;
        memcpy(w->ready_path, tab->path.data, tab->path.len);
        w->ready_path[tab->path.len] = 0;
        w->ready_tab = *tab;
        w->ready_tab.path = str_make(w->ready_path, tab->path.len);
        w->ready_text = text;
        *active = index == w->list.active;
        return 1;
    }
    return 0;
}

static void session_thread(void* data) {
    SessionWorker* w = (SessionWorker*)data;
    for (;;) {
        platform_semaphore_wait(&w->wake);
        // Everything posted until now, one step at a time: saves first, so a
        // list saved before a restore of the same solution is the one read.
        while (!atomic_load_u32(&w->quit)) {
            session_lock(w);
            // The pending save's slot becomes the thread's until written; the
            // UI fills the other slots meanwhile.
            u32 slot = w->save_pending;
            u32 save_number = w->save_pending_number;
            b32 save = slot != INVALID_INDEX;
            if (save) {
                w->save_writing = slot;
                w->save_pending = INVALID_INDEX;
            }
            u32 request = w->posted;
            b32 fresh = request && request != w->restoring;
            // A cancel leaves a number with no solution: nothing to restore.
            b32 step = request && w->restore_solution_len && !w->ready && (fresh || !w->restore_ended);
            if (step && fresh && !save) {
                memcpy(w->thread_solution, w->restore_solution, w->restore_solution_len);
                w->thread_solution_len = w->restore_solution_len;
            }
            session_unlock(w);
            if (save) {
                session_write(w, &w->saves[slot]);
                session_lock(w);
                w->save_writing = INVALID_INDEX;
                w->saves_written = save_number;
                session_unlock(w);
                if (w->notify) w->notify(w->user);
                continue;   // the restore, if any, on the next step
            }
            if (!step) break;
            if (fresh) {
                w->restoring = request;
                w->restore_ended = 0;
                w->cursor = 0;
                session_read_list(w);
            }
            b32 active = 0;
            b32 found = session_read_tab(w, &active);
            session_lock(w);
            // A newer restore (or a cancel) made this one's tabs useless.
            b32 newest = w->posted == request && !w->ready;
            if (newest) {
                w->ready = 1;
                w->ready_request = request;
                w->ready_done = !found;
                w->ready_active = active;
            }
            session_unlock(w);
            if (newest && !found) w->restore_ended = 1;
            if (newest && w->notify) w->notify(w->user);
        }
        if (atomic_load_u32(&w->quit)) break;
    }
}

// ---------------------------------------------------------------------------
// The UI's side.

// The list's text, the solution's path and the paths made absolute (each
// at most a folder and a relative path long).
#define SESSION_LIST_BYTES \
    ((u64)SESSION_TEXT_CAPACITY + (u64)SESSION_PATH_CAPACITY + 2ull * SESSION_MAX_TABS * (SESSION_PATH_CAPACITY + 2) + KB(1))

u64 session_worker_memory_required(u64 max_file_bytes) {
    // Each block is aligned to 16 bytes at most.
    return (3ull + SESSION_SAVE_SLOTS) * SESSION_PATH_CAPACITY + (u64)SESSION_SAVE_SLOTS * SESSION_TEXT_CAPACITY +
           SESSION_LIST_BYTES + max_file_bytes + KB(64) + SESSION_SCRATCH_BYTES + 16 * 16;
}

b32 session_worker_init(SessionWorker* w, Arena* arena, u64 max_file_bytes, void (*notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    w->notify = notify;
    w->user = user;
    w->max_file_bytes = max_file_bytes;
    w->save_pending = INVALID_INDEX;
    w->save_writing = INVALID_INDEX;
    b32 saves = 1;
    for (u32 i = 0; i < SESSION_SAVE_SLOTS; ++i) {
        w->saves[i].solution = (char*)arena_push(arena, SESSION_PATH_CAPACITY, 1);
        w->saves[i].text = (char*)arena_push(arena, SESSION_TEXT_CAPACITY, 1);
        saves = saves && w->saves[i].solution && w->saves[i].text;
    }
    w->restore_solution = (char*)arena_push(arena, SESSION_PATH_CAPACITY, 1);
    w->ready_path = (char*)arena_push(arena, SESSION_PATH_CAPACITY, 1);
    w->thread_solution = (char*)arena_push(arena, SESSION_PATH_CAPACITY, 1);
    u64 list_bytes = SESSION_LIST_BYTES;
    void* list = arena_push(arena, list_bytes, 16);
    u64 text_bytes = max_file_bytes + KB(64);
    void* text = arena_push(arena, text_bytes, 16);
    void* scratch = arena_push(arena, SESSION_SCRATCH_BYTES, 16);
    if (!saves || !w->restore_solution || !w->ready_path || !w->thread_solution || !list || !text || !scratch) {
        return 0;
    }
    arena_init(&w->list_arena, list, list_bytes, "session list");
    arena_init(&w->text_arena, text, text_bytes, "session text");
    arena_init(&w->scratch, scratch, SESSION_SCRATCH_BYTES, "session scratch");
    if (!platform_semaphore_init(&w->wake)) return 0;
    if (!platform_thread_start(&w->thread, session_thread, w)) {
        platform_semaphore_destroy(&w->wake);
        return 0;
    }
    w->started = 1;
    return 1;
}

void session_worker_shutdown(SessionWorker* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->started = 0;
}

u32 session_worker_save(SessionWorker* w, String solution, String text) {
    if (!w->started || !solution.len || solution.len >= SESSION_PATH_CAPACITY || text.len > SESSION_TEXT_CAPACITY) {
        return 0;
    }
    // A slot neither waiting nor being written is filled outside the lock:
    // only this thread posts, and the session thread only ever moves the
    // pending slot to writing, so the slot chosen stays free until posted.
    session_lock(w);
    u32 pending = w->save_pending;
    u32 writing = w->save_writing;
    session_unlock(w);
    u32 slot = 0;
    while (slot == pending || slot == writing) ++slot;
    SessionSave* s = &w->saves[slot];
    memcpy(s->solution, solution.data, solution.len);
    s->solution_len = solution.len;
    memcpy(s->text, text.data, text.len);
    s->len = text.len;
    u32 save = ++w->saves_posted;
    if (!save) save = ++w->saves_posted;   // 0 means "not posted"
    session_lock(w);
    w->save_pending = slot;   // replaces a save not yet taken
    w->save_pending_number = save;
    session_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return save;
}

b32 session_worker_saved(SessionWorker* w, u32 save) {
    if (!w->started || !save) return 1;
    session_lock(w);
    // A save replaced before it was written counts as dealt with once the
    // newer one is.
    b32 done = w->save_pending == INVALID_INDEX && (u32)(w->saves_written - save) < 0x80000000u;
    session_unlock(w);
    return done;
}

u32 session_worker_restore(SessionWorker* w, String solution) {
    if (!w->started || !solution.len || solution.len >= SESSION_PATH_CAPACITY) return 0;
    session_lock(w);
    memcpy(w->restore_solution, solution.data, solution.len);
    w->restore_solution_len = solution.len;
    u32 request = ++w->posted;
    if (!request) request = ++w->posted;
    w->ready = 0;
    session_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return request;
}

void session_worker_cancel(SessionWorker* w) {
    if (!w->started) return;
    session_lock(w);
    // A number no take asks for: the restore in flight stops.
    if (++w->posted == 0) ++w->posted;
    w->restore_solution_len = 0;
    w->ready = 0;
    session_unlock(w);
}

u32 session_worker_take(SessionWorker* w, u32 request, SessionTab* tab, String* text, b32* active) {
    if (!w->started || !request) return SESSION_WAIT;
    session_lock(w);
    u32 result = SESSION_WAIT;
    if (w->posted == request && w->ready && w->ready_request == request) {
        result = w->ready_done ? SESSION_DONE : SESSION_TAB;
        if (result == SESSION_TAB) {
            *tab = w->ready_tab;
            *text = w->ready_text;
            *active = w->ready_active;
        }
    }
    session_unlock(w);
    return result;
}

void session_worker_next(SessionWorker* w) {
    if (!w->started) return;
    session_lock(w);
    b32 wake = w->ready && !w->ready_done;
    if (wake) w->ready = 0;
    session_unlock(w);
    if (wake) platform_semaphore_signal(&w->wake, 1);
}
