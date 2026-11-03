// ui_update.h - Help > Sign In to GitHub for Updates.
//
// A dialog drawn by the IDE's own UI. Releases come from a private GitHub
// repository, so the updater needs a GitHub sign-in that can read it:
//   - Sign In with Browser (when the build has a GitHub App): the updater
//     gets a code from GitHub, which the dialog shows with Copy Code and Open
//     Page buttons; the user enters it at github.com/login/device.
//   - a pasted fine-grained personal access token (Contents: Read on the
//     repository), checked with GitHub when Use Token is chosen.
// The dialog never waits: it posts what was chosen and shows the updater's
// newest report, which the caller passes in every frame. Signing in carries
// on after it is closed.
//
// Keys: Tab and Shift+Tab move between the controls, Enter presses the
// focused button (Use Token from the token field), Space presses a button,
// Escape closes. While it is shown it takes every key.
#pragma once

#include "ide/update.h"
#include "ui/ui.h"

enum UiUpdateAction {
    UI_UPDATE_NONE = 0,
    UI_UPDATE_BROWSER,     // Sign In with Browser
    UI_UPDATE_COPY_CODE,   // copy the code to the clipboard
    UI_UPDATE_OPEN_PAGE,   // open github.com/login/device
    UI_UPDATE_USE_TOKEN,   // sign in with the token in the field (the caller clears it)
    UI_UPDATE_SIGN_OUT,
    UI_UPDATE_CLOSE,       // the dialog closed itself
};

// The controls in Tab order.
enum UiUpdateControl {
    UI_UPDATE_CONTROL_BROWSER = 0,
    UI_UPDATE_CONTROL_COPY,
    UI_UPDATE_CONTROL_OPEN,
    UI_UPDATE_CONTROL_TOKEN,
    UI_UPDATE_CONTROL_USE,
    UI_UPDATE_CONTROL_SIGN_OUT,
    UI_UPDATE_CONTROL_CLOSE,
    UI_UPDATE_CONTROL_COUNT,
};

// What the dialog shows this frame (from the updater's report).
struct UiUpdateText {
    String repository;     // "owner/name": who must be able to read it
    String status;         // "Signed in to GitHub as octo." / "Not signed in."
    String message;        // the updater's last message, "" for none
    String code;           // the code to enter at github.com/login/device, "" for none
    b32    browser;        // Sign In with Browser is offered
    b32    signed_in;      // Sign Out is offered
    b32    busy;           // a sign-in is being checked or waits: starting another is dimmed
};

struct UiUpdateDialog {
    b32         open;
    UiTextField token;
    char        token_text[UPDATE_TOKEN_CAPACITY];
    UiId        return_focus;   // the focus before it was shown, given back when it closes
};

// Shows the dialog with an empty token field.
void ui_update_dialog_open(UiUpdateDialog* d);
// Draws it (call it every frame while d->open) and returns the
// UiUpdateAction chosen this frame.
u32  ui_update_dialog(Ui* ui, UiId id, UiUpdateDialog* d, const UiUpdateText* text);
// Closes it and gives the focus back (the token field is cleared).
void ui_update_dialog_close(Ui* ui, UiUpdateDialog* d);
// Empties the token field (after its text was posted).
void ui_update_dialog_clear_token(UiUpdateDialog* d);
