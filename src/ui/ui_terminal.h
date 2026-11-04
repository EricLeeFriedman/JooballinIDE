// ui_terminal.h - the terminal view: draws a TerminalScreen (terminal.h) and
// turns keys, typed text, pastes and the mouse into input for its program.
//
// Only the visible rows are drawn, with the code font, one cell per column.
// The view follows the screen until the wheel, the scroll bar or Shift+Page
// Up/Down scroll into the scrollback; typing returns to the screen. The
// scroll bar is always there (an empty track while there is no scrollback).
// Full-screen programs on the alternate screen have no scrollback: there the
// wheel sends them Up and Down, as Windows Terminal does. With the
// focus the view takes typed text and the keys a terminal sends (xterm's
// encoding, as Windows Terminal sends them through ConPTY), including Ctrl
// and Alt with letters, and leaves the application the keys it needs: Ctrl+
// Shift and Alt+Shift with letters, Ctrl+Alt, Ctrl with digits, plus and
// minus, Ctrl+`, F5 and F9. Like Windows Terminal, Ctrl+C copies when there
// is a selection (and is the interrupt otherwise), Ctrl+V, Ctrl+Shift+V and
// Shift+Insert paste, and a right click copies the selection or pastes. The
// mouse selects by dragging, a word by double click.
#pragma once

#include "ide/terminal.h"
#include "ui/ui.h"

struct UiTerminalView {
    u32 scroll_back;     // lines scrolled up into the scrollback (0: the screen)
    u64 pushed_seen;     // the screen's lines_pushed when drawn last
    b32 alternate_seen;  // the screen showed the alternate screen when drawn last
    // The selection, in lines counted from the first line the screen ever
    // had (lines_dropped + the line's index) and columns, both ends included.
    b32 selected;
    b32 dragging;
    u64 anchor_line, head_line;
    u32 anchor_column, head_column;
    u32 columns, rows;   // the size that fit when drawn last
};

struct UiTerminalResult {
    b32 resized;         // the screen got the size in view->columns x view->rows
    b32 pressed;         // the mouse was pressed in the view
    b32 typed;           // input was added
};

void ui_terminal_view_init(UiTerminalView* view);
// The bytes a key sends to the program (with the screen's modes), or 0 when
// the terminal leaves the key to the application or to typed text.
u32  ui_terminal_key_bytes(u32 key, u32 modifiers, u32 screen_modes, char* out, u32 capacity);
// Columns and rows of the code font that fit `r`.
void ui_terminal_fit(Ui* ui, UiRect r, u32* columns, u32* rows);
// Draws the screen in `r` (resizing it to what fits) and appends input for
// the program to out[*length], up to `capacity` bytes: what is typed with the
// focus, and the wheel's Up and Down on the alternate screen. A paste that
// does not fit is refused whole.
void ui_terminal(Ui* ui, UiId id, UiRect r, TerminalScreen* s, UiTerminalView* view, char* out, u32* length,
                 u32 capacity, UiTerminalResult* result);
// The selected text (lines end with "\r\n", except wrapped ones), copied
// into `out`; returns its length (whole lines, as many as fit).
u32  ui_terminal_selection_text(const TerminalScreen* s, const UiTerminalView* view, char* out, u32 capacity);
