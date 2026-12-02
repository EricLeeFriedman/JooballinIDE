// editor.h - the text editor's document model.
//
// A document is a gap buffer of UTF-8 bytes with a line index, a set of
// carets (multi-cursor editing and column selections) and an undo log. All
// arrays are carved from an arena with fixed capacities when the editor
// starts; editing never allocates. Edits that do not fit (text, lines or
// carets) are refused as a whole and leave the document unchanged.
//
// Positions are byte offsets into the text and always fall on character
// boundaries. Carets are kept sorted and never overlap: commands that make
// two carets touch merge them.
//
// Every edit is recorded for undo. Edits made by one command form a group
// that undoes as one; typing continues the previous group while the carets
// stay where the last character went. When the log is full the oldest
// groups are dropped.
//
// Moving up and down needs pixel positions, which depend on the font: the
// caller passes an EditorLayout that measures a line's text.
#pragma once

#include "base/base.h"
#include "base/arena.h"

#define EDITOR_MAX_CARETS 1024
#define EDITOR_SCRATCH 64
#define EDITOR_INDENT_WIDTH 4         // spaces in one level of indentation
#define EDITOR_BRACKET_SCAN KB(256)   // bytes a typed closing bracket looks back for its opener

struct EditorCaret {
    u32 head;      // where the caret is drawn
    u32 anchor;    // other end of the selection (== head: none)
    f32 goal_x;    // pixels: the column kept while moving up and down (< 0: none)
};

struct EditorUndo {
    u32 position;
    u32 removed;   // bytes that were removed at `position`
    u32 inserted;  // bytes that were inserted there
    u32 text;      // offset in the undo text: removed bytes, then inserted bytes
    u32 group;
};

enum EditorGroupKind {
    EDITOR_GROUP_OTHER = 0,
    EDITOR_GROUP_TYPING,
    EDITOR_GROUP_DELETING,
};

struct EditorBuffer {
    // Text: [0, gap_start) and [gap_end, capacity) of `data`.
    char* data;
    u32   capacity;
    u32   gap_start;
    u32   gap_end;

    // Logical offset of the first byte of each line.
    u32*  line_starts;
    u32   line_count;
    u32   line_capacity;

    EditorCaret* carets;     // sorted by position, non overlapping
    u32   caret_count;
    u32   primary;           // the caret that scrolls into view and anchors column selections

    EditorUndo* undo;
    u32   undo_count;        // records in the log
    u32   undo_position;     // records [0, undo_position) are done; the rest can be redone
    u32   undo_capacity;
    char* undo_text;
    u32   undo_text_used;
    u32   undo_text_capacity;
    u32   group;             // group of the newest edit
    u32   group_kind;        // EditorGroupKind of the newest group
    b32   group_open;        // the next typing may join the newest group
    u32   saved_position;    // undo_position when the text was saved, or INVALID_INDEX

    u32   version;           // changes whenever the text changes
    b32   overflowed;        // an edit was refused for lack of space
    b32   crlf;              // line breaks inserted are "\r\n" (the file's first break was)
    char* scratch;           // EDITOR_SCRATCH bytes per caret for texts commands build
};

// Measures text for vertical motion and column selections.
struct EditorLayout {
    void* user;
    f32 (*x_of)(void* user, String line, u32 byte);   // pixels from the line start to `byte`
    u32 (*hit)(void* user, String line, f32 x);        // byte nearest to `x`
};

u64  editor_memory_required(u32 text_capacity, u32 line_capacity, u32 undo_records, u32 undo_text);
b32  editor_init(EditorBuffer* e, Arena* arena, u32 text_capacity, u32 line_capacity, u32 undo_records,
                 u32 undo_text);
// Replaces the whole text (a newly opened file): one caret at the start, no
// undo, saved. Returns 0 when it does not fit.
b32  editor_set_text(EditorBuffer* e, String text);
// Appends text at the end like an output log: no undo, and when it does not
// fit the oldest lines are dropped (only the newest lines of a text larger
// than half the buffer are kept). Carets keep their place in the remaining
// text. Returns the bytes dropped from the start.
u32  editor_append(EditorBuffer* e, String text);

// ---------------------------------------------------------------------------
// Reading.

inline u32 editor_length(const EditorBuffer* e) { return e->capacity - (e->gap_end - e->gap_start); }
char editor_byte(const EditorBuffer* e, u32 position);
// Copies [from, to) into `out` (which must hold to - from bytes).
void editor_copy(const EditorBuffer* e, u32 from, u32 to, char* out);
u32  editor_line_of(const EditorBuffer* e, u32 position);
u32  editor_line_start(const EditorBuffer* e, u32 line);
// End of the line's text (before its line break; "\r\n" counts as a break).
u32  editor_line_end(const EditorBuffer* e, u32 line);
// The text of a line without its line break, contiguous (the gap is moved
// out of the way when it splits the line). Valid until the next edit.
String editor_line(EditorBuffer* e, u32 line);
// The whole text, contiguous (moves the gap to the end).
String editor_text(EditorBuffer* e);
inline b32 editor_dirty(const EditorBuffer* e) { return e->undo_position != e->saved_position; }
inline String editor_line_break(const EditorBuffer* e) { return e->crlf ? STR("\r\n") : STR("\n"); }
inline void editor_mark_saved(EditorBuffer* e) { e->saved_position = e->undo_position; e->group_open = 0; }
inline b32 editor_has_selection(const EditorCaret* c) { return c->head != c->anchor; }
inline u32 editor_caret_start(const EditorCaret* c) { return MIN(c->head, c->anchor); }
inline u32 editor_caret_end(const EditorCaret* c) { return MAX(c->head, c->anchor); }

// Character boundaries and words (letters, digits, '_' and non-ASCII form
// words; spaces and punctuation separate them).
u32  editor_next_char(const EditorBuffer* e, u32 position);
u32  editor_prev_char(const EditorBuffer* e, u32 position);
u32  editor_word_right(const EditorBuffer* e, u32 position);
u32  editor_word_left(const EditorBuffer* e, u32 position);
// The word around `position` ([*from, *to)); empty when there is none.
void editor_word_at(const EditorBuffer* e, u32 position, u32* from, u32* to);

// ---------------------------------------------------------------------------
// Carets.

void editor_set_caret(EditorBuffer* e, u32 head, u32 anchor);
// Adds a caret (Alt+click); it becomes the primary one. Returns 0 when the
// caret table is full.
b32  editor_add_caret(EditorBuffer* e, u32 head, u32 anchor);
// Keeps only the primary caret (Escape).
void editor_single_caret(EditorBuffer* e);
void editor_select_all(EditorBuffer* e);
// A rectangle of carets from the anchor's line and x to the head's line and
// x, one per line (Alt+drag, Alt+Shift+arrows).
void editor_column_select(EditorBuffer* e, u32 anchor_line, f32 anchor_x, u32 head_line, f32 head_x,
                          const EditorLayout* layout);
// Sorts the carets and merges those that touch.
void editor_normalize(EditorBuffer* e);

enum EditorMotion {
    EDITOR_MOVE_LEFT = 0,
    EDITOR_MOVE_RIGHT,
    EDITOR_MOVE_WORD_LEFT,
    EDITOR_MOVE_WORD_RIGHT,
    EDITOR_MOVE_HOME,          // first non-blank character, then the line start
    EDITOR_MOVE_END,
    EDITOR_MOVE_UP,
    EDITOR_MOVE_DOWN,
    EDITOR_MOVE_PAGE_UP,       // by `lines`
    EDITOR_MOVE_PAGE_DOWN,
    EDITOR_MOVE_DOCUMENT_START,
    EDITOR_MOVE_DOCUMENT_END,
};

// Moves every caret; with `select` the anchors stay. Without it, Left and
// Right first collapse a selection to its start or end.
void editor_move(EditorBuffer* e, u32 motion, b32 select, u32 lines, const EditorLayout* layout);
// Adds a caret on the line above or below the primary one (Ctrl+Alt+arrows).
void editor_add_caret_vertical(EditorBuffer* e, b32 down, const EditorLayout* layout);

// ---------------------------------------------------------------------------
// Editing. Each call is one undo group (typing may join the previous one).

// Replaces every selection with `text` (or inserts it at every caret).
b32  editor_insert(EditorBuffer* e, String text);
// Pastes: when the text has as many lines as there are carets, each caret
// gets its own line; otherwise every caret gets all of it. Line breaks in
// `text` should already be the document's (editor_line_break).
b32  editor_paste(EditorBuffer* e, String text);
// Types `text` at every caret (editor_insert). A closing bracket (`}`, `)`
// or `]`) typed where only blanks precede it on its line also replaces those
// blanks with the indentation of the line holding its opening bracket.
// Literals and comments are skipped while matching; an opener further back
// than EDITOR_BRACKET_SCAN bytes (for all carets together) is not looked for,
// and nothing moves when the line above looks like the inside of a block
// comment (" * text" or an unclosed "/*").
b32  editor_type(EditorBuffer* e, String text);
// Inserts a line break that keeps the current line's indentation. After an
// opening brace (the last code character before the caret) the new line is
// indented one level deeper (a tab when the line is indented with tabs,
// otherwise EDITOR_INDENT_WIDTH spaces), and a closing brace right after the
// caret moves to its own line below at the original indentation. Lines that
// look like the inside of a block comment get no extra level, and neither do
// lines whose check would read more than EDITOR_BRACKET_SCAN bytes (for all
// carets together).
b32  editor_newline(EditorBuffer* e);
// Backspace / Delete (a word with `word`). A selection is deleted instead.
b32  editor_delete(EditorBuffer* e, b32 forward, b32 word);
// The selected text of every caret, one per line (or each caret's whole
// line when nothing is selected), into `out`. Returns the bytes needed.
u32  editor_copy_selection(EditorBuffer* e, char* out, u32 capacity, b32* whole_lines);
// Deletes the selections (or the carets' whole lines when nothing is
// selected, like Ctrl+X in Visual Studio).
b32  editor_cut(EditorBuffer* e);
// Inserts (or removes, with `outdent`) one level of indentation at the start
// of every line touched by a selection, however many lines that is, as one
// undo step (refused whole when the text would not fit); without selections
// Tab inserts spaces up to the next tab stop.
b32  editor_indent(EditorBuffer* e, b32 outdent, u32 tab_size);

// Finding text: ASCII case-insensitive literal matches. Returns the start of
// the first match at or after `from` (forward) or the last one starting
// before `from` (backward), wrapping around the document; INVALID_INDEX when
// there is none.
u32  editor_find(const EditorBuffer* e, String needle, u32 from, b32 forward);
// Matches of `needle` in the whole document (counting at most `limit`).
u32  editor_count_matches(const EditorBuffer* e, String needle, u32 limit);

// Replaces `count` ranges of `length` bytes, starting at `starts`
// (ascending, apart, inside the text), with `text` as one undo group
// (Rename). Carets inside a range end up after its new text. Returns 0,
// changing nothing, when the ranges are not valid or the result does not fit.
b32  editor_replace_ranges(EditorBuffer* e, const u32* starts, u32 count, u32 length, String text);

b32  editor_undo(EditorBuffer* e);
b32  editor_redo(EditorBuffer* e);
// Ends typing coalescing (the caret moved, the document was saved, ...).
inline void editor_close_group(EditorBuffer* e) { e->group_open = 0; }
