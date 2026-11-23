// platform.h - the thin OS layer. Paths are UTF-8 Strings; implementations
// convert them to the native representation using caller supplied scratch
// memory, so the platform layer never allocates on its own.
#pragma once

#include "base/arena.h"

#if defined(_WIN32)
#define PATH_SEP '\\'
#define PATH_SEP_STR "\\"
#else
#define PATH_SEP '/'
#define PATH_SEP_STR "/"
#endif

// Reserves and commits one block of zeroed memory. Called once at start-up.
void* platform_alloc_block(u64 size);
void  platform_free_block(void* block, u64 size);

// Reads the whole file into `dest`. `scratch` is used temporarily for path
// conversion. Returns 0 if the file cannot be read or `dest` is full.
b32 platform_read_file(Arena* dest, Arena* scratch, String path, String* out_contents);
b32 platform_file_exists(Arena* scratch, String path);
b32 platform_directory_exists(Arena* scratch, String path);

// File size and an opaque last-write timestamp (equal timestamps mean the
// file was not modified, nothing more).
struct PlatformFileInfo {
    u64 size;
    u64 modified;
};
b32 platform_file_info(Arena* scratch, String path, PlatformFileInfo* out);

// Streaming file access for files that are read or written in pieces (the
// symbol cache). Reads and writes transfer exactly `size` bytes or fail.
struct PlatformFile { u64 handle; };
b32  platform_file_open_read(Arena* scratch, String path, PlatformFile* out, PlatformFileInfo* info);
// Creates or truncates `path` for writing.
b32  platform_file_create(Arena* scratch, String path, PlatformFile* out);
b32  platform_file_read(PlatformFile* file, void* dest, u64 size);
// Reads exactly `size` bytes at `offset` (the next platform_file_read
// continues after them).
b32  platform_file_read_at(PlatformFile* file, u64 offset, void* dest, u64 size);
b32  platform_file_write(PlatformFile* file, const void* data, u64 size);
void platform_file_close(PlatformFile* file);
// Creates a directory (hidden on Windows when `hidden`); succeeds if it
// already exists.
b32  platform_create_directory(Arena* scratch, String path, b32 hidden);
// Renames `from` to `to`, replacing `to` if it exists.
b32  platform_replace_file(Arena* scratch, String from, String to);
// Deletes a file; succeeds if it does not exist.
b32  platform_delete_file(Arena* scratch, String path);

typedef void (*PlatformDirVisitFn)(void* user, String name, b32 is_directory);
// Calls `visit` for every entry of `dir` except "." and "..". The `name`
// passed to `visit` is only valid during the call. All temporary memory
// (including the OS listing buffer) comes from `scratch`.
b32 platform_list_directory(Arena* scratch, String dir, PlatformDirVisitFn visit, void* user);

// Converts a possibly relative path to an absolute one (copied into `arena`).
String platform_absolute_path(Arena* arena, Arena* scratch, String path);

u64 platform_ticks(void);
f64 platform_ticks_to_ms(u64 ticks);

// Threads and semaphores. They are created once at start-up (thread stacks and
// kernel objects are the only OS resources besides the memory block), never
// while loading.
typedef void (*PlatformThreadFn)(void* data);
// The struct must stay alive (at a fixed address) until the thread is joined.
struct PlatformThread    { u64 handle; PlatformThreadFn fn; void* data; };
struct PlatformSemaphore { u64 handle; };
u32  platform_logical_processor_count(void);
b32  platform_thread_start(PlatformThread* thread, PlatformThreadFn fn, void* data);
void platform_thread_join(PlatformThread* thread);
b32  platform_semaphore_init(PlatformSemaphore* semaphore);
void platform_semaphore_signal(PlatformSemaphore* semaphore, u32 count);
void platform_semaphore_wait(PlatformSemaphore* semaphore);
// Waits at most `timeout_ms`; returns 1 when the semaphore was signaled.
b32  platform_semaphore_wait_ms(PlatformSemaphore* semaphore, u32 timeout_ms);
void platform_semaphore_destroy(PlatformSemaphore* semaphore);
void platform_yield(void);
void platform_sleep_ms(u32 ms);
// Lowers the priority of the calling thread (background content search).
void platform_thread_lower_priority(void);

// Directory change notifications. One thread owns a PlatformDirWatch: it
// watches up to PLATFORM_DIR_WATCH_MAX directory trees and sleeps until a
// file in one of them changes. The events and the notification buffers are
// made at start-up (platform_dir_watch_init); watching other trees only
// opens directories. Where notifications are not available
// (platform_posix.cpp) nothing is watched and the wait only wakes.
#define PLATFORM_DIR_WATCH_MAX    32
#define PLATFORM_DIR_WATCH_BUFFER KB(32)   // per tree, DWORD aligned
struct PlatformDirWatch {
    u64               dirs[PLATFORM_DIR_WATCH_MAX];     // 0: slot not watching
    u64               events[PLATFORM_DIR_WATCH_MAX];
    u64               io[PLATFORM_DIR_WATCH_MAX][2];    // the OS's I/O status of each slot
    u8*               buffers;                          // PLATFORM_DIR_WATCH_MAX * PLATFORM_DIR_WATCH_BUFFER
    PlatformSemaphore wake;
    u32               count;                            // slots in use (some may be 0)
};
// A changed file `name` (UTF-8, relative to tree `dir`, valid during the
// call). An empty name: changes were lost, anything in tree `dir` may have
// changed.
typedef void (*PlatformDirChangeFn)(void* user, u32 dir, String name);
u64  platform_dir_watch_memory_required(void);
b32  platform_dir_watch_init(PlatformDirWatch* w, Arena* arena);
// Watches `dirs` (and everything under them) instead of the trees before.
// Returns how many are watched; a tree that cannot be opened is skipped
// (its slot stays 0). Owning thread only.
u32  platform_dir_watch_set(PlatformDirWatch* w, Arena* scratch, const String* dirs, u32 count);
// Waits until files changed (calls `fn` for each, then returns 1), or
// platform_dir_watch_wake was called or `timeout_ms` passed (returns 0;
// PLATFORM_WAIT_FOREVER never times out). Owning thread only.
#define PLATFORM_WAIT_FOREVER 0xFFFFFFFFu
b32  platform_dir_watch_wait(PlatformDirWatch* w, Arena* scratch, PlatformDirChangeFn fn, void* user, u32 timeout_ms);
// Wakes the owning thread's wait (any thread).
void platform_dir_watch_wake(PlatformDirWatch* w);
// Stops watching and releases the events (after the owning thread ended).
void platform_dir_watch_destroy(PlatformDirWatch* w);

// Process memory counters used to verify that loading never asks the OS for
// memory: committed private bytes and the number of process heap bytes.
struct PlatformMemoryCounters {
    u64 private_bytes;
    u64 heap_bytes;
};
void platform_memory_counters(PlatformMemoryCounters* out);

// CPU time (user + kernel) consumed so far by this process and by the
// Microsoft Defender antimalware service (MsMpEng.exe), which scans every
// file a process opens. Differences between two samples show how much work
// the scanner did meanwhile. `scratch` holds the OS process list
// temporarily. Returns 0 when the times are unavailable; antimalware_running
// is 0 when the service is not running (or on platforms without it).
struct PlatformCpuUsage {
    u64 process_ms;
    u64 antimalware_ms;
    b32 antimalware_running;
};
b32 platform_cpu_usage(Arena* scratch, PlatformCpuUsage* out);

// Environment variables (UTF-8, copied into `arena`, which may be `scratch`).
// Returns 0 when unset.
b32 platform_environment(Arena* arena, Arena* scratch, const char* name, String* out);

// Command lines. platform_append_argument quotes one argument the way the
// platform's programs split their command lines (the Microsoft C runtime
// rules on Windows, the shell elsewhere) and appends it, after a space when
// the line is not empty. Returns 0 (leaving the line unchanged) when it does
// not fit `capacity` bytes including the terminator.
b32 platform_append_argument(char* line, u32* length, u32 capacity, String argument);

// Child processes. A command line is run as the platform starts programs
// (CreateProcess on Windows, the shell elsewhere). A process and every
// process it starts form a group: platform_process_kill ends all of them.
enum PlatformProcessFlags {
    // Standard output and error go to one pipe read with
    // platform_process_read; no window is shown. The group is ended when the
    // process handle is closed.
    PLATFORM_PROCESS_CAPTURE = 1,
    // A console program gets a window of its own that waits for a key after
    // the program ends (Windows), like Visual Studio's Start Without
    // Debugging. The group outlives the IDE.
    PLATFORM_PROCESS_PAUSE = 2,
    // A windowed program (File Explorer, Windows Terminal): no console window
    // is made for it (Windows).
    PLATFORM_PROCESS_GUI = 4,
    // With CAPTURE: standard input is a pipe the IDE writes with
    // platform_process_write (secrets go this way, never on the command
    // line, where other processes can read them). The program sees the end
    // of its input after platform_process_close_input. Without it the
    // input is empty.
    PLATFORM_PROCESS_INPUT = 8,
};
struct PlatformProcess {
    u64 process;
    u64 output;   // read end of the output pipe
    u64 input;    // write end of the input pipe (PLATFORM_PROCESS_INPUT)
    u64 group;    // Windows job object; process group on POSIX
    u32 flags;
    b32 exited;
    s32 exit_code;
};
// `working_dir` may be empty (the IDE's). The scratch arena holds the
// converted command line while the process starts.
b32  platform_process_start(PlatformProcess* p, Arena* scratch, String command_line, String working_dir, u32 flags);
// Waits up to `timeout_ms` for output and reads what is there. Returns the
// bytes read; *finished is set once the process has exited and its output
// is drained (output still held open by processes it started is not waited
// for).
u32  platform_process_read(PlatformProcess* p, void* buffer, u32 capacity, u32 timeout_ms, b32* finished);
// Returns 1 when the process has exited (waiting up to `timeout_ms`), with
// its exit code.
b32  platform_process_wait(PlatformProcess* p, u32 timeout_ms, s32* exit_code);
// Sends all of `data` to the input of a PLATFORM_PROCESS_INPUT process.
// Returns 0 when it cannot (the program closed its input or exited). A
// write larger than the pipe (64 KiB) waits for the program to read.
b32  platform_process_write(PlatformProcess* p, const void* data, u32 size);
// Closes the input pipe: the program reads the end of its input.
void platform_process_close_input(PlatformProcess* p);
// Ends the process and every process it started. Safe to call from another
// thread while one reads its output.
void platform_process_kill(PlatformProcess* p);
// Releases the handles (a captured group is ended).
void platform_process_close(PlatformProcess* p);

// Pseudo terminals: a program whose console (Windows' ConPTY) or terminal
// (a pty elsewhere) the IDE draws. What platform_terminal_write sends
// arrives as typed input (VT key sequences); what the program shows comes
// out of platform_terminal_read as VT text. The program and every process it
// starts form a group that ends with the terminal.
struct PlatformTerminal {
    u64 process;
    u64 input;     // write end of the input pipe (POSIX: the pty master)
    u64 output;    // read end of the output pipe (POSIX: the pty master)
    u64 console;   // the pseudo console (Windows)
    u64 group;     // Windows job object; process group on POSIX
};
// Starts `command_line` (run as platform_process_start runs it) in
// `working_dir` (may be empty: the IDE's) on a terminal of columns x rows.
// The scratch arena holds conversions while it starts. Returns 0 when it
// cannot start (on Windows also before Windows 10 version 1809, which has no
// ConPTY).
b32  platform_terminal_start(PlatformTerminal* t, Arena* scratch, String command_line, String working_dir,
                             u32 columns, u32 rows);
// Waits for output and reads what is there. Returns 0 once the terminal is
// closed (platform_terminal_hangup) and everything it showed was read.
u32  platform_terminal_read(PlatformTerminal* t, void* buffer, u32 capacity);
// Sends all of `data` as input. Returns 0 when the terminal is gone.
b32  platform_terminal_write(PlatformTerminal* t, const void* data, u32 size);
void platform_terminal_resize(PlatformTerminal* t, u32 columns, u32 rows);
// Waits until the program exits; returns its exit code.
s32  platform_terminal_wait(PlatformTerminal* t);
// Ends the program and every process it started (the wait returns).
void platform_terminal_kill(PlatformTerminal* t);
// Closes the terminal after the program exited: what still runs on it ends
// and the reads end after the rest of the output.
void platform_terminal_hangup(PlatformTerminal* t);
// Releases the handles, once the reads ended.
void platform_terminal_close(PlatformTerminal* t);

// The directory holding the running executable (copied into `arena`).
b32 platform_executable_directory(Arena* arena, Arena* scratch, String* out);
// The running executable's full path (copied into `arena`).
b32 platform_executable_path(Arena* arena, Arena* scratch, String* out);

// TCP sockets on the loopback interface (127.0.0.1), used to drive another
// program (the RAD Debugger's IPC port). Calls block for at most their
// timeout.
struct PlatformSocket {
    u64 handle;
    b32 open;
};
// Connects to 127.0.0.1:`port`. Returns 0 when nothing listens there or the
// connection is not made within `timeout_ms`.
b32  platform_socket_connect_local(PlatformSocket* s, u16 port, u32 timeout_ms);
// Listens on 127.0.0.1:`port` (port 0 picks a free one, reported in *bound).
b32  platform_socket_listen_local(PlatformSocket* s, u16 port, u16* bound);
// Waits up to `timeout_ms` for a connection to a listening socket.
b32  platform_socket_accept(PlatformSocket* listener, PlatformSocket* out, u32 timeout_ms);
// Sends all of `data`. Returns 0 when the connection fails.
b32  platform_socket_send(PlatformSocket* s, const void* data, u32 size);
// Waits up to `timeout_ms` for data and reads what is there (at most
// `capacity` bytes). Returns the bytes read; *closed is set when the peer
// closed the connection or it failed.
u32  platform_socket_receive(PlatformSocket* s, void* buffer, u32 capacity, u32 timeout_ms, b32* closed);
void platform_socket_close(PlatformSocket* s);
