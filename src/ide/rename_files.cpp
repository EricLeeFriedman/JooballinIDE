// rename_files.cpp - the Rename job that rewrites files on disk.
#include "ide/rename_files.h"
#include "base/text.h"

static void renamer_lock(Renamer* r) {
    while (atomic_cas_u32(&r->lock, 0, 1) != 0) cpu_relax();
}

static void renamer_unlock(Renamer* r) {
    atomic_store_u32(&r->lock, 0);
}

u64 renamer_memory_required(void) {
    return (u64)RENAMER_PATH_BYTES + (u64)RENAMER_MAX_FILES * sizeof(u32) + (u64)RENAMER_FILE_BYTES + RENAMER_STAGE_BYTES +
           (u64)RENAMER_MAX_REFERENCES * sizeof(u32) + 5 * 64;
}

u32 renamer_rename_file(Renamer* r, String path, String from, String to, u32* references, b32* renamed) {
    *references = 0;
    *renamed = 0;
    if (!path.len || path.len >= RENAMER_PATH_CAPACITY) return RENAMER_FAILED_READ;
    ArenaMark mark = arena_mark(&r->scratch);
    PlatformFile file;
    PlatformFileInfo info;
    memset(&file, 0, sizeof(file));
    memset(&info, 0, sizeof(info));
    if (!platform_file_open_read(&r->scratch, path, &file, &info)) {
        arena_restore(mark);
        return RENAMER_FAILED_READ;
    }
    if (info.size > RENAMER_FILE_BYTES) {
        platform_file_close(&file);
        arena_restore(mark);
        return RENAMER_FAILED_TOO_LARGE;
    }
    u32 size = (u32)info.size;
    b32 read = size == 0 || platform_file_read(&file, r->text, size);
    platform_file_close(&file);
    if (!read) {
        arena_restore(mark);
        return RENAMER_FAILED_READ;
    }
    const u8* bytes = (const u8*)r->text;
    u32 start = size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
    b32 text = text_valid_utf8(bytes + start, size - start);
    for (u32 i = 0; text && i < size; ++i) {
        if (bytes[i] == 0) text = 0;
    }
    if (!text) {
        arena_restore(mark);
        return RENAMER_FAILED_TEXT;
    }
    SourceLanguage language = source_language_from_path(path);
    if (from.len > 1 && from.data[0] == '@') {
        ++from.data;
        --from.len;
    }
    String body = str_make(r->text + start, size - start);
    b32 truncated = 0;
    u32 count = symbols_find_identifier(body, language, from, r->offsets, RENAMER_MAX_REFERENCES, &truncated);
    if (truncated) {
        arena_restore(mark);
        return RENAMER_FAILED_TOO_MANY;
    }
    if (count == 0) {
        arena_restore(mark);
        return RENAMER_FAILED_NONE;
    }
    s64 renamed_size = (s64)size + ((s64)to.len - (s64)from.len) * (s64)count;
    if (renamed_size < 0 || renamed_size > (s64)RENAMER_FILE_BYTES) {
        arena_restore(mark);
        return RENAMER_FAILED_TOO_LARGE;
    }
    // The renamed text goes out through a small staging buffer: the mark as
    // it was, then each run of kept text and the new name in turn.
    String saving = str_concat(&r->scratch, path, STR(".jooballin-rename"));
    b32 ok = saving.len != 0 && platform_file_create(&r->scratch, saving, &file);
    if (ok) {
        u32 staged = 0;
        u32 at = 0;
        for (u32 i = 0; ok && i <= count; ++i) {
            u32 end = i < count ? start + r->offsets[i] : size;
            for (u32 part = 0; ok && part < 2; ++part) {
                const char* data = part == 0 ? r->text + at : to.data;
                u32 left = part == 0 ? end - at : (i < count ? to.len : 0);
                while (ok && left) {
                    if (staged == RENAMER_STAGE_BYTES) {
                        ok = platform_file_write(&file, r->stage, staged);
                        staged = 0;
                    }
                    u32 n = MIN(left, (u32)RENAMER_STAGE_BYTES - staged);
                    memcpy(r->stage + staged, data, n);
                    staged += n;
                    data += n;
                    left -= n;
                }
            }
            at = end + from.len;
        }
        if (ok && staged) ok = platform_file_write(&file, r->stage, staged);
        platform_file_close(&file);
        ok = ok && platform_replace_file(&r->scratch, saving, path);
        if (!ok) platform_delete_file(&r->scratch, saving);
    }
    arena_restore(mark);
    if (!ok) return RENAMER_FAILED_WRITE;
    *references = count;
    *renamed = 1;
    return RENAMER_FAILED_NONE;
}

static void renamer_run(Renamer* r) {
    String from = str_cstr(r->from);
    String to = str_cstr(r->to);
    for (u32 i = 0; i < r->path_count && !atomic_load_u32(&r->quit); ++i) {
        String path = str_cstr(r->paths + r->path_starts[i]);
        u32 references = 0;
        b32 renamed = 0;
        u32 failure = renamer_rename_file(r, path, from, to, &references, &renamed);
        renamer_lock(r);
        RenamerReport* rep = &r->report;
        ++rep->files_done;
        if (failure) {
            if (rep->files_failed++ == 0) {
                rep->failure = failure;
                u32 n = MIN(path.len, (u32)RENAMER_PATH_CAPACITY - 1);
                memcpy(rep->failed_path, path.data, n);
                rep->failed_path[n] = 0;
            }
        } else if (renamed) {
            ++rep->files_renamed;
            rep->references += references;
        } else {
            ++rep->files_unchanged;
        }
        renamer_unlock(r);
        if (r->notify) r->notify(r->user);
    }
    renamer_lock(r);
    r->report.running = 0;
    renamer_unlock(r);
    atomic_store_u32(&r->running, 0);
    if (r->notify) r->notify(r->user);
}

static void renamer_thread(void* data) {
    Renamer* r = (Renamer*)data;
    for (;;) {
        platform_semaphore_wait(&r->wake);
        if (atomic_load_u32(&r->quit)) break;
        if (atomic_load_u32(&r->running)) renamer_run(r);
    }
}

b32 renamer_init(Renamer* r, Arena* arena, void (*notify)(void* user), void* user) {
    memset(r, 0, sizeof(*r));
    r->notify = notify;
    r->user = user;
    arena_init(&r->scratch, r->scratch_block, sizeof(r->scratch_block), "rename");
    r->paths = (char*)arena_push(arena, RENAMER_PATH_BYTES, 64);
    r->path_starts = ARENA_PUSH_ARRAY_NOZERO(arena, u32, RENAMER_MAX_FILES);
    r->text = (char*)arena_push(arena, RENAMER_FILE_BYTES, 64);
    r->stage = (char*)arena_push(arena, RENAMER_STAGE_BYTES, 64);
    r->offsets = ARENA_PUSH_ARRAY_NOZERO(arena, u32, RENAMER_MAX_REFERENCES);
    if (!r->paths || !r->path_starts || !r->text || !r->stage || !r->offsets) return 0;
    if (!platform_semaphore_init(&r->wake)) return 0;
    if (!platform_thread_start(&r->thread, renamer_thread, r)) {
        platform_semaphore_destroy(&r->wake);
        return 0;
    }
    r->started = 1;
    return 1;
}

void renamer_shutdown(Renamer* r) {
    if (!r->started) return;
    atomic_store_u32(&r->quit, 1);
    platform_semaphore_signal(&r->wake, 1);
    platform_thread_join(&r->thread);
    platform_semaphore_destroy(&r->wake);
    r->started = 0;
}

static void renamer_copy_name(char* out, String name) {
    u32 n = MIN(name.len, (u32)RENAME_MAX_NAME);
    memcpy(out, name.data, n);
    out[n] = 0;
}

b32 renamer_begin(Renamer* r, String from, String to) {
    if (!r->started || atomic_load_u32(&r->running)) return 0;
    if (!from.len || from.len > RENAME_MAX_NAME || !to.len || to.len > RENAME_MAX_NAME) return 0;
    if (memchr(from.data, 0, from.len) || memchr(to.data, 0, to.len)) return 0;
    renamer_copy_name(r->from, from);
    renamer_copy_name(r->to, to);
    r->path_count = 0;
    r->paths_used = 0;
    r->overflow = 0;
    r->building = 1;
    return 1;
}

b32 renamer_add(Renamer* r, String path) {
    if (!r->building) return 0;
    if (!path.len || path.len >= RENAMER_PATH_CAPACITY || memchr(path.data, 0, path.len) ||
        r->path_count >= RENAMER_MAX_FILES || (u64)r->paths_used + path.len + 1 > RENAMER_PATH_BYTES) {
        ++r->overflow;
        return 0;
    }
    r->path_starts[r->path_count++] = r->paths_used;
    memcpy(r->paths + r->paths_used, path.data, path.len);
    r->paths[r->paths_used + path.len] = 0;
    r->paths_used += path.len + 1;
    return 1;
}

void renamer_submit(Renamer* r) {
    if (!r->building) return;
    r->building = 0;
    renamer_lock(r);
    RenamerReport* rep = &r->report;
    memset(rep, 0, sizeof(*rep));
    if (!++r->job) ++r->job;
    rep->job = r->job;
    rep->files = r->path_count + r->overflow;
    rep->files_done = r->overflow;
    rep->files_failed = r->overflow;
    rep->failure = r->overflow ? RENAMER_FAILED_JOB_FULL : RENAMER_FAILED_NONE;
    memcpy(rep->from, r->from, sizeof(rep->from));
    memcpy(rep->to, r->to, sizeof(rep->to));
    rep->running = r->path_count != 0;
    renamer_unlock(r);
    if (r->path_count) {
        atomic_store_u32(&r->running, 1);
        platform_semaphore_signal(&r->wake, 1);
    } else if (r->notify) {
        r->notify(r->user);
    }
}

void renamer_report(Renamer* r, RenamerReport* out) {
    renamer_lock(r);
    memcpy(out, &r->report, sizeof(*out));
    renamer_unlock(r);
}
