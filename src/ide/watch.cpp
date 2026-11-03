// watch.cpp - the thread that notices changed solution and project files.
#include "ide/watch.h"

static b32 watch_list_init(WatchList* list, Arena* arena) {
    memset(list, 0, sizeof(*list));
    list->bytes = (char*)arena_push(arena, WATCH_PATH_BYTES, 1);
    list->starts = ARENA_PUSH_ARRAY_NOZERO(arena, u32, WATCH_MAX_FILES);
    list->lengths = ARENA_PUSH_ARRAY_NOZERO(arena, u32, WATCH_MAX_FILES);
    return list->bytes && list->starts && list->lengths;
}

// Appends `a` + `b` as one path; 0 when it does not fit.
static b32 watch_list_add(WatchList* list, String a, String b) {
    u64 length = (u64)a.len + b.len;
    if (!length || list->count >= WATCH_MAX_FILES || length > WATCH_PATH_BYTES - list->bytes_used) return 0;
    char* dest = list->bytes + list->bytes_used;
    memcpy(dest, a.data, a.len);
    if (b.len) memcpy(dest + a.len, b.data, b.len);
    list->starts[list->count] = list->bytes_used;
    list->lengths[list->count] = (u32)length;
    list->bytes_used += (u32)length;
    ++list->count;
    return 1;
}

static void watch_list_copy(WatchList* to, const WatchList* from) {
    memcpy(to->bytes, from->bytes, from->bytes_used);
    memcpy(to->starts, from->starts, (u64)from->count * sizeof(u32));
    memcpy(to->lengths, from->lengths, (u64)from->count * sizeof(u32));
    to->bytes_used = from->bytes_used;
    to->count = from->count;
}

static void watch_lock(SolutionWatcher* w) {
    while (atomic_cas_u32(&w->lock, 0, 1) != 0) cpu_relax();
}

static void watch_unlock(SolutionWatcher* w) {
    atomic_store_u32(&w->lock, 0);
}

static PlatformFileInfo watch_stamp(SolutionWatcher* w, u32 file) {
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    String path = str_make(w->list.bytes + w->list.starts[file], w->list.lengths[file]);
    if (!platform_file_info(&w->scratch, path, &info)) memset(&info, 0, sizeof(info));
    return info;
}

static void watch_thread(void* data) {
    SolutionWatcher* w = (SolutionWatcher*)data;
    b32 settling = 0;   // files changed at the last check; reported once they stay the same
    for (;;) {
        if (atomic_load_u32(&w->active)) platform_semaphore_wait_ms(&w->wake, w->interval_ms);
        else platform_semaphore_wait(&w->wake);
        if (atomic_load_u32(&w->quit)) break;
        watch_lock(w);
        b32 fresh = w->posted != w->taken;
        if (fresh) {
            watch_list_copy(&w->list, &w->request);
            w->taken = w->posted;
        }
        u32 taken = w->taken;
        watch_unlock(w);
        if (fresh) {
            // What the files look like now is what the loaded solution saw.
            settling = 0;
            for (u32 i = 0; i < w->list.count; ++i) w->stamps[i] = watch_stamp(w, i);
            atomic_store_u32(&w->recorded, taken);
            continue;
        }
        if (!atomic_load_u32(&w->active)) continue;
        b32 changed = 0;
        for (u32 i = 0; i < w->list.count && atomic_load_u32(&w->posted) == taken; ++i) {
            PlatformFileInfo now = watch_stamp(w, i);
            if (now.size != w->stamps[i].size || now.modified != w->stamps[i].modified) {
                w->stamps[i] = now;
                changed = 1;
            }
        }
        if (changed) {
            settling = 1;
            continue;
        }
        if (!settling) continue;
        settling = 0;
        watch_lock(w);
        b32 newest = w->posted == taken;
        if (newest) w->changed = taken;
        watch_unlock(w);
        if (newest && w->notify) w->notify(w->user);
    }
}

b32 watch_init(SolutionWatcher* w, Arena* arena, u32 interval_ms, void (*notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    w->notify = notify;
    w->user = user;
    w->interval_ms = interval_ms ? interval_ms : WATCH_INTERVAL_MS;
    w->active = 1;
    arena_init(&w->scratch, w->scratch_block, sizeof(w->scratch_block), "watch");
    w->stamps = ARENA_PUSH_ARRAY(arena, PlatformFileInfo, WATCH_MAX_FILES);
    if (!w->stamps || !watch_list_init(&w->request, arena) || !watch_list_init(&w->list, arena)) return 0;
    if (!platform_semaphore_init(&w->wake)) return 0;
    if (!platform_thread_start(&w->thread, watch_thread, w)) {
        platform_semaphore_destroy(&w->wake);
        return 0;
    }
    w->started = 1;
    return 1;
}

void watch_shutdown(SolutionWatcher* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->started = 0;
}

u32 watch_solution(SolutionWatcher* w, const Solution* sol) {
    if (!w->started) return 0;
    watch_lock(w);
    WatchList* list = &w->request;
    list->count = 0;
    list->bytes_used = 0;
    watch_list_add(list, sol->path, str_make("", 0));
    for (u32 p = 0; p < sol->project_count; ++p) {
        const Project* project = &sol->projects[p];
        if (project->kind == PROJECT_KIND_WEBSITE || !project->abs_path.len) continue;
        if (!watch_list_add(list, project->abs_path, str_make("", 0))) break;
        if (project->kind == PROJECT_KIND_CPP && !watch_list_add(list, project->abs_path, STR(".filters"))) break;
    }
    u32 count = list->count;
    ++w->posted;
    w->changed = 0;
    watch_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return count;
}

void watch_clear(SolutionWatcher* w) {
    if (!w->started) return;
    watch_lock(w);
    w->request.count = 0;
    w->request.bytes_used = 0;
    ++w->posted;
    w->changed = 0;
    watch_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
}

void watch_set_active(SolutionWatcher* w, b32 active) {
    if (!w->started || atomic_load_u32(&w->active) == (u32)(active != 0)) return;
    atomic_store_u32(&w->active, active ? 1u : 0u);
    platform_semaphore_signal(&w->wake, 1);
}

b32 watch_take_change(SolutionWatcher* w) {
    if (!w->started) return 0;
    watch_lock(w);
    b32 changed = w->changed != 0 && w->changed == w->posted;
    w->changed = 0;
    watch_unlock(w);
    return changed;
}

b32 watch_recorded(SolutionWatcher* w) {
    if (!w->started) return 0;
    return atomic_load_u32(&w->recorded) == atomic_load_u32(&w->posted);
}
