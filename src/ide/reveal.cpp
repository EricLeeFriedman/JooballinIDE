// reveal.cpp - Open Containing Folder in File Explorer or in a terminal.
#include "ide/reveal.h"

b32 reveal_path_usable(String path) {
    if (path.len < 3 || path.len >= REVEAL_PATH_CAPACITY) return 0;
    for (u32 i = 0; i < path.len; ++i) {
        u8 c = (u8)path.data[i];
        if (c < 0x20 || c == 0x7F || c == '"') return 0;
    }
    // "C:\..." or "\\server\share\...".
    b32 drive = path.data[1] == ':' && (path.data[2] == '\\' || path.data[2] == '/');
    b32 unc = (path.data[0] == '\\' || path.data[0] == '/') && (path.data[1] == '\\' || path.data[1] == '/');
    return drive || unc;
}

static b32 reveal_append(char* line, u32* length, u32 capacity, String text) {
    if ((u64)*length + text.len >= capacity) return 0;
    memcpy(line + *length, text.data, text.len);
    *length += text.len;
    line[*length] = 0;
    return 1;
}

b32 reveal_command(u32 kind, u32 attempt, String path, char* line, u32* length, u32 capacity, String* working_dir,
                   u32* process_flags) {
    *length = 0;
    *process_flags = 0;
    *working_dir = str_make(path.data, 0);
    if (capacity) line[0] = 0;
    if (!capacity || !reveal_path_usable(path)) return 0;
    b32 ok = 0;
    if (kind == REVEAL_EXPLORER && attempt == 0) {
        // Explorer reads /select's argument itself: the path in quotes, as is,
        // except that it only knows backslashes.
        u32 start = 0;
        ok = reveal_append(line, length, capacity, STR("explorer.exe /select,\""));
        start = *length;
        ok = ok && reveal_append(line, length, capacity, path) && reveal_append(line, length, capacity, STR("\""));
        for (u32 i = start; ok && i < *length; ++i) {
            if (line[i] == '/') line[i] = '\\';
        }
        *process_flags = PLATFORM_PROCESS_GUI;
    } else if (kind == REVEAL_TERMINAL && attempt < 2) {
        // The folder is the working directory, so no quoting rules apply to it.
        String folder = path_directory(path);
        if (folder.len == 0) return 0;
        *working_dir = folder;
        ok = reveal_append(line, length, capacity, attempt == 0 ? STR("wt.exe -d .") : STR("cmd.exe"));
        // Windows Terminal is a windowed program; cmd.exe needs a console of its own.
        *process_flags = attempt == 0 ? (u32)PLATFORM_PROCESS_GUI : 0u;
    }
    if (!ok) {
        *length = 0;
        *working_dir = str_make(path.data, 0);
        *process_flags = 0;
        line[0] = 0;
    }
    return ok;
}

static void revealer_lock(Revealer* r) {
    while (atomic_cas_u32(&r->lock, 0, 1) != 0) cpu_relax();
}

static void revealer_unlock(Revealer* r) {
    atomic_store_u32(&r->lock, 0);
}

static void revealer_thread(void* data) {
    Revealer* r = (Revealer*)data;
    for (;;) {
        platform_semaphore_wait(&r->wake);
        if (atomic_load_u32(&r->quit)) break;
        revealer_lock(r);
        u32 request = r->posted;
        u32 kind = r->request_kind;
        u32 path_length = r->request_length;
        b32 fresh = request != r->taken;
        r->taken = request;
        memcpy(r->path, r->request, path_length);
        revealer_unlock(r);
        if (!fresh) continue;
        String path = str_make(r->path, path_length);
        b32 started = 0;
        u32 length = 0;
        u32 flags = 0;
        String dir;
        memset(&dir, 0, sizeof(dir));
        for (u32 attempt = 0; !started && reveal_command(kind, attempt, path, r->line, &length,
                                                         sizeof(r->line), &dir, &flags); ++attempt) {
            ArenaMark mark = arena_mark(&r->scratch);
            PlatformProcess process;
            memset(&process, 0, sizeof(process));
            started = platform_process_start(&process, &r->scratch, str_make(r->line, length), dir, flags);
            // The folder's window is the user's now; nothing waits for it.
            if (started) platform_process_close(&process);
            arena_restore(mark);
        }
        if (started) continue;
        revealer_lock(r);
        r->failed = request;
        r->failed_kind = kind;
        revealer_unlock(r);
        if (r->notify) r->notify(r->user);
    }
}

b32 revealer_init(Revealer* r, void (*notify)(void* user), void* user) {
    memset(r, 0, sizeof(*r));
    r->notify = notify;
    r->user = user;
    arena_init(&r->scratch, r->scratch_block, sizeof(r->scratch_block), "reveal");
    if (!platform_semaphore_init(&r->wake)) return 0;
    if (!platform_thread_start(&r->thread, revealer_thread, r)) {
        platform_semaphore_destroy(&r->wake);
        return 0;
    }
    r->started = 1;
    return 1;
}

void revealer_shutdown(Revealer* r) {
    if (!r->started) return;
    atomic_store_u32(&r->quit, 1);
    platform_semaphore_signal(&r->wake, 1);
    platform_thread_join(&r->thread);
    platform_semaphore_destroy(&r->wake);
    r->started = 0;
}

b32 revealer_post(Revealer* r, u32 kind, String path) {
    if (!r->started || kind >= REVEAL_KIND_COUNT || !reveal_path_usable(path)) return 0;
    revealer_lock(r);
    memcpy(r->request, path.data, path.len);
    r->request_length = path.len;
    r->request_kind = kind;
    if (!++r->posted) ++r->posted;   // 0 means "none taken yet"
    revealer_unlock(r);
    platform_semaphore_signal(&r->wake, 1);
    return 1;
}

b32 revealer_take_failure(Revealer* r, u32* kind) {
    *kind = REVEAL_EXPLORER;
    if (!r->started) return 0;
    revealer_lock(r);
    b32 failed = r->failed != 0;
    if (failed) *kind = r->failed_kind;
    r->failed = 0;
    revealer_unlock(r);
    return failed;
}
