// ui_completion.h - IntelliSense for the code editor view: the completion
// list and parameter info (completion.h does the thinking).
//
// Attached to an editor view (ui_completion_attach) it follows the typing:
//   * typing the first letter of a word, '.', '->' or '::' opens the list
//     (after a member access only when the type is known); further letters
//     filter it, Backspace widens it, other characters close it;
//   * Up, Down, Page Up and Page Down choose, Enter or Tab inserts the
//     choice (or, when the word is already complete, close the list and do
//     their usual work), Escape closes it; the mouse chooses with a click and
//     inserts with a double click;
//   * Ctrl+Space (Complete Word) opens it and inserts at once when only one
//     item matches, Ctrl+J (List Members) opens it, Ctrl+Shift+Space shows
//     parameter info;
//   * typing '(' after a function shows its declaration above the caret with
//     the current parameter highlighted; Up and Down choose among overloads.
// Under the list the chosen item's declaration and where it comes from are
// shown. One UiCompletion serves every view; it belongs to the view with the
// focus.
#pragma once

#include "completion.h"
#include "ui_editor.h"

#define UI_COMPLETION_ROWS 10
#define UI_COMPLETION_BUDGET (256u * 1024u) // index symbols scanned per frame

struct UiCompletion {
    CompletionSession   session;
    CompletionSignature signature;
    CompletionContext   scratch;           // parameter info's analysis

    // Set before each frame of the view with the focus.
    b32              enabled;              // an editable code (or text) document
    SearchIndex*     index;                // null without a solution
    SourceLanguage   language;             // SOURCE_NONE completes the document's words
    u32              file;                 // the document's index file, or INVALID_INDEX
    CompletionTextFn file_text;
    void*            user;

    EditorBuffer* editor;                  // the document it shows things for (0: none)
    b32  open;                             // the list shows
    b32  pending;                          // the text changed: complete again before showing or choosing
    b32  narrow;                           // ... only within the word: filter again (completion_refine)
    b32  explicit_open;                    // Ctrl+Space / Ctrl+J: open even with nothing typed
    b32  complete_word;                    // Ctrl+Space: insert at once when one item matches
    b32  navigated;                        // the selection was moved by keys or the mouse
    b32  reveal;                           // scroll the selection into view
    u32  selected;
    u32  selected_hash;
    f32  scroll;                           // pixels
    u32  caret;                            // where it completed last
    u32  text_version;                     // the editor's version then
    b32  commit_pending;                   // a double click chose an item

    b32  signature_open;
    b32  signature_pending;
    u32  signature_caret;
    u32  signature_version;

    // The chosen item's declaration and origin.
    char description[COMPLETION_SIGNATURE_CAP];
    u32  description_len;
    char origin[192];
    u32  origin_len;
    u32  described_hash;
    u32  described_version;
};

void ui_completion_init(UiCompletion* c);
// Lets `view` hand its keys and typing to the completion first.
void ui_completion_attach(UiCompletion* c, UiEditorView* view);
// After ui_editor of the view with the focus: completes again when the text
// changed, scans more of the index and draws the list and parameter info at
// the caret (in the popup layer).
void ui_completion_frame(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* result);
void ui_completion_close(UiCompletion* c);
inline b32 ui_completion_showing(const UiCompletion* c) { return c->open || c->signature_open; }

// Edit > IntelliSense commands, also Ctrl+J, Ctrl+Space and Ctrl+Shift+Space.
void ui_completion_list_members(UiCompletion* c, EditorBuffer* e);
void ui_completion_complete_word(UiCompletion* c, EditorBuffer* e);
void ui_completion_parameter_info(UiCompletion* c, EditorBuffer* e);
