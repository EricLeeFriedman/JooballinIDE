// jumplist.h - the recent solutions in the taskbar's Jump List.
//
// Right-clicking the IDE's taskbar button (or its pinned shortcut) lists the
// recent solutions, newest first, under "Recent", like Visual Studio. Each
// item starts the IDE with the solution's path, which opens it. Windows
// gives every item "Pin to this list" and "Remove from this list" itself and
// keeps the pinned ones; a solution the user removes there also leaves
// File > Open Recent the next time the list is written (at start-up and
// whenever the recent list changes), unless it is the solution open now
// (opening a solution again puts it back).
//
// The shell's Jump List objects are COM objects that use the heap, so the
// list is written by a helper process (the IDE's own exe in its jump list
// helper mode), on a JumpListWorker thread: the UI thread only posts the
// recent list and takes what the user removed.
//
// The helper's protocol, both ways UTF-8 text, one path per line, every line
// ending in '\n' (an unterminated tail is ignored):
//   standard input   the recent solutions, newest first
//   standard output  the solutions the user removed from the Jump List
//                    since it was last written
// It exits with 0 once it has printed what was removed (even when Windows
// refuses the list itself, for instance with recent items turned off in
// Settings). Output of a helper that fails is ignored.
//
// Paths go on the Jump List items' command lines in quotes, so only
// absolute paths without quotes or control characters, short enough for a
// shortcut's arguments, are listed. Everything read back is untrusted text:
// only lines that are usable paths count, and only paths in the recent list
// are ever removed from it. Everything here is platform independent and
// tested anywhere.
#pragma once

#include "base/platform.h"
#include "ide/workspace.h"

#define JUMP_LIST_PATH_MAX 1000          // bytes of a listed path (a shortcut's arguments hold 1024 characters)
#define JUMP_LIST_MAX_ITEMS 16           // paths posted or reported at a time
#define JUMP_LIST_TEXT_CAPACITY (JUMP_LIST_MAX_ITEMS * (JUMP_LIST_PATH_MAX + 1))
#define JUMP_LIST_COMMAND_CAPACITY 8192  // the helper's command line
#define JUMP_LIST_TIMEOUT_MS 30000       // a helper that has not finished by then is ended

// Whether `path` (UTF-8) can be listed: absolute ("C:\..." or
// "\\server\share\..."), at most JUMP_LIST_PATH_MAX bytes, free of quotes and
// control characters.
b32 jump_list_path_usable(String path);
// The next line of `text` from *offset (moved past it), without its '\n' or
// a '\r' before it. Empty lines are skipped. Returns 0 at the end, or when
// what is left does not end in '\n'.
b32 jump_list_next_line(String text, u32* offset, String* line);
// Whether `text` (lines) holds `line` exactly.
b32 jump_list_has_line(String text, String line);
// The helper's input for `paths` (newest first): one line for each usable
// path not listed before it, at most JUMP_LIST_MAX_ITEMS of them, as many as
// fit `capacity` bytes. Returns the length.
u32 jump_list_format(const String* paths, u32 count, char* out, u32 capacity);
// Removes from `list` every path of `removed` (lines) except `keep` (the
// solution open now; empty for none). Returns the number removed; *kept is
// set when `keep` was among them, so the Jump List should be written again
// to show it.
u32 jump_list_apply_removed(RecentList* list, String removed, String keep, b32* kept);

struct JumpListWorker {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    volatile u32      process_live;
    void            (*notify)(void* user);
    void*             user;
    char  command[JUMP_LIST_COMMAND_CAPACITY];
    u32   command_length;
    // Under `lock`: the newest request, what was removed since the UI last
    // took it, and the number of helper runs finished.
    char  request[JUMP_LIST_TEXT_CAPACITY];
    u32   request_length;
    u32   posted;          // the newest request's number
    u32   taken;           // the number of the last request the thread took
    char  removed[JUMP_LIST_TEXT_CAPACITY];
    u32   removed_length;
    u32   runs;
    // The thread's.
    char  input[JUMP_LIST_TEXT_CAPACITY];
    char  output[JUMP_LIST_TEXT_CAPACITY];
    PlatformProcess process;
    u8    scratch_block[KB(64)];
    Arena scratch;
    b32   started;
};

// Starts the thread (at start-up). `command_line` runs the helper (the exe
// and "--jump-list"); `notify` (may be null) is called on the thread when
// the user removed solutions. Returns 0 when the command line is empty or
// too long, or the thread cannot start.
b32  jump_list_worker_init(JumpListWorker* w, String command_line, void (*notify)(void* user), void* user);
// Ends the thread, ending a helper that still runs.
void jump_list_worker_shutdown(JumpListWorker* w);
// Posts the recent list (newest first) to be written; a newer post replaces
// one not started yet. Returns 0 when the worker is not started.
b32  jump_list_worker_post(JumpListWorker* w, const String* paths, u32 count);
// Takes the paths removed since the last take (lines, as many whole ones as
// fit `capacity`). Returns the length; 0 when none.
u32  jump_list_worker_take_removed(JumpListWorker* w, char* out, u32 capacity);
// The number of helper runs finished (whether they succeeded or not).
u32  jump_list_worker_runs(JumpListWorker* w);
