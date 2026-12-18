// source_watch.cpp - the folders of the index's source files, watched.
#include "ide/source_watch.h"

// ---------------------------------------------------------------------------
// Roots

static b32 source_is_sep(char c) {
    return c == '\\' || c == '/';
}

static char source_fold(char c) {
    if (c == '/') return '\\';
    if ((u8)(c - 'A') < 26) return (char)(c + 32);
    return c;
}

// Whether `path` is `root` or lies under it (case and separators ignored).
static b32 source_under(String path, const char* root, u32 root_len) {
    if (root_len == 0 || path.len < root_len) return 0;
    for (u32 i = 0; i < root_len; ++i) {
        if (source_fold(path.data[i]) != source_fold(root[i])) return 0;
    }
    return path.len == root_len || source_is_sep(path.data[root_len]) || source_is_sep(root[root_len - 1]);
}

// The length of a network path's \\server\share, or 0 for other paths.
static u32 source_unc_share(String a) {
    if (a.len < 2 || !source_is_sep(a.data[0]) || !source_is_sep(a.data[1])) return 0;
    u32 seps = 0;
    for (u32 i = 2; i < a.len; ++i) {
        if (source_is_sep(a.data[i]) && ++seps == 2) return i;
    }
    return a.len;
}

// The length of the deepest folder `a` and `b` share, or 0. A drive's
// folder keeps its separator ("C:\").
static u32 source_common(String a, const char* b, u32 b_len) {
    u32 n = 0;
    u32 limit = MIN(a.len, b_len);
    while (n < limit && source_fold(a.data[n]) == source_fold(b[n])) ++n;
    if (n == limit && (a.len == n || source_is_sep(a.data[n])) && (b_len == n || source_is_sep(b[n]))) return n;
    while (n > 0 && !source_is_sep(a.data[n - 1])) --n;
    if (n == 0) return 0;
    // n - 1 is a separator: the folder ends before it, except a drive's or
    // the file system's root, which keeps it.
    u32 folder = n - 1;
    if (folder == 0 || (folder == 2 && a.data[1] == ':')) folder = n;
    // Network paths share nothing above their share.
    u32 share = source_unc_share(a);
    if (share && folder < share) return 0;
    return folder;
}

void source_roots_clear(SourceRoots* r) {
    r->count = 0;
    r->dropped = 0;
}

// Drops the roots under root `keep`.
static void source_roots_remove_under(SourceRoots* r, u32 keep) {
    // Rows move down as others go: compare against a copy.
    char kept[SOURCE_WATCH_PATH];
    u32 kept_len = r->length[keep];
    memcpy(kept, r->root[keep], kept_len);
    u32 out = 0;
    for (u32 i = 0; i < r->count; ++i) {
        if (i != keep && source_under(str_make(r->root[i], r->length[i]), kept, kept_len)) continue;
        if (out != i) {
            memcpy(r->root[out], r->root[i], r->length[i]);
            r->length[out] = r->length[i];
        }
        ++out;
    }
    r->count = out;
}

b32 source_roots_add(SourceRoots* r, String dir) {
    if (dir.len == 0 || dir.len >= SOURCE_WATCH_PATH) {
        ++r->dropped;
        return 0;
    }
    for (u32 i = 0; i < r->count; ++i) {
        if (source_under(dir, r->root[i], r->length[i])) return 1;
    }
    if (r->count < SOURCE_WATCH_ROOTS) {
        u32 at = r->count++;
        memcpy(r->root[at], dir.data, dir.len);
        r->length[at] = dir.len;
        source_roots_remove_under(r, at);
        return 1;
    }
    // Every root is taken: the one sharing the deepest folder widens to it.
    u32 best = INVALID_INDEX, best_len = 0;
    for (u32 i = 0; i < r->count; ++i) {
        u32 common = source_common(dir, r->root[i], r->length[i]);
        if (common > best_len) {
            best_len = common;
            best = i;
        }
    }
    if (best == INVALID_INDEX) {
        ++r->dropped;
        return 0;
    }
    r->length[best] = best_len;
    source_roots_remove_under(r, best);
    return 1;
}

u32 source_roots_find(const SourceRoots* r, String path) {
    for (u32 i = 0; i < r->count; ++i) {
        if (source_under(path, r->root[i], r->length[i])) return i;
    }
    return INVALID_INDEX;
}

// ---------------------------------------------------------------------------
// The thread

u64 source_watch_memory_required(void) {
    return platform_dir_watch_memory_required();
}

// The folder of `path` (a drive's keeps its separator), or "".
static String source_folder(String path) {
    u32 n = path.len;
    while (n > 0 && !source_is_sep(path.data[n - 1])) --n;
    if (n == 0) return str_make("", 0);
    u32 folder = n - 1;
    if (folder == 0 || (folder == 2 && path.data[1] == ':')) folder = n;
    return str_make(path.data, folder);
}

// Checks every file when notifications were lost and the last check is
// long enough ago. Returns how long to wait before trying again, or
// PLATFORM_WAIT_FOREVER when nothing waits.
static u32 source_watch_check(SourceWatcher* w) {
    if (!w->check_pending) return PLATFORM_WAIT_FOREVER;
    u64 now = platform_ticks();
    f64 since = w->last_check ? platform_ticks_to_ms(now - w->last_check) : (f64)SOURCE_WATCH_CHECK_GAP_MS;
    if (since < (f64)SOURCE_WATCH_CHECK_GAP_MS) return (u32)((f64)SOURCE_WATCH_CHECK_GAP_MS - since) + 1;
    w->check_pending = 0;
    w->last_check = now;
    search_live_check_all(w->index);
    atomic_add_u32(&w->overflows, 1);
    return PLATFORM_WAIT_FOREVER;
}

void source_watch_changed(void* user, u32 root, String name) {
    SourceWatcher* w = (SourceWatcher*)user;
    if (root >= w->roots.count) return;
    u32 root_len = w->roots.length[root];
    b32 sep = root_len > 0 && !source_is_sep(w->roots.root[root][root_len - 1]);
    u32 total = root_len + (sep ? 1 : 0) + name.len;
    if (!name.len || total > sizeof(w->path)) {
        // Which file changed is unknown (lost notifications, or a name too
        // long to follow): every file is checked.
        w->check_pending = 1;
        source_watch_check(w);
        return;
    }
    memcpy(w->path, w->roots.root[root], root_len);
    if (sep) w->path[root_len] = PATH_SEP;
    memcpy(w->path + root_len + (sep ? 1 : 0), name.data, name.len);
    if (search_live_disk(w->index, str_make(w->path, total))) atomic_add_u32(&w->changes, 1);
}

// Works out the folders of the index's source files and watches them.
// Returns 0 when a newer update (or quitting) cut it short.
static b32 source_watch_rebuild(SourceWatcher* w) {
    SearchIndex* x = w->index;
    for (;;) {
        source_roots_clear(&w->roots);
        u32 generation = search_live_generation(x);
        u32 f = 0;
        b32 again = 0;
        for (;;) {
            if (atomic_load_u32(&w->quit) || atomic_load_u32(&w->posted) != w->taken) return 0;
            if (!search_read_begin(x)) {
                // Being replaced: the update that follows starts over.
                platform_sleep_ms(20);
                continue;
            }
            if (search_live_generation(x) != generation) {
                search_read_end(x);
                again = 1;
                break;
            }
            u32 count = x->file_count;
            u32 end = MIN(f + 4096, count);
            u32 last = INVALID_INDEX;
            for (; f < end; ++f) {
                if (x->file_lang[f] == SOURCE_NONE || search_file_external(x, f)) continue;   // not the SDK's folders
                String dir = source_folder(search_file_path(x, f));
                // Neighbouring files share folders: the root that took the last one usually holds this one.
                if (last < w->roots.count && source_under(dir, w->roots.root[last], w->roots.length[last])) continue;
                source_roots_add(&w->roots, dir);
                last = source_roots_find(&w->roots, dir);
            }
            search_read_end(x);
            if (f >= count) break;
        }
        if (!again) break;
    }
    String dirs[SOURCE_WATCH_ROOTS];
    for (u32 i = 0; i < w->roots.count; ++i) dirs[i] = str_make(w->roots.root[i], w->roots.length[i]);
    u32 watched = platform_dir_watch_set(&w->dirs, &w->scratch, dirs, w->roots.count);
    atomic_store_u32(&w->watched, watched);
    atomic_store_u32(&w->unwatched, w->roots.dropped + (w->roots.count - watched));
    return 1;
}

static void source_watch_thread(void* data) {
    SourceWatcher* w = (SourceWatcher*)data;
    for (;;) {
        if (atomic_load_u32(&w->quit)) break;
        u32 posted = atomic_load_u32(&w->posted);
        if (posted != w->taken) {
            w->taken = posted;
            if (!source_watch_rebuild(w)) continue;
            atomic_add_u32(&w->updates, 1);
            atomic_store_u32(&w->armed, posted);
        }
        platform_dir_watch_wait(&w->dirs, &w->scratch, source_watch_changed, w, source_watch_check(w));
    }
}

b32 source_watch_init(SourceWatcher* w, Arena* arena, SearchIndex* index) {
    memset(w, 0, sizeof(*w));
    w->index = index;
    arena_init(&w->scratch, w->scratch_block, sizeof(w->scratch_block), "source watch");
    if (!index || !platform_dir_watch_init(&w->dirs, arena)) return 0;
    if (!platform_thread_start(&w->thread, source_watch_thread, w)) {
        platform_dir_watch_destroy(&w->dirs);
        return 0;
    }
    w->started = 1;
    return 1;
}

void source_watch_shutdown(SourceWatcher* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    platform_dir_watch_wake(&w->dirs);
    platform_thread_join(&w->thread);
    platform_dir_watch_destroy(&w->dirs);
    w->started = 0;
}

void source_watch_update(SourceWatcher* w) {
    if (!w->started) return;
    atomic_add_u32(&w->posted, 1);
    platform_dir_watch_wake(&w->dirs);
}
