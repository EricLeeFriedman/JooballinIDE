// ui_editor.h - the code editor view: draws an EditorBuffer and edits it.
//
// Only visible lines are drawn: line numbers, syntax colors (from a caller
// supplied byte -> SyntaxKind array), selections of every caret, find
// matches and carets. With the focus the view takes typed text and the
// editing keys of Visual Studio:
//   arrows, Home, End, Page Up/Down (Shift selects, Ctrl moves by words and
//   to the document's ends), Backspace and Delete (Ctrl: words), Enter (keeps
//   the indentation), Tab and Shift+Tab (indent and outdent), Ctrl+A,
//   Ctrl+C, Ctrl+X, Ctrl+V (one line per caret when the counts match),
//   Ctrl+Z, Ctrl+Y and Ctrl+Shift+Z, Alt+Shift+arrows (column selection),
//   Ctrl+Alt+Up/Down (a caret above or below), Escape (one caret).
// The mouse places carets, drags selections (Alt drags a column), selects
// words on double click and adds carets with Ctrl+Alt+click. The wheel
// scrolls (Shift+wheel sideways). Ctrl+Space never types a space.
//
// Hooks let an assistant such as code completion (ui_completion.h) see the
// keys first and follow the typing, in typing order.
#pragma once

#include "editor.h"
#include "ui.h"

struct UiEditorHooks {
    void* user;
    // A key before the view handles it; returns 1 when it was used.
    b32 (*key)(void* user, Ui* ui, EditorBuffer* e, const UiKeyEvent* key);
    // After the view handled `key`, or inserted the typed `codepoint` (key 0).
    void (*after)(void* user, Ui* ui, EditorBuffer* e, u16 key, u32 codepoint);
};

struct UiEditorView {
    f32 scroll_x;          // pixels
    f32 scroll_y;
    f32 content_width;     // widest line drawn so far
    b32 reveal;            // scroll the primary caret into view in the next frame
    b32 dragging;
    b32 column_drag;
    u32 drag_line;         // where a drag started
    f32 drag_x;            // text x where a column drag started
    u32 drag_anchor;       // anchor of a plain drag
    b32 column_keys;       // Alt+Shift+arrows extend a column selection
    u32 column_anchor_line;
    f32 column_anchor_x;
    u32 column_head_line;
    f32 column_head_x;
    u32 visible_lines;     // from the last frame
    String find;           // matches of this text are highlighted
    b32 read_only;         // carets move and copy, nothing edits
    UiEditorHooks hooks;   // optional (zeroed by ui_editor_view_init)
};

struct UiEditorResult {
    b32 changed;           // the text changed
    b32 context;           // the context menu was asked for, at (context_x, context_y)
    f32 context_x;
    f32 context_y;
    b32 pressed;           // the mouse was pressed in the text
    b32 caret_visible;     // the primary caret's line is on screen ...
    f32 caret_x;           // ... with the caret drawn here
    f32 caret_y;           // top of its line
    f32 line_height;
};

void ui_editor_view_init(UiEditorView* view);
// `kinds` (may be null) holds a SyntaxKind per byte of the text for the
// first `kinds_length` bytes.
void ui_editor(Ui* ui, UiId id, UiRect r, EditorBuffer* e, UiEditorView* view, const u8* kinds, u32 kinds_length,
               UiEditorResult* out);
// The layout the view uses (the code font), for callers that move carets.
EditorLayout ui_editor_layout(Ui* ui);
// Clipboard commands as the view runs them (for menus): copy the selections
// (or whole lines), paste with the document's line breaks.
void ui_editor_copy(Ui* ui, EditorBuffer* e);
b32  ui_editor_paste(Ui* ui, EditorBuffer* e);
