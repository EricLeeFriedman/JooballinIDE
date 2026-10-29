// tests_workspace.cpp - tests of the workspace: loading, the Solution Explorer rows, the file watcher, the finder, recent solutions, Toggle Header/Source and Open Containing Folder.
#include "tests.h"

// ---------------------------------------------------------------------------
// Solution Explorer rows and the workspace

static void test_explorer_rows(void) {
    // Solution > A > (a1, a2), B > b1, in the tree's pre-order layout.
    TreeNode nodes[6];
    memset(nodes, 0, sizeof(nodes));
    const char* labels[6] = { "Solution", "A", "a1", "a2", "B", "b1" };
    const u32 parents[6] = { INVALID_INDEX, 0, 1, 1, 0, 4 };
    for (u32 i = 0; i < 6; ++i) {
        nodes[i].label = str_cstr(labels[i]);
        nodes[i].parent = parents[i];
        nodes[i].first_child = nodes[i].last_child = nodes[i].next_sibling = INVALID_INDEX;
    }
    for (u32 i = 1; i < 6; ++i) {
        TreeNode* p = &nodes[parents[i]];
        if (p->first_child == INVALID_INDEX) p->first_child = i;
        else nodes[p->last_child].next_sibling = i;
        p->last_child = i;
        ++p->child_count;
    }
    Tree tree;
    memset(&tree, 0, sizeof(tree));
    tree.nodes = nodes;
    tree.count = 6;
    u8 memory[1024];
    Arena arena;
    arena_init(&arena, memory, sizeof(memory), "explorer");
    CHECK(explorer_memory_required(6) <= sizeof(memory));
    Explorer e;
    CHECK(explorer_init(&e, &arena, &tree));
    // The root starts expanded.
    CHECK(e.row_count == 3 && e.rows[0] == 0 && e.rows[1] == 1 && e.rows[2] == 4);
    CHECK(e.depths[0] == 0 && e.depths[1] == 1 && e.depths[2] == 1);
    CHECK(explorer_row(&e, 4) == 2 && explorer_row(&e, 2) == INVALID_INDEX);
    explorer_toggle(&e, 1);
    CHECK(e.row_count == 5 && e.rows[2] == 2 && e.rows[3] == 3 && e.rows[4] == 4 && e.depths[3] == 2);
    CHECK(explorer_is_expanded(&e, 1) && !explorer_is_expanded(&e, 4));
    // Collapsed children keep their own expansion for the next time.
    explorer_toggle(&e, 4);
    explorer_toggle(&e, 0);
    CHECK(e.row_count == 1 && explorer_row(&e, 5) == INVALID_INDEX);
    explorer_toggle(&e, 0);
    CHECK(e.row_count == 6 && e.rows[5] == 5 && e.depths[5] == 2);
    explorer_collapse_all(&e);
    CHECK(e.row_count == 3 && explorer_is_expanded(&e, 0));
    // Revealing opens every ancestor.
    CHECK(explorer_reveal(&e, 5) == 3 && e.row_count == 4 && explorer_is_expanded(&e, 4));
    CHECK(explorer_reveal(&e, 0) == 0);
    CHECK(explorer_reveal(&e, 99) == INVALID_INDEX);
    explorer_expand_all(&e);
    CHECK(e.row_count == 6);
    for (u32 i = 0; i < 6; ++i) CHECK(e.rows[i] == i && explorer_row(&e, i) == i);
    // Expanding a leaf changes nothing visible.
    explorer_set_expanded(&e, 2, 1);
    CHECK(e.row_count == 6);
    // An empty tree has no rows.
    Tree empty;
    memset(&empty, 0, sizeof(empty));
    Explorer none;
    CHECK(explorer_init(&none, &arena, &empty) && none.row_count == 0);
    explorer_expand_all(&none);
    CHECK(none.row_count == 0 && explorer_row(&none, 0) == INVALID_INDEX);
}

// Builds a tree from labels and parents (each parent before its children).
static void test_tree_from(TreeNode* nodes, Tree* tree, const char* const* labels, const u32* parents, u32 count) {
    memset(nodes, 0, sizeof(TreeNode) * count);
    for (u32 i = 0; i < count; ++i) {
        nodes[i].label = str_cstr(labels[i]);
        nodes[i].parent = parents[i];
        nodes[i].kind = i == 0 ? (u8)NODE_SOLUTION : (u8)NODE_FOLDER;
        nodes[i].first_child = nodes[i].last_child = nodes[i].next_sibling = INVALID_INDEX;
    }
    for (u32 i = 1; i < count; ++i) {
        TreeNode* p = &nodes[parents[i]];
        if (p->first_child == INVALID_INDEX) p->first_child = i;
        else nodes[p->last_child].next_sibling = i;
        p->last_child = i;
        ++p->child_count;
    }
    memset(tree, 0, sizeof(*tree));
    tree->nodes = nodes;
    tree->count = count;
}

// A reload builds another tree: what was expanded is found again by what it
// is, wherever it went, and what is gone is ignored.
static void test_explorer_keeps_expansion(void) {
    // Solution > A > (x > deep, y), B > x > deep.
    TreeNode before_nodes[8];
    Tree before;
    const char* before_labels[8] = { "Solution", "A", "x", "deep", "y", "B", "x", "deep" };
    const u32 before_parents[8] = { INVALID_INDEX, 0, 1, 2, 1, 0, 5, 6 };
    test_tree_from(before_nodes, &before, before_labels, before_parents, 8);
    u8 memory[4096];
    Arena arena;
    arena_init(&arena, memory, sizeof(memory), "explorer");
    Explorer e;
    CHECK(explorer_init(&e, &arena, &before));
    explorer_set_expanded(&e, 1, 1);   // A
    explorer_set_expanded(&e, 2, 1);   // A > x
    explorer_set_expanded(&e, 6, 1);   // B > x, hidden: B is collapsed
    u64 keys[16];
    u32 count = explorer_save_expanded(&e, keys, ARRAY_COUNT(keys));
    CHECK(count == 3);                 // the root, A and A > x; hidden nodes are not kept
    CHECK(explorer_save_expanded(&e, keys, 1) == 1);
    count = explorer_save_expanded(&e, keys, ARRAY_COUNT(keys));

    // The new tree: B first, a new C, A without y; indices all differ.
    TreeNode after_nodes[8];
    Tree after;
    const char* after_labels[8] = { "Solution", "B", "x", "deep", "C", "A", "x", "deep" };
    const u32 after_parents[8] = { INVALID_INDEX, 0, 1, 2, 0, 0, 5, 6 };
    test_tree_from(after_nodes, &after, after_labels, after_parents, 8);
    Explorer k;
    CHECK(explorer_init(&k, &arena, &after));
    u8 scratch_memory[4096];
    Arena scratch;
    arena_init(&scratch, scratch_memory, sizeof(scratch_memory), "scratch");
    explorer_restore_expanded(&k, &scratch, keys, count);
    CHECK(scratch.used == 0);
    CHECK(explorer_is_expanded(&k, 0) && explorer_is_expanded(&k, 5) && explorer_is_expanded(&k, 6));
    CHECK(!explorer_is_expanded(&k, 1) && !explorer_is_expanded(&k, 2) && !explorer_is_expanded(&k, 4));
    // Solution, B, C, A, A > x, A > x > deep.
    CHECK(k.row_count == 6 && k.rows[3] == 5 && k.rows[4] == 6 && k.rows[5] == 7);
    // Too little scratch changes nothing; no keys change nothing.
    Explorer full;
    CHECK(explorer_init(&full, &arena, &after));
    u8 tiny[8];
    Arena small;
    arena_init(&small, tiny, sizeof(tiny), "small");
    explorer_restore_expanded(&full, &small, keys, count);
    explorer_restore_expanded(&full, &scratch, keys, 0);
    CHECK(full.row_count == 4 && !explorer_is_expanded(&full, 5));
}

struct WorkspaceProbe {
    volatile u32 worker_calls;
    volatile u32 notify_calls;
    volatile u32 rebuilds;
    volatile u32 incomplete;   // the hook ran before the tree was ready
    volatile u32 hold;         // the hook waits while it is set (a load in flight)
};

static void probe_worker(Workspace* ws, void* user) {
    WorkspaceProbe* probe = (WorkspaceProbe*)user;
    atomic_add_u32(&probe->worker_calls, 1);
    if (ws->worker_rebuild) atomic_add_u32(&probe->rebuilds, 1);
    // The tree and explorer are ready when the hook runs (checked by the
    // test thread: CHECK is not thread safe).
    if (ws->tree.count == 0 || ws->explorer.row_count == 0) atomic_add_u32(&probe->incomplete, 1);
    while (atomic_load_u32(&probe->hold)) platform_sleep_ms(1);
}

static void probe_notify(Workspace* ws, void* user) {
    (void)ws;
    atomic_add_u32(&((WorkspaceProbe*)user)->notify_calls, 1);
}

static u32 find_tree_node(Tree* tree, const char* label) {
    for (u32 i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].label == str_cstr(label)) return i;
    }
    return INVALID_INDEX;
}

static void test_workspace_loading(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    SearchIndex search;
    CHECK(search_init(&search, &memory.search, test_search_config()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, &search, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char status[512];
    workspace_status(&ws, status, sizeof(status));
    CHECK(strstr(status, "open a .sln or .slnx") != 0);
    CHECK(!workspace_poll(&ws));

    String path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(fx.sln));
    CHECK(workspace_open(&ws, path));
    CHECK(ws.state == WORKSPACE_LOADING || ws.state == WORKSPACE_READY);
    workspace_status(&ws, status, sizeof(status));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && !ws.thread_running);
    CHECK(probe.worker_calls == 1 && probe.notify_calls == 1 && probe.rebuilds == 0 && probe.incomplete == 0);
    CHECK(ws.tree.count > 0 && ws.explorer.row_count >= 2);
    workspace_status(&ws, status, sizeof(status));
    CHECK(strncmp(status, "1 of 1 projects loaded | 6 files", 32) == 0);
    SearchProgress progress;
    search_progress(&search, &progress);
    // Indexing started with every file of the tree (projects included).
    CHECK(progress.state != SEARCH_STATE_EMPTY && progress.files == 8);

    // Once indexing is done, its cost is judged exactly once per load.
    ExclusionEvidence evidence;
    CHECK(ws.index_watch);
    search_index_wait(&search);
    // The process list takes room on a busy machine: the scratch arena, not
    // the test's small UI arena.
    u64 scratch_used = memory.scratch.used;
    CHECK(workspace_take_index_evidence(&ws, &memory.scratch, &evidence));
    CHECK(evidence.files_parsed == 4 && memory.scratch.used == scratch_used);
    CHECK(!workspace_take_index_evidence(&ws, &memory.scratch, &evidence));

    // Details of the solution and of a file.
    ArenaMark mark = arena_mark(&memory.ui);
    String details = workspace_details(&ws, &memory.ui, 0);
    CHECK(str_find(details, STR("Kind: Solution\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Format: .slnx (XML)\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Projects: 1\n"), 0) != INVALID_INDEX);
    u32 header = find_tree_node(&ws.tree, "Widget.h");
    CHECK(header != INVALID_INDEX);
    details = workspace_details(&ws, &memory.ui, header);
    CHECK(str_find(details, STR("Kind: File\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Item Type: ClInclude\n"), 0) != INVALID_INDEX);
    CHECK(str_find(details, STR("Full Path: "), 0) != INVALID_INDEX);
    CHECK(workspace_details(&ws, &memory.ui, ws.tree.count).len == 0);
    arena_restore(mark);
    // Revealing a file opens the folders above it.
    u32 row = explorer_reveal(&ws.explorer, header);
    CHECK(row != INVALID_INDEX && ws.explorer.rows[row] == header);

    // A reload that rebuilds the index tells the loader.
    CHECK(workspace_reload(&ws, 1));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && probe.rebuilds == 1 && probe.worker_calls == 2);

    // Requests made while loading are coalesced: the newest one wins.
    CHECK(workspace_open(&ws, STR("/definitely/missing/Other.slnx")));
    CHECK(workspace_open(&ws, path));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.tree.count > 0 && strcmp(ws.path, path.data) == 0);

    // A missing solution fails and leaves nothing loaded.
    CHECK(workspace_open(&ws, STR("/definitely/missing/Other.slnx")));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_FAILED && ws.tree.count == 0 && memory.model.used == 0);
    workspace_status(&ws, status, sizeof(status));
    CHECK(strstr(status, "Unable to open /definitely/missing/Other.slnx") != 0);
    CHECK(!workspace_open(&ws, STR("")));

    // Closing during a load throws the result away.
    CHECK(workspace_open(&ws, path));
    workspace_close(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.path[0] == 0);
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.tree.count == 0 && memory.model.used == 0);
    CHECK(!workspace_reload(&ws, 0));
    // Closing a loaded solution releases it at once.
    CHECK(workspace_open(&ws, path));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws));
    workspace_close(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && memory.model.used == 0 && memory.tree.used == 0);
    // Shutting down during a load waits for it.
    CHECK(workspace_open(&ws, path));
    workspace_shutdown(&ws);
    CHECK(!ws.thread_running);

    search_shutdown(&search);
    memory_shutdown(&memory);
    search_fixture_destroy(&fx);
}

static void test_workspace_creates_solutions_and_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, 0, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_create_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    u32 kind = 0;
    const char* error = 0;
    u32 node = 0;

    // A blank solution is created, then loaded like any other.
    String sol = scaffold_path(&memory.permanent, root, STR("Blank"), SCAFFOLD_SOLUTION, 1);
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    char status[256];
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Creating the solution...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 0 && strcmp(ws.path, sol.data) == 0);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_SOLUTION && error == 0);
    CHECK(node == INVALID_INDEX);
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));   // reported once

    // A project is added and the solution loads again with it.
    String sol_dir = path_directory(sol);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, core, STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CPP_PROJECT && error == 0);
    // The loader found the new project's node.
    CHECK(node != INVALID_INDEX && node == find_tree_node(&ws.tree, "Core"));
    if (node != INVALID_INDEX) CHECK(ws.tree.nodes[node].kind == NODE_PROJECT);

    // A project that cannot be created leaves the solution loaded and says why.
    CHECK(workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, core, STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CPP_PROJECT && error &&
          strstr(error, "already exists") && node == INVALID_INDEX);

    // A solution that cannot be created leaves nothing open.
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_EMPTY && ws.path[0] == 0 && ws.tree.count == 0 && memory.model.used == 0);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_SOLUTION && error);

    // A request made while a load runs waits for it; a newer request
    // replaces it before anything is created.
    String late = scaffold_path(&memory.permanent, sol_dir, STR("Late"), SCAFFOLD_CSHARP_PROJECT, 1);
    String queued = scaffold_path(&memory.permanent, sol_dir, STR("Queued"), SCAFFOLD_CSHARP_PROJECT, 1);
    probe.hold = 1;
    CHECK(workspace_open(&ws, sol));
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, late, STR(""), 0, STR("")));
    CHECK(workspace_open(&ws, sol));
    probe.hold = 0;
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1 && !platform_file_exists(&memory.scratch, late));
    CHECK(!workspace_take_creation(&ws, &kind, &error, &node));
    probe.hold = 1;
    CHECK(workspace_open(&ws, sol));
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, queued, STR(""), 0, STR("")));
    probe.hold = 0;
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 2);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CSHARP_PROJECT && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].label == STR("Queued"));
    // A file is added to a project and the loader finds its node.
    String source = str_concat(&memory.permanent, path_directory(core), STR(PATH_SEP_STR "Source.cpp"));
    CHECK(workspace_create(&ws, SCAFFOLD_ITEM, sol, core, source, 0, STR("")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Adding the file...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && platform_file_exists(&memory.scratch, source));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_ITEM && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].kind == NODE_FILE &&
          ws.tree.nodes[node].label == STR("Source.cpp"));
    // Again: refused, and the solution stays loaded.
    CHECK(workspace_create(&ws, SCAFFOLD_ITEM, sol, core, source, 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws));
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_ITEM && error &&
          strstr(error, "already exists") && node == INVALID_INDEX);
    // Bad requests are refused.
    CHECK(!workspace_create(&ws, SCAFFOLD_ITEM, sol, core, STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_NONE, sol, core, STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_CPP_PROJECT, sol, STR(""), STR(""), 0, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_SOLUTION, STR(""), STR(""), STR(""), 0, STR("")));
    workspace_shutdown(&ws);

    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    String nuget = str_concat(&memory.permanent, path_directory(queued), STR(PATH_SEP_STR "NuGet.Config"));
    String remove_files[] = { sol, core, filters, queued, nuget, source };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(&memory.scratch, remove_files[i]));
    String remove_dirs[] = { path_directory(core), path_directory(queued), sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

static void test_workspace_text_files(void) {
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_text_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    CHECK(write_test_file(dir, "plain.txt", "hello\nworld\n"));
    CHECK(write_test_file(dir, "bom.cpp", "\xEF\xBB\xBFint x;\n"));
    CHECK(write_test_file(dir, "latin1.txt", "caf\xE9\n"));
    CHECK(write_test_file(dir, "overlong.txt", "\xC0\xAF"));
    CHECK(write_test_file(dir, "cut.txt", "ab\xE2\x82"));
    CHECK(write_test_file(dir, "utf8.txt", "\xE2\x82\xAC \xF0\x9F\x98\x80"));
    char path[512];
    snprintf(path, sizeof(path), "%s/binary.bin", dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (file) {
        fwrite("ab\0cd", 1, 5, file);
        fclose(file);
    }
    u8* block = (u8*)malloc(MB(2));
    Arena dest, scratch;
    arena_init(&dest, block, MB(1), "dest");
    arena_init(&scratch, block + MB(1), MB(1), "scratch");
    struct Case {
        const char* name;
        b32 ok;
        const char* text;
        const char* error;
    };
    const Case cases[] = {
        { "plain.txt", 1, "hello\nworld\n", 0 },
        { "bom.cpp", 1, "int x;\n", 0 },
        { "utf8.txt", 1, "\xE2\x82\xAC \xF0\x9F\x98\x80", 0 },
        { "latin1.txt", 0, 0, "File is not valid UTF-8 text." },
        { "overlong.txt", 0, 0, "File is not valid UTF-8 text." },
        { "cut.txt", 0, 0, "File is not valid UTF-8 text." },
        { "binary.bin", 0, 0, "This file contains binary data and cannot be shown." },
        { "missing.txt", 0, 0, "Unable to read this file." },
    };
    for (u32 i = 0; i < ARRAY_COUNT(cases); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, cases[i].name);
        String text;
        const char* error = 0;
        u64 used = dest.used;
        b32 ok = workspace_read_text(&dest, &scratch, str_cstr(path), KB(64), &text, &error);
        CHECK(ok == cases[i].ok);
        if (cases[i].ok) CHECK(text == str_cstr(cases[i].text) && error == 0);
        else CHECK(error && strcmp(error, cases[i].error) == 0 && text.len == 0 && dest.used == used);
        CHECK(scratch.used == 0);
    }
    // Files over the limit are refused before they are read.
    String text;
    const char* error = 0;
    snprintf(path, sizeof(path), "%s/plain.txt", dir);
    u64 used = dest.used;
    CHECK(!workspace_read_text(&dest, &scratch, str_cstr(path), 4, &text, &error));
    CHECK(error && strcmp(error, "File is too large to open here.") == 0 && dest.used == used);
    free(block);

    CHECK(workspace_is_text_file(STR("C:\\src\\Main.CPP")) && workspace_is_text_file(STR("a/b/.editorconfig")));
    CHECK(workspace_is_text_file(STR("Game.slnx")) && !workspace_is_text_file(STR("logo.png")));
    CHECK(!workspace_is_text_file(STR("Makefile")));
    CHECK(strcmp(workspace_kind_name(NODE_PROJECT), "Project") == 0 && strcmp(workspace_kind_name(999), "Item") == 0);

    const char* names[] = { "plain.txt", "bom.cpp", "latin1.txt", "overlong.txt", "cut.txt", "utf8.txt", "binary.bin" };
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) remove_test_file(dir, names[i]);
    test_remove_directory(dir);
}

// Posts a finder query and copies its final results.
static void finder_now(Finder* f, SearchIndex* index, u32 mode, const char* text) {
    finder_query(f, index, mode, str_cstr(text), 1);
    search_wait_results(index);
    finder_poll(f, index);
    // Reference previews are filled after the results.
    for (u32 i = 0; i < 200 && f->searching; ++i) {
        platform_sleep_ms(5);
        finder_poll(f, index);
    }
}

static void test_finder(void) {
    SearchFixture fx;
    CHECK(search_fixture_create(&fx));
    SearchSession s;
    search_session_open(&s, &fx);
    Finder f;
    CHECK(finder_init(&f, &s.memory.permanent));
    if (s.ok) {
        SearchIndex* index = &s.index;
        search_index_begin(index, &s.tree, &s.sol, str_cstr(fx.cache));
        search_index_wait(index);
        char buffer[1024];
        char status[256];

        // Open Any File: name, project, folder.
        finder_now(&f, index, SEARCH_FILES, "wm.h");
        CHECK(f.count >= 1 && f.selected == 0);
        CHECK(finder_cell(&f, index, 0, 0, buffer, sizeof(buffer)) == STR("WidgetManager.h"));
        CHECK(finder_cell(&f, index, 0, 1, buffer, sizeof(buffer)) == STR("Game"));
        CHECK(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)).len > 0);
        FinderTarget target;
        CHECK(finder_target(&f, index, 0, &target) && target.line == 0 && target.length == 0);
        CHECK(s.tree.nodes[target.node].label == STR("WidgetManager.h"));
        CHECK(finder_column_title(SEARCH_FILES, 1) == STR("Project"));
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "match") && strstr(status, "symbols indexed"));
        CHECK(!finder_cell(&f, index, f.count, 0, buffer, sizeof(buffer)).len);
        CHECK(!finder_target(&f, index, f.count, &target));

        // Go To Symbol: scoped name, kind and location.
        finder_now(&f, index, SEARCH_SYMBOLS, "update");
        CHECK(f.count >= 1);
        CHECK(finder_cell(&f, index, 0, 0, buffer, sizeof(buffer)) == STR("Widget::update"));
        CHECK(finder_cell(&f, index, 0, 1, buffer, sizeof(buffer)) == STR("member function"));
        CHECK(str_find(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)), STR(":"), 0) != INVALID_INDEX);
        CHECK(finder_target(&f, index, 0, &target) && target.line >= 3 && target.length == 0);

        // Find in Files: location and the matched text's place.
        finder_now(&f, index, SEARCH_FIND_ALL, "g_widget_count");
        CHECK(f.count == 2);
        String location = finder_cell(&f, index, 0, 1, buffer, sizeof(buffer));
        CHECK(str_find(location, STR("Widget.h:6:12"), 0) != INVALID_INDEX ||
              str_find(location, STR("Widget.cpp:2:5"), 0) != INVALID_INDEX);
        CHECK(str_find(finder_cell(&f, index, 0, 2, buffer, sizeof(buffer)), STR("g_widget_count"), 0) != INVALID_INDEX);
        CHECK(finder_target(&f, index, 0, &target) && target.line > 0 && target.length == 14);
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "2 matches | all files") != 0);

        // Find All References: declarations name their kind; columns show 1-based.
        finder_now(&f, index, SEARCH_REFERENCES, "  update ");
        CHECK(f.count == 2 && strcmp(f.query, "update") == 0);
        u32 header = INVALID_INDEX;
        for (u32 i = 0; i < f.count; ++i) {
            if (str_find(finder_cell(&f, index, i, 1, buffer, sizeof(buffer)), STR("Widget.h:4:10"), 0) != INVALID_INDEX) {
                header = i;
            }
        }
        CHECK(header != INVALID_INDEX);
        if (header != INVALID_INDEX) {
            String file = finder_cell(&f, index, header, 0, buffer, sizeof(buffer));
            CHECK(str_find(file, STR("Widget.h  -  "), 0) == 0);
            CHECK(str_find(finder_cell(&f, index, header, 2, buffer, sizeof(buffer)), STR("update(float dt)"), 0) !=
                  INVALID_INDEX);
            CHECK(finder_target(&f, index, header, &target) && target.line == 4 && target.column == 9 &&
                  target.length == 6);
        }
        finder_status(&f, index, 1, 0, status, sizeof(status));
        CHECK(strstr(status, "2 references in 2 files") != 0);

        // The selection follows its result while results change; a query
        // that finds the same results keeps it.
        f.selected = 1;
        u64 kept = f.refs[1];
        CHECK(!finder_poll(&f, index) && f.selected == 1);
        f.fresh = 0;
        search_references_query(index, STR("update"));
        search_wait_results(index);
        finder_poll(&f, index);
        CHECK(f.selected != INVALID_INDEX && f.refs[f.selected] == kept);

        // Without a solution, text and reference queries are empty.
        finder_query(&f, index, SEARCH_REFERENCES, STR("update"), 0);
        CHECK(f.query[0] == 0 && f.count == 0 && f.selected == INVALID_INDEX);
        finder_status(&f, index, 0, 1, status, sizeof(status));
        CHECK(strcmp(status, "Loading solution...") == 0);
        finder_status(&f, index, 0, 0, status, sizeof(status));
        CHECK(strcmp(status, "No solution is open.") == 0);
        CHECK(strcmp(finder_title(SEARCH_SYMBOLS), "Go To Symbol") == 0 && finder_placeholder(SEARCH_FILES)[0]);
    }
    search_session_close(&s);
    search_fixture_destroy(&fx);
}

static void test_recent_list(void) {
    u8* block = (u8*)malloc(MB(1));
    Arena arena;
    arena_init(&arena, block, MB(1), "recent");
    RecentList list;
    CHECK(recent_init(&list, &arena) && list.count == 0);
    CHECK(recent_get(&list, 0).len == 0);
    recent_add(&list, STR("a.sln"));
    recent_add(&list, STR("b.sln"));
    recent_add(&list, STR(""));
    CHECK(list.count == 2 && recent_get(&list, 0) == STR("b.sln") && recent_get(&list, 1) == STR("a.sln"));
    // Opening a listed solution again moves it to the front.
    recent_add(&list, STR("a.sln"));
    CHECK(list.count == 2 && recent_get(&list, 0) == STR("a.sln") && recent_get(&list, 1) == STR("b.sln"));
    // The oldest entry falls off a full list.
    char name[16];
    for (u32 i = 0; i < 8; ++i) {
        snprintf(name, sizeof(name), "%u.slnx", i);
        recent_add(&list, str_cstr(name));
    }
    CHECK(list.count == WORKSPACE_RECENT_CAPACITY);
    CHECK(recent_get(&list, 0) == STR("7.slnx") && recent_get(&list, 7) == STR("0.slnx"));
    recent_remove(&list, 0);
    CHECK(list.count == 7 && recent_get(&list, 0) == STR("6.slnx") && recent_get(&list, 7).len == 0);
    recent_remove(&list, 6);
    CHECK(list.count == 6 && recent_get(&list, 5) == STR("1.slnx"));
    recent_remove(&list, 9);
    CHECK(list.count == 6);
    free(block);
}

// The indexed file `rel` (relative to `dir`), or INVALID_INDEX.
static u32 test_indexed_file(SearchIndex* index, Arena* scratch, String dir, const char* rel) {
    ArenaMark mark = arena_mark(scratch);
    u32 found = strmap_get(&index->file_map, path_join_normalize(scratch, dir, str_cstr(rel), PATH_SEP));
    arena_restore(mark);
    return found;
}

// The indexed file Toggle Header/Source goes to from the file `rel`.
static u32 test_counterpart(SearchIndex* index, Arena* scratch, String dir, const char* rel) {
    ArenaMark mark = arena_mark(scratch);
    u32 found = search_find_counterpart(index, path_join_normalize(scratch, dir, str_cstr(rel), PATH_SEP));
    arena_restore(mark);
    return found;
}

// Toggle Header/Source (Alt+O) goes from a C/C++ source file to its header
// and back: the solution's file of the same name in the same folder first,
// then the nearest one (Unreal's Public/Private folders), whatever the
// solution's size, without the UI thread scanning the solution.
static void test_toggle_header_source_in_solution(void) {
    // Only .h pairs with .cpp and .c.
    CHECK(tree_counterpart_kind(STR("a/b/Widget.h")) == COUNTERPART_HEADER);
    CHECK(tree_counterpart_kind(STR("Widget.H")) == COUNTERPART_HEADER);
    CHECK(tree_counterpart_kind(STR("Widget.cpp")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.CPP")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.c")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.C")) == COUNTERPART_SOURCE);
    CHECK(tree_counterpart_kind(STR("Widget.hpp")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.hh")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.hxx")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.inl")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cc")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cxx")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Widget.cs")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("notes.txt")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR("Makefile")) == COUNTERPART_NONE);
    CHECK(tree_counterpart_kind(STR(".h")) == COUNTERPART_NONE);

    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    SearchIndex index;
    CHECK(search_init(&index, &f.memory.search, test_search_config()));
    u32 p = solution_add_project(&f.sol, &f.memory, STR("Mod"), STR("Mod.vcxproj"), STR(""), STR(""), INVALID_INDEX);
    String mod = STR("/base/Mod");
    f.sol.projects[p].dir = mod;
    project_parse(&f.sol, &f.memory, p, STR(
        "<Project><ItemGroup>"
        "<ClInclude Include='Public/Widget.h'/><ClCompile Include='Private/Widget.cpp'/>"
        "<ClCompile Include='../Other/Widget.cpp'/>"
        "<ClInclude Include='Foo.h'/><ClCompile Include='Foo.c'/><ClCompile Include='Foo.cpp'/>"
        "<ClInclude Include='Foo.hpp'/><ClCompile Include='FooBar.cpp'/>"
        "<ClInclude Include='Bar.hpp'/><ClCompile Include='Detail/Bar.cpp'/>"
        "<ClInclude Include='Baz.h'/><ClCompile Include='Baz.cc'/>"
        "<ClInclude Include='Plain.h'/><ClCompile Include='Plain.c'/>"
        "<ClInclude Include='MIXED.H'/><ClCompile Include='mixed.CPP'/>"
        "<ClInclude Include='Same/Thing.h'/><ClCompile Include='Same/Deeper/Thing.cpp'/>"
        "<ClCompile Include='Same/Thing.cpp'/><ClCompile Include='Thing.cpp'/>"
        "<ClCompile Include='Tie/Right/Gadget.cpp'/><ClCompile Include='Tie/Left/Gadget.cpp'/>"
        "<ClCompile Include='Lonely.cpp'/><None Include='Notes.txt'/><None Include='Notes.h.txt'/>"
        "</ItemGroup></Project>"));
    CHECK(f.sol.projects[p].load_error.len == 0);
    Tree tree;
    CHECK(tree_build(&tree, &f.sol, &f.memory));
    Arena* scratch = &f.memory.scratch;
#define FILE_OF(rel) test_indexed_file(&index, scratch, mod, rel)
#define PAIR(rel) test_counterpart(&index, scratch, mod, rel)
    // Nothing is known before the solution's files are indexed.
    CHECK(PAIR("Foo.h") == INVALID_INDEX);
    search_index_begin(&index, &tree, &f.sol, STR(""));
    search_index_wait(&index);
    CHECK(FILE_OF("Foo.cpp") != INVALID_INDEX && FILE_OF("Public/Widget.h") != INVALID_INDEX);
    // Both ways, in the same folder; .cpp before .c.
    CHECK(PAIR("Foo.h") == FILE_OF("Foo.cpp"));
    CHECK(PAIR("Foo.cpp") == FILE_OF("Foo.h"));
    CHECK(PAIR("Foo.c") == FILE_OF("Foo.h"));
    CHECK(PAIR("Plain.h") == FILE_OF("Plain.c"));
    CHECK(PAIR("Plain.c") == FILE_OF("Plain.h"));
    // Other extensions do not pair, either way.
    CHECK(PAIR("Foo.hpp") == INVALID_INDEX);
    CHECK(PAIR("Bar.hpp") == INVALID_INDEX);
    CHECK(PAIR("Detail/Bar.cpp") == INVALID_INDEX);
    CHECK(PAIR("Baz.h") == INVALID_INDEX);
    CHECK(PAIR("Baz.cc") == INVALID_INDEX);
    CHECK(PAIR("FooBar.cpp") == INVALID_INDEX);   // the whole name pairs, not a prefix
    // Public/Private: the sibling folder beats another module's file.
    CHECK(PAIR("Public/Widget.h") == FILE_OF("Private/Widget.cpp"));
    CHECK(PAIR("Private/Widget.cpp") == FILE_OF("Public/Widget.h"));
    CHECK(PAIR("../Other/Widget.cpp") == FILE_OF("Public/Widget.h"));
    // Names and extensions ignore case.
    CHECK(PAIR("MIXED.H") == FILE_OF("mixed.CPP"));
    CHECK(PAIR("mixed.CPP") == FILE_OF("MIXED.H"));
    // The same folder beats one below it and one above it.
    CHECK(PAIR("Same/Thing.h") == FILE_OF("Same/Thing.cpp"));
    CHECK(PAIR("Same/Deeper/Thing.cpp") == FILE_OF("Same/Thing.h"));
    CHECK(PAIR("Thing.cpp") == FILE_OF("Same/Thing.h"));
    // Equally near files: solution order decides.
    u32 right = FILE_OF("Tie/Right/Gadget.cpp"), left = FILE_OF("Tie/Left/Gadget.cpp");
    CHECK(right != INVALID_INDEX && left != INVALID_INDEX && PAIR("Tie/Gadget.h") == MIN(right, left));
    CHECK(PAIR("Lonely.cpp") == INVALID_INDEX);
    CHECK(PAIR("Notes.txt") == INVALID_INDEX);
    CHECK(PAIR("Notes.h") == INVALID_INDEX);
    // A file outside the solution still finds its counterpart in it.
    CHECK(PAIR("Unlisted/Foo.h") == FILE_OF("Foo.cpp"));
    // The files are gone with the solution.
    search_index_clear(&index);
    CHECK(PAIR("Foo.h") == INVALID_INDEX);
#undef PAIR
#undef FILE_OF
    search_shutdown(&index);
    memory_shutdown(&f.memory);
}

static u32 g_counterpart_notified;

static void test_counterpart_notify(void* user) {
    atomic_add_u32((volatile u32*)user, 1);
}

// Waits (up to 5 s) for the answer to `request`.
static b32 test_counterpart_answer(CounterpartFinder* finder, u32 request, char* out, u32 capacity, u32* length) {
    for (u32 i = 0; i < 5000; ++i) {
        if (counterpart_finder_answer(finder, request, out, capacity, length)) return 1;
        platform_sleep_ms(1);
    }
    return 0;
}

// Toggle Header/Source also finds the counterpart next to the file on disk,
// on a thread of its own so the UI thread never waits on the disk.
static void test_toggle_header_source_on_disk(void) {
    char root[160], path[260], expected[260];
    snprintf(root, sizeof(root), "jooballin_counterpart_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(root));
    const char* disk_files[] = { "a.h", "a.hpp", "a.cpp", "b.cpp", "b.hpp", "c.H", "d.c", "d.h", "e.h", "e.cc" };
    for (u32 i = 0; i < ARRAY_COUNT(disk_files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, disk_files[i]);
        CHECK(test_write_file(path, "// test\n"));
    }
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arena = &memory.scratch;
    String out;
    snprintf(path, sizeof(path), "%s/a.h", root);
    snprintf(expected, sizeof(expected), "%s/a.cpp", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    snprintf(expected, sizeof(expected), "%s/a.h", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/d.h", root);
    snprintf(expected, sizeof(expected), "%s/d.c", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    snprintf(path, sizeof(path), "%s/d.c", root);
    snprintf(expected, sizeof(expected), "%s/d.h", root);
    CHECK(workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out == str_cstr(expected));
    // Other extensions do not pair: b.hpp is no header, e.cc no source file.
    snprintf(path, sizeof(path), "%s/b.cpp", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out) && out.len == 0);
    snprintf(path, sizeof(path), "%s/a.hpp", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));
    snprintf(path, sizeof(path), "%s/e.h", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));
    snprintf(path, sizeof(path), "%s/notes.txt", root);
    CHECK(!workspace_counterpart_on_disk(arena, arena, str_cstr(path), &out));

    // The thread: post, then read the answer once it is in.
    CounterpartFinder finder;
    memset(&finder, 0, sizeof(finder));
    CHECK(counterpart_finder_post(&finder, STR("x.h")) == 0);   // not started
    CHECK(counterpart_finder_init(&finder, test_counterpart_notify, &g_counterpart_notified));
    char answer[COUNTERPART_PATH_CAPACITY];
    u32 length = 0;
    snprintf(path, sizeof(path), "%s/a.h", root);
    snprintf(expected, sizeof(expected), "%s/a.cpp", root);
    u32 request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(request != 0);
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length));
    CHECK(str_make(answer, length) == str_cstr(expected) && answer[length] == 0);
    CHECK(atomic_load_u32(&g_counterpart_notified) >= 1);
    // Nothing pairs with it: answered, empty.
    snprintf(path, sizeof(path), "%s/b.cpp", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length) && length == 0);
    // A newer request replaces the one in flight: only its answer is given.
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    snprintf(expected, sizeof(expected), "%s/a.h", root);
    u32 older = counterpart_finder_post(&finder, str_cstr(path));
    snprintf(path, sizeof(path), "%s/c.cpp", root);
    snprintf(expected, sizeof(expected), "%s/c.H", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(older != request);
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length));
#if defined(_WIN32)
    CHECK(str_eq_nocase(str_make(answer, length), str_cstr(expected)));   // the disk ignores case
#else
    CHECK(length == 0);   // c.h is not c.H on a case-sensitive disk
#endif
    CHECK(!counterpart_finder_answer(&finder, older, answer, sizeof(answer), &length));
    // An answer is only copied where it fits.
    snprintf(path, sizeof(path), "%s/a.cpp", root);
    request = counterpart_finder_post(&finder, str_cstr(path));
    CHECK(test_counterpart_answer(&finder, request, answer, sizeof(answer), &length) && length > 0);
    CHECK(!counterpart_finder_answer(&finder, request, answer, length, &length));
    // Paths that cannot be posted.
    CHECK(counterpart_finder_post(&finder, STR("")) == 0);
    static char long_path[COUNTERPART_PATH_CAPACITY + 2];
    memset(long_path, 'a', sizeof(long_path));
    CHECK(counterpart_finder_post(&finder, str_make(long_path, sizeof(long_path))) == 0);
    counterpart_finder_shutdown(&finder);
    CHECK(counterpart_finder_post(&finder, STR("x.h")) == 0);
    memory_shutdown(&memory);

    for (u32 i = 0; i < ARRAY_COUNT(disk_files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, disk_files[i]);
        CHECK(remove(path) == 0);
    }
    test_remove_directory(root);
}

// Add New Project's Program.cs opens; Add Reference reloads with it.
static void test_workspace_creates_programs_and_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    WorkspaceProbe probe;
    memset(&probe, 0, sizeof(probe));
    Workspace ws;
    CHECK(workspace_init(&ws, &memory, 0, probe_worker, probe_notify, &probe));
    ws.capacity = test_capacity();
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_program_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    u32 kind = 0;
    const char* error = 0;
    u32 node = 0;
    String sol = scaffold_path(&memory.permanent, root, STR("Apps"), SCAFFOLD_SOLUTION, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_SOLUTION, sol, STR(""), STR(""), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && error == 0);
    // The new project's Program.cs is the node shown (and opened).
    String hello = scaffold_path(&memory.permanent, path_directory(sol), STR("Hello"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(workspace_create(&ws, SCAFFOLD_CSHARP_PROJECT, sol, hello, STR(""), SCAFFOLD_PROGRAM, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && ws.sol.project_count == 1);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_CSHARP_PROJECT && error == 0);
    CHECK(node != INVALID_INDEX && ws.tree.nodes[node].kind == NODE_FILE &&
          ws.tree.nodes[node].label == STR(SCAFFOLD_PROGRAM_FILE));
    // C# completion learns what the project compiles against.
    String spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\n"));
    // A package reference: the solution loads again with it.
    char status[256];
    CHECK(workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("Anthropic"), 0, STR("1.2.0")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Adding the reference...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_PACKAGE_REFERENCE && error == 0 &&
          node == INVALID_INDEX);
    spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\nP Anthropic 1.2.0\n"));
    // Refused once it is there; the solution stays loaded.
    CHECK(workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("Anthropic"), 0, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_creation(&ws, &kind, &error, &node) && error &&
          strstr(error, "already references"));
    // Removing it, keeping the user's place: the project stays expanded and
    // the open Program.cs is found in the new tree.
    u32 project_node = INVALID_INDEX;
    for (u32 i = 0; i < ws.tree.count; ++i) {
        if (ws.tree.nodes[i].kind == NODE_PROJECT) project_node = i;
    }
    CHECK(project_node != INVALID_INDEX);
    explorer_set_expanded(&ws.explorer, project_node, 1);
    String program = str_concat(&memory.permanent, path_directory(hello), STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE));
    workspace_keep(&ws, program);
    CHECK(workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR("anthropic"), REFERENCE_PACKAGE, STR("")));
    workspace_status(&ws, status, sizeof(status));
    CHECK(ws.state == WORKSPACE_READY || strcmp(status, "Removing the reference...") == 0);
    workspace_wait(&ws);
    CHECK(workspace_take_creation(&ws, &kind, &error, &node) && kind == SCAFFOLD_REMOVE_REFERENCE && error == 0);
    spec = str_make(ws.dotnet_spec, ws.dotnet_spec_len);
    CHECK(spec == STR("F net10.0\n"));
    u32 kept = INVALID_INDEX;
    CHECK(workspace_take_kept(&ws, &kept) && !workspace_take_kept(&ws, &kept));
    CHECK(kept < ws.tree.count && ws.tree.nodes[kept].kind == NODE_FILE &&
          ws.tree.nodes[kept].label == STR(SCAFFOLD_PROGRAM_FILE));
    project_node = INVALID_INDEX;
    for (u32 i = 0; i < ws.tree.count; ++i) {
        if (ws.tree.nodes[i].kind == NODE_PROJECT) project_node = i;
    }
    CHECK(project_node != INVALID_INDEX && explorer_is_expanded(&ws.explorer, project_node));
    CHECK(explorer_row(&ws.explorer, kept) != INVALID_INDEX);
    // A reload asked for while another runs keeps what that one kept.
    atomic_store_u32(&probe.hold, 1);
    workspace_keep(&ws, program);
    CHECK(workspace_reload(&ws, 0));
    workspace_keep(&ws, program);
    CHECK(workspace_reload(&ws, 0) && ws.pending);
    atomic_store_u32(&probe.hold, 0);
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_kept(&ws, &kept));
    CHECK(kept < ws.tree.count && ws.tree.nodes[kept].label == STR(SCAFFOLD_PROGRAM_FILE));
    CHECK(explorer_row(&ws.explorer, kept) != INVALID_INDEX);
    // Gone: removing it again says so and the solution stays loaded. A
    // load that was not asked to keep anything keeps nothing.
    CHECK(workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR("Anthropic"), REFERENCE_PACKAGE, STR("")));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && workspace_take_creation(&ws, &kind, &error, &node) && error &&
          strstr(error, "does not list") && !workspace_take_kept(&ws, &kept));
    // A reload of another solution does not keep the place asked for.
    workspace_keep(&ws, program);
    CHECK(workspace_open(&ws, str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Other.slnx"))));
    workspace_wait(&ws);
    CHECK(ws.state == WORKSPACE_FAILED && !workspace_take_kept(&ws, &kept));
    CHECK(workspace_open(&ws, sol));
    workspace_wait(&ws);
    CHECK(workspace_ready(&ws) && !workspace_take_kept(&ws, &kept));
    // Bad requests are refused.
    CHECK(!workspace_create(&ws, SCAFFOLD_REMOVE_REFERENCE, sol, hello, STR(""), REFERENCE_PACKAGE, STR("")));
    CHECK(!workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR(""), 0, STR("")));
    char long_version[WORKSPACE_VERSION_CAPACITY + 8];
    memset(long_version, '1', sizeof(long_version));
    CHECK(!workspace_create(&ws, SCAFFOLD_PACKAGE_REFERENCE, sol, hello, STR("A"), 0,
                            str_make(long_version, sizeof(long_version))));
    workspace_shutdown(&ws);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

static void test_watch_notify(void* user) {
    atomic_add_u32((volatile u32*)user, 1);
}

// Waits (up to a few seconds) for the watcher to report a change.
static b32 test_watch_wait(SolutionWatcher* w) {
    for (u32 i = 0; i < 500; ++i) {
        if (watch_take_change(w)) return 1;
        platform_sleep_ms(10);
    }
    return 0;
}

// Another program changing the solution's files is noticed once they stop
// changing; the IDE's own loads and the background are not.
static void test_watch_notices_changed_project_files(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_watch_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    const char* slnx = "<Solution><Project Path=\"App/App.csproj\" /><Project Path=\"Core/Core.vcxproj\" /></Solution>";
    const char* csproj = "<Project Sdk=\"Microsoft.NET.Sdk\" />";
    const char* vcxproj = "<Project><ItemGroup><ClCompile Include=\"a.cpp\" /></ItemGroup></Project>";
    String sln_path = test_put_file(&memory, root, "Watch.slnx", slnx, (u32)strlen(slnx));
    String app = test_put_file(&memory, root, "App/App.csproj", csproj, (u32)strlen(csproj));
    String core = test_put_file(&memory, root, "Core/Core.vcxproj", vcxproj, (u32)strlen(vcxproj));
    CHECK(sln_path.len && app.len && core.len);
    Solution sol;
    CHECK(solution_load(&memory, sln_path, test_capacity(), &sol) && sol.project_count == 2);

    u64 block_size = MB(4);
    void* block = malloc(block_size);
    Arena arena;
    arena_init(&arena, block, block_size, "watch");
    SolutionWatcher w;
    volatile u32 notified = 0;
    CHECK(watch_init(&w, &arena, 10, test_watch_notify, (void*)&notified));
    // Nothing is watched yet; then the solution, its projects and the C++
    // project's .filters (missing for now).
    CHECK(!watch_take_change(&w));
    CHECK(watch_solution(&w, &sol) == 4);
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w) && notified == 0);
    // A project file changes: reported once.
    const char* edited = "<Project Sdk=\"Microsoft.NET.Sdk\"><ItemGroup /></Project>";
    CHECK(test_put_file(&memory, root, "App/App.csproj", edited, (u32)strlen(edited)).len);
    CHECK(test_watch_wait(&w) && notified >= 1);
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // A .filters file that appears counts too, and so does the solution.
    CHECK(test_put_file(&memory, root, "Core/Core.vcxproj.filters", "<Project />", 11).len);
    CHECK(test_watch_wait(&w));
    CHECK(test_put_file(&memory, root, "Watch.slnx", "<Solution />", 12).len);
    CHECK(test_watch_wait(&w));
    // While a load runs nothing is watched: its own writes are not news.
    watch_clear(&w);
    CHECK(test_put_file(&memory, root, "App/App.csproj", csproj, (u32)strlen(csproj)).len);
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // A new list starts from the files as they are now.
    CHECK(watch_solution(&w, &sol) == 4);
    platform_sleep_ms(60);
    CHECK(!watch_take_change(&w));
    // In the background nothing is checked; coming back checks at once.
    watch_set_active(&w, 0);
    platform_sleep_ms(30);
    CHECK(test_put_file(&memory, root, "App/App.csproj", edited, (u32)strlen(edited)).len);
    platform_sleep_ms(80);
    CHECK(!watch_take_change(&w));
    watch_set_active(&w, 1);
    CHECK(test_watch_wait(&w));
    // A deleted project file is a change.
    CHECK(platform_delete_file(&memory.scratch, core));
    CHECK(test_watch_wait(&w));
    watch_shutdown(&w);
    watch_shutdown(&w);
    // Without the thread nothing is watched or reported.
    CHECK(watch_solution(&w, &sol) == 0 && !watch_take_change(&w));
    free(block);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

// Open Containing Folder: File Explorer selects the file, a terminal opens in
// its folder (Windows Terminal, else cmd.exe), and a path that could escape
// its quotes is never run.
static void test_reveal_commands(void) {
    char line[REVEAL_COMMAND_CAPACITY];
    u32 length = 0;
    String dir;
    memset(&dir, 0, sizeof(dir));
    u32 flags = 0;
    String file = STR("C:\\Code\\My Game\\Source\\main.cpp");
    CHECK(reveal_command(REVEAL_EXPLORER, 0, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"C:\\Code\\My Game\\Source\\main.cpp\"");
    CHECK(line[length] == 0 && dir.len == 0);
    CHECK(flags == PLATFORM_PROCESS_GUI);   // no console flashes up
    CHECK(!reveal_command(REVEAL_EXPLORER, 1, file, line, &length, sizeof(line), &dir, &flags) && length == 0);

    CHECK(reveal_command(REVEAL_TERMINAL, 0, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "wt.exe -d .");
    CHECK(flags == PLATFORM_PROCESS_GUI);
    CHECK_STR(dir, "C:\\Code\\My Game\\Source");
    CHECK(reveal_command(REVEAL_TERMINAL, 1, file, line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "cmd.exe");
    CHECK(flags == 0);                      // a console of its own
    CHECK_STR(dir, "C:\\Code\\My Game\\Source");
    CHECK(!reveal_command(REVEAL_TERMINAL, 2, file, line, &length, sizeof(line), &dir, &flags));
    // A file at the root of a drive opens the drive's root, not its current folder.
    CHECK(reveal_command(REVEAL_TERMINAL, 0, STR("D:\\a.sln"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(dir, "D:\\");
    // Network shares work too.
    CHECK(reveal_command(REVEAL_EXPLORER, 0, STR("\\\\server\\share\\a.vcxproj"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"\\\\server\\share\\a.vcxproj\"");

    CHECK(reveal_command(REVEAL_EXPLORER, 0, STR("C:/Code/a b.h"), line, &length, sizeof(line), &dir, &flags));
    CHECK_STR(str_make(line, length), "explorer.exe /select,\"C:\\Code\\a b.h\"");

    // Hostile or unusable paths give no command.
    const char* bad[] = {
        "", "a.cpp", "Source\\a.cpp", "C:", "C:a.cpp",
        "C:\\x\" & calc & \".cpp", "C:\\x\\a\nb.cpp", "C:\\x\\a\tb.cpp",
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        for (u32 kind = 0; kind < REVEAL_KIND_COUNT; ++kind) {
            CHECK(!reveal_command(kind, 0, str_cstr(bad[i]), line, &length, sizeof(line), &dir, &flags));
            CHECK(length == 0 && line[0] == 0 && flags == 0);
        }
        CHECK(!reveal_path_usable(str_cstr(bad[i])));
    }
    CHECK(!reveal_command(REVEAL_KIND_COUNT, 0, file, line, &length, sizeof(line), &dir, &flags));
    // Too long for the request buffer, or for the line: refused whole.
    static char long_path[REVEAL_PATH_CAPACITY + 8];
    memcpy(long_path, "C:\\", 3);
    memset(long_path + 3, 'a', sizeof(long_path) - 4);
    long_path[sizeof(long_path) - 1] = 0;
    CHECK(!reveal_path_usable(str_cstr(long_path)));
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, str_cstr(long_path), line, &length, sizeof(line), &dir, &flags));
    char small[16];
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, file, small, &length, sizeof(small), &dir, &flags));
    CHECK(length == 0 && small[0] == 0);
    CHECK(!reveal_command(REVEAL_EXPLORER, 0, file, small, &length, 0, &dir, &flags));

    // The thread refuses what it cannot run before it ever starts a process.
    Revealer revealer;
    memset(&revealer, 0, sizeof(revealer));
    CHECK(!revealer_post(&revealer, REVEAL_EXPLORER, file));   // not started
    CHECK(revealer_init(&revealer, 0, 0));
    CHECK(!revealer_post(&revealer, REVEAL_EXPLORER, STR("C:\\x\"y.cpp")));
    CHECK(!revealer_post(&revealer, REVEAL_KIND_COUNT, file));
    u32 kind = 0;
    CHECK(!revealer_take_failure(&revealer, &kind));
    revealer_shutdown(&revealer);
}

void run_workspace_tests(void) {
    test_explorer_rows();
    test_explorer_keeps_expansion();
    test_workspace_loading();
    test_workspace_text_files();
    test_workspace_creates_solutions_and_projects();
    test_workspace_creates_programs_and_references();
    test_watch_notices_changed_project_files();
    test_recent_list();
    test_finder();
    test_reveal_commands();
    test_toggle_header_source_in_solution();
    test_toggle_header_source_on_disk();
}
