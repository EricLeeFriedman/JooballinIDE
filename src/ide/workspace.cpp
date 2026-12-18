// workspace.cpp - background solution loading, status text, details and
// text previews.
#include "ide/workspace.h"
#include "base/text.h"

#include <stdio.h>

static const char* const k_kind_names[NODE_KIND_COUNT] = {
    "Solution", "Solution Folder", "Solution Item", "Project", "Unavailable Project", "Folder",
    "File", "Group", "Reference", "Target", "Property", "Diagnostic",
};

const char* workspace_kind_name(u32 kind) {
    return kind < NODE_KIND_COUNT ? k_kind_names[kind] : "Item";
}

b32 workspace_init(Workspace* ws, Memory* memory, SearchIndex* search, WorkspaceHookFn worker,
                   WorkspaceHookFn notify, void* user) {
    memset(ws, 0, sizeof(*ws));
    ws->path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->create_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_create_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->create_item_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_create_item_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->create_new_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_create_new_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->dotnet_spec = (char*)arena_push_zero(&memory->permanent, DOTNET_SPEC_CAPACITY, 1);
    ws->keep_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_keep_path = (char*)arena_push_zero(&memory->permanent, WORKSPACE_PATH_CAPACITY, 1);
    ws->worker_keep_expanded = ARENA_PUSH_ARRAY(&memory->permanent, u64, WORKSPACE_KEEP_EXPANDED);
    if (!ws->path || !ws->worker_path || !ws->create_path || !ws->worker_create_path || !ws->create_item_path ||
        !ws->worker_create_item_path || !ws->create_new_path || !ws->worker_create_new_path || !ws->dotnet_spec ||
        !ws->keep_path || !ws->worker_keep_path || !ws->worker_keep_expanded) {
        return 0;
    }
    ws->memory = memory;
    ws->search = search;
    ws->created_node = INVALID_INDEX;
    ws->kept_node = INVALID_INDEX;
    ws->capacity = solution_default_capacity();
    ws->worker = worker;
    ws->notify = notify;
    ws->user = user;
    return 1;
}

// ---------------------------------------------------------------------------
// Loading.

// The MSBuild item a reference of `kind` (ReferenceKind) is written as, or
// "" for one that cannot be removed.
static String workspace_reference_item(u32 kind) {
    switch (kind) {
    case REFERENCE_PACKAGE: return STR("PackageReference");
    case REFERENCE_ASSEMBLY: return STR("Reference");
    case REFERENCE_PROJECT: return STR("ProjectReference");
    default: return str_make("", 0);
    }
}

// The node of the file at `path` (a project, solution or solution item
// too), or INVALID_INDEX.
static u32 workspace_find_node(Workspace* ws, String path) {
    if (!path.len) return INVALID_INDEX;
    for (u32 node = 0; node < ws->tree.count; ++node) {
        String found = tree_node_path(&ws->tree, &ws->sol, node);
        if (found.len == path.len && path_eq(found, path)) return node;
    }
    return INVALID_INDEX;
}

static void workspace_loader(void* data) {
    Workspace* ws = (Workspace*)data;
    Memory* memory = ws->memory;
    b32 ok = 1;
    if (ws->worker_save) {
        // The tree shown until now is still in the solution arenas (nothing
        // else reads it while the load runs): what was expanded in it is
        // saved before they are reset for this load.
        ws->worker_keep_expanded_count = explorer_save_expanded(&ws->old_explorer, ws->worker_keep_expanded,
                                                                WORKSPACE_KEEP_EXPANDED);
        memset(&ws->old_tree, 0, sizeof(ws->old_tree));
        memset(&ws->old_explorer, 0, sizeof(ws->old_explorer));
        memory_reset_solution(memory);
    }
    if (ws->worker_create != SCAFFOLD_NONE) {
        // The solution arenas are empty until the load: borrow them.
        String solution = str_cstr(ws->worker_path);
        u64 seed = platform_ticks() ^ str_hash_nocase(solution) ^ ((u64)ws->worker_create << 56);
        if (ws->worker_create == SCAFFOLD_ITEM) {
            ws->create_ok = scaffold_create_item(&memory->files, &memory->scratch, str_cstr(ws->worker_create_path),
                                                 str_cstr(ws->worker_create_item_path), ws->create_error,
                                                 sizeof(ws->create_error));
        } else if (ws->worker_create == SCAFFOLD_PACKAGE_REFERENCE ||
                   ws->worker_create == SCAFFOLD_ASSEMBLY_REFERENCE ||
                   ws->worker_create == SCAFFOLD_PROJECT_REFERENCE) {
            ws->create_ok = scaffold_create_reference(&memory->files, &memory->scratch,
                                                      str_cstr(ws->worker_create_path), ws->worker_create,
                                                      str_cstr(ws->worker_create_item_path),
                                                      str_cstr(ws->worker_create_version), ws->create_error,
                                                      sizeof(ws->create_error));
        } else if (ws->worker_create == SCAFFOLD_RENAME) {
            ws->create_ok = scaffold_rename(&memory->files, &memory->scratch, solution,
                                            str_cstr(ws->worker_create_path), str_cstr(ws->worker_create_item_path),
                                            str_cstr(ws->worker_create_new_path), ws->create_error,
                                            sizeof(ws->create_error));
            // The file being edited may be the one renamed.
            String old_path = str_cstr(ws->worker_create_item_path);
            if (ws->create_ok && ws->worker_keep && path_eq(str_cstr(ws->worker_keep_path), old_path)) {
                u32 n = (u32)strlen(ws->worker_create_new_path);
                memcpy(ws->worker_keep_path, ws->worker_create_new_path, n + 1);
            }
        } else if (ws->worker_create == SCAFFOLD_DELETE) {
            ws->create_ok = scaffold_delete(&memory->files, &memory->scratch, solution,
                                            str_cstr(ws->worker_create_path), str_cstr(ws->worker_create_item_path),
                                            ws->worker_create_flags, ws->recycle, ws->create_error,
                                            sizeof(ws->create_error));
        } else if (ws->worker_create == SCAFFOLD_SUBSYSTEM) {
            ws->create_ok = scaffold_set_project_subsystem(&memory->files, &memory->scratch,
                                                           str_cstr(ws->worker_create_path),
                                                           (ws->worker_create_flags & SCAFFOLD_WINDOWS_APP) != 0,
                                                           ws->create_error, sizeof(ws->create_error));
        } else if (ws->worker_create == SCAFFOLD_REMOVE_REFERENCE) {
            ws->create_ok = scaffold_delete_reference(&memory->files, &memory->scratch,
                                                      str_cstr(ws->worker_create_path),
                                                      workspace_reference_item(ws->worker_create_flags),
                                                      str_cstr(ws->worker_create_item_path), ws->create_error,
                                                      sizeof(ws->create_error));
        } else {
            ws->create_ok = scaffold_create(&memory->files, &memory->scratch, ws->worker_create, solution,
                                            str_cstr(ws->worker_create_path), ws->worker_create_flags, seed,
                                            ws->create_error, sizeof(ws->create_error));
        }
        // The load gets them as fresh as before (not even marked full).
        memory_reset_solution(memory);
        // Without its project (or file) the solution still loads; without
        // the solution there is nothing to load.
        ok = ws->create_ok || ws->worker_create != SCAFFOLD_SOLUTION;
    }
    ok = ok && solution_load(memory, str_cstr(ws->worker_path), ws->capacity, &ws->sol);
    if (ok) {
        u64 start = platform_ticks();
        ok = tree_build(&ws->tree, &ws->sol, memory) && explorer_init(&ws->explorer, &memory->scratch, &ws->tree);
        ws->tree_ms = platform_ticks_to_ms(platform_ticks() - start);
    }
    if (ok && ws->worker_keep) {
        // The user's place in the solution that was open: what was expanded
        // and the file being edited, found here so the UI thread never scans
        // the tree.
        explorer_restore_expanded(&ws->explorer, &memory->scratch, ws->worker_keep_expanded,
                                  ws->worker_keep_expanded_count);
        ws->kept_node = workspace_find_node(ws, str_cstr(ws->worker_keep_path));
    }
    // A project whose subsystem changed is selected again too.
    b32 project_created = ws->worker_create == SCAFFOLD_CPP_PROJECT || ws->worker_create == SCAFFOLD_CSHARP_PROJECT ||
                          ws->worker_create == SCAFFOLD_SUBSYSTEM;
    if (ok && ws->create_ok && (project_created || ws->worker_create == SCAFFOLD_ITEM)) {
        // The node the UI selects (the project, or the file in it: a new C#
        // project's Program.cs, which opens like Visual Studio's), found
        // here so the UI thread never scans the tree.
        ArenaMark mark = arena_mark(&memory->scratch);
        b32 item = ws->worker_create == SCAFFOLD_ITEM;
        String created = str_cstr(item ? ws->worker_create_item_path : ws->worker_create_path);
        if (ws->worker_create == SCAFFOLD_CSHARP_PROJECT && (ws->worker_create_flags & SCAFFOLD_PROGRAM)) {
            String program = str_concat3(&memory->scratch, path_directory(created), STR(PATH_SEP_STR),
                                         STR(SCAFFOLD_PROGRAM_FILE));
            if (program.len) {
                created = program;
                item = 1;
            }
        }
        // A new Windows application opens its <name>.cpp (wWinMain).
        if (ws->worker_create == SCAFFOLD_CPP_PROJECT && (ws->worker_create_flags & SCAFFOLD_WINDOWS_APP) &&
            !(ws->worker_create_flags & SCAFFOLD_STATIC_LIBRARY)) {
            String source = str_concat3(&memory->scratch, path_directory(created), STR(PATH_SEP_STR),
                                        str_concat(&memory->scratch, path_stem(created), STR(".cpp")));
            if (source.len) {
                created = source;
                item = 1;
            }
        }
        for (u32 node = 0; node < ws->tree.count; ++node) {
            const TreeNode* n = &ws->tree.nodes[node];
            b32 found = item ? n->kind == NODE_FILE && n->ref < ws->sol.item_count &&
                                   path_eq(ws->sol.items[n->ref].abs_path, created)
                             : n->kind == NODE_PROJECT && n->ref < ws->sol.project_count &&
                                   path_eq(ws->sol.projects[n->ref].abs_path, created);
            if (found) {
                ws->created_node = node;
                break;
            }
        }
        arena_restore(mark);
    }
    if (ok && ws->create_ok && ws->worker_create == SCAFFOLD_RENAME) {
        ws->created_node = workspace_find_node(ws, str_cstr(ws->worker_create_new_path));
    }
    // What C# completion reads namespaces from (the UI hands it on).
    ws->dotnet_spec_len = 0;
    ws->dotnet_spec_truncated = 0;
    if (ok) {
        ws->dotnet_spec_len = dotnet_solution_spec(&ws->sol, &memory->scratch, ws->dotnet_spec, DOTNET_SPEC_CAPACITY,
                                                   &ws->dotnet_spec_truncated);
    }
    if (ok && ws->worker) ws->worker(ws, ws->user);
    if (ok && ws->search) {
        // The symbol cache lives next to the solution in a hidden .jooballin
        // directory.
        ArenaMark mark = arena_mark(&memory->scratch);
        String sln = ws->sol.path;
        String dir = path_directory(sln);
        String name = path_file_name(sln);
        String cache = str_make("", 0);
        if (dir.len) {
            cache = str_concat3(&memory->scratch, dir, STR(PATH_SEP_STR ".jooballin" PATH_SEP_STR), name);
            cache = str_concat(&memory->scratch, cache, STR(".index"));
        }
        ws->index_cpu_ok = platform_cpu_usage(&memory->scratch, &ws->index_cpu);
        u64 start = platform_ticks();
        if (ws->worker_rebuild) search_index_rebuild(ws->search, &ws->tree, &ws->sol, cache);
        else search_index_begin(ws->search, &ws->tree, &ws->sol, cache);
        ws->index_setup_ms = platform_ticks_to_ms(platform_ticks() - start);
        arena_restore(mark);
    }
    ws->load_ok = ok;
    atomic_store_u32(&ws->thread_done, 1);
    if (ws->notify) ws->notify(ws, ws->user);
}

static void workspace_start(Workspace* ws) {
    memcpy(ws->worker_path, ws->path, strlen(ws->path) + 1);
    ws->worker_rebuild = ws->rebuild_index;
    ws->rebuild_index = 0;
    ws->worker_create = ws->create_kind;
    ws->create_kind = SCAFFOLD_NONE;
    memcpy(ws->worker_create_path, ws->create_path, strlen(ws->create_path) + 1);
    memcpy(ws->worker_create_item_path, ws->create_item_path, strlen(ws->create_item_path) + 1);
    memcpy(ws->worker_create_new_path, ws->create_new_path, strlen(ws->create_new_path) + 1);
    ws->worker_create_flags = ws->create_flags;
    memcpy(ws->worker_create_version, ws->create_version, sizeof(ws->create_version));
    ws->worker_keep = ws->keep;
    ws->keep = 0;
    ws->worker_keep_path[0] = 0;
    if (ws->worker_keep) memcpy(ws->worker_keep_path, ws->keep_path, strlen(ws->keep_path) + 1);
    // The expansion of the tree shown now is saved by the loader; a load
    // started after another one (nothing is shown) keeps what that one saved.
    ws->worker_save = ws->worker_keep && ws->state == WORKSPACE_READY && ws->explorer.rows != 0;
    if (ws->worker_save) {
        ws->old_tree = ws->tree;
        ws->old_explorer = ws->explorer;
        ws->old_explorer.tree = &ws->old_tree;
    } else if (!ws->worker_keep) {
        ws->worker_keep_expanded_count = 0;
    }
    ws->kept = 0;
    ws->kept_node = INVALID_INDEX;
    ws->create_ok = 0;
    ws->created = SCAFFOLD_NONE;
    ws->created_node = INVALID_INDEX;
    ws->create_error[0] = 0;
    ws->pending = 0;
    ws->discard = 0;
    ws->load_ok = 0;
    ws->thread_done = 0;
    ws->index_cpu_ok = 0;
    ws->index_watch = 0;
    memset(&ws->sol, 0, sizeof(ws->sol));
    memset(&ws->tree, 0, sizeof(ws->tree));
    memset(&ws->explorer, 0, sizeof(ws->explorer));
    if (!ws->worker_save) memory_reset_solution(ws->memory);
    ws->state = WORKSPACE_LOADING;
    if (platform_thread_start(&ws->thread, workspace_loader, ws)) {
        ws->thread_running = 1;
    } else {
        if (ws->worker_save) memory_reset_solution(ws->memory);
        ws->worker_save = 0;
        ws->state = WORKSPACE_FAILED;
    }
}

// Loads `path` now, or once the running load ends.
static b32 workspace_request(Workspace* ws, String path) {
    // A queued index rebuild and the user's place only survive a reload of
    // the same solution.
    if (strlen(ws->path) != path.len || memcmp(ws->path, path.data, path.len) != 0) {
        ws->rebuild_index = 0;
        ws->keep = 0;
    }
    memmove(ws->path, path.data, path.len);
    ws->path[path.len] = 0;
    ws->request_start = platform_ticks();
    if (ws->thread_running) {
        // The loader owns the solution arenas until it ends; the newest
        // request is loaded then.
        ws->pending = 1;
        ws->discard = 1;
        ws->state = WORKSPACE_LOADING;
        return 1;
    }
    workspace_start(ws);
    return 1;
}

b32 workspace_open(Workspace* ws, String path) {
    if (!path.len || path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    ws->create_kind = SCAFFOLD_NONE;
    return workspace_request(ws, path);
}

b32 workspace_create(Workspace* ws, u32 kind, String solution_path, String project_path, String item_path,
                     u32 flags, String version) {
    if (kind == SCAFFOLD_NONE || kind == SCAFFOLD_RENAME || kind == SCAFFOLD_DELETE || kind >= SCAFFOLD_KIND_COUNT) {
        return 0;
    }
    b32 adds = kind == SCAFFOLD_ITEM || kind == SCAFFOLD_PACKAGE_REFERENCE || kind == SCAFFOLD_ASSEMBLY_REFERENCE ||
               kind == SCAFFOLD_PROJECT_REFERENCE || kind == SCAFFOLD_REMOVE_REFERENCE;
    if (!solution_path.len || solution_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (kind != SCAFFOLD_SOLUTION && (!project_path.len || project_path.len >= WORKSPACE_PATH_CAPACITY)) return 0;
    if (adds && (!item_path.len || item_path.len >= WORKSPACE_PATH_CAPACITY)) return 0;
    if (kind != SCAFFOLD_PACKAGE_REFERENCE) version = str_make("", 0);
    if (version.len >= WORKSPACE_VERSION_CAPACITY) return 0;
    if (kind == SCAFFOLD_SOLUTION) project_path = str_make("", 0);
    if (!adds) item_path = str_make("", 0);
    memmove(ws->create_path, project_path.data, project_path.len);
    ws->create_path[project_path.len] = 0;
    memmove(ws->create_item_path, item_path.data, item_path.len);
    ws->create_item_path[item_path.len] = 0;
    memmove(ws->create_version, version.data, version.len);
    ws->create_version[version.len] = 0;
    ws->create_flags = flags;
    ws->create_kind = kind;
    return workspace_request(ws, solution_path);
}

b32 workspace_rename(Workspace* ws, String solution_path, String project_path, String old_path, String new_path) {
    if (!solution_path.len || solution_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (project_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (!old_path.len || old_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (!new_path.len || new_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    memmove(ws->create_path, project_path.data, project_path.len);
    ws->create_path[project_path.len] = 0;
    memmove(ws->create_item_path, old_path.data, old_path.len);
    ws->create_item_path[old_path.len] = 0;
    memmove(ws->create_new_path, new_path.data, new_path.len);
    ws->create_new_path[new_path.len] = 0;
    ws->create_version[0] = 0;
    ws->create_flags = 0;
    ws->create_kind = SCAFFOLD_RENAME;
    return workspace_request(ws, solution_path);
}

b32 workspace_delete(Workspace* ws, String solution_path, String project_path, String path, u32 mode) {
    if (!solution_path.len || solution_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (project_path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (!path.len || path.len >= WORKSPACE_PATH_CAPACITY) return 0;
    if (mode != SCAFFOLD_DELETE_REMOVE && mode != SCAFFOLD_DELETE_FILE) return 0;
    memmove(ws->create_path, project_path.data, project_path.len);
    ws->create_path[project_path.len] = 0;
    memmove(ws->create_item_path, path.data, path.len);
    ws->create_item_path[path.len] = 0;
    ws->create_new_path[0] = 0;
    ws->create_version[0] = 0;
    ws->create_flags = mode;
    ws->create_kind = SCAFFOLD_DELETE;
    return workspace_request(ws, solution_path);
}

b32 workspace_take_creation(Workspace* ws, u32* kind, const char** error, u32* node) {
    if (ws->created == SCAFFOLD_NONE) return 0;
    *kind = ws->created;
    *error = ws->create_ok ? 0 : ws->create_error;
    *node = ws->created_node < ws->tree.count ? ws->created_node : INVALID_INDEX;
    ws->created = SCAFFOLD_NONE;
    return 1;
}

void workspace_keep(Workspace* ws, String path) {
    ws->keep = 1;
    if (path.len >= WORKSPACE_PATH_CAPACITY) path = str_make("", 0);
    memmove(ws->keep_path, path.data, path.len);
    ws->keep_path[path.len] = 0;
}

b32 workspace_take_kept(Workspace* ws, u32* node) {
    if (!ws->kept) return 0;
    *node = ws->kept_node < ws->tree.count ? ws->kept_node : INVALID_INDEX;
    ws->kept = 0;
    return 1;
}

b32 workspace_reload(Workspace* ws, b32 rebuild_index) {
    if (!ws->path[0]) return 0;
    ws->rebuild_index = rebuild_index;
    char* path = ws->path;
    String current = str_make(path, (u32)strlen(path));
    // workspace_open keeps rebuild_index for the same path.
    return workspace_open(ws, current);
}

void workspace_close(Workspace* ws) {
    ws->path[0] = 0;
    ws->create_kind = SCAFFOLD_NONE;
    ws->index_watch = 0;
    ws->rebuild_index = 0;
    ws->keep = 0;
    ws->kept = 0;
    ws->state = WORKSPACE_EMPTY;
    if (ws->thread_running) {
        ws->pending = 0;
        ws->discard = 1;
        return;
    }
    if (ws->search) search_index_cancel(ws->search);
    memset(&ws->sol, 0, sizeof(ws->sol));
    memset(&ws->tree, 0, sizeof(ws->tree));
    memset(&ws->explorer, 0, sizeof(ws->explorer));
    memory_reset_solution(ws->memory);
}

b32 workspace_poll(Workspace* ws) {
    if (!ws->thread_running || !atomic_load_u32(&ws->thread_done)) return 0;
    platform_thread_join(&ws->thread);
    ws->thread_running = 0;
    if (ws->pending) {
        workspace_start(ws);
        return 1;
    }
    if (ws->discard) {
        if (ws->search) search_index_cancel(ws->search);
        memset(&ws->sol, 0, sizeof(ws->sol));
        memset(&ws->tree, 0, sizeof(ws->tree));
        memset(&ws->explorer, 0, sizeof(ws->explorer));
        memory_reset_solution(ws->memory);
        return 1;
    }
    ws->created = ws->worker_create;
    ws->kept = ws->worker_keep && ws->load_ok;
    // A solution that could not be created leaves nothing open.
    b32 nothing = ws->worker_create == SCAFFOLD_SOLUTION && !ws->create_ok;
    if (nothing) {
        ws->path[0] = 0;
        if (ws->search) search_index_cancel(ws->search);
    }
    ws->state = ws->load_ok ? WORKSPACE_READY : nothing ? WORKSPACE_EMPTY : WORKSPACE_FAILED;
    if (ws->load_ok && ws->sol.format == SOLUTION_FORMAT_FOLDER && ws->sol.path.len < WORKSPACE_PATH_CAPACITY &&
        !solution_path_is_folder(str_cstr(ws->path))) {
        // A folder named without its trailing separator is kept by the path
        // that says it is one (recent list, open tabs).
        memcpy(ws->path, ws->sol.path.data, ws->sol.path.len);
        ws->path[ws->sol.path.len] = 0;
    }
    ws->index_watch = ws->load_ok && ws->search && ws->index_cpu_ok;
    ws->ready_ms = platform_ticks_to_ms(platform_ticks() - ws->request_start);
    if (!ws->load_ok) {
        memset(&ws->sol, 0, sizeof(ws->sol));
        memset(&ws->tree, 0, sizeof(ws->tree));
        memset(&ws->explorer, 0, sizeof(ws->explorer));
        memory_reset_solution(ws->memory);
    }
    return 1;
}

void workspace_wait(Workspace* ws) {
    while (ws->thread_running) {
        if (!atomic_load_u32(&ws->thread_done)) {
            platform_sleep_ms(1);
            continue;
        }
        workspace_poll(ws);
    }
}

void workspace_shutdown(Workspace* ws) {
    if (ws->thread_running) {
        ws->pending = 0;
        ws->discard = 1;
        platform_thread_join(&ws->thread);
        ws->thread_running = 0;
    }
    if (ws->search) search_index_cancel(ws->search);
}

b32 workspace_take_index_evidence(Workspace* ws, Arena* scratch, ExclusionEvidence* out) {
    if (!ws->index_watch || ws->state != WORKSPACE_READY || !ws->search) return 0;
    SearchProgress progress;
    search_progress(ws->search, &progress);
    if (progress.state != SEARCH_STATE_READY) return 0;
    ws->index_watch = 0;
    PlatformCpuUsage now;
    ArenaMark mark = arena_mark(scratch);
    b32 ok = platform_cpu_usage(scratch, &now);
    arena_restore(mark);
    if (!ok) return 0;
    out->files_parsed = progress.files_parsed;
    out->process_ms = now.process_ms - ws->index_cpu.process_ms;
    out->antimalware_ms = now.antimalware_ms > ws->index_cpu.antimalware_ms
                              ? now.antimalware_ms - ws->index_cpu.antimalware_ms : 0;
    out->antimalware_running = now.antimalware_running && ws->index_cpu.antimalware_running;
    return 1;
}

// ---------------------------------------------------------------------------
// Status and details.

u32 workspace_status(Workspace* ws, char* out, u32 capacity) {
    if (capacity == 0) return 0;
    int n = 0;
    Memory* m = ws->memory;
    switch (ws->state) {
    case WORKSPACE_READY: {
        u64 used = m->files.used + m->strings.used + m->model.used + m->tree.used + m->scratch.used;
        if (ws->sol.format == SOLUTION_FORMAT_FOLDER) {
            u32 targets = ws->sol.cmake_target_count;
            n = snprintf(out, capacity,
                         "%u CMake target%s | %u files | %u nodes | ready %.1f ms (load %.1f, tree %.1f) | "
                         "%.1f MB of %.0f MB%s",
                         targets, targets == 1 ? "" : "s", ws->tree.file_count, ws->tree.count, ws->ready_ms,
                         ws->sol.load_ms, ws->tree_ms, (f64)used / (1024.0 * 1024.0),
                         (f64)m->block_size / (1024.0 * 1024.0),
                         (ws->sol.truncated || ws->tree.truncated) ? " | TRUNCATED: capacity exhausted" : "");
            break;
        }
        n = snprintf(out, capacity,
                     "%u of %u projects loaded | %u files | %u nodes | ready %.1f ms (load %.1f, tree %.1f) | "
                     "%.1f MB of %.0f MB%s",
                     ws->tree.loaded_projects, ws->sol.project_count, ws->tree.file_count, ws->tree.count,
                     ws->ready_ms, ws->sol.load_ms, ws->tree_ms, (f64)used / (1024.0 * 1024.0),
                     (f64)m->block_size / (1024.0 * 1024.0),
                     (ws->sol.truncated || ws->tree.truncated) ? " | TRUNCATED: capacity exhausted" : "");
        break;
    }
    case WORKSPACE_LOADING:
        n = snprintf(out, capacity, "%s",
                     ws->pending ? "Waiting for the previous load; latest solution queued..."
                     : ws->worker_create == SCAFFOLD_SOLUTION ? "Creating the solution..."
                     : ws->worker_create == SCAFFOLD_ITEM     ? "Adding the file..."
                     : ws->worker_create == SCAFFOLD_PACKAGE_REFERENCE ||
                             ws->worker_create == SCAFFOLD_ASSEMBLY_REFERENCE ||
                             ws->worker_create == SCAFFOLD_PROJECT_REFERENCE
                         ? "Adding the reference..."
                     : ws->worker_create == SCAFFOLD_REMOVE_REFERENCE ? "Removing the reference..."
                     : ws->worker_create == SCAFFOLD_RENAME           ? "Renaming..."
                     : ws->worker_create == SCAFFOLD_DELETE           ? "Deleting..."
                     : ws->worker_create != SCAFFOLD_NONE ? "Creating the project..."
                                                          : ws->path && solution_path_is_folder(str_cstr(ws->path))
                                                          ? "Loading folder in background..."
                                                          : "Loading solution in background...");
        break;
    case WORKSPACE_FAILED:
        n = snprintf(out, capacity, "Unable to open %s", ws->path);
        break;
    default:
        n = snprintf(out, capacity, "Ready - open a .sln or .slnx file (Ctrl+O) or drop one on the window, or open a "
                                    "folder (Ctrl+Shift+Alt+O)");
        break;
    }
    if (n < 0) n = 0;
    if ((u32)n >= capacity) n = (int)capacity - 1;
    return (u32)n;
}

static void workspace_append(Arena* arena, String s) {
    if (!s.len) return;
    char* dest = (char*)arena_push(arena, s.len, 1);
    if (dest) memcpy(dest, s.data, s.len);
}

static void workspace_line(Arena* arena, String name, String value) {
    workspace_append(arena, name);
    workspace_append(arena, STR(": "));
    workspace_append(arena, value);
    workspace_append(arena, STR("\n"));
}

String workspace_details(Workspace* ws, Arena* arena, u32 node_index) {
    char* start = (char*)arena_push(arena, 0, 1);
    if (ws->state != WORKSPACE_READY || node_index >= ws->tree.count) return str_make(start, 0);
    TreeNode* node = &ws->tree.nodes[node_index];
    Solution* sol = &ws->sol;
    char number[32];
    workspace_line(arena, STR("Name"), node->label);
    workspace_line(arena, STR("Kind"), str_cstr(workspace_kind_name(node->kind)));
    String path = tree_node_path(&ws->tree, sol, node_index);
    if (path.len) workspace_line(arena, STR("Full Path"), path);
    snprintf(number, sizeof(number), "%u", node->child_count);
    workspace_line(arena, STR("Children"), str_cstr(number));
    if ((node->kind == NODE_PROJECT || node->kind == NODE_PROJECT_UNAVAILABLE) && node->ref < sol->project_count) {
        Project* project = &sol->projects[node->ref];
        if (project->guid.len) workspace_line(arena, STR("Project Guid"), project->guid);
        if (project->type_guid.len) workspace_line(arena, STR("Project Type"), project->type_guid);
        if (project->load_error.len) workspace_line(arena, STR("Load Error"), project->load_error);
        for (u32 i = 0; i < project->property_count; ++i) {
            ProjectProperty* p = &sol->properties[project->first_property + i];
            workspace_line(arena, p->name, p->value);
        }
    } else if (node->kind == NODE_FILE && node->ref < sol->item_count) {
        ProjectItem* item = &sol->items[node->ref];
        workspace_line(arena, STR("Item Type"), item->item_type);
        workspace_line(arena, STR("Include"), item->include);
        if (item->virtual_dir.len) workspace_line(arena, STR("Shown In"), item->virtual_dir);
    } else if (node->kind == NODE_REFERENCE && node->ref < sol->reference_count) {
        ProjectReference* r = &sol->references[node->ref];
        if (r->detail.len) workspace_line(arena, STR("Detail"), r->detail);
    } else if (node->kind == NODE_TARGET && node->ref < sol->target_count) {
        ProjectTarget* t = &sol->targets[node->ref];
        if (t->depends_on.len) workspace_line(arena, STR("Ordering"), t->depends_on);
    } else if (node->kind == NODE_SOLUTION && sol->format == SOLUTION_FORMAT_FOLDER) {
        u32 targets = sol->cmake_target_count;
        snprintf(number, sizeof(number), "%u", ws->tree.file_count);
        workspace_line(arena, STR("Files"), str_cstr(number));
        snprintf(number, sizeof(number), "%u", targets);
        workspace_line(arena, STR("CMake Targets"), str_cstr(number));
        workspace_line(arena, STR("Format"), sol->config_count ? STR("Folder (CMakeLists.txt)") : STR("Folder"));
    } else if (node->kind == NODE_SOLUTION) {
        snprintf(number, sizeof(number), "%u", sol->project_count);
        workspace_line(arena, STR("Projects"), str_cstr(number));
        snprintf(number, sizeof(number), "%u", ws->tree.file_count);
        workspace_line(arena, STR("Files"), str_cstr(number));
        workspace_line(arena, STR("Format"), sol->format == SOLUTION_FORMAT_SLNX ? STR(".slnx (XML)") : STR(".sln"));
    }
    char* end = (char*)arena_push(arena, 0, 1);
    return str_make(start, (u32)(end - start));
}

// ---------------------------------------------------------------------------
// Text files.

b32 workspace_is_text_file(String path) {
    String ext = path_extension(path);
    // Names like ".editorconfig" are all extension.
    if (!ext.len) ext = path_file_name(path);
    static const char* const extensions[] = {
        ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".m", ".mm",
        ".cs", ".vb", ".fs", ".java", ".js", ".jsx", ".ts", ".tsx", ".py", ".rs", ".go",
        ".html", ".htm", ".css", ".xml", ".xaml", ".resx", ".json", ".yaml", ".yml", ".toml",
        ".ini", ".cfg", ".conf", ".cmake", ".md", ".txt", ".sql", ".sh", ".bat", ".ps1",
        ".sln", ".slnx", ".vcxproj", ".vcxitems", ".csproj", ".vbproj", ".fsproj", ".props",
        ".targets", ".filters", ".editorconfig", ".gradle",
    };
    for (u32 i = 0; i < ARRAY_COUNT(extensions); ++i) {
        if (str_eq_nocase(ext, str_cstr(extensions[i]))) return 1;
    }
    return 0;
}

b32 workspace_counterpart_on_disk(Arena* arena, Arena* scratch, String path, String* out) {
    *out = str_make("", 0);
    const char* const* extensions;
    u32 extension_count = tree_counterpart_extensions(tree_counterpart_kind(path), &extensions);
    String name = path_file_name(path);
    String folder = str_prefix(path, path.len - name.len);   // with its separator
    String stem = path_stem(path);
    for (u32 i = 0; i < extension_count; ++i) {
        ArenaMark mark = arena_mark(arena);
        String candidate = str_concat3(arena, folder, stem, str_cstr(extensions[i]));
        if (candidate.len && platform_file_exists(scratch, candidate)) {
            *out = candidate;
            return 1;
        }
        arena_restore(mark);
    }
    return 0;
}

static void counterpart_lock(CounterpartFinder* f) {
    while (atomic_cas_u32(&f->lock, 0, 1) != 0) cpu_relax();
}

static void counterpart_unlock(CounterpartFinder* f) {
    atomic_store_u32(&f->lock, 0);
}

static void counterpart_thread(void* data) {
    CounterpartFinder* f = (CounterpartFinder*)data;
    for (;;) {
        platform_semaphore_wait(&f->wake);
        if (atomic_load_u32(&f->quit)) break;
        counterpart_lock(f);
        u32 request = f->posted;
        u32 length = f->request_length;
        b32 fresh = request != f->answered;
        memcpy(f->path, f->request, length);
        counterpart_unlock(f);
        if (!fresh) continue;
        ArenaMark mark = arena_mark(&f->scratch);
        String found;
        if (!workspace_counterpart_on_disk(&f->scratch, &f->scratch, str_make(f->path, length), &found) ||
            found.len >= COUNTERPART_PATH_CAPACITY) {
            found = str_make("", 0);
        }
        counterpart_lock(f);
        // A newer request replaced this one: only its answer is wanted.
        b32 newest = f->posted == request;
        if (newest) {
            memcpy(f->answer, found.data, found.len);
            f->answer_length = found.len;
            f->answered = request;
        }
        counterpart_unlock(f);
        arena_restore(mark);
        if (newest && f->notify) f->notify(f->user);
    }
}

b32 counterpart_finder_init(CounterpartFinder* f, void (*notify)(void* user), void* user) {
    memset(f, 0, sizeof(*f));
    f->notify = notify;
    f->user = user;
    arena_init(&f->scratch, f->scratch_block, sizeof(f->scratch_block), "counterpart");
    if (!platform_semaphore_init(&f->wake)) return 0;
    if (!platform_thread_start(&f->thread, counterpart_thread, f)) {
        platform_semaphore_destroy(&f->wake);
        return 0;
    }
    f->started = 1;
    return 1;
}

void counterpart_finder_shutdown(CounterpartFinder* f) {
    if (!f->started) return;
    atomic_store_u32(&f->quit, 1);
    platform_semaphore_signal(&f->wake, 1);
    platform_thread_join(&f->thread);
    platform_semaphore_destroy(&f->wake);
    f->started = 0;
}

u32 counterpart_finder_post(CounterpartFinder* f, String path) {
    if (!f->started || path.len == 0 || path.len > COUNTERPART_PATH_CAPACITY) return 0;
    counterpart_lock(f);
    memcpy(f->request, path.data, path.len);
    f->request_length = path.len;
    u32 request = ++f->posted;
    if (!request) request = ++f->posted;   // 0 means "not posted"
    counterpart_unlock(f);
    platform_semaphore_signal(&f->wake, 1);
    return request;
}

b32 counterpart_finder_answer(CounterpartFinder* f, u32 request, char* out, u32 capacity, u32* length) {
    *length = 0;
    if (!f->started || !request) return 0;
    counterpart_lock(f);
    b32 ready = f->posted == request && f->answered == request && f->answer_length < capacity;
    if (ready) {
        memcpy(out, f->answer, f->answer_length);
        out[f->answer_length] = 0;
        *length = f->answer_length;
    }
    counterpart_unlock(f);
    return ready;
}

// ---------------------------------------------------------------------------
// Add New Item's default names.

static void item_name_lock(ItemNameFinder* f) {
    while (atomic_cas_u32(&f->lock, 0, 1) != 0) cpu_relax();
}

static void item_name_unlock(ItemNameFinder* f) {
    atomic_store_u32(&f->lock, 0);
}

static void item_name_thread(void* data) {
    ItemNameFinder* f = (ItemNameFinder*)data;
    for (;;) {
        platform_semaphore_wait(&f->wake);
        if (atomic_load_u32(&f->quit)) break;
        item_name_lock(f);
        u32 request = f->posted;
        u32 length = f->folder_length;
        u32 count = f->template_count;
        ItemNameTemplate templates[ITEM_NAME_MAX_TEMPLATES];
        memcpy(templates, f->templates, sizeof(templates));
        b32 fresh = request != f->answered;
        memcpy(f->path, f->folder, length);
        item_name_unlock(f);
        if (!fresh) continue;
        char names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
        memset(names, 0, sizeof(names));
        for (u32 t = 0; t < count; ++t) {
            // A newer request makes the rest of this one useless.
            if (atomic_load_u32(&f->posted) != request) break;
            if (!scaffold_free_item_name(&f->scratch, str_make(f->path, length), templates[t].stem,
                                         templates[t].extension, templates[t].numbered, names[t], ITEM_NAME_CAPACITY)) {
                names[t][0] = 0;
            }
        }
        item_name_lock(f);
        b32 newest = f->posted == request;
        if (newest) {
            memcpy(f->names, names, sizeof(names));
            f->answered = request;
        }
        item_name_unlock(f);
        arena_reset(&f->scratch);
        if (newest && f->notify) f->notify(f->user);
    }
}

b32 item_name_finder_init(ItemNameFinder* f, void (*notify)(void* user), void* user) {
    memset(f, 0, sizeof(*f));
    f->notify = notify;
    f->user = user;
    arena_init(&f->scratch, f->scratch_block, sizeof(f->scratch_block), "item names");
    if (!platform_semaphore_init(&f->wake)) return 0;
    if (!platform_thread_start(&f->thread, item_name_thread, f)) {
        platform_semaphore_destroy(&f->wake);
        return 0;
    }
    f->started = 1;
    return 1;
}

void item_name_finder_shutdown(ItemNameFinder* f) {
    if (!f->started) return;
    atomic_store_u32(&f->quit, 1);
    platform_semaphore_signal(&f->wake, 1);
    platform_thread_join(&f->thread);
    platform_semaphore_destroy(&f->wake);
    f->started = 0;
}

u32 item_name_finder_post(ItemNameFinder* f, String folder, const ItemNameTemplate* templates, u32 count) {
    if (!f->started || !count || count > ITEM_NAME_MAX_TEMPLATES || folder.len > COUNTERPART_PATH_CAPACITY) return 0;
    item_name_lock(f);
    memcpy(f->folder, folder.data, folder.len);
    f->folder_length = folder.len;
    memcpy(f->templates, templates, count * sizeof(ItemNameTemplate));
    f->template_count = count;
    u32 request = f->posted + 1;
    if (!request) request = 1;   // 0 means "not posted"
    atomic_store_u32(&f->posted, request);
    item_name_unlock(f);
    platform_semaphore_signal(&f->wake, 1);
    return request;
}

b32 item_name_finder_answer(ItemNameFinder* f, u32 request, char (*names)[ITEM_NAME_CAPACITY], u32 count) {
    if (!f->started || !request || count > ITEM_NAME_MAX_TEMPLATES) return 0;
    item_name_lock(f);
    b32 ready = f->posted == request && f->answered == request;
    if (ready) memcpy(names, f->names, count * sizeof(f->names[0]));
    item_name_unlock(f);
    return ready;
}

b32 workspace_read_text(Arena* dest, Arena* scratch, String path, u64 max_bytes, String* out, const char** error) {
    *out = str_make("", 0);
    *error = 0;
    PlatformFileInfo info;
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 found = platform_file_info(scratch, path, &info);
    arena_restore(scratch_mark);
    if (!found) {
        *error = "Unable to read this file.";
        return 0;
    }
    if (info.size > max_bytes) {
        *error = "File is too large to open here.";
        return 0;
    }
    ArenaMark mark = arena_mark(dest);
    String contents;
    if (!platform_read_file(dest, scratch, path, &contents)) {
        arena_restore(mark);
        *error = "Unable to read this file.";
        return 0;
    }
    if (contents.len > max_bytes) {
        arena_restore(mark);
        *error = "File is too large to open here.";
        return 0;
    }
    const u8* bytes = (const u8*)contents.data;
    for (u32 i = 0; i < contents.len; ++i) {
        if (bytes[i] == 0) {
            arena_restore(mark);
            *error = "This file contains binary data and cannot be shown.";
            return 0;
        }
    }
    u32 start = contents.len >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
    if (!text_valid_utf8(bytes + start, contents.len - start)) {
        arena_restore(mark);
        *error = "File is not valid UTF-8 text.";
        return 0;
    }
    *out = str_make(contents.data + start, contents.len - start);
    return 1;
}

// ---------------------------------------------------------------------------
// Recent solutions.

b32 recent_init(RecentList* list, Arena* arena) {
    list->count = 0;
    list->paths = (char*)arena_push_zero(arena, (u64)WORKSPACE_RECENT_CAPACITY * WORKSPACE_PATH_CAPACITY, 1);
    return list->paths != 0;
}

static char* recent_slot(const RecentList* list, u32 index) {
    return list->paths + (u64)index * WORKSPACE_PATH_CAPACITY;
}

String recent_get(const RecentList* list, u32 index) {
    if (!list->paths || index >= list->count) return str_make("", 0);
    char* path = recent_slot(list, index);
    return str_make(path, (u32)strlen(path));
}

void recent_remove(RecentList* list, u32 index) {
    if (!list->paths || index >= list->count) return;
    for (u32 i = index; i + 1 < list->count; ++i) {
        char* next = recent_slot(list, i + 1);
        memmove(recent_slot(list, i), next, strlen(next) + 1);
    }
    --list->count;
    recent_slot(list, list->count)[0] = 0;
}

void recent_add(RecentList* list, String path) {
    if (!list->paths || !path.len || path.len >= WORKSPACE_PATH_CAPACITY) return;
    for (u32 i = 0; i < list->count; ++i) {
        if (recent_get(list, i) == path) {
            recent_remove(list, i);
            break;
        }
    }
    if (list->count == WORKSPACE_RECENT_CAPACITY) --list->count;
    for (u32 i = list->count; i > 0; --i) {
        char* previous = recent_slot(list, i - 1);
        memmove(recent_slot(list, i), previous, strlen(previous) + 1);
    }
    memcpy(recent_slot(list, 0), path.data, path.len);
    recent_slot(list, 0)[path.len] = 0;
    ++list->count;
}
