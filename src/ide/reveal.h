// reveal.h - Open Containing Folder in File Explorer or in a terminal.
//
// The commands are built here, platform independent, so they can be tested
// anywhere: File Explorer opens the file's folder with the file selected
// (explorer.exe /select,"<path>"); the terminal opens in the file's folder,
// Windows Terminal (wt.exe) when it is installed, else cmd.exe. A path that
// could break out of its quotes (a '"' or a control character), or that is
// relative or too long, gives no command.
//
// Starting a process waits on the OS, so a Revealer thread starts them and
// the UI thread only posts: a newer post replaces one not started yet. When a
// request cannot be started, `notify` (called on that thread) runs and the
// UI takes the failure with revealer_take_failure.
#pragma once

#include "base/platform.h"

#define REVEAL_PATH_CAPACITY 4096
#define REVEAL_COMMAND_CAPACITY (REVEAL_PATH_CAPACITY + 64)

enum RevealKind {
    REVEAL_EXPLORER = 0,   // File Explorer, the file selected
    REVEAL_TERMINAL,       // a terminal in the file's folder
    REVEAL_KIND_COUNT,
};

// Whether `path` (UTF-8) can be revealed: absolute, short enough, and free
// of quotes and control characters.
b32 reveal_path_usable(String path);
// The command line of attempt `attempt` (0, 1, ...) to reveal `path` (a
// file, project or solution) and the folder it runs in (*working_dir, a
// slice of `path`; empty for the IDE's) and *process_flags
// (PlatformProcessFlags: PLATFORM_PROCESS_GUI for windowed programs, so no
// console flashes). Writes a zero-terminated line to `line`. Returns 0 when there is no such attempt, the path is not usable
// or the line does not fit `capacity` bytes.
b32 reveal_command(u32 kind, u32 attempt, String path, char* line, u32* length, u32 capacity, String* working_dir,
                   u32* process_flags);

struct Revealer {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);
    void*             user;
    // Under `lock`: the newest request and the newest failure.
    char  request[REVEAL_PATH_CAPACITY];
    u32   request_length;
    u32   request_kind;
    u32   posted;          // the newest request's number
    u32   taken;           // the number of the last request the thread took
    u32   failed;          // a request that could not start, until taken
    u32   failed_kind;
    // The thread's.
    char  path[REVEAL_PATH_CAPACITY];
    char  line[REVEAL_COMMAND_CAPACITY];
    u8    scratch_block[KB(64)];
    Arena scratch;
    b32   started;
};

// Starts the thread (at start-up). `notify` may be null.
b32  revealer_init(Revealer* r, void (*notify)(void* user), void* user);
void revealer_shutdown(Revealer* r);
// Posts a request. Returns 0 when it cannot be posted (not started, or the
// path is not usable).
b32  revealer_post(Revealer* r, u32 kind, String path);
// 1 once for each request that could not be started, with its RevealKind.
b32  revealer_take_failure(Revealer* r, u32* kind);
