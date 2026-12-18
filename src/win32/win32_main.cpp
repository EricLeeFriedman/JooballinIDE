// win32_main.cpp - the Windows application (JooballinIDE.exe).
//
// Everything in its windows, including the title bar, menus, dialogs, the
// Solution Explorer, the editor and the status bar, is drawn by the IDE's
// immediate-mode UI (ui.h) with the Direct3D 11 backend and the custom font
// rasterizer; only the Open dialogs and file icons come from Windows. The
// application's own functions, types and constants are prefixed app_, App
// and APP_. Solutions load in the background (workspace.h) and are shown in
// a virtualized tree with the shell's file icons; selecting a text file
// opens it in an editor tab, anything else shows its details. Every panel (documents, Solution Explorer
// views, statistics, details) lives in the docking layout (dock.h): it can
// be dragged into any group, beside any group or to any window edge, and
// tool panels can be auto-hidden or float in windows of their own. The
// layout is saved between runs. A toolbar under the title bar chooses the
// solution configuration, platform and startup project and builds and starts
// it with MSBuild (build.h); the build's output streams into the Output
// panel. The Terminal panel, under the documents with the Output panel,
// runs PowerShell in the solution's folder (terminal.h). The Git menu and
// the branch on the status bar work on the Git repository holding the
// solution (git.h); Git's output goes to the Output panel too. Released
// builds update themselves from GitHub (update.h): the Help menu checks and
// signs in, and the status bar says when an update is ready to apply.
//
// Frames are drawn only when something changed, right after the swap chain is
// ready for a new one (win32_window.h), into one of two alternating frame
// arenas. All memory, including the document buffers, is reserved at start.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <wincrypt.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>

#include "ide/build.h"
#include "ide/debugger.h"
#include "ui/dock.h"
#include "render/draw.h"
#include "code/editor.h"
#include "ide/exclusions.h"
#include "code/finder.h"
#include "ide/git.h"
#include "ide/git_publish.h"
#include "ide/jumplist.h"
#include "ide/update.h"
#include "base/jobs.h"
#include "base/memory.h"
#include "base/platform.h"
#include "render/render_d3d11.h"
#include "ide/reveal.h"
#include "ide/rename_files.h"
#include "ide/session.h"
#include "code/symbol_colors.h"
#include "code/syntax.h"
#include "ide/terminal.h"
#include "ui/ui.h"
#include "ui/ui_completion.h"
#include "ui/ui_create.h"
#include "ui/ui_dock.h"
#include "ui/ui_editor.h"
#include "ui/ui_memory.h"
#include "ui/ui_terminal.h"
#include "ui/ui_update.h"
#include "ide/watch.h"
#include "ide/source_watch.h"
#include "win32/version.h"
#include "win32/win32_icons.h"
#include "win32/win32_window.h"
#include "ide/workspace.h"

#define APP_QUAD_CAPACITY 131072
#define APP_ATLAS_SIZE 2048
#define APP_IMAGE_PAGE_SIZE 512
#define APP_GLYPH_SLOTS 16384
#define APP_STATE_CAPACITY 4096
#define APP_MIN_CODE_POINTS 6.0f
#define APP_MAX_CODE_POINTS 48.0f
#define APP_DOCUMENT_SLOTS 16
#define APP_DOCUMENT_BYTES WORKSPACE_PREVIEW_MAX_BYTES   // largest file opened
#define APP_EDITOR_TEXT MB(2)                             // room to grow while editing
#define APP_EDITOR_LINES 262144
#define APP_EDITOR_UNDO_RECORDS 32768
#define APP_EDITOR_UNDO_TEXT MB(1)
#define APP_DOCUMENT_PATH 4096
#define APP_FIND_BYTES 256
#define APP_DETAILS_BYTES KB(64)
#define APP_STATUS_BYTES 1024
#define APP_TIMER_INDEX 1
#define APP_INDEX_TIMER_MS 250
#define APP_TIMER_FINDER 2
#define APP_FINDER_TIMER_MS 30
#define APP_DEFENDER_BYTES 8192
#define APP_DEFENDER_SECTION L"DefenderPrompt"
#define APP_EXPLORER_VIEWS 4
#define APP_LAYOUT_BYTES KB(16)
#define APP_KINDS_CACHE 4
#define APP_MAIN_HITS 8192
#define APP_FLOAT_HITS 2048
#define APP_TIMER_BUILD 3
#define APP_TIMER_REFERENCES 4
#define APP_BUILD_TIMER_MS 50
#define APP_OUTPUT_TEXT MB(4)                             // the Output panel keeps the newest 4 MiB
#define APP_OUTPUT_LINES 131072
#define APP_OUTPUT_CHUNK KB(64)                           // output moved into it per step
#define APP_BUILD_CONFIGS 1024                            // configuration names and platforms listed
#define APP_TIMER_COMPLETION 5
#define APP_TIMER_EXIT 6
#define APP_TIMER_LIVE 7
#define APP_TIMER_GIT_CHANGES 8
#define APP_GIT_CHANGES_DELAY_MS 750                      // saves list Git Changes again once they pause this long
#define APP_LIVE_TIMER_MS 300                             // edits reach the symbol index this long after typing
#define APP_EXIT_TIMEOUT_MS 2000                          // closing waits this long at most for the tabs to be saved
#define APP_COMPLETION_TIMER_MS 16                        // polls the completion worker while it works
#define APP_TERMINAL_COLUMNS 256                          // the widest terminal
#define APP_TERMINAL_ROWS 200                             // the highest
#define APP_TERMINAL_SCROLLBACK 5000                      // lines kept above the screen
#define APP_TERMINAL_CHUNK KB(64)                         // output read per step
#define APP_TERMINAL_INPUT KB(64)                         // input one frame can send (a paste)
#define APP_GIT_MENU_BRANCHES 30                          // branches a menu lists (local ones first)

// Messages posted to the main window. They are numbered in this one list so
// that two features can never pick the same number.
enum AppMessage {
    APP_WM_COMMAND = WM_APP + 1,  // a command chosen while building a frame
    APP_WM_WORKSPACE,             // the loader thread finished loading the solution
    APP_WM_SYNC_WINDOWS,          // the floating windows must match the layout
    APP_WM_BUILD,                 // the build changed phase
    APP_WM_COUNTERPART,           // the counterpart finder answered a Toggle Header/Source request
    APP_WM_ITEM_NAMES,            // the item name finder answered an Add New Item request
    APP_WM_FOLDER_PICKED,         // the folder picker's thread has the folder Open Folder chose
    APP_WM_ICONS,                 // the icon thread put the file icons of a solution in place
    APP_WM_REVEAL,                // the revealer could not open a folder in File Explorer or a terminal
    APP_WM_TERMINAL,              // the terminal's shell wrote output or changed state
    APP_WM_DOTNET_COLORS,         // the completion worker read a C# solution's assemblies: new colors
    APP_WM_DEFINITION,            // the completion worker answered Go To Definition
    APP_WM_WATCH,                 // another program changed the solution's files
    APP_WM_GIT,                   // the Git worker has output, a new state, or a file read
    APP_WM_UPDATE,                // the updater has a new report
    APP_WM_SESSION,               // the session thread has a restored tab ready or wrote the tabs
    APP_WM_JUMP_LIST,             // the user removed solutions from the taskbar's Jump List
    APP_WM_RENAME,                // the renamer wrote files of a Rename
};

enum AppCommand {
    APP_CMD_NONE = 0,
    APP_CMD_OPEN_SOLUTION,
    APP_CMD_OPEN_FOLDER,          // File > Open > Folder (Ctrl+Shift+Alt+O): a folder, with its CMake targets
    APP_CMD_OPEN_FILE,
    APP_CMD_RELOAD,
    APP_CMD_REBUILD_INDEX,
    APP_CMD_CLOSE_SOLUTION,
    APP_CMD_CLOSE_TAB,
    APP_CMD_NAVIGATE_BACKWARD,    // the tab activated before (the mouse's back button)
    APP_CMD_NAVIGATE_FORWARD,     // the tab Navigate Backward left (the mouse's forward button)
    APP_CMD_NEXT_DOCUMENT,        // Ctrl+Tab: the document used before, further back while Ctrl is held
    APP_CMD_PREVIOUS_DOCUMENT,    // Ctrl+Shift+Tab: the other way
    APP_CMD_EXIT,
    APP_CMD_EXPAND_ALL,
    APP_CMD_COLLAPSE_ALL,
    APP_CMD_OPEN_SELECTED,
    APP_CMD_ZOOM_IN,
    APP_CMD_ZOOM_OUT,
    APP_CMD_ZOOM_RESET,
    APP_CMD_DARK_MODE,
    APP_CMD_STATISTICS,
    APP_CMD_ABOUT,
    APP_CMD_MINIMIZE,
    APP_CMD_MAXIMIZE,
    APP_CMD_RESTORE,
    APP_CMD_CLOSE,
    APP_CMD_OPEN_ANY_FILE,
    APP_CMD_GOTO_SYMBOL,
    APP_CMD_FIND_IN_FILES,
    APP_CMD_FIND_REFERENCES,
    APP_CMD_FIND_REFERENCES_AT,   // the identifier at the active document's caret
    APP_CMD_RENAME,               // renames the identifier at the active document's caret
    APP_CMD_GO_TO_DEFINITION,     // where the identifier at the active document's caret is declared (F12)
    APP_CMD_DEFENDER_EXCLUDE,
    APP_CMD_DEFENDER_RUN,
    APP_CMD_SAVE,
    APP_CMD_SAVE_ALL,
    APP_CMD_UNDO,
    APP_CMD_REDO,
    APP_CMD_CUT,
    APP_CMD_COPY,
    APP_CMD_PASTE,
    APP_CMD_DELETE,
    APP_CMD_SELECT_ALL,
    APP_CMD_FIND,
    APP_CMD_FIND_NEXT,
    APP_CMD_FIND_PREVIOUS,
    APP_CMD_OPEN_PENDING,         // the solution path waiting for the unsaved changes question
    APP_CMD_RESET_LAYOUT,
    APP_CMD_SHOW_EXPLORER,
    APP_CMD_NEW_EXPLORER,         // another Solution Explorer view
    // The panel whose tab was right clicked (context_panel):
    APP_CMD_PANEL_CLOSE,
    APP_CMD_PANEL_CLOSE_LEFT,     // Close Tabs to the Left (of it, in its group)
    APP_CMD_PANEL_CLOSE_RIGHT,    // Close Tabs to the Right
    APP_CMD_PANEL_AUTO_HIDE,
    APP_CMD_PANEL_DOCK,           // an auto-hidden panel docks again
    APP_CMD_PANEL_GROUP_RIGHT,    // New Vertical Document Group
    APP_CMD_PANEL_GROUP_BELOW,    // New Horizontal Document Group
    APP_CMD_PANEL_REVEAL_EXPLORER, // Open Containing Folder in File Explorer
    APP_CMD_PANEL_REVEAL_TERMINAL, // Open Containing Folder in Terminal
    // The selected Solution Explorer node:
    APP_CMD_REVEAL_EXPLORER,
    APP_CMD_REVEAL_TERMINAL,
    APP_CMD_BUILD_START,          // build the startup project, then start it (Ctrl+F5)
    APP_CMD_BUILD_DEBUG,          // build it, then start it under raddbg (F5)
    APP_CMD_TOGGLE_BREAKPOINT,    // in raddbg, on the caret's line (F9)
    APP_CMD_BUILD,                // Ctrl+Shift+B
    APP_CMD_BUILD_REBUILD,
    APP_CMD_BUILD_CLEAN,
    APP_CMD_BUILD_STOP,           // cancel the build, or stop the program started (Shift+F5)
    APP_CMD_SHOW_OUTPUT,          // Ctrl+Alt+O
    APP_CMD_SHOW_FIND_RESULTS,
    APP_CMD_SHOW_ERROR_LIST,      // View > Error List
    APP_CMD_NEXT_ERROR,           // the Error List's next entry with a location, opened (F8)
    APP_CMD_PREVIOUS_ERROR,       // and the one before (Shift+F8)
    APP_CMD_SHOW_TERMINAL,        // Ctrl+`
    APP_CMD_LIST_MEMBERS,         // Ctrl+J (the editor's keys)
    APP_CMD_PARAMETER_INFO,       // Ctrl+Shift+Space
    APP_CMD_COMPLETE_WORD,        // Ctrl+Space
    APP_CMD_QUICK_ACTIONS,        // Quick Actions and Refactorings at the caret (Alt+Enter)
    APP_CMD_TOGGLE_HEADER_SOURCE, // the active C/C++ file's header or source file (Alt+O)
    APP_CMD_NEW_SOLUTION,         // File > New > Blank Solution (Ctrl+Shift+N)
    APP_CMD_ADD_PROJECT,          // File > Add > New Project
    APP_CMD_ADD_ITEM,             // File > Add > New Item (Ctrl+Shift+A)
    APP_CMD_ADD_REFERENCE,        // File > Add > Reference
    APP_CMD_CREATE_RUN,           // create what the dialog asked for
    APP_CMD_REMOVE_REFERENCE,     // the selected reference of a C# project (Del in the Solution Explorer)
    APP_CMD_RENAME_SELECTED,      // rename the selected file or project in place (F2 in the Solution Explorer)
    APP_CMD_DELETE_SELECTED,      // remove or delete the selected file or project (Del in the Solution Explorer)
    APP_CMD_DELETE_RUN,           // do what the delete question's answer chose
    APP_CMD_SUBSYSTEM_CONSOLE,    // the selected C++ project's linker subsystem becomes Console
    APP_CMD_SUBSYSTEM_WINDOWS,    // ... or Windows
    APP_CMD_TRACK_ACTIVE,         // turn the Solution Explorer view's Track Active Item on or off
    APP_CMD_RELOAD_CHANGED,       // the solution's files changed on disk
    APP_CMD_GIT_FETCH,
    APP_CMD_GIT_PULL,
    APP_CMD_GIT_PUSH,
    APP_CMD_GIT_SYNC,             // pull, then push
    APP_CMD_GIT_REFRESH,          // read the repository again, with git status
    APP_CMD_GIT_CANCEL,           // end the Git command that runs
    APP_CMD_GIT_SIGN_IN,          // GitHub, through Git Credential Manager
    APP_CMD_GIT_CLONE,            // Git > Clone Repository (and File's): a URL into a folder
    APP_CMD_GIT_COMPARE,          // Compare with Remote: show its panel and compare again
    APP_CMD_GIT_CHANGES,          // Git Changes: show its panel and list the changes again
    APP_CMD_GIT_CREATE,           // Git > Create Git Repository: the solution's folder on GitHub
    APP_CMD_UPDATE_CHECK,         // Help > Check for Updates
    APP_CMD_UPDATE_SIGN_IN,       // Help > Sign In to GitHub for Updates (the dialog)
    APP_CMD_UPDATE_SIGN_OUT,
    APP_CMD_UPDATE_RESTART,       // restart on the new (or installed) build
    APP_CMD_UPDATE_INSTALL,       // copy the IDE to the install folder for this user
    APP_CMD_UPDATE_SHOW_MESSAGE,  // what the updater said last, in a message box
    APP_CMD_RECENT_BASE = 150,   // + index into the recent list
    APP_CMD_CLOSE_WINDOW_BASE = 200,   // + floating window: close it and its panels
    APP_CMD_GIT_SIGN_OUT_BASE = 300,   // + index into the GitHub accounts
    APP_CMD_UPDATE_FREQUENCY_BASE = 400,   // + UpdateFrequency
    APP_CMD_GIT_BRANCH_BASE = 1000,    // + branch index: switch to it
};
static_assert(APP_CMD_UPDATE_SHOW_MESSAGE < APP_CMD_RECENT_BASE, "the plain commands must stay below the bases");

// Kinds of docking panels (Dock::panel_kind).
enum AppPanelKind {
    APP_PANEL_DOCUMENT = 0,      // instance: document slot
    APP_PANEL_WELCOME,           // the welcome page while no solution is open
    APP_PANEL_DETAILS,           // details of the selected node
    APP_PANEL_EXPLORER,          // instance: Solution Explorer view
    APP_PANEL_STATISTICS,
    APP_PANEL_OUTPUT,            // the build's output
    APP_PANEL_FIND_RESULTS,      // Find All References results
    APP_PANEL_TERMINAL,          // the shell
    APP_PANEL_GIT_DIFF,          // Compare with Remote: the files that differ from the remote branch
    APP_PANEL_GIT_CHANGES,       // Git Changes: what differs from HEAD, to stage, undo and commit
    APP_PANEL_ERROR_LIST,        // the build's errors and warnings
    APP_PANEL_KINDS,
};

// Names in the saved layout.
static const char* const g_panel_names[APP_PANEL_KINDS] = {
    "document", "welcome", "details", "solution-explorer", "statistics", "output", "find-results", "terminal",
    "git-diff", "git-changes", "error-list",
};

struct AppDocument;

// Syntax colors of one document: a SyntaxKind per byte.
struct AppKinds {
    u8*                kinds;     // APP_EDITOR_TEXT
    u32                length;
    const AppDocument* document;
    u32                version;   // the text's version they were made for
    u32                epoch;     // the coloring table's epoch they were made with
    u64                used;
};

// A Solution Explorer view. View 0 shows the workspace's Explorer; the
// others have their own expanded nodes, carved when a solution loads.
struct AppExplorerView {
    Explorer    explorer;
    b32         ready;           // `explorer` belongs to the loaded solution
    UiTreeView  tree;
    u32         selected_node;   // INVALID_INDEX when nothing is selected
    // Track Active Item (the button on the view's toolbar, on by default):
    // the node of the file whose tab becomes active is selected and shown.
    b32         track;
    b32         track_saved;     // what the settings file says
    u32         tracked_node;    // the active file's node the view last followed
};

// A document open in a tab: an editor buffer and its view. The buffers are
// carved once at start; opening a file copies it into them.
struct AppDocument {
    b32   used;
    u32   panel;         // its docking panel
    u32   node;          // tree node, or INVALID_INDEX for files outside the solution
    u32   icon;          // Win32Icons slot
    u64   last_used;
    char* path;          // APP_DOCUMENT_PATH bytes; empty for a reference assembly's type
    u32   language;      // SyntaxLanguage
    // Go To Definition on a reference assembly's type shows its metadata as
    // C# source, read only: the type's full name ("" for files) and the tab's
    // label ("List [from metadata]").
    char  metadata[COMPLETION_TITLE_CAP];
    char  label[COMPLETION_NAME_CAP + 32];
    EditorBuffer editor;
    UiEditorView view;
    // Live symbols: the text version the index has (posted, or read from the
    // disk), and whether the index holds this document's text instead of the file's.
    u32   live_version;
    b32   live_text;
};

struct App {
    Memory      memory;
    UiMemory    ui_memory;
    Ui          ui;
    HINSTANCE   instance;
    Renderer*   renderer;
    GlyphAtlas  atlas;
    Win32Window window;          // the main window (dock window 0)
    Win32Window floats[DOCK_MAX_WINDOWS];   // floating windows by dock window (0 unused)
    b32         sync_posted;     // APP_WM_SYNC_WINDOWS is on its way
    u32         drag_target;     // window that showed drop guides last
    u32         moving_window;   // floating window moved by its caption, or 0
    u32         moving_panel;    // ... and the panel it docks with
    Font        fonts[UI_FONT_COUNT];
    b32         font_loaded[UI_FONT_COUNT];
    char        font_files[UI_FONT_COUNT][32];
    b32         force_software;

    Workspace   workspace;
    SearchIndex search;
    b32         search_ready;
    // Live symbols: open documents' edits go to the index (search_live_text)
    // on a timer, and files changed on disk come from the source watcher.
    u32         live_generation;     // search_live_generation when the documents were last posted
    u32         files_generation;    // search_files_generation the source watcher follows
    b32         live_timer;          // APP_TIMER_LIVE runs
    SourceWatcher source_watch;
    b32         source_watch_ready;
    Win32Icons  icons;
    RecentList  recent;
    wchar_t*    recent_file;     // %LOCALAPPDATA%\JooballinIDE\recent.ini, or empty
    b32         recent_error;
    // The taskbar's Jump List (jumplist.h): the worker (wWinMain starts it,
    // so tests that build the application have none) and what the user
    // removed from it, taken from the worker.
    JumpListWorker jump_list;
    b32         jump_list_ready;
    b32         jump_list_kept;  // the open solution was put back once since the list last changed
    char        jump_list_removed[JUMP_LIST_TEXT_CAPACITY];
    wchar_t*    wide;            // WORKSPACE_PATH_CAPACITY wide characters for conversions

    // The open tabs kept with the solution (session.h): the solution whose
    // tabs are saved as they change (empty until its own came back), the
    // restore in flight and what was saved last.
    SessionWorker session;
    b32         session_ready;
    char*       session_solution;     // WORKSPACE_PATH_CAPACITY
    char*       session_text;         // SESSION_TEXT_CAPACITY: the list being posted
    b32         session_wanted;       // the next finished load restores its solution's tabs
    u32         session_request;      // the restore in flight, 0 for none
    u32         session_opened;       // tabs it opened so far
    u32         session_active_panel; // the restored tab that was active, or INVALID_INDEX
    u32         session_dock_version; // the layout's version when the tabs were compared last
    u64         session_key;          // the files, order and active tab saved last
    u32         session_save;         // the newest save posted

    // Docking: where every panel is.
    Dock        dock;
    UiDock      ui_dock;
    wchar_t*    layout_file;     // %LOCALAPPDATA%\JooballinIDE\layout.txt, or empty
    wchar_t*    toolchain_file;  // %LOCALAPPDATA%\JooballinIDE\toolchain.ini (the MSBuild found), or empty
    char*       layout_text;     // APP_LAYOUT_BYTES
    u32         context_panel;   // the panel whose tab menu is open

    // Views.
    AppExplorerView explorers[APP_EXPLORER_VIEWS];
    u32         explorer_view;   // the view commands act on (the last one used)
    u32         selected_node;   // the node selected last in any view, INVALID_INDEX when none
    AppDocument documents[APP_DOCUMENT_SLOTS];
    u64         document_clock;
    AppDocument welcome;         // read only, shown when nothing is open
    // Syntax colors of the documents drawn last (several can be visible in
    // different groups), made again when their text changes.
    AppKinds    kinds[APP_KINDS_CACHE];
    wchar_t*    kinds_wide;      // classifier scratch
    u8*         kinds_scratch;
    u64         kinds_clock;
    u32         names_seen;      // the index's names_version last colored with
    u32         symbols_epoch;   // changes when the solution's declared names do (or the .NET colors)
    const DotnetColors* dotnet_colors; // the reference assemblies' types C# colors (the completion worker's)
    // IntelliSense in the document with the focus, worked out on its own thread.
    UiCompletion completion;
    CompletionWorker completion_worker;
    b32         completion_timer;
    // Go To Definition: the request waiting for its answer (0: none), the
    // document and text version it was asked in.
    u32         definition_seq;
    AppDocument* definition_doc;
    u32         definition_version;
    // Find in the active document (Ctrl+F).
    b32         find_open;
    UiTextField find_field;
    char        find_text[APP_FIND_BYTES];
    u32         find_count;
    u32         find_version;    // text version find_count was counted for
    AppDocument* find_document;
    // Rename (Alt+Shift+R): the bar over the document it started in, the
    // name it renames, whether Enter is waiting for the references, and the
    // renamer that rewrites the files that are not open.
    b32         rename_open;
    b32         rename_chord;        // Ctrl+R was pressed: a second Ctrl+R renames
    b32         rename_waiting;
    AppDocument* rename_doc;
    UiTextField rename_field;
    char        rename_text[RENAME_MAX_NAME + 1];
    char        rename_from[RENAME_MAX_NAME + 1];
    const char* rename_problem;      // why Enter did nothing (shown in the bar), or null
    u32*        rename_offsets;      // RENAMER_MAX_REFERENCES: references in one open document
    Renamer     renamer;
    b32         renamer_ready;
    RenamerReport rename_report;     // the renamer's newest report
    u32         rename_reported;     // the job whose end was reported
    u32         rename_open_refs;    // references renamed in open documents by the newest Rename
    u32         rename_open_files;
    u32         rename_skipped;      // references the index could not list (past its capacity)
    b32         rename_status;       // the status bar shows the newest Rename
    // New Blank Solution / Add New Project: the dialog, what it asked for
    // (created once unsaved changes are settled) and the project to select
    // once the solution shows it.
    UiCreateDialog create;
    u32         create_kind;     // SCAFFOLD_SOLUTION, SCAFFOLD_ITEM, SCAFFOLD_PACKAGE_REFERENCE (Add Reference
                                 // to a C# project), SCAFFOLD_PROJECT_REFERENCE (Add Reference to a C++
                                 // project), or SCAFFOLD_CPP_PROJECT for any project
    u32         create_request;  // the ScaffoldKind APP_CMD_CREATE_RUN creates, or SCAFFOLD_NONE
    char*       create_solution; // WORKSPACE_PATH_CAPACITY: the solution created or added to
    char*       create_project;  // WORKSPACE_PATH_CAPACITY: the project created or added to (empty for a solution)
    char*       create_item;     // WORKSPACE_PATH_CAPACITY: the file created (SCAFFOLD_ITEM)
    // Add New Item: the project (an index into the loaded solution), its
    // ScaffoldKind, the template shown last frame, each template's default
    // file name, and the item name finder's request for the folder in
    // item_folder.
    u32         item_project;
    u32         item_kind;
    u32         item_choice;
    char        item_defaults[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    ItemNameFinder item_names;
    b32         item_names_ready;
    // File > Open Folder's picker runs on a thread of its own (made at
    // start-up), so the UI thread keeps drawing while it is open.
    PlatformThread    folder_picker;
    PlatformSemaphore folder_picker_wake;
    volatile u32      folder_picker_busy;   // shown, until the thread hands the answer back
    volatile u32      folder_picked;        // the thread's answer: a folder is in folder_picker_path
    wchar_t*          folder_picker_path;   // WORKSPACE_PATH_CAPACITY
    b32               folder_picker_ready;
    Revealer    revealer;        // Open Containing Folder
    b32         revealer_ready;
    u32         item_request;
    char        item_folder[UI_CREATE_LOCATION_CAPACITY];
    u32         create_template; // the template chosen last
    // Clone Repository: the folder its path starts in (the one above the
    // last clone, else %USERPROFILE%\source\repos), the path the dialog
    // filled in (it follows the URL until it is edited), the URL that path
    // was made for, and whether the clone opens when it is done.
    char        clone_base[UI_CREATE_LOCATION_CAPACITY];
    char        clone_auto[UI_CREATE_LOCATION_CAPACITY];
    char        clone_url[UI_CREATE_NAME_CAPACITY];
    char        clone_location[UI_CREATE_LOCATION_CAPACITY];   // the folder above the last clone
    b32         clone_open;
    u32         git_clones;      // the report's clone count already acted on
    // Create Git Repository: the signed in GitHub accounts it offers, copied
    // when it opens (the report's list can change while it is shown).
    char        publish_accounts[GIT_MAX_ACCOUNTS][GIT_NAME_CAPACITY];
    String      publish_choices[GIT_MAX_ACCOUNTS];
    u32         publish_choice_count;
    char        create_location[UI_CREATE_LOCATION_CAPACITY];   // where the last solution went
    u32         create_flags;    // ScaffoldFlags of the project created
    char        create_version[WORKSPACE_VERSION_CAPACITY];     // the package's version (Add Reference)
    // Add Reference: the project (an index into the loaded solution).
    u32         reference_project;
    u32         remove_kind;     // the ReferenceKind of the reference APP_CMD_CREATE_RUN removes
    // Rename in the Solution Explorer (F2): the node being renamed in a
    // view, its name in an edit box drawn over its row, and the paths of the
    // rename on its way, so the tabs of the file follow it once it is done.
    b32         file_rename_open;
    u32         file_rename_view;
    u32         file_rename_node;
    UiTextField file_rename_field;
    char        file_rename_text[SCAFFOLD_FILE_NAME_MAX + 1];
    b32         file_rename_pending;
    char        file_rename_old[APP_DOCUMENT_PATH];
    char        file_rename_new[APP_DOCUMENT_PATH];
    // Delete in the Solution Explorer (Del): the question, its answers (an
    // AppDeleteChoice per button), the one chosen and the paths it is about.
    b32         delete_open;
    char        delete_text[1024];
    u32         delete_choices[3];
    u32         delete_choice_count;
    u32         delete_chosen;
    b32         delete_pending;
    u32         delete_mode;     // ScaffoldDeleteMode of the delete on its way
    // Deleting needs the Recycle Bin helper (workspace.recycle, named in
    // wWinMain); only tests that build the application without it delete
    // files for good, and say so here.
    b32         delete_for_good;
    char        delete_path[APP_DOCUMENT_PATH];
    char        delete_project[APP_DOCUMENT_PATH];
    // Another program changed the solution's files: the watcher's thread
    // noticed, and the reload waits until nothing is in its way.
    SolutionWatcher watch;
    b32         watch_ready;
    b32         watch_pending;
    // Unsaved changes: the question asked before closing a tab or the solution.
    b32         prompt_open;
    s32         prompt_document; // the document slot being closed, or -1 for every document
    u32         prompt_command;  // what runs once answered: for a document, once it closed (0 for nothing)
    b32         unsaved_answered;   // the next command may discard unsaved changes
    b32         exit_confirmed;
    b32         exit_pending;    // closed: the process ends once the tabs are saved
    char        prompt_text[512];
    wchar_t*    pending_path;    // a dropped solution waiting for that answer
    char*       details;         // details of `details_node` (APP_DETAILS_BYTES)
    u32         details_length;
    u32         details_node;
    const char* details_error;   // why the selected file is not shown
    f32         details_scroll;
    f32         code_points;     // code font size in points
    b32         about_open;
    b32         error_open;
    char        error_text[1024];
    b32         index_timer;
    u32         last_command;    // the last command executed (for tests)

    // Finder (Open Any File, Go To Symbol, Find in Files, Find All References).
    Finder      finder;
    b32         finder_open;
    UiTextField finder_field;
    char        finder_text[SEARCH_MAX_QUERY + 1];
    UiListView  finder_list;
    UiRect      finder_rect;     // where it was drawn last
    UiId        finder_return;   // focus to give back when it closes
    b32         finder_timer;

    // Find Results: Find All References lists its results in this panel,
    // which keeps them while the finder and other searches are used.
    Finder      refs;
    UiTextField refs_field;
    char        refs_text[SEARCH_MAX_QUERY + 1];
    UiListView  refs_list;
    b32         refs_loaded;     // the query was posted with the solution loaded
    b32         refs_timer;

    // Building: the toolbar's choices for the loaded solution, the runner
    // and the Output panel (a read-only document).
    BuildRunner build;
    b32         build_ready;
    BuildSelection build_selection;
    u32*        build_projects;      // buildable projects by name (solution capacity)
    u32         build_project_count;
    u32*        build_names;         // configuration names, as indexes into the configurations
    u32         build_name_count;
    u32*        build_platforms;
    u32         build_platform_count;
    BuildRequest* build_request;
    u32         build_timer;         // the interval of APP_TIMER_BUILD, 0 when stopped
    u32         build_seen;          // phase, result and "program runs" the toolbar showed last
    b32         build_was_busy;      // a build ran when it was polled last
    AppDocument output;
    char*       output_chunk;        // APP_OUTPUT_CHUNK
    b32         output_cr;           // the last chunk ended with a carriage return

    // The Error List: the build's diagnostics (BuildRunner::diagnostics)
    // that its filters show, as indexes into them in the order printed.
    // Rows are added as diagnostics arrive and made again when a filter
    // changes.
    UiListView  errors_list;
    u32*        error_rows;          // BUILD_DIAGNOSTICS_CAPACITY
    u32         error_row_count;
    u32         error_located;       // rows with a file and line (what F8 can open)
    u32         error_seen;          // diagnostics looked at
    u32         error_errors;        // of those: errors
    u32         error_warnings;      //           and warnings
    b32         error_hide_errors;   // the filter buttons, both shown by default
    b32         error_hide_warnings;
    b32         error_pending;       // a build started that has not been seen to end

    // The terminal: the shell's runner and the screen its output draws. The
    // shell starts when the panel first shows, in the solution's folder (the
    // user's profile without a solution); a solution that loads later moves
    // a session nothing was typed into there.
    TerminalRunner terminal;
    b32         terminal_ready;
    TerminalScreen terminal_screen;
    UiTerminalView terminal_view;
    char*       terminal_chunk;      // APP_TERMINAL_CHUNK
    char*       terminal_input;      // APP_TERMINAL_INPUT: what a frame typed
    char*       terminal_dir;        // APP_DOCUMENT_PATH: where the session started
    u32         terminal_session;    // the session the screen shows
    b32         terminal_started;    // a shell was asked for
    b32         terminal_waiting;    // ... and its session has not shown yet
    b32         terminal_typed;      // the user typed into the session
    b32         terminal_ended;      // the session's end was shown

    // Debugging with raddbg: its command line prefix (empty when it was not
    // found) and the thread that makes it follow the active document.
    char        debugger[BUILD_PATH_CAPACITY];
    DebuggerSync debugger_sync;
    b32         debugger_sync_ready;
    b32         debugger_following;  // the sync is enabled (the debugger Start Debugging ran runs)

    // Toggle Header/Source: the thread that looks on disk, the request
    // waiting for its answer (0 when none) and the file it is for.
    CounterpartFinder counterpart;
    b32         counterpart_ready;
    u32         counterpart_request;
    char        counterpart_file[APP_DOCUMENT_PATH];

    // Git: the worker, the newest state and report it gave, the folder of
    // the solution its requests are about, and the open documents read
    // again (one at a time, on its thread) after the working tree changed.
    GitWorker   git;
    b32         git_ready;
    GitState    git_state;
    GitReport   git_report;
    u32         git_version;
    u32         git_tree_changes;
    char        git_folder[GIT_PATH_CAPACITY];   // empty without a loaded solution
    b32         git_cr;              // Git's output ended with a carriage return
    u32         git_reload_slot;     // the next document slot to read again, APP_DOCUMENT_SLOTS when done
    u32         git_read_request;    // the read waiting for its answer, 0 when none
    u32         git_read_slot;       // ... and the document it is for
    char        git_read_path[APP_DOCUMENT_PATH];   // ... and its path then
    // The Switch Branch menu (the Git menu's and the status bar's), made
    // when the state changes.
    UiMenuItem  git_branch_items[APP_GIT_MENU_BRANCHES + 3];
    u32         git_branch_item_count;
    char        git_labels[APP_GIT_MENU_BRANCHES][2 * GIT_NAME_CAPACITY];   // '&' doubled
    char        git_more[64];        // "N more branches not shown"
    // Compare with Remote: the files of the newest diff the worker made, the
    // selected one and its text (a read-only document colored as a diff).
    GitDiffList git_diff;
    u32         git_diff_version;    // 0 until a diff was taken
    UiListView  git_diff_list;
    u32         git_diff_file;       // the file the document shows, INVALID_INDEX for none
    AppDocument git_diff_doc;
    b32         git_diff_asked;      // a diff was asked for since the IDE started
    // Git Changes: the files that differ from HEAD (the newest list the
    // worker made), the selected one and its diff, the commit message, and
    // what Undo Changes asks about.
    GitDiffList git_changes;
    u32         git_changes_version; // 0 until a list was taken
    u32         git_changes_staged;  // its staged files, counted when it is taken
    UiListView  git_changes_list;
    u32         git_changes_file;    // the file the document shows, INVALID_INDEX for none
    AppDocument git_changes_doc;
    b32         git_changes_asked;   // the changes were listed since the IDE started
    UiTextField git_commit_field;
    char        git_commit_text[GIT_COMMIT_MESSAGE_CAPACITY];
    b32         git_undo_open;       // Undo Changes asks first: the changes are lost
    char        git_undo_text[APP_DOCUMENT_PATH + 192];
    char        git_undo_arg[GIT_ARG_CAPACITY];

    // Updates (update.h): the worker (wWinMain starts it, so tests that build
    // the application have none), its newest report and the sign-in dialog.
    UpdateWorker update;
    b32         update_ready;
    UpdateReport update_report;
    u32         update_version;
    b32         update_started;      // the first frame was reported (the build started)
    b32         update_check_asked;  // Check for Updates was chosen: its answer is shown
    u32         update_check_ops;    // ... and the updater's op count then
    UiUpdateDialog update_dialog;

    // Microsoft Defender exclusion offer.
    char*       defender_text;   // APP_DEFENDER_BYTES
    b32         defender_open;
    b32         defender_unprompted;   // offered by the IDE: No remembers the answer
    HANDLE      defender_process;

    // Statistics of the last frame.
    f64         build_ms;
    f64         submit_ms;
    u32         quads;
    u64         frame_bytes;
    b32         overflowed;
};

static App g_app;

static const char g_welcome_text[] =
    "Jooballin IDE\n"
    "\n"
    "Everything in these windows is drawn by the IDE's own Direct3D 11 renderer,\n"
    "TrueType rasterizer, glyph atlas and immediate-mode UI.\n"
    "\n"
    "  File > Open Solution (Ctrl+O), or drop a .sln/.slnx on the window\n"
    "  File > Open Folder (Ctrl+Shift+Alt+O)          a folder, with the targets of its CMakeLists.txt\n"
    "  File > New > Blank Solution (Ctrl+Shift+N), File > Add > New Project\n"
    "  Git > Clone Repository                         a repository from GitHub, into the folder you name\n"
    "  Alt+Shift+O, Alt+Shift+S, Ctrl+Shift+F         open any file, go to symbol, find in files\n"
    "  Alt+O                                          toggle between a C/C++ header and its source file\n"
    "  F5, Ctrl+F5, Ctrl+Shift+B                      debug, start or build the toolbar's startup project\n"
    "  Ctrl+`                                         the terminal: PowerShell in the solution's folder\n"
    "  Arrows, Home, End, Page Up/Down, Left/Right    navigate the Solution Explorer\n"
    "  Ctrl+Alt+click, Alt+drag                       more carets, column selection\n"
    "  Ctrl + wheel, Ctrl + '+' / '-' / '0'           change the code font size\n"
    "  Drag a tab                                     move a panel anywhere, or float it\n"
    "  Alt, Alt + letter, F10                         menus from the keyboard\n"
    "  Right click or the Menu key                    context menus\n"
    "\n"
    "The quick brown fox jumps over the lazy dog. 0123456789\n"
    "Non-ASCII: caf\xC3\xA9, na\xC3\xAFve, \xC3\x85ngstr\xC3\xB6m, \xE2\x82\xAC 42, \xCE\xB1\xCE\xB2\xCE\xB3\n";

// Whether the workspace shows (or loads) a folder rather than a solution.
static b32 app_folder_open(void) {
    const Workspace* ws = &g_app.workspace;
    return ws->state != WORKSPACE_EMPTY && ws->path && solution_path_is_folder(str_cstr(ws->path));
}

// ---------------------------------------------------------------------------
// Strings and fonts.

static u32 app_to_wide(String text, wchar_t* out, u32 capacity) {
    if (capacity == 0) return 0;
    int written = text.len ? MultiByteToWideChar(CP_UTF8, 0, text.data, (int)text.len, out, (int)capacity - 1) : 0;
    if (written < 0) written = 0;
    out[written] = 0;
    return (u32)written;
}

static String app_to_utf8(Arena* arena, const wchar_t* text) {
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, 0, 0, 0, 0);
    if (bytes <= 1) return str_make("", 0);
    char* out = (char*)arena_push(arena, (u64)bytes, 1);
    if (!out || !WideCharToMultiByte(CP_UTF8, 0, text, -1, out, bytes, 0, 0)) return str_make("", 0);
    return str_make(out, (u32)bytes - 1);
}

// Loads the first of `files` found in the Windows font directory.
static b32 app_load_font(u32 id, const char* const* files, u32 count) {
    wchar_t windows[MAX_PATH];
    UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return 0;
    char directory[MAX_PATH * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, windows, -1, directory, (int)sizeof(directory), 0, 0)) return 0;
    for (u32 i = 0; i < count; ++i) {
        char path[MAX_PATH * 3 + 64];
        snprintf(path, sizeof(path), "%s\\Fonts\\%s", directory, files[i]);
        ArenaMark mark = arena_mark(&g_app.ui_memory.fonts);
        String contents;
        if (platform_read_file(&g_app.ui_memory.fonts, &g_app.ui_memory.scratch, str_cstr(path), &contents) &&
            font_init(&g_app.fonts[id], contents.data, contents.len, 0)) {
            snprintf(g_app.font_files[id], sizeof(g_app.font_files[id]), "%s", files[i]);
            g_app.font_loaded[id] = 1;
            return 1;
        }
        arena_restore(mark);
    }
    return 0;
}

static Win32Window* app_window(u32 index) {
    return index == 0 ? &g_app.window : &g_app.floats[index];
}

// Everything shown may have changed: every window draws again.
static void app_dirty(void) {
    g_app.window.dirty = 1;
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        if (g_app.floats[i].hwnd) g_app.floats[i].dirty = 1;
    }
}

static void app_post_sync(void);
static void app_close_window(u32 index);
static u32 app_dock_area(Ui* ui, UiRect r, u32 window);
static u32 app_shortcuts(Ui* ui);

static void app_show_error(const char* first, String detail) {
    snprintf(g_app.error_text, sizeof(g_app.error_text), "%s%.*s", first, (int)MIN(detail.len, 900u), detail.data);
    g_app.error_open = 1;
    app_dirty();
}

// ---------------------------------------------------------------------------
// Recent solutions, kept in the user's local application data.

static void app_recent_save(void) {
    if (!g_app.recent_file || !g_app.recent_file[0]) return;
    for (u32 i = 0; i < WORKSPACE_RECENT_CAPACITY; ++i) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + i);
        const wchar_t* value = 0;
        if (i < g_app.recent.count) {
            app_to_wide(recent_get(&g_app.recent, i), g_app.wide, WORKSPACE_PATH_CAPACITY);
            value = g_app.wide;
        }
        if (!WritePrivateProfileStringW(L"Recent", key, value, g_app.recent_file)) {
            g_app.recent_error = 1;
            return;
        }
    }
    // Flushing the profile cache returns zero even on success.
    WritePrivateProfileStringW(0, 0, 0, g_app.recent_file);
}

static void app_recent_load(void) {
    g_app.recent_file = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, MAX_PATH + 64);
    if (!g_app.recent_file) return;
    g_app.recent_file[0] = 0;
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(0, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, 0, SHGFP_TYPE_CURRENT, base))) {
        g_app.recent_error = 1;
        return;
    }
    swprintf(g_app.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE", base);
    if (!CreateDirectoryW(g_app.recent_file, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        g_app.recent_file[0] = 0;
        g_app.recent_error = 1;
        return;
    }
    swprintf(g_app.recent_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\recent.ini", base);
    g_app.layout_file = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, MAX_PATH + 64);
    if (g_app.layout_file) swprintf(g_app.layout_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\layout.txt", base);
    g_app.toolchain_file = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, MAX_PATH + 64);
    if (g_app.toolchain_file) {
        swprintf(g_app.toolchain_file, MAX_PATH + 64, L"%ls\\JooballinIDE\\toolchain.ini", base);
    }
    // Oldest first, so the newest ends up in front.
    for (u32 n = WORKSPACE_RECENT_CAPACITY; n > 0; --n) {
        wchar_t key[] = L"Recent0";
        key[6] = (wchar_t)(L'0' + n - 1);
        DWORD length = GetPrivateProfileStringW(L"Recent", key, L"", g_app.wide, WORKSPACE_PATH_CAPACITY,
                                                g_app.recent_file);
        if (length == 0 || length >= WORKSPACE_PATH_CAPACITY - 1) continue;
        ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
        recent_add(&g_app.recent, app_to_utf8(&g_app.ui_memory.temp, g_app.wide));
        arena_restore(mark);
    }
}

// ---------------------------------------------------------------------------
// The taskbar's Jump List (jumplist.h): the recent solutions, written by
// the helper on the worker's thread at start-up and whenever the list
// changes.

static void app_jump_list_sync(void) {
    if (!g_app.jump_list_ready) return;
    String paths[WORKSPACE_RECENT_CAPACITY];
    u32 count = 0;
    for (u32 i = 0; i < g_app.recent.count && count < WORKSPACE_RECENT_CAPACITY; ++i) {
        paths[count++] = recent_get(&g_app.recent, i);
    }
    jump_list_worker_post(&g_app.jump_list, paths, count);
}

// Runs on the worker's thread when the user removed solutions.
static void app_jump_list_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_JUMP_LIST, 0, 0);
}

// Solutions removed from the Jump List leave File > Open Recent too, except
// the one open now: it goes back on the Jump List (once, so a shell that
// keeps reporting it cannot make the helper run again and again).
static void app_jump_list_poll(void) {
    if (!g_app.jump_list_ready) return;
    u32 length = jump_list_worker_take_removed(&g_app.jump_list, g_app.jump_list_removed,
                                               sizeof(g_app.jump_list_removed));
    if (!length) return;
    Workspace* ws = &g_app.workspace;
    String open = ws->state == WORKSPACE_READY && ws->path ? str_cstr(ws->path) : str_make("", 0);
    b32 kept = 0;
    u32 removed = jump_list_apply_removed(&g_app.recent, str_make(g_app.jump_list_removed, length), open, &kept);
    if (removed) {
        app_recent_save();
        app_dirty();
    }
    if (kept && !g_app.jump_list_kept) {
        g_app.jump_list_kept = 1;
        app_jump_list_sync();
    }
}

static String app_command_prefix(Arena* arena, String program);

// Names this exe's --recycle helper for deleting files (at start-up, from
// wWinMain, so tests that build the application delete for good instead).
static void app_start_recycler(void) {
    Arena* arena = &g_app.memory.permanent;
    String exe = str_make("", 0);
    if (platform_executable_path(arena, &g_app.ui_memory.temp, &exe)) {
        g_app.workspace.recycle = app_command_prefix(arena, exe);
    }
}

// Starts the Jump List's worker (at start-up, from wWinMain) and writes the
// list once, which also learns what the user removed while the IDE was not
// running.
static void app_start_jump_list(void) {
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String exe = str_make("", 0);
    char line[JUMP_LIST_COMMAND_CAPACITY];
    u32 length = 0;
    line[0] = 0;
    if (platform_executable_path(temp, temp, &exe) && platform_append_argument(line, &length, sizeof(line), exe) &&
        platform_append_argument(line, &length, sizeof(line), STR("--jump-list"))) {
        g_app.jump_list_ready = jump_list_worker_init(&g_app.jump_list, str_make(line, length),
                                                      app_jump_list_notify, 0);
    }
    arena_restore(mark);
    app_jump_list_sync();
}

// The docking layout, saved next to the recent list.

static void app_place_document_panels(void);

// The tab group the panel of `kind` is docked in, or INVALID_INDEX (none,
// or auto-hidden).
static u32 app_docked_group(u32 kind) {
    Dock* d = &g_app.dock;
    u32 panel = dock_find(d, kind, 0);
    return panel != INVALID_INDEX && dock_is_group(d, d->panel_node[panel]) ? d->panel_node[panel] : INVALID_INDEX;
}

// A new Terminal panel under the documents (where the Output panel goes
// too). Returns 0 (adding nothing) when the layout is full.
static b32 app_add_terminal_panel(void) {
    Dock* d = &g_app.dock;
    u32 documents = dock_document_group(d);
    u32 terminal = dock_panel_add(d, APP_PANEL_TERMINAL, 0, 0);
    if (terminal == INVALID_INDEX) return 0;
    if (!dock_is_group(d, documents) || !dock_place(d, terminal, documents, DOCK_BOTTOM, 0, 0.3f)) {
        dock_panel_remove(d, terminal);
        return 0;
    }
    return 1;
}

// Explorer view 0 on the left, documents on the right with the terminal
// under them.
static void app_default_layout(void) {
    Dock* d = &g_app.dock;
    dock_init(d);
    u32 explorer = dock_panel_add(d, APP_PANEL_EXPLORER, 0, 0);
    dock_place_edge(d, explorer, 0, DOCK_LEFT, 0.22f);
    app_add_terminal_panel();
}

// A layout saved before the IDE had a terminal gets one, once (closing it
// later is kept with the layout). Remembered next to the recent solutions.
static void app_layout_add_terminal_once(void) {
    if (!g_app.recent_file || !g_app.recent_file[0]) return;
    if (GetPrivateProfileIntW(L"Layout", L"Terminal", 0, g_app.recent_file)) return;
    Dock* d = &g_app.dock;
    if (dock_find(d, APP_PANEL_TERMINAL, 0) == INVALID_INDEX) {
        // With the Output or Find Results panel when one is docked.
        u32 group = app_docked_group(APP_PANEL_OUTPUT);
        if (group == INVALID_INDEX) group = app_docked_group(APP_PANEL_FIND_RESULTS);
        u32 terminal = group != INVALID_INDEX ? dock_panel_add(d, APP_PANEL_TERMINAL, 0, 0) : INVALID_INDEX;
        if (terminal != INVALID_INDEX && !dock_place(d, terminal, group, DOCK_CENTER, INVALID_INDEX, 0.0f)) {
            dock_panel_remove(d, terminal);
            terminal = INVALID_INDEX;
        }
        if (terminal == INVALID_INDEX) app_add_terminal_panel();
    }
    WritePrivateProfileStringW(L"Layout", L"Terminal", L"1", g_app.recent_file);
    WritePrivateProfileStringW(0, 0, 0, g_app.recent_file);
}

// Saved layouts only hold tool panels; any this version cannot show go.
static void app_check_layout(void) {
    Dock* d = &g_app.dock;
    for (u32 p = 0; p < d->panel_count; ++p) {
        if (!dock_panel_used(d, p)) continue;
        u32 kind = d->panel_kind[p];
        b32 ok = (kind == APP_PANEL_EXPLORER && d->panel_instance[p] < APP_EXPLORER_VIEWS) ||
                 ((kind == APP_PANEL_STATISTICS || kind == APP_PANEL_OUTPUT || kind == APP_PANEL_FIND_RESULTS ||
                   kind == APP_PANEL_TERMINAL || kind == APP_PANEL_GIT_DIFF || kind == APP_PANEL_GIT_CHANGES ||
                   kind == APP_PANEL_ERROR_LIST) &&
                  d->panel_instance[p] == 0);
        if (!ok) dock_panel_remove(d, p);
    }
}

static void app_layout_load(void) {
    app_default_layout();
    if (!g_app.layout_file || !g_app.layout_file[0] || !g_app.layout_text) return;
    HANDLE file = CreateFileW(g_app.layout_file, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD read = 0;
    BOOL ok = ReadFile(file, g_app.layout_text, APP_LAYOUT_BYTES, &read, 0);
    CloseHandle(file);
    if (!ok || read == 0 || read >= APP_LAYOUT_BYTES) return;
    if (dock_load(&g_app.dock, str_make(g_app.layout_text, read), g_panel_names, APP_PANEL_KINDS)) {
        app_check_layout();
        dock_document_group(&g_app.dock);
        app_layout_add_terminal_once();
    } else {
        app_default_layout();
    }
}

static void app_track_save(void);

static b32 app_layout_save(void) {
    app_track_save();
    if (!g_app.layout_file || !g_app.layout_file[0] || !g_app.layout_text) return 0;
    u32 length = dock_save(&g_app.dock, g_panel_names, APP_PANEL_KINDS, g_app.layout_text, APP_LAYOUT_BYTES);
    if (length >= APP_LAYOUT_BYTES) return 0;
    HANDLE file = CreateFileW(g_app.layout_file, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    BOOL ok = WriteFile(file, g_app.layout_text, length, &written, 0);
    CloseHandle(file);
    return ok && written == length;
}

// View > Reset Layout: the default layout with the open documents in it.
static void app_reset_layout(void) {
    g_app.ui_dock.drag_panel = INVALID_INDEX;
    app_default_layout();
    app_place_document_panels();
    app_dirty();
}

// ---------------------------------------------------------------------------
// Panels and documents.

// Focus ids of panel contents (stable whatever group shows them).
static UiId app_document_id(const AppDocument* doc) {
    u64 slot = doc == &g_app.welcome  ? (u64)APP_DOCUMENT_SLOTS
             : doc == &g_app.output ? (u64)APP_DOCUMENT_SLOTS + 1
             : doc == &g_app.git_diff_doc ? (u64)APP_DOCUMENT_SLOTS + 2
             : doc == &g_app.git_changes_doc ? (u64)APP_DOCUMENT_SLOTS + 3
                                    : (u64)(doc - g_app.documents);
    return ui_part_id(0x646F63756D656E74ull, slot);
}

static UiId app_explorer_id(u32 view) {
    return ui_part_id(0x6578706C6F726572ull, view);
}

static UiId app_terminal_id(void) {
    return ui_part_id(0x7465726D696E616Cull, 0);
}

// The document a panel shows (a file, the welcome page or the build's
// output), or null.
static AppDocument* app_panel_document(u32 panel) {
    Dock* d = &g_app.dock;
    if (!dock_panel_used(d, panel)) return 0;
    if (d->panel_kind[panel] == APP_PANEL_DOCUMENT) return &g_app.documents[d->panel_instance[panel]];
    if (d->panel_kind[panel] == APP_PANEL_WELCOME) return &g_app.welcome;
    if (d->panel_kind[panel] == APP_PANEL_OUTPUT) return &g_app.output;
    return 0;
}

// The document of a panel that shows a file on disk, or null.
static AppDocument* app_file_panel_document(u32 panel) {
    Dock* d = &g_app.dock;
    if (!dock_panel_used(d, panel) || d->panel_kind[panel] != APP_PANEL_DOCUMENT) return 0;
    return &g_app.documents[d->panel_instance[panel]];
}

// Documents nothing edits: the welcome page, the build's output, the
// metadata of reference assemblies and the diffs of Compare with Remote and
// Git Changes.
static b32 app_read_only(const AppDocument* doc) {
    return doc == &g_app.welcome || doc == &g_app.output || doc == &g_app.git_diff_doc ||
           doc == &g_app.git_changes_doc || doc->metadata[0] != 0;
}

// The file activated last (not the welcome page), or null.
static AppDocument* app_active_document(void) {
    u32 panel = g_app.dock.active_document;
    if (!dock_panel_used(&g_app.dock, panel) || g_app.dock.panel_kind[panel] != APP_PANEL_DOCUMENT) return 0;
    return &g_app.documents[g_app.dock.panel_instance[panel]];
}

static u32 app_document_count(void) {
    u32 count = 0;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) count += g_app.documents[i].used ? 1u : 0u;
    return count;
}

// Moves the keyboard focus into a panel.
static void app_focus_panel(u32 panel) {
    Dock* d = &g_app.dock;
    if (!dock_panel_used(d, panel)) return;
    AppDocument* doc = app_panel_document(panel);
    if (doc) ui_set_focus(&g_app.ui, app_document_id(doc));
    else if (d->panel_kind[panel] == APP_PANEL_EXPLORER) ui_set_focus(&g_app.ui, app_explorer_id(d->panel_instance[panel]));
    else if (d->panel_kind[panel] == APP_PANEL_TERMINAL) ui_set_focus(&g_app.ui, app_terminal_id());
}

static void app_activate_panel(u32 panel) {
    dock_activate(&g_app.dock, panel);
    AppDocument* doc = app_panel_document(panel);
    if (doc) doc->last_used = ++g_app.document_clock;
    if (dock_panel_used(&g_app.dock, panel) && g_app.dock.panel_kind[panel] == APP_PANEL_EXPLORER) {
        g_app.explorer_view = g_app.dock.panel_instance[panel];
    }
    app_dirty();
}

// Navigate Backward (step -1) and Forward (+1) through the tab history.
static void app_navigate_tabs(s32 step) {
    u32 panel = dock_history_step(&g_app.dock, step);
    if (panel == INVALID_INDEX) return;
    app_activate_panel(panel);
    app_focus_panel(panel);
}

// Ctrl+Tab (step 1) and Ctrl+Shift+Tab (-1), as in Visual Studio: each press
// shows the next document in the order they were last used, and releasing
// Ctrl keeps the one shown (app_end_document_cycle). So a quick Ctrl+Tab
// goes back and forth between the two most recent documents.
static void app_cycle_documents(s32 step) {
    u32 panel = dock_recent_step(&g_app.dock, step);
    if (panel == INVALID_INDEX) return;
    app_activate_panel(panel);
    app_focus_panel(panel);
    // Chosen from the menu, or Ctrl already released: nothing more to cycle.
    if (!(win32_ui_modifiers() & UI_MOD_CTRL)) {
        dock_recent_end(&g_app.dock);
        return;
    }
    // Whichever window has the keyboard sees Ctrl released and draws the
    // frame that ends the cycle.
    for (u32 i = 0; i < DOCK_MAX_WINDOWS; ++i) app_window(i)->ctrl_up_frame = 1;
}

// Ends a Ctrl+Tab cycle once Ctrl is up (every frame; the window draws one
// when Ctrl is released).
static void app_end_document_cycle(void) {
    if (g_app.dock.recent_cycling && !(win32_ui_modifiers() & UI_MOD_CTRL)) dock_recent_end(&g_app.dock);
}

// A panel of a kind placed where documents go (made when missing).
static u32 app_show_document_panel(u32 kind) {
    Dock* d = &g_app.dock;
    u32 panel = dock_find(d, kind, 0);
    if (panel == INVALID_INDEX) {
        panel = dock_panel_add(d, kind, 0, DOCK_PANEL_DOCUMENT);
        if (panel == INVALID_INDEX) return INVALID_INDEX;
        if (!dock_place_document(d, panel)) {
            dock_panel_remove(d, panel);
            return INVALID_INDEX;
        }
    }
    app_activate_panel(panel);
    return panel;
}

static void app_remove_kind(u32 kind) {
    for (u32 panel = dock_find(&g_app.dock, kind, 0); panel != INVALID_INDEX; panel = dock_find(&g_app.dock, kind, 0)) {
        dock_panel_remove(&g_app.dock, panel);
    }
    app_dirty();
}

static void app_show_welcome(void) {
    g_app.welcome.panel = app_show_document_panel(APP_PANEL_WELCOME);
}

static void app_close_document(AppDocument* doc) {
    if (doc == &g_app.welcome) {
        app_remove_kind(APP_PANEL_WELCOME);
        g_app.welcome.panel = INVALID_INDEX;
        return;
    }
    dock_panel_remove(&g_app.dock, doc->panel);
    if (doc->live_text && g_app.search_ready) search_live_close(&g_app.search, str_cstr(doc->path));
    doc->live_text = 0;
    doc->used = 0;
    doc->panel = INVALID_INDEX;
    doc->metadata[0] = 0;
    if (g_app.find_document == doc) g_app.find_document = 0;
    if (g_app.definition_doc == doc) g_app.definition_doc = 0;
    if (g_app.rename_doc == doc) {
        g_app.rename_doc = 0;
        g_app.rename_open = 0;
        g_app.rename_waiting = 0;
    }
    app_dirty();
}

static void app_close_all_documents(void) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (g_app.documents[i].used) app_close_document(&g_app.documents[i]);
    }
    app_remove_kind(APP_PANEL_DETAILS);
}

// A free document slot, closing the least recently used document without
// unsaved changes when all are taken. INVALID_INDEX when every one has changes.
static u32 app_free_slot(void) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (!g_app.documents[i].used) return i;
    }
    u32 oldest = INVALID_INDEX;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (editor_dirty(&doc->editor)) continue;
        if (oldest == INVALID_INDEX || doc->last_used < g_app.documents[oldest].last_used) oldest = i;
    }
    if (oldest == INVALID_INDEX) return INVALID_INDEX;
    app_close_document(&g_app.documents[oldest]);
    return oldest;
}

static b32 app_any_unsaved(void) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (g_app.documents[i].used && editor_dirty(&g_app.documents[i].editor)) return 1;
    }
    return 0;
}

static u32 app_file_icon(String path) {
    // The icon table belongs to the loader while it runs.
    if (g_app.workspace.thread_running) return g_app.icons.stock[WIN32_ICON_FILE];
    return win32_icons_file(&g_app.icons, path, 1);
}

// Opens `text` (copied) in a new tab named `path`.
static b32 app_open_text(String path, u32 node, String text, const char** error) {
    *error = 0;
    if (text.len > APP_DOCUMENT_BYTES) {
        *error = "File is too large to open here.";
        return 0;
    }
    u32 slot = app_free_slot();
    if (slot == INVALID_INDEX) {
        *error = "Every tab has unsaved changes; save or close one first.";
        return 0;
    }
    AppDocument* doc = &g_app.documents[slot];
    if (!editor_set_text(&doc->editor, text)) {
        *error = "File has too many lines to open here.";
        return 0;
    }
    Dock* d = &g_app.dock;
    u32 panel = dock_panel_add(d, APP_PANEL_DOCUMENT, slot, DOCK_PANEL_DOCUMENT);
    if (panel != INVALID_INDEX && !dock_place_document(d, panel)) {
        dock_panel_remove(d, panel);
        panel = INVALID_INDEX;
    }
    if (panel == INVALID_INDEX) {
        *error = "There is no room for another tab.";
        return 0;
    }
    u32 path_len = MIN(path.len, (u32)APP_DOCUMENT_PATH - 1);
    memcpy(doc->path, path.data, path_len);
    doc->path[path_len] = 0;
    doc->node = node;
    doc->language = (u32)syntax_language_from_path(path);
    doc->metadata[0] = 0;
    doc->label[0] = 0;
    ui_editor_view_init(&doc->view);
    doc->icon = app_file_icon(path);
    doc->live_version = doc->editor.version;
    doc->live_text = 0;
    doc->used = 1;
    doc->panel = panel;
    app_activate_panel(panel);
    return 1;
}

// Activates the tab already showing a file; 0 when none does.
static b32 app_activate_open_file(String path, u32 node) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (doc->used && ((node != INVALID_INDEX && doc->node == node) || (path.len && str_cstr(doc->path) == path))) {
            // A reload forgot the node: the path finds it again.
            if (node != INVALID_INDEX) doc->node = node;
            app_activate_panel(doc->panel);
            return 1;
        }
    }
    return 0;
}

// Opens a file in a tab (or activates the tab already showing it).
static b32 app_open_file(String path, u32 node, const char** error) {
    *error = 0;
    if (app_activate_open_file(path, node)) return 1;
    if (path.len >= APP_DOCUMENT_PATH) {
        *error = "The path of this file is too long.";
        return 0;
    }
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String text;
    b32 ok = workspace_read_text(temp, &g_app.ui_memory.scratch, path, APP_DOCUMENT_BYTES, &text, error) &&
             app_open_text(path, node, text, error);
    arena_restore(mark);
    return ok;
}

// Toggle Header/Source opens the header of the active C/C++ source file, or
// the source file of the active header: a solution file in the same folder
// at once, else (after the counterpart finder looked on disk) the file next
// to it on disk, else the solution's nearest one.
static void app_open_counterpart(String path, u32 node) {
    const char* error = 0;
    if (app_open_file(path, node, &error)) {
        app_focus_panel(g_app.dock.active_document);
    } else {
        char first[160];
        snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
        app_show_error(first, path);
    }
    app_dirty();
}

// The solution's file that pairs with `path`, or INVALID_INDEX.
static u32 app_solution_counterpart(String path) {
    if (!workspace_ready(&g_app.workspace) || !g_app.search_ready) return INVALID_INDEX;
    return search_find_counterpart(&g_app.search, path);
}

// Opens the solution's file that pairs with `path`; beeps when there is none.
static void app_open_solution_counterpart(String path) {
    u32 file = app_solution_counterpart(path);
    if (file == INVALID_INDEX) {
        MessageBeep(MB_OK);
        return;
    }
    app_open_counterpart(search_file_path(&g_app.search, file), g_app.search.file_node[file]);
}

static void app_toggle_header_source(void) {
    AppDocument* doc = app_active_document();
    if (!doc) return;
    String path = str_cstr(doc->path);
    if (!tree_counterpart_kind(path)) {
        MessageBeep(MB_OK);
        return;
    }
    u32 file = app_solution_counterpart(path);
    String found = file != INVALID_INDEX ? search_file_path(&g_app.search, file) : str_make("", 0);
    if (file != INVALID_INDEX && path_eq(path_directory(found), path_directory(path))) {
        g_app.counterpart_request = 0;
        app_open_counterpart(found, g_app.search.file_node[file]);
        return;
    }
    u32 request = g_app.counterpart_ready ? counterpart_finder_post(&g_app.counterpart, path) : 0;
    if (request && path.len < sizeof(g_app.counterpart_file)) {
        g_app.counterpart_request = request;
        memcpy(g_app.counterpart_file, path.data, path.len);
        g_app.counterpart_file[path.len] = 0;
        return;
    }
    g_app.counterpart_request = 0;
    app_open_solution_counterpart(path);
}

// Runs on the revealer's thread when a folder could not be opened.
static void app_reveal_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_REVEAL, 0, 0);
}

static void app_reveal_poll(void) {
    u32 kind = 0;
    if (!revealer_take_failure(&g_app.revealer, &kind)) return;
    app_show_error(kind == REVEAL_TERMINAL ? "Unable to open a terminal in the folder." :
                                            "Unable to open the folder in File Explorer.", STR(""));
}

// Opens the folder that holds `path` (a file, project or solution) in File
// Explorer or a terminal, on the revealer's thread.
static void app_reveal(u32 kind, String path) {
    if (!path.len) return;
    if (!g_app.revealer_ready || !revealer_post(&g_app.revealer, kind, path)) {
        app_show_error("The folder cannot be opened: ", path);
    }
}

// Runs on the counterpart finder's thread when it has an answer.
static void app_counterpart_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_COUNTERPART, 0, 0);
}

// The answer to the waiting request, for the file it was asked for while it
// is still the active one.
static void app_counterpart_poll(void) {
    if (!g_app.counterpart_request) return;
    char found[APP_DOCUMENT_PATH];
    u32 length = 0;
    if (!counterpart_finder_answer(&g_app.counterpart, g_app.counterpart_request, found, sizeof(found), &length)) {
        return;
    }
    g_app.counterpart_request = 0;
    AppDocument* doc = app_active_document();
    if (!doc || strcmp(doc->path, g_app.counterpart_file) != 0) return;
    if (length) app_open_counterpart(str_make(found, length), INVALID_INDEX);
    else app_open_solution_counterpart(str_cstr(doc->path));
}

// Opens a file chosen outside the solution (dialog, drop, command line).
static void app_open_file_path(String path) {
    const char* error = 0;
    if (app_open_file(path, INVALID_INDEX, &error)) return;
    char first[160];
    snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
    app_show_error(first, path);
}

// Writes a document to its file: to a temporary file next to it first, which
// then replaces the original, so a failed save never leaves half a file.
static void app_git_changes_soon(void);

static b32 app_save_document(AppDocument* doc) {
    if (!doc->path[0]) return 1;   // a reference assembly's metadata: nothing to save
    String text = editor_text(&doc->editor);
    Arena* temp = &g_app.ui_memory.temp;
    Arena* scratch = &g_app.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String path = str_cstr(doc->path);
    String saving = str_concat(temp, path, STR(".jooballin-save"));
    PlatformFile file;
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = saving.len && platform_file_create(scratch, saving, &file);
    if (ok) {
        ok = platform_file_write(&file, text.data, text.len);
        platform_file_close(&file);
        ok = ok && platform_replace_file(scratch, saving, path);
        if (!ok) platform_delete_file(scratch, saving);
    }
    arena_restore(scratch_mark);
    arena_restore(mark);
    if (!ok) {
        app_show_error("Unable to save\n", path);
        return 0;
    }
    editor_mark_saved(&doc->editor);
    app_git_changes_soon();
    app_dirty();
    return 1;
}

static b32 app_save_all(void) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (doc->used && editor_dirty(&doc->editor) && !app_save_document(doc)) return 0;
    }
    return 1;
}

// Asks before closing document `slot`, or before `command` closes every
// document (slot -1), throws away unsaved changes. Returns 1 when it may go
// ahead now; otherwise the question is shown and the answer continues it.
// For a document, `command` (0 for none) runs again once it was closed, so
// a command closing several tabs goes on with the rest.
static b32 app_check_unsaved(u32 command, s32 slot) {
    if (g_app.unsaved_answered) return 1;
    b32 dirty = slot >= 0 ? editor_dirty(&g_app.documents[slot].editor) : app_any_unsaved();
    if (!dirty) return 1;
    g_app.prompt_open = 1;
    g_app.prompt_document = slot;
    g_app.prompt_command = command;
    if (slot >= 0) {
        String name = path_file_name(str_cstr(g_app.documents[slot].path));
        snprintf(g_app.prompt_text, sizeof(g_app.prompt_text), "Save changes to %.*s before closing it?",
                 (int)MIN(name.len, 400u), name.data);
    } else {
        snprintf(g_app.prompt_text, sizeof(g_app.prompt_text), "Save changes to open files before continuing?");
    }
    app_dirty();
    return 0;
}

// Closes a panel's tab: documents ask about unsaved changes first (and
// `then`, when not 0, runs once the answer closed it).
static void app_request_close_panel_then(u32 panel, u32 then) {
    Dock* d = &g_app.dock;
    if (!dock_panel_used(d, panel)) return;
    u32 kind = d->panel_kind[panel];
    if (kind == APP_PANEL_DOCUMENT) {
        s32 slot = (s32)d->panel_instance[panel];
        if (app_check_unsaved(then, slot)) app_close_document(&g_app.documents[slot]);
    } else if (kind == APP_PANEL_WELCOME) {
        app_close_document(&g_app.welcome);
    } else {
        if (kind == APP_PANEL_EXPLORER && g_app.explorer_view == d->panel_instance[panel]) g_app.explorer_view = 0;
        dock_panel_remove(d, panel);
        app_dirty();
    }
}

static void app_request_close_panel(u32 panel) {
    app_request_close_panel_then(panel, 0);
}

// The tabs before (or after) `panel` in its group, in the bar's order.
// Returns how many were written to `out`.
static u32 app_tabs_beside(u32 panel, b32 right, u32* out, u32 capacity) {
    Dock* d = &g_app.dock;
    if (!dock_panel_used(d, panel) || d->panel_node[panel] == INVALID_INDEX) return 0;
    u32 tabs[DOCK_MAX_PANELS];
    u32 count = dock_tabs(d, d->panel_node[panel], tabs, DOCK_MAX_PANELS);
    u32 at = 0;
    while (at < count && tabs[at] != panel) ++at;
    if (at == count) return 0;
    u32 first = right ? at + 1 : 0;
    u32 end = right ? count : at;
    u32 n = 0;
    for (u32 i = first; i < end && n < capacity; ++i) out[n++] = tabs[i];
    return n;
}

// Close Tabs to the Left / Right of `panel`, in the bar's order. A tab with
// unsaved changes asks first: Save or Don't Save closes it and `command` runs
// again for the rest, Cancel keeps it and the tabs after it. Once they are
// closed, `panel` is the group's shown tab and has the keyboard.
static void app_close_tabs_beside(u32 panel, b32 right, u32 command) {
    u32 tabs[DOCK_MAX_PANELS];
    u32 count = app_tabs_beside(panel, right, tabs, DOCK_MAX_PANELS);
    for (u32 i = 0; i < count && !g_app.prompt_open; ++i) app_request_close_panel_then(tabs[i], command);
    if (!g_app.prompt_open && dock_panel_used(&g_app.dock, panel)) {
        app_activate_panel(panel);
        app_focus_panel(panel);
    }
    app_post_sync();
    app_dirty();
}

static void app_post_command(u32 command);
static void app_intellisense(u32 command);

// The answer to the unsaved changes question: 1 Save, 2 Don't Save, 3 Cancel.
static void app_answer_unsaved(u32 answer) {
    g_app.prompt_open = 0;
    if (answer == 3 || answer == 0) return;
    s32 slot = g_app.prompt_document;
    if (slot >= 0 && slot < APP_DOCUMENT_SLOTS && g_app.documents[slot].used) {
        if (answer == 1 && !app_save_document(&g_app.documents[slot])) return;
        app_close_document(&g_app.documents[slot]);
        app_post_command(g_app.prompt_command);
        return;
    }
    if (answer == 1 && !app_save_all()) return;
    // The command runs from the message loop (it may show dialogs).
    g_app.unsaved_answered = 1;
    if (g_app.prompt_command == APP_CMD_EXIT || g_app.prompt_command == APP_CMD_CLOSE) g_app.exit_confirmed = 1;
    app_post_command(g_app.prompt_command);
}

// ---------------------------------------------------------------------------
// Solution Explorer.

// The Explorer of a view, or null while it has none.
static Explorer* app_view_explorer(u32 view) {
    Workspace* ws = &g_app.workspace;
    if (!workspace_ready(ws) || view >= APP_EXPLORER_VIEWS) return 0;
    if (view == 0) return &ws->explorer;
    return g_app.explorers[view].ready ? &g_app.explorers[view].explorer : 0;
}

// Forgets every view's rows (a solution is about to load or close).
static void app_reset_views(void) {
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
        AppExplorerView* view = &g_app.explorers[v];
        view->ready = 0;
        memset(&view->explorer, 0, sizeof(view->explorer));
        ui_tree_view_init(&view->tree);
        view->selected_node = INVALID_INDEX;
        view->tracked_node = INVALID_INDEX;
    }
    g_app.selected_node = INVALID_INDEX;
}

static void app_set_details(u32 node, const char* error) {
    g_app.details_node = node;
    g_app.details_error = error;
    g_app.details_scroll = 0.0f;
    ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
    String text = workspace_details(&g_app.workspace, &g_app.ui_memory.temp, node);
    g_app.details_length = MIN(text.len, (u32)APP_DETAILS_BYTES);
    memcpy(g_app.details, text.data, g_app.details_length);
    arena_restore(mark);
    app_dirty();
}

// Shows a node: text files and project files open in a tab, anything else
// shows its details.
static void app_select_node(u32 node) {
    Workspace* ws = &g_app.workspace;
    g_app.selected_node = node;
    if (!workspace_ready(ws) || node >= ws->tree.count) return;
    TreeNode* n = &ws->tree.nodes[node];
    const char* error = 0;
    if (n->kind == NODE_FILE || n->kind == NODE_SOLUTION_FILE) {
        String path = tree_node_path(&ws->tree, &ws->sol, node);
        if (workspace_is_text_file(path) && app_open_file(path, node, &error)) return;
    } else if (n->kind == NODE_PROJECT || n->kind == NODE_PROJECT_UNAVAILABLE) {
        // Project files are MSBuild XML, whatever their extension.
        String path = tree_node_path(&ws->tree, &ws->sol, node);
        if (path.len && app_open_file(path, node, &error)) return;
    }
    app_set_details(node, error);
    app_show_document_panel(APP_PANEL_DETAILS);
}

// Keeps a view's selected row on its selected node after rows changed.
static void app_sync_tree_selection(u32 view) {
    Explorer* e = app_view_explorer(view);
    AppExplorerView* v = &g_app.explorers[view];
    v->tree.selected = e ? explorer_row(e, v->selected_node) : INVALID_INDEX;
    app_dirty();
}

// The node of the active document (INVALID_INDEX for files outside the
// solution, the welcome page and when no file is active).
static u32 app_active_node(void) {
    AppDocument* doc = app_active_document();
    return doc && doc->node < g_app.workspace.tree.count ? doc->node : INVALID_INDEX;
}

// Track Active Item, like Visual Studio's: when another file of the solution
// becomes the active document (a tab clicked, a file opened), the view
// selects its node, expanding its parents, and scrolls it into view. Only a
// change is followed, so the user can still collapse or select other rows
// while the file stays active. Costs a compare per frame until then.
static void app_track_active(u32 view) {
    AppExplorerView* v = &g_app.explorers[view];
    Explorer* e = app_view_explorer(view);
    if (!v->track || !e) return;
    u32 node = app_active_node();
    if (node == v->tracked_node) return;
    v->tracked_node = node;
    if (node == INVALID_INDEX) return;
    u32 row = explorer_reveal(e, node);
    if (row == INVALID_INDEX) return;
    v->tree.selected = row;
    v->tree.reveal = row;
    v->selected_node = node;
    g_app.selected_node = node;
    app_dirty();
}

// Turns a view's Track Active Item on or off; turning it on follows the
// active file at once.
static void app_set_track_active(u32 view, b32 on) {
    if (view >= APP_EXPLORER_VIEWS) return;
    AppExplorerView* v = &g_app.explorers[view];
    v->track = on ? 1 : 0;
    v->tracked_node = INVALID_INDEX;
    app_dirty();
}

// Track Active Item of each view is kept next to the recent solutions. It
// is read at start-up and written with the layout when the IDE closes, and
// only when it changed: clicking the button never waits on the disk.
#define APP_TRACK_SECTION L"Solution Explorer"

static void app_track_key(u32 view, wchar_t* key, u32 capacity) {
    swprintf(key, capacity, L"TrackActiveItem%u", view + 1);
}

static void app_track_load(void) {
    b32 file = g_app.recent_file && g_app.recent_file[0];
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
        wchar_t key[32];
        app_track_key(v, key, ARRAY_COUNT(key));
        AppExplorerView* view = &g_app.explorers[v];
        view->track = file ? GetPrivateProfileIntW(APP_TRACK_SECTION, key, 1, g_app.recent_file) != 0 : 1;
        view->track_saved = view->track;
        view->tracked_node = INVALID_INDEX;
    }
}

static void app_track_save(void) {
    if (!g_app.recent_file || !g_app.recent_file[0]) return;
    b32 wrote = 0;
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
        AppExplorerView* view = &g_app.explorers[v];
        if ((view->track != 0) == (view->track_saved != 0)) continue;
        wchar_t key[32];
        app_track_key(v, key, ARRAY_COUNT(key));
        if (WritePrivateProfileStringW(APP_TRACK_SECTION, key, view->track ? L"1" : L"0", g_app.recent_file)) {
            view->track_saved = view->track;
            wrote = 1;
        }
    }
    if (wrote) WritePrivateProfileStringW(0, 0, 0, g_app.recent_file);
}

static u32 app_node_icon(u32 node, b32 expanded) {
    Workspace* ws = &g_app.workspace;
    const TreeNode* n = &ws->tree.nodes[node];
    const u32* stock = g_app.icons.stock;
    switch (n->kind) {
    case NODE_SOLUTION:
        if (ws->sol.format == SOLUTION_FORMAT_FOLDER) return stock[expanded ? WIN32_ICON_FOLDER_OPEN : WIN32_ICON_FOLDER];
        return stock[WIN32_ICON_SOLUTION];
    case NODE_SOLUTION_FOLDER:
    case NODE_FOLDER:
    case NODE_GROUP: return stock[expanded ? WIN32_ICON_FOLDER_OPEN : WIN32_ICON_FOLDER];
    case NODE_PROJECT: return stock[WIN32_ICON_PROJECT];
    case NODE_PROJECT_UNAVAILABLE:
    case NODE_DIAGNOSTIC: return stock[WIN32_ICON_WARNING];
    case NODE_REFERENCE: return stock[WIN32_ICON_REFERENCE];
    case NODE_SOLUTION_FILE:
    case NODE_FILE: return win32_icons_file(&g_app.icons, n->label, 0);
    default: return stock[WIN32_ICON_INFO];
    }
}

static void app_tree_row(void* user, u32 row, UiTreeRow* out) {
    const Explorer* e = (const Explorer*)user;
    u32 node = e->rows[row];
    const TreeNode* n = &g_app.workspace.tree.nodes[node];
    b32 expanded = e->expanded[node] != 0;
    out->label = n->label;
    out->depth = e->depths[row];
    out->flags = 0;
    if (n->child_count) out->flags |= UI_TREE_HAS_CHILDREN;
    if (expanded) out->flags |= UI_TREE_EXPANDED;
    if (n->kind == NODE_PROJECT_UNAVAILABLE) out->flags |= UI_TREE_DIM;
    out->icon = win32_icons_image(&g_app.icons, app_node_icon(node, expanded), &g_app.atlas,
                                  (u32)g_app.ui.m.icon_size);
}

static void app_build_targets_reset(void);
static b32 app_debugger_find(void);
static void app_terminal_follow_solution(void);

static void app_refs_post(void);

static void app_reveal_created(u32 node);
static void app_reveal_renamed(u32 node);
static void app_file_rename_done(b32 ok);
static void app_delete_done(b32 ok);

// Hands C# completion what the loaded solution's C# projects compile
// against: it reads their namespaces on its own thread.
static void app_post_references(void) {
    Workspace* ws = &g_app.workspace;
    if (!g_app.completion.worker) return;
    String spec = workspace_ready(ws) ? str_make(ws->dotnet_spec, ws->dotnet_spec_len) : str_make("", 0);
    completion_worker_references(g_app.completion.worker, spec, workspace_ready(ws) && ws->dotnet_spec_truncated);
}

// The first line of the message that says creating `kind` failed.
static const char* app_create_failure(u32 kind) {
    switch (kind) {
    case SCAFFOLD_SOLUTION: return "Unable to create the solution:\n";
    case SCAFFOLD_ITEM: return "Unable to add the file:\n";
    case SCAFFOLD_PACKAGE_REFERENCE:
    case SCAFFOLD_ASSEMBLY_REFERENCE:
    case SCAFFOLD_PROJECT_REFERENCE: return "Unable to add the reference:\n";
    case SCAFFOLD_REMOVE_REFERENCE: return "Unable to remove the reference:\n";
    case SCAFFOLD_RENAME: return "Unable to rename:\n";
    case SCAFFOLD_DELETE: return "Unable to delete:\n";
    case SCAFFOLD_SUBSYSTEM: return "Unable to change the subsystem:\n";
    default: return "Unable to create the project:\n";
    }
}

// ---------------------------------------------------------------------------
// Open tabs kept with the solution (session.h): opening a solution again
// opens the files it had open, in their order, with the carets where they
// were and the tab that was active active. The session thread does the
// disk work; tabs stream in as it reads them.

// The documents showing files, in tab order (group by group), with their
// carets and the active one.
static void app_session_collect(SessionTabs* out) {
    Dock* d = &g_app.dock;
    out->count = 0;
    out->active = INVALID_INDEX;
    u32 slots[APP_DOCUMENT_SLOTS] = {};
    u64 keys[APP_DOCUMENT_SLOTS] = {};
    u32 count = 0;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (!doc->used || !doc->path[0] || doc->metadata[0] || !dock_panel_used(d, doc->panel)) continue;
        u64 key = ((u64)dock_panel_window(d, doc->panel) << 56) | ((u64)(d->panel_node[doc->panel] & 0xFFFFFFu) << 32) |
                  (u64)dock_tab_index(d, doc->panel);
        u32 at = count++;
        while (at > 0 && keys[at - 1] > key) {
            keys[at] = keys[at - 1];
            slots[at] = slots[at - 1];
            --at;
        }
        keys[at] = key;
        slots[at] = i;
    }
    f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
    for (u32 i = 0; i < count && out->count < SESSION_MAX_TABS; ++i) {
        AppDocument* doc = &g_app.documents[slots[i]];
        EditorBuffer* e = &doc->editor;
        SessionTab* tab = &out->tabs[out->count];
        tab->path = str_cstr(doc->path);
        u32 head = e->caret_count && e->primary < e->caret_count ? e->carets[e->primary].head : 0;
        tab->line = editor_line_of(e, head);
        tab->column = head - editor_line_start(e, tab->line);
        tab->top = doc->view.scroll_y > 0.0f ? (u32)(doc->view.scroll_y / line_h) : 0u;
        if (doc->panel == d->active_document) out->active = out->count;
        ++out->count;
    }
}

// What a save depends on besides the carets: the files, their order and
// the active one.
static u64 app_session_key(const SessionTabs* tabs) {
    u64 h = 1469598103934665603ull ^ tabs->count ^ ((u64)tabs->active << 32);
    for (u32 i = 0; i < tabs->count; ++i) h = (h ^ str_hash_nocase(tabs->tabs[i].path)) * 1099511628211ull;
    return h;
}

// Posts the tabs of the solution being tracked to be written; unless
// `force`, only when the files, their order or the active one changed.
static void app_session_save(b32 force) {
    if (!g_app.session_ready || !g_app.session_solution[0]) return;
    SessionTabs tabs;
    memset(&tabs, 0, sizeof(tabs));
    app_session_collect(&tabs);
    u64 key = app_session_key(&tabs);
    if (!force && key == g_app.session_key) return;
    g_app.session_key = key;
    String solution = str_cstr(g_app.session_solution);
    // No tabs: the list goes.
    u32 length = tabs.count ? session_format(solution, &tabs, g_app.session_text, SESSION_TEXT_CAPACITY) : 0;
    if (tabs.count && !length) return;
    u32 save = session_worker_save(&g_app.session, solution, str_make(g_app.session_text, length));
    if (save) g_app.session_save = save;
}

// After frames: a change of the layout may have opened, closed, moved or
// activated a tab.
static void app_session_track(void) {
    if (g_app.dock.version == g_app.session_dock_version) return;
    g_app.session_dock_version = g_app.dock.version;
    app_session_save(0);
}

// Starts tracking the tabs of the solution loaded, as they are now.
static void app_session_follow(void) {
    Workspace* ws = &g_app.workspace;
    if (!g_app.session_ready || !workspace_ready(ws) || strlen(ws->path) >= SESSION_PATH_CAPACITY) return;
    memcpy(g_app.session_solution, ws->path, strlen(ws->path) + 1);
    SessionTabs tabs;
    memset(&tabs, 0, sizeof(tabs));
    app_session_collect(&tabs);
    g_app.session_key = app_session_key(&tabs);
    g_app.session_dock_version = g_app.dock.version;
}

// Before the documents of the solution close (another solution, Close
// Solution, a new solution): its tabs are saved as they are, carets and
// all, and a restore still in flight is dropped.
static void app_session_leave(void) {
    if (!g_app.session_ready) return;
    app_session_save(1);
    g_app.session_solution[0] = 0;
    if (g_app.session_request) session_worker_cancel(&g_app.session);
    g_app.session_request = 0;
    g_app.session_wanted = 0;
    g_app.session_active_panel = INVALID_INDEX;
    g_app.session_opened = 0;
}

// A solution finished loading: one opened (not reloaded) gets its tabs back.
static void app_session_loaded(void) {
    Workspace* ws = &g_app.workspace;
    if (!g_app.session_ready || !g_app.session_wanted || ws->state == WORKSPACE_LOADING) return;
    g_app.session_wanted = 0;
    if (!workspace_ready(ws)) return;
    g_app.session_request = session_worker_restore(&g_app.session, str_cstr(ws->path));
    g_app.session_active_panel = INVALID_INDEX;
    g_app.session_opened = 0;
    if (!g_app.session_request) app_session_follow();
}

// Opens a restored tab (unless the file is open already), with its caret
// and the lines shown where they were.
static void app_session_open(const SessionTab* tab, String text, b32 active) {
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (doc->used && path_eq(str_cstr(doc->path), tab->path)) return;
    }
    const char* error = 0;
    // A file that no longer fits (or every tab has unsaved changes) stays closed.
    if (!app_open_text(tab->path, INVALID_INDEX, text, &error)) return;
    AppDocument* doc = app_active_document();
    if (!doc) return;
    ++g_app.session_opened;
    if (active) g_app.session_active_panel = doc->panel;
    EditorBuffer* e = &doc->editor;
    if (!e->line_count) return;
    u32 line = MIN(tab->line, e->line_count - 1);
    String chars = editor_line(e, line);
    u32 column = MIN(tab->column, chars.len);
    // Never inside a character.
    while (column > 0 && column < chars.len && ((u8)chars.data[column] & 0xC0) == 0x80) --column;
    u32 position = editor_line_start(e, line) + column;
    editor_set_caret(e, position, position);
    f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
    doc->view.scroll_y = (f32)MIN(tab->top, e->line_count - 1) * line_h;
}

// Every tab is back: the one that was active is again (with the keyboard,
// unless it went somewhere since the solution loaded), and its solution's
// tabs are tracked from now on.
static void app_session_restored(void) {
    g_app.session_request = 0;
    u32 panel = g_app.session_active_panel;
    g_app.session_active_panel = INVALID_INDEX;
    if (g_app.session_opened && app_file_panel_document(panel)) {
        b32 focus = ui_has_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        app_activate_panel(panel);
        if (focus) app_focus_panel(panel);
    }
    if (g_app.session_opened) app_dirty();
    g_app.session_opened = 0;
    app_session_follow();
}

// Ends the process now (the layout is saved).
static void app_exit_now(void) {
    if (g_app.exit_pending && g_app.window.hwnd) KillTimer(g_app.window.hwnd, APP_TIMER_EXIT);
    g_app.exit_pending = 0;
    TerminateProcess(GetCurrentProcess(), 0);
}

// Ends the process once the open tabs are on disk: the session thread says
// when their last save is written, and a timer ends it anyway should the
// disk never answer. The UI keeps running meanwhile.
static void app_exit(void) {
    app_session_save(1);
    if (g_app.session_ready && !session_worker_saved(&g_app.session, g_app.session_save) && g_app.window.hwnd &&
        SetTimer(g_app.window.hwnd, APP_TIMER_EXIT, APP_EXIT_TIMEOUT_MS, 0)) {
        g_app.exit_pending = 1;
        return;
    }
    app_exit_now();
}

// Runs on the session thread when a tab is ready or a save is written.
static void app_session_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_SESSION, 0, 0);
}

static void app_session_poll(void) {
    if (g_app.session_ready && g_app.session_request) {
        SessionTab tab;
        memset(&tab, 0, sizeof(tab));
        String text = str_make("", 0);
        b32 active = 0;
        u32 taken = session_worker_take(&g_app.session, g_app.session_request, &tab, &text, &active);
        if (taken == SESSION_TAB) {
            app_session_open(&tab, text, active);
            session_worker_next(&g_app.session);
        } else if (taken == SESSION_DONE) {
            app_session_restored();
        }
    }
    if (g_app.exit_pending && session_worker_saved(&g_app.session, g_app.session_save)) app_exit_now();
}

static void app_git_follow_solution(void);

static void app_workspace_loaded(void) {
    Workspace* ws = &g_app.workspace;
    u32 created = SCAFFOLD_NONE;
    const char* create_error = 0;
    u32 created_node = INVALID_INDEX;
    b32 creation = workspace_take_creation(ws, &created, &create_error, &created_node);
    // The tree the rename box stood on is gone; a rename's tabs follow the file.
    g_app.file_rename_open = 0;
    if (creation && created == SCAFFOLD_RENAME) app_file_rename_done(create_error == 0);
    if (creation && created == SCAFFOLD_DELETE) app_delete_done(create_error == 0);
    u32 kept_node = INVALID_INDEX;
    b32 kept = workspace_take_kept(ws, &kept_node);
    app_build_targets_reset();
    app_post_references();
    // The loader watches the files of a solution it loaded (a load thrown
    // away may have too).
    if (ws->state != WORKSPACE_READY && g_app.watch_ready) watch_clear(&g_app.watch);
    if (ws->state == WORKSPACE_READY) {
        // Find Results finds its identifier in the solution loaded now.
        if (g_app.search_ready && g_app.refs_field.length) app_refs_post();
        // A reload leaves the list as it was: the Jump List is written only
        // when another solution comes to the front.
        b32 front = g_app.recent.count && recent_get(&g_app.recent, 0) == str_cstr(ws->path);
        recent_add(&g_app.recent, str_cstr(ws->path));
        app_recent_save();
        if (!front) {
            g_app.jump_list_kept = 0;
            app_jump_list_sync();
        }
        ++g_app.symbols_epoch;
        // A reload with documents open stays on the one being edited: its
        // node is selected (and shown) in the Solution Explorer and the
        // keyboard stays where it was. Otherwise the solution is selected
        // and its details show.
        AppDocument* active = app_active_document();
        b32 stay = kept && active != 0;
        u32 node = stay && kept_node != INVALID_INDEX ? kept_node : 0;
        if (stay) active->node = kept_node;
        for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
            AppExplorerView* view = &g_app.explorers[v];
            ui_tree_view_init(&view->tree);
            Explorer* e = app_view_explorer(v);
            u32 row = e && node ? explorer_reveal(e, node) : INVALID_INDEX;
            view->tree.selected = row != INVALID_INDEX ? row : 0;
            view->tree.reveal = row;
            view->selected_node = row != INVALID_INDEX ? node : 0;
            // What the load selects stays: Track Active Item follows the
            // next file that becomes active.
            view->tracked_node = app_active_node();
        }
        g_app.selected_node = node;
        if (!stay) {
            app_set_details(0, 0);
            app_show_document_panel(APP_PANEL_DETAILS);
            u32 explorer = dock_find(&g_app.dock, APP_PANEL_EXPLORER, g_app.explorer_view);
            if (explorer == INVALID_INDEX) explorer = dock_find(&g_app.dock, APP_PANEL_EXPLORER, 0);
            if (explorer != INVALID_INDEX) app_activate_panel(explorer);
            ui_set_focus(&g_app.ui, app_explorer_id(g_app.explorer_view));
        } else if (dock_find(&g_app.dock, APP_PANEL_DETAILS, 0) != INVALID_INDEX) {
            app_set_details(node, 0);
        }
        if (g_app.window.hwnd && !g_app.index_timer) {
            g_app.index_timer = SetTimer(g_app.window.hwnd, APP_TIMER_INDEX, APP_INDEX_TIMER_MS, 0) != 0;
        }
        if (creation && created_node != INVALID_INDEX) {
            if (created == SCAFFOLD_RENAME) app_reveal_renamed(created_node);
            else app_reveal_created(created_node);
        }
        app_terminal_follow_solution();
    } else if (ws->state == WORKSPACE_FAILED && !(creation && create_error)) {
        app_show_error(solution_path_is_folder(str_cstr(ws->path)) ? "Unable to open folder:\n"
                                                                   : "Unable to open solution:\n",
                       str_cstr(ws->path));
    } else if (ws->state == WORKSPACE_EMPTY && creation) {
        app_show_welcome();
    }
    if (creation && create_error) app_show_error(app_create_failure(created), str_cstr(create_error));
    app_session_loaded();
    app_git_follow_solution();
    app_dirty();
}

static void app_close_finder(void);

// Before a load of the solution that is open (Reload, Rebuild Index, a
// change on disk, adding or removing something): the documents stay open
// and the load keeps the user's place. What refers to the old tree goes;
// documents find their nodes again by path.
static void app_prepare_reload(void) {
    AppDocument* active = app_active_document();
    workspace_keep(&g_app.workspace, active ? str_cstr(active->path) : str_make("", 0));
    app_close_finder();
    finder_reset(&g_app.finder);
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) g_app.documents[i].node = INVALID_INDEX;
    g_app.file_rename_open = 0;
    app_reset_views();
    g_app.details_node = INVALID_INDEX;
    // The load's own writes are not news; the files are watched again once
    // it is done.
    if (g_app.watch_ready) watch_clear(&g_app.watch);
    g_app.watch_pending = 0;
}

// Reloads the solution when the watcher said its files changed, once no
// load, dialog or question is in the way.
static void app_reload_changed(void) {
    Workspace* ws = &g_app.workspace;
    if (!g_app.watch_pending || !workspace_ready(ws) || ws->thread_running) return;
    if (g_app.create.open || g_app.prompt_open || g_app.error_open) return;
    app_prepare_reload();
    workspace_reload(ws, 0);
    app_dirty();
}

// Runs on the watcher's thread.
static void app_watch_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_WATCH, 0, 0);
}

static void app_watch_poll(void) {
    if (!g_app.watch_ready || !watch_take_change(&g_app.watch)) return;
    // News from a load's own list while it runs (or from one thrown away)
    // is not about the solution shown.
    Workspace* ws = &g_app.workspace;
    if (!workspace_ready(ws) || ws->thread_running) return;
    g_app.watch_pending = 1;
    app_reload_changed();
}

static void app_poll_workspace(void) {
    if (workspace_poll(&g_app.workspace) && g_app.workspace.state != WORKSPACE_LOADING) app_workspace_loaded();
}

static void app_close_finder(void);

static void app_open_solution(String path) {
    app_session_leave();
    g_app.session_wanted = 1;
    if (g_app.watch_ready) watch_clear(&g_app.watch);
    g_app.watch_pending = 0;
    app_close_finder();
    finder_reset(&g_app.finder);
    app_close_all_documents();
    app_close_document(&g_app.welcome);
    app_reset_views();
    g_app.details_node = INVALID_INDEX;
    if (!workspace_open(&g_app.workspace, path)) {
        g_app.session_wanted = 0;
        app_show_error(solution_path_is_folder(path) ? "Unable to open folder:\n" : "Unable to open solution:\n", path);
    }
    app_dirty();
}

// Solutions, and folders (given with a trailing separator), open in the
// Solution Explorer; other paths are files.
static b32 app_is_solution_path(String path) {
    if (solution_path_is_folder(path)) return 1;
    String ext = path_extension(path);
    return str_eq_nocase(ext, STR(".sln")) || str_eq_nocase(ext, STR(".slnx"));
}

// Opens a path given by the user: solutions load, other files open in tabs.
static void app_open_path(const wchar_t* path) {
    ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
    String utf8 = app_to_utf8(&g_app.ui_memory.temp, path);
    String absolute = utf8.len ? platform_absolute_path(&g_app.ui_memory.temp, &g_app.ui_memory.scratch, utf8) : utf8;
    if (absolute.len) {
        if (!app_is_solution_path(absolute)) {
            app_open_file_path(absolute);
        } else if (app_check_unsaved(APP_CMD_OPEN_PENDING, -1)) {
            app_open_solution(absolute);
        } else if (path != g_app.pending_path) {
            // Kept for when the question is answered.
            u32 n = 0;
            while (path[n] && n + 1 < WORKSPACE_PATH_CAPACITY) {
                g_app.pending_path[n] = path[n];
                ++n;
            }
            g_app.pending_path[n] = 0;
        }
    }
    arena_restore(mark);
}

// Runs on the loader thread once the tree is built.
static void app_workspace_worker(Workspace* ws, void* user) {
    (void)user;
    win32_icons_add_solution(&g_app.icons, &ws->sol);
    // Another program changing the solution's files reloads it; the files
    // as they are now are what this load read.
    if (g_app.watch_ready) watch_solution(&g_app.watch, &ws->sol);
    // The other Solution Explorer views get their own expanded nodes.
    for (u32 v = 1; v < APP_EXPLORER_VIEWS; ++v) {
        AppExplorerView* view = &g_app.explorers[v];
        view->ready = explorer_init(&view->explorer, &ws->memory->scratch, &ws->tree);
    }
}

static void app_workspace_notify(Workspace* ws, void* user) {
    (void)ws;
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_WORKSPACE, 0, 0);
}

// ---------------------------------------------------------------------------
// Finder.

static UiId app_finder_field_id(void) {
    return ui_id(&g_app.ui, STR("finder field"));
}

static void app_finder_post(void) {
    finder_query(&g_app.finder, &g_app.search, g_app.finder.mode, ui_text_field_string(&g_app.finder_field),
                 workspace_ready(&g_app.workspace));
    ui_list_view_init(&g_app.finder_list);
    app_dirty();
}

// Shows the finder in `mode`. `text` (may be null) replaces the query; a
// mode switch without text clears it; reopening keeps it, selected.
static void app_show_finder(u32 mode, const char* text) {
    if (!g_app.search_ready) return;
    b32 switched = g_app.finder.mode != mode;
    if (!g_app.finder_open) g_app.finder_return = g_app.ui.focus;
    g_app.finder_open = 1;
    g_app.finder.mode = mode;
    if (text) ui_text_field_set(&g_app.finder_field, str_cstr(text));
    else if (switched) ui_text_field_set(&g_app.finder_field, STR(""));
    else ui_text_field_set(&g_app.finder_field, ui_text_field_string(&g_app.finder_field));
    ui_set_focus(&g_app.ui, app_finder_field_id());
    app_finder_post();
    if (g_app.window.hwnd && !g_app.finder_timer) {
        g_app.finder_timer = SetTimer(g_app.window.hwnd, APP_TIMER_FINDER, APP_FINDER_TIMER_MS, 0) != 0;
    }
}

static void app_close_finder(void) {
    if (!g_app.finder_open) return;
    g_app.finder_open = 0;
    if (ui_has_focus(&g_app.ui, app_finder_field_id())) ui_set_focus(&g_app.ui, g_app.finder_return);
    if (g_app.finder_timer && g_app.window.hwnd) KillTimer(g_app.window.hwnd, APP_TIMER_FINDER);
    g_app.finder_timer = 0;
    app_dirty();
}

// Byte offset on `line` (UTF-8) of a UTF-16 column.
static u32 app_utf16_to_byte(String line, u32 column) {
    u32 units = 0;
    u32 i = 0;
    while (i < line.len && units < column) {
        u8 c = (u8)line.data[i];
        u32 length = c < 0x80 ? 1u : c < 0xE0 ? 2u : c < 0xF0 ? 3u : 4u;
        units += length == 4 ? 2u : 1u;
        i = MIN(i + length, line.len);
    }
    return i;
}

// Selects a result's file in the tree, opens it and shows the match.
// Returns where the keyboard should go: the document, else the tree.
static UiId app_open_target(const FinderTarget* target) {
    Workspace* ws = &g_app.workspace;
    if (!workspace_ready(ws) || target->node >= ws->tree.count) return g_app.ui.focus;
    u32 view = g_app.explorer_view;
    Explorer* explorer = app_view_explorer(view);
    if (explorer) {
        u32 row = explorer_reveal(explorer, target->node);
        g_app.explorers[view].tree.selected = row;
        g_app.explorers[view].tree.reveal = row;
        g_app.explorers[view].selected_node = target->node;
    }
    app_select_node(target->node);
    AppDocument* doc = app_active_document();
    if (doc && doc->node == target->node && target->line) {
        EditorBuffer* e = &doc->editor;
        u32 line = MIN(target->line, e->line_count) - 1;
        String text = editor_line(e, line);
        u32 start = app_utf16_to_byte(text, target->column);
        String rest = str_make(text.data + start, text.len - start);
        u32 end = start + app_utf16_to_byte(rest, target->length);
        u32 base = editor_line_start(e, line);
        editor_set_caret(e, base + end, base + start);
        // The match shows a few lines below the top.
        f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
        doc->view.scroll_y = (f32)(line > 5 ? line - 5 : 0) * line_h;
        doc->view.reveal = 1;
        app_dirty();
        return app_document_id(doc);
    }
    app_dirty();
    return app_explorer_id(view);
}

static String app_finder_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    return finder_cell(&g_app.finder, &g_app.search, row, column, buffer, capacity);
}

static void app_finder(Ui* ui, UiRect screen) {
    if (!g_app.finder_open) return;
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    Finder* f = &g_app.finder;
    b32 loaded = workspace_ready(&g_app.workspace);
    // A press outside closes it; the press still reaches what is there.
    if (input->buttons_pressed && ui_width(g_app.finder_rect) > 0.0f &&
        !ui_contains(g_app.finder_rect, input->mouse_x, input->mouse_y)) {
        app_close_finder();
        return;
    }
    if (!loaded) finder_reset(f);
    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    f32 pad = m->padding;
    f32 w = MIN(floorf(1100.0f * m->scale), ui_width(screen) - 4.0f * pad);
    f32 top = screen.y0 + m->title_height + floorf(24.0f * m->scale);
    f32 h = MIN(floorf(640.0f * m->scale), screen.y1 - top - 2.0f * pad);
    f32 x = floorf(screen.x0 + (ui_width(screen) - w) * 0.5f);
    UiRect box = ui_rect(x, top, x + w, top + MAX(h, 0.0f));
    g_app.finder_rect = box;
    ui_register_hit(ui, ui_id(ui, STR("finder")), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->popup);

    UiRect caption = ui_cut_top(&inner, m->tab_height);
    UiRect close = ui_cut_right(&caption, m->tab_height);
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("finder close")), close, 0);
    if (close_resp.hovered) ui_fill(ui, close, c->hover);
    ui_icon(ui, close, UI_ICON_CLOSE, c->text);
    ui_cut_left(&caption, pad);
    ui_text(ui, UI_FONT_UI, caption, str_cstr(finder_title(f->mode)), c->text, UI_ALIGN_LEFT);
    UiRect body = ui_shrink(inner, pad);
    body.y0 = inner.y0;
    UiRect field = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, pad * 0.5f);
    UiRect status = ui_cut_bottom(&body, m->row_height);

    if (loaded && finder_poll(f, &g_app.search)) {
        g_app.finder_list.selected = f->selected;
        g_app.finder_list.reveal = f->selected;
    }
    u32 result = ui_text_field(ui, app_finder_field_id(), field, &g_app.finder_field,
                               str_cstr(finder_placeholder(f->mode)));
    if (result & UI_TEXT_CHANGED) app_finder_post();
    // The field keeps the keyboard; arrows and pages move through the results.
    if (ui_has_focus(ui, app_finder_field_id())) {
        s32 page = (s32)g_app.finder_list.page_rows;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(&g_app.finder_list, 1, f->count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(&g_app.finder_list, -1, f->count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(&g_app.finder_list, page, f->count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(&g_app.finder_list, -page, f->count);
    }
    UiListColumn columns[FINDER_COLUMNS];
    b32 located = f->mode == SEARCH_FIND_ALL || f->mode == SEARCH_REFERENCES;
    const f32 weights[3][FINDER_COLUMNS] = { { 28.0f, 20.0f, 52.0f }, { 38.0f, 18.0f, 44.0f }, { 20.0f, 35.0f, 45.0f } };
    const f32* weight = located ? weights[2] : f->mode == SEARCH_FILES ? weights[0] : weights[1];
    for (u32 i = 0; i < FINDER_COLUMNS; ++i) {
        columns[i].title = finder_column_title(f->mode, i);
        columns[i].weight = weight[i];
    }
    UiListResult list;
    ui_list_view(ui, ui_id(ui, STR("finder list")), body, &g_app.finder_list, f->count, columns, FINDER_COLUMNS,
                 app_finder_cell, 0, 0, &list);
    f->selected = g_app.finder_list.selected;
    char text[256];
    u32 length = finder_status(f, &g_app.search, loaded, g_app.workspace.state == WORKSPACE_LOADING, text,
                               sizeof(text));
    ui_text(ui, UI_FONT_UI, status, str_make(text, length), c->text_dim, UI_ALIGN_LEFT);
    ui_set_layer(ui, previous_layer);

    u32 open = INVALID_INDEX;
    if (list.activated != INVALID_INDEX) open = list.activated;
    else if ((result & UI_TEXT_SUBMITTED) && f->selected != INVALID_INDEX) open = f->selected;
    if (open != INVALID_INDEX) {
        FinderTarget target;
        if (finder_target(f, &g_app.search, open, &target)) {
            // The target decides where the keyboard goes once the finder closes.
            g_app.finder_return = app_open_target(&target);
            app_close_finder();
        }
    } else if ((result & UI_TEXT_CANCELLED) || close_resp.clicked) {
        app_close_finder();
    }
}

// ---------------------------------------------------------------------------
// Find Results: the results of Find All References in a tool panel docked
// with the Output panel. There is one; finding again replaces its results.

static u32 app_show_bottom_panel(u32 kind);

static UiId app_refs_field_id(void) {
    return ui_id(&g_app.ui, STR("references field"));
}

static UiId app_refs_list_id(void) {
    return ui_id(&g_app.ui, STR("references list"));
}

// Posts the field's identifier; results stream in on the timer.
static void app_refs_post(void) {
    g_app.refs_loaded = workspace_ready(&g_app.workspace);
    finder_query(&g_app.refs, &g_app.search, SEARCH_REFERENCES, ui_text_field_string(&g_app.refs_field),
                 g_app.refs_loaded);
    ui_list_view_init(&g_app.refs_list);
    if (g_app.window.hwnd && !g_app.refs_timer) {
        g_app.refs_timer = SetTimer(g_app.window.hwnd, APP_TIMER_REFERENCES, APP_FINDER_TIMER_MS, 0) != 0;
    }
    app_dirty();
}

// Shows the Find Results panel (made with the Output panel and the terminal
// when missing).
// With `name`, finds its references and gives the keyboard to the results;
// without, the identifier field takes it.
static void app_show_references(const char* name) {
    if (!g_app.search_ready) return;
    if (app_show_bottom_panel(APP_PANEL_FIND_RESULTS) == INVALID_INDEX) return;
    if (name) {
        ui_text_field_set(&g_app.refs_field, str_cstr(name));
        app_refs_post();
        ui_set_focus(&g_app.ui, app_refs_list_id());
    } else {
        ui_text_field_set(&g_app.refs_field, ui_text_field_string(&g_app.refs_field));
        ui_set_focus(&g_app.ui, app_refs_field_id());
    }
}

// Copies newer results; returns 1 when there is something to repaint. The
// timer stops once the results are final.
static b32 app_refs_poll(void) {
    if (!g_app.search_ready || !workspace_ready(&g_app.workspace)) return 0;
    b32 changed = finder_poll(&g_app.refs, &g_app.search);
    if (changed) {
        g_app.refs_list.selected = g_app.refs.selected;
        if (g_app.refs.selected != INVALID_INDEX) g_app.refs_list.reveal = g_app.refs.selected;
    }
    return changed || g_app.refs.searching;
}

static String app_refs_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    return finder_cell(&g_app.refs, &g_app.search, row, column, buffer, capacity);
}

static void app_references_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    Finder* f = &g_app.refs;
    b32 loaded = g_app.search_ready && workspace_ready(&g_app.workspace);
    ui_fill(ui, r, c->background);
    if (!g_app.search_ready) return;
    f->mode = SEARCH_REFERENCES;
    // The solution came or went since the query was posted: post it again.
    if (loaded != g_app.refs_loaded) app_refs_post();
    if (!loaded) finder_reset(f);
    else app_refs_poll();

    UiRect body = ui_shrink(r, m->padding * 0.5f);
    UiRect top = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    UiRect status = ui_cut_bottom(&body, m->row_height);
    UiRect label = ui_cut_left(&top, ui_text_width(ui, UI_FONT_UI, STR("References to")) + m->padding);
    ui_text(ui, UI_FONT_UI, label, STR("References to"), c->text_dim, UI_ALIGN_LEFT);
    UiRect field = ui_cut_left(&top, MIN(ui_width(top), floorf(360.0f * m->scale)));
    UiId field_id = app_refs_field_id();
    u32 edit = ui_text_field(ui, field_id, field, &g_app.refs_field, str_cstr(finder_placeholder(SEARCH_REFERENCES)));
    if (edit & UI_TEXT_CHANGED) app_refs_post();
    // The field keeps the keyboard; arrows and pages move through the results.
    if (ui_has_focus(ui, field_id)) {
        s32 page = (s32)g_app.refs_list.page_rows;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(&g_app.refs_list, 1, f->count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(&g_app.refs_list, -1, f->count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(&g_app.refs_list, page, f->count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(&g_app.refs_list, -page, f->count);
    }

    UiListColumn columns[FINDER_COLUMNS];
    const f32 weights[FINDER_COLUMNS] = { 20.0f, 35.0f, 45.0f };
    for (u32 i = 0; i < FINDER_COLUMNS; ++i) {
        columns[i].title = finder_column_title(SEARCH_REFERENCES, i);
        columns[i].weight = weights[i];
    }
    UiListResult list;
    ui_list_view(ui, app_refs_list_id(), body, &g_app.refs_list, f->count, columns, FINDER_COLUMNS, app_refs_cell, 0,
                 1, &list);
    f->selected = g_app.refs_list.selected;
    char text[256];
    u32 length = finder_status(f, &g_app.search, loaded, g_app.workspace.state == WORKSPACE_LOADING, text,
                               sizeof(text));
    ui_text(ui, UI_FONT_UI, status, str_make(text, length), c->text_dim, UI_ALIGN_LEFT);

    // Double click or Enter opens a result and gives the keyboard to it.
    u32 open = list.activated;
    if (open == INVALID_INDEX && (edit & UI_TEXT_SUBMITTED)) open = f->selected;
    FinderTarget target;
    if (open != INVALID_INDEX && finder_target(f, &g_app.search, open, &target)) {
        ui_set_focus(ui, app_open_target(&target));
    } else if (edit & UI_TEXT_CANCELLED) {
        AppDocument* doc = app_active_document();
        if (doc) ui_set_focus(ui, app_document_id(doc));
    }
}

// ---------------------------------------------------------------------------
// Antivirus exclusion. Microsoft Defender scans every file the indexer opens;
// on a large solution that can cost more CPU than indexing itself. When a
// finished index run shows that (exclusion_worth_offering), the IDE offers
// once per solution to exclude the solution's source folders; File >
// Exclude Solution Folders from Defender offers it on demand. PowerShell's
// Add-MpPreference adds the exclusion, run elevated, so Windows asks for
// administrator approval. Declined offers are remembered next to the recent
// solutions.

// INI keys cannot hold arbitrary paths; a hash of the folded path can.
static void app_defender_key(wchar_t* key, u32 capacity) {
    u64 hash = 1469598103934665603ull;
    for (const char* c = g_app.workspace.path; *c; ++c) {
        char folded = *c >= 'A' && *c <= 'Z' ? (char)(*c + ('a' - 'A')) : *c == '/' ? '\\' : *c;
        hash = (hash ^ (u8)folded) * 1099511628211ull;
    }
    swprintf(key, capacity, L"%016llx", (unsigned long long)hash);
}

static b32 app_defender_declined(void) {
    if (!g_app.recent_file || !g_app.recent_file[0]) return 0;
    wchar_t key[32], value[16];
    app_defender_key(key, ARRAY_COUNT(key));
    return GetPrivateProfileStringW(APP_DEFENDER_SECTION, key, L"", value, ARRAY_COUNT(value), g_app.recent_file) != 0;
}

static void app_defender_decline(void) {
    if (!g_app.recent_file || !g_app.recent_file[0]) return;
    wchar_t key[32];
    app_defender_key(key, ARRAY_COUNT(key));
    WritePrivateProfileStringW(APP_DEFENDER_SECTION, key, L"declined", g_app.recent_file);
}

// Folders that must never be excluded, nor any folder containing them.
static u32 app_defender_protected(Arena* arena, String* out, u32 capacity) {
    static const wchar_t* const variables[] = {
        L"USERPROFILE", L"SystemRoot", L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432",
        L"ProgramData", L"PUBLIC", L"TEMP", L"OneDrive",
    };
    static const wchar_t* const profile_folders[] = { L"Desktop", L"Documents", L"Downloads", L"OneDrive" };
    wchar_t path[1024];
    u32 count = 0;
    for (u32 i = 0; i < ARRAY_COUNT(variables) && count < capacity; ++i) {
        DWORD len = GetEnvironmentVariableW(variables[i], path, ARRAY_COUNT(path));
        if (len == 0 || len >= ARRAY_COUNT(path)) continue;
        String dir = app_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", path, ARRAY_COUNT(path));
    if (len == 0 || len + 16 >= ARRAY_COUNT(path)) return count;
    for (u32 i = 0; i < ARRAY_COUNT(profile_folders) && count < capacity; ++i) {
        swprintf(path + len, ARRAY_COUNT(path) - len, L"\\%ls", profile_folders[i]);
        String dir = app_to_utf8(arena, path);
        if (dir.len) out[count++] = dir;
    }
    return count;
}

// The folders holding the solution's source files (exclusions.h). The roots
// point into the index, the solution path and `arena`.
static void app_defender_roots(Arena* arena, ExclusionRoots* roots) {
    String* protected_dirs = ARENA_PUSH_ARRAY_NOZERO(arena, String, 16);
    u32 protected_count = protected_dirs ? app_defender_protected(arena, protected_dirs, 16) : 0;
    exclusion_roots_begin(roots, path_directory(str_cstr(g_app.workspace.path)), protected_dirs, protected_count);
    SearchIndex* x = &g_app.search;
    for (u32 f = 0; f < x->file_count; ++f) {
        if (x->file_lang[f] != SOURCE_NONE && !search_file_external(x, f)) {
            exclusion_roots_add_file(roots, search_file_path(x, f));
        }
    }
    exclusion_roots_finish(roots);
}

static void app_defender_append(u32* length, const char* text) {
    int n = snprintf(g_app.defender_text + *length, APP_DEFENDER_BYTES - *length, "%s", text);
    if (n > 0) *length = MIN(*length + (u32)n, (u32)APP_DEFENDER_BYTES - 1);
}

// Offers the exclusion: unprompted with the evidence of the index run that
// warranted it, or on request (evidence = 0).
static void app_defender_offer(const ExclusionEvidence* evidence) {
    if (!workspace_ready(&g_app.workspace) || !g_app.search_ready) return;
    if (g_app.defender_process) {
        app_show_error("Microsoft Defender exclusions are already being added.", STR(""));
        return;
    }
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    app_defender_roots(temp, &roots);
    if (!roots.count) {
        if (!evidence) {
            app_show_error("The solution's files are only in folders that should not be excluded (such as your user "
                           "profile, Downloads or Program Files), so no folders can be suggested.",
                           STR(""));
        }
        arena_restore(mark);
        return;
    }
    u32 length = 0;
    g_app.defender_text[0] = 0;
    if (evidence) {
        char line[512];
        snprintf(line, sizeof(line),
                 "Microsoft Defender used %.1f s of CPU time scanning files while Jooballin IDE indexed %u source "
                 "files (the IDE itself used %.1f s).\n\n",
                 (f64)evidence->antimalware_ms / 1000.0, evidence->files_parsed, (f64)evidence->process_ms / 1000.0);
        app_defender_append(&length, line);
    }
    app_defender_append(&length, "Excluding these folders from real-time scanning usually makes indexing (and "
                                 "building) much faster:\n\n");
    for (u32 i = 0; i < roots.count; ++i) {
        char line[1100];
        snprintf(line, sizeof(line), "    %.*s\n", (int)MIN(roots.roots[i].len, 1000u), roots.roots[i].data);
        app_defender_append(&length, line);
    }
    app_defender_append(&length, "\nFiles in excluded folders are no longer scanned for malware, so only exclude "
                                 "folders whose contents you trust. Windows will ask for administrator permission."
                                 "\n\nExclude these folders now?");
    if (evidence) {
        app_defender_append(&length, "\n\n(No stops asking for this solution. File > Exclude Solution Folders from "
                                     "Defender offers this again at any time.)");
    }
    arena_restore(mark);
    g_app.defender_open = 1;
    g_app.defender_unprompted = evidence != 0;
    app_dirty();
}

// Appends a UTF-8 path as a PowerShell single-quoted string. Doubling is the
// only escape such a string has; it applies to the typographic single quotes
// PowerShell also accepts as delimiters.
static b32 app_defender_quoted(wchar_t* out, u32 capacity, u32* len, String path) {
    wchar_t wide[1024];
    int n = path.len ? MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, wide, (int)ARRAY_COUNT(wide)) : 0;
    if (n <= 0) return 0;
    if (*len + 2 * (u32)n + 3 >= capacity) return 0;
    out[(*len)++] = L'\'';
    for (int i = 0; i < n; ++i) {
        wchar_t c = wide[i];
        if (c == L'\'' || c == 0x2018 || c == 0x2019 || c == 0x201A || c == 0x201B) out[(*len)++] = c;
        out[(*len)++] = c;
    }
    out[(*len)++] = L'\'';
    out[*len] = 0;
    return 1;
}

static b32 app_defender_wide(wchar_t* out, u32 capacity, u32* len, const wchar_t* text) {
    u32 n = (u32)wcslen(text);
    if (*len + n >= capacity) return 0;
    memcpy(out + *len, text, (n + 1) * sizeof(wchar_t));
    *len += n;
    return 1;
}

static void app_defender_exclude(void) {
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    ExclusionRoots roots;
    app_defender_roots(temp, &roots);
    const u32 capacity = APP_DEFENDER_BYTES;
    wchar_t* params = ARENA_PUSH_ARRAY_NOZERO(temp, wchar_t, capacity);
    u32 len = 0;
    b32 ok = params != 0 && roots.count != 0 &&
             app_defender_wide(params, capacity, &len,
                               L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command \"try { "
                               L"Add-MpPreference -ExclusionPath ");
    for (u32 i = 0; ok && i < roots.count; ++i) {
        ok = (i == 0 || app_defender_wide(params, capacity, &len, L",")) &&
             app_defender_quoted(params, capacity, &len, roots.roots[i]);
    }
    ok = ok && app_defender_wide(params, capacity, &len, L" -ErrorAction Stop; exit 0 } catch { exit 1 }\"");
    if (!ok) {
        arena_restore(mark);
        app_show_error("The folder paths are too long to pass to Microsoft Defender.", STR(""));
        return;
    }
    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = g_app.window.hwnd;
    info.lpVerb = L"runas";
    info.lpFile = L"powershell.exe";
    info.lpParameters = params;
    info.nShow = SW_HIDE;
    b32 started = ShellExecuteExW(&info) && info.hProcess;
    DWORD error = started ? 0 : GetLastError();
    arena_restore(mark);
    if (started) {
        g_app.defender_process = info.hProcess;
        if (g_app.window.hwnd && !g_app.index_timer) {
            g_app.index_timer = SetTimer(g_app.window.hwnd, APP_TIMER_INDEX, APP_INDEX_TIMER_MS, 0) != 0;
        }
    } else if (error != ERROR_CANCELLED) {   // declining the elevation prompt is an answer, not an error
        app_show_error("Unable to start PowerShell to add the Microsoft Defender exclusions.", STR(""));
    }
}

// Reports the outcome of the elevated PowerShell once it exits.
static void app_defender_poll(void) {
    if (!g_app.defender_process || WaitForSingleObject(g_app.defender_process, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    if (!GetExitCodeProcess(g_app.defender_process, &code)) code = 1;
    CloseHandle(g_app.defender_process);
    g_app.defender_process = 0;
    if (code == 0) {
        app_show_error("The folders were excluded from Microsoft Defender real-time scanning.\n\nUse File > Rebuild "
                       "Symbol Index to index the solution again without scanning.",
                       STR(""));
    } else {
        app_show_error("Microsoft Defender did not accept the exclusions. Defender settings may be managed by your "
                       "organization; ask your administrator to exclude the solution folders.",
                       STR(""));
    }
}

// Judges a finished index run once and offers the exclusion when the
// antivirus scanner cost a lot.
static void app_defender_check_index(void) {
    ExclusionEvidence evidence;
    if (!workspace_take_index_evidence(&g_app.workspace, &g_app.ui_memory.temp, &evidence)) return;
    if (exclusion_worth_offering(&evidence) && !app_defender_declined()) app_defender_offer(&evidence);
}

// ---------------------------------------------------------------------------
// Building: the toolbar's choices, MSBuild runs and the Output panel.

static Solution* app_build_solution(void) {
    return g_app.build_ready && workspace_ready(&g_app.workspace) ? &g_app.workspace.sol : 0;
}

// The toolbar's lists and choices for the solution that just loaded: the
// choices saved for it, else the defaults.
static void app_build_targets_reset(void) {
    g_app.build_project_count = 0;
    g_app.build_name_count = 0;
    g_app.build_platform_count = 0;
    g_app.build_selection.project = INVALID_INDEX;
    g_app.build_selection.config = INVALID_INDEX;
    Solution* sol = app_build_solution();
    if (!sol) return;
    app_debugger_find();
    g_app.build_project_count = build_projects(sol, g_app.build_projects, solution_default_capacity().projects);
    g_app.build_name_count = build_configuration_names(sol, g_app.build_names, APP_BUILD_CONFIGS);
    g_app.build_platform_count = build_platform_names(sol, g_app.build_platforms, APP_BUILD_CONFIGS);
    build_selection_load(sol, &g_app.ui_memory.temp, &g_app.build_selection);
}

// A choice that cannot be saved (a read-only folder) is simply not
// remembered.
static void app_build_save(void) {
    Solution* sol = app_build_solution();
    if (sol) build_selection_save(sol, &g_app.ui_memory.temp, &g_app.build_selection);
    app_dirty();
}

static b32 app_build_possible(void) {
    Solution* sol = app_build_solution();
    return sol && !build_runner_busy(&g_app.build) && g_app.build_selection.project < sol->project_count &&
           g_app.build_selection.config < sol->config_count;
}

static void app_build_timer(u32 ms) {
    HWND hwnd = g_app.window.hwnd;
    if (!hwnd || ms == g_app.build_timer) return;
    if (ms) {
        g_app.build_timer = SetTimer(hwnd, APP_TIMER_BUILD, ms, 0) != 0 ? ms : 0;
    } else {
        KillTimer(hwnd, APP_TIMER_BUILD);
        g_app.build_timer = 0;
    }
}

// The one panel of a bottom tool kind (Output, Error List, Find Results, Terminal),
// shown. A missing one is made where another of them is docked, as another
// tab of its group, else along the bottom of the main window (the terminal:
// under the documents, as in the default layout). INVALID_INDEX when the
// layout is full.
static u32 app_show_bottom_panel(u32 kind) {
    Dock* d = &g_app.dock;
    u32 panel = dock_find(d, kind, 0);
    if (panel == INVALID_INDEX && kind == APP_PANEL_TERMINAL && app_docked_group(APP_PANEL_OUTPUT) == INVALID_INDEX &&
        app_docked_group(APP_PANEL_FIND_RESULTS) == INVALID_INDEX && app_add_terminal_panel()) {
        panel = dock_find(d, kind, 0);
    }
    if (panel == INVALID_INDEX) {
        panel = dock_panel_add(d, kind, 0, 0);
        if (panel == INVALID_INDEX) return INVALID_INDEX;
        static const u32 companions[] = { APP_PANEL_TERMINAL, APP_PANEL_OUTPUT, APP_PANEL_FIND_RESULTS,
                                          APP_PANEL_ERROR_LIST };
        u32 group = INVALID_INDEX;
        for (u32 i = 0; i < ARRAY_COUNT(companions) && group == INVALID_INDEX; ++i) {
            if (companions[i] != kind) group = app_docked_group(companions[i]);
        }
        b32 placed = dock_is_group(d, group) ? dock_place(d, panel, group, DOCK_CENTER, INVALID_INDEX, 0.0f)
                                             : dock_place_edge(d, panel, 0, DOCK_BOTTOM, 0.3f);
        if (!placed) {
            dock_panel_remove(d, panel);
            return INVALID_INDEX;
        }
    }
    app_activate_panel(panel);
    app_dirty();
    return panel;
}

// Shows the Output panel.
static void app_show_output(b32 focus) {
    u32 panel = app_show_bottom_panel(APP_PANEL_OUTPUT);
    if (panel != INVALID_INDEX && focus) app_focus_panel(panel);
}

// Appends to the Output panel. Like Visual Studio's, it follows the end
// while its caret is there and it shows the end: scrolling up (the wheel,
// the scroll bar) keeps what is shown in place while output streams in, and
// scrolling back to the end follows again. While the panel is not shown
// (closed, or another tab of its group) where it was scrolled to is not
// current, so it follows and shows the end when it comes back.
static void app_output_append(String text) {
    AppDocument* doc = &g_app.output;
    EditorBuffer* out = &doc->editor;
    u32 length = editor_length(out);
    u32 panel = dock_find(&g_app.dock, APP_PANEL_OUTPUT, 0);
    b32 shown = panel != INVALID_INDEX && dock_panel_shown(&g_app.dock, panel);
    b32 follow = out->caret_count == 1 && out->carets[0].head == length && out->carets[0].anchor == length &&
                 (!shown || !doc->view.scrolled_up);
    editor_append(out, text);
    if (follow) {
        u32 end = editor_length(out);
        editor_set_caret(out, end, end);
        doc->view.reveal = 1;
    }
    app_dirty();
}

// ---------------------------------------------------------------------------
// The Error List: the errors and warnings of the last build, like Visual
// Studio's, in a tool panel docked with the Output panel. It shows itself
// when a build ends with any. A double click, Enter or F8 opens the file at
// the line; so does a double click on such a line in the Output panel.

static UiId app_error_list_id(void) {
    return ui_id(&g_app.ui, STR("error list"));
}

// Puts the caret of a document at a 1-based line and column (0: the start
// of the line) and shows it a few lines below the top.
static void app_document_go_to(AppDocument* doc, u32 line, u32 column) {
    EditorBuffer* e = &doc->editor;
    if (!e->line_count) return;
    u32 index = MIN(MAX(line, 1u), e->line_count) - 1;
    String text = editor_line(e, index);
    u32 at = editor_line_start(e, index) + app_utf16_to_byte(text, column ? column - 1 : 0);
    editor_set_caret(e, at, at);
    f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
    doc->view.scroll_y = (f32)(index > 5 ? index - 5 : 0) * line_h;
    doc->view.reveal = 1;
    app_dirty();
}

// Opens a file of a diagnostic at its line (the solution's node when it is
// one of its files). Returns where the keyboard should go: the document,
// or where it was when the file could not be opened (which says why).
static UiId app_open_location(String path, u32 line, u32 column) {
    u32 node = INVALID_INDEX;
    if (g_app.search_ready && workspace_ready(&g_app.workspace)) {
        u32 file = search_file_index(&g_app.search, path);
        if (file != INVALID_INDEX) node = g_app.search.file_node[file];
    }
    const char* error = 0;
    if (!app_open_file(path, node, &error)) {
        char first[160];
        snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
        app_show_error(first, path);
        return g_app.ui.focus;
    }
    AppDocument* doc = app_active_document();
    if (!doc) return g_app.ui.focus;
    app_document_go_to(doc, line, column);
    return app_document_id(doc);
}

static b32 app_error_filtered(const BuildDiagnostic* g) {
    return g->severity == BUILD_SEVERITY_ERROR ? !g_app.error_hide_errors : !g_app.error_hide_warnings;
}

// Takes the diagnostics that arrived since the last call into the rows;
// with `refilter` (a filter changed) makes the rows again. Returns 1 when
// the rows or counts changed.
static b32 app_error_list_sync(b32 refilter) {
    if (!g_app.build_ready || !g_app.error_rows) return 0;
    BuildDiagnostics* d = &g_app.build.diagnostics;
    u32 count = build_diagnostics_count(d);
    b32 changed = 0;
    if (refilter || count < g_app.error_seen) {
        g_app.error_row_count = 0;
        g_app.error_located = 0;
        g_app.error_seen = 0;
        g_app.error_errors = 0;
        g_app.error_warnings = 0;
        g_app.errors_list.selected = INVALID_INDEX;
        changed = 1;
    }
    for (u32 i = g_app.error_seen; i < count; ++i) {
        const BuildDiagnostic* g = &d->items[i];
        if (g->severity == BUILD_SEVERITY_ERROR) ++g_app.error_errors;
        else ++g_app.error_warnings;
        if (app_error_filtered(g) && g_app.error_row_count < BUILD_DIAGNOSTICS_CAPACITY) {
            g_app.error_rows[g_app.error_row_count++] = i;
            if (g->line) ++g_app.error_located;
        }
        changed = 1;
    }
    g_app.error_seen = count;
    return changed;
}

// A new build starts with an empty list.
static void app_error_list_reset(void) {
    g_app.error_row_count = 0;
    g_app.error_located = 0;
    g_app.error_seen = 0;
    g_app.error_errors = 0;
    g_app.error_warnings = 0;
    ui_list_view_init(&g_app.errors_list);
}

static const BuildDiagnostic* app_error_row(u32 row) {
    if (!g_app.build_ready || row >= g_app.error_row_count) return 0;
    return &g_app.build.diagnostics.items[g_app.error_rows[row]];
}

// Opens the file of a row at its line. Returns where the keyboard should
// go (unchanged for a diagnostic without a location, such as the linker's).
static UiId app_error_open(u32 row) {
    const BuildDiagnostic* g = app_error_row(row);
    if (!g || !g->line || !g->file_length) return g_app.ui.focus;
    return app_open_location(build_diagnostic_file(&g_app.build.diagnostics, g), g->line, g->column);
}

static String app_error_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    const BuildDiagnostic* g = app_error_row(row);
    const BuildDiagnostics* d = &g_app.build.diagnostics;
    if (!g) return str_make("", 0);
    switch (column) {
    case 0: return g->severity == BUILD_SEVERITY_ERROR ? STR("Error") : STR("Warning");
    case 1: return build_diagnostic_code(d, g);
    case 2: return build_diagnostic_message(d, g);
    case 3: return path_stem(build_diagnostic_project(d, g));
    case 4: return g->line ? path_file_name(build_diagnostic_file(d, g)) : build_diagnostic_file(d, g);
    case 5: {
        if (!g->line || capacity == 0) return str_make("", 0);
        int n = snprintf(buffer, capacity, "%u", g->line);
        return str_make(buffer, n > 0 ? MIN((u32)n, capacity - 1) : 0);
    }
    default: return str_make("", 0);
    }
}

// A filter button: shows "N Errors" or "N Warnings", lit while they are
// listed. Returns 1 when clicked.
static b32 app_error_filter(Ui* ui, UiRect* row, String label, const char* key, b32 on) {
    const UiColors* c = &ui->colors;
    UiRect b = ui_cut_left(row, ui_text_width(ui, UI_FONT_UI, label) + 2.0f * ui->m.padding);
    UiResponse resp = ui_interact(ui, ui_id(ui, str_cstr(key)), b, 0);
    ui_fill(ui, b, resp.held ? c->pressed : resp.hovered ? c->hover : on ? c->button : c->background);
    if (on) ui_outline(ui, b, 1.0f, c->button_border);
    ui_text(ui, UI_FONT_UI, b, label, on ? c->text : c->text_dim, UI_ALIGN_CENTER);
    ui_cut_left(row, ui->m.padding * 0.5f);
    return resp.clicked;
}

static void app_error_list_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    ui_fill(ui, r, c->background);
    app_error_list_sync(0);
    UiRect body = ui_shrink(r, m->padding * 0.5f);
    UiRect bar = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    char text[160];
    u32 errors = g_app.error_errors, warnings = g_app.error_warnings;
    int n = snprintf(text, sizeof(text), "%u Error%s", errors, errors == 1 ? "" : "s");
    b32 refilter = 0;
    if (app_error_filter(ui, &bar, str_make(text, (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1)), "error list errors",
                         !g_app.error_hide_errors)) {
        g_app.error_hide_errors = !g_app.error_hide_errors;
        refilter = 1;
    }
    n = snprintf(text, sizeof(text), "%u Warning%s", warnings, warnings == 1 ? "" : "s");
    if (app_error_filter(ui, &bar, str_make(text, (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1)), "error list warnings",
                         !g_app.error_hide_warnings)) {
        g_app.error_hide_warnings = !g_app.error_hide_warnings;
        refilter = 1;
    }
    if (refilter) app_error_list_sync(1);
    ui_cut_left(&bar, m->padding);
    // Full is not fatal: say what was not kept.
    u32 dropped = g_app.build_ready ? atomic_load_u32(&g_app.build.diagnostics.dropped) : 0;
    n = 0;
    if (dropped) {
        n = snprintf(text, sizeof(text), "%u more not listed (too many)", dropped);
    } else if (g_app.build_ready && build_runner_busy(&g_app.build)) {
        n = snprintf(text, sizeof(text), "Building...");
    }
    if (n > 0) {
        ui_set_clip(ui, bar);
        ui_text(ui, UI_FONT_UI, bar, str_make(text, (u32)MIN(n, (int)sizeof(text) - 1)), c->text_dim, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    static const UiListColumn columns[] = {
        { STR(""), 8.0f }, { STR("Code"), 9.0f }, { STR("Description"), 50.0f }, { STR("Project"), 11.0f },
        { STR("File"), 15.0f }, { STR("Line"), 7.0f },
    };
    UiListResult result;
    ui_list_view(ui, app_error_list_id(), body, &g_app.errors_list, g_app.error_row_count, columns,
                 ARRAY_COUNT(columns), app_error_cell, 0, 1, &result);
    if (result.activated != INVALID_INDEX) ui_set_focus(ui, app_error_open(result.activated));
}

// F8 and Shift+F8: the next (or previous) entry with a location after the
// selected one, selected and opened, wrapping around like Visual Studio's.
static void app_error_step(s32 direction) {
    app_error_list_sync(0);
    u32 count = g_app.error_row_count;
    if (!count) return;
    u32 from = g_app.errors_list.selected;
    for (u32 i = 1; i <= count; ++i) {
        u32 row;
        if (from >= count) row = direction > 0 ? i - 1 : count - i;
        else row = direction > 0 ? (from + i) % count : (from + count - (i % count)) % count;
        const BuildDiagnostic* g = app_error_row(row);
        if (!g || !g->line) continue;
        g_app.errors_list.selected = row;
        g_app.errors_list.reveal = row;
        ui_set_focus(&g_app.ui, app_error_open(row));
        return;
    }
}

// Shows the Error List.
static void app_show_error_list(b32 focus) {
    u32 panel = app_show_bottom_panel(APP_PANEL_ERROR_LIST);
    if (panel != INVALID_INDEX && focus) app_focus_panel(panel);
}

// A double click on a line of the Output panel that names a file and a
// line ("a.cpp(12,5): error C2065: ...") opens it there.
static void app_output_open_line(void) {
    EditorBuffer* e = &g_app.output.editor;
    if (!e->line_count) return;
    String line = editor_line(e, editor_line_of(e, e->carets[e->primary].head));
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String base = g_app.build_ready ? build_request_directory(&g_app.build.request) : str_make("", 0);
    String file = str_make("", 0);
    u32 number = 0, column = 0;
    if (build_diagnostic_location(temp, line, base, &file, &number, &column)) {
        ui_set_focus(&g_app.ui, app_open_location(file, number, column));
    }
    arena_restore(mark);
}

// Moves the build's output into the Output panel (app_output_append) and
// keeps the timer going while there is something to watch.
static void app_build_poll(void) {
    if (!g_app.build_ready) return;
    BuildRunner* r = &g_app.build;
    char* chunk = g_app.output_chunk;
    b32 changed = 0;
    for (u32 step = 0; step < 64; ++step) {
        u32 n = build_runner_read(r, chunk, APP_OUTPUT_CHUNK);
        if (n == 0) break;
        // Line breaks become "\n"; a carriage return on its own ends a line.
        u32 kept = 0;
        b32 cr = g_app.output_cr;
        for (u32 i = 0; i < n; ++i) {
            char ch = chunk[i];
            b32 skip = ch == '\n' && cr;
            cr = ch == '\r';
            if (!skip) chunk[kept++] = cr ? '\n' : ch;
        }
        g_app.output_cr = cr;
        app_output_append(str_make(chunk, kept));
        changed = 1;
    }
    b32 busy = build_runner_busy(r);
    b32 running = build_runner_program_running(r);
    u32 seen = atomic_load_u32(&r->phase) | (atomic_load_u32(&r->result) << 8) | (running ? 1u << 16 : 0u) |
               (atomic_load_u32(&r->errors) << 17);
    if (seen != g_app.build_seen) changed = 1;
    g_app.build_seen = seen;
    if (app_error_list_sync(0)) changed = 1;
    // A build restores NuGet packages: their namespaces can now be read.
    if (g_app.build_was_busy && !busy) app_post_references();
    // Like Visual Studio, a build that ends with errors or warnings shows
    // them in the Error List (without taking the keyboard).
    if (g_app.error_pending && !busy) {
        g_app.error_pending = 0;
        if (g_app.error_seen) app_show_error_list(0);
    }
    g_app.build_was_busy = busy;
    app_build_timer(busy ? APP_BUILD_TIMER_MS : running ? 250 : 0);
    if (changed) app_dirty();
}

// Runs on the build thread when its phase changes.
static void app_build_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_BUILD, 0, 0);
}

// Finds raddbg (JOOBALLIN_RADDBG, a command line prefix, comes first; then
// raddbg.exe next to the IDE, then on PATH) and keeps its command line
// prefix in g_app.debugger. Looked for again until it is found, so one
// installed while the IDE runs is picked up.
static b32 app_debugger_find(void) {
    if (g_app.debugger[0]) return 1;
    Arena* temp = &g_app.ui_memory.temp;
    Arena* scratch = &g_app.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String command = str_make("", 0);
    b32 found = platform_environment(temp, scratch, "JOOBALLIN_RADDBG", &command) && command.len;
    if (found) {
        found = command.len < sizeof(g_app.debugger);
        if (found) memcpy(g_app.debugger, command.data, command.len);
    } else {
        String exe_dir = str_make("", 0), path_list = str_make("", 0), path = str_make("", 0);
        platform_executable_directory(temp, scratch, &exe_dir);
        platform_environment(temp, scratch, "PATH", &path_list);
        found = debugger_find(temp, scratch, exe_dir, path_list, &path);
        u32 length = 0;
        if (found) found = platform_append_argument(g_app.debugger, &length, sizeof(g_app.debugger), path);
    }
    if (!found) g_app.debugger[0] = 0;
    arena_restore(mark);
    return found;
}

static void app_build_run(u32 action) {
    Solution* sol = app_build_solution();
    BuildRunner* r = &g_app.build;
    if (!sol || build_runner_busy(r)) return;
    BuildSelection* selection = &g_app.build_selection;
    if (selection->project >= sol->project_count) {
        app_show_error(sol->format == SOLUTION_FORMAT_FOLDER
                           ? "The folder has no CMake target to build (no CMakeLists.txt declares one)."
                           : "No project of this solution can be built with MSBuild.",
                       STR(""));
        return;
    }
    if (selection->config >= sol->config_count) {
        app_show_error("The solution has no configurations to build.", STR(""));
        return;
    }
    if (action == BUILD_ACTION_DEBUG && !app_debugger_find()) {
        app_show_error("The RAD Debugger was not found. Put raddbg.exe next to JooballinIDE.exe or in a folder "
                       "on PATH (or set JOOBALLIN_RADDBG to its command).", STR(""));
        return;
    }
    // Like Visual Studio, building saves the changed documents first.
    if (!app_save_all()) return;
    if (!build_request_init(g_app.build_request, sol, selection->project, selection->config, action)) {
        app_show_error("The project's path or configuration name is too long to build:\n",
                       sol->projects[selection->project].abs_path);
        return;
    }
    if (action == BUILD_ACTION_DEBUG) {
        memcpy(g_app.build_request->debugger, g_app.debugger, sizeof(g_app.debugger));
    }
    app_build_poll();   // what is left of the last run
    editor_set_text(&g_app.output.editor, STR(""));
    ui_editor_view_init(&g_app.output.view);
    g_app.output.view.read_only = 1;
    g_app.output_cr = 0;
    app_show_output(0);
    app_error_list_reset();
    if (build_runner_start(r, g_app.build_request)) {
        g_app.error_pending = 1;
        app_build_timer(APP_BUILD_TIMER_MS);
    }
    app_dirty();
}

// While the raddbg Start Debugging ran runs, it shows what the active
// document shows: the file, at the primary caret when the caret is on
// screen, else at the line in the middle of the view (so scrolling moves
// raddbg too). Called after every frame; only changes are sent.
static void app_debugger_follow(void) {
    if (!g_app.debugger_sync_ready || !g_app.build_ready) return;
    b32 debugging = build_runner_debugger_running(&g_app.build);
    if (debugging != g_app.debugger_following) {
        debugger_sync_enable(&g_app.debugger_sync, debugging, str_cstr(g_app.build.request.debugger));
        g_app.debugger_following = debugging;
    }
    if (!debugging) return;
    AppDocument* doc = app_active_document();
    if (!doc || !doc->used || !doc->path[0]) return;
    EditorBuffer* e = &doc->editor;
    f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
    u32 top = (u32)MAX(doc->view.scroll_y / line_h, 0.0f);
    u32 visible = MAX(doc->view.visible_lines, 1u);
    u32 head = e->carets[e->primary].head;
    u32 line = editor_line_of(e, head);
    u32 column = head - editor_line_start(e, line) + 1;
    if (line < top || line >= top + visible) {
        line = MIN(top + visible / 2, e->line_count ? e->line_count - 1 : 0);
        column = 1;
    }
    debugger_sync_post(&g_app.debugger_sync, str_cstr(doc->path), line + 1, column);
}

// F9: places or removes a breakpoint in the raddbg Start Debugging ran, on
// the line of the active document's primary caret. The Output panel says
// what was sent (raddbg shows the breakpoint).
static void app_toggle_breakpoint(void) {
    AppDocument* doc = app_active_document();
    if (!doc || !doc->path[0] || !g_app.debugger_following) return;
    EditorBuffer* e = &doc->editor;
    u32 line = editor_line_of(e, e->carets[e->primary].head) + 1;
    String path = str_cstr(doc->path);
    char text[BUILD_PATH_CAPACITY + 96];
    int n;
    if (debugger_sync_toggle_breakpoint(&g_app.debugger_sync, path, line)) {
        n = snprintf(text, sizeof(text), "raddbg: toggle breakpoint at %.*s(%u)\n", (int)MIN(path.len, 4000u), path.data, line);
    } else {
        n = snprintf(text, sizeof(text), "raddbg: unable to toggle a breakpoint at %.*s(%u)\n", (int)MIN(path.len, 4000u),
                     path.data, line);
    }
    if (n <= 0) return;
    app_output_append(str_make(text, MIN((u32)n, (u32)sizeof(text) - 1)));
}

// Cancels the build, or else stops the program Start ran.
static void app_build_stop(void) {
    if (!g_app.build_ready) return;
    if (build_runner_busy(&g_app.build)) build_runner_cancel(&g_app.build);
    else build_runner_stop_program(&g_app.build);
    app_build_poll();
}

// ---------------------------------------------------------------------------
// Git.

static void app_menu_item(UiMenuItem* item, String label, u32 command, u32 flags);

// Runs on the Git worker's thread when it has output, a new state or a file.
static void app_git_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_GIT, 0, 0);
}

// Posts a Git op on the repository holding the solution. What changes the
// working tree waits until no document has unsaved changes: Git works with
// the files on disk, and a document with edits is not read again after it.
// (Saving here would write on the UI thread.)
static void app_git_command(u32 op, String arg) {
    if (!g_app.git_ready) {
        app_show_error("Git cannot be used: its thread did not start.", STR(""));
        return;
    }
    if ((op == GIT_OP_PULL || op == GIT_OP_SYNC || op == GIT_OP_SWITCH) && app_any_unsaved()) {
        app_show_error("Save the open documents first (File > Save All): Pull, Sync and switching branches change "
                       "the files on disk.", STR(""));
        return;
    }
    if ((op == GIT_OP_STAGE || op == GIT_OP_COMMIT || op == GIT_OP_COMMIT_ALL) && app_any_unsaved()) {
        app_show_error("Save the open documents first (File > Save All): Git stages and commits the files on disk.",
                       STR(""));
        return;
    }
    git_worker_post(&g_app.git, op, str_cstr(g_app.git_folder), arg);
    app_dirty();
}

// The Git repository followed is the one holding the loaded solution (none
// without one). Reading it costs a few small file reads on the worker.
static void app_git_follow_solution(void) {
    Workspace* ws = &g_app.workspace;
    String dir = workspace_ready(ws) ? ws->sol.dir : str_make("", 0);
    if (dir.len >= sizeof(g_app.git_folder)) dir.len = 0;
    memcpy(g_app.git_folder, dir.data, dir.len);
    g_app.git_folder[dir.len] = 0;
    if (g_app.git_ready) git_worker_post(&g_app.git, GIT_OP_REFRESH, dir, STR(""));
}

// Makes the Switch Branch menu from the state: local branches, then remote
// ones, the current one checked. What does not fit is counted in a last
// line ("Full is not fatal").
static void app_git_branch_menu(void) {
    const GitState* git = &g_app.git_state;
    UiMenuItem* items = g_app.git_branch_items;
    u32 count = 0, listed = 0;
    b32 remote_seen = 0;
    for (u32 i = 0; i < git->branch_count && listed < APP_GIT_MENU_BRANCHES; ++i) {
        b32 remote = (git->branch_flags[i] & GIT_BRANCH_REMOTE) != 0;
        if (remote && !remote_seen && count) app_menu_item(&items[count++], STR(""), 0, UI_MENU_SEPARATOR);
        remote_seen |= remote;
        // '&' marks a mnemonic in menus; "&&" shows one.
        String name = git_branch_name(git, i);
        char* label = g_app.git_labels[listed];
        u32 n = 0;
        for (u32 k = 0; k < name.len && n + 2 < sizeof(g_app.git_labels[0]); ++k) {
            if (name.data[k] == '&') label[n++] = '&';
            label[n++] = name.data[k];
        }
        app_menu_item(&items[count++], str_make(label, n), APP_CMD_GIT_BRANCH_BASE + i,
                      (git->branch_flags[i] & GIT_BRANCH_CURRENT) ? (u32)UI_MENU_CHECKED : 0u);
        ++listed;
    }
    u32 hidden = git->branch_count - listed + git->dropped;
    if (hidden) {
        int n = snprintf(g_app.git_more, sizeof(g_app.git_more), "%u more branch%s not shown", hidden,
                         hidden == 1 ? " is" : "es are");
        app_menu_item(&items[count++], str_make(g_app.git_more, (u32)MIN(MAX(n, 0), (int)sizeof(g_app.git_more) - 1)),
                      0, UI_MENU_DISABLED);
    }
    if (!count) app_menu_item(&items[count++], git->found ? STR("No Branches") : STR("No Git Repository"), 0,
                              UI_MENU_DISABLED);
    g_app.git_branch_item_count = count;
}

// Reads the next open document without unsaved changes again, on the
// worker's thread.
static void app_git_reload_next(void) {
    g_app.git_read_request = 0;
    while (g_app.git_ready && g_app.git_reload_slot < APP_DOCUMENT_SLOTS) {
        u32 slot = g_app.git_reload_slot++;
        AppDocument* doc = &g_app.documents[slot];
        if (!doc->used || !doc->path[0] || editor_dirty(&doc->editor)) continue;
        u32 request = git_worker_post_read(&g_app.git, str_cstr(doc->path));
        if (!request) continue;
        g_app.git_read_request = request;
        g_app.git_read_slot = slot;
        snprintf(g_app.git_read_path, sizeof(g_app.git_read_path), "%s", doc->path);
        return;
    }
}

// A document's text as it is on disk now (called by the worker's take).
// One edited meanwhile, closed, or whose file is gone (a branch without it)
// is left as it is.
static void app_git_take_document(void* user, String text, b32 ok) {
    (void)user;
    AppDocument* doc = &g_app.documents[g_app.git_read_slot];
    if (!ok || !doc->used || editor_dirty(&doc->editor) || strcmp(doc->path, g_app.git_read_path) != 0) return;
    EditorBuffer* e = &doc->editor;
    if (text.len > APP_DOCUMENT_BYTES || editor_text(e) == text) return;
    // The caret stays on its line (as far as the new text goes).
    u32 line = editor_line_of(e, e->carets[e->primary].head);
    if (!editor_set_text(e, text)) return;
    editor_mark_saved(e);
    line = MIN(line, e->line_count ? e->line_count - 1 : 0);
    u32 at = editor_line_start(e, line);
    editor_set_caret(e, at, at);
    app_dirty();
}

// HEAD moved (a branch was switched or pulled, here or by another program):
// like Visual Studio, the solution loads again, keeping the user's place,
// and the open documents without unsaved changes are read again.
static void app_git_tree_changed(void) {
    if (workspace_ready(&g_app.workspace)) {
        g_app.watch_pending = 1;
        app_reload_changed();
    }
    g_app.git_reload_slot = 0;
    if (!g_app.git_read_request) app_git_reload_next();
}

// The chosen file's diff, copied out of the worker's diff (a file's diff
// larger than the document keeps its first lines and says so).
static void app_git_take_diff_text(void* user, String text) {
    AppDocument* doc = (AppDocument*)user;
    EditorBuffer* e = &doc->editor;
    // The same text again (a new list, the file unchanged) keeps the place in it.
    if (text.len && editor_text(e) == text) return;
    static const String cut = STR("\n(The rest of this file's diff is too large to show here.)\n");
    b32 fits = editor_set_text(e, text);
    if (!fits) {
        u32 keep = MIN(text.len, e->capacity / 2);
        while (keep && text.data[keep - 1] != '\n') --keep;
        while (!editor_set_text(e, str_make(text.data, keep)) && keep) keep /= 2;
        editor_append(e, cut);
    }
    editor_set_caret(e, 0, 0);
    ui_editor_view_init(&doc->view);
    doc->view.read_only = 1;
}

static void app_git_diff_show(u32 file) {
    g_app.git_diff_file = file;
    // The document is named after the file (kept across new diffs).
    String path = git_diff_path(&g_app.git_diff, file);
    u32 n = MIN(path.len, (u32)APP_DOCUMENT_PATH - 1);
    memcpy(g_app.git_diff_doc.path, path.data, n);
    g_app.git_diff_doc.path[n] = 0;
    if (!g_app.git_ready || !git_worker_diff_text(&g_app.git, GIT_DIFF_REMOTE, g_app.git_diff_version, file,
                                                  app_git_take_diff_text, &g_app.git_diff_doc)) {
        // A newer diff is being made; it shows when it comes.
        editor_set_text(&g_app.git_diff_doc.editor, STR(""));
    }
    app_dirty();
}

// Compare with Remote: shows its panel and compares again.
static void app_git_compare(void) {
    g_app.git_diff_asked = 1;
    app_show_bottom_panel(APP_PANEL_GIT_DIFF);
    if (g_app.git_ready && g_app.git_state.found) app_git_command(GIT_OP_DIFF, STR(""));
}

// A new diff: the file shown stays chosen when it is still in it.
static void app_git_diff_taken(void) {
    const GitDiffList* d = &g_app.git_diff;
    char path[APP_DOCUMENT_PATH];
    String shown = str_make("", 0);
    if (g_app.git_diff_file != INVALID_INDEX) {
        int n = snprintf(path, sizeof(path), "%s", g_app.git_diff_doc.path);
        shown = str_make(path, (u32)MIN(MAX(n, 0), (int)sizeof(path) - 1));
    }
    u32 file = d->file_count ? 0u : INVALID_INDEX;
    for (u32 i = 0; i < d->file_count && shown.len; ++i) {
        if (git_diff_path(d, i) == shown) file = i;
    }
    ui_list_view_init(&g_app.git_diff_list);
    g_app.git_diff_list.selected = file;
    g_app.git_diff_list.reveal = file;
    if (file == INVALID_INDEX) {
        g_app.git_diff_file = INVALID_INDEX;
        editor_set_text(&g_app.git_diff_doc.editor, STR(""));
        app_dirty();
        return;
    }
    app_git_diff_show(file);
}

// Git Changes: shows file `file`'s change (the selected file's).
static void app_git_changes_show(u32 file) {
    AppDocument* doc = &g_app.git_changes_doc;
    const GitDiffList* d = &g_app.git_changes;
    g_app.git_changes_file = file;
    String path = git_diff_path(d, file);
    u32 n = MIN(path.len, (u32)APP_DOCUMENT_PATH - 1);
    memcpy(doc->path, path.data, n);
    doc->path[n] = 0;
    if (!g_app.git_ready || !git_worker_diff_text(&g_app.git, GIT_DIFF_CHANGES, g_app.git_changes_version, file,
                                                  app_git_take_diff_text, doc)) {
        // A newer list is being made; it shows when it comes.
        editor_set_text(&doc->editor, STR(""));
    } else if (file < d->file_count && !d->text_len[file]) {
        editor_set_text(&doc->editor, (d->flags[file] & GIT_DIFF_CUT)
                                          ? STR("(This file's change is too large to show here.)\n")
                                          : STR("(Git shows no text for this change.)\n"));
    }
    app_dirty();
}

// A new list of changes: the file shown stays chosen when it is still in it.
static void app_git_changes_taken(void) {
    const GitDiffList* d = &g_app.git_changes;
    g_app.git_changes_staged = 0;
    for (u32 i = 0; i < d->file_count; ++i) g_app.git_changes_staged += (d->flags[i] & GIT_DIFF_STAGED) ? 1u : 0u;
    char path[APP_DOCUMENT_PATH];
    String shown = str_make("", 0);
    if (g_app.git_changes_file != INVALID_INDEX) {
        int n = snprintf(path, sizeof(path), "%s", g_app.git_changes_doc.path);
        shown = str_make(path, (u32)MIN(MAX(n, 0), (int)sizeof(path) - 1));
    }
    u32 file = d->file_count ? 0u : INVALID_INDEX;
    for (u32 i = 0; i < d->file_count && shown.len; ++i) {
        if (git_diff_path(d, i) == shown) file = i;
    }
    f32 scroll = g_app.git_changes_list.scroll;
    ui_list_view_init(&g_app.git_changes_list);
    g_app.git_changes_list.scroll = scroll;
    g_app.git_changes_list.selected = file;
    g_app.git_changes_list.reveal = file;
    if (file == INVALID_INDEX) {
        g_app.git_changes_file = INVALID_INDEX;
        editor_set_text(&g_app.git_changes_doc.editor, STR(""));
        app_dirty();
        return;
    }
    app_git_changes_show(file);
}

static b32 app_git_changes_shown(void) {
    return dock_find(&g_app.dock, APP_PANEL_GIT_CHANGES, 0) != INVALID_INDEX;
}

// Git Changes: shows its panel and lists the changes again.
static void app_git_changes_open(void) {
    g_app.git_changes_asked = 1;
    app_show_bottom_panel(APP_PANEL_GIT_CHANGES);
    if (g_app.git_ready && g_app.git_state.found) {
        git_worker_post(&g_app.git, GIT_OP_CHANGES, str_cstr(g_app.git_folder), STR(""));
    }
    app_dirty();
}

// Lists the changes again while Git Changes is open (a document was saved,
// the IDE became active, a command changed the working tree). It never
// replaces a command waiting to run.
static void app_git_changes_auto(void) {
    if (!g_app.git_ready || !g_app.git_state.found || !g_app.git_changes_asked || !app_git_changes_shown()) return;
    git_worker_post(&g_app.git, GIT_OP_CHANGES, str_cstr(g_app.git_folder), STR(""));
}

// After a save: lists the changes again once saves pause (each save
// restarts the wait), so a burst of saves costs one listing.
static void app_git_changes_soon(void) {
    if (!g_app.git_ready || !g_app.git_state.found || !g_app.git_changes_asked || !app_git_changes_shown()) return;
    HWND hwnd = g_app.window.hwnd;
    if (!hwnd || !SetTimer(hwnd, APP_TIMER_GIT_CHANGES, APP_GIT_CHANGES_DELAY_MS, 0)) app_git_changes_auto();
}

// Stage or Unstage file `file` of the list (INVALID_INDEX: every file).
static void app_git_change(u32 op, u32 file) {
    char arg[GIT_ARG_CAPACITY];
    arg[0] = 0;
    u32 n = 0;
    if (file != INVALID_INDEX) {
        n = git_change_arg(&g_app.git_changes, file, arg, sizeof(arg));
        if (!n) {
            app_show_error("That file cannot be passed to Git.", STR(""));
            return;
        }
    }
    app_git_command(op, str_make(arg, n));
}

// Whether the open document of `rel` (a path in the repository) has unsaved
// changes.
static b32 app_git_file_unsaved(String rel) {
    const GitState* git = &g_app.git_state;
    char full[GIT_PATH_CAPACITY + APP_DOCUMENT_PATH];
    int n = snprintf(full, sizeof(full), "%.*s/%.*s", (int)git->repo.work_tree_len, git->repo.work_tree,
                     (int)MIN(rel.len, (u32)APP_DOCUMENT_PATH), rel.data);
    if (n <= 0 || n >= (int)sizeof(full)) return app_any_unsaved();
    String path = str_make(full, (u32)n);
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        const AppDocument* doc = &g_app.documents[i];
        if (doc->used && editor_dirty(&doc->editor) && path_eq(str_cstr(doc->path), path)) return 1;
    }
    return 0;
}

// Undo Changes on file `file`: asks first, since the changes are lost.
static void app_git_undo_ask(u32 file) {
    const GitDiffList* d = &g_app.git_changes;
    if (file >= d->file_count) return;
    if (!git_change_arg(d, file, g_app.git_undo_arg, sizeof(g_app.git_undo_arg))) {
        app_show_error("That file cannot be passed to Git.", STR(""));
        return;
    }
    String path = git_diff_path(d, file);
    if (app_git_file_unsaved(path) || (d->orig_len[file] && app_git_file_unsaved(git_diff_orig_path(d, file)))) {
        app_show_error("Save or close the open document first: Undo Changes replaces the file on disk.\n", path);
        return;
    }
    int shown = (int)MIN(path.len, (u32)APP_DOCUMENT_PATH);
    if (d->flags[file] & GIT_DIFF_UNTRACKED) {
        snprintf(g_app.git_undo_text, sizeof(g_app.git_undo_text),
                 "Delete %.*s?\n\nGit does not track this file, so it cannot be brought back.", shown, path.data);
    } else {
        snprintf(g_app.git_undo_text, sizeof(g_app.git_undo_text),
                 "Undo the changes to %.*s?\n\nThe file goes back to the last commit, staged and on disk, and its "
                 "changes are lost.", shown, path.data);
    }
    g_app.git_undo_open = 1;
    app_dirty();
}

// Commits what is staged, or every change when nothing is.
static void app_git_commit(void) {
    String message = str_trim(ui_text_field_string(&g_app.git_commit_field));
    app_git_command(g_app.git_changes_staged ? GIT_OP_COMMIT : GIT_OP_COMMIT_ALL, message);
}

static void app_open_cloned(String folder);

// Takes what the Git worker has: output for the Output panel, the newest
// state and how the last command went, and documents read again.
static void app_git_poll(void) {
    if (!g_app.git_ready) return;
    char* chunk = g_app.output_chunk;
    u32 dropped = 0;
    u32 n = git_worker_take_output(&g_app.git, chunk, APP_OUTPUT_CHUNK, &dropped);
    if (n) {
        // Line breaks become "\n"; a carriage return on its own ends a line.
        u32 kept = 0;
        b32 cr = g_app.git_cr;
        for (u32 i = 0; i < n; ++i) {
            char ch = chunk[i];
            b32 skip = ch == '\n' && cr;
            cr = ch == '\r';
            if (!skip) chunk[kept++] = cr ? '\n' : ch;
        }
        g_app.git_cr = cr;
        app_output_append(str_make(chunk, kept));
    }
    if (dropped) {
        char text[96];
        int k = snprintf(text, sizeof(text), "(%u bytes of Git's output were not kept)\n", dropped);
        if (k > 0) app_output_append(str_make(text, MIN((u32)k, (u32)sizeof(text) - 1)));
    }
    if (git_worker_take(&g_app.git, &g_app.git_version, &g_app.git_state, &g_app.git_report)) {
        const GitReport* r = &g_app.git_report;
        // Compare with Remote and listing Git Changes say how they went in their panels.
        b32 chosen = r->op != GIT_OP_NONE && r->op != GIT_OP_REFRESH && r->op != GIT_OP_STATUS && r->op != GIT_OP_DIFF &&
                     r->op != GIT_OP_CHANGES;
        // Git Changes' own commands, which list the changes again.
        b32 changes_op = r->op == GIT_OP_STAGE || r->op == GIT_OP_UNSTAGE || r->op == GIT_OP_UNDO ||
                         r->op == GIT_OP_COMMIT || r->op == GIT_OP_COMMIT_ALL;
        // A clone that succeeded opens (once, even when another op's report
        // came after it).
        if (r->clones != g_app.git_clones) {
            g_app.git_clones = r->clones;
            if (g_app.clone_open) app_open_cloned(str_cstr(r->cloned));
        }
        if (chosen && r->code == GIT_RESULT_FAILED) app_show_output(0);
        if (chosen && (r->code == GIT_RESULT_REFUSED || r->code == GIT_RESULT_NO_GIT || r->code == GIT_RESULT_FAILED)) {
            app_show_error("", str_cstr(r->message));
        }
        b32 moved = r->tree_changes != g_app.git_tree_changes;
        if (moved) {
            g_app.git_tree_changes = r->tree_changes;
            app_git_tree_changed();
        }
        app_git_branch_menu();
        // What Compare with Remote shows changes with HEAD and the remote
        // branches: it compares again while its panel is open.
        b32 remote_moved = chosen && r->code == GIT_RESULT_OK && r->op != GIT_OP_SIGN_IN && r->op != GIT_OP_SIGN_OUT &&
                           r->op != GIT_OP_CLONE && !changes_op;
        if ((moved || remote_moved) && g_app.git_state.found &&
            dock_find(&g_app.dock, APP_PANEL_GIT_DIFF, 0) != INVALID_INDEX) {
            git_worker_post(&g_app.git, GIT_OP_DIFF, str_cstr(g_app.git_folder), STR(""));
        }
        // Git Changes lists again after what may have changed the working tree.
        if ((moved || chosen) && !changes_op && r->op != GIT_OP_CHANGES) app_git_changes_auto();
        // A commit that went through leaves an empty message for the next one.
        if ((r->op == GIT_OP_COMMIT || r->op == GIT_OP_COMMIT_ALL) && r->code == GIT_RESULT_OK) {
            ui_text_field_set(&g_app.git_commit_field, STR(""));
        }
        app_dirty();
    }
    if (git_worker_take_diff(&g_app.git, GIT_DIFF_REMOTE, &g_app.git_diff_version, &g_app.git_diff)) app_git_diff_taken();
    if (git_worker_take_diff(&g_app.git, GIT_DIFF_CHANGES, &g_app.git_changes_version, &g_app.git_changes)) {
        app_git_changes_taken();
    }
    if (g_app.git_read_request &&
        git_worker_take_read(&g_app.git, g_app.git_read_request, app_git_take_document, 0)) {
        app_git_reload_next();
    }
    // The status bar shows what runs.
    app_dirty();
}

// ---------------------------------------------------------------------------
// Updates.

// Runs on the updater's thread when its report changes.
static void app_update_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_UPDATE, 0, 0);
}

static void app_update_post(u32 op, String arg) {
    if (!g_app.update_ready) {
        app_show_error("Updates are not available: the updater did not start.", STR(""));
        return;
    }
    update_worker_post(&g_app.update, op, arg);
    app_dirty();
}

static b32 app_update_busy(const UpdateReport* r) {
    return r->status == UPDATE_STATUS_STARTING || r->status == UPDATE_STATUS_CHECKING ||
           r->status == UPDATE_STATUS_DOWNLOADING || r->status == UPDATE_STATUS_INSTALLING;
}

static void app_update_poll(void) {
    if (!g_app.update_ready || !update_worker_take(&g_app.update, &g_app.update_version, &g_app.update_report)) return;
    const UpdateReport* r = &g_app.update_report;
    if (r->restarted) {
        // The new build runs: this one ends the way closing it does.
        app_layout_save();
        app_exit();
        return;
    }
    // Check for Updates says how it went (the automatic checks only show on
    // the status bar).
    if (g_app.update_check_asked && r->op_count != g_app.update_check_ops && !app_update_busy(r)) {
        g_app.update_check_asked = 0;
        if (!g_app.update_dialog.open && r->message[0]) app_show_error("", str_cstr(r->message));
    }
    app_dirty();
}

// %LOCALAPPDATA% (or another known folder) followed by `rest`, in `arena`.
static b32 app_known_folder(int csidl, const char* rest, Arena* arena, String* out) {
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(0, csidl | CSIDL_FLAG_CREATE, 0, SHGFP_TYPE_CURRENT, base))) return 0;
    String folder = app_to_utf8(arena, base);
    *out = folder.len ? str_concat(arena, folder, str_cstr(rest)) : folder;
    return out->len != 0;
}

// A command line prefix that runs `program` (quoted), in `arena`.
static String app_command_prefix(Arena* arena, String program) {
    char line[4096];
    u32 length = 0;
    line[0] = 0;
    if (!platform_append_argument(line, &length, sizeof(line), program)) return str_make("", 0);
    return str_copy(arena, str_make(line, length));
}

// The command that runs curl: JOOBALLIN_CURL (a command line prefix), else
// %SystemRoot%\System32\curl.exe. Empty when neither can be found.
static String app_curl_command(Arena* arena, Arena* scratch) {
    String curl = str_make("", 0);
    platform_environment(arena, scratch, "JOOBALLIN_CURL", &curl);
    if (!curl.len) {
        wchar_t folder[MAX_PATH];
        UINT n = GetSystemDirectoryW(folder, MAX_PATH);
        String system = n && n < MAX_PATH ? app_to_utf8(arena, folder) : str_make("", 0);
        if (system.len) curl = app_command_prefix(arena, str_concat(arena, system, STR("\\curl.exe")));
    }
    return curl;
}

// Starts the updater (at start-up, from wWinMain). Network access runs
// %SystemRoot%\System32\curl.exe (JOOBALLIN_CURL replaces it, a command
// line prefix); the token and the shortcut are this exe's helper modes.
static void app_start_updater(void) {
    Arena* arena = &g_app.memory.permanent;
    Arena* scratch = &g_app.ui_memory.scratch;
    UpdateConfig c;
    memset(&c, 0, sizeof(c));
    c.version = JOOBALLIN_VERSION;
    c.repository = STR(JOOBALLIN_UPDATE_REPOSITORY);
    c.client_id = STR(JOOBALLIN_GITHUB_CLIENT_ID);
    c.exe_name = STR("JooballinIDE.exe");
    c.api = STR("https://api.github.com");
    c.web = STR("https://github.com");
    String exe = str_make("", 0);
    if (!platform_executable_path(arena, scratch, &exe)) return;
    c.exe = exe;
    c.helper = app_command_prefix(arena, exe);
    c.curl = app_curl_command(arena, scratch);
    wchar_t folder[MAX_PATH];
    UINT n = GetWindowsDirectoryW(folder, MAX_PATH);
    String windows = n && n < MAX_PATH ? app_to_utf8(arena, folder) : str_make("", 0);
    if (windows.len) c.browser = app_command_prefix(arena, str_concat(arena, windows, STR("\\explorer.exe")));
    app_known_folder(CSIDL_LOCAL_APPDATA, "\\JooballinIDE", arena, &c.data_dir);
    app_known_folder(CSIDL_LOCAL_APPDATA, "\\Programs\\JooballinIDE", arena, &c.install_dir);
    app_known_folder(CSIDL_PROGRAMS, "\\Jooballin IDE.lnk", arena, &c.shortcut);
    g_app.update_ready = update_worker_init(&g_app.update, arena, &c, app_update_notify, 0);
}

// ---------------------------------------------------------------------------
// The terminal.

// Runs on a terminal thread when output arrives or the shell's state changes.
static void app_terminal_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_TERMINAL, 0, 0);
}

// Starts a session (ending the one that runs) in the solution's folder, or
// the user's profile without a solution. JOOBALLIN_TERMINAL replaces the
// shell (a command line).
static void app_terminal_start(void) {
    if (!g_app.terminal_ready) return;
    Workspace* ws = &g_app.workspace;
    Arena* temp = &g_app.ui_memory.temp;
    Arena* scratch = &g_app.ui_memory.scratch;
    ArenaMark mark = arena_mark(temp);
    String dir = str_make("", 0);
    if (workspace_ready(ws)) dir = path_directory(str_cstr(ws->path));
    else platform_environment(temp, scratch, "USERPROFILE", &dir);
    if (dir.len >= APP_DOCUMENT_PATH) dir = str_make("", 0);
    String command = str_make("", 0);
    platform_environment(temp, scratch, "JOOBALLIN_TERMINAL", &command);
    UiTerminalView* view = &g_app.terminal_view;
    u32 columns = view->columns ? view->columns : 120;
    u32 rows = view->rows ? view->rows : 30;
    if (terminal_runner_start(&g_app.terminal, command, dir, columns, rows)) {
        g_app.terminal_started = 1;
        g_app.terminal_waiting = 1;
        g_app.terminal_typed = 0;
        g_app.terminal_ended = 0;
        memcpy(g_app.terminal_dir, dir.data, dir.len);
        g_app.terminal_dir[dir.len] = 0;
    }
    arena_restore(mark);
    app_dirty();
}

// A solution loaded: a session nothing was typed into moves to its folder.
static void app_terminal_follow_solution(void) {
    Workspace* ws = &g_app.workspace;
    if (!g_app.terminal_started || g_app.terminal_typed || !workspace_ready(ws)) return;
    if (str_eq_nocase(path_directory(str_cstr(ws->path)), str_cstr(g_app.terminal_dir))) return;
    app_terminal_start();
}

// Feeds the shell's output to the screen. A step reads at most
// APP_TERMINAL_CHUNK bytes a few times; more output comes back after the
// next frame, so a flood never holds up the UI.
static void app_terminal_poll(void) {
    if (!g_app.terminal_ready) return;
    TerminalRunner* r = &g_app.terminal;
    TerminalScreen* s = &g_app.terminal_screen;
    terminal_runner_notified(r);
    b32 changed = 0;
    for (u32 step = 0; step < 4; ++step) {
        b32 restarted = 0;
        u32 n = terminal_runner_read(r, g_app.terminal_chunk, APP_TERMINAL_CHUNK, &g_app.terminal_session, &restarted);
        if (restarted) {
            // A new session starts on a clean screen.
            terminal_screen_reset(s);
            g_app.terminal_view.scroll_back = 0;
            g_app.terminal_view.selected = 0;
            g_app.terminal_waiting = 0;
            g_app.terminal_ended = 0;
            changed = 1;
        }
        if (n == 0) break;
        terminal_screen_feed(s, g_app.terminal_chunk, n);
        // Answers to the shell's queries (cursor position, ...).
        if (s->answer_length) terminal_runner_write(r, s->answer, s->answer_length);
        s->answer_length = 0;
        changed = 1;
    }
    b32 pending = terminal_runner_pending(r);
    if (pending && g_app.window.hwnd) PostMessageW(g_app.window.hwnd, APP_WM_TERMINAL, 0, 0);
    // A session that ended says so under its output, once.
    u32 state = terminal_runner_state(r);
    if (!pending && !g_app.terminal_waiting && !g_app.terminal_ended &&
        (state == TERMINAL_EXITED || state == TERMINAL_FAILED)) {
        char text[160];
        int n = state == TERMINAL_EXITED
                    ? snprintf(text, sizeof(text),
                               "\r\n\x1b[0m[Process exited with code %d. Press Enter to start a new session.]\r\n",
                               (s32)atomic_load_u32(&r->exit_code))
                    : snprintf(text, sizeof(text), "\r\n\x1b[0m[Press Enter to try again.]\r\n");
        if (n > 0) terminal_screen_feed(s, text, MIN((u32)n, (u32)sizeof(text) - 1));
        g_app.terminal_ended = 1;
        changed = 1;
    }
    if (changed) app_dirty();
}

// Shows the Terminal panel (made where the Output panel is when missing).
static void app_show_terminal(b32 focus) {
    u32 panel = app_show_bottom_panel(APP_PANEL_TERMINAL);
    if (panel != INVALID_INDEX && focus) app_focus_panel(panel);
}

static void app_terminal_view(Ui* ui, UiRect r) {
    if (!g_app.terminal_ready) {
        ui_fill(ui, r, ui->colors.background);
        UiRect text = ui_shrink(r, ui->m.padding);
        text.y1 = text.y0 + ui->m.row_height;
        ui_text(ui, UI_FONT_UI, text, STR("The terminal could not be started."), ui->colors.text_dim, UI_ALIGN_LEFT);
        return;
    }
    UiTerminalView* view = &g_app.terminal_view;
    u32 length = 0;
    UiTerminalResult result;
    ui_terminal(ui, app_terminal_id(), r, &g_app.terminal_screen, view, g_app.terminal_input, &length,
                (u32)APP_TERMINAL_INPUT, &result);
    // The shell starts the first time the panel shows (once a solution that
    // is loading has loaded, so it starts in its folder).
    if (!g_app.terminal_started && g_app.workspace.state != WORKSPACE_LOADING) app_terminal_start();
    else if (result.resized && g_app.terminal_started) terminal_runner_resize(&g_app.terminal, view->columns, view->rows);
    if (!length) return;
    if (g_app.terminal_ended) {
        // Enter starts a new session.
        for (u32 i = 0; i < length; ++i) {
            if (g_app.terminal_input[i] == '\r') {
                app_terminal_start();
                break;
            }
        }
    } else if (g_app.terminal_started && !g_app.terminal_waiting) {
        if (terminal_runner_write(&g_app.terminal, g_app.terminal_input, length)) g_app.terminal_typed = 1;
    }
}

// ---------------------------------------------------------------------------
// Commands.

static void app_zoom(f32 points) {
    f32 size = points;
    if (size < APP_MIN_CODE_POINTS) size = APP_MIN_CODE_POINTS;
    if (size > APP_MAX_CODE_POINTS) size = APP_MAX_CODE_POINTS;
    g_app.code_points = size;
    g_app.ui.font_points[UI_FONT_CODE] = size;
    app_dirty();
}

// The editor the Edit menu acts on: the active document's tab, or the
// welcome page.
static AppDocument* app_edit_document(void) {
    return app_panel_document(g_app.dock.active_document);
}

static void app_edit(u32 command) {
    AppDocument* doc = app_edit_document();
    if (!doc) return;
    EditorBuffer* e = &doc->editor;
    b32 read_only = app_read_only(doc);
    switch (command) {
    case APP_CMD_COPY: ui_editor_copy(&g_app.ui, e); break;
    case APP_CMD_SELECT_ALL: editor_select_all(e); break;
    default:
        if (read_only) break;
        if (command == APP_CMD_UNDO) editor_undo(e);
        else if (command == APP_CMD_REDO) editor_redo(e);
        else if (command == APP_CMD_CUT) {
            ui_editor_copy(&g_app.ui, e);
            editor_cut(e);
        } else if (command == APP_CMD_PASTE) ui_editor_paste(&g_app.ui, e);
        else if (command == APP_CMD_DELETE) editor_delete(e, 1, 0);
        break;
    }
    doc->view.reveal = 1;
    app_dirty();
}

// The identifier at the active document's caret, copied into `out`.
static b32 app_caret_word(char* out, u32 capacity) {
    out[0] = 0;
    AppDocument* doc = app_active_document();
    if (!doc) return 0;
    EditorBuffer* e = &doc->editor;
    u32 from, to;
    editor_word_at(e, e->carets[e->primary].head, &from, &to);
    if (to == from || to - from >= capacity) return 0;
    editor_copy(e, from, to, out);
    out[to - from] = 0;
    if (out[0] >= '0' && out[0] <= '9') out[0] = 0;
    return out[0] != 0;
}

// ---------------------------------------------------------------------------
// Go To Definition: the completion worker finds where the identifier at the
// caret is declared; the answer opens the file, or a reference assembly
// type's metadata, with the caret on the name.

static void app_completion_configure(AppDocument* doc);

// Code (C, C++, C#) can go to definitions, metadata documents too.
static b32 app_can_go_to_definition(const AppDocument* doc) {
    return g_app.completion.worker && doc != &g_app.welcome && doc != &g_app.output &&
           (doc->language == SYNTAX_LANG_C || doc->language == SYNTAX_LANG_CSHARP);
}

static void app_definition_stop(void) {
    g_app.definition_seq = 0;
    g_app.definition_doc = 0;
}

// Puts the caret on `name` at `line` (1-based) and byte `column` of a
// document, or on the first `name` of that line when it moved, a few lines
// below the top of the view, and gives it the keyboard.
static void app_show_definition(AppDocument* doc, u32 line, u32 column, String name) {
    EditorBuffer* e = &doc->editor;
    u32 l = MIN(MAX(line, 1u), MAX(e->line_count, 1u)) - 1;
    String text = editor_line(e, l);
    u32 at = MIN(column, text.len);
    if (name.len && !(at + name.len <= text.len && memcmp(text.data + at, name.data, name.len) == 0)) {
        u32 found = str_find(text, name, 0);
        at = found != INVALID_INDEX ? found : 0;
    }
    u32 base = editor_line_start(e, l);
    editor_set_caret(e, base + at, base + at);
    f32 line_h = MAX(ceilf(g_app.ui.font[UI_FONT_CODE].line_height), 1.0f);
    doc->view.scroll_y = (f32)(l > 5 ? l - 5 : 0) * line_h;
    doc->view.reveal = 1;
    app_activate_panel(doc->panel);
    ui_set_focus(&g_app.ui, app_document_id(doc));
    app_dirty();
}

// Shows a reference assembly type's metadata: in its tab when one is open
// (with the text made again), else in a new read-only tab.
static void app_open_metadata(const CompletionDefinition* d) {
    String full = str_make(d->full_name, d->full_len);
    String text = str_make(d->text, d->text_len);
    AppDocument* doc = 0;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS && !doc; ++i) {
        if (g_app.documents[i].used && str_cstr(g_app.documents[i].metadata) == full) doc = &g_app.documents[i];
    }
    if (doc) {
        if (!editor_set_text(&doc->editor, text)) {
            app_show_error("Unable to show the metadata of\n", full);
            return;
        }
    } else {
        const char* error = 0;
        if (!app_open_text(str_make("", 0), INVALID_INDEX, text, &error)) {
            char first[160];
            snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to show the metadata.");
            app_show_error(first, full);
            return;
        }
        doc = app_active_document();
        if (!doc) return;
        u32 n = MIN(full.len, (u32)sizeof(doc->metadata) - 1);
        memcpy(doc->metadata, full.data, n);
        doc->metadata[n] = 0;
        String type = str_skip(full, d->namespace_len ? d->namespace_len + 1 : 0);
        snprintf(doc->label, sizeof(doc->label), "%.*s [from metadata]", (int)MIN(type.len, (u32)COMPLETION_NAME_CAP),
                 type.data);
        doc->language = SYNTAX_LANG_CSHARP;
        doc->icon = app_file_icon(STR("metadata.cs"));
    }
    app_show_definition(doc, d->line, d->column, d->dotnet_member ? str_make(d->name, d->name_len) : str_make("", 0));
}

// Goes where the answer says: the document asked in, a solution file, or
// an assembly type. Beeps when there is nowhere to go.
static void app_go_to(const CompletionDefinition* d, AppDocument* asked) {
    String name = str_make(d->name, d->name_len);
    if (d->kind == COMPLETION_DEFINITION_DOCUMENT && asked && asked->used) {
        EditorBuffer* e = &asked->editor;
        // The text changed since: the name must still be there.
        b32 same = asked->editor.version == g_app.definition_version;
        if (!same && d->offset + name.len <= editor_length(e)) {
            same = 1;
            for (u32 i = 0; i < name.len && same; ++i) same = editor_byte(e, d->offset + i) == name.data[i];
        }
        if (same && d->offset <= editor_length(e)) {
            u32 line = editor_line_of(e, d->offset);
            app_show_definition(asked, line + 1, d->offset - editor_line_start(e, line), name);
            return;
        }
    } else if (d->kind == COMPLETION_DEFINITION_FILE && g_app.search_ready && workspace_ready(&g_app.workspace) &&
               d->file < g_app.search.file_count) {
        // Its tab, else a new one with the text the worker read (the UI
        // does not read the disk).
        String path = search_file_path(&g_app.search, d->file);
        u32 node = g_app.search.file_node[d->file];
        const char* error = 0;
        b32 shown = path.len < APP_DOCUMENT_PATH && app_activate_open_file(path, node);
        if (!shown && d->text && path.len < APP_DOCUMENT_PATH) {
            shown = app_open_text(path, node, str_make(d->text, d->text_len), &error);
        }
        AppDocument* doc = shown ? app_active_document() : 0;
        if (doc) {
            app_show_definition(doc, d->line, d->column, name);
        } else {
            char first[160];
            snprintf(first, sizeof(first), "%s\n", error ? error : "Unable to open this file.");
            app_show_error(first, path);
        }
        return;
    } else if (d->kind == COMPLETION_DEFINITION_METADATA && d->text && d->full_len) {
        app_open_metadata(d);
        return;
    }
    MessageBeep(MB_OK);
}

// Takes the answer (APP_WM_DEFINITION says it came). A newer request
// (typing on) or another document made active drops it.
static void app_definition_poll(void) {
    u32 seq = g_app.definition_seq;
    if (!seq) return;
    const CompletionResult* r = ui_completion_take(&g_app.completion);
    AppDocument* asked = g_app.definition_doc;
    if (!asked || !asked->used || app_active_document() != asked) {
        app_definition_stop();
        return;
    }
    if (!r || r->seq < seq) return;
    if (r->definition_seq != seq) {
        if (r->seq > seq) app_definition_stop();
        return;   // it waits for the index or the assemblies
    }
    CompletionDefinition answer = r->definition;
    app_definition_stop();
    app_go_to(&answer, asked);
}

// Runs on the completion worker's thread when it published a definition answer.
static void app_definition_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_DEFINITION, 0, 0);
}

// F12: asks the completion worker where the identifier at the caret is
// declared; the worker posts APP_WM_DEFINITION when the answer is there
// (the UI never waits or polls for it).
static void app_go_to_definition(void) {
    AppDocument* doc = app_active_document();
    char word[SEARCH_MAX_QUERY + 1];
    if (!doc || !app_can_go_to_definition(doc) || !app_caret_word(word, sizeof(word))) {
        MessageBeep(MB_OK);
        return;
    }
    app_completion_configure(doc);
    u32 seq = ui_completion_definition(&g_app.completion, &doc->editor);
    if (!seq) {
        MessageBeep(MB_OK);
        return;
    }
    g_app.definition_seq = seq;
    g_app.definition_doc = doc;
    g_app.definition_version = doc->editor.version;
    ui_set_focus(&g_app.ui, app_document_id(doc));
}

// Find in the active document.
static UiId app_find_field_id(void) {
    return ui_id(&g_app.ui, STR("find field"));
}

static void app_open_find(void) {
    AppDocument* doc = app_active_document();
    if (!doc) return;
    EditorBuffer* e = &doc->editor;
    const EditorCaret* c = &e->carets[e->primary];
    // A one-line selection, else the word at the caret, becomes the query.
    char text[APP_FIND_BYTES];
    u32 from = editor_caret_start(c), to = editor_caret_end(c);
    if (from == to || editor_line_of(e, from) != editor_line_of(e, to)) editor_word_at(e, c->head, &from, &to);
    if (to > from && to - from < sizeof(text)) {
        editor_copy(e, from, to, text);
        ui_text_field_set(&g_app.find_field, str_make(text, to - from));
    } else {
        ui_text_field_set(&g_app.find_field, ui_text_field_string(&g_app.find_field));
    }
    g_app.find_open = 1;
    g_app.find_document = 0;
    ui_set_focus(&g_app.ui, app_find_field_id());
    app_dirty();
}

static void app_close_find(void) {
    if (!g_app.find_open) return;
    g_app.find_open = 0;
    AppDocument* doc = app_active_document();
    if (ui_has_focus(&g_app.ui, app_find_field_id()) && doc) ui_set_focus(&g_app.ui, app_document_id(doc));
    app_dirty();
}

// Selects the next (or previous) match after the primary caret.
static void app_find_step(b32 forward) {
    AppDocument* doc = app_active_document();
    String needle = ui_text_field_string(&g_app.find_field);
    if (!doc || !needle.len) return;
    EditorBuffer* e = &doc->editor;
    const EditorCaret* c = &e->carets[e->primary];
    u32 at = editor_find(e, needle, forward ? editor_caret_end(c) : editor_caret_start(c), forward);
    if (at == INVALID_INDEX) return;
    editor_set_caret(e, at + needle.len, at);
    doc->view.reveal = 1;
    app_dirty();
}

// ---------------------------------------------------------------------------
// Rename (Alt+Shift+R): renames the identifier at the caret and every
// reference to it, lexically, like Find All References. The bar over the
// document takes the new name while the Find Results panel shows the
// references that will change. Enter waits (without blocking) until the
// index has answered, then edits every open document of the solution in
// place (unsaved, one undo step each) and hands the other files that
// reference the name to the renamer's thread, which rewrites them on disk.

static f32 app_button(Ui* ui, UiRect* row, const char* label, UiId id, b32* clicked);

static UiId app_rename_field_id(void) {
    return ui_id(&g_app.ui, STR("rename field"));
}

static SourceLanguage app_document_source(const AppDocument* doc) {
    return source_language_from_path(str_cstr(doc->path));
}

static void app_close_rename(void) {
    if (!g_app.rename_open) return;
    g_app.rename_open = 0;
    g_app.rename_waiting = 0;
    AppDocument* doc = g_app.rename_doc;
    if (ui_has_focus(&g_app.ui, app_rename_field_id()) && doc && doc->used) {
        ui_set_focus(&g_app.ui, app_document_id(doc));
    }
    g_app.rename_doc = 0;
    app_dirty();
}

// Whether Rename can start at the active document's caret.
static b32 app_can_rename(void) {
    AppDocument* doc = app_active_document();
    if (!doc || app_read_only(doc) || !doc->path[0] || !g_app.search_ready || !workspace_ready(&g_app.workspace)) {
        return 0;
    }
    SourceLanguage language = app_document_source(doc);
    char word[RENAME_MAX_NAME + 1];
    return language != SOURCE_NONE && app_caret_word(word, sizeof(word)) && rename_name_valid(str_cstr(word), language);
}

static void app_open_rename(void) {
    // Only a name that can be a reference (not a keyword, not a number).
    if (!app_can_rename()) return;
    AppDocument* doc = app_active_document();
    char word[RENAME_MAX_NAME + 1];
    app_caret_word(word, sizeof(word));
    String name = str_cstr(word);
    app_close_find();
    memcpy(g_app.rename_from, word, name.len + 1);
    ui_text_field_set(&g_app.rename_field, name);
    g_app.rename_open = 1;
    g_app.rename_waiting = 0;
    g_app.rename_problem = 0;
    g_app.rename_doc = doc;
    // The Find Results panel previews what will change; the bar keeps the keyboard.
    if (app_show_bottom_panel(APP_PANEL_FIND_RESULTS) != INVALID_INDEX) {
        ui_text_field_set(&g_app.refs_field, name);
        app_refs_post();
    }
    ui_set_focus(&g_app.ui, app_rename_field_id());
    app_dirty();
}

// Whether the Find Results hold the final answer for the name being renamed
// (posting the query again when the panel was given another name).
static b32 app_rename_references_final(void) {
    if (strcmp(g_app.refs.query, g_app.rename_from) != 0) {
        ui_text_field_set(&g_app.refs_field, str_cstr(g_app.rename_from));
        app_refs_post();
        return 0;
    }
    app_refs_poll();
    if (g_app.refs.searching) return 0;
    SearchProgress progress;
    memset(&progress, 0, sizeof(progress));
    search_progress(&g_app.search, &progress);
    // With no index (the solution was closed) the wait would never end.
    if (progress.state == SEARCH_STATE_EMPTY) {
        g_app.rename_problem = "No solution is indexed; nothing can be renamed.";
        g_app.rename_waiting = 0;
    }
    return progress.state == SEARCH_STATE_READY;
}

// Renames in every open document of the solution, then hands the other
// files the references are in to the renamer. All or nothing: when an open
// document cannot take the rename (too large, or too many references) the
// documents already renamed are undone and nothing is written to disk.
// Returns 0 (with rename_problem set, nothing changed) when it cannot start.
static b32 app_rename_apply(String to) {
    String from = str_cstr(g_app.rename_from);
    RenamerReport idle;
    memset(&idle, 0, sizeof(idle));
    if (g_app.renamer_ready) renamer_report(&g_app.renamer, &idle);
    if (!g_app.renamer_ready || idle.running) {
        g_app.rename_problem = g_app.renamer_ready ? "The previous rename is still being written; try again shortly."
                                                   : "Files cannot be renamed on disk.";
        return 0;
    }
    SearchIndex* index = &g_app.search;
    // The open documents renamed in place: the one Rename started in, those
    // of files the index knows, and those of files the references are in
    // (paths compared ignoring case and separators, so a file is never both
    // edited in memory and rewritten on disk).
    b32 edit[APP_DOCUMENT_SLOTS];
    memset(edit, 0, sizeof(edit));
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (!doc->used || app_read_only(doc) || !doc->path[0] || app_document_source(doc) == SOURCE_NONE) continue;
        edit[i] = doc == g_app.rename_doc || search_file_index(index, str_cstr(doc->path)) != INVALID_INDEX;
    }
    u32 last = INVALID_INDEX;
    for (u32 r = 0; r < g_app.refs.count; ++r) {
        u32 file = search_reference_file(g_app.refs.refs[r]);
        if (file == last) continue;
        last = file;
        String path = search_file_path(index, file);
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            AppDocument* doc = &g_app.documents[i];
            if (!edit[i] && doc->used && !app_read_only(doc) && doc->path[0] &&
                app_document_source(doc) != SOURCE_NONE && path_eq(str_cstr(doc->path), path)) {
                edit[i] = 1;
            }
        }
    }
    b32 renamed[APP_DOCUMENT_SLOTS];
    memset(renamed, 0, sizeof(renamed));
    u32 open_refs = 0, open_files = 0;
    const char* failed_doc = 0;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS && !failed_doc; ++i) {
        if (!edit[i]) continue;
        AppDocument* doc = &g_app.documents[i];
        EditorBuffer* e = &doc->editor;
        b32 truncated = 0;
        u32 count = symbols_find_identifier(editor_text(e), app_document_source(doc), from, g_app.rename_offsets,
                                            RENAMER_MAX_REFERENCES, &truncated);
        if (count == 0 && !truncated) continue;
        if (truncated || !editor_replace_ranges(e, g_app.rename_offsets, count, from.len, to)) {
            failed_doc = doc->path;
            break;
        }
        renamed[i] = 1;
        open_refs += count;
        ++open_files;
    }
    if (failed_doc || !renamer_begin(&g_app.renamer, from, to)) {
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            if (renamed[i]) editor_undo(&g_app.documents[i].editor);
        }
        if (failed_doc) {
            g_app.rename_problem = "Nothing was renamed: an open document is too large or has too many references.";
            app_show_error("Nothing was renamed. This open document is too large or has too many references:\n",
                           str_cstr(failed_doc));
        } else {
            g_app.rename_problem = "The previous rename is still being written; try again shortly.";
        }
        return 0;
    }
    if (g_app.rename_doc && g_app.rename_doc->used) g_app.rename_doc->view.reveal = 1;
    // The files the references are in (results come in file order), except open ones.
    last = INVALID_INDEX;
    for (u32 r = 0; r < g_app.refs.count; ++r) {
        u32 file = search_reference_file(g_app.refs.refs[r]);
        if (file == last) continue;
        last = file;
        String path = search_file_path(index, file);
        b32 open = 0;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS && !open; ++i) {
            open = edit[i] && path_eq(str_cstr(g_app.documents[i].path), path);
        }
        if (!open) renamer_add(&g_app.renamer, path);
    }
    g_app.rename_open_refs = open_refs;
    g_app.rename_open_files = open_files;
    g_app.rename_skipped = g_app.refs.ref_info.total > g_app.refs.count ? g_app.refs.ref_info.total - g_app.refs.count : 0;
    g_app.rename_status = 1;
    renamer_submit(&g_app.renamer);
    renamer_report(&g_app.renamer, &g_app.rename_report);
    // Find Results follow the new name.
    ui_text_field_set(&g_app.refs_field, to);
    app_refs_post();
    return 1;
}

// Enter in the bar: checks the name, then renames once the references are known.
static void app_rename_submit(void) {
    AppDocument* doc = g_app.rename_doc;
    if (!doc || !doc->used) {
        app_close_rename();
        return;
    }
    String to = str_trim(ui_text_field_string(&g_app.rename_field));
    if (to == str_cstr(g_app.rename_from)) {
        app_close_rename();
        return;
    }
    if (!rename_name_valid(to, app_document_source(doc))) {
        g_app.rename_problem = "Not a valid identifier.";
        g_app.rename_waiting = 0;
        app_dirty();
        return;
    }
    g_app.rename_problem = 0;
    g_app.rename_waiting = 1;
    if (!app_rename_references_final()) {
        app_dirty();
        return;
    }
    g_app.rename_waiting = 0;
    if (app_rename_apply(to)) app_close_rename();
    app_dirty();
}

// The bar over the document a Rename started in.
static void app_rename_bar(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    ui_fill(ui, r, c->panel);
    UiRect row = ui_shrink(r, m->padding * 0.5f);
    char label[RENAME_MAX_NAME + 32];
    int label_n = snprintf(label, sizeof(label), "Rename %s to", g_app.rename_from);
    String label_text = str_make(label, (u32)MAX(MIN(label_n, (int)sizeof(label) - 1), 0));
    f32 label_w = MIN(ui_text_width(ui, UI_FONT_UI, label_text) + m->padding, ui_width(row) * 0.3f);
    UiRect label_rect = ui_cut_left(&row, label_w);
    ui_set_clip(ui, label_rect);
    ui_text(ui, UI_FONT_UI, label_rect, label_text, c->text, UI_ALIGN_LEFT);
    ui_reset_clip(ui);
    UiRect field = ui_cut_left(&row, MIN(floorf(280.0f * m->scale), ui_width(row) * 0.5f));
    u32 result = ui_text_field(ui, app_rename_field_id(), field, &g_app.rename_field, STR("New name"));
    if (result & UI_TEXT_CANCELLED) {
        app_close_rename();
        return;
    }
    if (result & UI_TEXT_CHANGED) {
        g_app.rename_problem = 0;
        g_app.rename_waiting = 0;
    }
    ui_cut_left(&row, m->padding);
    b32 apply = 0;
    app_button(ui, &row, "Apply", ui_id(ui, STR("rename apply")), &apply);
    ui_cut_left(&row, m->padding);
    UiRect close_rect = ui_cut_right(&row, ui_height(row));
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("rename close")), close_rect, 0);
    if (close_resp.hovered) ui_fill(ui, close_rect, c->hover);
    ui_icon(ui, close_rect, UI_ICON_CLOSE, c->text);
    // What will change, or why nothing did.
    char status[160];
    int n = 0;
    if (g_app.rename_problem) {
        n = snprintf(status, sizeof(status), "%s", g_app.rename_problem);
    } else if (strcmp(g_app.refs.query, g_app.rename_from) == 0) {
        const SearchReferenceInfo* info = &g_app.refs.ref_info;
        if (g_app.refs.searching || g_app.rename_waiting) {
            n = snprintf(status, sizeof(status), "%s%u reference%s so far", g_app.rename_waiting ? "Waiting for the index: " : "",
                         info->total, info->total == 1 ? "" : "s");
        } else {
            n = snprintf(status, sizeof(status), "%u reference%s in %u file%s", info->total, info->total == 1 ? "" : "s",
                         info->files, info->files == 1 ? "" : "s");
        }
    }
    ui_set_clip(ui, row);
    ui_text(ui, UI_FONT_UI, row, str_make(status, (u32)MAX(MIN(n, (int)sizeof(status) - 1), 0)), c->text_dim,
            UI_ALIGN_LEFT);
    ui_reset_clip(ui);
    if (close_resp.clicked) {
        app_close_rename();
        return;
    }
    if ((result & UI_TEXT_SUBMITTED) || apply) {
        app_rename_submit();
        return;
    }
    // Enter waits for the references: rename as soon as they are final.
    if (g_app.rename_waiting && app_rename_references_final()) app_rename_submit();
}

// Runs on the renamer's thread when its report changed.
static void app_rename_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_RENAME, 0, 0);
}

static const char* app_rename_failure_text(u32 failure) {
    switch (failure) {
    case RENAMER_FAILED_READ: return "it could not be read";
    case RENAMER_FAILED_TEXT: return "it is not UTF-8 text";
    case RENAMER_FAILED_TOO_LARGE: return "it is too large";
    case RENAMER_FAILED_TOO_MANY: return "it has too many references";
    case RENAMER_FAILED_WRITE: return "it could not be written";
    case RENAMER_FAILED_JOB_FULL: return "the rename had too many files";
    default: return "";
    }
}

// Takes the renamer's newest report; a finished job with failures says so.
static void app_rename_poll(void) {
    if (!g_app.renamer_ready) return;
    renamer_report(&g_app.renamer, &g_app.rename_report);
    const RenamerReport* rep = &g_app.rename_report;
    app_dirty();
    if (!rep->job || rep->running || rep->job == g_app.rename_reported) return;
    g_app.rename_reported = rep->job;
    if (!rep->files_failed) return;
    char first[160];
    snprintf(first, sizeof(first), "%u file%s could not be renamed. The first one, because %s:\n", rep->files_failed,
             rep->files_failed == 1 ? "" : "s", app_rename_failure_text(rep->failure));
    app_show_error(first, str_cstr(rep->failed_path));
}

// The status bar's account of the newest Rename: progress, then the result
// until clicked.
static int app_rename_status(char* out, u32 capacity) {
    if (!g_app.rename_status) return 0;
    const RenamerReport* rep = &g_app.rename_report;
    if (rep->running) {
        return snprintf(out, capacity, "Renaming %s to %s: %u of %u files", rep->from, rep->to, rep->files_done,
                        rep->files);
    }
    u32 refs = g_app.rename_open_refs + rep->references;
    u32 files = g_app.rename_open_files + rep->files_renamed;
    if (g_app.rename_skipped) {
        return snprintf(out, capacity, "Renamed %u references in %u files; %u past the results limit were not", refs,
                        files, g_app.rename_skipped);
    }
    return snprintf(out, capacity, "Renamed %u reference%s in %u file%s", refs, refs == 1 ? "" : "s", files,
                    files == 1 ? "" : "s");
}

// View > Renderer Statistics: shows the panel along the right edge, or
// closes it.
static void app_toggle_statistics(void) {
    Dock* d = &g_app.dock;
    u32 panel = dock_find(d, APP_PANEL_STATISTICS, 0);
    if (panel != INVALID_INDEX) {
        dock_panel_remove(d, panel);
        return;
    }
    panel = dock_panel_add(d, APP_PANEL_STATISTICS, 0, 0);
    if (panel != INVALID_INDEX && !dock_place_edge(d, panel, 0, DOCK_RIGHT, 0.22f)) dock_panel_remove(d, panel);
}

// View > Solution Explorer shows (or makes) the first view; New Solution
// Explorer View adds the next free one beside it.
static void app_show_explorer(b32 another) {
    Dock* d = &g_app.dock;
    u32 first = INVALID_INDEX;
    u32 free_view = INVALID_INDEX;
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
        u32 panel = dock_find(d, APP_PANEL_EXPLORER, v);
        if (panel != INVALID_INDEX && first == INVALID_INDEX) first = panel;
        if (panel == INVALID_INDEX && free_view == INVALID_INDEX) free_view = v;
    }
    if (!another && first != INVALID_INDEX) {
        app_activate_panel(first);
        app_focus_panel(first);
        return;
    }
    if (free_view == INVALID_INDEX) return;
    u32 panel = dock_panel_add(d, APP_PANEL_EXPLORER, free_view, 0);
    if (panel == INVALID_INDEX) return;
    b32 placed = first != INVALID_INDEX && d->panel_node[first] != INVALID_INDEX
                     ? dock_place(d, panel, d->panel_node[first], DOCK_BOTTOM, 0, 0.5f)
                     : dock_place_edge(d, panel, 0, DOCK_LEFT, 0.22f);
    if (!placed) {
        dock_panel_remove(d, panel);
        return;
    }
    // A new view starts like the first one: same expanded nodes and selection.
    AppExplorerView* view = &g_app.explorers[free_view];
    Explorer* e = app_view_explorer(free_view);
    Explorer* source = app_view_explorer(0);
    if (e && source && e != source) {
        memcpy(e->expanded, source->expanded, g_app.workspace.tree.count);
        explorer_rebuild(e);
    }
    ui_tree_view_init(&view->tree);
    view->selected_node = g_app.selected_node;
    app_sync_tree_selection(free_view);
    app_activate_panel(panel);
    app_focus_panel(panel);
}

// File > Open Folder: the shell's folder picker (a native Open dialog, like
// Open Solution's), run on the folder picker's thread. The folder comes back
// with a trailing separator, which is how a folder is opened (solution.h).
static b32 app_folder_dialog(wchar_t* path) {
    path[0] = 0;
    IFileOpenDialog* dialog = 0;
    HRESULT hr = CoCreateInstance(__uuidof(FileOpenDialog), 0, CLSCTX_INPROC_SERVER, __uuidof(IFileOpenDialog),
                                  (void**)&dialog);
    if (FAILED(hr) || !dialog) return 0;
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dialog->SetTitle(L"Open Folder");
    b32 ok = 0;
    if (SUCCEEDED(dialog->Show(g_app.window.hwnd))) {
        IShellItem* item = 0;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR name = 0;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) && name) {
                size_t n = wcslen(name);
                if (n && n + 2 < WORKSPACE_PATH_CAPACITY) {
                    memcpy(path, name, n * sizeof(wchar_t));
                    if (path[n - 1] != L'\\') path[n++] = L'\\';
                    path[n] = 0;
                    ok = 1;
                }
                CoTaskMemFree(name);
            }
            item->Release();
        }
    }
    dialog->Release();
    return ok;
}

// The folder picker's thread: shows the dialog (owned by the main window,
// which it disables meanwhile, so it behaves as Visual Studio's) and posts
// the answer. The UI thread never waits for it.
static void app_folder_picker_thread(void* data) {
    (void)data;
    b32 com = 0;
    for (;;) {
        platform_semaphore_wait(&g_app.folder_picker_wake);
        // COM starts with the first dialog (it uses the heap), not with the IDE.
        if (!com) com = SUCCEEDED(CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
        b32 ok = app_folder_dialog(g_app.folder_picker_path);
        atomic_store_u32(&g_app.folder_picked, ok ? 1u : 0u);
        atomic_store_u32(&g_app.folder_picker_busy, 0);
        HWND hwnd = g_app.window.hwnd;
        if (hwnd) PostMessageW(hwnd, APP_WM_FOLDER_PICKED, 0, 0);
    }
}

// Shows the folder picker unless it is shown already.
static void app_folder_picker_show(void) {
    if (!g_app.folder_picker_ready || atomic_load_u32(&g_app.folder_picker_busy)) return;
    atomic_store_u32(&g_app.folder_picked, 0);
    atomic_store_u32(&g_app.folder_picker_busy, 1);
    platform_semaphore_signal(&g_app.folder_picker_wake, 1);
}

static void app_open_path(const wchar_t* path);

// The folder picker's answer: the folder chosen opens.
static void app_folder_picker_poll(void) {
    if (atomic_load_u32(&g_app.folder_picker_busy) || !atomic_load_u32(&g_app.folder_picked)) return;
    atomic_store_u32(&g_app.folder_picked, 0);
    u32 n = 0;
    while (g_app.folder_picker_path[n] && n + 1 < WORKSPACE_PATH_CAPACITY) {
        g_app.wide[n] = g_app.folder_picker_path[n];
        ++n;
    }
    g_app.wide[n] = 0;
    if (n) app_open_path(g_app.wide);
    app_dirty();
}

static void app_folder_picker_init(void) {
    g_app.folder_picker_path = ARENA_PUSH_ARRAY(&g_app.memory.permanent, wchar_t, WORKSPACE_PATH_CAPACITY);
    if (!g_app.folder_picker_path || !platform_semaphore_init(&g_app.folder_picker_wake)) return;
    g_app.folder_picker_ready = platform_thread_start(&g_app.folder_picker, app_folder_picker_thread, 0);
}

static b32 app_file_dialog(const wchar_t* title, const wchar_t* filter, wchar_t* path) {
    path[0] = 0;
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.window.hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = path;
    ofn.nMaxFile = WORKSPACE_PATH_CAPACITY;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&ofn) != 0;
}

// ---------------------------------------------------------------------------
// New Blank Solution and Add New Project.

// Add New Project's templates: the dialog's choices, and the ScaffoldKind and
// ScaffoldFlags each one creates.
static const String g_create_templates[] = { STR("Empty Project (C++)"), STR("Static Library (C++)"),
                                             STR("Console App (C#)"), STR("Windows Desktop Application (C++)") };
static const u32 g_create_template_kinds[] = { SCAFFOLD_CPP_PROJECT, SCAFFOLD_CPP_PROJECT, SCAFFOLD_CSHARP_PROJECT,
                                               SCAFFOLD_CPP_PROJECT };
static const u32 g_create_template_flags[] = { 0, SCAFFOLD_STATIC_LIBRARY, 0, SCAFFOLD_WINDOWS_APP };
static const String g_create_formats[] = { STR("XML Solution File (.slnx)"), STR("Solution File (.sln)") };

// Add New Item's templates: empty files named like Visual Studio's (Source.cpp,
// Source1.cpp, ...; CodeFile1.cs, CodeFile2.cs, ...). Their labels are the
// dialog's choices, in the same order.
static const ItemNameTemplate g_cpp_items[] = {
    { STR("Source"), STR(".cpp"), 0 },
    { STR("Header"), STR(".h"), 0 },
};
static const String g_cpp_item_labels[] = { STR("C++ File (.cpp)"), STR("Header File (.h)") };
static const ItemNameTemplate g_csharp_items[] = {
    { STR("CodeFile"), STR(".cs"), 1 },
};
static const String g_csharp_item_labels[] = { STR("Code File (.cs)") };

static const ItemNameTemplate* app_item_templates(u32 kind, u32* count) {
    *count = kind == SCAFFOLD_CSHARP_PROJECT ? ARRAY_COUNT(g_csharp_items) : ARRAY_COUNT(g_cpp_items);
    // At most as many as App::item_defaults holds.
    *count = MIN(*count, (u32)ARRAY_COUNT(g_app.item_defaults));
    return kind == SCAFFOLD_CSHARP_PROJECT ? g_csharp_items : g_cpp_items;
}

// Where a new solution goes: where the last one went, else Visual Studio's
// %USERPROFILE%\source\repos.
static String app_create_default_location(Arena* arena) {
    if (g_app.create_location[0]) return str_cstr(g_app.create_location);
    wchar_t profile[1024];
    DWORD length = GetEnvironmentVariableW(L"USERPROFILE", profile, ARRAY_COUNT(profile));
    if (length == 0 || length + 16 >= ARRAY_COUNT(profile)) return str_make("", 0);
    swprintf(profile + length, ARRAY_COUNT(profile) - length, L"\\source\\repos");
    return app_to_utf8(arena, profile);
}

// The project of the loaded solution named `name` (ignoring case), or INVALID_INDEX.
static u32 app_find_project(String name) {
    Workspace* ws = &g_app.workspace;
    for (u32 i = 0; i < ws->sol.project_count; ++i) {
        if (str_eq_nocase(ws->sol.projects[i].name, name)) return i;
    }
    return INVALID_INDEX;
}

// Shows the dialog for a blank solution (SCAFFOLD_SOLUTION) or a project
// added to the loaded solution (any other kind).
static void app_show_create(u32 kind) {
    Workspace* ws = &g_app.workspace;
    b32 solution = kind == SCAFFOLD_SOLUTION;
    if (g_app.create.open || (!solution && !workspace_ready(ws))) return;
    app_close_finder();
    ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
    if (solution) {
        ui_create_dialog_open(&g_app.create, STR("Solution1"), app_create_default_location(&g_app.ui_memory.temp), 0);
    } else {
        // Project1, or the first ProjectN the solution does not have yet.
        char name[32] = "Project1";
        for (u32 n = 2; n <= ws->sol.project_count + 1 && app_find_project(str_cstr(name)) != INVALID_INDEX; ++n) {
            snprintf(name, sizeof(name), "Project%u", n);
        }
        ui_create_dialog_open(&g_app.create, str_cstr(name), ws->sol.dir, g_app.create_template);
    }
    arena_restore(mark);
    g_app.create_kind = solution ? (u32)SCAFFOLD_SOLUTION : (u32)SCAFFOLD_CPP_PROJECT;
    app_dirty();
}

// Asks the item name finder for the default names in the folder the
// dialog's location names, unless it was asked for that folder already.
static void app_item_names_post(void) {
    String folder = str_trim(ui_text_field_string(&g_app.create.location));
    if (!g_app.item_names_ready || str_cstr(g_app.item_folder) == folder || folder.len >= sizeof(g_app.item_folder)) {
        return;
    }
    memcpy(g_app.item_folder, folder.data, folder.len);
    g_app.item_folder[folder.len] = 0;
    u32 count = 0;
    const ItemNameTemplate* templates = app_item_templates(g_app.item_kind, &count);
    g_app.item_request = item_name_finder_post(&g_app.item_names, folder, templates, count);
}

// Takes the finder's answer: the default names change, and so does the name
// shown unless it was typed.
static void app_item_names_poll(void) {
    if (!g_app.item_request || !g_app.create.open || g_app.create_kind != SCAFFOLD_ITEM) return;
    char names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    u32 count = 0;
    app_item_templates(g_app.item_kind, &count);
    if (!item_name_finder_answer(&g_app.item_names, g_app.item_request, names, count)) return;
    g_app.item_request = 0;
    u32 shown = g_app.item_choice < count ? g_app.item_choice : 0;
    b32 untouched = str_eq_nocase(ui_text_field_string(&g_app.create.name), str_cstr(g_app.item_defaults[shown]));
    for (u32 t = 0; t < count; ++t) {
        if (names[t][0]) memcpy(g_app.item_defaults[t], names[t], sizeof(names[t]));
    }
    if (untouched) ui_text_field_set(&g_app.create.name, str_cstr(g_app.item_defaults[shown]));
    app_dirty();
}

// Runs on the item name finder's thread when it has an answer.
static void app_item_names_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_ITEM_NAMES, 0, 0);
}

// The project Add New Item adds to: the one holding the Solution Explorer's
// selection, else the startup project. INVALID_INDEX when there is none.
static u32 app_item_target_project(void) {
    Workspace* ws = &g_app.workspace;
    u32 node = g_app.explorers[g_app.explorer_view].selected_node;
    // Up the selection's parents (as deep as the tree, not as big as it).
    for (u32 depth = 0; node < ws->tree.count && depth < 256; ++depth) {
        const TreeNode* n = &ws->tree.nodes[node];
        if (n->kind == NODE_PROJECT) return n->ref < ws->sol.project_count ? n->ref : INVALID_INDEX;
        if (n->parent == node) break;
        node = n->parent;
    }
    u32 startup = g_app.build_selection.project;
    return startup < ws->sol.project_count ? startup : INVALID_INDEX;
}

// Shows Add New Item for the project holding the selection: an empty file
// with a name the project does not have yet.
static void app_show_add_item(void) {
    Workspace* ws = &g_app.workspace;
    if (g_app.create.open || !workspace_ready(ws)) return;
    u32 project = app_item_target_project();
    if (project == INVALID_INDEX) {
        app_show_error("Unable to add a file:\n", STR("Select a project in the Solution Explorer."));
        return;
    }
    const Project* p = &ws->sol.projects[project];
    u32 kind = p->kind == PROJECT_KIND_CPP ? (u32)SCAFFOLD_CPP_PROJECT
               : p->kind == PROJECT_KIND_CSHARP ? (u32)SCAFFOLD_CSHARP_PROJECT
                                                : (u32)SCAFFOLD_NONE;
    if (kind == SCAFFOLD_NONE || !(p->flags & PROJECT_FLAG_LOADED)) {
        app_show_error("Unable to add a file:\n", STR("New files can only be added to loaded C++ and C# projects."));
        return;
    }
    app_close_finder();
    // The dialog opens at once with the first names (Source.cpp,
    // CodeFile1.cs); the item name finder looks at the disk for the ones
    // that are free and they replace these when it answers.
    g_app.create_kind = SCAFFOLD_ITEM;
    g_app.item_project = project;
    g_app.item_kind = kind;
    g_app.item_choice = 0;
    u32 count = 0;
    const ItemNameTemplate* templates = app_item_templates(kind, &count);
    for (u32 t = 0; t < count; ++t) {
        snprintf(g_app.item_defaults[t], sizeof(g_app.item_defaults[t]), "%.*s%s%.*s", (int)templates[t].stem.len,
                 templates[t].stem.data, templates[t].numbered ? "1" : "", (int)templates[t].extension.len,
                 templates[t].extension.data);
    }
    ui_create_dialog_open(&g_app.create, str_cstr(g_app.item_defaults[0]), p->dir, 0);
    g_app.item_folder[0] = 0;
    g_app.item_request = 0;
    app_item_names_post();
    app_dirty();
}

// Add New Item's frame: draws the dialog; when Create is chosen with usable
// fields, closes it and returns the command that creates the file.
static u32 app_add_item_frame(Ui* ui) {
    Workspace* ws = &g_app.workspace;
    UiCreateDialog* d = &g_app.create;
    if (!workspace_ready(ws) || g_app.item_project >= ws->sol.project_count) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    const Project* p = &ws->sol.projects[g_app.item_project];
    app_item_names_poll();
    u32 count = 0;
    const ItemNameTemplate* templates = app_item_templates(g_app.item_kind, &count);
    if (d->choice >= count) d->choice = 0;
    const ItemNameTemplate* chosen = &templates[d->choice];
    String name = str_trim(ui_text_field_string(&d->name));
    String location = str_trim(ui_text_field_string(&d->location));
    const char* error = scaffold_check_name(name);
    if (!error) error = scaffold_check_location(location);
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String path = str_make("", 0);
    if (!error) {
        String file = scaffold_item_name(temp, name, chosen->extension);
        path = file.len ? path_join_normalize(temp, location, file, PATH_SEP) : file;
        if (!path.len || path.len >= WORKSPACE_PATH_CAPACITY) error = "The location is too long.";
    }
    char detail[1024];
    int detail_length = 0;
    if (!error) {
        String project_file = path_file_name(p->abs_path);
        detail_length = snprintf(detail, sizeof(detail), "Creates %.*s and adds it to %.*s", (int)MIN(path.len, 700u),
                                 path.data, (int)MIN(project_file.len, 200u), project_file.data);
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Add New Item");
    text.choice_label = STR("Template");
    text.choices = g_app.item_kind == SCAFFOLD_CSHARP_PROJECT ? g_csharp_item_labels : g_cpp_item_labels;
    text.choice_count = count;
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    u32 command = 0;
    u32 action = ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text);
    if (action == UI_CREATE_OK) {
        // A file the disk or the project has is refused when creating, on
        // the loader thread (the project can be too big to scan here).
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            String sol_path = str_cstr(ws->path);
            memcpy(g_app.create_solution, sol_path.data, sol_path.len);
            g_app.create_solution[sol_path.len] = 0;
            u32 project_length = MIN(p->abs_path.len, (u32)WORKSPACE_PATH_CAPACITY - 1);
            memcpy(g_app.create_project, p->abs_path.data, project_length);
            g_app.create_project[project_length] = 0;
            memcpy(g_app.create_item, path.data, path.len);
            g_app.create_item[path.len] = 0;
            g_app.create_request = SCAFFOLD_ITEM;
            ui_create_dialog_close(ui, d);
            command = APP_CMD_CREATE_RUN;
        }
    } else if (action == UI_CREATE_NONE && d->choice != g_app.item_choice && d->choice < count) {
        // Another template: its default name replaces the old one's, and a
        // typed name keeps its stem with the new extension.
        const ItemNameTemplate* old = &templates[g_app.item_choice < count ? g_app.item_choice : 0];
        String typed = ui_text_field_string(&d->name);
        String replaced = str_make("", 0);
        if (str_eq_nocase(typed, str_cstr(g_app.item_defaults[g_app.item_choice % ARRAY_COUNT(g_app.item_defaults)]))) {
            replaced = str_cstr(g_app.item_defaults[d->choice % ARRAY_COUNT(g_app.item_defaults)]);
        } else if (typed.len > old->extension.len && str_ends_with_nocase(typed, old->extension)) {
            replaced = str_concat(temp, str_prefix(typed, typed.len - old->extension.len), chosen->extension);
        }
        if (replaced.len) ui_text_field_set(&d->name, replaced);
        g_app.item_choice = d->choice;
        app_dirty();
    }
    // A new location asks for the names free there; the newest request
    // replaces the one in flight.
    if (d->open) app_item_names_post();
    arena_restore(mark);
    return command;
}

// Add Reference's choices, in the order of the ScaffoldKind they stand for.
static const String g_reference_kinds[] = { STR("NuGet Package"), STR("Assembly File (.dll)") };

// Whether the project at `project_index` can be referenced from a C++ project:
// a loaded C++ project (.vcxproj).
static b32 app_cpp_referenceable(u32 project_index) {
    const Solution* sol = &g_app.workspace.sol;
    if (project_index >= sol->project_count) return 0;
    const Project* p = &sol->projects[project_index];
    return p->kind == PROJECT_KIND_CPP && (p->flags & PROJECT_FLAG_LOADED) &&
           str_eq_nocase(path_extension(p->abs_path), STR(".vcxproj"));
}

// The project Add Reference suggests for the C++ project `owner`: the first
// static library it can reference, else the first other C++ project, in
// solution order; INVALID_INDEX when there is none.
static u32 app_default_project_reference(u32 owner) {
    const Solution* sol = &g_app.workspace.sol;
    u32 any = INVALID_INDEX;
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (i == owner || !app_cpp_referenceable(i)) continue;
        const Project* p = &sol->projects[i];
        for (u32 k = 0; k < p->property_count; ++k) {
            u32 index = p->first_property + k;
            if (index >= sol->property_count) break;
            const ProjectProperty* prop = &sol->properties[index];
            if (prop->name == STR("ConfigurationType") && str_eq_nocase(prop->value, STR("StaticLibrary"))) return i;
        }
        if (any == INVALID_INDEX) any = i;
    }
    return any;
}

// Shows Add Reference for the project holding the selection. A C# project
// gets a NuGet package (by its id, at a version or the latest) or an
// assembly file; a C++ project gets another C++ project of the solution,
// named in the dialog.
static void app_show_add_reference(void) {
    Workspace* ws = &g_app.workspace;
    if (g_app.create.open || !workspace_ready(ws)) return;
    u32 project = app_item_target_project();
    if (project == INVALID_INDEX) {
        app_show_error("Unable to add a reference:\n", STR("Select a project in the Solution Explorer."));
        return;
    }
    const Project* p = &ws->sol.projects[project];
    b32 cpp = app_cpp_referenceable(project);
    if (!cpp && (p->kind != PROJECT_KIND_CSHARP || !(p->flags & PROJECT_FLAG_LOADED))) {
        app_show_error("Unable to add a reference:\n",
                       STR("References can only be added to loaded C# and C++ projects."));
        return;
    }
    app_close_finder();
    g_app.create_kind = cpp ? (u32)SCAFFOLD_PROJECT_REFERENCE : (u32)SCAFFOLD_PACKAGE_REFERENCE;
    g_app.reference_project = project;
    u32 suggested = cpp ? app_default_project_reference(project) : INVALID_INDEX;
    ui_create_dialog_open(&g_app.create, suggested != INVALID_INDEX ? ws->sol.projects[suggested].name : STR(""),
                          STR(""), 0);
    app_dirty();
}

// Add Reference's frame for a C++ project: draws the dialog; when Add is
// chosen with the name of a C++ project the solution has (not the project
// itself), closes it and returns the command that adds the reference. A
// reference the project has, or one that would make a cycle, is refused on
// the loader thread, which reads the project files.
static u32 app_add_project_reference_frame(Ui* ui) {
    Workspace* ws = &g_app.workspace;
    UiCreateDialog* d = &g_app.create;
    if (!workspace_ready(ws) || g_app.reference_project >= ws->sol.project_count) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    u32 owner = g_app.reference_project;
    const Project* p = &ws->sol.projects[owner];
    String name = str_trim(ui_text_field_string(&d->name));
    // What Add makes; the name is looked up only when Add is chosen.
    char detail[1024];
    int detail_length = 0;
    if (name.len) {
        String project_file = path_file_name(p->abs_path);
        detail_length = snprintf(detail, sizeof(detail), "Adds a reference to %.*s to %.*s (it builds first and its "
                                 ".lib is linked)", (int)MIN(name.len, 400u), name.data,
                                 (int)MIN(project_file.len, 200u), project_file.data);
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Add Reference");
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    text.name_label = STR("Project");
    text.name_hint = STR("A C++ project in the solution");
    text.no_location = 1;
    text.button = STR("Add");
    u32 command = 0;
    if (ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) == UI_CREATE_OK) {
        u32 target = name.len ? app_find_project(name) : INVALID_INDEX;
        const char* error = !name.len                        ? "Enter the name of a C++ project in the solution."
                            : target == INVALID_INDEX        ? "The solution has no project with this name."
                            : target == owner                ? "A project cannot reference itself."
                            : !app_cpp_referenceable(target) ? "A C++ project can only reference a loaded C++ project."
                            : ws->sol.projects[target].abs_path.len >= WORKSPACE_PATH_CAPACITY
                                ? "The path is too long."
                                : 0;
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            String sol_path = str_cstr(ws->path);
            String target_path = ws->sol.projects[target].abs_path;
            memcpy(g_app.create_solution, sol_path.data, sol_path.len);
            g_app.create_solution[sol_path.len] = 0;
            u32 project_length = MIN(p->abs_path.len, (u32)WORKSPACE_PATH_CAPACITY - 1);
            memcpy(g_app.create_project, p->abs_path.data, project_length);
            g_app.create_project[project_length] = 0;
            memcpy(g_app.create_item, target_path.data, target_path.len);
            g_app.create_item[target_path.len] = 0;
            g_app.create_version[0] = 0;
            g_app.create_request = SCAFFOLD_PROJECT_REFERENCE;
            ui_create_dialog_close(ui, d);
            command = APP_CMD_CREATE_RUN;
        }
    }
    return command;
}

// Add Reference's frame: draws the dialog; when Create is chosen with
// usable fields, closes it and returns the command that adds the reference.
static u32 app_add_reference_frame(Ui* ui) {
    Workspace* ws = &g_app.workspace;
    UiCreateDialog* d = &g_app.create;
    if (!workspace_ready(ws) || g_app.reference_project >= ws->sol.project_count) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    const Project* p = &ws->sol.projects[g_app.reference_project];
    b32 package = d->choice == 0;
    u32 kind = package ? (u32)SCAFFOLD_PACKAGE_REFERENCE : (u32)SCAFFOLD_ASSEMBLY_REFERENCE;
    String name = str_trim(ui_text_field_string(&d->name));
    String version = package ? str_trim(ui_text_field_string(&d->location)) : str_make("", 0);
    const char* error = package ? scaffold_check_package(name) : scaffold_check_assembly(name);
    if (!error && package) error = scaffold_check_package_version(version);
    if (!error && (name.len >= WORKSPACE_PATH_CAPACITY || version.len >= WORKSPACE_VERSION_CAPACITY)) {
        error = "The name is too long.";
    }
    char detail[1024];
    int detail_length = 0;
    if (!error) {
        String project_file = path_file_name(p->abs_path);
        String shown = package ? name : path_file_name(name);
        detail_length = snprintf(detail, sizeof(detail), "Adds %.*s%s%.*s%s to %.*s", (int)MIN(shown.len, 400u),
                                 shown.data, package ? " " : "", (int)MIN(version.len, 100u), version.data,
                                 package && !version.len ? "(latest version)" : "", (int)MIN(project_file.len, 200u),
                                 project_file.data);
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Add Reference");
    text.choice_label = STR("Type");
    text.choices = g_reference_kinds;
    text.choice_count = ARRAY_COUNT(g_reference_kinds);
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    text.name_label = package ? STR("Package") : STR("Path");
    text.location_label = STR("Version");
    text.location_hint = STR("Latest");
    text.no_location = !package;
    u32 command = 0;
    if (ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) == UI_CREATE_OK) {
        // A reference the project has is refused when adding, on the
        // loader thread, which reads the project file.
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            String sol_path = str_cstr(ws->path);
            memcpy(g_app.create_solution, sol_path.data, sol_path.len);
            g_app.create_solution[sol_path.len] = 0;
            u32 project_length = MIN(p->abs_path.len, (u32)WORKSPACE_PATH_CAPACITY - 1);
            memcpy(g_app.create_project, p->abs_path.data, project_length);
            g_app.create_project[project_length] = 0;
            memcpy(g_app.create_item, name.data, name.len);
            g_app.create_item[name.len] = 0;
            memcpy(g_app.create_version, version.data, version.len);
            g_app.create_version[version.len] = 0;
            g_app.create_request = kind;
            ui_create_dialog_close(ui, d);
            command = APP_CMD_CREATE_RUN;
        }
    }
    return command;
}

// Draws the dialog; when Create is chosen with usable fields, closes it and
// returns the command that creates.
static u32 app_create_frame(Ui* ui) {
    Workspace* ws = &g_app.workspace;
    UiCreateDialog* d = &g_app.create;
    b32 solution = g_app.create_kind == SCAFFOLD_SOLUTION;
    if (!solution && !workspace_ready(ws)) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    u32 template_index = d->choice < ARRAY_COUNT(g_create_templates) ? d->choice : 0;
    u32 kind = solution ? (u32)SCAFFOLD_SOLUTION : g_create_template_kinds[template_index];
    String name = str_trim(ui_text_field_string(&d->name));
    String location = str_trim(ui_text_field_string(&d->location));
    const char* error = scaffold_check_name(name);
    if (!error) error = scaffold_check_location(location);
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String path = str_make("", 0);
    if (!error) {
        location = path_join_normalize(temp, location, STR(""), PATH_SEP);
        path = scaffold_path(temp, location, name, kind, solution && d->choice == 0);
        if (!location.len || !path.len || path.len >= WORKSPACE_PATH_CAPACITY) error = "The location is too long.";
    }
    char detail[1024];
    int detail_length = 0;
    if (!error) {
        String sol_name = path_file_name(str_cstr(ws->path));
        detail_length = solution ? snprintf(detail, sizeof(detail), "Creates %.*s", (int)MIN(path.len, 900u), path.data)
                                 : snprintf(detail, sizeof(detail), "Creates %.*s and adds it to %.*s",
                                            (int)MIN(path.len, 700u), path.data, (int)MIN(sol_name.len, 200u),
                                            sol_name.data);
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = solution ? STR("New Blank Solution") : STR("Add New Project");
    text.choice_label = solution ? STR("Format") : STR("Template");
    text.choices = solution ? g_create_formats : g_create_templates;
    text.choice_count = solution ? ARRAY_COUNT(g_create_formats) : ARRAY_COUNT(g_create_templates);
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    // Like Visual Studio's Console App, a C# project starts with Program.cs.
    if (!solution) {
        text.option = STR("Add Program.cs (prints Hello, World! with a top-level statement)");
        text.option_disabled = kind != SCAFFOLD_CSHARP_PROJECT;
    }
    u32 command = 0;
    if (ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) == UI_CREATE_OK) {
        if (!error && !solution && app_find_project(name) != INVALID_INDEX) {
            error = "The solution already has a project with this name.";
        }
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            String sol_path = solution ? path : str_cstr(ws->path);
            String project = solution ? str_make("", 0) : path;
            memcpy(g_app.create_solution, sol_path.data, sol_path.len);
            g_app.create_solution[sol_path.len] = 0;
            memcpy(g_app.create_project, project.data, project.len);
            g_app.create_project[project.len] = 0;
            g_app.create_request = kind;
            g_app.create_flags = solution ? 0u : g_create_template_flags[template_index];
            if (kind == SCAFFOLD_CSHARP_PROJECT && d->option) g_app.create_flags |= SCAFFOLD_PROGRAM;
            if (solution) {
                snprintf(g_app.create_location, sizeof(g_app.create_location), "%.*s", (int)location.len, location.data);
            } else {
                g_app.create_template = d->choice;
            }
            ui_create_dialog_close(ui, d);
            // Creating closes the documents: it runs from the message loop,
            // after asking about unsaved changes.
            command = APP_CMD_CREATE_RUN;
        }
    }
    arena_restore(mark);
    return command;
}

// ---------------------------------------------------------------------------
// Clone Repository.

// The create dialog's kind while it asks what to clone.
#define APP_CREATE_CLONE ((u32)SCAFFOLD_KIND_COUNT)

static void app_set_text(char* dest, u32 capacity, String text) {
    u32 n = MIN(text.len, capacity - 1);
    memcpy(dest, text.data, n);
    dest[n] = 0;
}

// Git > Clone Repository: like Visual Studio's, it asks for the repository's
// URL and the path to clone into, which starts as the folder above the last
// clone (else %USERPROFILE%\source\repos) and follows the URL's name until
// it is edited.
static void app_show_clone(void) {
    if (g_app.create.open) return;
    app_close_finder();
    ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
    String base = str_cstr(g_app.clone_location);
    if (!base.len) {
        wchar_t profile[1024];
        DWORD length = GetEnvironmentVariableW(L"USERPROFILE", profile, ARRAY_COUNT(profile));
        if (length != 0 && length + 16 < ARRAY_COUNT(profile)) {
            swprintf(profile + length, ARRAY_COUNT(profile) - length, L"\\source\\repos");
            base = app_to_utf8(&g_app.ui_memory.temp, profile);
        }
    }
    app_set_text(g_app.clone_base, sizeof(g_app.clone_base), base);
    app_set_text(g_app.clone_auto, sizeof(g_app.clone_auto), base);
    g_app.clone_url[0] = 0;
    g_app.create_kind = APP_CREATE_CLONE;
    ui_create_dialog_open(&g_app.create, STR(""), str_cstr(g_app.clone_base), 0);
    arena_restore(mark);
    app_dirty();
}

// Clone Repository's frame: draws the dialog; when Clone is chosen with
// usable fields, closes it and posts the clone to the Git worker (which
// never makes the UI wait). Returns no command.
static u32 app_clone_frame(Ui* ui) {
    UiCreateDialog* d = &g_app.create;
    Arena* temp = &g_app.ui_memory.temp;
    ArenaMark mark = arena_mark(temp);
    String url = str_trim(ui_text_field_string(&d->name));
    // A new URL: the path follows it while it is the one filled in.
    if (url != str_cstr(g_app.clone_url)) {
        app_set_text(g_app.clone_url, sizeof(g_app.clone_url), url);
        if (ui_text_field_string(&d->location) == str_cstr(g_app.clone_auto)) {
            String base = str_cstr(g_app.clone_base);
            String name = git_clone_folder_name(url);
            String path = name.len && base.len ? path_join_normalize(temp, base, name, PATH_SEP) : base;
            if (path.len < sizeof(g_app.clone_auto)) {
                app_set_text(g_app.clone_auto, sizeof(g_app.clone_auto), path);
                ui_text_field_set(&d->location, path);
            }
        }
    }
    String location = str_trim(ui_text_field_string(&d->location));
    String target = location.len && path_is_absolute(location) ? path_join_normalize(temp, location, STR(""), PATH_SEP)
                                                                : location;
    const char* error = git_clone_check(url, target);
    char normalized[GIT_URL_CAPACITY];
    normalized[0] = 0;
    u32 normalized_len = error ? 0 : git_clone_url(url, normalized, sizeof(normalized));
    char detail[1024];
    int detail_length = 0;
    if (!error) {
        detail_length = snprintf(detail, sizeof(detail), "Clones %.*s into %.*s", (int)MIN(normalized_len, 400u),
                                 normalized, (int)MIN(target.len, 500u), target.data);
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Clone a Repository");
    text.name_label = STR("Repository location");
    text.name_hint = STR("https://github.com/owner/name, or owner/name");
    text.location_label = STR("Path");
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    text.option = STR("Open the folder when the clone is done");
    text.button = STR("Clone");
    if (ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) == UI_CREATE_OK) {
        if (!error && !g_app.git_ready) error = "Git cannot be used: its thread did not start.";
        if (!error && !git_worker_post_clone(&g_app.git, str_cstr(g_app.git_folder), url, target)) {
            error = "The URL or the path is too long.";
        }
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            // The next clone starts beside this one.
            app_set_text(g_app.clone_location, sizeof(g_app.clone_location), path_directory(target));
            g_app.clone_open = d->option;
            ui_create_dialog_close(ui, d);
            // Git's messages go to the Output panel; its progress to the status bar.
            app_show_output(0);
        }
    }
    arena_restore(mark);
    return 0;
}

// ---------------------------------------------------------------------------
// Create Git Repository.

// The create dialog's kind while it asks how to put the solution on GitHub.
#define APP_CREATE_PUBLISH ((u32)SCAFFOLD_KIND_COUNT + 1)

// Whether Git > Create Git Repository can be chosen: a solution (or folder)
// is open, and it is in no repository or one without an origin remote yet.
static b32 app_git_can_publish(void) {
    const GitState* git = &g_app.git_state;
    if (!g_app.git_ready || !g_app.git_folder[0]) return 0;
    return !git->found || str_make(git->push_remote, git->push_remote_len) != STR("origin");
}

// Git > Create Git Repository: like Visual Studio's, it asks for the GitHub
// account, the repository's name (the solution's), a description and
// whether it is private (it starts private, as in Visual Studio).
static void app_show_publish(void) {
    if (g_app.create.open) return;
    if (!app_git_can_publish()) {
        app_show_error(g_app.git_folder[0] ? "The repository already has a remote named origin: Git > Push publishes "
                                             "the branch to it."
                                           : "Open a solution first: its folder becomes the repository.",
                       STR(""));
        return;
    }
    app_close_finder();
    const GitReport* r = &g_app.git_report;
    g_app.publish_choice_count = 0;
    for (u32 i = 0; i < r->account_count && i < GIT_MAX_ACCOUNTS; ++i) {
        app_set_text(g_app.publish_accounts[i], GIT_NAME_CAPACITY, str_cstr(r->accounts[i]));
        g_app.publish_choices[g_app.publish_choice_count++] = str_cstr(g_app.publish_accounts[i]);
    }
    char name[GIT_PUBLISH_NAME_CAPACITY];
    Workspace* ws = &g_app.workspace;
    u32 name_len = workspace_ready(ws) ? git_publish_default_name(ws->sol.name, name, sizeof(name)) : 0u;
    g_app.create_kind = APP_CREATE_PUBLISH;
    ui_create_dialog_open(&g_app.create, str_make(name, name_len), STR(""), 0);
    app_dirty();
}

// Create Git Repository's frame: draws the dialog; when Create and Push is
// chosen with usable fields, closes it and posts the op to the Git worker,
// which does every step off the UI thread. Returns no command.
static u32 app_publish_frame(Ui* ui) {
    UiCreateDialog* d = &g_app.create;
    const GitState* git = &g_app.git_state;
    GitPublish p;
    memset(&p, 0, sizeof(p));
    p.is_private = d->option;
    String account = g_app.publish_choice_count ? g_app.publish_choices[MIN(d->choice, g_app.publish_choice_count - 1)]
                                                : str_make("", 0);
    String name = str_trim(ui_text_field_string(&d->name));
    String description = str_trim(ui_text_field_string(&d->location));
    const char* error = git_publish_fields_check(account, name, description);
    char arg[GIT_ARG_CAPACITY];
    arg[0] = 0;
    u32 arg_len = 0;
    if (!error) {
        p.account_len = MIN(account.len, (u32)sizeof(p.account) - 1);
        memcpy(p.account, account.data, p.account_len);
        p.name_len = MIN(name.len, (u32)sizeof(p.name) - 1);
        memcpy(p.name, name.data, p.name_len);
        p.description_len = MIN(description.len, (u32)sizeof(p.description) - 1);
        memcpy(p.description, description.data, p.description_len);
        arg_len = git_publish_format(&p, arg, sizeof(arg));
        if (!arg_len) error = "The repository's name or description cannot be sent to GitHub.";
    }
    if (!error) error = git_op_check(GIT_OP_PUBLISH, git, str_make(arg, arg_len));
    // What Create and Push does, step by step.
    char detail[1024];
    int detail_length = 0;
    if (!error) {
        const char* owner = account.len ? g_app.publish_choices[MIN(d->choice, g_app.publish_choice_count - 1)].data
                                        : "your GitHub account";
        const char* visibility = p.is_private ? "private" : "public";
        if (!git->found || !git->head_commit_len) {
            detail_length = snprintf(detail, sizeof(detail),
                                     "%s %.*s, commits its files with Visual Studio's .gitignore, makes the %s "
                                     "repository %s/%.*s on GitHub and pushes to it",
                                     git->found ? "Uses the repository in" : "Makes a Git repository in",
                                     (int)MIN(strlen(g_app.git_folder), (size_t)400), g_app.git_folder, visibility,
                                     owner, (int)name.len, name.data);
        } else {
            detail_length = snprintf(detail, sizeof(detail),
                                     "Makes the %s repository %s/%.*s on GitHub and pushes %s (what is committed) "
                                     "to it",
                                     visibility, owner, (int)name.len, name.data, git->head);
        }
    }
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Create a Git Repository");
    text.choice_label = STR("Account");
    text.choices = g_app.publish_choices;
    text.choice_count = g_app.publish_choice_count;
    text.detail = str_make(detail, (u32)MIN(MAX(detail_length, 0), (int)sizeof(detail) - 1));
    text.name_label = STR("Repository name");
    text.location_label = STR("Description");
    text.location_hint = STR("Optional");
    text.option = STR("Private repository");
    text.button = STR("Create and Push");
    if (ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) == UI_CREATE_OK) {
        if (!error && !g_app.git_ready) error = "Git cannot be used: its thread did not start.";
        if (!error && app_any_unsaved()) {
            error = "Save the open documents first (File > Save All): Git commits the files on disk.";
        }
        if (!error && !git_worker_post(&g_app.git, GIT_OP_PUBLISH, str_cstr(g_app.git_folder), str_make(arg, arg_len))) {
            error = "The request is too long.";
        }
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            ui_create_dialog_close(ui, d);
            // Git's messages go to the Output panel.
            app_show_output(0);
        }
    }
    return 0;
}

// A clone is done: its folder opens (asking about unsaved changes first),
// like Visual Studio's, which shows the folder after cloning.
static void app_open_cloned(String folder) {
    u32 n = app_to_wide(folder, g_app.wide, WORKSPACE_PATH_CAPACITY - 1);
    if (!n) return;
    if (g_app.wide[n - 1] != L'\\') {
        g_app.wide[n++] = L'\\';
        g_app.wide[n] = 0;
    }
    app_open_path(g_app.wide);
}

// Creates what the dialog asked for on the workspace's loader thread, then
// shows the solution.
static void app_create_run(void) {
    Workspace* ws = &g_app.workspace;
    u32 kind = g_app.create_request;
    g_app.create_request = SCAFFOLD_NONE;
    String solution = str_cstr(g_app.create_solution);
    String project = str_cstr(g_app.create_project);
    String item = str_cstr(g_app.create_item);
    // A project (or file) goes into the solution the dialog was shown for.
    if (kind != SCAFFOLD_SOLUTION && (!workspace_ready(ws) || strcmp(ws->path, g_app.create_solution) != 0)) return;
    if (kind == SCAFFOLD_SOLUTION) {
        app_session_leave();
        g_app.session_wanted = 1;
        if (g_app.watch_ready) watch_clear(&g_app.watch);
        g_app.watch_pending = 0;
        app_close_finder();
        finder_reset(&g_app.finder);
        app_close_all_documents();
        app_close_document(&g_app.welcome);
        app_reset_views();
        g_app.details_node = INVALID_INDEX;
    } else {
        // The solution that is open changes: the documents stay.
        app_prepare_reload();
    }
    u32 flags = kind == SCAFFOLD_CPP_PROJECT || kind == SCAFFOLD_CSHARP_PROJECT || kind == SCAFFOLD_SUBSYSTEM
                    ? g_app.create_flags
                : kind == SCAFFOLD_REMOVE_REFERENCE ? g_app.remove_kind
                                                    : 0u;
    if (!workspace_create(ws, kind, solution, project, item, flags, str_cstr(g_app.create_version))) {
        b32 adds = kind == SCAFFOLD_ITEM || kind == SCAFFOLD_PACKAGE_REFERENCE || kind == SCAFFOLD_ASSEMBLY_REFERENCE ||
                   kind == SCAFFOLD_PROJECT_REFERENCE ||
                   kind == SCAFFOLD_REMOVE_REFERENCE;
        app_show_error(app_create_failure(kind), kind == SCAFFOLD_SOLUTION ? solution : adds ? item : project);
    }
    app_dirty();
}

// Selects the project or file just added (its tree node, found by the
// loader) in the Solution Explorer; a file also opens, a project shows its
// details (like Visual Studio, which does not open the project file).
static void app_reveal_created(u32 node) {
    u32 view = g_app.explorer_view;
    Explorer* e = app_view_explorer(view);
    if (!e || node >= g_app.workspace.tree.count) return;
    AppExplorerView* v = &g_app.explorers[view];
    u32 row = explorer_reveal(e, node);
    v->tree.selected = row;
    v->tree.reveal = row;
    v->selected_node = node;
    if (g_app.workspace.tree.nodes[node].kind != NODE_PROJECT) {
        app_select_node(node);
        return;
    }
    g_app.selected_node = node;
    app_set_details(node, 0);
    app_show_document_panel(APP_PANEL_DETAILS);
}

// Selects the file or project just renamed in the Solution Explorer (found
// by the loader) and gives the view the keyboard back, without opening it.
static void app_reveal_renamed(u32 node) {
    u32 view = g_app.explorer_view;
    Explorer* e = app_view_explorer(view);
    if (!e || node >= g_app.workspace.tree.count) return;
    AppExplorerView* v = &g_app.explorers[view];
    u32 row = explorer_reveal(e, node);
    v->tree.selected = row;
    v->tree.reveal = row;
    v->selected_node = node;
    g_app.selected_node = node;
    if (dock_find(&g_app.dock, APP_PANEL_DETAILS, 0) != INVALID_INDEX) app_set_details(node, 0);
    ui_set_focus(&g_app.ui, app_explorer_id(view));
}

// The reference selected in the Solution Explorer when it can be removed (a
// package, assembly or project reference of a loaded C# project, or a
// project reference of a loaded C++ project), with its project in *project;
// else INVALID_INDEX.
static u32 app_selected_reference(u32* project) {
    Workspace* ws = &g_app.workspace;
    *project = INVALID_INDEX;
    if (!workspace_ready(ws)) return INVALID_INDEX;
    u32 node = g_app.explorers[g_app.explorer_view].selected_node;
    if (node >= ws->tree.count || ws->tree.nodes[node].kind != NODE_REFERENCE) return INVALID_INDEX;
    u32 reference = ws->tree.nodes[node].ref;
    if (reference >= ws->sol.reference_count) return INVALID_INDEX;
    u32 kind = ws->sol.references[reference].kind;
    if (kind != REFERENCE_PACKAGE && kind != REFERENCE_ASSEMBLY && kind != REFERENCE_PROJECT) return INVALID_INDEX;
    u32 p = app_item_target_project();
    if (p >= ws->sol.project_count) return INVALID_INDEX;
    const Project* owner = &ws->sol.projects[p];
    b32 removable = owner->kind == PROJECT_KIND_CSHARP || (owner->kind == PROJECT_KIND_CPP && kind == REFERENCE_PROJECT);
    if (!removable || !(owner->flags & PROJECT_FLAG_LOADED)) return INVALID_INDEX;
    if (reference < owner->first_reference || reference - owner->first_reference >= owner->reference_count) {
        return INVALID_INDEX;
    }
    *project = p;
    return reference;
}

// Removes the reference selected in the Solution Explorer from its project
// (on the loader thread, which then shows the solution again).
static void app_remove_reference(void) {
    Workspace* ws = &g_app.workspace;
    if (g_app.create.open || !workspace_ready(ws)) return;
    u32 project = INVALID_INDEX;
    u32 reference = app_selected_reference(&project);
    if (reference == INVALID_INDEX) {
        MessageBeep(MB_OK);
        return;
    }
    const ProjectReference* r = &ws->sol.references[reference];
    // A project reference is found by the path it was written with.
    String name = r->kind == REFERENCE_PROJECT ? r->detail : r->name;
    String sol_path = str_cstr(ws->path);
    String project_path = ws->sol.projects[project].abs_path;
    if (!name.len || name.len >= WORKSPACE_PATH_CAPACITY || project_path.len >= WORKSPACE_PATH_CAPACITY) {
        app_show_error("Unable to remove the reference:\n", name);
        return;
    }
    memcpy(g_app.create_solution, sol_path.data, sol_path.len);
    g_app.create_solution[sol_path.len] = 0;
    memcpy(g_app.create_project, project_path.data, project_path.len);
    g_app.create_project[project_path.len] = 0;
    memcpy(g_app.create_item, name.data, name.len);
    g_app.create_item[name.len] = 0;
    g_app.create_version[0] = 0;
    g_app.remove_kind = r->kind;
    g_app.create_request = SCAFFOLD_REMOVE_REFERENCE;
    app_create_run();
}

// ---------------------------------------------------------------------------
// The linker subsystem (Visual Studio's Properties > Linker > System >
// SubSystem): the Solution Explorer's context menu switches a C++ project
// between a console program (main) and a Windows program (wWinMain).

// The C++ project holding the Solution Explorer's selection (else the
// startup project) when its subsystem can be set: a loaded .vcxproj.
static u32 app_subsystem_project(void) {
    Workspace* ws = &g_app.workspace;
    if (!workspace_ready(ws) || ws->thread_running) return INVALID_INDEX;
    u32 project = app_item_target_project();
    if (project >= ws->sol.project_count) return INVALID_INDEX;
    const Project* p = &ws->sol.projects[project];
    if (p->kind != PROJECT_KIND_CPP || !(p->flags & PROJECT_FLAG_LOADED) ||
        !str_eq_nocase(path_extension(p->abs_path), STR(".vcxproj"))) {
        return INVALID_INDEX;
    }
    return project;
}

// Sets that project's subsystem on the loader thread (scaffold_set_subsystem
// edits the .vcxproj), which then shows the solution again.
static void app_set_subsystem(b32 windows) {
    Workspace* ws = &g_app.workspace;
    if (g_app.create.open) return;
    u32 project = app_subsystem_project();
    if (project == INVALID_INDEX) {
        MessageBeep(MB_OK);
        return;
    }
    String sol_path = str_cstr(ws->path);
    String project_path = ws->sol.projects[project].abs_path;
    if (sol_path.len >= WORKSPACE_PATH_CAPACITY || project_path.len >= WORKSPACE_PATH_CAPACITY) {
        app_show_error("Unable to change the subsystem:\n", project_path);
        return;
    }
    memcpy(g_app.create_solution, sol_path.data, sol_path.len);
    g_app.create_solution[sol_path.len] = 0;
    memcpy(g_app.create_project, project_path.data, project_path.len);
    g_app.create_project[project_path.len] = 0;
    g_app.create_item[0] = 0;
    g_app.create_version[0] = 0;
    g_app.create_flags = windows ? (u32)SCAFFOLD_WINDOWS_APP : 0u;
    g_app.create_request = SCAFFOLD_SUBSYSTEM;
    app_create_run();
}

// ---------------------------------------------------------------------------
// Rename in the Solution Explorer (F2, or the context menu's Rename): the
// name is edited in place over the node's row, like Visual Studio's. Enter
// or leaving the box renames, Escape cancels. The file (or project) is
// renamed on the loader thread, on disk and in the project and solution
// files that list it (scaffold_rename), and the solution is shown again; the
// tabs of a renamed file then follow it to its new path.

// Whether `node` can be renamed: a file of a loaded project (MSBuild, or an
// opened folder's), a solution item, or a loaded C++ or C# project. Sets
// *project to the project file the rename edits (the file itself for a
// project; empty when no project lists it) and *path to the file renamed.
static b32 app_renamable_node(u32 node, String* project, String* path) {
    Workspace* ws = &g_app.workspace;
    *project = str_make("", 0);
    *path = str_make("", 0);
    if (!workspace_ready(ws) || ws->thread_running || node >= ws->tree.count) return 0;
    const TreeNode* n = &ws->tree.nodes[node];
    if (n->kind == NODE_SOLUTION_FILE) {
        if (n->ref >= ws->sol.file_count) return 0;
        *path = ws->sol.files[n->ref].abs_path;
        return path->len != 0;
    }
    if (n->kind == NODE_PROJECT) {
        if (n->ref >= ws->sol.project_count) return 0;
        const Project* p = &ws->sol.projects[n->ref];
        if ((p->kind != PROJECT_KIND_CPP && p->kind != PROJECT_KIND_CSHARP) || !(p->flags & PROJECT_FLAG_LOADED)) {
            return 0;
        }
        *project = p->abs_path;
        *path = p->abs_path;
        return path->len != 0;
    }
    if (n->kind != NODE_FILE || n->ref >= ws->sol.item_count) return 0;
    const ProjectItem* item = &ws->sol.items[n->ref];
    if (item->flags & (ITEM_FLAG_FOLDER | ITEM_FLAG_REMOVED)) return 0;
    // The project above it (as deep as the tree, not as big as it).
    u32 owner = INVALID_INDEX;
    u32 at = n->parent;
    for (u32 depth = 0; at < ws->tree.count && depth < 256; ++depth) {
        const TreeNode* up = &ws->tree.nodes[at];
        if (up->kind == NODE_PROJECT) {
            owner = up->ref;
            break;
        }
        if (up->parent == at) break;
        at = up->parent;
    }
    if (owner >= ws->sol.project_count) return 0;
    const Project* p = &ws->sol.projects[owner];
    if (n->ref < p->first_item || n->ref - p->first_item >= p->item_count) return 0;
    switch (p->kind) {
    case PROJECT_KIND_CPP:
    case PROJECT_KIND_CSHARP:
    case PROJECT_KIND_VB:
    case PROJECT_KIND_FSHARP:
    case PROJECT_KIND_SHARED:
    case PROJECT_KIND_OTHER_MSBUILD:
        if (!(p->flags & PROJECT_FLAG_LOADED)) return 0;
        *project = p->abs_path;
        break;
    case PROJECT_KIND_FOLDER: break;   // only the file on disk
    default: return 0;
    }
    *path = item->abs_path;
    return path->len != 0;
}

static UiId app_file_rename_id(void) {
    return ui_id(&g_app.ui, STR("explorer rename field"));
}

static void app_close_file_rename(void) {
    if (!g_app.file_rename_open) return;
    g_app.file_rename_open = 0;
    if (ui_has_focus(&g_app.ui, app_file_rename_id())) {
        ui_set_focus(&g_app.ui, app_explorer_id(g_app.file_rename_view));
    }
    app_dirty();
}

// Starts renaming the node selected in the Solution Explorer.
static void app_open_file_rename(void) {
    Workspace* ws = &g_app.workspace;
    u32 view = g_app.explorer_view;
    if (view >= APP_EXPLORER_VIEWS || g_app.create.open) return;
    u32 node = g_app.explorers[view].selected_node;
    String project = str_make("", 0);
    String path = str_make("", 0);
    if (!app_renamable_node(node, &project, &path)) {
        MessageBeep(MB_OK);
        return;
    }
    // A project shows its name; a file its file name, with the part before
    // the extension selected, like Visual Studio.
    b32 is_project = ws->tree.nodes[node].kind == NODE_PROJECT;
    String name = is_project ? path_stem(path) : path_file_name(path);
    if (name.len >= sizeof(g_app.file_rename_text)) {
        MessageBeep(MB_OK);
        return;
    }
    ui_text_field_set(&g_app.file_rename_field, name);
    if (!is_project) {
        u32 dot = str_find_last_char(name, '.');
        if (dot != INVALID_INDEX && dot > 0) {
            g_app.file_rename_field.anchor = 0;
            g_app.file_rename_field.cursor = dot;
        }
    }
    // The row comes into view so the box can stand on it.
    Explorer* e = app_view_explorer(view);
    if (e) {
        u32 row = explorer_reveal(e, node);
        g_app.explorers[view].tree.selected = row;
        g_app.explorers[view].tree.reveal = row;
    }
    g_app.file_rename_open = 1;
    g_app.file_rename_view = view;
    g_app.file_rename_node = node;
    ui_set_focus(&g_app.ui, app_file_rename_id());
    app_dirty();
}

// Renames the node to the name typed (on the loader thread). A name that
// cannot be used says why and changes nothing.
static void app_commit_file_rename(void) {
    Workspace* ws = &g_app.workspace;
    u32 node = g_app.file_rename_node;
    app_close_file_rename();
    String project = str_make("", 0);
    String path = str_make("", 0);
    if (!app_renamable_node(node, &project, &path)) return;
    b32 is_project = ws->tree.nodes[node].kind == NODE_PROJECT;
    String typed = str_trim(ui_text_field_string(&g_app.file_rename_field));
    String extension = path_extension(path);
    // A project's name may be typed with its extension.
    if (is_project && str_ends_with_nocase(typed, extension) && typed.len > extension.len) {
        typed = str_prefix(typed, typed.len - extension.len);
    }
    String current = is_project ? path_stem(path) : path_file_name(path);
    if (typed == current) return;
    const char* why = is_project ? scaffold_check_name(typed) : scaffold_check_file_name(typed);
    if (why) {
        app_show_error("Unable to rename:\n", str_cstr(why));
        return;
    }
    String dir = path_directory(path);
    char new_path[APP_DOCUMENT_PATH];
    int n = snprintf(new_path, sizeof(new_path), "%.*s%c%.*s%.*s", (int)dir.len, dir.data, PATH_SEP,
                     (int)typed.len, typed.data, is_project ? (int)extension.len : 0, extension.data);
    if (n <= 0 || n >= (int)sizeof(new_path) || path.len >= sizeof(g_app.file_rename_old)) {
        app_show_error("Unable to rename:\n", str_cstr("The path is too long."));
        return;
    }
    String to = str_make(new_path, (u32)n);
    if (scaffold_check_file_name(path_file_name(to))) {
        app_show_error("Unable to rename:\n", str_cstr("The name is too long."));
        return;
    }
    memcpy(g_app.file_rename_old, path.data, path.len);
    g_app.file_rename_old[path.len] = 0;
    memcpy(g_app.file_rename_new, new_path, (u32)n + 1);
    // The paths are copied: the reload resets the solution they point into.
    String old_path = str_make(g_app.file_rename_old, path.len);
    String new_path_s = str_make(g_app.file_rename_new, (u32)n);
    char project_path[APP_DOCUMENT_PATH];
    if (project.len >= sizeof(project_path)) return;
    memcpy(project_path, project.data, project.len);
    project_path[project.len] = 0;
    String solution = str_cstr(ws->path);
    // What workspace_rename refuses is refused before the views are reset.
    if (!solution.len || solution.len >= WORKSPACE_PATH_CAPACITY || old_path.len >= WORKSPACE_PATH_CAPACITY ||
        new_path_s.len >= WORKSPACE_PATH_CAPACITY) {
        app_show_error("Unable to rename:\n", old_path);
        return;
    }
    app_prepare_reload();
    if (!workspace_rename(ws, solution, str_make(project_path, project.len), old_path, new_path_s)) {
        // The views were reset for a load: show the solution again as it is.
        workspace_reload(ws, 0);
        app_show_error("Unable to rename:\n", old_path);
        return;
    }
    g_app.file_rename_pending = 1;
    app_dirty();
}

// The edit box over the row of the node being renamed, in the view's tree
// area `r`. Leaving it renames; a node that scrolled out of the tree (or a
// tree that changed) ends it.
static void app_file_rename_field(Ui* ui, UiRect r, u32 view, Explorer* e) {
    const UiMetrics* m = &ui->m;
    AppExplorerView* v = &g_app.explorers[view];
    u32 node = g_app.file_rename_node;
    u32 row = node < g_app.workspace.tree.count ? explorer_row(e, node) : INVALID_INDEX;
    if (row == INVALID_INDEX || row >= e->row_count) {
        app_close_file_rename();
        return;
    }
    UiId field_id = app_file_rename_id();
    f32 row_h = m->row_height;
    f32 right = r.x1;
    if ((f32)e->row_count * row_h > ui_height(r)) right -= m->scrollbar_width;
    f32 top = r.y0 + (f32)row * row_h - floorf(v->tree.scroll);
    f32 x = r.x0 + m->padding * 0.5f + (f32)(e->depths[row] + 1) * m->indent + m->icon_size;
    UiRect box = ui_rect(MIN(x, right), top, right, top + row_h);
    if (box.y1 <= r.y0 || box.y0 >= r.y1 || ui_width(box) <= 0.0f) {
        app_close_file_rename();
        return;
    }
    ui_set_clip(ui, r);
    u32 result = ui_text_field(ui, field_id, box, &g_app.file_rename_field, STR(""));
    ui_reset_clip(ui);
    if (result & UI_TEXT_CANCELLED) {
        app_close_file_rename();
    } else if ((result & UI_TEXT_SUBMITTED) || !ui_has_focus(ui, field_id)) {
        app_commit_file_rename();
    }
}

// After a rename is done: the tabs showing the renamed file show it at its
// new path.
static void app_file_rename_done(b32 ok) {
    if (!g_app.file_rename_pending) return;
    g_app.file_rename_pending = 0;
    if (!ok) return;
    String old_path = str_cstr(g_app.file_rename_old);
    String new_path = str_cstr(g_app.file_rename_new);
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (!doc->used || doc->metadata[0] || !path_eq(str_cstr(doc->path), old_path)) continue;
        if (doc->live_text && g_app.search_ready) search_live_close(&g_app.search, str_cstr(doc->path));
        doc->live_text = 0;
        memcpy(doc->path, new_path.data, new_path.len + 1);
        doc->language = (u32)syntax_language_from_path(new_path);
        doc->icon = app_file_icon(new_path);
    }
    app_dirty();
}

// ---------------------------------------------------------------------------
// Delete in the Solution Explorer (Del, or the context menu's Delete), like
// Visual Studio: a file a project or the solution lists can be removed from
// it or deleted (moved to the Recycle Bin); a file a wildcard includes, or
// a file of an opened folder, can only be deleted; a project is removed from
// the solution and its files stay. A question says which first. The work
// runs on the loader thread (scaffold_delete) and the solution is shown
// again; the tabs of a deleted file close.

enum AppDeleteChoice {
    APP_DELETE_CANCEL = 0,
    APP_DELETE_REMOVE,    // from the project or solution only
    APP_DELETE_FILE,      // ... and to the Recycle Bin
};

// Whether `node` can be deleted (or removed): what app_renamable_node takes,
// and any loaded or unloaded project of a solution. *project and *path as
// there; *remove says whether a project or solution file lists it (so it
// can be removed without deleting it), *file whether it can be deleted.
static b32 app_deletable_node(u32 node, String* project, String* path, b32* remove, b32* file) {
    Workspace* ws = &g_app.workspace;
    *remove = 0;
    *file = 0;
    *project = str_make("", 0);
    *path = str_make("", 0);
    if (!workspace_ready(ws) || ws->thread_running || node >= ws->tree.count) return 0;
    const TreeNode* n = &ws->tree.nodes[node];
    b32 folder = solution_path_is_folder(str_cstr(ws->path));
    if (n->kind == NODE_PROJECT || n->kind == NODE_PROJECT_UNAVAILABLE) {
        if (folder || n->ref >= ws->sol.project_count) return 0;
        const Project* p = &ws->sol.projects[n->ref];
        if (p->kind == PROJECT_KIND_FOLDER || p->kind == PROJECT_KIND_CMAKE || !p->abs_path.len) return 0;
        *project = p->abs_path;
        *path = p->abs_path;
        *remove = 1;
        return 1;
    }
    if (!app_renamable_node(node, project, path)) return 0;
    *file = 1;
    if (n->kind == NODE_SOLUTION_FILE) {
        *remove = !folder;
    } else {
        const ProjectItem* item = &ws->sol.items[n->ref];
        *remove = project->len && !(item->flags & ITEM_FLAG_IMPLICIT);
    }
    return 1;
}

// Asks what to do with the node selected in the Solution Explorer.
static void app_ask_delete(void) {
    Workspace* ws = &g_app.workspace;
    u32 view = g_app.explorer_view;
    if (view >= APP_EXPLORER_VIEWS || g_app.create.open || g_app.delete_open) return;
    u32 node = g_app.explorers[view].selected_node;
    String project = str_make("", 0);
    String path = str_make("", 0);
    b32 remove = 0, file = 0;
    if (!app_deletable_node(node, &project, &path, &remove, &file) || path.len >= sizeof(g_app.delete_path) ||
        project.len >= sizeof(g_app.delete_project)) {
        MessageBeep(MB_OK);
        return;
    }
    memcpy(g_app.delete_path, path.data, path.len);
    g_app.delete_path[path.len] = 0;
    memcpy(g_app.delete_project, project.data, project.len);
    g_app.delete_project[project.len] = 0;
    const TreeNode* n = &ws->tree.nodes[node];
    String name = path_file_name(path);
    int w = (int)MIN(name.len, 300u);
    u32 count = 0;
    if (!file) {
        String label = n->label;
        snprintf(g_app.delete_text, sizeof(g_app.delete_text),
                 "'%.*s' will be removed from the solution. Its files stay on disk.", (int)MIN(label.len, 300u),
                 label.data);
        g_app.delete_choices[count++] = APP_DELETE_REMOVE;
    } else if (remove) {
        String owner = n->kind == NODE_SOLUTION_FILE ? STR("the solution") : path_file_name(project);
        snprintf(g_app.delete_text, sizeof(g_app.delete_text),
                 "Choose Remove to remove '%.*s' from '%.*s'.\nChoose Delete to move '%.*s' to the Recycle Bin.", w,
                 name.data, (int)MIN(owner.len, 300u), owner.data, w, name.data);
        g_app.delete_choices[count++] = APP_DELETE_REMOVE;
        g_app.delete_choices[count++] = APP_DELETE_FILE;
    } else {
        snprintf(g_app.delete_text, sizeof(g_app.delete_text), "'%.*s' will be moved to the Recycle Bin.", w,
                 name.data);
        g_app.delete_choices[count++] = APP_DELETE_FILE;
    }
    g_app.delete_choices[count++] = APP_DELETE_CANCEL;
    g_app.delete_choice_count = count;
    g_app.delete_open = 1;
    app_dirty();
}

// Removes or deletes what the question was about (on the loader thread).
static void app_delete_run(u32 choice) {
    Workspace* ws = &g_app.workspace;
    if (choice != APP_DELETE_REMOVE && choice != APP_DELETE_FILE) return;
    if (!workspace_ready(ws) || ws->thread_running) return;
    String path = str_cstr(g_app.delete_path);
    String project = str_cstr(g_app.delete_project);
    String solution = str_cstr(ws->path);
    u32 mode = choice == APP_DELETE_FILE ? (u32)SCAFFOLD_DELETE_FILE : (u32)SCAFFOLD_DELETE_REMOVE;
    if (!solution.len || solution.len >= WORKSPACE_PATH_CAPACITY || !path.len) {
        app_show_error("Unable to delete:\n", path);
        return;
    }
    // The question promised the Recycle Bin: without its helper nothing is
    // deleted.
    if (mode == SCAFFOLD_DELETE_FILE && !ws->recycle.len && !g_app.delete_for_good) {
        app_show_error("Unable to delete:\n", STR("The Recycle Bin cannot be reached, so nothing was deleted."));
        return;
    }
    app_prepare_reload();
    if (!workspace_delete(ws, solution, project, path, mode)) {
        workspace_reload(ws, 0);
        app_show_error("Unable to delete:\n", path);
        return;
    }
    g_app.delete_pending = 1;
    g_app.delete_mode = mode;
    app_dirty();
}

// After a delete is done: the tabs of a file that went close (unsaved
// changes too: the file is gone).
static void app_delete_done(b32 ok) {
    if (!g_app.delete_pending) return;
    g_app.delete_pending = 0;
    if (!ok || g_app.delete_mode != SCAFFOLD_DELETE_FILE) return;
    String path = str_cstr(g_app.delete_path);
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        if (doc->used && !doc->metadata[0] && path_eq(str_cstr(doc->path), path)) app_close_document(doc);
    }
    app_dirty();
}

static void app_execute(u32 command) {
    g_app.last_command = command;
    HWND hwnd = g_app.window.hwnd;
    Workspace* ws = &g_app.workspace;
    if (command > APP_CMD_CLOSE_WINDOW_BASE && command < APP_CMD_CLOSE_WINDOW_BASE + DOCK_MAX_WINDOWS) {
        app_close_window(command - APP_CMD_CLOSE_WINDOW_BASE);
        return;
    }
    if (command >= APP_CMD_GIT_BRANCH_BASE && command < APP_CMD_GIT_BRANCH_BASE + GIT_MAX_BRANCHES) {
        u32 index = command - APP_CMD_GIT_BRANCH_BASE;
        const GitState* git = &g_app.git_state;
        if (index < git->branch_count && !(git->branch_flags[index] & GIT_BRANCH_CURRENT)) {
            app_git_command(GIT_OP_SWITCH, git_branch_name(git, index));
        }
        return;
    }
    if (command >= APP_CMD_GIT_SIGN_OUT_BASE && command < APP_CMD_GIT_SIGN_OUT_BASE + GIT_MAX_ACCOUNTS) {
        u32 index = command - APP_CMD_GIT_SIGN_OUT_BASE;
        if (index < g_app.git_report.account_count) {
            app_git_command(GIT_OP_SIGN_OUT, str_cstr(g_app.git_report.accounts[index]));
        }
        return;
    }
    if (command >= APP_CMD_UPDATE_FREQUENCY_BASE && command < APP_CMD_UPDATE_FREQUENCY_BASE + UPDATE_FREQUENCY_COUNT) {
        char digit = (char)('0' + (command - APP_CMD_UPDATE_FREQUENCY_BASE));
        app_update_post(UPDATE_OP_FREQUENCY, str_make(&digit, 1));
        return;
    }
    if (command >= APP_CMD_RECENT_BASE && command < APP_CMD_RECENT_BASE + WORKSPACE_RECENT_CAPACITY) {
        u32 index = command - APP_CMD_RECENT_BASE;
        if (index < g_app.recent.count && app_check_unsaved(command, -1)) {
            // The list changes when the solution loads; open a copy.
            ArenaMark mark = arena_mark(&g_app.ui_memory.temp);
            String path = recent_get(&g_app.recent, index);
            char* copy = (char*)arena_push(&g_app.ui_memory.temp, (u64)path.len + 1, 1);
            if (copy) {
                memcpy(copy, path.data, path.len);
                copy[path.len] = 0;
                app_open_solution(str_make(copy, path.len));
            }
            arena_restore(mark);
        }
        g_app.unsaved_answered = 0;
        app_dirty();
        return;
    }
    switch (command) {
    case APP_CMD_OPEN_FOLDER:
        // Opening the folder chosen asks about unsaved changes first.
        app_folder_picker_show();
        break;
    case APP_CMD_OPEN_SOLUTION:
        if (!app_check_unsaved(command, -1)) break;
        if (app_file_dialog(L"Open Solution", L"Solution Files (*.sln;*.slnx)\0*.sln;*.slnx\0All Files (*.*)\0*.*\0",
                            g_app.wide)) {
            app_open_path(g_app.wide);
        }
        break;
    case APP_CMD_NEW_SOLUTION: app_show_create(SCAFFOLD_SOLUTION); break;
    case APP_CMD_ADD_PROJECT: app_show_create(SCAFFOLD_CPP_PROJECT); break;
    case APP_CMD_ADD_ITEM: app_show_add_item(); break;
    case APP_CMD_ADD_REFERENCE: app_show_add_reference(); break;
    case APP_CMD_CREATE_RUN:
        // Only a new solution closes the documents.
        if (g_app.create_request == SCAFFOLD_SOLUTION && !app_check_unsaved(command, -1)) break;
        if (g_app.create_request != SCAFFOLD_NONE) app_create_run();
        break;
    case APP_CMD_REMOVE_REFERENCE: app_remove_reference(); break;
    case APP_CMD_RENAME_SELECTED: app_open_file_rename(); break;
    case APP_CMD_DELETE_SELECTED: app_ask_delete(); break;
    case APP_CMD_DELETE_RUN: app_delete_run(g_app.delete_chosen); break;
    case APP_CMD_SUBSYSTEM_CONSOLE: app_set_subsystem(0); break;
    case APP_CMD_SUBSYSTEM_WINDOWS: app_set_subsystem(1); break;
    case APP_CMD_RELOAD_CHANGED: app_reload_changed(); break;
    case APP_CMD_GIT_FETCH: app_git_command(GIT_OP_FETCH, STR("")); break;
    case APP_CMD_GIT_PULL: app_git_command(GIT_OP_PULL, STR("")); break;
    case APP_CMD_GIT_PUSH: app_git_command(GIT_OP_PUSH, STR("")); break;
    case APP_CMD_GIT_SYNC: app_git_command(GIT_OP_SYNC, STR("")); break;
    case APP_CMD_GIT_REFRESH: app_git_command(GIT_OP_STATUS, STR("")); break;
    case APP_CMD_GIT_SIGN_IN: app_git_command(GIT_OP_SIGN_IN, STR("")); break;
    case APP_CMD_GIT_CLONE: app_show_clone(); break;
    case APP_CMD_GIT_CREATE: app_show_publish(); break;
    case APP_CMD_UPDATE_CHECK:
        g_app.update_check_asked = g_app.update_ready;
        g_app.update_check_ops = g_app.update_report.op_count;
        app_update_post(UPDATE_OP_CHECK, STR(""));
        break;
    case APP_CMD_UPDATE_SIGN_IN:
        if (!g_app.update_dialog.open) ui_update_dialog_open(&g_app.update_dialog);
        app_dirty();
        break;
    case APP_CMD_UPDATE_SIGN_OUT: app_update_post(UPDATE_OP_SIGN_OUT, STR("")); break;
    case APP_CMD_UPDATE_RESTART:
        // Unsaved changes are asked about first; the answer restarts again.
        // The new build opens the solution that is open now, and its tabs:
        // they are saved first.
        if (app_check_unsaved(command, -1)) {
            app_session_save(1);
            app_update_post(UPDATE_OP_RESTART, str_cstr(ws->path));
        }
        break;
    case APP_CMD_UPDATE_INSTALL: app_update_post(UPDATE_OP_INSTALL, STR("")); break;
    case APP_CMD_UPDATE_SHOW_MESSAGE: app_show_error("", str_cstr(g_app.update_report.message)); break;
    case APP_CMD_GIT_COMPARE: app_git_compare(); break;
    case APP_CMD_GIT_CHANGES: app_git_changes_open(); break;
    case APP_CMD_GIT_CANCEL:
        if (g_app.git_ready) git_worker_cancel(&g_app.git);
        break;
    case APP_CMD_OPEN_FILE:
        if (app_file_dialog(L"Open File", L"All Files (*.*)\0*.*\0", g_app.wide)) app_open_path(g_app.wide);
        break;
    case APP_CMD_RELOAD:
    case APP_CMD_REBUILD_INDEX:
        // The documents stay open, unsaved changes and all.
        if (ws->path[0]) {
            app_prepare_reload();
            workspace_reload(ws, command == APP_CMD_REBUILD_INDEX);
        }
        break;
    case APP_CMD_CLOSE_SOLUTION:
        if (!app_check_unsaved(command, -1)) break;
        app_session_leave();
        if (g_app.watch_ready) watch_clear(&g_app.watch);
        g_app.watch_pending = 0;
        app_close_finder();
        finder_reset(&g_app.finder);
        app_close_all_documents();
        workspace_close(ws);
        app_reset_views();
        g_app.details_node = INVALID_INDEX;
        app_show_welcome();
        app_git_follow_solution();
        break;
    case APP_CMD_CLOSE_TAB:
        app_request_close_panel(g_app.dock.active_document);
        break;
    case APP_CMD_NAVIGATE_BACKWARD: app_navigate_tabs(-1); break;
    case APP_CMD_NAVIGATE_FORWARD: app_navigate_tabs(1); break;
    case APP_CMD_NEXT_DOCUMENT: app_cycle_documents(1); break;
    case APP_CMD_PREVIOUS_DOCUMENT: app_cycle_documents(-1); break;
    case APP_CMD_SAVE:
        if (app_active_document()) app_save_document(app_active_document());
        break;
    case APP_CMD_SAVE_ALL: app_save_all(); break;
    case APP_CMD_UNDO:
    case APP_CMD_REDO:
    case APP_CMD_CUT:
    case APP_CMD_COPY:
    case APP_CMD_PASTE:
    case APP_CMD_DELETE:
    case APP_CMD_SELECT_ALL: app_edit(command); break;
    case APP_CMD_FIND: app_open_find(); break;
    case APP_CMD_LIST_MEMBERS:
    case APP_CMD_PARAMETER_INFO:
    case APP_CMD_COMPLETE_WORD:
    case APP_CMD_QUICK_ACTIONS: app_intellisense(command); break;
    case APP_CMD_FIND_NEXT: app_find_step(1); break;
    case APP_CMD_FIND_PREVIOUS: app_find_step(0); break;
    case APP_CMD_OPEN_PENDING:
        if (g_app.pending_path[0]) app_open_path(g_app.pending_path);
        g_app.pending_path[0] = 0;
        break;
    case APP_CMD_EXPAND_ALL:
    case APP_CMD_COLLAPSE_ALL: {
        u32 view = g_app.explorer_view;
        Explorer* e = app_view_explorer(view);
        if (!e) break;
        AppExplorerView* v = &g_app.explorers[view];
        if (command == APP_CMD_EXPAND_ALL) {
            explorer_expand_all(e);
        } else {
            explorer_collapse_all(e);
            if (explorer_row(e, v->selected_node) == INVALID_INDEX) v->selected_node = 0;
        }
        app_sync_tree_selection(view);
        v->tree.reveal = v->tree.selected;
        break;
    }
    case APP_CMD_TRACK_ACTIVE: {
        u32 view = g_app.explorer_view;
        if (view < APP_EXPLORER_VIEWS) app_set_track_active(view, !g_app.explorers[view].track);
        break;
    }
    case APP_CMD_OPEN_SELECTED: {
        u32 node = g_app.explorers[g_app.explorer_view].selected_node;
        if (workspace_ready(ws) && node != INVALID_INDEX) app_select_node(node);
        break;
    }
    case APP_CMD_RESET_LAYOUT:
        app_reset_layout();
        app_post_sync();
        break;
    case APP_CMD_SHOW_EXPLORER:
    case APP_CMD_NEW_EXPLORER: app_show_explorer(command == APP_CMD_NEW_EXPLORER); break;
    case APP_CMD_PANEL_CLOSE: app_request_close_panel(g_app.context_panel); break;
    case APP_CMD_PANEL_CLOSE_LEFT:
    case APP_CMD_PANEL_CLOSE_RIGHT:
        app_close_tabs_beside(g_app.context_panel, command == APP_CMD_PANEL_CLOSE_RIGHT, command);
        break;
    case APP_CMD_PANEL_AUTO_HIDE:
        if (dock_panel_used(&g_app.dock, g_app.context_panel)) dock_auto_hide(&g_app.dock, g_app.dock.panel_node[g_app.context_panel]);
        break;
    case APP_CMD_PANEL_DOCK: dock_restore(&g_app.dock, g_app.context_panel); break;
    case APP_CMD_PANEL_REVEAL_EXPLORER:
    case APP_CMD_PANEL_REVEAL_TERMINAL: {
        AppDocument* doc = app_file_panel_document(g_app.context_panel);
        if (doc) {
            app_reveal(command == APP_CMD_PANEL_REVEAL_EXPLORER ? REVEAL_EXPLORER : REVEAL_TERMINAL,
                       str_cstr(doc->path));
        }
        break;
    }
    case APP_CMD_REVEAL_EXPLORER:
    case APP_CMD_REVEAL_TERMINAL: {
        u32 node = g_app.explorers[g_app.explorer_view].selected_node;
        if (workspace_ready(ws) && node < ws->tree.count) {
            app_reveal(command == APP_CMD_REVEAL_EXPLORER ? REVEAL_EXPLORER : REVEAL_TERMINAL,
                       tree_node_path(&ws->tree, &ws->sol, node));
        }
        break;
    }
    case APP_CMD_PANEL_GROUP_RIGHT:
    case APP_CMD_PANEL_GROUP_BELOW: {
        u32 panel = g_app.context_panel;
        if (dock_panel_used(&g_app.dock, panel) && g_app.dock.panel_node[panel] != INVALID_INDEX) {
            dock_place(&g_app.dock, panel, g_app.dock.panel_node[panel],
                       command == APP_CMD_PANEL_GROUP_RIGHT ? DOCK_RIGHT : DOCK_BOTTOM, 0, 0.5f);
            app_focus_panel(panel);
        }
        break;
    }
    case APP_CMD_EXIT:
    case APP_CMD_CLOSE:
        if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        break;
    case APP_CMD_ZOOM_IN: app_zoom(g_app.code_points + 1.0f); break;
    case APP_CMD_ZOOM_OUT: app_zoom(g_app.code_points - 1.0f); break;
    case APP_CMD_ZOOM_RESET: app_zoom(10.0f); break;
    case APP_CMD_DARK_MODE: ui_set_theme(&g_app.ui, !g_app.ui.light); break;
    case APP_CMD_STATISTICS: app_toggle_statistics(); break;
    case APP_CMD_ABOUT: g_app.about_open = 1; break;
    case APP_CMD_OPEN_ANY_FILE: app_show_finder(SEARCH_FILES, 0); break;
    case APP_CMD_GOTO_SYMBOL: app_show_finder(SEARCH_SYMBOLS, 0); break;
    case APP_CMD_FIND_IN_FILES: app_show_finder(SEARCH_FIND_ALL, 0); break;
    case APP_CMD_FIND_REFERENCES:
    case APP_CMD_SHOW_FIND_RESULTS: app_show_references(0); break;
    case APP_CMD_FIND_REFERENCES_AT: {
        char word[SEARCH_MAX_QUERY + 1];
        app_close_finder();
        app_show_references(app_caret_word(word, sizeof(word)) ? word : 0);
        break;
    }
    case APP_CMD_RENAME: app_open_rename(); break;
    case APP_CMD_GO_TO_DEFINITION: app_go_to_definition(); break;
    case APP_CMD_TOGGLE_HEADER_SOURCE: app_toggle_header_source(); break;
    case APP_CMD_BUILD_START: app_build_run(BUILD_ACTION_RUN); break;
    case APP_CMD_BUILD_DEBUG: app_build_run(BUILD_ACTION_DEBUG); break;
    case APP_CMD_TOGGLE_BREAKPOINT: app_toggle_breakpoint(); break;
    case APP_CMD_BUILD: app_build_run(BUILD_ACTION_BUILD); break;
    case APP_CMD_BUILD_REBUILD: app_build_run(BUILD_ACTION_REBUILD); break;
    case APP_CMD_BUILD_CLEAN: app_build_run(BUILD_ACTION_CLEAN); break;
    case APP_CMD_BUILD_STOP: app_build_stop(); break;
    case APP_CMD_SHOW_OUTPUT: app_show_output(1); break;
    case APP_CMD_SHOW_ERROR_LIST: app_show_error_list(1); break;
    case APP_CMD_NEXT_ERROR: app_error_step(1); break;
    case APP_CMD_PREVIOUS_ERROR: app_error_step(-1); break;
    case APP_CMD_SHOW_TERMINAL: app_show_terminal(1); break;
    case APP_CMD_DEFENDER_EXCLUDE: app_defender_offer(0); break;
    case APP_CMD_DEFENDER_RUN:
        if (workspace_ready(ws)) app_defender_exclude();
        break;
    case APP_CMD_MINIMIZE: ShowWindow(hwnd, SW_MINIMIZE); break;
    case APP_CMD_MAXIMIZE: ShowWindow(hwnd, SW_MAXIMIZE); break;
    case APP_CMD_RESTORE: ShowWindow(hwnd, SW_RESTORE); break;
    default: break;
    }
    g_app.unsaved_answered = 0;
    app_dirty();
}

// Commands chosen while building a frame run after it, from the message loop,
// so they can show native dialogs or resize the window.
static void app_post_command(u32 command) {
    if (command && g_app.window.hwnd) PostMessageW(g_app.window.hwnd, APP_WM_COMMAND, command, 0);
}

// ---------------------------------------------------------------------------
// Frame.

static f32 app_round(f32 value) {
    return floorf(value + 0.5f);
}

static void app_panel_line(Ui* ui, UiRect* area, u32 color, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h), str_cstr(text), color, UI_ALIGN_LEFT);
}

static void app_panel_heading(Ui* ui, UiRect* area, const char* text) {
    f32 h = ceilf(ui->font[UI_FONT_UI].line_height);
    ui_cut_top(area, h * 0.5f);
    ui_text(ui, UI_FONT_UI, ui_cut_top(area, h * 1.3f), str_cstr(text), ui->colors.accent, UI_ALIGN_LEFT);
}

static void app_stats_panel(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->panel);
    ui_set_clip(ui, r);
    UiRect area = ui_shrink(r, ui->m.padding);
    const RendererInfo* info = renderer_info(g_app.renderer);
    const GlyphAtlasStats* glyphs = &g_app.atlas.stats;
    char line[256];
    app_panel_heading(ui, &area, "RENDERER");
    app_panel_line(ui, &area, c->text, info->software ? "Direct3D 11 (WARP software)" : "Direct3D 11 (hardware)");
    app_panel_line(ui, &area, c->text_dim, info->adapter);
    snprintf(line, sizeof(line), "Feature level %u_%u", info->feature_level >> 12, (info->feature_level >> 8) & 0xF);
    app_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "DPI %u (%u%%)", g_app.window.dpi, (u32)app_round(ui->m.scale * 100.0f));
    app_panel_line(ui, &area, c->text_dim, line);

    app_panel_heading(ui, &area, "LAST FRAME");
    snprintf(line, sizeof(line), "Build %.3f ms, submit %.3f ms", g_app.build_ms, g_app.submit_ms);
    app_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u quads", g_app.quads);
    app_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "Frame memory %.1f of %u KB", (f64)g_app.frame_bytes / 1024.0,
             (u32)(ui_memory_frame(&g_app.ui_memory)->capacity / 1024));
    app_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "%u frames drawn", g_app.window.frames);
    app_panel_line(ui, &area, c->text_dim, line);
    if (g_app.overflowed) app_panel_line(ui, &area, c->close_hover, "Draw list full: quads dropped");

    app_panel_heading(ui, &area, "GLYPH ATLAS");
    snprintf(line, sizeof(line), "%u x %u, 8-bit coverage", g_app.atlas.width, g_app.atlas.height);
    app_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u glyphs cached, %u rasterized", glyphs->glyphs, glyphs->rasterized);
    app_panel_line(ui, &area, c->text, line);
    snprintf(line, sizeof(line), "%u shelves evicted, %u failures", glyphs->evicted_shelves, glyphs->failures);
    app_panel_line(ui, &area, c->text_dim, line);
    snprintf(line, sizeof(line), "%u icons, image page %u x %u", g_app.icons.slot_count, g_app.atlas.image_width,
             g_app.atlas.image_height);
    app_panel_line(ui, &area, c->text_dim, line);

    app_panel_heading(ui, &area, "FONTS");
    app_panel_line(ui, &area, c->text, g_app.font_files[UI_FONT_UI]);
    snprintf(line, sizeof(line), "%s, %.0f pt", g_app.font_files[UI_FONT_CODE], (f64)g_app.code_points);
    app_panel_line(ui, &area, c->text, line);
    app_panel_line(ui, &area, c->text_dim,
                   g_app.font_loaded[UI_FONT_ICON] ? g_app.font_files[UI_FONT_ICON] : "(no symbol font)");
    ui_reset_clip(ui);
}

static const UiMenuItem g_document_context[] = {
    { STR("&Go To Definition"), STR("F12"), APP_CMD_GO_TO_DEFINITION, 0, 0, 0 },
    { STR("Find All &References"), STR("Alt+Shift+F"), APP_CMD_FIND_REFERENCES_AT, 0, 0, 0 },
    { STR("Rena&me..."), STR("Alt+Shift+R"), APP_CMD_RENAME, 0, 0, 0 },
    { STR("Toggle &Header/Source File"), STR("Alt+O"), APP_CMD_TOGGLE_HEADER_SOURCE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Undo"), STR("Ctrl+Z"), APP_CMD_UNDO, 0, 0, 0 },
    { STR("&Redo"), STR("Ctrl+Y"), APP_CMD_REDO, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Cu&t"), STR("Ctrl+X"), APP_CMD_CUT, 0, 0, 0 },
    { STR("&Copy"), STR("Ctrl+C"), APP_CMD_COPY, 0, 0, 0 },
    { STR("&Paste"), STR("Ctrl+V"), APP_CMD_PASTE, 0, 0, 0 },
    { STR("&Delete"), STR("Del"), APP_CMD_DELETE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Select &All"), STR("Ctrl+A"), APP_CMD_SELECT_ALL, 0, 0, 0 },
};

static_assert(UI_CODE_COLORS == SYNTAX_KIND_COUNT, "the editor palette needs a color per SyntaxKind");

// Syntax colors of a document drawn this frame (made again only when its
// text, the solution's declared names or the .NET colors changed).
static const AppKinds* app_classify(AppDocument* doc) {
    AppKinds* entry = 0;
    for (u32 i = 0; i < APP_KINDS_CACHE; ++i) {
        AppKinds* k = &g_app.kinds[i];
        if (k->document == doc) {
            entry = k;
            break;
        }
        if (!entry || k->used < entry->used) entry = k;
    }
    entry->used = ++g_app.kinds_clock;
    if (entry->document == doc && entry->version == doc->editor.version && entry->epoch == g_app.symbols_epoch) {
        return entry;
    }
    String text = editor_text(&doc->editor);
    syntax_classify_utf8(text.data, text.len, (SyntaxLanguage)doc->language, g_app.kinds_wide, g_app.kinds_scratch,
                         entry->kinds);
    b32 code = doc->language == SYNTAX_LANG_C || doc->language == SYNTAX_LANG_CSHARP;
    if (code && g_app.search_ready && workspace_ready(&g_app.workspace)) {
        symbol_colors_apply(&g_app.search, text.data, text.len, entry->kinds, doc->language == SYNTAX_LANG_CSHARP);
    }
    // C# colors the types of its assemblies once the worker read them.
    if (doc->language == SYNTAX_LANG_CSHARP && g_app.completion.worker) {
        completion_worker_want_dotnet(g_app.completion.worker);
        symbol_colors_apply_dotnet(g_app.dotnet_colors, text.data, text.len, entry->kinds);
    }
    // ... and its locals and parameters, as Visual Studio does.
    if (doc->language == SYNTAX_LANG_CSHARP) symbol_colors_apply_locals(text.data, text.len, entry->kinds);
    entry->document = doc;
    entry->version = doc->editor.version;
    entry->epoch = g_app.symbols_epoch;
    entry->length = text.len;
    return entry;
}

static f32 app_button(Ui* ui, UiRect* row, const char* label, UiId id, b32* clicked) {
    const UiColors* c = &ui->colors;
    f32 w = ui_text_width(ui, UI_FONT_UI, str_cstr(label)) + 2.0f * ui->m.padding;
    UiRect b = ui_cut_left(row, w);
    UiResponse resp = ui_interact(ui, id, b, 0);
    ui_fill(ui, b, resp.held ? c->pressed : resp.hovered ? c->hover : c->button);
    ui_text(ui, UI_FONT_UI, b, str_cstr(label), resp.held ? c->accent_text : c->text, UI_ALIGN_CENTER);
    *clicked = resp.clicked;
    return w;
}

static void app_dotnet_colors_notify(void* user) {
    (void)user;
    HWND hwnd = g_app.window.hwnd;
    if (hwnd) PostMessageW(hwnd, APP_WM_DOTNET_COLORS, 0, 0);
}

// Takes the worker's newest .NET colors: C# documents color again.
static void app_dotnet_colors_poll(void) {
    const DotnetColors* colors = g_app.completion.worker ? completion_worker_colors(g_app.completion.worker) : 0;
    if (!colors) return;
    g_app.dotnet_colors = colors;
    ++g_app.symbols_epoch;
    app_dirty();
}

// Tells completion about the document drawn next (the one with the focus
// uses it). Code gets symbol completion; other text the document's words.
static void app_completion_configure(AppDocument* doc) {
    UiCompletion* c = &g_app.completion;
    b32 editable = doc != &g_app.output && !app_read_only(doc);
    u32 lang = doc->language;
    c->enabled = editable && lang != SYNTAX_LANG_PLAIN && lang != SYNTAX_LANG_JSON && lang != SYNTAX_LANG_MARKUP;
    c->language = lang == SYNTAX_LANG_C ? SOURCE_C_FAMILY : lang == SYNTAX_LANG_CSHARP ? SOURCE_CSHARP : SOURCE_NONE;
    c->use_index = g_app.search_ready && workspace_ready(&g_app.workspace);
    c->file = c->use_index ? search_file_index(&g_app.search, str_cstr(doc->path)) : INVALID_INDEX;
    doc->view.completion = editable ? c : 0;
}

// Repaints while the completion worker still has results coming.
static void app_completion_timer(b32 waiting) {
    HWND hwnd = g_app.window.hwnd;
    if (waiting && !g_app.completion_timer && hwnd) {
        g_app.completion_timer = SetTimer(hwnd, APP_TIMER_COMPLETION, APP_COMPLETION_TIMER_MS, 0) != 0;
    } else if (!waiting && g_app.completion_timer) {
        KillTimer(hwnd, APP_TIMER_COMPLETION);
        g_app.completion_timer = 0;
    }
}

// What Alt+Enter offers at the active document's caret besides what the
// completion worker finds (Use Explicit Type). The view runs the one chosen
// (ui_completion_take_command).
static void app_quick_commands(b32 can_rename) {
    UiCompletion* c = &g_app.completion;
    c->quick_command_count = 0;
    if (can_rename) {
        c->quick_commands[c->quick_command_count].label = STR("Rename...");
        c->quick_commands[c->quick_command_count].command = APP_CMD_RENAME;
        ++c->quick_command_count;
    }
}

// Edit > IntelliSense.
static void app_intellisense(u32 command) {
    AppDocument* doc = app_active_document();
    if (!doc) return;
    app_completion_configure(doc);
    if (command == APP_CMD_LIST_MEMBERS) {
        ui_completion_list_members(&g_app.completion, &doc->editor);
    } else if (command == APP_CMD_COMPLETE_WORD) {
        ui_completion_complete_word(&g_app.completion, &doc->editor);
    } else if (command == APP_CMD_QUICK_ACTIONS) {
        app_quick_commands(app_can_rename());
        ui_completion_quick_actions(&g_app.completion, &doc->editor);
    } else {
        ui_completion_parameter_info(&g_app.completion, &doc->editor);
    }
    ui_set_focus(&g_app.ui, app_document_id(doc));
    app_dirty();
}

// The find bar over the active document.
static void app_find_bar(Ui* ui, UiRect r, AppDocument* doc) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    ui_fill(ui, r, c->panel);
    UiRect row = ui_shrink(r, m->padding * 0.5f);
    UiRect field = ui_cut_left(&row, MIN(floorf(320.0f * m->scale), ui_width(row) * 0.5f));
    u32 result = ui_text_field(ui, app_find_field_id(), field, &g_app.find_field, STR("Find"));
    b32 focused = ui_has_focus(ui, app_find_field_id());
    if (focused && ui_key(ui, UI_KEY_ENTER, UI_MOD_SHIFT)) app_find_step(0);
    else if (result & UI_TEXT_SUBMITTED) app_find_step(1);
    if (result & UI_TEXT_CANCELLED) {
        app_close_find();
        return;
    }
    String needle = ui_text_field_string(&g_app.find_field);
    if ((result & UI_TEXT_CHANGED) || g_app.find_document != doc || g_app.find_version != doc->editor.version) {
        g_app.find_count = editor_count_matches(&doc->editor, needle, 100000);
        g_app.find_document = doc;
        g_app.find_version = doc->editor.version;
    }
    ui_cut_left(&row, m->padding);
    b32 previous = 0, next = 0, close = 0;
    app_button(ui, &row, "Previous", ui_id(ui, STR("find previous")), &previous);
    ui_cut_left(&row, m->padding * 0.5f);
    app_button(ui, &row, "Next", ui_id(ui, STR("find next")), &next);
    ui_cut_left(&row, m->padding);
    UiRect close_rect = ui_cut_right(&row, ui_height(row));
    UiResponse close_resp = ui_interact(ui, ui_id(ui, STR("find close")), close_rect, 0);
    if (close_resp.hovered) ui_fill(ui, close_rect, c->hover);
    ui_icon(ui, close_rect, UI_ICON_CLOSE, c->text);
    close = close_resp.clicked;
    char status[64];
    int n = !needle.len ? 0
            : g_app.find_count == 0 ? snprintf(status, sizeof(status), "No results")
            : snprintf(status, sizeof(status), "%u match%s", g_app.find_count, g_app.find_count == 1 ? "" : "es");
    ui_text(ui, UI_FONT_UI, row, str_make(status, (u32)MAX(n, 0)), c->text_dim, UI_ALIGN_LEFT);
    if (previous) app_find_step(0);
    if (next) app_find_step(1);
    if (close) app_close_find();
}

static u32 app_document_view(Ui* ui, UiRect r, AppDocument* doc) {
    UiInput* input = &ui->vp->input;
    UiId id = app_document_id(doc);
    b32 read_only = app_read_only(doc);
    b32 active = doc == app_active_document();
    // Ctrl + wheel over the text zooms.
    if (input->wheel != 0.0f && (input->modifiers & UI_MOD_CTRL) && ui_mouse_over(ui, r)) {
        app_zoom(g_app.code_points + input->wheel);
        input->wheel = 0.0f;
    }
    // Find works on the active document.
    b32 find = g_app.find_open && active;
    if (g_app.rename_open && doc == g_app.rename_doc) {
        app_rename_bar(ui, ui_cut_top(&r, ui->m.button_height + ui->m.padding));
        find = 0;
    } else if (find) {
        app_find_bar(ui, ui_cut_top(&r, ui->m.button_height + ui->m.padding), doc);
    }
    // The build's output is plain text that changes while it streams in.
    const AppKinds* kinds = doc == &g_app.output ? 0 : app_classify(doc);
    doc->view.find = find ? ui_text_field_string(&g_app.find_field) : str_make("", 0);
    doc->view.read_only = read_only;
    // The Output panel always shows its scroll bar, as Visual Studio's does.
    doc->view.vertical_bar = doc == &g_app.output;
    app_completion_configure(doc);
    // Alt+Enter in the view reads what can be done at its caret.
    b32 can_rename = app_can_rename();
    if (ui_has_focus(ui, id) && active) app_quick_commands(can_rename);
    UiEditorResult result;
    ui_editor(ui, id, r, &doc->editor, &doc->view, kinds ? kinds->kinds : 0, kinds ? kinds->length : 0, &result);
    u32 quick = 0;
    if (ui_has_focus(ui, id)) {
        ui_completion_frame(&g_app.completion, ui, &doc->editor, &result);
        app_completion_timer(ui_completion_waiting(&g_app.completion));
        quick = ui_completion_take_command(&g_app.completion);
    } else if (g_app.completion.editor == &doc->editor) {
        ui_completion_close(&g_app.completion);
        app_completion_timer(0);
    }
    if (result.changed) app_dirty();
    if (result.double_clicked && doc == &g_app.output) app_output_open_line();
    if (result.context) ui_open_context_menu(ui, id, result.context_x, result.context_y, 0);
    if (ui_has_focus(ui, id) && ui_key(ui, UI_KEY_MENU, 0)) {
        ui_open_context_menu(ui, id, r.x0 + ui->m.padding * 4.0f, r.y0 + ui->m.padding * 4.0f, 1);
    }
    UiMenuItem items[ARRAY_COUNT(g_document_context)];
    memcpy(items, g_document_context, sizeof(items));
    char word[SEARCH_MAX_QUERY + 1];
    b32 has_word = app_caret_word(word, sizeof(word));
    if (!has_word || !app_can_go_to_definition(doc)) items[0].flags = UI_MENU_DISABLED;
    if (read_only || !workspace_ready(&g_app.workspace) || !has_word) items[1].flags = UI_MENU_DISABLED;
    if (!can_rename) items[2].flags = UI_MENU_DISABLED;
    if (read_only || !tree_counterpart_kind(str_cstr(doc->path))) items[3].flags = UI_MENU_DISABLED;
    if (read_only) {
        for (u32 i = 5; i < ARRAY_COUNT(items); ++i) {
            u32 command = items[i].command;
            if (command && command != APP_CMD_COPY && command != APP_CMD_SELECT_ALL) items[i].flags = UI_MENU_DISABLED;
        }
    }
    u32 menu = ui_context_menu(ui, id, items, ARRAY_COUNT(items));
    return quick ? quick : menu;
}

// "Name: value" lines of the selected node, names in one column.
static void app_details_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->background);
    UiRect area = ui_shrink(r, ui->m.padding);
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height * 1.25f);
    String text = str_make(g_app.details, g_app.details_length);
    u32 lines = g_app.details_error ? 2u : 0u;
    f32 name_w = 0.0f;
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        u32 colon = str_find(str_make(text.data + i, end - i), STR(": "), 0);
        if (colon != INVALID_INDEX) name_w = MAX(name_w, ui_text_width(ui, UI_FONT_UI, str_make(text.data + i, colon)));
        ++lines;
        i = end + 1;
    }
    name_w += ui->m.padding * 2.0f;
    f32 content = (f32)lines * line_h;
    ui_wheel_scroll(ui, r, 3.0f * line_h, content - ui_height(area), &g_app.details_scroll);
    ui_set_clip(ui, r);
    f32 y = area.y0 - floorf(g_app.details_scroll);
    for (u32 i = 0; i < text.len;) {
        u32 end = str_find_char(text, '\n', i);
        if (end == INVALID_INDEX) end = text.len;
        String line = str_make(text.data + i, end - i);
        u32 colon = str_find(line, STR(": "), 0);
        UiRect row = ui_rect(area.x0, y, area.x1, y + line_h);
        if (y + line_h > r.y0 && y < r.y1) {
            if (colon != INVALID_INDEX) {
                ui_text(ui, UI_FONT_UI, row, str_make(line.data, colon), c->text_dim, UI_ALIGN_LEFT);
                ui_text(ui, UI_FONT_UI, ui_rect(row.x0 + name_w, row.y0, row.x1, row.y1),
                        str_make(line.data + colon + 2, line.len - colon - 2), c->text, UI_ALIGN_LEFT);
            } else {
                ui_text(ui, UI_FONT_UI, row, line, c->text, UI_ALIGN_LEFT);
            }
        }
        y += line_h;
        i = end + 1;
    }
    if (g_app.details_error) {
        y += line_h;
        ui_text(ui, UI_FONT_UI, ui_rect(area.x0, y, area.x1, y + line_h), str_cstr(g_app.details_error), c->text_dim,
                UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);
}

static const UiMenuItem g_explorer_context[] = {
    { STR("&Open"), STR("Enter"), APP_CMD_OPEN_SELECTED, 0, 0, 0 },
    { STR("Add New &Project..."), STR(""), APP_CMD_ADD_PROJECT, 0, 0, 0 },
    { STR("Add New &Item..."), STR("Ctrl+Shift+A"), APP_CMD_ADD_ITEM, 0, 0, 0 },
    { STR("Add &Reference..."), STR(""), APP_CMD_ADD_REFERENCE, 0, 0, 0 },
    { STR("Re&move"), STR("Del"), APP_CMD_REMOVE_REFERENCE, 0, 0, 0 },
    { STR("&Delete"), STR("Del"), APP_CMD_DELETE_SELECTED, 0, 0, 0 },
    { STR("Re&name"), STR("F2"), APP_CMD_RENAME_SELECTED, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Set Subsystem to Conso&le (/SUBSYSTEM:CONSOLE)"), STR(""), APP_CMD_SUBSYSTEM_CONSOLE, 0, 0, 0 },
    { STR("Set Subsystem to &Windows (/SUBSYSTEM:WINDOWS)"), STR(""), APP_CMD_SUBSYSTEM_WINDOWS, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Expand All"), STR(""), APP_CMD_EXPAND_ALL, 0, 0, 0 },
    { STR("&Collapse All"), STR(""), APP_CMD_COLLAPSE_ALL, 0, 0, 0 },
    { STR("Track &Active Item"), STR(""), APP_CMD_TRACK_ACTIVE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("Open Containing Folder in File E&xplorer"), STR(""), APP_CMD_REVEAL_EXPLORER, 0, 0, 0 },
    { STR("Open Containing Folder in &Terminal"), STR(""), APP_CMD_REVEAL_TERMINAL, 0, 0, 0 },
};

// The strip above a Solution Explorer view's tree that holds its buttons.
static f32 app_explorer_bar_height(const UiMetrics* m) {
    return app_round(m->row_height + 0.25f * m->padding);
}

static UiId app_track_button_id(u32 view) {
    return ui_part_id(0x747261636B627574ull, view);
}

// The view's toolbar: Track Active Item, a toggle drawn pressed while on.
static void app_explorer_bar(Ui* ui, UiRect r, u32 view) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    AppExplorerView* v = &g_app.explorers[view];
    ui_fill(ui, ui_rect(r.x0, r.y1 - m->border, r.x1, r.y1), c->border);
    f32 inset = MAX(app_round(0.125f * m->padding), 1.0f);
    UiRect row = ui_rect(r.x0 + inset, r.y0 + inset, r.x1 - inset, r.y1 - m->border - inset);
    String label = STR("Track Active Item");
    f32 h = ui_height(row);
    f32 w = app_round(h + ui_text_width(ui, UI_FONT_UI, label) + m->padding);
    UiRect b = ui_cut_left(&row, MIN(w, ui_width(row)));
    if (ui_width(b) <= 0.0f || h <= 0.0f) return;
    UiResponse resp = ui_interact(ui, app_track_button_id(view), b, 0);
    if (resp.clicked) app_set_track_active(view, !v->track);
    if (resp.held) ui_fill(ui, b, c->pressed);
    else if (v->track) ui_fill(ui, b, resp.hovered ? c->hover : c->selection_inactive);
    else if (resp.hovered) ui_fill(ui, b, c->hover);
    if (v->track) ui_outline(ui, b, m->border, c->accent);
    ui_set_clip(ui, b);
    UiRect content = b;
    ui_icon(ui, ui_cut_left(&content, h), UI_ICON_SWITCH, v->track ? c->text : c->text_dim);
    ui_text(ui, UI_FONT_UI, content, label, v->track ? c->text : c->text_dim, UI_ALIGN_LEFT);
    ui_reset_clip(ui);
}

static u32 app_explorer(Ui* ui, UiRect r, u32 view) {
    const UiColors* c = &ui->colors;
    Workspace* ws = &g_app.workspace;
    ui_fill(ui, r, c->panel);
    app_explorer_bar(ui, ui_cut_top(&r, MIN(app_explorer_bar_height(&ui->m), ui_height(r))), view);
    Explorer* e = app_view_explorer(view);
    if (!e) {
        UiRect text = ui_shrink(r, ui->m.padding);
        text.y1 = text.y0 + ui->m.row_height;
        const char* message = ws->state == WORKSPACE_LOADING ? "Loading..."
                              : workspace_ready(ws)          ? "Not enough memory for another view"
                                                             : "No solution open";
        ui_text(ui, UI_FONT_UI, text, str_cstr(message), c->text_dim, UI_ALIGN_LEFT);
        return 0;
    }
    AppExplorerView* v = &g_app.explorers[view];
    UiId id = app_explorer_id(view);
    app_track_active(view);
    UiTreeResult result;
    ui_tree_view(ui, id, r, &v->tree, e->row_count, app_tree_row, e, &result);
    if (result.selected != INVALID_INDEX) {
        v->selected_node = e->rows[result.selected];
        g_app.explorer_view = view;
        app_select_node(v->selected_node);
    }
    if (result.toggled != INVALID_INDEX) {
        explorer_toggle(e, e->rows[result.toggled]);
        app_sync_tree_selection(view);
    }
    if (result.activated != INVALID_INDEX) {
        u32 node = e->rows[result.activated];
        if (ws->tree.nodes[node].child_count) {
            explorer_toggle(e, node);
            app_sync_tree_selection(view);
        } else {
            app_select_node(node);
        }
    }
    if (result.context != INVALID_INDEX) {
        g_app.explorer_view = view;
        ui_open_context_menu(ui, id, result.context_x, result.context_y, result.context_keyboard);
    }
    if (g_app.file_rename_open && g_app.file_rename_view == view) app_file_rename_field(ui, r, view, e);
    if (!ui_context_menu_open(ui, id)) {
        // Del removes the selected reference, or asks to remove or delete
        // the selected file or project, and F2 renames the selected file or
        // project, like Visual Studio's.
        if (ui_has_focus(ui, id) && ui_key(ui, UI_KEY_DELETE, 0)) {
            g_app.explorer_view = view;
            u32 reference_owner = INVALID_INDEX;
            return app_selected_reference(&reference_owner) != INVALID_INDEX ? APP_CMD_REMOVE_REFERENCE
                                                                             : APP_CMD_DELETE_SELECTED;
        }
        if (ui_has_focus(ui, id) && ui_key(ui, UI_KEY_F1 + 1, 0)) {
            g_app.explorer_view = view;
            return APP_CMD_RENAME_SELECTED;
        }
        return 0;
    }
    // Nodes without a file of their own (folders, references, ...) have no
    // containing folder to open; only references can be removed.
    UiMenuItem items[ARRAY_COUNT(g_explorer_context)];
    memcpy(items, g_explorer_context, sizeof(items));
    u32 node = v->selected_node;
    b32 no_path = node >= ws->tree.count || tree_node_path(&ws->tree, &ws->sol, node).len == 0;
    u32 owner = INVALID_INDEX;
    b32 removable = app_selected_reference(&owner) != INVALID_INDEX;
    String rename_project = str_make("", 0);
    String rename_path = str_make("", 0);
    b32 renamable = app_renamable_node(node, &rename_project, &rename_path);
    b32 delete_remove = 0, delete_file = 0;
    b32 deletable = app_deletable_node(node, &rename_project, &rename_path, &delete_remove, &delete_file);
    b32 subsystem = app_subsystem_project() != INVALID_INDEX;
    for (u32 i = 0; i < ARRAY_COUNT(items); ++i) {
        u32 command = items[i].command;
        if ((no_path && (command == APP_CMD_REVEAL_EXPLORER || command == APP_CMD_REVEAL_TERMINAL)) ||
            (!subsystem && (command == APP_CMD_SUBSYSTEM_CONSOLE || command == APP_CMD_SUBSYSTEM_WINDOWS)) ||
            (!removable && command == APP_CMD_REMOVE_REFERENCE) ||
            (!renamable && command == APP_CMD_RENAME_SELECTED) ||
            (!deletable && command == APP_CMD_DELETE_SELECTED)) {
            items[i].flags = UI_MENU_DISABLED;
        }
        if (command == APP_CMD_TRACK_ACTIVE && v->track) items[i].flags = UI_MENU_CHECKED;
    }
    return ui_context_menu(ui, id, items, ARRAY_COUNT(items));
}

// ---------------------------------------------------------------------------
// Compare with Remote: the files that differ between the working tree and
// the remote branch on the left, the chosen file's diff on the right.

static UiId app_git_diff_list_id(void) {
    return ui_id(&g_app.ui, STR("git diff list"));
}

static String app_git_diff_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    const GitDiffList* d = &g_app.git_diff;
    if (row >= d->file_count) return str_make("", 0);
    u32 flags = d->flags[row];
    int n;
    if (column == 0) {
        const char* status = (flags & GIT_DIFF_ADDED) ? "A" : (flags & GIT_DIFF_DELETED) ? "D"
                           : (flags & GIT_DIFF_RENAMED) ? "R" : "M";
        String path = git_diff_path(d, row);
        n = snprintf(buffer, capacity, "%s   %.*s", status, (int)MIN(path.len, 1000u), path.data);
    } else if (flags & GIT_DIFF_BINARY) {
        n = snprintf(buffer, capacity, "binary");
    } else {
        n = snprintf(buffer, capacity, "+%u -%u%s", d->adds[row], d->dels[row], (flags & GIT_DIFF_CUT) ? " (cut)" : "");
    }
    return str_make(buffer, (u32)MIN(MAX(n, 0), (int)capacity - 1));
}

static u32 app_git_diff_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    const GitDiffList* d = &g_app.git_diff;
    u32 command = 0;
    ui_fill(ui, r, c->background);
    // A panel restored with the layout compares once it shows.
    if (!g_app.git_diff_asked && g_app.git_state.found) command = APP_CMD_GIT_COMPARE;

    UiRect body = ui_shrink(r, m->padding * 0.5f);
    UiRect top = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    b32 refresh = 0;
    app_button(ui, &top, "Refresh", ui_id(ui, STR("git diff refresh")), &refresh);
    if (refresh) command = APP_CMD_GIT_COMPARE;
    ui_cut_left(&top, m->padding);
    char text[GIT_MESSAGE_CAPACITY + 160];
    int n;
    const GitReport* report = &g_app.git_report;
    u32 op = g_app.git_ready ? atomic_load_u32(&g_app.git.running_op) : (u32)GIT_OP_NONE;
    if (op == GIT_OP_DIFF) {
        n = snprintf(text, sizeof(text), "Comparing with the remote branch...");
    } else if (!g_app.git_state.found) {
        n = snprintf(text, sizeof(text), "The solution is not in a Git repository.");
    } else if (report->op == GIT_OP_DIFF && report->code != GIT_RESULT_OK && report->code != GIT_RESULT_NONE) {
        n = snprintf(text, sizeof(text), "%s", report->message);
    } else if (g_app.git_diff_version) {
        n = snprintf(text, sizeof(text), "Local files compared with %.*s: %u file%s, +%u -%u%s", (int)d->base_len, d->base,
                     d->file_count, d->file_count == 1 ? "" : "s", d->total_adds, d->total_dels,
                     d->truncated || d->dropped ? " (the diff is too large: the last files are not shown)" : "");
    } else {
        n = snprintf(text, sizeof(text), "Refresh compares the local files with the remote branch.");
    }
    ui_set_clip(ui, top);
    ui_text(ui, UI_FONT_UI, top, str_make(text, (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1)), c->text_dim, UI_ALIGN_LEFT);
    ui_reset_clip(ui);

    UiRect list = ui_cut_left(&body, floorf(ui_width(body) * 0.35f));
    ui_cut_left(&body, m->padding * 0.5f);
    static const UiListColumn columns[] = { { STR("File"), 75.0f }, { STR("Changes"), 25.0f } };
    UiListResult result;
    ui_list_view(ui, app_git_diff_list_id(), list, &g_app.git_diff_list, d->file_count, columns, ARRAY_COUNT(columns),
                 app_git_diff_cell, 0, 1, &result);
    if (result.selected != INVALID_INDEX) app_git_diff_show(result.selected);
    u32 doc_command = app_document_view(ui, body, &g_app.git_diff_doc);
    if (doc_command) command = doc_command;
    return command;
}

// ---------------------------------------------------------------------------
// Git Changes: a commit message and the commit button, the actions, then
// the files that differ from HEAD on the left and the chosen file's change
// on the right.

static UiId app_git_changes_list_id(void) {
    return ui_id(&g_app.ui, STR("git changes list"));
}

static UiId app_git_commit_field_id(void) {
    return ui_id(&g_app.ui, STR("git commit message"));
}

static String app_git_changes_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    (void)user;
    const GitDiffList* d = &g_app.git_changes;
    if (row >= d->file_count) return str_make("", 0);
    u32 flags = d->flags[row];
    int n;
    if (column == 0) {
        const char* status = (flags & GIT_DIFF_CONFLICT) ? "!" : (flags & GIT_DIFF_ADDED) ? "A"
                           : (flags & GIT_DIFF_DELETED) ? "D" : (flags & GIT_DIFF_RENAMED) ? "R" : "M";
        String path = git_diff_path(d, row);
        String orig = git_diff_orig_path(d, row);
        if (orig.len) {
            n = snprintf(buffer, capacity, "%s   %.*s   (from %.*s)", status, (int)MIN(path.len, 600u), path.data,
                         (int)MIN(orig.len, 400u), orig.data);
        } else {
            n = snprintf(buffer, capacity, "%s   %.*s", status, (int)MIN(path.len, 1000u), path.data);
        }
    } else if (column == 1) {
        const char* state = (flags & GIT_DIFF_CONFLICT) ? "Conflict"
                          : (flags & GIT_DIFF_STAGED) && (flags & GIT_DIFF_UNSTAGED) ? "Partly"
                          : (flags & GIT_DIFF_STAGED) ? "Staged"
                          : (flags & GIT_DIFF_UNTRACKED) ? "Untracked" : "";
        n = snprintf(buffer, capacity, "%s", state);
    } else if (flags & GIT_DIFF_BINARY) {
        n = snprintf(buffer, capacity, "binary");
    } else {
        n = snprintf(buffer, capacity, "+%u -%u%s", d->adds[row], d->dels[row], (flags & GIT_DIFF_CUT) ? " (cut)" : "");
    }
    return str_make(buffer, (u32)MIN(MAX(n, 0), (int)capacity - 1));
}

// A button of the Git Changes bar; a disabled one is drawn dim and takes no
// clicks. Returns whether it was clicked.
static b32 app_git_bar_button(Ui* ui, UiRect* row, const char* label, const char* key, b32 enabled) {
    b32 clicked = 0;
    if (enabled) {
        app_button(ui, row, label, ui_id(ui, str_cstr(key)), &clicked);
    } else {
        const UiColors* c = &ui->colors;
        UiRect b = ui_cut_left(row, ui_text_width(ui, UI_FONT_UI, str_cstr(label)) + 2.0f * ui->m.padding);
        ui_fill(ui, b, c->button);
        ui_text(ui, UI_FONT_UI, b, str_cstr(label), c->text_dim, UI_ALIGN_CENTER);
    }
    ui_cut_left(row, ui->m.padding * 0.5f);
    return clicked;
}

static u32 app_git_changes_view(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    const GitDiffList* d = &g_app.git_changes;
    const GitState* git = &g_app.git_state;
    u32 command = 0;
    ui_fill(ui, r, c->background);
    // A panel restored with the layout lists the changes once it shows.
    if (!g_app.git_changes_asked && git->found) command = APP_CMD_GIT_CHANGES;
    u32 op = g_app.git_ready ? atomic_load_u32(&g_app.git.running_op) : (u32)GIT_OP_NONE;
    // Commands wait until Git is idle (a newer one would replace a waiting one).
    b32 idle = g_app.git_ready && git->found && !git_worker_busy(&g_app.git);
    u32 selected = g_app.git_changes_list.selected < d->file_count ? g_app.git_changes_list.selected : INVALID_INDEX;
    u32 flags = selected != INVALID_INDEX ? d->flags[selected] : 0u;
    b32 staged = g_app.git_changes_staged != 0;

    UiRect body = ui_shrink(r, m->padding * 0.5f);
    // The commit message and the button that commits.
    UiRect top = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    const char* commit_label = staged ? "Commit Staged" : "Commit All";
    f32 commit_width = ui_text_width(ui, UI_FONT_UI, str_cstr(commit_label)) + 2.0f * m->padding;
    UiRect field = ui_cut_left(&top, MAX(ui_width(top) - commit_width - m->padding, 0.0f));
    ui_cut_left(&top, m->padding);
    UiId field_id = app_git_commit_field_id();
    u32 edit = ui_text_field(ui, field_id, field, &g_app.git_commit_field, STR("Message (Enter commits)"));
    b32 message = str_trim(ui_text_field_string(&g_app.git_commit_field)).len != 0;
    b32 can_commit = idle && message && d->file_count != 0;
    b32 commit = app_git_bar_button(ui, &top, commit_label, "git commit", can_commit);
    if (commit || ((edit & UI_TEXT_SUBMITTED) && can_commit)) app_git_commit();

    // The chosen file's actions, every file's, and how it went.
    UiRect bar = ui_cut_top(&body, m->button_height);
    ui_cut_top(&body, m->padding * 0.5f);
    b32 fully_staged = (flags & GIT_DIFF_STAGED) && !(flags & GIT_DIFF_UNSTAGED);
    b32 chosen = idle && selected != INVALID_INDEX;
    if (fully_staged) {
        if (app_git_bar_button(ui, &bar, "Unstage", "git unstage", chosen)) app_git_change(GIT_OP_UNSTAGE, selected);
    } else if (app_git_bar_button(ui, &bar, "Stage", "git stage", chosen)) {
        app_git_change(GIT_OP_STAGE, selected);
    }
    const char* undo_label = (flags & GIT_DIFF_UNTRACKED) ? "Delete..." : "Undo Changes...";
    if (app_git_bar_button(ui, &bar, undo_label, "git undo", chosen)) app_git_undo_ask(selected);
    ui_cut_left(&bar, m->padding);
    if (app_git_bar_button(ui, &bar, "Stage All", "git stage all", idle && d->file_count != 0)) {
        app_git_change(GIT_OP_STAGE, INVALID_INDEX);
    }
    if (app_git_bar_button(ui, &bar, "Unstage All", "git unstage all", idle && staged)) {
        app_git_change(GIT_OP_UNSTAGE, INVALID_INDEX);
    }
    if (app_git_bar_button(ui, &bar, "Refresh", "git changes refresh", g_app.git_ready && git->found)) {
        command = APP_CMD_GIT_CHANGES;
    }
    ui_cut_left(&bar, m->padding);
    char text[GIT_MESSAGE_CAPACITY + 160];
    int n;
    const GitReport* report = &g_app.git_report;
    b32 changes_report = report->op >= GIT_OP_CHANGES && report->op <= GIT_OP_COMMIT_ALL;
    if (op >= GIT_OP_CHANGES && op <= GIT_OP_COMMIT_ALL) {
        n = snprintf(text, sizeof(text), "%s...", git_op_progress(op));
    } else if (!git->found) {
        n = snprintf(text, sizeof(text), "The solution is not in a Git repository.");
    } else if (changes_report && report->code != GIT_RESULT_OK && report->code != GIT_RESULT_NONE) {
        n = snprintf(text, sizeof(text), "%s", report->message);
    } else if (g_app.git_changes_version) {
        u32 staged_count = g_app.git_changes_staged;
        n = snprintf(text, sizeof(text), "%u changed file%s on %s, %u staged, +%u -%u%s", d->file_count,
                     d->file_count == 1 ? "" : "s", git->head_len ? git->head : "(no branch)", staged_count,
                     d->total_adds, d->total_dels,
                     d->truncated || d->dropped ? " (too many changes: the last files are not all shown)" : "");
    } else {
        n = snprintf(text, sizeof(text), "Refresh lists the files that differ from the last commit.");
    }
    ui_set_clip(ui, bar);
    ui_text(ui, UI_FONT_UI, bar, str_make(text, (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1)), c->text_dim, UI_ALIGN_LEFT);
    ui_reset_clip(ui);

    UiRect list = ui_cut_left(&body, floorf(ui_width(body) * 0.4f));
    ui_cut_left(&body, m->padding * 0.5f);
    static const UiListColumn columns[] = { { STR("File"), 62.0f }, { STR("State"), 16.0f }, { STR("Changes"), 22.0f } };
    UiListResult result;
    ui_list_view(ui, app_git_changes_list_id(), list, &g_app.git_changes_list, d->file_count, columns,
                 ARRAY_COUNT(columns), app_git_changes_cell, 0, 1, &result);
    if (result.selected != INVALID_INDEX) app_git_changes_show(result.selected);
    u32 doc_command = app_document_view(ui, body, &g_app.git_changes_doc);
    if (doc_command) command = doc_command;
    return command;
}

// Draws a panel's content; returns the command chosen in it.
static u32 app_panel_view(Ui* ui, u32 panel, UiRect r) {
    Dock* d = &g_app.dock;
    u32 command = 0;
    u32 kind = d->panel_kind[panel];
    UiId focus_id = 0;
    AppDocument* doc = app_panel_document(panel);
    if (doc) {
        command = app_document_view(ui, r, doc);
        focus_id = app_document_id(doc);
    } else if (kind == APP_PANEL_EXPLORER) {
        command = app_explorer(ui, r, d->panel_instance[panel]);
        focus_id = app_explorer_id(d->panel_instance[panel]);
    } else if (kind == APP_PANEL_DETAILS) {
        if (workspace_ready(&g_app.workspace) && g_app.details_node != INVALID_INDEX) app_details_view(ui, r);
        else ui_fill(ui, r, ui->colors.background);
    } else if (kind == APP_PANEL_FIND_RESULTS) {
        app_references_view(ui, r);
        focus_id = ui_has_focus(ui, app_refs_field_id()) ? app_refs_field_id() : app_refs_list_id();
    } else if (kind == APP_PANEL_ERROR_LIST) {
        app_error_list_view(ui, r);
        focus_id = app_error_list_id();
    } else if (kind == APP_PANEL_TERMINAL) {
        app_terminal_view(ui, r);
        focus_id = app_terminal_id();
    } else if (kind == APP_PANEL_GIT_DIFF) {
        command = app_git_diff_view(ui, r);
        focus_id = ui_has_focus(ui, app_git_diff_list_id()) ? app_git_diff_list_id() : app_document_id(&g_app.git_diff_doc);
    } else if (kind == APP_PANEL_GIT_CHANGES) {
        command = app_git_changes_view(ui, r);
        focus_id = ui_has_focus(ui, app_git_commit_field_id()) ? app_git_commit_field_id()
                 : ui_has_focus(ui, app_git_changes_list_id()) ? app_git_changes_list_id()
                                                               : app_document_id(&g_app.git_changes_doc);
    } else {
        app_stats_panel(ui, r);
    }
    // Working in a panel makes it the active one.
    if (focus_id && ui_has_focus(ui, focus_id) && d->active_panel != panel) app_activate_panel(panel);
    return command;
}

// Re-adds the open documents' panels where documents go (after the layout
// was replaced), most recently used last so it is shown.
static void app_place_document_panels(void) {
    Dock* d = &g_app.dock;
    if (g_app.workspace.state == WORKSPACE_EMPTY) app_show_welcome();
    if (g_app.details_node != INVALID_INDEX && workspace_ready(&g_app.workspace)) app_show_document_panel(APP_PANEL_DETAILS);
    u32 order[APP_DOCUMENT_SLOTS];
    u32 count = 0;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (!g_app.documents[i].used) continue;
        u32 at = count++;
        while (at > 0 && g_app.documents[order[at - 1]].last_used > g_app.documents[i].last_used) {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = i;
    }
    for (u32 i = 0; i < count; ++i) {
        AppDocument* doc = &g_app.documents[order[i]];
        u32 panel = dock_panel_add(d, APP_PANEL_DOCUMENT, order[i], DOCK_PANEL_DOCUMENT);
        if (panel != INVALID_INDEX && dock_place_document(d, panel)) {
            doc->panel = panel;
            dock_activate(d, panel);
        } else {
            // No room: the document closes (the layout has room for every slot).
            if (panel != INVALID_INDEX) dock_panel_remove(d, panel);
            doc->used = 0;
            doc->panel = INVALID_INDEX;
        }
    }
}

static void app_dock_panel_info(void* user, u32 panel, UiDockPanel* out) {
    (void)user;
    Dock* d = &g_app.dock;
    Ui* ui = &g_app.ui;
    switch (d->panel_kind[panel]) {
    case APP_PANEL_DOCUMENT: {
        AppDocument* doc = &g_app.documents[d->panel_instance[panel]];
        out->label = doc->metadata[0] ? str_cstr(doc->label) : path_file_name(str_cstr(doc->path));
        out->icon = win32_icons_image(&g_app.icons, doc->icon, &g_app.atlas, (u32)ui->m.icon_size);
        out->flags = editor_dirty(&doc->editor) ? (u32)UI_TAB_DIRTY : 0u;
        // As in Visual Studio, resting the mouse on the tab shows the full path.
        out->tooltip = str_cstr(doc->path);
        break;
    }
    case APP_PANEL_WELCOME: out->label = STR("Welcome"); break;
    case APP_PANEL_DETAILS: out->label = STR("Details"); break;
    case APP_PANEL_OUTPUT: out->label = STR("Output"); break;
    case APP_PANEL_FIND_RESULTS: out->label = STR("Find Results"); break;
    case APP_PANEL_ERROR_LIST: out->label = STR("Error List"); break;
    case APP_PANEL_TERMINAL: out->label = STR("Terminal"); break;
    case APP_PANEL_GIT_DIFF: out->label = STR("Compare with Remote"); break;
    case APP_PANEL_GIT_CHANGES: out->label = STR("Git Changes"); break;
    case APP_PANEL_EXPLORER: {
        // An opened folder shows in the Folder Explorer (Visual Studio's
        // Folder View); its views are the Solution Explorer's.
        static const String names[APP_EXPLORER_VIEWS] = {
            STR("Solution Explorer"), STR("Solution Explorer (2)"), STR("Solution Explorer (3)"),
            STR("Solution Explorer (4)"),
        };
        static const String folder_names[APP_EXPLORER_VIEWS] = {
            STR("Folder Explorer"), STR("Folder Explorer (2)"), STR("Folder Explorer (3)"),
            STR("Folder Explorer (4)"),
        };
        b32 folder = app_folder_open();
        out->label = (folder ? folder_names : names)[MIN(d->panel_instance[panel], (u32)APP_EXPLORER_VIEWS - 1)];
        break;
    }
    default: out->label = STR("Renderer Statistics"); break;
    }
}

// ---------------------------------------------------------------------------
// Floating windows: each dock window but the main one is an OS window owned
// by the main window, made and destroyed as the layout gains and loses them.

static void app_post_sync(void) {
    if (g_app.sync_posted || !g_app.window.hwnd) return;
    g_app.sync_posted = PostMessageW(g_app.window.hwnd, APP_WM_SYNC_WINDOWS, 0, 0) != 0;
}

// Our window under a screen point (topmost first), or INVALID_INDEX.
static u32 app_window_at(POINT pt, u32 exclude) {
    for (HWND h = GetTopWindow(0); h; h = GetWindow(h, GW_HWNDNEXT)) {
        for (u32 w = 0; w < DOCK_MAX_WINDOWS; ++w) {
            Win32Window* window = app_window(w);
            if (w == exclude || window->hwnd != h) continue;
            if (!IsWindowVisible(h) || IsIconic(h)) break;
            RECT client;
            GetClientRect(h, &client);
            MapWindowPoints(h, 0, (POINT*)&client, 2);
            if (PtInRect(&client, pt)) return w;
            break;
        }
    }
    return INVALID_INDEX;
}

// Tells the window that showed the guides and the one that shows them now
// to draw again.
static void app_set_drag_target(u32 target) {
    if (target == g_app.drag_target) return;
    if (g_app.drag_target != INVALID_INDEX) app_window(g_app.drag_target)->dirty = 1;
    if (target != INVALID_INDEX) app_window(target)->dirty = 1;
    g_app.drag_target = target;
}

// UiDock's locate function: dragged tabs can cross between windows.
static b32 app_dock_locate(void* user, u32 source, f32 x, f32 y, u32* window, f32* window_x, f32* window_y) {
    (void)user;
    Win32Window* from = app_window(source);
    POINT pt = { (LONG)floorf(x), (LONG)floorf(y) };
    if (!from->hwnd) return 0;
    ClientToScreen(from->hwnd, &pt);
    u32 target = app_window_at(pt, INVALID_INDEX);
    app_set_drag_target(target);
    if (target == INVALID_INDEX) return 0;
    ScreenToClient(app_window(target)->hwnd, &pt);
    *window = target;
    *window_x = (f32)pt.x + (x - floorf(x));
    *window_y = (f32)pt.y + (y - floorf(y));
    return 1;
}

// A panel dropped where nothing docks: it floats in its own window under the
// mouse (point `x`, `y` of window `source`), as large as its group was.
static void app_float_panel(u32 panel, u32 source, f32 x, f32 y) {
    Dock* d = &g_app.dock;
    Win32Window* from = app_window(source);
    if (!dock_panel_used(d, panel) || !from->hwnd) return;
    f32 scale = from->viewport.scale;
    UiRect r = d->panel_node[panel] != INVALID_INDEX ? d->node_rect[d->panel_node[panel]] : ui_rect(0, 0, 0, 0);
    s32 w = (s32)MAX(ui_width(r), 360.0f * scale);
    s32 h = (s32)MAX(ui_height(r) + g_app.ui.m.title_height, 260.0f * scale);
    POINT pt = { (LONG)x, (LONG)y };
    ClientToScreen(from->hwnd, &pt);
    s32 left = pt.x - (s32)(60.0f * scale);
    s32 top = pt.y - (s32)(12.0f * scale);
    if (dock_float(d, panel, left, top, w, h) != INVALID_INDEX) {
        app_post_sync();
        app_dirty();
    }
}

// A saved position that is on no monitor anymore moves next to the main window.
static void app_float_rect(u32 index, RECT* out) {
    Dock* d = &g_app.dock;
    RECT r = { d->window_x[index], d->window_y[index], d->window_x[index] + MAX(d->window_w[index], 200),
               d->window_y[index] + MAX(d->window_h[index], 150) };
    if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL) && g_app.window.hwnd) {
        RECT main;
        GetWindowRect(g_app.window.hwnd, &main);
        OffsetRect(&r, main.left + 80 - r.left, main.top + 80 - r.top);
    }
    *out = r;
}

static void app_frame(Win32Window* window, void* user);
static b32 app_hook(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result, void* user);

// Makes the OS windows match the layout's floating windows.
static void app_sync_windows(void) {
    g_app.sync_posted = 0;
    Dock* d = &g_app.dock;
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        Win32Window* window = &g_app.floats[i];
        if (!d->window_used[i] && window->hwnd) {
            if (g_app.drag_target == i) g_app.drag_target = INVALID_INDEX;
            win32_window_destroy(window);
            continue;
        }
        if (!d->window_used[i]) continue;
        RECT r;
        app_float_rect(i, &r);
        if (!window->hwnd) {
            if (!g_app.window.hwnd ||
                !win32_window_create(window, g_app.instance, g_app.renderer, g_app.window.hwnd, L"Jooballin IDE", r.left,
                                     r.top, r.right - r.left, r.bottom - r.top, app_frame, app_hook,
                                     (void*)(uintptr_t)i)) {
                // No window for it: its panels go back to the main window.
                for (u32 p = 0; p < d->panel_count; ++p) {
                    if (dock_panel_window(d, p) == i) dock_place_document(d, p);
                }
                continue;
            }
            BOOL dark = TRUE;
            DwmSetWindowAttribute(window->hwnd, 20, &dark, sizeof(dark));
            ShowWindow(window->hwnd, SW_SHOWNOACTIVATE);
        } else {
            RECT now;
            GetWindowRect(window->hwnd, &now);
            if (now.left != r.left || now.top != r.top || now.right != r.right || now.bottom != r.bottom) {
                SetWindowPos(window->hwnd, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        window->dirty = 1;
    }
}

// The caption of a floating window: the shown panel's name and a close
// button; dragging it moves the window (and can dock it, app_float_move).
static u32 app_float_caption(Ui* ui, UiRect r, u32 index) {
    const UiColors* c = &ui->colors;
    Dock* d = &g_app.dock;
    ui_fill(ui, r, c->title_bar);
    ui_register_hit(ui, ui_id(ui, STR("##caption")), r, UI_HIT_CAPTION);
    UiRect close = ui_cut_right(&r, ui->m.caption_button_width);
    UiResponse resp = ui_interact(ui, ui_id(ui, STR("##close")), close, UI_HIT_CLOSE);
    if (resp.hovered) ui_fill(ui, close, c->close_hover);
    ui_icon(ui, close, UI_ICON_CLOSE, resp.hovered ? DRAW_RGB(255, 255, 255) : c->title_text);
    u32 root = d->window_root[index];
    String title = STR("Jooballin IDE");
    if (dock_is_group(d, root) && d->node_active[root] != INVALID_INDEX) {
        UiDockPanel info;
        memset(&info, 0, sizeof(info));
        app_dock_panel_info(0, d->node_active[root], &info);
        title = info.label;
    }
    ui_cut_left(&r, ui->m.padding);
    ui_text(ui, UI_FONT_UI, r, title, ui->vp->active ? c->title_text : c->title_text_inactive, UI_ALIGN_LEFT);
    return resp.clicked ? (u32)APP_CMD_CLOSE_WINDOW_BASE + index : 0u;
}

static u32 app_build_float(Ui* ui, UiRect screen, u32 index) {
    UiRect rest = screen;
    u32 command = app_float_caption(ui, ui_cut_top(&rest, ui->m.title_height), index);
    u32 dock_command = app_dock_area(ui, rest, index);
    if (dock_command) command = dock_command;
    u32 shortcut = app_shortcuts(ui);
    if (shortcut) command = shortcut;
    return command;
}

// Closing a floating window closes its panels (documents ask about unsaved
// changes; the window stays while one is asked about).
static void app_close_window(u32 index) {
    Dock* d = &g_app.dock;
    if (index == 0 || index >= DOCK_MAX_WINDOWS) return;
    for (u32 p = 0; p < d->panel_count && !g_app.prompt_open; ++p) {
        if (dock_panel_window(d, p) == index) app_request_close_panel(p);
    }
    app_post_sync();
    app_dirty();
}

// Moving a floating window by its caption shows the drop guides of the
// window under the mouse; releasing over a guide docks the window's panels
// there (Visual Studio's way of docking a floating window).
static void app_float_move(u32 index, POINT pt) {
    Dock* d = &g_app.dock;
    UiDock* ud = &g_app.ui_dock;
    u32 root = d->window_root[index];
    if (!dock_is_group(d, root) || d->node_active[root] == INVALID_INDEX) return;
    g_app.moving_window = index;
    g_app.moving_panel = d->node_active[root];
    u32 target = app_window_at(pt, index);
    app_set_drag_target(target);
    ud->drag_panel = g_app.moving_panel;
    ud->drag_window = target;
    ud->drag_inside = target != INVALID_INDEX;
    if (target != INVALID_INDEX) {
        ScreenToClient(app_window(target)->hwnd, &pt);
        ud->drag_x = (f32)pt.x;
        ud->drag_y = (f32)pt.y;
        // The modal move loop does not return to the message loop: draw now.
        win32_window_render(app_window(target));
    } else {
        memset(&ud->drop, 0, sizeof(ud->drop));
    }
}

static void app_float_move_end(u32 index) {
    Dock* d = &g_app.dock;
    UiDock* ud = &g_app.ui_dock;
    if (g_app.moving_window != index) return;
    u32 panel = g_app.moving_panel;
    UiDockDrop drop = ud->drop;
    u32 target = ud->drag_inside ? ud->drag_window : INVALID_INDEX;
    g_app.moving_window = 0;
    g_app.moving_panel = INVALID_INDEX;
    ud->drag_panel = INVALID_INDEX;
    ud->drag_window = INVALID_INDEX;
    ud->drag_inside = 0;
    memset(&ud->drop, 0, sizeof(ud->drop));
    app_set_drag_target(INVALID_INDEX);
    if (target != INVALID_INDEX && dock_panel_used(d, panel) && drop.kind != UI_DOCK_DROP_NONE) {
        // Every tab of the window goes along, the shown one first.
        u32 panels[DOCK_MAX_PANELS];
        u32 count = dock_tabs(d, d->panel_node[panel], panels, DOCK_MAX_PANELS);
        b32 placed = drop.kind == UI_DOCK_DROP_GROUP
                         ? dock_place(d, panel, drop.node, drop.side, INVALID_INDEX, drop.share)
                         : dock_place_edge(d, panel, target, drop.side, drop.share);
        for (u32 i = 0; placed && i < count; ++i) {
            if (panels[i] != panel) dock_place(d, panels[i], d->panel_node[panel], DOCK_CENTER, INVALID_INDEX, 0.0f);
        }
        if (placed) dock_activate(d, panel);
    }
    app_post_sync();
    app_dirty();
}

// The main window's panels: the dock, each group's shown panel, the
// auto-hidden panel that slid out and the drop guides while dragging.
static u32 app_dock_area(Ui* ui, UiRect r, u32 window) {
    Dock* d = &g_app.dock;
    UiDock* ud = &g_app.ui_dock;
    u32 command = 0;
    UiDockResult out;
    ui_dock_result_init(&out);
    ui_dock(ui, ud, window, r, &out);
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_kind[n] != DOCK_NODE_TABS || d->node_window[n] != window) continue;
        UiRect content = ui_dock_content(ui, ud, n);
        u32 panel = d->node_active[n];
        if (panel == INVALID_INDEX) {
            ui_fill(ui, content, ui->colors.background);
            continue;
        }
        u32 chosen = app_panel_view(ui, panel, content);
        if (chosen) command = chosen;
    }
    UiRect flyout;
    u32 shown = ui_dock_flyout(ui, ud, window, &flyout, &out);
    if (shown != INVALID_INDEX) {
        u32 chosen = app_panel_view(ui, shown, flyout);
        if (chosen) command = chosen;
    }
    ui_dock_overlay(ui, ud, window, &out);
    if (out.float_panel != INVALID_INDEX) app_float_panel(out.float_panel, window, out.float_x, out.float_y);
    // A drag that ended leaves no guides behind in the window it was over.
    if (!ui_dock_dragging(ud) && g_app.drag_target != INVALID_INDEX) app_set_drag_target(INVALID_INDEX);
    if (out.closed != INVALID_INDEX) app_request_close_panel(out.closed);
    if (out.activated != INVALID_INDEX && dock_panel_used(d, out.activated)) {
        app_activate_panel(out.activated);
        app_focus_panel(out.activated);
    }
    if (out.changed) app_dirty();
    // The tab menu.
    UiId menu = ui_id(ui, STR("tab menu"));
    if (out.context != INVALID_INDEX && dock_panel_used(d, out.context)) {
        g_app.context_panel = out.context;
        ui_open_context_menu(ui, menu, out.context_x, out.context_y, 0);
    }
    u32 panel = g_app.context_panel;
    if (dock_panel_used(d, panel)) {
        b32 document = dock_is_document(d, panel);
        b32 hidden = d->panel_hidden[panel] != 0;
        b32 alone = d->panel_node[panel] == INVALID_INDEX || dock_tab_count(d, d->panel_node[panel]) < 2;
        u32 unless_split = document && !alone ? 0u : (u32)UI_MENU_DISABLED;
        AppDocument* doc = app_file_panel_document(panel);
        u32 unless_file = doc && doc->path[0] ? 0u : (u32)UI_MENU_DISABLED;
        u32 node = d->panel_node[panel];
        b32 left = node != INVALID_INDEX && d->node_first[node] != panel;
        b32 right = node != INVALID_INDEX && d->panel_next[panel] != INVALID_INDEX;
        u32 unless_left = left ? 0u : (u32)UI_MENU_DISABLED;
        u32 unless_right = right ? 0u : (u32)UI_MENU_DISABLED;
        UiMenuItem items[] = {
            { STR("&Close"), document ? STR("Ctrl+W") : STR(""), APP_CMD_PANEL_CLOSE, 0, 0, 0 },
            { STR("Close Tabs to the &Left"), STR(""), APP_CMD_PANEL_CLOSE_LEFT, unless_left, 0, 0 },
            { STR("Close Tabs to the &Right"), STR(""), APP_CMD_PANEL_CLOSE_RIGHT, unless_right, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { STR("New &Vertical Document Group"), STR(""), APP_CMD_PANEL_GROUP_RIGHT, unless_split, 0, 0 },
            { STR("New &Horizontal Document Group"), STR(""), APP_CMD_PANEL_GROUP_BELOW, unless_split, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { hidden ? STR("&Dock") : STR("&Auto Hide"), STR(""),
              hidden ? (u32)APP_CMD_PANEL_DOCK : (u32)APP_CMD_PANEL_AUTO_HIDE,
              !hidden && dock_group_has_documents(d, d->panel_node[panel]) ? (u32)UI_MENU_DISABLED : 0u, 0, 0 },
            { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
            { STR("Open Containing Folder in File E&xplorer"), STR(""), APP_CMD_PANEL_REVEAL_EXPLORER,
              unless_file, 0, 0 },
            { STR("Open Containing Folder in &Terminal"), STR(""), APP_CMD_PANEL_REVEAL_TERMINAL,
              unless_file, 0, 0 },
        };
        u32 chosen = ui_context_menu(ui, menu, items, ARRAY_COUNT(items));
        if (chosen) command = chosen;
    }
    return command;
}

// ---------------------------------------------------------------------------
// The toolbar: configuration, platform, startup project, Start, Build, Stop.

static String app_build_name_item(void* user, u32 index) {
    (void)user;
    return g_app.workspace.sol.configs[g_app.build_names[index]].configuration;
}

static String app_build_platform_item(void* user, u32 index) {
    (void)user;
    return g_app.workspace.sol.configs[g_app.build_platforms[index]].platform;
}

static String app_build_project_item(void* user, u32 index) {
    (void)user;
    return g_app.workspace.sol.projects[g_app.build_projects[index]].name;
}

// Wide enough for the widest item (and the chevron), within limits.
static f32 app_combo_width(Ui* ui, u32 count, UiComboItemFn item, f32 min_width, f32 max_width) {
    f32 w = 0.0f;
    for (u32 i = 0; i < MIN(count, 256u); ++i) w = MAX(w, ui_text_width(ui, UI_FONT_UI, item(0, i)));
    w += ui->m.button_height + 1.5f * ui->m.padding;
    return app_round(MIN(MAX(w, min_width * ui->m.scale), max_width * ui->m.scale));
}

enum AppToolIcon {
    APP_TOOL_NONE = 0,
    APP_TOOL_PLAY,    // a green triangle
    APP_TOOL_STOP,    // a red square
};

static f32 app_toolbar_height(const UiMetrics* m) {
    return app_round(m->button_height + 0.75f * m->padding);
}

// A flat toolbar button with an icon and/or a label. Returns 1 when clicked.
static b32 app_tool_button(Ui* ui, UiRect* row, UiId id, u32 icon, String label, b32 enabled) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    f32 h = ui_height(*row);
    f32 w = (icon ? h : m->padding) + (label.len ? ui_text_width(ui, UI_FONT_UI, label) + m->padding : 0.0f);
    UiRect b = ui_cut_left(row, app_round(w));
    UiResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (enabled) resp = ui_interact(ui, id, b, 0);
    if (resp.held) ui_fill(ui, b, c->pressed);
    else if (resp.hovered) ui_fill(ui, b, c->hover);
    UiRect content = b;
    if (icon) {
        UiRect glyph = ui_cut_left(&content, h);
        u32 color = !enabled ? c->text_disabled
                  : icon == APP_TOOL_PLAY ? (ui->light ? DRAW_RGB(0x38, 0x8A, 0x34) : DRAW_RGB(0x89, 0xD1, 0x85))
                                          : (ui->light ? DRAW_RGB(0xC5, 0x0F, 0x1F) : DRAW_RGB(0xF4, 0x87, 0x71));
        if (icon == APP_TOOL_PLAY) {
            // Rows of a triangle pointing right.
            f32 size = app_round(12.0f * m->scale);
            f32 x = app_round(glyph.x0 + (h - size * 0.8f) * 0.5f);
            f32 y = app_round(glyph.y0 + (h - size) * 0.5f);
            for (u32 i = 0; i < (u32)size; ++i) {
                f32 t = ((f32)i + 0.5f) / size;
                f32 span = app_round(size * 0.8f * (1.0f - fabsf(2.0f * t - 1.0f)));
                if (span > 0.0f) ui_fill(ui, ui_rect(x, y + (f32)i, x + span, y + (f32)i + 1.0f), color);
            }
        } else {
            f32 size = app_round(9.0f * m->scale);
            f32 x = app_round(glyph.x0 + (h - size) * 0.5f);
            f32 y = app_round(glyph.y0 + (h - size) * 0.5f);
            ui_fill(ui, ui_rect(x, y, x + size, y + size), color);
        }
    } else {
        content.x0 += m->padding;
    }
    if (label.len) ui_text(ui, UI_FONT_UI, content, label, enabled ? c->text : c->text_disabled, UI_ALIGN_LEFT);
    return resp.clicked;
}

static u32 app_toolbar(Ui* ui, UiRect r) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    u32 command = 0;
    ui_fill(ui, r, c->title_bar);
    ui_fill(ui, ui_rect(r.x0, r.y1 - m->border, r.x1, r.y1), c->border);
    Solution* sol = app_build_solution();
    BuildSelection* selection = &g_app.build_selection;
    BuildRunner* runner = &g_app.build;
    b32 busy = g_app.build_ready && build_runner_busy(runner);
    b32 running = g_app.build_ready && build_runner_program_running(runner);
    b32 choose = sol != 0 && !busy;
    f32 inset = app_round((ui_height(r) - m->button_height) * 0.5f);
    UiRect row = ui_rect(r.x0 + m->padding, r.y0 + inset, r.x1 - m->padding, r.y0 + inset + m->button_height);
    f32 gap = app_round(m->padding * 0.5f);

    // Configuration and platform.
    u32 names = sol ? g_app.build_name_count : 0;
    u32 platforms = sol ? g_app.build_platform_count : 0;
    s32 name = -1, platform = -1;
    if (sol && selection->config < sol->config_count) {
        const SolutionConfig* current = &sol->configs[selection->config];
        for (u32 i = 0; i < names && name < 0; ++i) {
            if (str_eq_nocase(sol->configs[g_app.build_names[i]].configuration, current->configuration)) name = (s32)i;
        }
        for (u32 i = 0; i < platforms && platform < 0; ++i) {
            if (str_eq_nocase(sol->configs[g_app.build_platforms[i]].platform, current->platform)) platform = (s32)i;
        }
    }
    UiRect box = ui_cut_left(&row, app_combo_width(ui, names, app_build_name_item, 96.0f, 220.0f));
    s32 chosen = ui_combo(ui, ui_id(ui, STR("build configuration")), box, names, name, app_build_name_item, 0,
                          choose && names > 0);
    if (chosen >= 0 && sol) {
        selection->config = build_pick_configuration(sol, selection->config,
                                                     sol->configs[g_app.build_names[chosen]].configuration);
        app_build_save();
    }
    ui_cut_left(&row, gap);
    box = ui_cut_left(&row, app_combo_width(ui, platforms, app_build_platform_item, 72.0f, 160.0f));
    chosen = ui_combo(ui, ui_id(ui, STR("build platform")), box, platforms, platform, app_build_platform_item, 0,
                      choose && platforms > 0);
    if (chosen >= 0 && sol) {
        selection->config = build_pick_platform(sol, selection->config,
                                                sol->configs[g_app.build_platforms[chosen]].platform);
        app_build_save();
    }
    ui_cut_left(&row, 3.0f * gap);

    // The startup project and what to do with it.
    u32 projects = sol ? g_app.build_project_count : 0;
    s32 project = -1;
    for (u32 i = 0; i < projects && project < 0; ++i) {
        if (g_app.build_projects[i] == selection->project) project = (s32)i;
    }
    box = ui_cut_left(&row, app_combo_width(ui, projects, app_build_project_item, 140.0f, 280.0f));
    chosen = ui_combo(ui, ui_id(ui, STR("build project")), box, projects, project, app_build_project_item, 0,
                      choose && projects > 0);
    if (chosen >= 0) {
        selection->project = g_app.build_projects[chosen];
        app_build_save();
    }
    ui_cut_left(&row, gap);
    b32 possible = app_build_possible();
    if (app_tool_button(ui, &row, ui_id(ui, STR("build debug")), APP_TOOL_PLAY, STR("Debug"),
                        possible && g_app.debugger[0])) {
        command = APP_CMD_BUILD_DEBUG;
    }
    ui_cut_left(&row, gap);
    if (app_tool_button(ui, &row, ui_id(ui, STR("build start")), APP_TOOL_PLAY, STR("Start"), possible)) {
        command = APP_CMD_BUILD_START;
    }
    ui_cut_left(&row, gap);
    if (app_tool_button(ui, &row, ui_id(ui, STR("build build")), APP_TOOL_NONE, STR("Build"), possible)) {
        command = APP_CMD_BUILD;
    }
    ui_cut_left(&row, gap);
    if (app_tool_button(ui, &row, ui_id(ui, STR("build stop")), APP_TOOL_STOP, STR(""), busy || running)) {
        command = APP_CMD_BUILD_STOP;
    }
    ui_cut_left(&row, m->padding);

    // What the build is doing; a click shows its output.
    char text[BUILD_MESSAGE_CAPACITY + 2 * BUILD_NAME_CAPACITY + 64];
    int n = 0;
    u32 color = c->text_dim;
    if (g_app.build_ready) {
        u32 phase = atomic_load_u32(&runner->phase);
        const BuildRequest* q = &runner->request;
        const char* verb = q->action == BUILD_ACTION_CLEAN ? "Cleaning" : q->action == BUILD_ACTION_REBUILD ? "Rebuilding" : "Building";
        if (phase == BUILD_PHASE_LOCATING) {
            n = snprintf(text, sizeof(text), "Finding MSBuild...");
        } else if (phase == BUILD_PHASE_PREPARING || phase == BUILD_PHASE_BUILDING) {
            u32 errors = atomic_load_u32(&runner->errors);
            n = errors ? snprintf(text, sizeof(text), "%s %s (%s|%s)... %u error%s", verb, q->project_name,
                                  q->configuration, q->platform, errors, errors == 1 ? "" : "s")
                       : snprintf(text, sizeof(text), "%s %s (%s|%s)...", verb, q->project_name, q->configuration,
                                  q->platform);
        } else if (phase == BUILD_PHASE_QUERYING) {
            n = snprintf(text, sizeof(text), "Starting %s...", q->project_name);
        } else if (phase == BUILD_PHASE_DONE) {
            u32 result = atomic_load_u32(&runner->result);
            n = running ? snprintf(text, sizeof(text), atomic_load_u32(&runner->debugging) ? "Debugging %s in raddbg"
                                                                                            : "Running %s",
                                   runner->program_name)
                        : snprintf(text, sizeof(text), "%s", runner->message);
            if (!running && (result == BUILD_RESULT_FAILED || result == BUILD_RESULT_ERROR)) {
                color = ui->light ? DRAW_RGB(0xC5, 0x0F, 0x1F) : DRAW_RGB(0xF4, 0x87, 0x71);
            }
        }
    }
    if (n > 0 && ui_width(row) > 0.0f) {
        String label = str_make(text, MIN((u32)n, (u32)sizeof(text) - 1));
        UiRect status = row;
        status.x1 = MIN(status.x1, status.x0 + ui_text_width(ui, UI_FONT_UI, label) + m->padding);
        UiResponse resp = ui_interact(ui, ui_id(ui, STR("build status")), status, 0);
        if (resp.clicked) command = APP_CMD_SHOW_OUTPUT;
        ui_set_clip(ui, row);
        ui_text(ui, UI_FONT_UI, row, label, resp.hovered ? c->text : color, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    return command;
}

// The status bar; returns the command chosen in the Git branch's menu.
static u32 app_status(Ui* ui, UiRect r) {
    // The Git branch sits at the right end, as in Visual Studio; a click
    // lists the branches to switch to.
    u32 command = 0;
    const GitState* git = &g_app.git_state;
    UiId branch_id = ui_id(ui, STR("git branch"));
    u32 op = g_app.git_ready ? atomic_load_u32(&g_app.git.running_op) : (u32)GIT_OP_NONE;
    // A clone shows Git's progress there too, with or without a repository.
    if (git->found || op == GIT_OP_CLONE) {
        const UiMetrics* m = &ui->m;
        const UiColors* c = &ui->colors;
        const char* head = git->head_len ? git->head : "(no branch)";
        char text[GIT_NAME_CAPACITY + 128];
        int n;
        if (op == GIT_OP_CLONE) {
            char progress[GIT_PROGRESS_CAPACITY];
            git_worker_take_progress(&g_app.git, progress, sizeof(progress));
            n = snprintf(text, sizeof(text), "%s...   %s", git_op_progress(op), progress);
        } else if (op != GIT_OP_NONE && op != GIT_OP_REFRESH && op != GIT_OP_CHANGES) {
            n = snprintf(text, sizeof(text), "%s...   %s", git_op_progress(op), head);
        } else if (git->detached) {
            n = snprintf(text, sizeof(text), "HEAD detached at %s", head);
        } else if (git->status_known && (git->ahead || git->behind)) {
            n = snprintf(text, sizeof(text), "%s   (%u to push, %u to pull)", head, git->ahead, git->behind);
        } else {
            n = snprintf(text, sizeof(text), "%s", head);
        }
        String label = str_make(text, (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1));
        f32 width = MIN(ui_text_width(ui, UI_FONT_UI, label) + 4.0f * m->padding, ui_width(r) * 0.5f);
        UiRect segment = ui_cut_right(&r, width);
        UiResponse resp = ui_interact(ui, branch_id, segment, 0);
        ui_fill(ui, segment, resp.hovered ? c->hover : c->status_bar);
        ui_set_clip(ui, segment);
        ui_text(ui, UI_FONT_UI, segment, label, resp.hovered ? c->text : c->status_text, UI_ALIGN_CENTER);
        ui_reset_clip(ui);
        if (resp.clicked) ui_open_context_menu(ui, branch_id, segment.x0, segment.y0, 0);
    }
    u32 chosen = ui_context_menu(ui, branch_id, g_app.git_branch_items, g_app.git_branch_item_count);
    if (chosen) command = chosen;

    // Updates, left of the branch: what can be done about them now. Only
    // released builds nag about signing in or failures.
    const UpdateReport* up = &g_app.update_report;
    char update_text[UPDATE_USER_CODE_CAPACITY + 96];
    int update_n = 0;
    u32 update_command = 0;
    b32 update_ready = 0;
    b32 released = JOOBALLIN_VERSION != 0;
    if (g_app.update_ready) {
        if (up->status == UPDATE_STATUS_READY) {
            update_n = snprintf(update_text, sizeof(update_text), "Update ready: restart to apply");
            update_command = APP_CMD_UPDATE_RESTART;
            update_ready = 1;
        } else if (up->install_done) {
            update_n = snprintf(update_text, sizeof(update_text), "Installed: restart to run it");
            update_command = APP_CMD_UPDATE_RESTART;
            update_ready = 1;
        } else if (up->status == UPDATE_STATUS_SIGNING_IN && up->user_code[0]) {
            update_n = snprintf(update_text, sizeof(update_text), "Sign in: enter %s at github.com/login/device",
                                up->user_code);
            update_command = APP_CMD_UPDATE_SIGN_IN;
        } else if (up->status == UPDATE_STATUS_CHECKING) {
            update_n = snprintf(update_text, sizeof(update_text), "Checking for updates...");
        } else if (up->status == UPDATE_STATUS_DOWNLOADING) {
            update_n = snprintf(update_text, sizeof(update_text), "Downloading update...");
        } else if (up->status == UPDATE_STATUS_INSTALLING) {
            update_n = snprintf(update_text, sizeof(update_text), "Installing...");
        } else if (up->offer_install) {
            update_n = snprintf(update_text, sizeof(update_text), "Install Jooballin IDE");
            update_command = APP_CMD_UPDATE_INSTALL;
        } else if (released && up->status == UPDATE_STATUS_SIGNED_OUT) {
            update_n = snprintf(update_text, sizeof(update_text), "Sign in to get updates");
            update_command = APP_CMD_UPDATE_SIGN_IN;
        } else if (released && up->status == UPDATE_STATUS_FAILED) {
            update_n = snprintf(update_text, sizeof(update_text), "Update failed");
            update_command = APP_CMD_UPDATE_SHOW_MESSAGE;
        }
    }
    if (update_n > 0) {
        const UiMetrics* m = &ui->m;
        const UiColors* c = &ui->colors;
        String label = str_make(update_text, (u32)MIN(update_n, (int)sizeof(update_text) - 1));
        f32 width = MIN(ui_text_width(ui, UI_FONT_UI, label) + 4.0f * m->padding, ui_width(r) * 0.4f);
        UiRect segment = ui_cut_right(&r, width);
        UiResponse resp;
        memset(&resp, 0, sizeof(resp));
        if (update_command) resp = ui_interact(ui, ui_id(ui, STR("update status")), segment, 0);
        u32 fill = resp.hovered ? c->hover : update_ready ? c->accent : c->status_bar;
        u32 color = resp.hovered ? c->text : update_ready ? c->accent_text : c->status_text;
        ui_fill(ui, segment, fill);
        ui_set_clip(ui, segment);
        ui_text(ui, UI_FONT_UI, segment, label, color, UI_ALIGN_CENTER);
        ui_reset_clip(ui);
        if (resp.clicked) command = update_command;
    }

    // Rename's progress and result, left of the updates; a click dismisses the result.
    char rename_text[RENAME_MAX_NAME * 2 + 96];
    int rename_n = app_rename_status(rename_text, sizeof(rename_text));
    if (rename_n > 0) {
        const UiMetrics* m = &ui->m;
        const UiColors* c = &ui->colors;
        String label = str_make(rename_text, (u32)MIN(rename_n, (int)sizeof(rename_text) - 1));
        f32 width = MIN(ui_text_width(ui, UI_FONT_UI, label) + 4.0f * m->padding, ui_width(r) * 0.4f);
        UiRect segment = ui_cut_right(&r, width);
        UiResponse resp = ui_interact(ui, ui_id(ui, STR("rename status")), segment, 0);
        ui_fill(ui, segment, resp.hovered ? c->hover : c->status_bar);
        ui_set_clip(ui, segment);
        ui_text(ui, UI_FONT_UI, segment, label, resp.hovered ? c->text : c->status_text, UI_ALIGN_CENTER);
        ui_reset_clip(ui);
        if (resp.clicked && !g_app.rename_report.running) {
            g_app.rename_status = 0;
            app_dirty();
        }
    }

    char left[APP_STATUS_BYTES];
    u32 left_length = workspace_status(&g_app.workspace, left, sizeof(left));
    char right[160];
    u32 used = 0;
    if (workspace_ready(&g_app.workspace) && g_app.search_ready) {
        SearchProgress progress;
        search_progress(&g_app.search, &progress);
        int n = progress.state == SEARCH_STATE_INDEXING
                    ? snprintf(right, sizeof(right), "Indexing %u of %u files   ", progress.files_done,
                               progress.source_files)
                    : snprintf(right, sizeof(right), "%u symbols   ", progress.symbols);
        used = n > 0 ? MIN((u32)n, (u32)sizeof(right) - 1) : 0;
    }
    AppDocument* doc = app_active_document();
    if (doc) {
        // Line and character column of the primary caret.
        EditorBuffer* e = &doc->editor;
        u32 head = e->carets[e->primary].head;
        u32 line = editor_line_of(e, head);
        u32 column = 1;
        for (u32 p = editor_line_start(e, line); p < head; p = editor_next_char(e, p)) ++column;
        int n = e->caret_count > 1
                    ? snprintf(right + used, sizeof(right) - used, "%u carets   Ln %u   Col %u", e->caret_count, line + 1, column)
                    : snprintf(right + used, sizeof(right) - used, "Ln %u   Col %u", line + 1, column);
        if (n > 0) used = MIN(used + (u32)n, (u32)sizeof(right) - 1);
    }
    ui_status_bar(ui, r, str_make(left, left_length), str_make(right, used));
    return command;
}

static void app_menu_item(UiMenuItem* item, String label, u32 command, u32 flags) {
    item->label = label;
    item->shortcut = STR("");
    item->command = command;
    item->flags = flags;
    item->children = 0;
    item->child_count = 0;
}

// Builds the whole window; returns the command chosen in this frame.
static u32 app_build_ui(Ui* ui, UiRect screen) {
    const UiMetrics* m = &ui->m;
    Workspace* ws = &g_app.workspace;
    u32 command = 0;
    u32 unless_loaded = workspace_ready(ws) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_solution = ws->path[0] ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_tab = app_active_document() ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_panel = dock_panel_used(&g_app.dock, g_app.dock.active_document) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_search = g_app.search_ready ? 0u : (u32)UI_MENU_DISABLED;
    AppDocument* edited = app_active_document();
    u32 unless_cpp = edited && tree_counterpart_kind(str_cstr(edited->path)) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_definition = edited && app_can_go_to_definition(edited) ? 0u : (u32)UI_MENU_DISABLED;

    UiMenuItem recent_items[WORKSPACE_RECENT_CAPACITY];
    u32 recent_count = 0;
    for (u32 i = 0; i < g_app.recent.count; ++i) {
        app_menu_item(&recent_items[recent_count++], recent_get(&g_app.recent, i), APP_CMD_RECENT_BASE + i, 0);
    }
    if (recent_count == 0) app_menu_item(&recent_items[recent_count++], STR("No Recent Solutions"), 0, UI_MENU_DISABLED);
    const UiMenuItem new_items[] = {
        { STR("Blank &Solution..."), STR("Ctrl+Shift+N"), APP_CMD_NEW_SOLUTION, 0, 0, 0 },
    };
    const UiMenuItem add_items[] = {
        { STR("New &Project..."), STR(""), APP_CMD_ADD_PROJECT, unless_loaded, 0, 0 },
        { STR("New &Item..."), STR("Ctrl+Shift+A"), APP_CMD_ADD_ITEM, unless_loaded, 0, 0 },
        { STR("&Reference..."), STR(""), APP_CMD_ADD_REFERENCE, unless_loaded, 0, 0 },
    };
    b32 folder = app_folder_open();
    const UiMenuItem file_items[] = {
        { STR("&New"), STR(""), 0, 0, new_items, ARRAY_COUNT(new_items) },
        { STR("A&dd"), STR(""), 0, 0, add_items, ARRAY_COUNT(add_items) },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Open Solution..."), STR("Ctrl+O"), APP_CMD_OPEN_SOLUTION, 0, 0, 0 },
        { STR("Open F&older..."), STR("Ctrl+Shift+Alt+O"), APP_CMD_OPEN_FOLDER, 0, 0, 0 },
        { STR("Open &File..."), STR(""), APP_CMD_OPEN_FILE, 0, 0, 0 },
        { STR("Open &Recent"), STR(""), 0, 0, recent_items, recent_count },
        { STR("Clone Re&pository..."), STR(""), APP_CMD_GIT_CLONE, g_app.git_ready ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { folder ? STR("&Reload Folder") : STR("&Reload Solution"), STR(""), APP_CMD_RELOAD, unless_solution, 0, 0 },
        { STR("Re&build Symbol Index"), STR(""), APP_CMD_REBUILD_INDEX, unless_solution, 0, 0 },
        { folder ? STR("&Close Folder") : STR("&Close Solution"), STR(""), APP_CMD_CLOSE_SOLUTION, unless_solution, 0,
          0 },
        { STR("&Save"), STR("Ctrl+S"), APP_CMD_SAVE, unless_tab, 0, 0 },
        { STR("Save A&ll"), STR("Ctrl+Shift+S"), APP_CMD_SAVE_ALL, app_document_count() ? 0u : (u32)UI_MENU_DISABLED,
          0, 0 },
        { STR("Close &Tab"), STR("Ctrl+W"), APP_CMD_CLOSE_TAB, unless_panel, 0, 0 },
        { STR("Exclude Solution Folders from &Defender..."), STR(""), APP_CMD_DEFENDER_EXCLUDE, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Open &Any File..."), STR("Alt+Shift+O"), APP_CMD_OPEN_ANY_FILE, unless_search, 0, 0 },
        { STR("Go To &Symbol..."), STR("Alt+Shift+S"), APP_CMD_GOTO_SYMBOL, unless_search, 0, 0 },
        { STR("Toggle &Header/Source File"), STR("Alt+O"), APP_CMD_TOGGLE_HEADER_SOURCE, unless_cpp, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("E&xit"), STR("Alt+F4"), APP_CMD_EXIT, 0, 0, 0 },
    };
    u32 unless_undo = edited && edited->editor.undo_position > 0 ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_redo = edited && edited->editor.undo_position < edited->editor.undo_count ? 0u : (u32)UI_MENU_DISABLED;
    const UiMenuItem intellisense_items[] = {
        { STR("List &Members"), STR("Ctrl+J"), APP_CMD_LIST_MEMBERS, unless_tab, 0, 0 },
        { STR("&Parameter Info"), STR("Ctrl+Shift+Space"), APP_CMD_PARAMETER_INFO, unless_tab, 0, 0 },
        { STR("Complete &Word"), STR("Ctrl+Space"), APP_CMD_COMPLETE_WORD, unless_tab, 0, 0 },
        { STR("&Quick Actions and Refactorings..."), STR("Alt+Enter"), APP_CMD_QUICK_ACTIONS, unless_tab, 0, 0 },
    };
    const UiMenuItem edit_items[] = {
        { STR("&Undo"), STR("Ctrl+Z"), APP_CMD_UNDO, unless_undo, 0, 0 },
        { STR("&Redo"), STR("Ctrl+Y"), APP_CMD_REDO, unless_redo, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Cu&t"), STR("Ctrl+X"), APP_CMD_CUT, unless_tab, 0, 0 },
        { STR("&Copy"), STR("Ctrl+C"), APP_CMD_COPY, 0, 0, 0 },
        { STR("&Paste"), STR("Ctrl+V"), APP_CMD_PASTE, unless_tab, 0, 0 },
        { STR("Select &All"), STR("Ctrl+A"), APP_CMD_SELECT_ALL, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Find..."), STR("Ctrl+F"), APP_CMD_FIND, unless_tab, 0, 0 },
        { STR("Find &Next"), STR("F3"), APP_CMD_FIND_NEXT, unless_tab, 0, 0 },
        { STR("Find Pre&vious"), STR("Shift+F3"), APP_CMD_FIND_PREVIOUS, unless_tab, 0, 0 },
        { STR("Find in F&iles..."), STR("Ctrl+Shift+F"), APP_CMD_FIND_IN_FILES, unless_search, 0, 0 },
        { STR("Find All Re&ferences"), STR("Alt+Shift+F"), APP_CMD_FIND_REFERENCES_AT, unless_search, 0, 0 },
        { STR("Rena&me..."), STR("Alt+Shift+R"), APP_CMD_RENAME, app_can_rename() ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("&Go To Definition"), STR("F12"), APP_CMD_GO_TO_DEFINITION, unless_definition, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("I&ntelliSense"), STR(""), 0, 0, intellisense_items, ARRAY_COUNT(intellisense_items) },
    };
    b32 every_view = 1;
    for (u32 v = 0; v < APP_EXPLORER_VIEWS; ++v) {
        if (dock_find(&g_app.dock, APP_PANEL_EXPLORER, v) == INVALID_INDEX) every_view = 0;
    }
    b32 statistics = dock_find(&g_app.dock, APP_PANEL_STATISTICS, 0) != INVALID_INDEX;
    const UiMenuItem view_items[] = {
        { STR("Solution E&xplorer"), STR("Ctrl+Alt+L"), APP_CMD_SHOW_EXPLORER, 0, 0, 0 },
        { STR("&New Solution Explorer View"), STR(""), APP_CMD_NEW_EXPLORER, every_view ? (u32)UI_MENU_DISABLED : 0u,
          0, 0 },
        { STR("Error List"), STR(""), APP_CMD_SHOW_ERROR_LIST, 0, 0, 0 },
        { STR("O&utput"), STR("Ctrl+Alt+O"), APP_CMD_SHOW_OUTPUT, 0, 0, 0 },
        { STR("&Terminal"), STR("Ctrl+`"), APP_CMD_SHOW_TERMINAL, 0, 0, 0 },
        { STR("&Find Results"), STR(""), APP_CMD_SHOW_FIND_RESULTS, unless_search, 0, 0 },
        { STR("&Git Changes"), STR(""), APP_CMD_GIT_CHANGES,
          g_app.git_ready && g_app.git_state.found ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Navigate &Backward"), STR("Mouse Back"), APP_CMD_NAVIGATE_BACKWARD,
          dock_history_can_step(&g_app.dock, -1) ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("Navigate For&ward"), STR("Mouse Forward"), APP_CMD_NAVIGATE_FORWARD,
          dock_history_can_step(&g_app.dock, 1) ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("Next Docu&ment"), STR("Ctrl+Tab"), APP_CMD_NEXT_DOCUMENT,
          g_app.dock.recent_count > 1 ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("Pre&vious Document"), STR("Ctrl+Shift+Tab"), APP_CMD_PREVIOUS_DOCUMENT,
          g_app.dock.recent_count > 1 ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Expand All"), STR(""), APP_CMD_EXPAND_ALL, unless_loaded, 0, 0 },
        { STR("&Collapse All"), STR(""), APP_CMD_COLLAPSE_ALL, unless_loaded, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Zoom &In"), STR("Ctrl++"), APP_CMD_ZOOM_IN, 0, 0, 0 },
        { STR("Zoom &Out"), STR("Ctrl+-"), APP_CMD_ZOOM_OUT, 0, 0, 0 },
        { STR("&Reset Zoom"), STR("Ctrl+0"), APP_CMD_ZOOM_RESET, 0, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Renderer &Statistics"), STR(""), APP_CMD_STATISTICS, statistics ? (u32)UI_MENU_CHECKED : 0u, 0, 0 },
        { STR("&Dark Mode"), STR(""), APP_CMD_DARK_MODE, ui->light ? 0u : (u32)UI_MENU_CHECKED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("Reset &Layout"), STR(""), APP_CMD_RESET_LAYOUT, 0, 0, 0 },
    };
    // Build.
    Solution* build_sol = app_build_solution();
    String startup = build_sol && g_app.build_selection.project < build_sol->project_count
                         ? build_sol->projects[g_app.build_selection.project].name
                         : STR("Startup Project");
    char build_label[BUILD_NAME_CAPACITY + 16], rebuild_label[BUILD_NAME_CAPACITY + 16], clean_label[BUILD_NAME_CAPACITY + 16];
    int build_n = snprintf(build_label, sizeof(build_label), "&Build %.*s", (int)MIN(startup.len, 200u), startup.data);
    int rebuild_n = snprintf(rebuild_label, sizeof(rebuild_label), "&Rebuild %.*s", (int)MIN(startup.len, 200u), startup.data);
    int clean_n = snprintf(clean_label, sizeof(clean_label), "&Clean %.*s", (int)MIN(startup.len, 200u), startup.data);
    b32 build_busy = g_app.build_ready && build_runner_busy(&g_app.build);
    b32 program_running = g_app.build_ready && build_runner_program_running(&g_app.build);
    u32 unless_build = app_build_possible() ? 0u : (u32)UI_MENU_DISABLED;
    const UiMenuItem build_items[] = {
        { STR("Start &Debugging (raddbg)"), STR("F5"), APP_CMD_BUILD_DEBUG,
          g_app.debugger[0] ? unless_build : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("&Start Without Debugging"), STR("Ctrl+F5"), APP_CMD_BUILD_START, unless_build, 0, 0 },
        { STR("Toggle Brea&kpoint (raddbg)"), STR("F9"), APP_CMD_TOGGLE_BREAKPOINT,
          g_app.debugger_following && app_active_document() ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { str_make(build_label, (u32)MAX(build_n, 0)), STR("Ctrl+Shift+B"), APP_CMD_BUILD, unless_build, 0, 0 },
        { str_make(rebuild_label, (u32)MAX(rebuild_n, 0)), STR(""), APP_CMD_BUILD_REBUILD, unless_build, 0, 0 },
        { str_make(clean_label, (u32)MAX(clean_n, 0)), STR(""), APP_CMD_BUILD_CLEAN, unless_build, 0, 0 },
        { build_busy ? STR("Cance&l Build") : STR("S&top Program"), STR("Shift+F5"), APP_CMD_BUILD_STOP,
          build_busy || program_running ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
        { STR("&Output"), STR("Ctrl+Alt+O"), APP_CMD_SHOW_OUTPUT, 0, 0, 0 },
        { STR("Error L&ist"), STR(""), APP_CMD_SHOW_ERROR_LIST, 0, 0, 0 },
        { STR("Ne&xt Error"), STR("F8"), APP_CMD_NEXT_ERROR, g_app.error_located ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
        { STR("Pre&vious Error"), STR("Shift+F8"), APP_CMD_PREVIOUS_ERROR,
          g_app.error_located ? 0u : (u32)UI_MENU_DISABLED, 0, 0 },
    };
    // Git: what the repository holding the solution allows now.
    const GitState* git = &g_app.git_state;
    const GitReport* git_report = &g_app.git_report;
    b32 git_busy = g_app.git_ready && git_worker_busy(&g_app.git);
    u32 unless_git = g_app.git_ready ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_fetch = g_app.git_ready && !git_op_check(GIT_OP_FETCH, git, STR("")) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_pull = g_app.git_ready && !git_op_check(GIT_OP_PULL, git, STR("")) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_push = g_app.git_ready && !git_op_check(GIT_OP_PUSH, git, STR("")) ? 0u : (u32)UI_MENU_DISABLED;
    u32 unless_repo = g_app.git_ready && git->found ? 0u : (u32)UI_MENU_DISABLED;
    char account_label[GIT_NAME_CAPACITY + 32];
    int account_n = git_report->account_count
                        ? snprintf(account_label, sizeof(account_label), "Signed In to GitHub as %s", git_report->accounts[0])
                        : 0;
    UiMenuItem git_items[24];
    u32 git_count = 0;
    app_menu_item(&git_items[git_count++], STR("Clo&ne Repository..."), APP_CMD_GIT_CLONE, unless_git);
    app_menu_item(&git_items[git_count++], STR("Create &Git Repository..."), APP_CMD_GIT_CREATE,
                  app_git_can_publish() ? 0u : (u32)UI_MENU_DISABLED);
    app_menu_item(&git_items[git_count++], STR(""), 0, UI_MENU_SEPARATOR);
    app_menu_item(&git_items[git_count++], STR("&Fetch"), APP_CMD_GIT_FETCH, unless_fetch);
    app_menu_item(&git_items[git_count++], STR("&Pull"), APP_CMD_GIT_PULL, unless_pull);
    app_menu_item(&git_items[git_count++], STR("P&ush"), APP_CMD_GIT_PUSH, unless_push);
    app_menu_item(&git_items[git_count++], STR("&Sync (Pull then Push)"), APP_CMD_GIT_SYNC, unless_push);
    app_menu_item(&git_items[git_count++], STR(""), 0, UI_MENU_SEPARATOR);
    app_menu_item(&git_items[git_count], STR("Switch &Branch"), 0, unless_repo);
    git_items[git_count].children = g_app.git_branch_items;
    git_items[git_count++].child_count = g_app.git_branch_item_count;
    app_menu_item(&git_items[git_count++], STR("Git C&hanges"), APP_CMD_GIT_CHANGES, unless_repo);
    app_menu_item(&git_items[git_count++], STR("Compare with Re&mote"), APP_CMD_GIT_COMPARE, unless_repo);
    app_menu_item(&git_items[git_count++], STR("&Refresh"), APP_CMD_GIT_REFRESH, unless_repo);
    app_menu_item(&git_items[git_count++], STR("&Cancel"), APP_CMD_GIT_CANCEL, git_busy ? 0u : (u32)UI_MENU_DISABLED);
    app_menu_item(&git_items[git_count++], STR(""), 0, UI_MENU_SEPARATOR);
    if (account_n > 0) {
        app_menu_item(&git_items[git_count++], str_make(account_label, MIN((u32)account_n, (u32)sizeof(account_label) - 1)),
                      0, UI_MENU_DISABLED | UI_MENU_CHECKED);
        app_menu_item(&git_items[git_count++], STR("Sign &Out of GitHub"), APP_CMD_GIT_SIGN_OUT_BASE, unless_git);
    } else {
        app_menu_item(&git_items[git_count++], STR("Sign &In to GitHub..."), APP_CMD_GIT_SIGN_IN, unless_git);
    }
    app_menu_item(&git_items[git_count++], STR(""), 0, UI_MENU_SEPARATOR);
    app_menu_item(&git_items[git_count++], STR("Git &Output"), APP_CMD_SHOW_OUTPUT, 0);
    // Help: updates, then About.
    const UpdateReport* up = &g_app.update_report;
    u32 unless_update = g_app.update_ready ? 0u : (u32)UI_MENU_DISABLED;
    static const String frequency_labels[UPDATE_FREQUENCY_COUNT] = {
        STR("&Only When Asked"), STR("On &Launch"), STR("On Launch and &Hourly"), STR("On Launch and Every &Minute"),
    };
    UiMenuItem frequency_items[UPDATE_FREQUENCY_COUNT];
    for (u32 i = 0; i < UPDATE_FREQUENCY_COUNT; ++i) {
        app_menu_item(&frequency_items[i], frequency_labels[i], APP_CMD_UPDATE_FREQUENCY_BASE + i,
                      unless_update | (up->frequency == i ? (u32)UI_MENU_CHECKED : 0u));
    }
    char update_account[UPDATE_LOGIN_CAPACITY + 48];
    int update_account_n = snprintf(update_account, sizeof(update_account), "Signed In to GitHub%s%s",
                                    up->login[0] ? " as " : "", up->login);
    UiMenuItem help_items[10];
    u32 help_count = 0;
    app_menu_item(&help_items[help_count++], STR("Check for &Updates"), APP_CMD_UPDATE_CHECK,
                  g_app.update_ready && !app_update_busy(up) ? 0u : (u32)UI_MENU_DISABLED);
    if (g_app.update_ready && (up->status == UPDATE_STATUS_READY || up->install_done)) {
        app_menu_item(&help_items[help_count++], STR("&Restart to Update"), APP_CMD_UPDATE_RESTART, 0);
    }
    app_menu_item(&help_items[help_count], STR("Check &Automatically"), 0, unless_update);
    help_items[help_count].children = frequency_items;
    help_items[help_count++].child_count = UPDATE_FREQUENCY_COUNT;
    if (up->signed_in) {
        app_menu_item(&help_items[help_count++],
                      str_make(update_account, (u32)MIN(MAX(update_account_n, 0), (int)sizeof(update_account) - 1)), 0,
                      UI_MENU_DISABLED | UI_MENU_CHECKED);
        app_menu_item(&help_items[help_count++], STR("Sign &Out of Updates"), APP_CMD_UPDATE_SIGN_OUT, unless_update);
    } else {
        app_menu_item(&help_items[help_count++], STR("&Sign In to GitHub for Updates..."), APP_CMD_UPDATE_SIGN_IN,
                      unless_update);
    }
    if (g_app.update_ready && up->offer_install) {
        app_menu_item(&help_items[help_count++], STR("&Install for This User"), APP_CMD_UPDATE_INSTALL,
                      app_update_busy(up) ? (u32)UI_MENU_DISABLED : 0u);
    }
    app_menu_item(&help_items[help_count++], STR(""), 0, UI_MENU_SEPARATOR);
    app_menu_item(&help_items[help_count++], STR("&About Jooballin IDE"), APP_CMD_ABOUT, 0);
    const UiMenu menus[] = {
        { STR("&File"), file_items, ARRAY_COUNT(file_items) },
        { STR("&Edit"), edit_items, ARRAY_COUNT(edit_items) },
        { STR("&View"), view_items, ARRAY_COUNT(view_items) },
        { STR("&Git"), git_items, git_count },
        { STR("&Build"), build_items, ARRAY_COUNT(build_items) },
        { STR("&Help"), help_items, help_count },
    };

    // The finder floats over everything (except menus) and takes the keys first.
    app_finder(ui, screen);

    UiRect rest = screen;
    UiRect title_bar = ui_cut_top(&rest, m->title_height);
    String name = ws->path[0] ? path_file_name(str_cstr(ws->path)) : STR("");
    AppDocument* active = app_active_document();
    if (!name.len && active) name = path_file_name(str_cstr(active->path));
    char title[512];
    const char* changed = app_any_unsaved() ? " *" : "";
    int title_length = name.len ? snprintf(title, sizeof(title), "%.*s%s - Jooballin IDE", (int)MIN(name.len, 400u),
                                           name.data, changed)
                                : snprintf(title, sizeof(title), "Jooballin IDE");
    u32 menu_command = 0;
    u32 action = ui_title_bar(ui, title_bar, str_make(title, (u32)MAX(title_length, 0)), menus, ARRAY_COUNT(menus),
                              &menu_command);
    if (menu_command) command = menu_command;
    if (action == UI_CHROME_MINIMIZE) command = APP_CMD_MINIMIZE;
    else if (action == UI_CHROME_MAXIMIZE) command = APP_CMD_MAXIMIZE;
    else if (action == UI_CHROME_RESTORE) command = APP_CMD_RESTORE;
    else if (action == UI_CHROME_CLOSE) command = APP_CMD_CLOSE;

    u32 tool_command = app_toolbar(ui, ui_cut_top(&rest, app_toolbar_height(m)));
    if (tool_command) command = tool_command;
    u32 status_command = app_status(ui, ui_cut_bottom(&rest, m->status_height));
    if (status_command) command = status_command;
    u32 dock_command = app_dock_area(ui, rest, 0);
    if (dock_command) command = dock_command;

    static const String ok[] = { STR("OK") };
    if (g_app.create.open) {
        u32 create_command = g_app.create_kind == APP_CREATE_CLONE             ? app_clone_frame(ui)
                             : g_app.create_kind == APP_CREATE_PUBLISH         ? app_publish_frame(ui)
                             : g_app.create_kind == SCAFFOLD_ITEM              ? app_add_item_frame(ui)
                             : g_app.create_kind == SCAFFOLD_PACKAGE_REFERENCE ? app_add_reference_frame(ui)
                             : g_app.create_kind == SCAFFOLD_PROJECT_REFERENCE ? app_add_project_reference_frame(ui)
                                                                               : app_create_frame(ui);
        if (create_command) command = create_command;
    } else if (g_app.update_dialog.open) {
        const UpdateReport* report = &g_app.update_report;
        char status[UPDATE_LOGIN_CAPACITY + 64];
        int status_n = !report->signed_in ? snprintf(status, sizeof(status), "Not signed in.")
                       : report->login[0] ? snprintf(status, sizeof(status), "Signed in to GitHub as %s.", report->login)
                                          : snprintf(status, sizeof(status), "Signed in to GitHub.");
        UiUpdateText text;
        memset(&text, 0, sizeof(text));
        text.repository = STR(JOOBALLIN_UPDATE_REPOSITORY);
        text.status = str_make(status, (u32)MIN(MAX(status_n, 0), (int)sizeof(status) - 1));
        text.message = str_cstr(report->message);
        text.code = str_cstr(report->user_code);
        text.browser = report->device_flow;
        text.signed_in = report->signed_in;
        text.busy = !g_app.update_ready || app_update_busy(report);
        u32 chosen = ui_update_dialog(ui, ui_id(ui, STR("update sign in")), &g_app.update_dialog, &text);
        if (chosen == UI_UPDATE_BROWSER) app_update_post(UPDATE_OP_DEVICE_START, STR(""));
        if (chosen == UI_UPDATE_OPEN_PAGE) app_update_post(UPDATE_OP_OPEN_PAGE, STR(""));
        if (chosen == UI_UPDATE_SIGN_OUT) app_update_post(UPDATE_OP_SIGN_OUT, STR(""));
        if (chosen == UI_UPDATE_COPY_CODE && ui->clipboard_set) ui->clipboard_set(ui->clipboard_user, text.code);
        if (chosen == UI_UPDATE_USE_TOKEN) {
            // The token goes to the updater's thread and leaves the dialog.
            app_update_post(UPDATE_OP_SET_TOKEN, str_trim(ui_text_field_string(&g_app.update_dialog.token)));
            ui_update_dialog_clear_token(&g_app.update_dialog);
        }
    } else if (g_app.about_open) {
        char about[256];
        u32 build = JOOBALLIN_VERSION;
        int about_n = build ? snprintf(about, sizeof(about), "Jooballin IDE\nVersion %u (%.7s)\n\n", build,
                                       JOOBALLIN_COMMIT)
                            : snprintf(about, sizeof(about), "Jooballin IDE\nLocal build (it never updates itself)\n\n");
        if (about_n > 0 && about_n < (int)sizeof(about)) {
            about_n += snprintf(about + about_n, sizeof(about) - (u32)about_n,
                                "Everything here is drawn by the IDE's own renderer, font rasterizer and user "
                                "interface.");
        }
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("about")), STR("About Jooballin IDE"),
                                    str_make(about, (u32)MIN(MAX(about_n, 0), (int)sizeof(about) - 1)), ok, 1, 0);
        if (chosen) g_app.about_open = 0;
    } else if (g_app.prompt_open) {
        static const String answers[] = { STR("Save"), STR("Don't Save"), STR("Cancel") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("unsaved")), STR("Unsaved Changes"), str_cstr(g_app.prompt_text),
                                    answers, 3, 2);
        if (chosen) app_answer_unsaved(chosen);
    } else if (g_app.defender_open) {
        static const String yes_no[] = { STR("Yes"), STR("No") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("defender")), STR("Speed up indexing"),
                                    str_cstr(g_app.defender_text), yes_no, 2, 0);
        if (chosen) {
            g_app.defender_open = 0;
            // Elevation shows a system dialog: run it from the message loop.
            if (chosen == 1) command = APP_CMD_DEFENDER_RUN;
            else if (g_app.defender_unprompted) app_defender_decline();
        }
    } else if (g_app.git_undo_open) {
        // Cancel is the default: Enter never throws work away.
        b32 untracked = g_app.git_undo_arg[0] == 'U';
        const String undo_answers[] = { untracked ? STR("Delete") : STR("Undo Changes"), STR("Cancel") };
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("git undo")), STR("Undo Changes"), str_cstr(g_app.git_undo_text),
                                    undo_answers, 2, 1);
        if (chosen) {
            g_app.git_undo_open = 0;
            if (chosen == 1) app_git_command(GIT_OP_UNDO, str_cstr(g_app.git_undo_arg));
        }
    } else if (g_app.delete_open) {
        static const String delete_labels[] = { STR("Cancel"), STR("Remove"), STR("Delete") };
        String buttons[3];
        u32 button_count = MIN(g_app.delete_choice_count, 3u);
        for (u32 i = 0; i < button_count; ++i) buttons[i] = delete_labels[MIN(g_app.delete_choices[i], 2u)];
        // Enter deletes (the Recycle Bin can give the file back), or removes
        // a project; Escape cancels.
        u32 default_button = button_count >= 2 ? button_count - 2 : 0;
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("delete")), STR("Jooballin IDE"), str_cstr(g_app.delete_text),
                                    buttons, button_count, default_button);
        if (chosen) {
            g_app.delete_open = 0;
            g_app.delete_chosen = chosen <= button_count ? g_app.delete_choices[chosen - 1] : (u32)APP_DELETE_CANCEL;
            if (g_app.delete_chosen != APP_DELETE_CANCEL) command = APP_CMD_DELETE_RUN;
        }
    } else if (g_app.error_open) {
        u32 chosen = ui_message_box(ui, ui_id(ui, STR("error")), STR("Jooballin IDE"), str_cstr(g_app.error_text), ok,
                                    1, 0);
        if (chosen) g_app.error_open = 0;
    }

    u32 shortcut = app_shortcuts(ui);
    if (shortcut) command = shortcut;
    // A change on disk that waited for a dialog reloads once it is closed.
    if (!command && g_app.watch_pending && workspace_ready(ws) && !ws->thread_running && !g_app.create.open &&
        !g_app.prompt_open && !g_app.error_open) {
        command = APP_CMD_RELOAD_CHANGED;
    }
    return command;
}

// Shortcuts get the keys nothing else used (in every window).
static u32 app_shortcuts(Ui* ui) {
    u32 command = 0;
    app_end_document_cycle();
    if (ui_key(ui, 'O', UI_MOD_CTRL)) command = APP_CMD_OPEN_SOLUTION;
    if (ui_key(ui, 'O', UI_MOD_CTRL | UI_MOD_SHIFT | UI_MOD_ALT)) command = APP_CMD_OPEN_FOLDER;
    if (ui_key(ui, 'W', UI_MOD_CTRL)) command = APP_CMD_CLOSE_TAB;
    if (ui_key(ui, UI_KEY_BACK, 0)) command = APP_CMD_NAVIGATE_BACKWARD;
    if (ui_key(ui, UI_KEY_FORWARD, 0)) command = APP_CMD_NAVIGATE_FORWARD;
    if (ui_key(ui, UI_KEY_TAB, UI_MOD_CTRL)) command = APP_CMD_NEXT_DOCUMENT;
    if (ui_key(ui, UI_KEY_TAB, UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_PREVIOUS_DOCUMENT;
    if (ui_key(ui, 'O', UI_MOD_ALT | UI_MOD_SHIFT)) command = APP_CMD_OPEN_ANY_FILE;
    if (ui_key(ui, 'O', UI_MOD_ALT)) command = APP_CMD_TOGGLE_HEADER_SOURCE;
    if (ui_key(ui, 'S', UI_MOD_ALT | UI_MOD_SHIFT)) command = APP_CMD_GOTO_SYMBOL;
    if (ui_key(ui, 'F', UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_FIND_IN_FILES;
    if (ui_key(ui, 'F', UI_MOD_ALT | UI_MOD_SHIFT)) command = APP_CMD_FIND_REFERENCES_AT;
    if (ui_key(ui, 'R', UI_MOD_ALT | UI_MOD_SHIFT)) command = APP_CMD_RENAME;
    // Visual Studio's Ctrl+R, Ctrl+R chord renames too; any other key in
    // between cancels it.
    {
        const UiInput* input = &ui->vp->input;
        b32 other = 0;
        for (u32 i = 0; i < input->key_count; ++i) {
            const UiKeyEvent* e = &input->keys[i];
            if (!(e->key == 'R' && e->modifiers == UI_MOD_CTRL)) other = 1;
        }
        if (ui_key(ui, 'R', UI_MOD_CTRL)) {
            if (g_app.rename_chord && !other) command = APP_CMD_RENAME;
            g_app.rename_chord = command == APP_CMD_RENAME ? 0 : 1;
        } else if (other) {
            g_app.rename_chord = 0;
        }
    }
    // F12 as in Visual Studio (Alt+G opens the Git menu, as there).
    if (ui_key(ui, UI_KEY_F1 + 11, 0)) command = APP_CMD_GO_TO_DEFINITION;
    if (ui_key(ui, 'S', UI_MOD_CTRL)) command = APP_CMD_SAVE;
    if (ui_key(ui, 'S', UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_SAVE_ALL;
    if (ui_key(ui, 'N', UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_NEW_SOLUTION;
    if (ui_key(ui, 'A', UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_ADD_ITEM;
    if (ui_key(ui, 'F', UI_MOD_CTRL)) command = APP_CMD_FIND;
    if (ui_key(ui, UI_KEY_F1 + 2, 0)) command = APP_CMD_FIND_NEXT;
    if (ui_key(ui, UI_KEY_F1 + 2, UI_MOD_SHIFT)) command = APP_CMD_FIND_PREVIOUS;
    if (ui_key(ui, UI_KEY_ESCAPE, 0) && g_app.find_open) app_close_find();
    if (ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL) || ui_key(ui, UI_KEY_PLUS, UI_MOD_CTRL | UI_MOD_SHIFT)) {
        command = APP_CMD_ZOOM_IN;
    }
    if (ui_key(ui, UI_KEY_MINUS, UI_MOD_CTRL)) command = APP_CMD_ZOOM_OUT;
    if (ui_key(ui, '0', UI_MOD_CTRL)) command = APP_CMD_ZOOM_RESET;
    if (ui_key(ui, 'L', UI_MOD_CTRL | UI_MOD_ALT)) command = APP_CMD_SHOW_EXPLORER;
    if (ui_key(ui, UI_KEY_F1 + 4, UI_MOD_CTRL)) command = APP_CMD_BUILD_START;
    if (ui_key(ui, UI_KEY_F1 + 4, 0)) command = APP_CMD_BUILD_DEBUG;
    if (ui_key(ui, UI_KEY_F1 + 8, 0)) command = APP_CMD_TOGGLE_BREAKPOINT;
    if (ui_key(ui, UI_KEY_F1 + 7, 0)) command = APP_CMD_NEXT_ERROR;
    if (ui_key(ui, UI_KEY_F1 + 7, UI_MOD_SHIFT)) command = APP_CMD_PREVIOUS_ERROR;
    if (ui_key(ui, UI_KEY_F1 + 4, UI_MOD_SHIFT)) command = APP_CMD_BUILD_STOP;
    if (ui_key(ui, 'B', UI_MOD_CTRL | UI_MOD_SHIFT)) command = APP_CMD_BUILD;
    if (ui_key(ui, 'O', UI_MOD_CTRL | UI_MOD_ALT)) command = APP_CMD_SHOW_OUTPUT;
    if (ui_key(ui, UI_KEY_BACKQUOTE, UI_MOD_CTRL)) command = APP_CMD_SHOW_TERMINAL;
    return command;
}

// ---------------------------------------------------------------------------
// Live symbols: what an open source document says goes to the symbol index
// a moment after typing (APP_TIMER_LIVE), so symbols, Find All References,
// colors and completion follow edits without a save. Files other programs
// change come from the source watcher's thread straight to the index.

// Whether the index should get a newer text of `doc`.
static b32 app_live_wanted(const AppDocument* doc) {
    return doc->used && doc->path[0] && !app_read_only(doc) && doc->live_version != doc->editor.version;
}

// Posts the documents the index is behind on. Runs on the timer until every
// one was taken and the index has scanned them.
static void app_live_post(void) {
    b32 pending = 0;
    if (g_app.search_ready && workspace_ready(&g_app.workspace)) {
        SearchIndex* index = &g_app.search;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            AppDocument* doc = &g_app.documents[i];
            if (!app_live_wanted(doc)) continue;
            String path = str_cstr(doc->path);
            String text = editor_text(&doc->editor);
            if (search_file_index(index, path) == INVALID_INDEX ||
                source_language_from_path(path) == SOURCE_NONE || text.len > SEARCH_LIVE_TEXT_BYTES) {
                // Not a source file of the index, or too large to follow while it is edited.
                doc->live_version = doc->editor.version;
                continue;
            }
            if (search_live_text(index, path, text)) {
                doc->live_version = doc->editor.version;
                doc->live_text = 1;
            } else {
                pending = 1;   // every text slot is taken, or indexing runs: the next tick tries again
            }
        }
        SearchProgress progress;
        memset(&progress, 0, sizeof(progress));
        search_progress(index, &progress);
        if (progress.live_pending) pending = 1;
        // Colors follow the names the live thread published.
        if (atomic_load_u32(&index->names_version) != g_app.names_seen) app_dirty();
    }
    if (!pending && g_app.live_timer && g_app.window.hwnd) {
        KillTimer(g_app.window.hwnd, APP_TIMER_LIVE);
        g_app.live_timer = 0;
    }
}

// Every frame: starts the timer when a document changed, and posts every
// edited document again when the index dropped the texts it had (a new
// solution, or the index started over).
static void app_live_poll(void) {
    if (!g_app.search_ready) return;
    u32 generation = search_live_generation(&g_app.search);
    if (generation != g_app.live_generation) {
        g_app.live_generation = generation;
        for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
            AppDocument* doc = &g_app.documents[i];
            if (!doc->used || (!doc->live_text && !editor_dirty(&doc->editor))) continue;
            doc->live_text = 0;
            // A version the text already had (versions only grow), so the next edit cannot match it.
            doc->live_version = doc->editor.version - 1;
        }
    }
    // The index's files are others: watch their folders.
    u32 files = search_files_generation(&g_app.search);
    if (files != g_app.files_generation) {
        g_app.files_generation = files;
        if (g_app.source_watch_ready) source_watch_update(&g_app.source_watch);
    }
    if (g_app.live_timer || !g_app.window.hwnd) return;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        if (!app_live_wanted(&g_app.documents[i])) continue;
        g_app.live_timer = SetTimer(g_app.window.hwnd, APP_TIMER_LIVE, APP_LIVE_TIMER_MS, 0) != 0;
        break;
    }
}

static void app_frame(Win32Window* window, void* user) {
    u32 index = (u32)(uintptr_t)user;
    u64 start = platform_ticks();
    Arena* frame = ui_memory_next_frame(&g_app.ui_memory);
    glyph_atlas_begin_frame(&g_app.atlas);
    Ui* ui = &g_app.ui;
    if (!ui_begin_frame(ui, &window->viewport, &g_app.atlas, &g_app.ui_memory.scratch, frame, APP_QUAD_CAPACITY)) {
        return;
    }
    // Index threads enter declared names as they publish them (the index
    // timer keeps frames coming while they do); documents color again when
    // the names changed.
    app_live_poll();
    if (g_app.search_ready) {
        u32 names = atomic_load_u32(&g_app.search.names_version);
        if (names != g_app.names_seen) {
            g_app.names_seen = names;
            ++g_app.symbols_epoch;
        }
    }
    UiRect screen = ui_rect(0.0f, 0.0f, window->viewport.width, window->viewport.height);
    u32 command = index == 0 ? app_build_ui(ui, screen) : app_build_float(ui, screen, index);
    app_debugger_follow();
    u32 quads = 0;
    b32 overflowed = 0;
    for (u32 i = 0; i < UI_LAYER_COUNT; ++i) {
        quads += ui->layers[i].quad_count;
        if (ui->layers[i].overflowed) overflowed = 1;
    }
    const DrawList* const* lists = ui_end_frame(ui);
    u64 built = platform_ticks();
    RenderResult result = renderer_draw_lists(g_app.renderer, window->surface, lists, UI_LAYER_COUNT, &g_app.atlas,
                                              ui->colors.background, 1);
    u64 done = platform_ticks();
    if (index == 0) {
        g_app.build_ms = platform_ticks_to_ms(built - start);
        g_app.submit_ms = platform_ticks_to_ms(done - built);
        g_app.quads = quads;
        g_app.overflowed = overflowed;
        g_app.frame_bytes = frame->used;
    }
    if (result == RENDER_OCCLUDED) {
        window->occluded = 1;
    } else if (result == RENDER_DEVICE_LOST) {
        // The atlas is uploaded again in full by the recreated device.
        if (renderer_recover(g_app.renderer)) window->dirty = 1;
        else window->render_failed = 1;
    } else if (result == RENDER_FAILED) {
        window->render_failed = 1;
    }
    // This build started: an update's trial is over (update.h).
    if (index == 0 && result == RENDER_OK && g_app.update_ready && !g_app.update_started) {
        g_app.update_started = 1;
        update_worker_post(&g_app.update, UPDATE_OP_STARTED, STR(""));
    }
    app_post_command(command);
    // Opening, closing, moving or activating a tab saves the tabs (on the
    // session thread); an unchanged layout costs one comparison.
    app_session_track();
    // The layout gained or lost a floating window.
    for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
        if ((g_app.dock.window_used[i] != 0) != (g_app.floats[i].hwnd != 0)) app_post_sync();
    }
}

// Messages of floating windows.
static b32 app_float_hook(Win32Window* window, u32 index, UINT message, LRESULT* result) {
    switch (message) {
    case WM_CLOSE:
        app_close_window(index);
        *result = 0;
        return 1;
    case WM_MOVING: {
        POINT pt;
        GetCursorPos(&pt);
        app_float_move(index, pt);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        app_float_move_end(index);
        return 0;
    case WM_WINDOWPOSCHANGED:
        // The layout remembers where the window is.
        if (window->hwnd && !IsIconic(window->hwnd) && !IsZoomed(window->hwnd) && g_app.dock.window_used[index]) {
            RECT r;
            GetWindowRect(window->hwnd, &r);
            g_app.dock.window_x[index] = r.left;
            g_app.dock.window_y[index] = r.top;
            g_app.dock.window_w[index] = r.right - r.left;
            g_app.dock.window_h[index] = r.bottom - r.top;
        }
        return 0;
    default:
        return 0;
    }
}

static b32 app_hook(Win32Window* window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT* result, void* user) {
    (void)lparam;
    u32 index = (u32)(uintptr_t)user;
    if (index != 0) return app_float_hook(window, index, message, result);
    switch (message) {
    case APP_WM_SYNC_WINDOWS:
        app_sync_windows();
        *result = 0;
        return 1;
    case APP_WM_COMMAND:
        app_execute((u32)wparam);
        *result = 0;
        return 1;
    case APP_WM_WORKSPACE:
        app_poll_workspace();
        *result = 0;
        return 1;
    case APP_WM_BUILD:
        app_build_poll();
        *result = 0;
        return 1;
    case APP_WM_TERMINAL:
        app_terminal_poll();
        *result = 0;
        return 1;
    case APP_WM_COUNTERPART:
        app_counterpart_poll();
        *result = 0;
        return 1;
    case APP_WM_ITEM_NAMES:
        app_item_names_poll();
        *result = 0;
        return 1;
    case APP_WM_FOLDER_PICKED:
        app_folder_picker_poll();
        *result = 0;
        return 1;
    case APP_WM_REVEAL:
        app_reveal_poll();
        *result = 0;
        return 1;
    case APP_WM_RENAME:
        app_rename_poll();
        *result = 0;
        return 1;
    case APP_WM_JUMP_LIST:
        app_jump_list_poll();
        *result = 0;
        return 1;
    case APP_WM_DOTNET_COLORS:
        app_dotnet_colors_poll();
        *result = 0;
        return 1;
    case APP_WM_DEFINITION:
        app_definition_poll();
        *result = 0;
        return 1;
    case APP_WM_ICONS:
        app_dirty();
        *result = 0;
        return 1;
    case APP_WM_WATCH:
        app_watch_poll();
        *result = 0;
        return 1;
    case APP_WM_GIT:
        app_git_poll();
        *result = 0;
        return 1;
    case APP_WM_UPDATE:
        app_update_poll();
        *result = 0;
        return 1;
    case APP_WM_SESSION:
        app_session_poll();
        *result = 0;
        return 1;
    case WM_ACTIVATEAPP:
        // Files are checked while the IDE is the active application; coming
        // back checks at once. The window handles the message too. Git run
        // meanwhile (another branch checked out in a terminal) shows too.
        if (g_app.watch_ready) watch_set_active(&g_app.watch, wparam != 0);
        if (wparam && g_app.git_ready && g_app.git_folder[0]) {
            git_worker_post(&g_app.git, GIT_OP_REFRESH, str_cstr(g_app.git_folder), STR(""));
            app_git_changes_auto();
        }
        return 0;
    case WM_TIMER:
        if (wparam == APP_TIMER_EXIT) {
            // The tabs were not saved in time; the process ends anyway.
            if (g_app.exit_pending) app_exit_now();
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_GIT_CHANGES) {
            KillTimer(window->hwnd, APP_TIMER_GIT_CHANGES);
            app_git_changes_auto();
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_LIVE) {
            app_live_post();
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_BUILD) {
            app_build_poll();
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_REFERENCES) {
            // Results stream into the Find Results panel; the timer stops with them.
            if (app_refs_poll()) app_dirty();
            if (!g_app.refs.searching || !workspace_ready(&g_app.workspace)) {
                KillTimer(window->hwnd, APP_TIMER_REFERENCES);
                g_app.refs_timer = 0;
            }
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_COMPLETION) {
            // The frame takes the newest result and stops the timer when none are expected.
            app_dirty();
            *result = 0;
            return 1;
        }
        if (wparam == APP_TIMER_FINDER) {
            // Results stream in from the search thread.
            if (g_app.finder_open && workspace_ready(&g_app.workspace) &&
                (finder_poll(&g_app.finder, &g_app.search) || g_app.finder.searching)) {
                g_app.finder_list.selected = g_app.finder.selected;
                app_dirty();
            }
            *result = 0;
            return 1;
        }
        if (wparam != APP_TIMER_INDEX) return 0;
        app_poll_workspace();
        app_defender_poll();
        if (g_app.search_ready && workspace_ready(&g_app.workspace)) {
            app_defender_check_index();
            SearchProgress progress;
            search_progress(&g_app.search, &progress);
            if (progress.state != SEARCH_STATE_INDEXING && !g_app.defender_process && !g_app.workspace.index_watch) {
                KillTimer(window->hwnd, APP_TIMER_INDEX);
                g_app.index_timer = 0;
            }
        } else if (!g_app.defender_process && g_app.workspace.state != WORKSPACE_LOADING) {
            KillTimer(window->hwnd, APP_TIMER_INDEX);
            g_app.index_timer = 0;
        }
        app_dirty();
        *result = 0;
        return 1;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wparam;
        if (DragQueryFileW(drop, 0, g_app.wide, WORKSPACE_PATH_CAPACITY)) app_open_path(g_app.wide);
        DragFinish(drop);
        *result = 0;
        return 1;
    }
    case WM_CLOSE:
        // Unsaved changes are asked about first; the answer closes again.
        // Then the layout is saved and the process ends as soon as the open
        // tabs are on disk: the OS reclaims memory, threads, handles and
        // windows faster than tearing them down would, and the index cache
        // is only ever replaced whole.
        if (g_app.exit_confirmed || app_check_unsaved(APP_CMD_CLOSE, -1)) {
            app_layout_save();
            app_exit();
        }
        *result = 0;
        return 1;
    default:
        return 0;
    }
}

// ---------------------------------------------------------------------------
// Lifetime.

static void app_error(const wchar_t* text) {
    MessageBoxW(g_app.window.hwnd, text, L"Jooballin IDE", MB_OK | MB_ICONERROR);
}

static u64 app_document_memory(void) {
    u64 editors = (u64)APP_DOCUMENT_SLOTS *
                  (editor_memory_required(APP_EDITOR_TEXT, APP_EDITOR_LINES, APP_EDITOR_UNDO_RECORDS, APP_EDITOR_UNDO_TEXT) +
                   APP_DOCUMENT_PATH + 64);
    u64 welcome = editor_memory_required(sizeof(g_welcome_text), 64, 0, 0);
    u64 kinds = (u64)APP_EDITOR_TEXT * (APP_KINDS_CACHE + 1 + sizeof(wchar_t)) + (APP_KINDS_CACHE + 2) * 64 +
                (u64)WORKSPACE_PATH_CAPACITY * sizeof(wchar_t) + APP_LAYOUT_BYTES + 64;
    u64 build = editor_memory_required(APP_OUTPUT_TEXT, APP_OUTPUT_LINES, 0, 0) + APP_OUTPUT_CHUNK +
                sizeof(BuildRequest) + build_runner_memory_required() +
                ((u64)solution_default_capacity().projects + 2 * APP_BUILD_CONFIGS + BUILD_DIAGNOSTICS_CAPACITY) *
                    sizeof(u32) + 9 * 64;
    u64 diff = 2 * (editor_memory_required(APP_EDITOR_TEXT, APP_EDITOR_LINES, 0, 0) + APP_DOCUMENT_PATH + 2 * 64);
    u64 terminal = terminal_runner_memory_required() +
                   terminal_screen_memory_required(APP_TERMINAL_COLUMNS, APP_TERMINAL_ROWS, APP_TERMINAL_SCROLLBACK) +
                   APP_TERMINAL_CHUNK + APP_TERMINAL_INPUT + APP_DOCUMENT_PATH + 4 * 64;
    return editors + welcome + kinds + build + diff + terminal + git_worker_memory_required() +
           update_worker_memory_required() + KB(64);
}

static b32 app_init_documents(void) {
    Arena* arena = &g_app.memory.permanent;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) {
        AppDocument* doc = &g_app.documents[i];
        doc->path = (char*)arena_push_zero(arena, APP_DOCUMENT_PATH, 64);
        if (!doc->path || !editor_init(&doc->editor, arena, APP_EDITOR_TEXT, APP_EDITOR_LINES, APP_EDITOR_UNDO_RECORDS,
                                       APP_EDITOR_UNDO_TEXT)) {
            return 0;
        }
    }
    // The welcome page is a small read-only document without undo.
    AppDocument* welcome = &g_app.welcome;
    welcome->path = (char*)"Welcome";
    welcome->node = INVALID_INDEX;
    welcome->language = SYNTAX_LANG_PLAIN;
    String text = str_make(g_welcome_text, (u32)sizeof(g_welcome_text) - 1);
    if (!editor_init(&welcome->editor, arena, text.len, 64, 0, 0) || !editor_set_text(&welcome->editor, text)) return 0;
    ui_editor_view_init(&welcome->view);
    // The Output panel: the build's log, read only and without undo.
    AppDocument* output = &g_app.output;
    output->path = (char*)"Output";
    output->node = INVALID_INDEX;
    output->language = SYNTAX_LANG_PLAIN;
    if (!editor_init(&output->editor, arena, APP_OUTPUT_TEXT, APP_OUTPUT_LINES, 0, 0)) return 0;
    ui_editor_view_init(&output->view);
    output->view.read_only = 1;
    g_app.output_chunk = (char*)arena_push(arena, APP_OUTPUT_CHUNK, 64);
    // Compare with Remote's diff of one file: read only, colored as a diff.
    AppDocument* diff = &g_app.git_diff_doc;
    diff->path = (char*)arena_push_zero(arena, APP_DOCUMENT_PATH, 64);
    diff->node = INVALID_INDEX;
    diff->language = SYNTAX_LANG_DIFF;
    if (!diff->path || !editor_init(&diff->editor, arena, APP_EDITOR_TEXT, APP_EDITOR_LINES, 0, 0)) return 0;
    ui_editor_view_init(&diff->view);
    diff->view.read_only = 1;
    g_app.git_diff_file = INVALID_INDEX;
    ui_list_view_init(&g_app.git_diff_list);
    // Git Changes' diff of one file, the same.
    AppDocument* changes = &g_app.git_changes_doc;
    changes->path = (char*)arena_push_zero(arena, APP_DOCUMENT_PATH, 64);
    changes->node = INVALID_INDEX;
    changes->language = SYNTAX_LANG_DIFF;
    if (!changes->path || !editor_init(&changes->editor, arena, APP_EDITOR_TEXT, APP_EDITOR_LINES, 0, 0)) return 0;
    ui_editor_view_init(&changes->view);
    changes->view.read_only = 1;
    g_app.git_changes_file = INVALID_INDEX;
    ui_list_view_init(&g_app.git_changes_list);
    ui_text_field_init(&g_app.git_commit_field, g_app.git_commit_text, sizeof(g_app.git_commit_text));
    // The terminal's screen and buffers (its runner is made in app_init).
    g_app.terminal_chunk = (char*)arena_push(arena, APP_TERMINAL_CHUNK, 64);
    g_app.terminal_input = (char*)arena_push(arena, APP_TERMINAL_INPUT, 64);
    g_app.terminal_dir = (char*)arena_push_zero(arena, APP_DOCUMENT_PATH, 64);
    if (!g_app.terminal_chunk || !g_app.terminal_input || !g_app.terminal_dir ||
        !terminal_screen_init(&g_app.terminal_screen, arena, APP_TERMINAL_COLUMNS, APP_TERMINAL_ROWS,
                              APP_TERMINAL_SCROLLBACK, 120, 30)) {
        return 0;
    }
    ui_terminal_view_init(&g_app.terminal_view);
    g_app.build_request = ARENA_PUSH_STRUCT(arena, BuildRequest);
    g_app.build_projects = ARENA_PUSH_ARRAY_NOZERO(arena, u32, solution_default_capacity().projects);
    g_app.build_names = ARENA_PUSH_ARRAY_NOZERO(arena, u32, APP_BUILD_CONFIGS);
    g_app.build_platforms = ARENA_PUSH_ARRAY_NOZERO(arena, u32, APP_BUILD_CONFIGS);
    g_app.error_rows = ARENA_PUSH_ARRAY_NOZERO(arena, u32, BUILD_DIAGNOSTICS_CAPACITY);
    ui_list_view_init(&g_app.errors_list);
    if (!g_app.output_chunk || !g_app.build_request || !g_app.build_projects || !g_app.build_names ||
        !g_app.build_platforms || !g_app.error_rows) {
        return 0;
    }
    b32 kinds_ok = 1;
    for (u32 i = 0; i < APP_KINDS_CACHE; ++i) {
        g_app.kinds[i].kinds = (u8*)arena_push(arena, APP_EDITOR_TEXT, 64);
        kinds_ok = kinds_ok && g_app.kinds[i].kinds;
    }
    g_app.layout_text = (char*)arena_push(arena, APP_LAYOUT_BYTES, 64);
    g_app.kinds_wide = ARENA_PUSH_ARRAY_NOZERO(arena, wchar_t, APP_EDITOR_TEXT);
    g_app.kinds_scratch = (u8*)arena_push(arena, APP_EDITOR_TEXT, 64);
    g_app.details = (char*)arena_push(arena, APP_DETAILS_BYTES, 64);
    g_app.wide = ARENA_PUSH_ARRAY(arena, wchar_t, WORKSPACE_PATH_CAPACITY);
    g_app.pending_path = ARENA_PUSH_ARRAY(arena, wchar_t, WORKSPACE_PATH_CAPACITY);
    g_app.create_solution = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_app.create_project = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_app.create_item = (char*)arena_push_zero(arena, WORKSPACE_PATH_CAPACITY, 1);
    g_app.defender_text = (char*)arena_push_zero(arena, APP_DEFENDER_BYTES, 64);
    ui_text_field_init(&g_app.finder_field, g_app.finder_text, sizeof(g_app.finder_text));
    ui_text_field_init(&g_app.refs_field, g_app.refs_text, sizeof(g_app.refs_text));
    ui_list_view_init(&g_app.refs_list);
    ui_text_field_init(&g_app.find_field, g_app.find_text, sizeof(g_app.find_text));
    ui_text_field_init(&g_app.rename_field, g_app.rename_text, sizeof(g_app.rename_text));
    ui_text_field_init(&g_app.file_rename_field, g_app.file_rename_text, sizeof(g_app.file_rename_text));
    g_app.rename_offsets = ARENA_PUSH_ARRAY_NOZERO(arena, u32, RENAMER_MAX_REFERENCES);
    ui_list_view_init(&g_app.finder_list);
    return kinds_ok && g_app.layout_text && g_app.kinds_wide && g_app.kinds_scratch && g_app.details && g_app.wide && g_app.pending_path &&
           g_app.create_solution && g_app.create_project && g_app.create_item &&
           g_app.defender_text && g_app.rename_offsets && finder_init(&g_app.finder, arena) && finder_init(&g_app.refs, arena);
}

// Creates the window and everything it draws with. `path` may name a
// solution or a file to open, or be null.
static b32 app_init(HINSTANCE instance, b32 force_software, const wchar_t* path, int show) {
    memset(&g_app, 0, sizeof(g_app));
    g_app.instance = instance;
    g_app.force_software = force_software;
    g_app.code_points = 10.0f;
    g_app.details_node = INVALID_INDEX;
    g_app.welcome.panel = INVALID_INDEX;
    g_app.output.panel = INVALID_INDEX;
    g_app.build_selection.project = INVALID_INDEX;
    g_app.build_selection.config = INVALID_INDEX;
    g_app.context_panel = INVALID_INDEX;
    for (u32 i = 0; i < APP_DOCUMENT_SLOTS; ++i) g_app.documents[i].panel = INVALID_INDEX;
    app_reset_views();
    ui_dock_init(&g_app.ui_dock, &g_app.dock, app_dock_panel_info, 0);
    g_app.ui_dock.locate = app_dock_locate;
    g_app.drag_target = INVALID_INDEX;
    g_app.moving_panel = INVALID_INDEX;
    app_default_layout();
    (void)CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    MemoryBudget budget = memory_default_budget();
    UiBudget ui_budget = ui_default_budget();
    budget.ui = ui_budget_total(ui_budget);
    budget.permanent += app_document_memory() + win32_icons_memory_required() +
                        (u64)WORKSPACE_RECENT_CAPACITY * WORKSPACE_PATH_CAPACITY + 11 * WORKSPACE_PATH_CAPACITY +
                        2 * ((u64)SEARCH_MAX_RESULTS * sizeof(SearchResult) + (u64)SEARCH_MAX_REFERENCES * sizeof(u64)) +
                        APP_DEFENDER_BYTES + completion_worker_memory_required((u32)APP_EDITOR_TEXT) +
                        session_worker_memory_required(APP_DOCUMENT_BYTES) + WORKSPACE_PATH_CAPACITY +
                        SESSION_TEXT_CAPACITY + renamer_memory_required() + (u64)RENAMER_MAX_REFERENCES * sizeof(u32) +
                        source_watch_memory_required() + MB(1);
    if (!memory_init(&g_app.memory, budget) || !ui_memory_init(&g_app.ui_memory, &g_app.memory.ui, ui_budget) ||
        !glyph_atlas_init(&g_app.atlas, &g_app.ui_memory.glyphs, APP_ATLAS_SIZE, APP_ATLAS_SIZE, APP_GLYPH_SLOTS) ||
        !glyph_atlas_init_images(&g_app.atlas, &g_app.ui_memory.glyphs, APP_IMAGE_PAGE_SIZE, APP_IMAGE_PAGE_SIZE) ||
        !ui_init(&g_app.ui, &g_app.ui_memory.widgets, APP_STATE_CAPACITY) || !app_init_documents() ||
        !recent_init(&g_app.recent, &g_app.memory.permanent) ||
        !win32_icons_init(&g_app.icons, &g_app.memory.permanent)) {
        app_error(L"Unable to reserve the memory required to start.");
        return 0;
    }
    // Loading fans out over every core but one; the UI thread stays free.
    u32 cores = platform_logical_processor_count();
    jobs_init(&g_app.memory.permanent, cores > 1 ? cores - 1 : 0);
    SearchConfig search = search_default_config(cores);
    g_app.search_ready = search_memory_required(search) <= arena_remaining(&g_app.memory.search) &&
                         search_init(&g_app.search, &g_app.memory.search, search);
    // Completion works on its own thread (without it nothing completes).
    b32 completion = completion_worker_init(&g_app.completion_worker, &g_app.memory.permanent,
                                            g_app.search_ready ? &g_app.search : 0, (u32)APP_EDITOR_TEXT,
                                            app_dotnet_colors_notify, app_definition_notify, 0);
    ui_completion_init(&g_app.completion, completion ? &g_app.completion_worker : 0);
    if (!workspace_init(&g_app.workspace, &g_app.memory, g_app.search_ready ? &g_app.search : 0,
                        app_workspace_worker, app_workspace_notify, 0)) {
        app_error(L"Unable to reserve the memory required to start.");
        return 0;
    }
    app_recent_load();
    // The open tabs of a solution come back when it is opened again; without
    // the session thread they are not kept.
    g_app.session_active_panel = INVALID_INDEX;
    g_app.session_solution = (char*)arena_push_zero(&g_app.memory.permanent, WORKSPACE_PATH_CAPACITY, 1);
    g_app.session_text = (char*)arena_push(&g_app.memory.permanent, SESSION_TEXT_CAPACITY, 1);
    g_app.session_ready = g_app.session_solution && g_app.session_text &&
                          session_worker_init(&g_app.session, &g_app.memory.permanent, APP_DOCUMENT_BYTES,
                                              app_session_notify, 0);
    // MSBuild is looked for now, on the build thread, and kept in the
    // toolchain file. JOOBALLIN_MSBUILD replaces it (a command line prefix).
    // Without the runner the toolbar stays disabled.
    ArenaMark temp_mark = arena_mark(&g_app.ui_memory.temp);
    String msbuild = str_make("", 0);
    platform_environment(&g_app.ui_memory.temp, &g_app.ui_memory.scratch, "JOOBALLIN_MSBUILD", &msbuild);
    String toolchain = g_app.toolchain_file && g_app.toolchain_file[0]
                           ? app_to_utf8(&g_app.ui_memory.temp, g_app.toolchain_file) : str_make("", 0);
    g_app.build_ready = build_runner_init(&g_app.build, &g_app.memory.permanent, msbuild, toolchain,
                                          app_build_notify, 0);
    arena_restore(temp_mark);
    // The terminal's threads; the shell starts when its panel first shows.
    g_app.terminal_ready = terminal_runner_init(&g_app.terminal, &g_app.memory.permanent, app_terminal_notify, 0);
    g_app.debugger_sync_ready = debugger_sync_init(&g_app.debugger_sync, DEBUGGER_IPC_PORT);
    g_app.counterpart_ready = counterpart_finder_init(&g_app.counterpart, app_counterpart_notify, 0);
    g_app.item_names_ready = item_name_finder_init(&g_app.item_names, app_item_names_notify, 0);
    app_folder_picker_init();
    g_app.revealer_ready = revealer_init(&g_app.revealer, app_reveal_notify, 0);
    g_app.renamer_ready = renamer_memory_required() <= arena_remaining(&g_app.memory.permanent) &&
                          renamer_init(&g_app.renamer, &g_app.memory.permanent, app_rename_notify, 0);
    g_app.watch_ready = watch_init(&g_app.watch, &g_app.memory.permanent, WATCH_INTERVAL_MS, app_watch_notify, 0);
    g_app.source_watch_ready = g_app.search_ready &&
                               source_watch_memory_required() <= arena_remaining(&g_app.memory.permanent) &&
                               source_watch_init(&g_app.source_watch, &g_app.memory.permanent, &g_app.search);
    // Git: `git` on PATH, or the command in JOOBALLIN_GIT.
    temp_mark = arena_mark(&g_app.ui_memory.temp);
    String git = str_make("", 0);
    platform_environment(&g_app.ui_memory.temp, &g_app.ui_memory.scratch, "JOOBALLIN_GIT", &git);
    String curl = app_curl_command(&g_app.ui_memory.temp, &g_app.ui_memory.scratch);
    g_app.git_ready = git_worker_init(&g_app.git, &g_app.memory.permanent, git, curl, app_git_notify, 0);
    arena_restore(temp_mark);
    app_git_branch_menu();
    app_debugger_find();
    app_layout_load();
    app_track_load();
    app_show_welcome();

    static const char* const ui_fonts[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf" };
    static const char* const code_fonts[] = { "consola.ttf", "cour.ttf", "lucon.ttf" };
    static const char* const icon_fonts[] = { "SegoeIcons.ttf", "segmdl2.ttf" };
    if (!app_load_font(UI_FONT_UI, ui_fonts, ARRAY_COUNT(ui_fonts)) ||
        !app_load_font(UI_FONT_CODE, code_fonts, ARRAY_COUNT(code_fonts))) {
        app_error(L"No usable TrueType font was found in the Windows font directory.");
        return 0;
    }
    // The symbol font is optional: the UI draws simple shapes without it.
    app_load_font(UI_FONT_ICON, icon_fonts, ARRAY_COUNT(icon_fonts));
    ui_set_fonts(&g_app.ui, &g_app.fonts[UI_FONT_UI], 9.0f, &g_app.fonts[UI_FONT_CODE], g_app.code_points,
                 g_app.font_loaded[UI_FONT_ICON] ? &g_app.fonts[UI_FONT_ICON] : 0);
    ui_set_theme(&g_app.ui, 0);

    g_app.renderer = renderer_create(&g_app.ui_memory.render, force_software, APP_QUAD_CAPACITY, APP_ATLAS_SIZE,
                                     APP_ATLAS_SIZE, APP_IMAGE_PAGE_SIZE, APP_IMAGE_PAGE_SIZE);
    if (!g_app.renderer) {
        app_error(L"Direct3D 11 is not available on this computer.");
        return 0;
    }
    // Every window's hit lists are carved now: floating windows come and go
    // without allocating.
    b32 reserved = win32_window_reserve(&g_app.window, &g_app.ui_memory.widgets, APP_MAIN_HITS);
    for (u32 i = 1; reserved && i < DOCK_MAX_WINDOWS; ++i) {
        reserved = win32_window_reserve(&g_app.floats[i], &g_app.ui_memory.widgets, APP_FLOAT_HITS);
    }
    if (!reserved ||
        !win32_window_create(&g_app.window, instance, g_app.renderer, 0, L"Jooballin IDE",
                             CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, app_frame, app_hook, 0)) {
        app_error(L"Unable to create the window.");
        return 0;
    }
    DragAcceptFiles(g_app.window.hwnd, TRUE);
    // Who is signed in to GitHub is asked once, now (a process start belongs
    // at start-up), on the Git worker's thread.
    if (g_app.git_ready) git_worker_post(&g_app.git, GIT_OP_REFRESH, STR(""), STR(""));
    // No solution has loaded yet, so the icon thread has not looked at these.
    g_app.icons.window = g_app.window.hwnd;
    g_app.icons.message = APP_WM_ICONS;
    // The taskbar and Alt+Tab show the title bar's mark. Made once, here at
    // start-up (no GDI objects later): on a monitor of another DPI Windows
    // scales these.
    win32_window_set_mark_icons(&g_app.window, g_app.window.dpi, &g_app.fonts[UI_FONT_UI], g_app.ui.colors.accent,
                                g_app.ui.colors.accent_text, &g_app.ui_memory.temp);
    g_app.ui.clipboard_get = win32_clipboard_get;
    g_app.ui.clipboard_set = win32_clipboard_set;
    g_app.ui.clipboard_user = &g_app.window;
    BOOL dark = TRUE;
    // Older Windows versions simply reject this optional attribute (it colors
    // the resize borders).
    if (FAILED(DwmSetWindowAttribute(g_app.window.hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_app.window.hwnd, 19, &dark, sizeof(dark));
    }
    if (path) app_open_path(path);
    ShowWindow(g_app.window.hwnd, show);
    app_sync_windows();
    return 1;
}

// ---------------------------------------------------------------------------
// Helper modes. The updater (update.h) runs this exe as
//   JooballinIDE.exe --token-read PATH     prints the decrypted sign-in
//   JooballinIDE.exe --token-write PATH    encrypts standard input into PATH
//   JooballinIDE.exe --shortcut TARGET LINK   makes a Start menu shortcut
// and the IDE runs it as
//   JooballinIDE.exe --recycle PATH        moves a deleted file to the
//                                          Recycle Bin (scaffold_delete)
//   JooballinIDE.exe --jump-list [APPID]   writes the taskbar's Jump List
//                                          (jumplist.h); the tests name an
//                                          AppUserModelID of their own so
//                                          the user's list is never touched
// in a process of its own, so the heap use of DPAPI and of the shell's COM
// objects never happens in the IDE's process. The token is encrypted for
// the Windows user (other accounts and copied files cannot read it) and
// never written anywhere unencrypted.

static int app_helper_token_read(const wchar_t* path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return 2;
    static BYTE data[KB(16)];
    DWORD size = 0;
    BOOL ok = ReadFile(file, data, sizeof(data), &size, 0);
    CloseHandle(file);
    // Anything empty or larger than a sign-in is damaged: signed out.
    if (!ok || size == 0 || size == sizeof(data)) return 1;
    DATA_BLOB in;
    in.cbData = size;
    in.pbData = data;
    DATA_BLOB out;
    ZeroMemory(&out, sizeof(out));
    if (!CryptUnprotectData(&in, 0, 0, 0, 0, CRYPTPROTECT_UI_FORBIDDEN, &out)) return 1;
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD put = 0;
    ok = output && output != INVALID_HANDLE_VALUE && WriteFile(output, out.pbData, out.cbData, &put, 0) &&
         put == out.cbData;
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok ? 0 : 1;
}

static int app_helper_token_write(const wchar_t* path) {
    static BYTE text[KB(8)];
    DWORD size = 0;
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    for (;;) {
        DWORD got = 0;
        if (size == sizeof(text)) return 1;
        if (!ReadFile(input, text + size, sizeof(text) - size, &got, 0) || got == 0) break;
        size += got;
    }
    if (!size) return 1;
    DATA_BLOB in;
    in.cbData = size;
    in.pbData = text;
    DATA_BLOB out;
    ZeroMemory(&out, sizeof(out));
    BOOL ok = CryptProtectData(&in, L"Jooballin IDE GitHub sign-in", 0, 0, 0, CRYPTPROTECT_UI_FORBIDDEN, &out);
    SecureZeroMemory(text, sizeof(text));
    if (!ok) return 1;
    // Written whole: a temporary file, then a rename over the old one.
    static wchar_t temp[32768];
    ok = swprintf(temp, ARRAY_COUNT(temp), L"%ls.tmp", path) > 0;
    HANDLE file = ok ? CreateFileW(temp, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0)
                     : INVALID_HANDLE_VALUE;
    ok = file != INVALID_HANDLE_VALUE;
    DWORD put = 0;
    if (ok) {
        ok = WriteFile(file, out.pbData, out.cbData, &put, 0) && put == out.cbData;
        CloseHandle(file);
        ok = ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!ok) DeleteFileW(temp);
    }
    LocalFree(out.pbData);
    return ok ? 0 : 1;
}

static int app_helper_shortcut(const wchar_t* target, const wchar_t* link) {
    if (FAILED(CoInitializeEx(0, COINIT_APARTMENTTHREADED))) return 1;
    static wchar_t dir[32768];
    lstrcpynW(dir, target, ARRAY_COUNT(dir));
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    IShellLinkW* shell_link = 0;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, 0, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&shell_link);
    if (FAILED(hr) || !shell_link) return 1;
    hr = shell_link->SetPath(target);
    if (SUCCEEDED(hr)) hr = shell_link->SetWorkingDirectory(dir);
    if (SUCCEEDED(hr)) hr = shell_link->SetDescription(L"Jooballin IDE");
    // The exe's own icon (the app mark, app.rc), named so the shortcut and a
    // taskbar button started from it show it.
    if (SUCCEEDED(hr)) hr = shell_link->SetIconLocation(target, 0);
    IPersistFile* file = 0;
    if (SUCCEEDED(hr)) hr = shell_link->QueryInterface(IID_IPersistFile, (void**)&file);
    if (SUCCEEDED(hr) && file) {
        hr = file->Save(link, TRUE);
        file->Release();
    }
    shell_link->Release();
    // A shortcut replaced in place may still show the icon the shell cached
    // for the old one.
    if (SUCCEEDED(hr)) SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, link, 0);
    return SUCCEEDED(hr) ? 0 : 1;
}

// PKEY_Title: the name a Jump List shows for a shortcut.
static const PROPERTYKEY APP_PKEY_TITLE = { { 0xF29F85E0, 0x4FF9, 0x1068, { 0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9 } }, 2 };

// A Jump List item that starts `exe` with the solution `path` (usable, see
// jumplist.h): named after the solution's file, its path as the tooltip.
static IShellLinkW* app_jump_list_link(const wchar_t* exe, String path) {
    static wchar_t arguments[JUMP_LIST_PATH_MAX + 8];
    static wchar_t folder[JUMP_LIST_PATH_MAX + 8];
    static wchar_t title[JUMP_LIST_PATH_MAX + 8];
    static wchar_t tooltip[JUMP_LIST_PATH_MAX + 8];
    arguments[0] = L'"';
    u32 n = app_to_wide(path, arguments + 1, ARRAY_COUNT(arguments) - 3);
    if (!n) return 0;
    // A folder ends with a backslash, which must be doubled before the
    // closing quote ("C:\Game\\" is the argument C:\Game\).
    if (arguments[n] == L'\\') arguments[++n] = L'\\';
    arguments[n + 1] = L'"';
    arguments[n + 2] = 0;
    app_to_wide(path, tooltip, ARRAY_COUNT(tooltip));
    if (!app_to_wide(path_file_name(path), title, ARRAY_COUNT(title))) return 0;
    // A solution at the root of a drive runs in the root, not the drive's
    // current folder.
    u32 folder_length = app_to_wide(path_directory(path), folder, ARRAY_COUNT(folder) - 1);
    if (folder_length == 2 && folder[1] == L':') {
        folder[2] = L'\\';
        folder[3] = 0;
    }
    IShellLinkW* link = 0;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, 0, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link);
    if (FAILED(hr) || !link) return 0;
    hr = link->SetPath(exe);
    if (SUCCEEDED(hr)) hr = link->SetArguments(arguments);
    if (SUCCEEDED(hr) && folder[0]) hr = link->SetWorkingDirectory(folder);
    if (SUCCEEDED(hr)) hr = link->SetDescription(tooltip);
    if (SUCCEEDED(hr)) hr = link->SetIconLocation(exe, 0);
    IPropertyStore* store = 0;
    if (SUCCEEDED(hr)) hr = link->QueryInterface(__uuidof(IPropertyStore), (void**)&store);
    if (SUCCEEDED(hr) && store) {
        // SetValue copies the text; nothing here is allocated for it.
        PROPVARIANT value;
        ZeroMemory(&value, sizeof(value));
        value.vt = VT_LPWSTR;
        value.pwszVal = title;
        hr = store->SetValue(APP_PKEY_TITLE, value);
        if (SUCCEEDED(hr)) hr = store->Commit();
        store->Release();
    }
    if (FAILED(hr)) {
        link->Release();
        return 0;
    }
    return link;
}

// The solution a removed Jump List item opened (its arguments, out of their
// quotes), appended to `text` as a line when it is usable and fits.
static void app_jump_list_removed_path(IShellLinkW* link, char* text, u32* length, u32 capacity) {
    static wchar_t arguments[JUMP_LIST_PATH_MAX + 64];
    static char utf8[JUMP_LIST_PATH_MAX * 4 + 64];
    arguments[0] = 0;
    if (FAILED(link->GetArguments(arguments, ARRAY_COUNT(arguments)))) return;
    arguments[ARRAY_COUNT(arguments) - 1] = 0;
    int n = lstrlenW(arguments);
    if (n < 3 || arguments[0] != L'"' || arguments[n - 1] != L'"') return;
    arguments[n - 1] = 0;
    // A folder's trailing backslash was doubled before the quote.
    if (n >= 5 && arguments[n - 2] == L'\\' && arguments[n - 3] == L'\\') arguments[n - 2] = 0;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, arguments + 1, -1, utf8, (int)sizeof(utf8), 0, 0);
    if (bytes <= 1) return;
    String path = str_make(utf8, (u32)bytes - 1);
    if (!jump_list_path_usable(path) || jump_list_has_line(str_make(text, *length), path)) return;
    if ((u64)*length + path.len + 1 > capacity) return;
    memcpy(text + *length, path.data, path.len);
    *length += path.len;
    text[(*length)++] = '\n';
}

// Writes the Jump List from the recent solutions on standard input and
// prints the ones the user removed from it (jumplist.h). Those are left
// out: Windows refuses a list that puts a removed item back. `app_id`, when
// given, names the AppUserModelID whose list is written instead of the
// exe's own.
static int app_helper_jump_list(const wchar_t* app_id) {
    static char input[JUMP_LIST_TEXT_CAPACITY];
    DWORD size = 0;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (in && in != INVALID_HANDLE_VALUE && size < sizeof(input)) {
        DWORD got = 0;
        if (!ReadFile(in, input + size, (DWORD)sizeof(input) - size, &got, 0) || got == 0) break;
        size += got;
    }
    static wchar_t exe[32768];
    DWORD exe_length = GetModuleFileNameW(0, exe, ARRAY_COUNT(exe));
    if (exe_length == 0 || exe_length >= ARRAY_COUNT(exe)) return 1;
    if (FAILED(CoInitializeEx(0, COINIT_APARTMENTTHREADED))) return 1;
    ICustomDestinationList* list = 0;
    HRESULT hr = CoCreateInstance(__uuidof(DestinationList), 0, CLSCTX_INPROC_SERVER,
                                  __uuidof(ICustomDestinationList), (void**)&list);
    if (FAILED(hr) || !list) return 1;
    // An AppUserModelID holds at most 128 characters.
    if (app_id && (!app_id[0] || lstrlenW(app_id) > 128 || FAILED(list->SetAppID(app_id)))) {
        list->Release();
        return 1;
    }
    UINT slots = 0;
    IObjectArray* removed = 0;
    hr = list->BeginList(&slots, __uuidof(IObjectArray), (void**)&removed);
    if (FAILED(hr)) {
        list->Release();
        return 1;
    }
    static char removed_text[JUMP_LIST_TEXT_CAPACITY];
    u32 removed_length = 0;
    UINT removed_count = 0;
    if (removed && FAILED(removed->GetCount(&removed_count))) removed_count = 0;
    for (UINT i = 0; i < removed_count; ++i) {
        IShellLinkW* link = 0;
        if (FAILED(removed->GetAt(i, IID_IShellLinkW, (void**)&link)) || !link) continue;
        app_jump_list_removed_path(link, removed_text, &removed_length, sizeof(removed_text));
        link->Release();
    }
    // The recent solutions, newest first, as many as the Jump List shows.
    IObjectCollection* items = 0;
    hr = CoCreateInstance(__uuidof(EnumerableObjectCollection), 0, CLSCTX_INPROC_SERVER,
                          __uuidof(IObjectCollection), (void**)&items);
    UINT added = 0;
    if (SUCCEEDED(hr) && items) {
        String text = str_make(input, size);
        u32 offset = 0;
        String path;
        while (added < slots && jump_list_next_line(text, &offset, &path)) {
            if (!jump_list_path_usable(path) || jump_list_has_line(str_make(removed_text, removed_length), path)) {
                continue;
            }
            IShellLinkW* link = app_jump_list_link(exe, path);
            if (!link) continue;
            if (SUCCEEDED(items->AddObject(link))) ++added;
            link->Release();
        }
        IObjectArray* array = 0;
        if (added && SUCCEEDED(items->QueryInterface(__uuidof(IObjectArray), (void**)&array)) && array) {
            // Refused when the user turned recent items off in Settings: the
            // list is committed without them.
            (void)list->AppendCategory(L"Recent", array);
            array->Release();
        }
        items->Release();
    }
    (void)list->CommitList();
    list->Release();
    if (removed) removed->Release();
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD put = 0;
    if (!removed_length) return 0;
    BOOL ok = output && output != INVALID_HANDLE_VALUE && WriteFile(output, removed_text, removed_length, &put, 0) &&
              put == removed_length;
    return ok ? 0 : 1;
}

// --recycle PATH: moves the file to the Recycle Bin (the shell's file
// operation, with its COM objects and heap use, runs in this process of its
// own, never in the IDE's). Exits with 0 once the file is gone.
static int app_helper_recycle(const wchar_t* path) {
    static wchar_t from[32770];
    u32 n = (u32)lstrlenW(path);
    if (!n || n + 2 > ARRAY_COUNT(from)) return 2;
    memcpy(from, path, n * sizeof(wchar_t));
    from[n] = 0;
    from[n + 1] = 0;   // a list of paths ends with an empty one
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    int result = SHFileOperationW(&op);
    if (result != 0 || op.fAnyOperationsAborted) return 1;
    return GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES ? 0 : 1;
}

// Runs a helper mode named by the command line; returns -1 when there is none.
static int app_helper(int argc, LPWSTR* argv) {
    if (argv && (argc == 2 || argc == 3) && lstrcmpW(argv[1], L"--jump-list") == 0) {
        return app_helper_jump_list(argc == 3 ? argv[2] : 0);
    }
    if (!argv || argc < 3) return -1;
    if (lstrcmpW(argv[1], L"--token-read") == 0) return app_helper_token_read(argv[2]);
    if (lstrcmpW(argv[1], L"--token-write") == 0) return app_helper_token_write(argv[2]);
    if (argc >= 4 && lstrcmpW(argv[1], L"--shortcut") == 0) return app_helper_shortcut(argv[2], argv[3]);
    if (argc == 3 && lstrcmpW(argv[1], L"--recycle") == 0) return app_helper_recycle(argv[2]);
    return -1;
}

// A released build's first step (update.h): a new build's first launch is
// recorded as its trial; a build whose trial is still recorded never drew a
// frame, so the previous build is put back and started instead, with the
// same command line. Returns 1 when this process should end.
static b32 app_roll_back_if_needed(void) {
    u32 version = JOOBALLIN_VERSION;   // a variable: no constant condition
    if (!version) return 0;
    static u8 block[KB(256)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "launch");
    String exe = str_make("", 0), data_dir = str_make("", 0);
    if (!platform_executable_path(&arena, &arena, &exe) ||
        !app_known_folder(CSIDL_LOCAL_APPDATA, "\\JooballinIDE", &arena, &data_dir)) {
        return 0;
    }
    if (update_launch(&arena, exe, data_dir, version) != UPDATE_LAUNCH_ROLL_BACK) return 0;
    static wchar_t program[32768];
    static wchar_t line[32768];
    app_to_wide(exe, program, ARRAY_COUNT(program));
    lstrcpynW(line, GetCommandLineW(), ARRAY_COUNT(line));
    STARTUPINFOW startup;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (CreateProcessW(program, line, 0, 0, FALSE, 0, 0, 0, &startup, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return 1;
}

// How the main window first shows, from the show command Windows started the
// process with. The IDE opens maximized, like Visual Studio, however it was
// started: Visual Studio's debugger passes SW_SHOWDEFAULT, but the Start menu
// shortcut, Explorer and the command line pass SW_SHOWNORMAL. Only a launcher
// that asked for a minimized or hidden start (a shortcut set to "Run:
// Minimized") gets what it asked for.
static int app_start_show(int show) {
    switch (show) {
    case SW_HIDE:
    case SW_SHOWMINIMIZED:
    case SW_MINIMIZE:
    case SW_SHOWMINNOACTIVE:
    case SW_FORCEMINIMIZE:
        return show;
    default:
        return SW_SHOWMAXIMIZED;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE prev, PWSTR command_line, int show) {
    (void)prev;
    (void)command_line;
    b32 force_software = 0;
    const wchar_t* path = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int helper = app_helper(argc, argv);
    if (helper >= 0) return helper;
    if (app_roll_back_if_needed()) return 0;
    for (int i = 1; argv && i < argc; ++i) {
        if (lstrcmpiW(argv[i], L"--warp") == 0) force_software = 1;
        else path = argv[i];
    }
    if (!app_init(instance, force_software, path, app_start_show(show))) return 1;
    app_start_updater();
    app_start_jump_list();
    app_start_recycler();
    Win32Window* windows[DOCK_MAX_WINDOWS];
    for (u32 i = 0; i < DOCK_MAX_WINDOWS; ++i) windows[i] = app_window(i);
    return win32_run(windows, DOCK_MAX_WINDOWS);
}
