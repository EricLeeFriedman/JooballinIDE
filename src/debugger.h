// debugger.h - debugging with the RAD Debugger (raddbg).
//
// raddbg is found next to the IDE's executable or on PATH (or given with
// the JOOBALLIN_RADDBG environment variable). Start Debugging builds the
// startup project and runs raddbg with the program as its target and
// --auto_run, so the program starts under the debugger at once.
//
// While that raddbg runs the IDE drives it the way raddbg's own `--ipc`
// mode does: it connects to raddbg's IPC port (TCP, 127.0.0.1:7423) and
// sends a packet of
//
//   u32 magic (0x72726300) | u64 size | text command
//
// with the text "find_code_location <path>:<line>:<column>", which opens the
// file in raddbg's source view and moves its cursor there. raddbg answers
// each packet on the same connection (the same header, then the command's
// output). A DebuggerSync owns one thread created at init that sends the
// newest location the UI posted; locations posted while it sends replace
// each other, so scrolling never queues up work.
#pragma once

#include "platform.h"

#define DEBUGGER_IPC_PORT 7423
#define DEBUGGER_IPC_MAGIC 0x72726300u
#define DEBUGGER_IPC_HEADER 12u   // the magic and the size
#define DEBUGGER_PATH_CAPACITY 4096
#define DEBUGGER_MESSAGE_CAPACITY (DEBUGGER_PATH_CAPACITY + 64)

// The executable's file name: raddbg.exe on Windows, raddbg elsewhere.
String debugger_executable_name(void);
// Looks for raddbg in `exe_dir` (the IDE's directory, may be empty), then
// in each directory of `path_list` (the PATH variable: ';'-separated on
// Windows, ':' elsewhere; quoted entries are allowed). Returns the full path
// copied into `arena`, or 0 when it is not found.
b32 debugger_find(Arena* arena, Arena* scratch, String exe_dir, String path_list, String* out);

// The command line that debugs a program: `debugger` (a command line
// prefix: the quoted path, or JOOBALLIN_RADDBG as given), --auto_run, the
// program and its arguments (passed through unchanged). Returns 0 when it
// does not fit `capacity` bytes including the terminator.
b32 debugger_command_line(char* line, u32* length, u32 capacity, String debugger, String program, String arguments);

// Writes the IPC packet that shows `path` at `line` and `column` (1-based)
// in raddbg. Returns its size, or 0 when it does not fit or the path cannot
// be sent: raddbg splits commands at ';' and words at spaces, so a path with
// ';', a line break or two spaces in a row would arrive changed.
u32 debugger_location_packet(char* out, u32 capacity, String path, u32 line, u32 column);

// Reads the header of an IPC packet (raddbg's answer). Returns 1 with the
// size of the text that follows when the magic matches.
b32 debugger_packet_header(const char* data, u32 length, u64* size);

// ---------------------------------------------------------------------------
// Following the editor in raddbg.

struct DebuggerSync {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    volatile u32      enabled;     // sends (and retries) only while the debugger runs
    volatile u32      posted;      // counts the locations posted
    volatile u32      delivered;   // `posted` when the location raddbg took last was posted
    volatile u32      failures;    // deliveries that found no debugger
    u16               port;
    // The newest location, under `lock`.
    char  path[DEBUGGER_PATH_CAPACITY];
    u32   path_length;
    u32   line;
    u32   column;
    // The sending thread's.
    char  packet[DEBUGGER_MESSAGE_CAPACITY];
    char  reply[1024];
    b32   started;
};

// Starts the thread; `port` is raddbg's IPC port (DEBUGGER_IPC_PORT).
b32  debugger_sync_init(DebuggerSync* s, u16 port);
void debugger_sync_shutdown(DebuggerSync* s);
// Enabling starts a new session: what is posted after it is sent even when
// it equals what an earlier session sent. Disabling drops what is pending.
void debugger_sync_enable(DebuggerSync* s, b32 enabled);
// Posts the location raddbg should show; the newest one wins. A location
// equal to the one posted last is ignored. Returns 1 when it was posted.
b32  debugger_sync_post(DebuggerSync* s, String path, u32 line, u32 column);
