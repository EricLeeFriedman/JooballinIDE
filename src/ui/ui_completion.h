// ui_completion.h - IntelliSense for the code editor view: the completion
// list and parameter info. The thinking happens on the completion worker
// (completion.h): the view posts a snapshot of the document when the text
// changes and draws what the newest result says, never waiting for it.
//
// Attached to an editor view (UiEditorView::completion) it follows the
// typing:
//   * typing the first letter of a word, '.', '->' or '::' opens the list
//     (after a member access only when the type is known); further letters
//     filter it, Backspace widens it, other characters close it. When the
//     word matches nothing the list hides but keeps following the word, so
//     Backspace or typing on shows it again once something matches. Until the
//     worker answers, the newest list is filtered by the word as typed so
//     far, so what is shown is what the keys act on;
//   * Up, Down, Page Up and Page Down choose, Enter or Tab inserts the
//     choice (or, when the word is already complete, close the list and do
//     their usual work), Escape closes it; the mouse chooses with a click and
//     inserts with a double click;
//   * Ctrl+Space (Complete Word) opens it and inserts at once when only one
//     item matches, Ctrl+J (List Members) opens it, Ctrl+Shift+Space shows
//     parameter info; on the `var` of a C# local it offers Use Explicit Type
//     instead (completion_explicit_type): Enter, Tab or a click writes the
//     type in place of `var` (one undo step), Escape or any other key closes
//     it; when the type is not known it says so;
//   * typing '(' after a function shows its declaration above the caret with
//     the current parameter highlighted; Up and Down choose among overloads.
// Under the list the chosen item's declaration and where it comes from are
// shown. One UiCompletion serves every view; it belongs to the view with the
// focus.
#pragma once

#include "code/completion.h"
#include "ui/ui_editor.h"

#define UI_COMPLETION_ROWS 10

struct UiCompletion {
    CompletionWorker* worker;              // set once; null: nothing completes

    // Set before each frame of the view with the focus.
    b32            enabled;                // an editable code (or text) document
    b32            use_index;              // the solution's index is ready to be read
    SourceLanguage language;               // SOURCE_NONE completes the document's words
    u32            file;                   // the document's index file, or INVALID_INDEX

    EditorBuffer* editor;                  // the document it shows things for (0: none)
    // The list.
    b32  list_wanted;                      // the list shows, or will when the worker answers
    b32  open;                             // it shows
    b32  no_match;                         // hidden: nothing matches the word typed so far
    b32  explicit_open;                    // Ctrl+Space / Ctrl+J: open even with nothing typed
    b32  complete_word;                    // Ctrl+Space: insert at once when one item matches
    b32  in_word;                          // since the last list request only the word changed
    u32  list_seq;                         // the newest list request
    u32  posted_word_start;                // the word it was posted for
    b32  navigated;                        // the selection was moved by keys or the mouse
    b32  reveal;                           // scroll the selection into view
    u32  selected;                         // row of `order`
    u32  selected_hash;
    f32  scroll;                           // pixels
    b32  commit_pending;                   // a double click chose an item
    // Parameter info.
    b32  signature_wanted;
    b32  signature_open;
    u32  signature_seq;                    // the newest request asking for it
    u32  overload_seq;
    // Use Explicit Type.
    b32  action_wanted;                    // asked for; the answer decides what shows
    b32  action_open;                      // it shows
    u32  action_seq;                       // the request asking for it
    u32  action_version;                   // the editor's version it answers for
    CompletionExplicitType action;         // the answer shown
    // Something changed: post at the end of the frame.
    b32  pending;
    u32  text_version;                     // the editor's version and caret at the last post
    u32  caret;
    u32  posted;                           // the newest request of any kind

    // The newest result and the list shown from it: its items for the word
    // at the caret now, best first.
    const CompletionResult* result;
    u32  count;
    u32  order[COMPLETION_MAX_ITEMS];
    s32  rank[COMPLETION_MAX_ITEMS];
    char word[COMPLETION_NAME_CAP];
    char lower[COMPLETION_NAME_CAP];
    u32  word_len;
    u32  describe_seq;                     // the describe request of the chosen item
    u32  described_hash;
};

void ui_completion_init(UiCompletion* c, CompletionWorker* worker);
// After ui_editor of the view with the focus: posts what changed, takes the
// newest result and draws the list and parameter info at the caret (in the
// popup layer).
void ui_completion_frame(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* result);
void ui_completion_close(UiCompletion* c);
// Whether results are still expected (the caller polls again soon: a timer),
// including an answer the worker published that no frame has taken yet.
b32  ui_completion_waiting(const UiCompletion* c);

// The view hands keys to it first (1: used) and tells it what it edited:
// the typed `codepoint`, or a `key` it handled.
b32  ui_completion_key(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiKeyEvent* key);
void ui_completion_edited(UiCompletion* c, EditorBuffer* e, u16 key, u32 codepoint);

// The newest result (taken from the worker when there is a newer one).
// Everything that reads results takes them here: the view, and Go To
// Definition's answer.
const CompletionResult* ui_completion_take(UiCompletion* c);
// Go To Definition at the caret of `e` (the document configured as for
// completion: language, index file): posts the request, closing the list
// and parameter info. Returns its number, 0 when it could not be posted.
// The answer is the result whose definition_seq is that number.
u32  ui_completion_definition(UiCompletion* c, EditorBuffer* e);

// Edit > IntelliSense commands, also Ctrl+J, Ctrl+Space and Ctrl+Shift+Space.
void ui_completion_list_members(UiCompletion* c, EditorBuffer* e);
void ui_completion_complete_word(UiCompletion* c, EditorBuffer* e);
void ui_completion_parameter_info(UiCompletion* c, EditorBuffer* e);
