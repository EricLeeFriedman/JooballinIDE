// workspace.h - the open solution and everything the UI shows about it.
//
// A solution is loaded on a background thread (parse, tree, explorer rows,
// search index start) so the UI stays responsive; the UI thread owns the
// solution arenas only while no load runs. Requests made during a load are
// coalesced: the newest path is loaded as soon as the running load ends and
// the result of the superseded load is thrown away.
//
// Everything here is platform independent; the platform layer adds what it
// needs through two hooks that run on the loader thread: `worker` after the
// tree is built (file icons) and `notify` when the load is done (to wake the
// UI thread, which then calls workspace_poll).
#pragma once

#include "exclusions.h"
#include "explorer.h"
#include "search.h"
#include "platform.h"

#define WORKSPACE_PATH_CAPACITY 32768
#define WORKSPACE_RECENT_CAPACITY 8
#define WORKSPACE_PREVIEW_MAX_BYTES MB(1)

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

// Toggle Header/Source: the file that pairs with the C/C++ file at `path`
// (tree_find_counterpart). A solution file in `path`'s folder comes first,
// then a file next to it on disk, then the solution's nearest one elsewhere.
// Sets *out (built in `arena`) and *node (INVALID_INDEX when the file is not
// one of the loaded solution's); returns 0 when nothing pairs with it.
b32    workspace_find_counterpart(Workspace* ws, Arena* arena, Arena* scratch, String path, String* out, u32* node);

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
