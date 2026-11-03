// session.h - the documents a solution had open, kept next to it so that
// opening the solution again opens them again (what Visual Studio keeps in
// its .suo file).
//
// The list lives in the solution's hidden .jooballin directory, beside the
// symbol cache: <dir>/.jooballin/<solution file name>.tabs. It is a small
// text file:
//
//     JooballinTabs 1
//     active 1
//     tab 120 4 100 src\main.cpp
//     tab 0 0 0 C:\elsewhere\notes.txt
//
// One `tab` line per document in tab order: the caret's line and byte column
// (both from 0), the first line shown, then the path (relative to the
// solution's folder when it is inside it) up to the end of the line.
// `active` is the index of the tab that was active. The file may be damaged
// or hostile: lines that do not parse are skipped, numbers that overflow
// drop their line, and tabs beyond SESSION_MAX_TABS are dropped.
//
// The disk is only touched by the SessionWorker's thread, so the UI thread
// never waits on it:
//   - Saving: post the formatted list; a newer save replaces one not yet
//     written. Each save posted gets a number; session_worker_saved says
//     when it has been written (or failed), which is how closing the IDE
//     knows its last save is on disk before the process ends.
//   - Restoring: post the solution; the thread reads its list, then the
//     text of one tab at a time. The UI takes each tab (its path, text and
//     caret), then asks for the next with session_worker_next, so tabs
//     stream in and only one file's text is held at once. Files that can no
//     longer be read are skipped. A newer post (or a cancel) replaces the
//     restore in flight; only the newest one's tabs are given.
//
// Everything is reserved at start-up (session_worker_init); nothing
// allocates afterwards.
#pragma once

#include "base/platform.h"

#define SESSION_MAX_TABS 64
#define SESSION_PATH_CAPACITY 4096
// The longest list file: every tab's line with the longest path.
#define SESSION_TEXT_CAPACITY (SESSION_MAX_TABS * (SESSION_PATH_CAPACITY + 64) + 64)

struct SessionTab {
    String path;     // absolute
    u32    line;     // the caret's line, from 0
    u32    column;   // the caret's byte offset into its line
    u32    top;      // the first line shown
};

struct SessionTabs {
    SessionTab tabs[SESSION_MAX_TABS];
    u32        count;
    u32        active;   // index into tabs, or INVALID_INDEX
};

// <dir>/.jooballin/<name>.tabs for the solution at `solution`, built in
// `arena`; empty when the solution has no folder.
String session_file_path(Arena* arena, String solution);

// Writes the list for the solution at `solution` into `out`. Tabs with an
// empty path or one that does not fit SESSION_PATH_CAPACITY are left out
// (and the active index follows the tabs kept). Returns the length, or 0
// when it does not fit in `capacity` (nothing useful is written then).
u32 session_format(String solution, const SessionTabs* tabs, char* out, u32 capacity);

// Reads a list written for the solution at `solution`. Relative paths are
// made absolute against the solution's folder (built in `arena`); the other
// paths point into `text`. Returns 0 (with an empty list) when `text` is not
// a tab list at all.
b32 session_parse(Arena* arena, String solution, String text, SessionTabs* out);

// A save: the solution and its list (session_format), or no text to delete
// the list.
#define SESSION_SAVE_SLOTS 3
struct SessionSave {
    char* solution;          // SESSION_PATH_CAPACITY
    u32   solution_len;
    char* text;              // SESSION_TEXT_CAPACITY
    u32   len;
};

enum SessionTake {
    SESSION_WAIT = 0,   // nothing yet (or the request was replaced)
    SESSION_TAB,        // a tab is in *out until session_worker_next
    SESSION_DONE,       // every tab of the request has been given
};

struct SessionWorker {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);   // the thread, after a save is written or a tab is ready
    void*             user;
    u64               max_file_bytes;        // larger files are skipped
    b32               started;

    // Saves go through three slots so that no text is copied under `lock`:
    // the UI fills a free one while the thread writes another and a third
    // waits. Only slot numbers change hands under `lock`.
    SessionSave saves[SESSION_SAVE_SLOTS];
    u32   save_pending;      // under `lock`: the slot waiting to be written, or INVALID_INDEX
    u32   save_writing;      // under `lock`: the slot the thread writes, or INVALID_INDEX
    u32   save_pending_number; // under `lock`: the pending save's number
    u32   saves_posted;      // the newest save's number (the UI's)
    u32   saves_written;     // under `lock`: the number of the newest save written (or failed)

    // Under `lock`: the newest restore and the tab it has ready.
    char* restore_solution;  // SESSION_PATH_CAPACITY
    u32   restore_solution_len;
    u32   posted;            // the newest restore's number, 0 when cancelled
    u32   ready_request;     // the restore the ready tab belongs to
    b32   ready;             // a tab (or the end) waits in the fields below
    b32   ready_done;        // ... the end: no more tabs
    // Written by the thread only while `ready` is 0.
    SessionTab ready_tab;    // its path points into ready_path, its text is ready_text
    b32   ready_active;      // it was the active tab
    char* ready_path;        // SESSION_PATH_CAPACITY
    String ready_text;
    Arena text_arena;        // the ready tab's text (max_file_bytes and some)

    // The thread's.
    u32   restoring;         // the restore it works on, 0 for none
    b32   restore_ended;     // it gave the end of `restoring`
    u32   cursor;            // the next tab of `list` to read
    SessionTabs list;
    char* thread_solution;   // SESSION_PATH_CAPACITY: the solution being restored
    u32   thread_solution_len;
    Arena list_arena;        // the list's text and paths
    Arena scratch;
};

// The memory session_worker_init carves for files up to `max_file_bytes`.
u64  session_worker_memory_required(u64 max_file_bytes);
// Carves its buffers from `arena` and starts the thread (at start-up).
// `notify` may be null.
b32  session_worker_init(SessionWorker* w, Arena* arena, u64 max_file_bytes, void (*notify)(void* user), void* user);
// Stops the thread; a save not yet written is dropped.
void session_worker_shutdown(SessionWorker* w);

// Posts the list of the solution at `solution` (formatted with
// session_format) to be written; an empty `text` deletes the file. Returns
// the save's number, or 0 when it cannot be posted (not started, or too
// long).
u32  session_worker_save(SessionWorker* w, String solution, String text);
// Whether save number `save` (and every one before it) has been dealt with.
b32  session_worker_saved(SessionWorker* w, u32 save);

// Posts restoring the tabs of the solution at `solution`, replacing the
// restore in flight. Returns the request's number, or 0 when it cannot be
// posted.
u32  session_worker_restore(SessionWorker* w, String solution);
// Drops the restore in flight (its tabs are no longer wanted).
void session_worker_cancel(SessionWorker* w);
// The next tab of `request`. SESSION_TAB fills *tab, *text and *active
// (valid until session_worker_next or the next post); the caller then calls
// session_worker_next.
u32  session_worker_take(SessionWorker* w, u32 request, SessionTab* tab, String* text, b32* active);
// Lets the thread read the tab after the one taken.
void session_worker_next(SessionWorker* w);
