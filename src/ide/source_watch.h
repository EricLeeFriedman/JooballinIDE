// source_watch.h - keeping the symbol index current with files on disk.
//
// A thread watches the folders that hold the index's source files (the
// fewest trees that cover them, at most SOURCE_WATCH_ROOTS) and posts each
// file another program changes to the index (search_live_disk), which reads
// it again on its live thread. When notifications were lost (too many
// changes at once, or a watched folder went away) every source file is
// checked against the disk instead (search_live_check_all), at most once per
// SOURCE_WATCH_CHECK_GAP_MS. Nothing is polled: the thread sleeps until the
// OS reports a change.
//
// source_watch_update is the only call the UI makes, after the index was
// replaced or cleared (search_live_generation changed); it never waits. The
// thread then works out the folders again, reading the index's paths in
// short read sections. Files that fit no watched tree (more drives than
// trees, or a path longer than SOURCE_WATCH_PATH) are counted in `unwatched`
// and still follow the disk through search_live_check_all.
#pragma once

#include "code/search.h"

#define SOURCE_WATCH_ROOTS PLATFORM_DIR_WATCH_MAX
#define SOURCE_WATCH_PATH  1024   // longest watched folder, in bytes
// Lost notifications check every source file, at most once per this long: a
// build writing thousands of files under a watched tree overflows the
// notifications again and again, and one check covers them all.
#define SOURCE_WATCH_CHECK_GAP_MS 3000

// The folders that cover a set of files: each file's folder is in exactly
// one root or counted as dropped.
struct SourceRoots {
    char root[SOURCE_WATCH_ROOTS][SOURCE_WATCH_PATH];
    u32  length[SOURCE_WATCH_ROOTS];
    u32  count;
    u32  dropped;   // folders no root could take
};

void source_roots_clear(SourceRoots* r);
// Covers folder `dir` (no trailing separator): kept when a root holds it,
// otherwise added as a root, replacing the roots under it. With every root
// taken, the root that shares the deepest folder with it becomes that common
// folder. Returns 0 (and counts it as dropped) when nothing can take it.
b32  source_roots_add(SourceRoots* r, String dir);
// Which root holds `path`, or INVALID_INDEX.
u32  source_roots_find(const SourceRoots* r, String path);

struct SourceWatcher {
    PlatformThread   thread;
    PlatformDirWatch dirs;
    SearchIndex*     index;
    volatile u32     quit;
    volatile u32     posted;      // bumped by source_watch_update
    u32              taken;       // the thread's: the update its trees follow
    // The thread's.
    SourceRoots      roots;
    char             path[SOURCE_WATCH_PATH * 2];
    b32              check_pending;   // notifications were lost since the last check
    u64              last_check;      // ticks when every file was last checked (0: never)
    u8               scratch_block[KB(64)];
    Arena            scratch;
    // Counters (tests, the status line).
    volatile u32     watched;     // trees being watched
    volatile u32     unwatched;   // source folders in no watched tree
    volatile u32     changes;     // files posted to the index
    volatile u32     overflows;   // times every file was checked instead
    volatile u32     updates;     // updates the thread has taken
    volatile u32     armed;       // the `posted` number whose trees are being watched
    b32              started;
};

u64  source_watch_memory_required(void);
// Makes the events and buffers and starts the thread (at start-up).
b32  source_watch_init(SourceWatcher* w, Arena* arena, SearchIndex* index);
void source_watch_shutdown(SourceWatcher* w);
// The index's files changed: watch the folders of the new ones. Never waits.
void source_watch_update(SourceWatcher* w);
// The thread's handling of one reported change (tests drive it directly).
void source_watch_changed(SourceWatcher* w, u32 root, String name);
