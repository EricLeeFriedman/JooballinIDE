// ui_create.h - the dialog that names something new: File > New > Blank
// Solution, Add > New Project, Add > New Item, Add > Reference and Git >
// Clone Repository.
//
// A modal dialog drawn by the IDE's own UI, laid out like Visual Studio's
// "Configure your new project" page: a list of choices (the project template
// or the solution format), the name, the location (each field's label can
// change, and the location can be left out), an optional check box, a line
// saying what will be created, a line for what is wrong with the fields, and
// Create (or another verb, such as Clone) and Cancel. Without choices the
// list is left out. The location is typed or pasted: there is no Browse...
// button, because the native folder picker is a modal dialog the UI thread
// would wait on.
//
// Keys: Tab and Shift+Tab move between the controls, Up and Down change the
// choice, Enter creates (or presses the focused button), Space presses the
// focused button or toggles the check box and Escape cancels. While it is
// shown it takes every key.
// The dialog checks nothing itself: the caller checks the fields when Create
// is chosen and either closes it (ui_create_dialog_close) or puts the reason
// in `error`, which stays until a field changes.
#pragma once

#include "ide/scaffold.h"
#include "ui/ui.h"

#define UI_CREATE_NAME_CAPACITY 1024   // a name, a path or a repository's URL
#define UI_CREATE_LOCATION_CAPACITY 4096
#define UI_CREATE_MAX_CHOICES 8

enum UiCreateAction {
    UI_CREATE_NONE = 0,
    UI_CREATE_OK,        // Create: check the fields, then close the dialog
    UI_CREATE_CANCEL,    // Cancel or Escape: the dialog closed itself
};

// The controls in Tab order.
enum UiCreateControl {
    UI_CREATE_CHOICES = 0,
    UI_CREATE_NAME,
    UI_CREATE_LOCATION,
    UI_CREATE_OPTION,
    UI_CREATE_CREATE_BUTTON,
    UI_CREATE_CANCEL_BUTTON,
    UI_CREATE_CONTROL_COUNT,
};

// The words of one use of the dialog. Zero-initialize it: empty fields get
// their defaults.
struct UiCreateText {
    String        title;          // "Add New Project"
    String        choice_label;   // "Template"
    const String* choices;        // at most UI_CREATE_MAX_CHOICES
    u32           choice_count;   // 0: no list (and no choice_label)
    String        detail;         // what Create makes ("Creates C:\src\Game\Game.slnx"), may be empty
    String        name_label;     // "" for "Name"
    String        name_hint;      // shown in the empty name field, may be empty
    String        location_label; // "" for "Location"
    String        location_hint;  // shown in the empty location field, may be empty
    b32           no_location;    // the location is not asked for (its row stays, empty)
    String        option;         // a check box's label, "" for none
    b32           option_disabled; // the check box is dimmed and cannot change
    String        button;         // "" for "Create"
};

struct UiCreateDialog {
    b32         open;
    b32         option;          // the check box is checked (opening checks it)
    u32         choice;          // index into the choices
    UiTextField name;
    UiTextField location;
    char        name_text[UI_CREATE_NAME_CAPACITY];
    char        location_text[UI_CREATE_LOCATION_CAPACITY];
    char        error[512];      // shown in the dialog until a field changes; empty for none
    UiId        return_focus;    // the focus before it was shown, given back when it closes
};

// Shows the dialog with its fields filled in; the name is selected.
void ui_create_dialog_open(UiCreateDialog* d, String name, String location, u32 choice);
// Draws the dialog (call it every frame while d->open) and returns the
// UiCreateAction chosen this frame.
u32  ui_create_dialog(Ui* ui, UiId id, UiCreateDialog* d, const UiCreateText* text);
// Closes it (after Create was accepted) and gives the focus back.
void ui_create_dialog_close(Ui* ui, UiCreateDialog* d);
