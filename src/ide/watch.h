// watch.h - noticing when another program changes the solution's own files.
//
// Like Visual Studio, the IDE reloads a solution whose solution file or
// project files (and a C++ project's .filters) change on disk. A thread
// checks the size and last-write time of each watched file (no file is
// opened or read), so the UI thread only posts the list and takes the news.
// A change is reported once the files stay the same for one more check, so a
// program that writes in several steps causes one reload.
//
// The thread checks every `interval_ms` while the IDE is the active
// application and sleeps while it is not; becoming active checks at once.
// An IDE in the background therefore uses no CPU for this, and a file edited
// in another program is noticed when the user comes back.
//
// Posting a list (or clearing it, which a load does until it ends) throws
// away whatever the previous list noticed: only the newest list's changes
// are reported. The lists live in memory carved once at start-up; a
// solution with more files than fit is watched in part.
#pragma once

#include "solution/solution.h"
#include "base/platform.h"

#define WATCH_MAX_FILES 8192
#define WATCH_PATH_BYTES KB(768)
#define WATCH_INTERVAL_MS 500

// Paths packed one after another, each a slice of `bytes`.
struct WatchList {
    char* bytes;      // WATCH_PATH_BYTES
    u32*  starts;     // WATCH_MAX_FILES
    u32*  lengths;    // WATCH_MAX_FILES
    u32   bytes_used;
    u32   count;
};

struct SolutionWatcher {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    volatile u32      active;     // the IDE is the active application
    void            (*notify)(void* user);
    void*             user;
    u32               interval_ms;
    // Under `lock`: the newest list and its news.
    WatchList         request;
    volatile u32      posted;     // the newest list's number
    u32               changed;    // the number of the list whose files changed, until taken
    volatile u32      recorded;   // the number of the newest list the thread has stamped
    // The thread's.
    WatchList         list;
    PlatformFileInfo* stamps;     // WATCH_MAX_FILES; size 0 and modified 0: missing
    u32               taken;      // the number of the list in `list`
    u8                scratch_block[KB(64)];
    Arena             scratch;
    b32               started;
};

// Carves the lists from `arena` and starts the thread (at start-up).
// `notify` (called on the thread when files changed) may be null.
b32  watch_init(SolutionWatcher* w, Arena* arena, u32 interval_ms, void (*notify)(void* user), void* user);
void watch_shutdown(SolutionWatcher* w);
// Watches the solution file, every project file and the .filters next to
// each C++ project of `sol`. Returns how many files are watched (fewer than
// the solution has when they do not fit).
u32  watch_solution(SolutionWatcher* w, const Solution* sol);
// Watches nothing.
void watch_clear(SolutionWatcher* w);
// Whether the IDE is the active application (it is when the watcher starts).
void watch_set_active(SolutionWatcher* w, b32 active);
// 1 once after files of the newest list changed.
b32  watch_take_change(SolutionWatcher* w);
// 1 once the thread has recorded the newest list's files as they are: a
// change made after that is noticed. Never waits.
b32  watch_recorded(SolutionWatcher* w);
