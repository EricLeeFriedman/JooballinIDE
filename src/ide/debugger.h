// debugger.h - debugging with the RAD Debugger (raddbg).
//
// raddbg is found next to the IDE's executable or on PATH (or given with
// the JOOBALLIN_RADDBG environment variable). Start Debugging builds the
// startup project and runs raddbg with the program as its target and
// --auto_run, so the program starts under the debugger at once.
//
// While that raddbg runs the IDE drives it with raddbg's text commands
// ("find_code_location <path>:<line>:<column>" shows a file and line,
// "toggle_breakpoint <path>:<line>" places or removes a line breakpoint),
// the way `raddbg --ipc <command>` does. raddbg versions differ in how such
// a command travels:
//
//   * up to v0.9.28: named shared memory of the raddbg process; only
//     `raddbg --ipc` itself can send there.
//   * v0.9.29: the bare text over TCP to 127.0.0.1:7423; raddbg answers
//     with the command's output ("done" when there is none).
//   * later builds: TCP, framed as u32 magic (0x72726300) | u64 size | text,
//     and answered with the same framing.
//
// So the IDE sends the bare text first. A framed raddbg drops it (it does
// not start with the magic) and answers with a framed packet, and from then
// on the session sends framed packets. When nothing ever listens on the
// port, the session falls back to running `raddbg --ipc <command>`.
//
// Every command of a session goes over one connection, kept until the
// session ends. raddbg's Windows socket code takes a closed connection's
// end for an endless stream of empty commands, and runs nothing anyone
// sends after that (so a raddbg `raddbg --ipc` has talked to takes no
// commands from the IDE either). A connection raddbg closes (it exited) is
// opened again.
//
// A DebuggerSync owns one thread created at init. Locations the UI posts
// replace each other (scrolling never queues up work); breakpoint toggles
// are queued and sent in order, before the location.
#pragma once

#include "base/platform.h"

#define DEBUGGER_IPC_PORT 7423
#define DEBUGGER_IPC_MAGIC 0x72726300u
#define DEBUGGER_IPC_HEADER 12u   // the magic and the size
#define DEBUGGER_PATH_CAPACITY 2048
#define DEBUGGER_TEXT_CAPACITY (DEBUGGER_PATH_CAPACITY + 64)
#define DEBUGGER_PACKET_CAPACITY (DEBUGGER_TEXT_CAPACITY + DEBUGGER_IPC_HEADER)
#define DEBUGGER_COMMAND_CAPACITY 8192   // a command line
#define DEBUGGER_QUEUE_CAPACITY 8        // breakpoint toggles waiting to be sent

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

// A text command about a source location: "<verb> <path>:<line>[:<column>]"
// (the column only when it is not 0; a line of 0 is 1). Returns its length,
// or 0 when it does not fit or the path cannot be sent: raddbg splits
// commands at ';' and words at spaces, so a path with ';', a line break or
// two spaces in a row would arrive changed.
u32 debugger_location_text(char* out, u32 capacity, String verb, String path, u32 line, u32 column);

// A framed packet (magic, size, text). Returns its size, or 0 when it does
// not fit.
u32 debugger_packet(char* out, u32 capacity, String text);
// Reads the header of a framed packet. Returns 1 with the size of the text
// that follows when the magic matches.
b32 debugger_packet_header(const char* data, u32 length, u64* size);

// `debugger --ipc <text>`: the command line of raddbg's own sender.
b32 debugger_ipc_command_line(char* line, u32* length, u32 capacity, String debugger, String text);

// ---------------------------------------------------------------------------
// Driving the running raddbg.

enum DebuggerTransport {
    DEBUGGER_TRANSPORT_UNKNOWN = 0,
    DEBUGGER_TRANSPORT_TEXT,      // bare text over TCP (v0.9.29)
    DEBUGGER_TRANSPORT_FRAMED,    // framed packets over TCP
    DEBUGGER_TRANSPORT_SENDER,    // `raddbg --ipc` (shared memory versions)
};

struct DebuggerBreakpoint {
    u32  line;
    u32  path_length;
    char path[DEBUGGER_PATH_CAPACITY];
};

struct DebuggerSync {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    volatile u32      enabled;     // sends (and retries) only while the debugger runs
    volatile u32      session;     // counts enables
    volatile u32      posted;      // counts the locations posted
    volatile u32      delivered;   // `posted` when the location raddbg took last was posted
    volatile u32      toggles_posted;
    volatile u32      toggles_delivered;
    volatile u32      failures;    // deliveries that found no debugger
    volatile u32      connections; // connections made to raddbg
    volatile u32      transport;   // DebuggerTransport of this session
    u16               port;
    u32               sender_after_ms;   // how long the port may stay closed before `raddbg --ipc` is used
    // Under `lock`: the debugger's command line prefix, the newest location
    // and the queued toggles.
    char  debugger[DEBUGGER_COMMAND_CAPACITY];
    char  path[DEBUGGER_PATH_CAPACITY];
    u32   path_length;
    u32   line;
    u32   column;
    DebuggerBreakpoint toggles[DEBUGGER_QUEUE_CAPACITY];
    u32   toggle_head;   // toggles queued
    u32   toggle_tail;   // toggles taken
    // The sending thread's.
    PlatformSocket connection;   // the session's connection to raddbg
    char  text[DEBUGGER_TEXT_CAPACITY];
    char  packet[DEBUGGER_PACKET_CAPACITY];
    char  reply[1024];
    char  sender_debugger[DEBUGGER_COMMAND_CAPACITY];
    char  command[DEBUGGER_COMMAND_CAPACITY + DEBUGGER_TEXT_CAPACITY * 2];
    u8    scratch_block[KB(32)];
    Arena scratch;
    b32   started;
};

// Starts the thread; `port` is raddbg's IPC port (DEBUGGER_IPC_PORT).
b32  debugger_sync_init(DebuggerSync* s, u16 port);
void debugger_sync_shutdown(DebuggerSync* s);
// Enabling starts a session with the raddbg that `debugger` (its command
// line prefix) runs: what is posted after it is sent even when it equals
// what an earlier session sent. Disabling drops what is pending and closes
// the session's connection.
void debugger_sync_enable(DebuggerSync* s, b32 enabled, String debugger);
// Posts the location raddbg should show; the newest one wins. A location
// equal to the one posted last is ignored. Returns 1 when it was posted.
b32  debugger_sync_post(DebuggerSync* s, String path, u32 line, u32 column);
// Queues placing or removing a breakpoint on a line. Returns 0 when no
// session runs, the queue is full or the path cannot be sent.
b32  debugger_sync_toggle_breakpoint(DebuggerSync* s, String path, u32 line);
