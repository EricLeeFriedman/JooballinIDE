// tests_editor.cpp - tests of the text editor: editing, carets, lines, undo.
#include "tests.h"

// ---------------------------------------------------------------------------
// Editor

// Monospace layout for the editor tests: 10 px per byte, tabs to 4 columns.
static f32 test_x_of(void* user, String line, u32 byte) {
    (void)user;
    u32 column = 0;
    for (u32 i = 0; i < byte && i < line.len; ++i) column = line.data[i] == '\t' ? (column / 4 + 1) * 4 : column + 1;
    return (f32)column * 10.0f;
}

static u32 test_hit(void* user, String line, f32 x) {
    for (u32 i = 0; i <= line.len; ++i) {
        f32 here = test_x_of(user, line, i);
        f32 next = i < line.len ? test_x_of(user, line, i + 1) : here;
        if (x < (here + next) * 0.5f || i == line.len) return i;
    }
    return line.len;
}

static const EditorLayout g_test_layout = { 0, test_x_of, test_hit };

static b32 editor_is(EditorBuffer* e, const char* text) {
    return editor_text(e) == str_cstr(text);
}

// The line index must match the text after every edit.
static b32 editor_lines_ok(EditorBuffer* e) {
    String text = editor_text(e);
    u32 line = 0;
    if (e->line_starts[0] != 0) return 0;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n' && (++line >= e->line_count || e->line_starts[line] != i + 1)) return 0;
    }
    return line + 1 == e->line_count;
}

static void test_editor_basics(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_memory_required(4096, 256, 64, 4096) <= MB(4));
    CHECK(editor_init(&e, &arena, 4096, 256, 64, 4096));
    CHECK(editor_length(&e) == 0 && e.line_count == 1 && !editor_dirty(&e));
    CHECK(editor_set_text(&e, STR("int main() {\r\n    return 0;\r\n}")));
    CHECK(e.crlf && e.line_count == 3 && editor_lines_ok(&e));
    CHECK(editor_line(&e, 1) == STR("    return 0;") && editor_line(&e, 2) == STR("}"));
    CHECK(editor_line_end(&e, 0) == 12 && editor_line_start(&e, 1) == 14 && editor_line_of(&e, 13) == 0);

    // Typing coalesces into one undo group; moving the caret ends it.
    editor_set_caret(&e, 12, 12);
    CHECK(editor_insert(&e, STR(" "))  && editor_insert(&e, STR("/")) && editor_insert(&e, STR("/")));
    CHECK(editor_line(&e, 0) == STR("int main() { //") && editor_dirty(&e) && editor_lines_ok(&e));
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);
    CHECK(editor_insert(&e, STR("x")));
    CHECK(editor_undo(&e) && editor_line(&e, 0) == STR("int main() { //") && e.carets[0].head == 0);
    CHECK(editor_undo(&e) && editor_is(&e, "int main() {\r\n    return 0;\r\n}") && e.carets[0].head == 12);
    CHECK(!editor_dirty(&e) && !editor_undo(&e));
    CHECK(editor_redo(&e) && editor_line(&e, 0) == STR("int main() { //") && e.carets[0].head == 15);
    CHECK(editor_redo(&e) && editor_line(&e, 0) == STR("xint main() { //") && !editor_redo(&e));
    editor_mark_saved(&e);
    CHECK(!editor_dirty(&e));
    CHECK(editor_undo(&e) && editor_dirty(&e) && editor_redo(&e) && !editor_dirty(&e));

    // A new line keeps the indentation and uses the file's line breaks.
    editor_set_caret(&e, editor_line_end(&e, 1), editor_line_end(&e, 1));
    CHECK(editor_newline(&e) && editor_line(&e, 2) == STR("    ") && e.line_count == 4 && editor_lines_ok(&e));
    CHECK(editor_byte(&e, editor_line_end(&e, 1)) == '\r');
    CHECK(editor_insert(&e, STR("x++;")) && editor_line(&e, 2) == STR("    x++;"));
    // Backspace and Delete, by character and by word; CRLF is one character.
    CHECK(editor_delete(&e, 0, 1) && editor_line(&e, 2) == STR("    x") && editor_lines_ok(&e));
    editor_set_caret(&e, editor_line_start(&e, 2), editor_line_start(&e, 2));
    CHECK(editor_delete(&e, 0, 0) && e.line_count == 3 && editor_line(&e, 1) == STR("    return 0;    x"));
    CHECK(editor_lines_ok(&e));
    CHECK(editor_delete(&e, 1, 0) && editor_line(&e, 1) == STR("    return 0;   x"));
    // Selections are replaced and deleted as a whole.
    editor_set_caret(&e, 1, 4);
    CHECK(editor_insert(&e, STR("long")) && editor_line(&e, 0) == STR("xlong main() { //"));
    CHECK(e.carets[0].head == 5 && e.carets[0].anchor == 5);
    editor_select_all(&e);
    CHECK(editor_delete(&e, 0, 0) && editor_length(&e) == 0 && e.line_count == 1);
    CHECK(editor_undo(&e) && e.line_count == 3 && editor_lines_ok(&e));

    // Words, Home (smart) and End.
    CHECK(editor_set_text(&e, STR("  foo_bar(baz, 42);\nnext")));
    editor_set_caret(&e, 0, 0);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 2);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 9);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 1, 0, &g_test_layout);
    CHECK(e.carets[0].head == 10 && e.carets[0].anchor == 9);
    editor_move(&e, EDITOR_MOVE_END, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 19);
    editor_move(&e, EDITOR_MOVE_WORD_RIGHT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 20);   // stops at the line break
    editor_move(&e, EDITOR_MOVE_WORD_LEFT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 19);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 2);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);
    u32 from, to;
    editor_word_at(&e, 5, &from, &to);
    CHECK(from == 2 && to == 9);
    editor_word_at(&e, 9, &from, &to);
    CHECK(from == 2 && to == 9);   // right after a word still means it
    editor_word_at(&e, 14, &from, &to);
    CHECK(from == 14 && to == 14);

    // Up and down keep the pixel column across short lines and tabs.
    CHECK(editor_set_text(&e, STR("abcdefgh\nab\n\tcdefgh")));
    editor_set_caret(&e, 6, 6);
    editor_move(&e, EDITOR_MOVE_DOWN, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 11);   // end of "ab"
    editor_move(&e, EDITOR_MOVE_DOWN, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 15);   // x 60 after the tab (x 40): "cd|"
    editor_move(&e, EDITOR_MOVE_UP, 1, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_UP, 1, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6 && e.carets[0].anchor == 15);
    editor_move(&e, EDITOR_MOVE_UP, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6);
    editor_move(&e, EDITOR_MOVE_PAGE_DOWN, 0, 10, &g_test_layout);
    CHECK(e.carets[0].head == 15);
    editor_move(&e, EDITOR_MOVE_PAGE_DOWN, 0, 10, &g_test_layout);
    CHECK(e.carets[0].head == editor_length(&e));
    editor_move(&e, EDITOR_MOVE_DOCUMENT_START, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 0);

    // Finding wraps around and ignores ASCII case.
    CHECK(editor_set_text(&e, STR("Foo bar foo\nFOO")));
    CHECK(editor_find(&e, STR("foo"), 0, 1) == 0 && editor_find(&e, STR("foo"), 1, 1) == 8);
    CHECK(editor_find(&e, STR("foo"), 9, 1) == 12 && editor_find(&e, STR("foo"), 13, 1) == 0);
    CHECK(editor_find(&e, STR("foo"), 8, 0) == 0 && editor_find(&e, STR("foo"), 0, 0) == 12);
    CHECK(editor_find(&e, STR("baz"), 0, 1) == INVALID_INDEX && editor_find(&e, STR(""), 0, 1) == INVALID_INDEX);
    CHECK(editor_count_matches(&e, STR("FOO"), 100) == 3 && editor_count_matches(&e, STR("o"), 2) == 2);
    CHECK(editor_count_matches(&e, STR("oo"), 100) == 3);

    // Multi-byte characters move and delete as one.
    CHECK(editor_set_text(&e, STR("a\xC3\xA9\xE2\x82\xAC" "b")));
    editor_set_caret(&e, editor_length(&e), editor_length(&e));
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    CHECK(e.carets[0].head == 6);
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "a\xC3\xA9" "b"));
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "ab"));

    // Edits that do not fit are refused whole.
    char big[5000];
    memset(big, 'x', sizeof(big));
    CHECK(!editor_insert(&e, str_make(big, sizeof(big))) && e.overflowed && editor_is(&e, "ab"));
    CHECK(!editor_set_text(&e, str_make(big, sizeof(big))));
    char lines[600];
    memset(lines, '\n', sizeof(lines));
    CHECK(!editor_insert(&e, str_make(lines, sizeof(lines))) && e.line_count == 1);
    free(block);
}

static void test_editor_multi_caret(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 8192, 512, 256, 8192));
    CHECK(editor_set_text(&e, STR("alpha\nbeta\ngamma\ndelta")));
    // Column selection: one caret per line at the same x.
    editor_column_select(&e, 0, 10.0f, 2, 30.0f, &g_test_layout);
    CHECK(e.caret_count == 3 && e.primary == 2);
    CHECK(e.carets[0].anchor == 1 && e.carets[0].head == 3 && e.carets[1].head == 9 && e.carets[2].head == 14);
    // Typing replaces every selection; one undo puts them all back.
    CHECK(editor_insert(&e, STR("_")));
    CHECK(editor_is(&e, "a_ha\nb_a\ng_ma\ndelta") && editor_lines_ok(&e));
    CHECK(e.caret_count == 3 && e.carets[0].head == 2 && e.carets[1].head == 7 && e.carets[2].head == 11);
    CHECK(editor_insert(&e, STR("!")) && editor_is(&e, "a_!ha\nb_!a\ng_!ma\ndelta"));
    CHECK(editor_undo(&e) && editor_is(&e, "alpha\nbeta\ngamma\ndelta"));
    CHECK(editor_redo(&e) && editor_is(&e, "a_!ha\nb_!a\ng_!ma\ndelta") && e.caret_count == 3);
    // Copy gives one line per caret; pasting as many lines gives one each.
    char copied[256];
    b32 whole = 0;
    editor_move(&e, EDITOR_MOVE_LEFT, 1, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_LEFT, 1, 0, &g_test_layout);
    u32 n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(!whole && str_make(copied, n) == STR("_!\n_!\n_!"));
    editor_move(&e, EDITOR_MOVE_END, 0, 0, &g_test_layout);
    CHECK(editor_paste(&e, STR("1\n2\n3")) && editor_is(&e, "a_!ha1\nb_!a2\ng_!ma3\ndelta"));
    // Otherwise every caret gets all of it.
    CHECK(editor_paste(&e, STR("xy")) && editor_is(&e, "a_!ha1xy\nb_!a2xy\ng_!ma3xy\ndelta"));
    // Backspace at every caret, a new line at every caret.
    CHECK(editor_delete(&e, 0, 0) && editor_is(&e, "a_!ha1x\nb_!a2x\ng_!ma3x\ndelta"));
    CHECK(editor_newline(&e) && e.line_count == 7 && editor_lines_ok(&e));
    CHECK(editor_undo(&e) && e.line_count == 4);
    // Escape keeps the primary caret.
    editor_single_caret(&e);
    CHECK(e.caret_count == 1 && editor_line_of(&e, e.carets[0].head) == 2);
    // Carets that meet merge.
    editor_set_caret(&e, 2, 2);
    CHECK(editor_add_caret(&e, 3, 3) && e.caret_count == 2 && e.primary == 1);
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    editor_move(&e, EDITOR_MOVE_LEFT, 0, 0, &g_test_layout);
    CHECK(e.caret_count == 2);
    editor_move(&e, EDITOR_MOVE_HOME, 0, 0, &g_test_layout);
    CHECK(e.caret_count == 1 && e.carets[0].head == 0);
    // Ctrl+Alt+Down adds carets below at the same column.
    editor_set_caret(&e, 2, 2);
    editor_add_caret_vertical(&e, 1, &g_test_layout);
    editor_add_caret_vertical(&e, 1, &g_test_layout);
    CHECK(e.caret_count == 3 && e.primary == 2 && editor_line_of(&e, e.carets[2].head) == 2);
    // Backspace with neighbors whose words overlap deletes each part once.
    CHECK(editor_set_text(&e, STR("abcdef")));
    editor_set_caret(&e, 2, 2);
    CHECK(editor_add_caret(&e, 4, 4));
    CHECK(editor_delete(&e, 0, 1) && editor_is(&e, "ef") && e.caret_count == 1);
    free(block);
}

static void test_editor_lines_cut_indent(void) {
    u8* block = (u8*)malloc(MB(4));
    Arena arena;
    arena_init(&arena, block, MB(4), "editor");
    EditorBuffer e;
    CHECK(editor_init(&e, &arena, 8192, 512, 256, 8192));
    CHECK(editor_set_text(&e, STR("one\ntwo\nthree")));
    // Without a selection, copy and cut take whole lines.
    editor_set_caret(&e, 5, 5);
    char copied[64];
    b32 whole = 0;
    u32 n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(whole && str_make(copied, n) == STR("two\n"));
    editor_set_caret(&e, 10, 10);
    n = editor_copy_selection(&e, copied, sizeof(copied), &whole);
    CHECK(whole && str_make(copied, n) == STR("three\n"));
    CHECK(editor_copy_selection(&e, copied, 2, &whole) == 6);   // the size needed
    editor_set_caret(&e, 5, 5);
    CHECK(editor_cut(&e) && editor_is(&e, "one\nthree") && e.carets[0].head == 4 && editor_lines_ok(&e));
    // Indent and outdent every touched line; empty lines stay empty.
    CHECK(editor_set_text(&e, STR("a\n\nb\nc")));
    editor_set_caret(&e, 5, 0);   // lines 0..2: the selection ends where line 3 starts
    CHECK(editor_line_of(&e, 5) == 3);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "    a\n\n    b\nc") && editor_lines_ok(&e));
    CHECK(e.carets[0].anchor == 0 && e.carets[0].head == 13);
    CHECK(editor_indent(&e, 1, 4) && editor_is(&e, "a\n\nb\nc"));
    // A selection ending at a line start does not touch that line.
    editor_set_caret(&e, 0, 3);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "    a\n\nb\nc"));
    // Tab without a selection: spaces to the next stop; Shift+Tab outdents.
    CHECK(editor_set_text(&e, STR("ab")));
    editor_set_caret(&e, 1, 1);
    CHECK(editor_indent(&e, 0, 4) && editor_is(&e, "a   b") && e.carets[0].head == 4);
    CHECK(editor_set_text(&e, STR("\tx")));
    editor_set_caret(&e, 2, 2);
    CHECK(editor_indent(&e, 1, 4) && editor_is(&e, "x"));
    free(block);
}

// The Output panel's log: appends never fail; the oldest lines make room.
static void test_editor_append_log(void) {
    static u8 block[KB(512)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "editor");
    CHECK(editor_memory_required(64, 8, 0, 0) <= sizeof(block));
    EditorBuffer e;
    if (!editor_init(&e, &arena, 64, 8, 0, 0)) {
        CHECK(!"editor init");
        return;
    }
    CHECK(editor_append(&e, STR("one\ntwo\n")) == 0);
    CHECK(editor_text(&e) == STR("one\ntwo\n") && e.line_count == 3 && !editor_dirty(&e));
    u32 version = e.version;
    editor_set_caret(&e, 4, 4);
    // Line capacity (8): the oldest lines go, a quarter more than needed.
    CHECK(editor_append(&e, STR("3\n4\n5\n")) == 0);
    CHECK(editor_append(&e, STR("6\n7\n8\n")) == 10);
    String text = editor_text(&e);
    CHECK(e.version != version && text == STR("4\n5\n6\n7\n8\n") && e.line_count == 6);
    // A text with more lines than half the index keeps its newest ones.
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("1\n2\n3\n4\n5\n6\n"));
    CHECK(editor_text(&e) == STR("3\n4\n5\n6\n"));
    CHECK(editor_set_text(&e, STR("one\ntwo\n3\n4\n5\n")));
    editor_set_caret(&e, 4, 4);
    editor_append(&e, STR("6\n7\n8\n"));
    // The caret moved with its text ("two" was dropped too: it is at the start).
    CHECK(e.caret_count == 1 && e.carets[0].head == 0);
    // Byte capacity (64): long lines push older ones out, whole lines only.
    for (u32 i = 0; i < 4; ++i) editor_append(&e, STR("abcdefghijklmnopqrs\n"));
    text = editor_text(&e);
    CHECK(text.len <= 64 && str_ends_with_nocase(text, STR("abcdefghijklmnopqrs\nabcdefghijklmnopqrs\n")));
    CHECK(text.data[0] == 'a');
    // More than half the buffer at once: its newest whole lines are kept...
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("aaaaaaaaaa\nbbbbbbbbbb\ncccccccccc\ndddddddddd\n"));
    CHECK(editor_text(&e) == STR("cccccccccc\ndddddddddd\n"));
    // ... or the end of a line longer than that.
    CHECK(editor_set_text(&e, STR("")));
    editor_append(&e, STR("0123456789012345678901234567890123456789\n"));
    CHECK(editor_text(&e) == STR("901234567890123456789012345678\n") || editor_text(&e).len == 32);
    CHECK(str_ends_with_nocase(editor_text(&e), STR("6789\n")));
    CHECK(!e.overflowed && !editor_dirty(&e));
}

static void test_editor_undo_limits(void) {
    u8* block = (u8*)malloc(MB(1));
    Arena arena;
    arena_init(&arena, block, MB(1), "editor");
    EditorBuffer e;
    // A small log: 4 records, 16 bytes.
    CHECK(editor_init(&e, &arena, 4096, 256, 4, 16));
    CHECK(editor_set_text(&e, STR("")));
    for (u32 i = 0; i < 6; ++i) {
        editor_close_group(&e);
        CHECK(editor_insert(&e, STR("ab")));
    }
    CHECK(editor_is(&e, "abababababab") && e.undo_count == 4);
    // The oldest edits were forgotten; the saved state can no longer be reached.
    u32 undone = 0;
    while (editor_undo(&e)) ++undone;
    CHECK(undone == 4 && editor_is(&e, "abab") && editor_dirty(&e));
    // An edit larger than the whole log is made but cannot be undone.
    CHECK(editor_insert(&e, STR("0123456789abcdefghij")) && e.undo_count == 0 && !editor_undo(&e));
    // Redo is forgotten by a new edit.
    CHECK(editor_set_text(&e, STR("x")));
    editor_set_caret(&e, 1, 1);
    CHECK(editor_insert(&e, STR("y")) && editor_undo(&e) && editor_insert(&e, STR("z")) && !editor_redo(&e));
    CHECK(editor_is(&e, "xz"));
    // Saving, undoing past it and editing: dirty until saved again.
    editor_mark_saved(&e);
    CHECK(editor_undo(&e) && editor_dirty(&e));
    CHECK(editor_insert(&e, STR("w")) && editor_dirty(&e) && !editor_redo(&e));
    editor_mark_saved(&e);
    CHECK(!editor_dirty(&e));
    free(block);
}

void run_editor_tests(void) {
    test_editor_basics();
    test_editor_multi_caret();
    test_editor_lines_cut_indent();
    test_editor_undo_limits();
    test_editor_append_log();
}
