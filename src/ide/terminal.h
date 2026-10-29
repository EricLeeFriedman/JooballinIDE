// terminal.h - the integrated terminal: a shell (PowerShell on Windows) on a
// pseudo terminal, and the screen its output draws.
//
// TerminalScreen is a terminal emulator: it reads the VT (xterm) text a
// program writes and keeps the grid of character cells it describes, with a
// scrollback of the lines that scrolled off the top and an alternate screen
// for full-screen programs. It understands what Windows' ConPTY writes and
// what shells and common programs use: UTF-8, the C0 controls, cursor
// movement and saving, erasing, inserting and deleting characters and lines,
// scroll regions, SGR colors (16, 256 and 24-bit) and attributes, autowrap,
// the alternate screen, cursor visibility, application cursor keys and
// bracketed paste. Wide (East Asian, emoji) characters take two cells.
// Anything else is skipped. Queries the program sends (device status and
// attributes) are answered through `answer`, which the caller passes back to
// the program as input.
//
// The screen's storage is carved once at init; feeding it never allocates.
// Every column is stored up to the capacity, so narrowing and widening the
// screen again shows what was there. When the scrollback is full the oldest
// line goes. Bad input never reads or writes out of bounds: parameters are
// clamped and positions stay on the screen.
//
// TerminalRunner runs the shell on a pseudo terminal (ConPTY on Windows, a
// pty elsewhere) with three threads created at init: one starts, resizes and
// ends the shell and writes the input the UI queues, one reads its output
// into a ring the UI drains, and one waits for it to exit. The UI thread
// never waits on the shell: it posts requests and polls.
#pragma once

#include "base/platform.h"

// Cell attributes, stored above the 21 bits of the code point.
enum TerminalAttribute {
    TERMINAL_BOLD = 1u << 21,
    TERMINAL_FAINT = 1u << 22,
    TERMINAL_ITALIC = 1u << 23,
    TERMINAL_UNDERLINE = 1u << 24,
    TERMINAL_INVERSE = 1u << 25,
    TERMINAL_HIDDEN = 1u << 26,
    TERMINAL_STRIKE = 1u << 27,
    TERMINAL_WIDE = 1u << 28,       // the first cell of a two cell character
    TERMINAL_WIDE_TAIL = 1u << 29,  // the second cell of one (no character of its own)
};
#define TERMINAL_CODE_POINT_MASK 0x1FFFFFu
#define TERMINAL_ATTRIBUTE_MASK (TERMINAL_BOLD | TERMINAL_FAINT | TERMINAL_ITALIC | TERMINAL_UNDERLINE | \
                                 TERMINAL_INVERSE | TERMINAL_HIDDEN | TERMINAL_STRIKE)

// Colors: 0 is the default color, 1 + n is palette color n (0-255) and
// TERMINAL_COLOR_RGB | rrrrrgggggbbbbb a 24-bit color kept at 5 bits each.
#define TERMINAL_COLOR_DEFAULT 0
#define TERMINAL_COLOR_RGB 0x8000u

struct TerminalCell {
    u32 ch;   // code point | TerminalAttribute bits (0: an empty cell)
    u16 fg;
    u16 bg;
};

enum TerminalLineFlags {
    TERMINAL_LINE_WRAPPED = 1,   // continues on the next line (autowrap)
};

// Private modes the program set.
enum TerminalMode {
    TERMINAL_MODE_CURSOR_KEYS = 1,      // DECCKM: arrows send ESC O A
    TERMINAL_MODE_HIDE_CURSOR = 2,      // DECTCEM off
    TERMINAL_MODE_BRACKETED_PASTE = 4,  // 2004: pastes are framed
    TERMINAL_MODE_NO_AUTOWRAP = 8,      // DECAWM off
    TERMINAL_MODE_ORIGIN = 16,          // DECOM: rows count from the scroll region
};

#define TERMINAL_MAX_PARAMS 16
#define TERMINAL_ANSWER_CAPACITY 256

struct TerminalCursor {
    u32 x, y;
    u32 attributes;
    u16 fg, bg;
    b32 wrap_pending;   // the last column was written: the next character wraps
    b32 origin;
};

struct TerminalScreen {
    u32 columns, rows;           // the visible size
    u32 max_columns, max_rows;   // capacities
    // The main screen: a ring of lines, the screen's being the last `rows`.
    TerminalCell* lines;         // line_capacity * max_columns
    u8*  line_flags;
    u32  line_capacity;          // scrollback + max_rows
    u32  line_first;             // ring index of the oldest line
    u32  line_count;             // lines in use (>= rows)
    u64  lines_dropped;          // lines the full ring let go, ever
    u64  lines_pushed;           // lines that moved into the scrollback, ever
    // The alternate screen (no scrollback).
    TerminalCell* alt;           // max_rows * max_columns
    u8*  alt_flags;
    b32  alternate;              // the alternate screen is shown

    TerminalCursor cursor;
    TerminalCursor saved;        // DECSC / the cursor 1049 saves
    u32  scroll_top, scroll_bottom;   // the scroll region (rows, inclusive)
    u32  modes;                  // TerminalMode
    u32  version;                // changes whenever what is shown changes

    // The parser.
    u32  state;
    u32  utf8_code;
    u32  utf8_left;
    u32  utf8_min;               // the smallest code point the sequence may encode
    u32  params[TERMINAL_MAX_PARAMS];
    u32  param_count;
    b32  param_started;
    char private_marker;         // '?', '>', '=' or '<' (0: none)
    char intermediate;           // the last intermediate byte (0: none)

    // Replies to queries, for the program's input.
    char answer[TERMINAL_ANSWER_CAPACITY];
    u32  answer_length;
};

u64  terminal_screen_memory_required(u32 max_columns, u32 max_rows, u32 scrollback);
// Carves the storage from `arena`; the screen starts empty at the given
// size (clamped to the capacities, at least 1 x 1).
b32  terminal_screen_init(TerminalScreen* s, Arena* arena, u32 max_columns, u32 max_rows, u32 scrollback,
                          u32 columns, u32 rows);
// Clears everything (screen, scrollback, modes, parser) keeping the size.
void terminal_screen_reset(TerminalScreen* s);
// Changes the visible size (clamped). Narrowing keeps the cells; a lower
// screen keeps the cursor's line, moving lines above into the scrollback.
void terminal_screen_resize(TerminalScreen* s, u32 columns, u32 rows);
// Interprets output of the program.
void terminal_screen_feed(TerminalScreen* s, const char* data, u32 size);

// Lines of the scrollback (above the screen's first row).
inline u32 terminal_scrollback_count(const TerminalScreen* s) {
    return s->alternate ? 0 : s->line_count - s->rows;
}
// A line by index, counting from the oldest scrollback line: indexes below
// terminal_scrollback_count are the scrollback, the screen's rows follow.
// Its `max_columns` cells (null for an index past the end).
const TerminalCell* terminal_line(const TerminalScreen* s, u32 index, u8* flags);
// Row `row` of the screen shown.
inline const TerminalCell* terminal_row(const TerminalScreen* s, u32 row) {
    return terminal_line(s, terminal_scrollback_count(s) + row, 0);
}
// The text of cells [from, to) of a line as UTF-8 (wide characters once,
// empty cells as spaces). Returns the bytes written (whole characters only).
u32  terminal_line_text(const TerminalScreen* s, u32 index, u32 from, u32 to, char* out, u32 capacity);
// Columns a code point takes: 0 (combining marks), 1 or 2.
u32  terminal_char_width(u32 code_point);
// The RGBA (DRAW_RGBA order) of a color that is not the default one, from
// the 16 color `palette` and the 256 color cube and grays.
u32  terminal_color_rgba(u16 color, const u32* palette16);

// ---------------------------------------------------------------------------
// The shell.

// The command line that starts the default shell: PowerShell 7 (pwsh.exe)
// when it is on `path_list` (the PATH variable), else Windows PowerShell
// under `system_root` (%SystemRoot%), both with -NoLogo; elsewhere /bin/sh.
// Returns 0 when it does not fit `capacity` bytes including the terminator.
b32  terminal_shell_command(Arena* scratch, String path_list, String system_root, char* out, u32 capacity);

enum TerminalState {
    TERMINAL_IDLE = 0,       // nothing started yet
    TERMINAL_STARTING,
    TERMINAL_RUNNING,
    TERMINAL_EXITED,         // the shell ended (exit_code)
    TERMINAL_FAILED,         // it could not start (the output says why)
};

#define TERMINAL_OUTPUT_RING MB(1)
#define TERMINAL_INPUT_RING KB(64)
#define TERMINAL_COMMAND_CAPACITY 4096
#define TERMINAL_PATH_CAPACITY 4096
#define TERMINAL_SCRATCH_CAPACITY KB(256)

typedef void (*TerminalNotifyFn)(void* user);

struct TerminalRunner {
    PlatformThread    control;     // starts, resizes, ends; writes input
    PlatformThread    reader;
    PlatformThread    watcher;
    PlatformSemaphore control_wake;
    PlatformSemaphore reader_wake;
    PlatformSemaphore watcher_wake;
    PlatformSemaphore reader_done;
    PlatformSemaphore ended;       // a session's threads are done with it
    volatile u32      quit;
    volatile u32      state;       // TerminalState
    volatile u32      exit_code;
    volatile u32      session;     // counts sessions started
    volatile u64      session_head;   // where the output of the newest session starts in the ring
    TerminalNotifyFn  notify;      // called on a runner thread when output arrives or the state changes
    void*             user;
    volatile u32      notify_pending;

    // The pseudo terminal; the control and watcher threads share it.
    PlatformTerminal  pty;
    volatile u32      pty_lock;
    volatile u32      pty_live;

    // Requests from the UI.
    volatile u32      request_lock;
    volatile u32      start_pending;
    volatile u32      resize_pending;
    char              command[TERMINAL_COMMAND_CAPACITY];   // "" for the default shell
    char              directory[TERMINAL_PATH_CAPACITY];
    u32               columns, rows;

    // Output: written by the reader, drained by the UI.
    char*        output;
    volatile u64 output_head;
    volatile u64 output_tail;
    // Input: written by the UI, drained by the control thread.
    char*        input;
    volatile u64 input_head;
    volatile u64 input_tail;
    char*        chunk;        // TERMINAL_INPUT_RING: the control thread's copy
    char*        read_buffer;  // KB(16): the reader's

    Arena        scratch;      // the control thread's
    b32          started;
};

u64  terminal_runner_memory_required(void);
// Carves the buffers from `arena` and starts the threads.
b32  terminal_runner_init(TerminalRunner* r, Arena* arena, TerminalNotifyFn notify, void* user);
// Starts a shell in `directory` (may be empty: the IDE's) on a terminal of
// columns x rows, ending the one that runs. `command` is a command line, or
// empty for the default shell (terminal_shell_command). Returns 0 when the
// command or directory is too long.
b32  terminal_runner_start(TerminalRunner* r, String command, String directory, u32 columns, u32 rows);
void terminal_runner_resize(TerminalRunner* r, u32 columns, u32 rows);
// Queues input for the shell. All of it or nothing: returns 0 when it does
// not fit what is still waiting to be written.
b32  terminal_runner_write(TerminalRunner* r, const char* data, u32 size);
// Moves output into `out`; returns the bytes copied. When a newer session
// started since *session, what is left of the older one's output is dropped,
// *session is updated and *restarted set (the screen starts over).
u32  terminal_runner_read(TerminalRunner* r, char* out, u32 capacity, u32* session, b32* restarted);
// Whether output is waiting.
b32  terminal_runner_pending(TerminalRunner* r);
// Called by the UI before draining: the next output notifies again.
inline void terminal_runner_notified(TerminalRunner* r) { atomic_store_u32(&r->notify_pending, 0); }
inline u32  terminal_runner_state(TerminalRunner* r) { return atomic_load_u32(&r->state); }
