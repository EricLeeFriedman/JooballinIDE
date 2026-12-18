// workspace.h - the open solution and everything the UI shows about it.
//
// A solution is loaded on a background thread (parse, tree, explorer rows,
// search index start) so the UI stays responsive; the UI thread owns the
// solution arenas only while no load runs. Requests made during a load are
// coalesced: the newest path is loaded as soon as the running load ends and
// the result of the superseded load is thrown away.
//
// New solutions and projects are created on the same thread, right before
// the load that shows them (workspace_create): the files are written, then
// the solution is loaded as if it had been opened. References are removed
// the same way.
//
// A load of the solution that is open can keep the user's place
// (workspace_keep): the Solution Explorer's expanded nodes come back and the
// node of a file (the document being edited) is found in the new tree, both
// on the loader thread.
//
// Everything here is platform independent; the platform layer adds what it
// needs through two hooks that run on the loader thread: `worker` after the
// tree is built (file icons) and `notify` when the load is done (to wake the
// UI thread, which then calls workspace_poll).
#pragma once

#include "ide/exclusions.h"
#include "ide/explorer.h"
#include "code/search.h"
#include "base/platform.h"
#include "ide/scaffold.h"
#include "code/dotnet.h"

#define WORKSPACE_PATH_CAPACITY 32768
#define WORKSPACE_ERROR_CAPACITY 1024
#define WORKSPACE_VERSION_CAPACITY 128
#define WORKSPACE_RECENT_CAPACITY 8
#define WORKSPACE_PREVIEW_MAX_BYTES MB(1)
#define WORKSPACE_KEEP_EXPANDED 8192      // expanded nodes a reload keeps

enum WorkspaceState {
    WORKSPACE_EMPTY = 0,
    WORKSPACE_LOADING,
    WORKSPACE_READY,
    WORKSPACE_FAILED,     // the last load failed; nothing is shown
};

struct Workspace;
typedef void (*WorkspaceHookFn)(Workspace* workspace, void* user);

struct Workspace {
    Memory*      memory;
    SearchIndex* search;          // optional (null: no indexing)
    SolutionCapacity capacity;    // solution_default_capacity() unless changed before loading
    Solution     sol;
    Tree         tree;
    Explorer     explorer;
    u32          state;           // WorkspaceState
    char*        path;            // solution shown or being loaded (UTF-8)
    f64          ready_ms;        // request to ready, last load
    f64          tree_ms;
    f64          index_setup_ms;
    // CPU usage when the index run started (antivirus evidence).
    PlatformCpuUsage index_cpu;
    b32          index_cpu_ok;
    b32          index_watch;     // the index run of the loaded solution is not judged yet

    // Loader thread.
    PlatformThread thread;
    b32          thread_running;  // started and not joined yet
    volatile u32 thread_done;     // set by the loader as its last action
    char*        worker_path;
    b32          load_ok;         // written by the loader
    b32          pending;         // load `path` once the running load ends
    b32          discard;         // the running load's result is unwanted
    b32          rebuild_index;   // the next load rebuilds the symbol index
    b32          worker_rebuild;  // owned by the loader while it runs
    u64          request_start;

    // Creation before loading (workspace_create).
    u32          create_kind;     // ScaffoldKind created by the next load, SCAFFOLD_NONE for none
    char*        create_path;     // the project it creates (UTF-8)
    u32          worker_create;   // owned by the loader while it runs
    char*        worker_create_path;
    char*        create_item_path;        // the file it adds (SCAFFOLD_ITEM), or what a reference names
    char*        worker_create_item_path;
    char*        create_new_path;         // a renamed file's new path (SCAFFOLD_RENAME)
    String       recycle;                 // command line prefix of the Recycle Bin helper (scaffold_delete)
    char*        worker_create_new_path;
    u32          create_flags;            // ScaffoldFlags
    u32          worker_create_flags;
    char         create_version[WORKSPACE_VERSION_CAPACITY];        // the package's version (may be empty)
    char         worker_create_version[WORKSPACE_VERSION_CAPACITY];
    b32          create_ok;       // written by the loader
    u32          created;         // what the last finished load created (or failed to), until taken
    u32          created_node;    // the tree node of the project created (loader), or INVALID_INDEX
    char         create_error[WORKSPACE_ERROR_CAPACITY];   // why it failed (written by the loader)

    // Kept by the next load (workspace_keep): the file whose node it finds
    // and the expanded nodes. The loader saves their keys
    // (explorer_save_expanded) from the tree shown until then, which it
    // reads before it resets the solution arenas; a load that starts after
    // another one keeps the keys that one saved.
    b32          keep;
    b32          worker_keep;
    b32          worker_save;     // the loader saves the keys of old_explorer first
    Tree         old_tree;
    Explorer     old_explorer;
    char*        keep_path;
    char*        worker_keep_path;
    u64*         worker_keep_expanded;   // WORKSPACE_KEEP_EXPANDED
    u32          worker_keep_expanded_count;
    b32          kept;            // the last finished load kept them, until taken
    u32          kept_node;       // the node of keep_path in the new tree (loader), or INVALID_INDEX

    // What the C# projects compile against (dotnet_solution_spec), written
    // by the loader for C# completion's namespaces.
    char*        dotnet_spec;     // DOTNET_SPEC_CAPACITY
    u32          dotnet_spec_len;
    b32          dotnet_spec_truncated; // lines of it did not fit

    WorkspaceHookFn worker;       // loader thread, after the tree is built
    WorkspaceHookFn notify;       // loader thread, when it is done
    void*        user;
};

// Carves the path buffers from memory->permanent.
b32  workspace_init(Workspace* ws, Memory* memory, SearchIndex* search, WorkspaceHookFn worker,
                    WorkspaceHookFn notify, void* user);
// Waits for a running load and stops indexing.
void workspace_shutdown(Workspace* ws);
// Requests loading the solution at `path` (absolute). Returns 0 when the path
// cannot be used. A running load is superseded.
b32  workspace_open(Workspace* ws, String path);
// Loads the current solution again, optionally rebuilding its symbol index.
b32  workspace_reload(Workspace* ws, b32 rebuild_index);
// Requests creating a blank solution at `solution_path` (kind
// SCAFFOLD_SOLUTION), a project at `project_path` added to the solution at
// `solution_path` (with `flags`, ScaffoldFlags), an empty file at
// `item_path` added to the project at `project_path` (SCAFFOLD_ITEM;
// scaffold.h), or a reference of the project at `project_path` to the
// package `item_path` at `version` (SCAFFOLD_PACKAGE_REFERENCE) or the
// assembly file `item_path` (SCAFFOLD_ASSEMBLY_REFERENCE) or the C++
// project file `item_path` (SCAFFOLD_PROJECT_REFERENCE), or removing the
// reference named `item_path` of kind `flags` (a ReferenceKind: package,
// assembly or project; SCAFFOLD_REMOVE_REFERENCE) from the project at
// `project_path`, or setting the linker subsystem of the C++ project at
// `project_path` (SCAFFOLD_SUBSYSTEM: Windows with SCAFFOLD_WINDOWS_APP in
// `flags`, else Console), then loading that solution. It replaces any request in flight, like workspace_open.
// When a project, file or reference cannot be created the solution loads as
// it is; when a solution cannot be created nothing is loaded
// (WORKSPACE_EMPTY). Returns 0 when the paths cannot be used.
b32  workspace_create(Workspace* ws, u32 kind, String solution_path, String project_path, String item_path,
                      u32 flags, String version);
// Requests renaming the file at `old_path` to `new_path` on disk and in
// the files that list it (scaffold_rename: `project_path` is the project it
// is an item of, `old_path` itself for a project, or empty), then loading
// the solution at `solution_path`, like workspace_create (kind
// SCAFFOLD_RENAME). The load keeps the user's place (workspace_keep) with
// the renamed file in place of the old one, and its node is the one
// workspace_take_creation reports. Returns 0 when the paths cannot be used.
b32  workspace_rename(Workspace* ws, String solution_path, String project_path, String old_path, String new_path);
// Requests removing the file at `path` from the files that list it, and
// with SCAFFOLD_DELETE_FILE (`mode`, a ScaffoldDeleteMode) deleting it, or
// removing a project from the solution (scaffold_delete: `project_path` as
// for workspace_rename), then loading the solution at `solution_path`, like
// workspace_create (kind SCAFFOLD_DELETE). Files go to the Recycle Bin
// through `ws->recycle` (set once at start-up; empty deletes them for good).
// Returns 0 when the paths cannot be used.
b32  workspace_delete(Workspace* ws, String solution_path, String project_path, String path, u32 mode);
// What the last finished load created: 1 once (and never for a load that
// was superseded or closed) with its ScaffoldKind and, when it failed, a
// sentence saying why in *error (null when it worked). *node is the tree
// node of the project or file created (a C# project created with its
// Program.cs, or a Windows application with its <name>.cpp: that file; a
// renamed file or project; a project whose subsystem was set), found by the loader (INVALID_INDEX for a
// solution, a reference, a failure or a project or file the tree does not
// show).
b32  workspace_take_creation(Workspace* ws, u32* kind, const char** error, u32* node);
// Makes the next load keep the user's place when it loads the solution that
// is open: the expanded nodes of the Solution Explorer and the node of the
// file at `path` (may be empty). Call it right before workspace_reload or
// workspace_create; a load of another solution keeps nothing.
void workspace_keep(Workspace* ws, String path);
// Whether the last finished load kept the user's place: 1 once, with the
// node of the kept file in *node (INVALID_INDEX when the new tree does not
// show it).
b32  workspace_take_kept(Workspace* ws, u32* node);
void workspace_close(Workspace* ws);
// Finishes a load whose thread is done and starts a queued one. Call it on
// the UI thread when notified (and whenever convenient: it never blocks
// while the loader works). Returns 1 when the state changed.
b32  workspace_poll(Workspace* ws);
// Waits for the running load to end, then polls (tests, shutdown).
void workspace_wait(Workspace* ws);
inline b32 workspace_ready(const Workspace* ws) { return ws->state == WORKSPACE_READY; }

// Once the index run of the loaded solution has finished: what Microsoft
// Defender (or another scanner) cost meanwhile. Returns 1 only once per
// load; `scratch` holds the process list temporarily.
b32    workspace_take_index_evidence(Workspace* ws, Arena* scratch, ExclusionEvidence* out);

// The status bar text (UTF-8, zero terminated). Returns its length.
u32    workspace_status(Workspace* ws, char* out, u32 capacity);
// "Name: value" lines describing `node`, built in `arena`.
String workspace_details(Workspace* ws, Arena* arena, u32 node);
// Display name of a node kind ("Project", "File", ...).
const char* workspace_kind_name(u32 kind);
// Whether a file is shown as text when it is opened (by extension).
b32    workspace_is_text_file(String path);

// Toggle Header/Source on disk: the file in `path`'s folder that pairs with
// the C/C++ file at `path` (tree_counterpart_kind), trying the extensions in
// order (.cpp before .c). Reads the disk, so it runs on the
// CounterpartFinder's thread. Sets *out (built in `arena`); returns 0 when
// none exists.
b32    workspace_counterpart_on_disk(Arena* arena, Arena* scratch, String path, String* out);

// The thread that looks for counterparts on disk, so the UI thread never
// touches the disk: post the active file, then read the answer once `notify`
// (called on that thread) has run. A newer post replaces the one in flight;
// only the newest answer is kept.
#define COUNTERPART_PATH_CAPACITY 4096

struct CounterpartFinder {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);
    void*             user;
    // Under `lock`: the newest request and the newest answer.
    char  request[COUNTERPART_PATH_CAPACITY];
    u32   request_length;
    u32   posted;          // the newest request's number
    char  answer[COUNTERPART_PATH_CAPACITY];
    u32   answer_length;   // 0 when nothing pairs with the file
    u32   answered;        // the number of the request `answer` is for
    // The thread's.
    char  path[COUNTERPART_PATH_CAPACITY];
    u8    scratch_block[KB(64)];
    Arena scratch;
    b32   started;
};

// Starts the thread (at start-up). `notify` may be null.
b32  counterpart_finder_init(CounterpartFinder* f, void (*notify)(void* user), void* user);
void counterpart_finder_shutdown(CounterpartFinder* f);
// Posts the file to look for the counterpart of. Returns the request's
// number, or 0 when it cannot be posted (not started, or the path is too long).
u32  counterpart_finder_post(CounterpartFinder* f, String path);
// The answer to `request`: 1 once it is in, with the counterpart's path in
// `out` (*length 0 when nothing pairs with the file); 0 while it is looked
// for, after a newer request replaced it, or when `capacity` is too small.
b32  counterpart_finder_answer(CounterpartFinder* f, u32 request, char* out, u32 capacity, u32* length);

// The thread that finds Add New Item's default names on disk
// (scaffold_free_item_name), so the UI thread never touches the disk and the
// cost does not grow with the project: post the folder and the templates,
// then read the names once `notify` (called on that thread) has run. A newer
// post replaces the one in flight; only the newest answer is kept.
#define ITEM_NAME_MAX_TEMPLATES 2
#define ITEM_NAME_CAPACITY 64

// A template's name parts; the text must outlive the request (static text).
struct ItemNameTemplate {
    String stem;        // "Source"
    String extension;   // ".cpp"
    b32    numbered;    // the first name has a number too (CodeFile1.cs)
};

struct ItemNameFinder {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);
    void*             user;
    // Under `lock`: the newest request and the newest answer.
    char             folder[COUNTERPART_PATH_CAPACITY];
    u32              folder_length;
    ItemNameTemplate templates[ITEM_NAME_MAX_TEMPLATES];
    u32              template_count;
    volatile u32     posted;      // the newest request's number
    char             names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    u32              answered;    // the number of the request `names` are for
    // The thread's.
    char             path[COUNTERPART_PATH_CAPACITY];
    u8               scratch_block[KB(64)];
    Arena            scratch;
    b32              started;
};

// Starts the thread (at start-up). `notify` may be null.
b32  item_name_finder_init(ItemNameFinder* f, void (*notify)(void* user), void* user);
void item_name_finder_shutdown(ItemNameFinder* f);
// Posts a folder and up to ITEM_NAME_MAX_TEMPLATES templates. Returns the
// request's number, or 0 when it cannot be posted (not started, no
// templates, or the folder is too long).
u32  item_name_finder_post(ItemNameFinder* f, String folder, const ItemNameTemplate* templates, u32 count);
// The answer to `request`: 1 once it is in, with each template's name in
// `names` (empty when none was free); 0 while it is looked for or after a
// newer request replaced it.
b32  item_name_finder_answer(ItemNameFinder* f, u32 request, char (*names)[ITEM_NAME_CAPACITY], u32 count);

// Reads a text file for viewing: at most `max_bytes`, no NUL bytes, valid
// UTF-8 (a byte order mark is skipped). On failure returns 0 and sets
// *error to a sentence for the user.
b32    workspace_read_text(Arena* dest, Arena* scratch, String path, u64 max_bytes, String* out, const char** error);

// ---------------------------------------------------------------------------
// Recently opened solutions, newest first.

struct RecentList {
    char* paths;     // WORKSPACE_RECENT_CAPACITY zero-terminated paths of WORKSPACE_PATH_CAPACITY bytes
    u32   count;
};

b32    recent_init(RecentList* list, Arena* arena);
// Moves `path` to the front (adding it, and dropping the oldest entry when
// the list is full). Paths are compared exactly.
void   recent_add(RecentList* list, String path);
void   recent_remove(RecentList* list, u32 index);
String recent_get(const RecentList* list, u32 index);
