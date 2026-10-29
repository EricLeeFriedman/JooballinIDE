// win32_main.cpp - the Windows application (JooballinIDE.exe).
//
// Everything in its windows, including the title bar, menus, dialogs, the
// Solution Explorer, the editor and the status bar, is drawn by the IDE's
// immediate-mode UI (ui.h) with the Direct3D 11 backend and the custom font
// rasterizer; only the Open dialogs and file icons come from Windows. (The
// application's functions keep the gpu_ prefix they had while it was a
// preview next to the earlier native-control version.) Solutions load in
// the background (workspace.h) and are shown in a virtualized tree with the
// shell's file icons; selecting a text file opens it in an editor tab,
// anything else shows its details. Every panel (documents, Solution Explorer
// views, statistics, details) lives in the docking layout (dock.h): it can
// be dragged into any group, beside any group or to any window edge, and
// tool panels can be auto-hidden or float in windows of their own. The
// layout is saved between runs. A toolbar under the title bar chooses the
// solution configuration, platform and startup project and builds and starts
// it with MSBuild (build.h); the build's output streams into the Output
// panel. The Terminal panel, under the documents with the Output panel,
// runs PowerShell in the solution's folder (terminal.h).
//
// Frames are drawn only when something changed, right after the swap chain is
// ready for a new one (win32_window.h), into one of two alternating frame
// arenas. All memory, including the document buffers, is reserved at start.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>

#include "build.h"
#include "debugger.h"
#include "dock.h"
#include "draw.h"
#include "editor.h"
#include "exclusions.h"
#include "finder.h"
#include "jobs.h"
#include "memory.h"
#include "platform.h"
#include "render_d3d11.h"
#include "reveal.h"
#include "symbol_colors.h"
#include "syntax.h"
#include "terminal.h"
#include "ui.h"
#include "ui_completion.h"
#include "ui_create.h"
#include "ui_dock.h"
#include "ui_editor.h"
#include "ui_memory.h"
#include "ui_terminal.h"
#include "watch.h"
#include "win32_icons.h"
#include "win32_window.h"
#include "workspace.h"

#define GPU_QUAD_CAPACITY 131072
#define GPU_ATLAS_SIZE 2048
#define GPU_IMAGE_PAGE_SIZE 512
#define GPU_GLYPH_SLOTS 16384
#define GPU_STATE_CAPACITY 4096
#define GPU_MIN_CODE_POINTS 6.0f
#define GPU_MAX_CODE_POINTS 48.0f
#define GPU_DOCUMENT_SLOTS 16
#define GPU_DOCUMENT_BYTES WORKSPACE_PREVIEW_MAX_BYTES   // largest file opened
#define GPU_EDITOR_TEXT MB(2)                             // room to grow while editing
#define GPU_EDITOR_LINES 262144
#define GPU_EDITOR_UNDO_RECORDS 32768
#define GPU_EDITOR_UNDO_TEXT MB(1)
#define GPU_DOCUMENT_PATH 4096
#define GPU_FIND_BYTES 256
#define GPU_DETAILS_BYTES KB(64)
#define GPU_STATUS_BYTES 1024
#define GPU_TIMER_INDEX 1
#define GPU_INDEX_TIMER_MS 250
#define GPU_TIMER_FINDER 2
#define GPU_FINDER_TIMER_MS 30
#define GPU_DEFENDER_BYTES 8192
#define GPU_DEFENDER_SECTION L"DefenderPrompt"
#define GPU_EXPLORER_VIEWS 4
#define GPU_LAYOUT_BYTES KB(16)
#define GPU_KINDS_CACHE 4
#define GPU_MAIN_HITS 8192
#define GPU_FLOAT_HITS 2048
#define GPU_TIMER_BUILD 3
#define GPU_TIMER_REFERENCES 4
#define GPU_BUILD_TIMER_MS 50
#define GPU_OUTPUT_TEXT MB(4)                             // the Output panel keeps the newest 4 MiB
#define GPU_OUTPUT_LINES 131072
#define GPU_OUTPUT_CHUNK KB(64)                           // output moved into it per step
#define GPU_BUILD_CONFIGS 1024                            // configuration names and platforms listed
#define GPU_TIMER_COMPLETION 5
#define GPU_COMPLETION_TIMER_MS 16                        // polls the completion worker while it works
#define GPU_TERMINAL_COLUMNS 256                          // the widest terminal
#define GPU_TERMINAL_ROWS 200                             // the highest
#define GPU_TERMINAL_SCROLLBACK 5000                      // lines kept above the screen
#define GPU_TERMINAL_CHUNK KB(64)                         // output read per step
#define GPU_TERMINAL_INPUT KB(64)                         // input one frame can send (a paste)

// Messages posted to the main window. They are numbered in this one list so
// that two features can never pick the same number.
enum GpuMessage {
    GPU_WM_COMMAND = WM_APP + 1,  // a command chosen while building a frame
    GPU_WM_WORKSPACE,             // the loader thread finished loading the solution
    GPU_WM_SYNC_WINDOWS,          // the floating windows must match the layout
    GPU_WM_BUILD,                 // the build changed phase
    GPU_WM_COUNTERPART,           // the counterpart finder answered a Toggle Header/Source request
    GPU_WM_ITEM_NAMES,            // the item name finder answered an Add New Item request
    GPU_WM_ICONS,                 // the icon thread put the file icons of a solution in place
    GPU_WM_REVEAL,                // the revealer could not open a folder in File Explorer or a terminal
    GPU_WM_TERMINAL,              // the terminal's shell wrote output or changed state
    GPU_WM_DOTNET_COLORS,         // the completion worker read a C# solution's assemblies: new colors
    GPU_WM_WATCH,                 // another program changed the solution's files
};

enum GpuCommand {
    GPU_CMD_NONE = 0,
    GPU_CMD_OPEN_SOLUTION,
    GPU_CMD_OPEN_FILE,
    GPU_CMD_RELOAD,
    GPU_CMD_REBUILD_INDEX,
    GPU_CMD_CLOSE_SOLUTION,
    GPU_CMD_CLOSE_TAB,
    GPU_CMD_EXIT,
    GPU_CMD_EXPAND_ALL,
    GPU_CMD_COLLAPSE_ALL,
    GPU_CMD_OPEN_SELECTED,
    GPU_CMD_ZOOM_IN,
    GPU_CMD_ZOOM_OUT,
    GPU_CMD_ZOOM_RESET,
    GPU_CMD_DARK_MODE,
    GPU_CMD_STATISTICS,
    GPU_CMD_ABOUT,
    GPU_CMD_MINIMIZE,
    GPU_CMD_MAXIMIZE,
    GPU_CMD_RESTORE,
    GPU_CMD_CLOSE,
    GPU_CMD_OPEN_ANY_FILE,
    GPU_CMD_GOTO_SYMBOL,
    GPU_CMD_FIND_IN_FILES,
    GPU_CMD_FIND_REFERENCES,
    GPU_CMD_FIND_REFERENCES_AT,   // the identifier at the active document's caret
    GPU_CMD_DEFENDER_EXCLUDE,
    GPU_CMD_DEFENDER_RUN,
    GPU_CMD_SAVE,
    GPU_CMD_SAVE_ALL,
    GPU_CMD_UNDO,
    GPU_CMD_REDO,
    GPU_CMD_CUT,
    GPU_CMD_COPY,
    GPU_CMD_PASTE,
    GPU_CMD_DELETE,
    GPU_CMD_SELECT_ALL,
    GPU_CMD_FIND,
    GPU_CMD_FIND_NEXT,
    GPU_CMD_FIND_PREVIOUS,
    GPU_CMD_OPEN_PENDING,         // the solution path waiting for the unsaved changes question
    GPU_CMD_RESET_LAYOUT,
    GPU_CMD_SHOW_EXPLORER,
    GPU_CMD_NEW_EXPLORER,         // another Solution Explorer view
    // The panel whose tab was right clicked (context_panel):
    GPU_CMD_PANEL_CLOSE,
    GPU_CMD_PANEL_AUTO_HIDE,
    GPU_CMD_PANEL_DOCK,           // an auto-hidden panel docks again
    GPU_CMD_PANEL_GROUP_RIGHT,    // New Vertical Document Group
    GPU_CMD_PANEL_GROUP_BELOW,    // New Horizontal Document Group
    GPU_CMD_PANEL_REVEAL_EXPLORER, // Open Containing Folder in File Explorer
    GPU_CMD_PANEL_REVEAL_TERMINAL, // Open Containing Folder in Terminal
    // The selected Solution Explorer node:
    GPU_CMD_REVEAL_EXPLORER,
    GPU_CMD_REVEAL_TERMINAL,
    GPU_CMD_BUILD_START,          // build the startup project, then start it (Ctrl+F5)
    GPU_CMD_BUILD_DEBUG,          // build it, then start it under raddbg (F5)
    GPU_CMD_TOGGLE_BREAKPOINT,    // in raddbg, on the caret's line (F9)
    GPU_CMD_BUILD,                // Ctrl+Shift+B
    GPU_CMD_BUILD_REBUILD,
    GPU_CMD_BUILD_CLEAN,
    GPU_CMD_BUILD_STOP,           // cancel the build, or stop the program started (Shift+F5)
    GPU_CMD_SHOW_OUTPUT,          // Ctrl+Alt+O
    GPU_CMD_SHOW_FIND_RESULTS,
    GPU_CMD_SHOW_TERMINAL,        // Ctrl+`
    GPU_CMD_LIST_MEMBERS,         // Ctrl+J (the editor's keys)
    GPU_CMD_PARAMETER_INFO,       // Ctrl+Shift+Space
    GPU_CMD_COMPLETE_WORD,        // Ctrl+Space
    GPU_CMD_TOGGLE_HEADER_SOURCE, // the active C/C++ file's header or source file (Alt+O)
    GPU_CMD_NEW_SOLUTION,         // File > New > Blank Solution (Ctrl+Shift+N)
    GPU_CMD_ADD_PROJECT,          // File > Add > New Project
    GPU_CMD_ADD_ITEM,             // File > Add > New Item (Ctrl+Shift+A)
    GPU_CMD_ADD_REFERENCE,        // File > Add > Reference
    GPU_CMD_CREATE_RUN,           // create what the dialog asked for
    GPU_CMD_REMOVE_REFERENCE,     // the selected reference of a C# project (Del in the Solution Explorer)
    GPU_CMD_RELOAD_CHANGED,       // the solution's files changed on disk
    GPU_CMD_RECENT_BASE = 100,   // + index into the recent list
    GPU_CMD_CLOSE_WINDOW_BASE = 200,   // + floating window: close it and its panels
};

// Kinds of docking panels (Dock::panel_kind).
enum GpuPanelKind {
    GPU_PANEL_DOCUMENT = 0,      // instance: document slot
    GPU_PANEL_WELCOME,           // the welcome page while no solution is open
    GPU_PANEL_DETAILS,           // details of the selected node
    GPU_PANEL_EXPLORER,          // instance: Solution Explorer view
    GPU_PANEL_STATISTICS,
    GPU_PANEL_OUTPUT,            // the build's output
    GPU_PANEL_FIND_RESULTS,      // Find All References results
    GPU_PANEL_TERMINAL,          // the shell
    GPU_PANEL_KINDS,
};

// Names in the saved layout.
static const char* const g_panel_names[GPU_PANEL_KINDS] = {
    "document", "welcome", "details", "solution-explorer", "statistics", "output", "find-results", "terminal",
};

struct GpuDocument;

// Syntax colors of one document: a SyntaxKind per byte.
struct GpuKinds {
    u8*                kinds;     // GPU_EDITOR_TEXT
    u32                length;
    const GpuDocument* document;
    u32                version;   // the text's version they were made for
    u32                epoch;     // the coloring table's epoch they were made with
    u64                used;
};

// A Solution Explorer view. View 0 shows the workspace's Explorer; the
// others have their own expanded nodes, carved when a solution loads.
struct GpuExplorerView {
    Explorer    explorer;
    b32         ready;           // `explorer` belongs to the loaded solution
    UiTreeView  tree;
    u32         selected_node;   // INVALID_INDEX when nothing is selected
};

// A document open in a tab: an editor buffer and its view. The buffers are
// carved once at start; opening a file copies it into them.
struct GpuDocument {
    b32   used;
    u32   panel;         // its docking panel
    u32   node;          // tree node, or INVALID_INDEX for files outside the solution
    u32   icon;          // Win32Icons slot
    u64   last_used;
    char* path;          // GPU_DOCUMENT_PATH bytes
    u32   language;      // SyntaxLanguage
    EditorBuffer editor;
    UiEditorView view;
};

struct GpuApp {
    Memory      memory;
    UiMemory    ui_memory;
    Ui          ui;
    HINSTANCE   instance;
    Renderer*   renderer;
    GlyphAtlas  atlas;
    Win32Window window;          // the main window (dock window 0)
    Win32Window floats[DOCK_MAX_WINDOWS];   // floating windows by dock window (0 unused)
    b32         sync_posted;     // GPU_WM_SYNC_WINDOWS is on its way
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
    Win32Icons  icons;
    RecentList  recent;
    wchar_t*    recent_file;     // %LOCALAPPDATA%\JooballinIDE\recent.ini, or empty
    b32         recent_error;
    wchar_t*    wide;            // WORKSPACE_PATH_CAPACITY wide characters for conversions

    // Docking: where every panel is.
    Dock        dock;
    UiDock      ui_dock;
    wchar_t*    layout_file;     // %LOCALAPPDATA%\JooballinIDE\layout.txt, or empty
    wchar_t*    toolchain_file;  // %LOCALAPPDATA%\JooballinIDE\toolchain.ini (the MSBuild found), or empty
    char*       layout_text;     // GPU_LAYOUT_BYTES
    u32         context_panel;   // the panel whose tab menu is open

    // Views.
    GpuExplorerView explorers[GPU_EXPLORER_VIEWS];
    u32         explorer_view;   // the view commands act on (the last one used)
    u32         selected_node;   // the node selected last in any view, INVALID_INDEX when none
    GpuDocument documents[GPU_DOCUMENT_SLOTS];
    u64         document_clock;
    GpuDocument welcome;         // read only, shown when nothing is open
    // Syntax colors of the documents drawn last (several can be visible in
    // different groups), made again when their text changes.
    GpuKinds    kinds[GPU_KINDS_CACHE];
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
    // Find in the active document (Ctrl+F).
    b32         find_open;
    UiTextField find_field;
    char        find_text[GPU_FIND_BYTES];
    u32         find_count;
    u32         find_version;    // text version find_count was counted for
    GpuDocument* find_document;
    // New Blank Solution / Add New Project: the dialog, what it asked for
    // (created once unsaved changes are settled) and the project to select
    // once the solution shows it.
    UiCreateDialog create;
    u32         create_kind;     // SCAFFOLD_SOLUTION, SCAFFOLD_ITEM, SCAFFOLD_PACKAGE_REFERENCE (Add Reference),
                                 // or SCAFFOLD_CPP_PROJECT for any project
    u32         create_request;  // the ScaffoldKind GPU_CMD_CREATE_RUN creates, or SCAFFOLD_NONE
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
    Revealer    revealer;        // Open Containing Folder
    b32         revealer_ready;
    u32         item_request;
    char        item_folder[UI_CREATE_LOCATION_CAPACITY];
    u32         create_template; // the template chosen last
    char        create_location[UI_CREATE_LOCATION_CAPACITY];   // where the last solution went
    u32         create_flags;    // ScaffoldFlags of the project created
    char        create_version[WORKSPACE_VERSION_CAPACITY];     // the package's version (Add Reference)
    // Add Reference: the project (an index into the loaded solution).
    u32         reference_project;
    u32         remove_kind;     // the ReferenceKind of the reference GPU_CMD_CREATE_RUN removes
    // Another program changed the solution's files: the watcher's thread
    // noticed, and the reload waits until nothing is in its way.
    SolutionWatcher watch;
    b32         watch_ready;
    b32         watch_pending;
    // Unsaved changes: the question asked before closing a tab or the solution.
    b32         prompt_open;
    s32         prompt_document; // the document slot being closed, or -1 for every document
    u32         prompt_command;  // what runs once answered (0 for closing prompt_tab)
    b32         unsaved_answered;   // the next command may discard unsaved changes
    b32         exit_confirmed;
    char        prompt_text[512];
    wchar_t*    pending_path;    // a dropped solution waiting for that answer
    char*       details;         // details of `details_node` (GPU_DETAILS_BYTES)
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
    u32         build_timer;         // the interval of GPU_TIMER_BUILD, 0 when stopped
    u32         build_seen;          // phase, result and "program runs" the toolbar showed last
    b32         build_was_busy;      // a build ran when it was polled last
    GpuDocument output;
    char*       output_chunk;        // GPU_OUTPUT_CHUNK
    b32         output_cr;           // the last chunk ended with a carriage return

    // The terminal: the shell's runner and the screen its output draws. The
    // shell starts when the panel first shows, in the solution's folder (the
    // user's profile without a solution); a solution that loads later moves
    // a session nothing was typed into there.
    TerminalRunner terminal;
    b32         terminal_ready;
    TerminalScreen terminal_screen;
    UiTerminalView terminal_view;
    char*       terminal_chunk;      // GPU_TERMINAL_CHUNK
    char*       terminal_input;      // GPU_TERMINAL_INPUT: what a frame typed
    char*       terminal_dir;        // GPU_DOCUMENT_PATH: where the session started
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
    char        counterpart_file[GPU_DOCUMENT_PATH];

    // Microsoft Defender exclusion offer.
    char*       defender_text;   // GPU_DEFENDER_BYTES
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

static GpuApp g_gpu;

static const char g_welcome_text[] =
    "Jooballin IDE\n"
    "\n"
    "Everything in these windows is drawn by the IDE's own Direct3D 11 renderer,\n"
    "TrueType rasterizer, glyph atlas and immediate-mode UI.\n"
    "\n"
    "  File > Open Solution (Ctrl+O), or drop a .sln/.slnx on the window\n"
    "  File > New > Blank Solution (Ctrl+Shift+N), File > Add > New Project\n"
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

// The rest of the application, one feature per file. Each part is compiled
// here, in this translation unit, in this order: a part may use anything
// defined above it or in the parts before it.
#include "win32_main_layout.cpp"
#include "win32_main_documents.cpp"
#include "win32_main_explorer.cpp"
#include "win32_main_finder.cpp"
#include "win32_main_defender.cpp"
#include "win32_main_build.cpp"
#include "win32_main_terminal.cpp"
#include "win32_main_commands.cpp"
#include "win32_main_dialogs.cpp"
#include "win32_main_execute.cpp"
#include "win32_main_views.cpp"
#include "win32_main_windows.cpp"
#include "win32_main_frame.cpp"
#include "win32_main_lifetime.cpp"
