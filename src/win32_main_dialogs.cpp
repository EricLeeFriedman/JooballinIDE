// win32_main_dialogs.cpp - New Blank Solution, Add New Project, Add New Item, Add Reference and Remove.
//
// Part of win32_main.cpp, which includes it: it is not compiled on its own.
// It sees everything win32_main.cpp and the parts included before it define.

// ---------------------------------------------------------------------------
// New Blank Solution and Add New Project.

// The dialog's choices, in the order of the ScaffoldKind they stand for.
static const String g_create_templates[] = { STR("Empty Project (C++)"), STR("Console App (C#)") };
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

static const ItemNameTemplate* gpu_item_templates(u32 kind, u32* count) {
    *count = kind == SCAFFOLD_CSHARP_PROJECT ? ARRAY_COUNT(g_csharp_items) : ARRAY_COUNT(g_cpp_items);
    // At most as many as GpuApp::item_defaults holds.
    *count = MIN(*count, (u32)ARRAY_COUNT(g_gpu.item_defaults));
    return kind == SCAFFOLD_CSHARP_PROJECT ? g_csharp_items : g_cpp_items;
}

// Where a new solution goes: where the last one went, else Visual Studio's
// %USERPROFILE%\source\repos.
static String gpu_create_default_location(Arena* arena) {
    if (g_gpu.create_location[0]) return str_cstr(g_gpu.create_location);
    wchar_t profile[1024];
    DWORD length = GetEnvironmentVariableW(L"USERPROFILE", profile, ARRAY_COUNT(profile));
    if (length == 0 || length + 16 >= ARRAY_COUNT(profile)) return str_make("", 0);
    swprintf(profile + length, ARRAY_COUNT(profile) - length, L"\\source\\repos");
    return gpu_to_utf8(arena, profile);
}

// The project of the loaded solution named `name` (ignoring case), or INVALID_INDEX.
static u32 gpu_find_project(String name) {
    Workspace* ws = &g_gpu.workspace;
    for (u32 i = 0; i < ws->sol.project_count; ++i) {
        if (str_eq_nocase(ws->sol.projects[i].name, name)) return i;
    }
    return INVALID_INDEX;
}

// Shows the dialog for a blank solution (SCAFFOLD_SOLUTION) or a project
// added to the loaded solution (any other kind).
static void gpu_show_create(u32 kind) {
    Workspace* ws = &g_gpu.workspace;
    b32 solution = kind == SCAFFOLD_SOLUTION;
    if (g_gpu.create.open || (!solution && !workspace_ready(ws))) return;
    gpu_close_finder();
    ArenaMark mark = arena_mark(&g_gpu.ui_memory.temp);
    if (solution) {
        ui_create_dialog_open(&g_gpu.create, STR("Solution1"), gpu_create_default_location(&g_gpu.ui_memory.temp), 0);
    } else {
        // Project1, or the first ProjectN the solution does not have yet.
        char name[32] = "Project1";
        for (u32 n = 2; n <= ws->sol.project_count + 1 && gpu_find_project(str_cstr(name)) != INVALID_INDEX; ++n) {
            snprintf(name, sizeof(name), "Project%u", n);
        }
        ui_create_dialog_open(&g_gpu.create, str_cstr(name), ws->sol.dir, g_gpu.create_template);
    }
    arena_restore(mark);
    g_gpu.create_kind = solution ? (u32)SCAFFOLD_SOLUTION : (u32)SCAFFOLD_CPP_PROJECT;
    gpu_dirty();
}

// Asks the item name finder for the default names in the folder the
// dialog's location names, unless it was asked for that folder already.
static void gpu_item_names_post(void) {
    String folder = str_trim(ui_text_field_string(&g_gpu.create.location));
    if (!g_gpu.item_names_ready || str_cstr(g_gpu.item_folder) == folder || folder.len >= sizeof(g_gpu.item_folder)) {
        return;
    }
    memcpy(g_gpu.item_folder, folder.data, folder.len);
    g_gpu.item_folder[folder.len] = 0;
    u32 count = 0;
    const ItemNameTemplate* templates = gpu_item_templates(g_gpu.item_kind, &count);
    g_gpu.item_request = item_name_finder_post(&g_gpu.item_names, folder, templates, count);
}

// Takes the finder's answer: the default names change, and so does the name
// shown unless it was typed.
static void gpu_item_names_poll(void) {
    if (!g_gpu.item_request || !g_gpu.create.open || g_gpu.create_kind != SCAFFOLD_ITEM) return;
    char names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    u32 count = 0;
    gpu_item_templates(g_gpu.item_kind, &count);
    if (!item_name_finder_answer(&g_gpu.item_names, g_gpu.item_request, names, count)) return;
    g_gpu.item_request = 0;
    u32 shown = g_gpu.item_choice < count ? g_gpu.item_choice : 0;
    b32 untouched = str_eq_nocase(ui_text_field_string(&g_gpu.create.name), str_cstr(g_gpu.item_defaults[shown]));
    for (u32 t = 0; t < count; ++t) {
        if (names[t][0]) memcpy(g_gpu.item_defaults[t], names[t], sizeof(names[t]));
    }
    if (untouched) ui_text_field_set(&g_gpu.create.name, str_cstr(g_gpu.item_defaults[shown]));
    gpu_dirty();
}

// Runs on the item name finder's thread when it has an answer.
static void gpu_item_names_notify(void* user) {
    (void)user;
    HWND hwnd = g_gpu.window.hwnd;
    if (hwnd) PostMessageW(hwnd, GPU_WM_ITEM_NAMES, 0, 0);
}

// The project Add New Item adds to: the one holding the Solution Explorer's
// selection, else the startup project. INVALID_INDEX when there is none.
static u32 gpu_item_target_project(void) {
    Workspace* ws = &g_gpu.workspace;
    u32 node = g_gpu.explorers[g_gpu.explorer_view].selected_node;
    // Up the selection's parents (as deep as the tree, not as big as it).
    for (u32 depth = 0; node < ws->tree.count && depth < 256; ++depth) {
        const TreeNode* n = &ws->tree.nodes[node];
        if (n->kind == NODE_PROJECT) return n->ref < ws->sol.project_count ? n->ref : INVALID_INDEX;
        if (n->parent == node) break;
        node = n->parent;
    }
    u32 startup = g_gpu.build_selection.project;
    return startup < ws->sol.project_count ? startup : INVALID_INDEX;
}

// Shows Add New Item for the project holding the selection: an empty file
// with a name the project does not have yet.
static void gpu_show_add_item(void) {
    Workspace* ws = &g_gpu.workspace;
    if (g_gpu.create.open || !workspace_ready(ws)) return;
    u32 project = gpu_item_target_project();
    if (project == INVALID_INDEX) {
        gpu_show_error("Unable to add a file:\n", STR("Select a project in the Solution Explorer."));
        return;
    }
    const Project* p = &ws->sol.projects[project];
    u32 kind = p->kind == PROJECT_KIND_CPP ? (u32)SCAFFOLD_CPP_PROJECT
               : p->kind == PROJECT_KIND_CSHARP ? (u32)SCAFFOLD_CSHARP_PROJECT
                                                : (u32)SCAFFOLD_NONE;
    if (kind == SCAFFOLD_NONE || !(p->flags & PROJECT_FLAG_LOADED)) {
        gpu_show_error("Unable to add a file:\n", STR("New files can only be added to loaded C++ and C# projects."));
        return;
    }
    gpu_close_finder();
    // The dialog opens at once with the first names (Source.cpp,
    // CodeFile1.cs); the item name finder looks at the disk for the ones
    // that are free and they replace these when it answers.
    g_gpu.create_kind = SCAFFOLD_ITEM;
    g_gpu.item_project = project;
    g_gpu.item_kind = kind;
    g_gpu.item_choice = 0;
    u32 count = 0;
    const ItemNameTemplate* templates = gpu_item_templates(kind, &count);
    for (u32 t = 0; t < count; ++t) {
        snprintf(g_gpu.item_defaults[t], sizeof(g_gpu.item_defaults[t]), "%.*s%s%.*s", (int)templates[t].stem.len,
                 templates[t].stem.data, templates[t].numbered ? "1" : "", (int)templates[t].extension.len,
                 templates[t].extension.data);
    }
    ui_create_dialog_open(&g_gpu.create, str_cstr(g_gpu.item_defaults[0]), p->dir, 0);
    g_gpu.item_folder[0] = 0;
    g_gpu.item_request = 0;
    gpu_item_names_post();
    gpu_dirty();
}

// Add New Item's frame: draws the dialog; when Create is chosen with usable
// fields, closes it and returns the command that creates the file.
static u32 gpu_add_item_frame(Ui* ui) {
    Workspace* ws = &g_gpu.workspace;
    UiCreateDialog* d = &g_gpu.create;
    if (!workspace_ready(ws) || g_gpu.item_project >= ws->sol.project_count) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    const Project* p = &ws->sol.projects[g_gpu.item_project];
    gpu_item_names_poll();
    u32 count = 0;
    const ItemNameTemplate* templates = gpu_item_templates(g_gpu.item_kind, &count);
    if (d->choice >= count) d->choice = 0;
    const ItemNameTemplate* chosen = &templates[d->choice];
    String name = str_trim(ui_text_field_string(&d->name));
    String location = str_trim(ui_text_field_string(&d->location));
    const char* error = scaffold_check_name(name);
    if (!error) error = scaffold_check_location(location);
    Arena* temp = &g_gpu.ui_memory.temp;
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
    text.choices = g_gpu.item_kind == SCAFFOLD_CSHARP_PROJECT ? g_csharp_item_labels : g_cpp_item_labels;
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
            memcpy(g_gpu.create_solution, sol_path.data, sol_path.len);
            g_gpu.create_solution[sol_path.len] = 0;
            u32 project_length = MIN(p->abs_path.len, (u32)WORKSPACE_PATH_CAPACITY - 1);
            memcpy(g_gpu.create_project, p->abs_path.data, project_length);
            g_gpu.create_project[project_length] = 0;
            memcpy(g_gpu.create_item, path.data, path.len);
            g_gpu.create_item[path.len] = 0;
            g_gpu.create_request = SCAFFOLD_ITEM;
            ui_create_dialog_close(ui, d);
            command = GPU_CMD_CREATE_RUN;
        }
    } else if (action == UI_CREATE_NONE && d->choice != g_gpu.item_choice && d->choice < count) {
        // Another template: its default name replaces the old one's, and a
        // typed name keeps its stem with the new extension.
        const ItemNameTemplate* old = &templates[g_gpu.item_choice < count ? g_gpu.item_choice : 0];
        String typed = ui_text_field_string(&d->name);
        String replaced = str_make("", 0);
        if (str_eq_nocase(typed, str_cstr(g_gpu.item_defaults[g_gpu.item_choice % ARRAY_COUNT(g_gpu.item_defaults)]))) {
            replaced = str_cstr(g_gpu.item_defaults[d->choice % ARRAY_COUNT(g_gpu.item_defaults)]);
        } else if (typed.len > old->extension.len && str_ends_with_nocase(typed, old->extension)) {
            replaced = str_concat(temp, str_prefix(typed, typed.len - old->extension.len), chosen->extension);
        }
        if (replaced.len) ui_text_field_set(&d->name, replaced);
        g_gpu.item_choice = d->choice;
        gpu_dirty();
    }
    // A new location asks for the names free there; the newest request
    // replaces the one in flight.
    if (d->open) gpu_item_names_post();
    arena_restore(mark);
    return command;
}

// Add Reference's choices, in the order of the ScaffoldKind they stand for.
static const String g_reference_kinds[] = { STR("NuGet Package"), STR("Assembly File (.dll)") };

// Shows Add Reference for the C# project holding the selection: a NuGet
// package (by its id, at a version or the latest) or an assembly file.
static void gpu_show_add_reference(void) {
    Workspace* ws = &g_gpu.workspace;
    if (g_gpu.create.open || !workspace_ready(ws)) return;
    u32 project = gpu_item_target_project();
    if (project == INVALID_INDEX) {
        gpu_show_error("Unable to add a reference:\n", STR("Select a project in the Solution Explorer."));
        return;
    }
    const Project* p = &ws->sol.projects[project];
    if (p->kind != PROJECT_KIND_CSHARP || !(p->flags & PROJECT_FLAG_LOADED)) {
        gpu_show_error("Unable to add a reference:\n", STR("References can only be added to loaded C# projects."));
        return;
    }
    gpu_close_finder();
    g_gpu.create_kind = SCAFFOLD_PACKAGE_REFERENCE;
    g_gpu.reference_project = project;
    ui_create_dialog_open(&g_gpu.create, STR(""), STR(""), 0);
    gpu_dirty();
}

// Add Reference's frame: draws the dialog; when Create is chosen with
// usable fields, closes it and returns the command that adds the reference.
static u32 gpu_add_reference_frame(Ui* ui) {
    Workspace* ws = &g_gpu.workspace;
    UiCreateDialog* d = &g_gpu.create;
    if (!workspace_ready(ws) || g_gpu.reference_project >= ws->sol.project_count) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    const Project* p = &ws->sol.projects[g_gpu.reference_project];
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
            memcpy(g_gpu.create_solution, sol_path.data, sol_path.len);
            g_gpu.create_solution[sol_path.len] = 0;
            u32 project_length = MIN(p->abs_path.len, (u32)WORKSPACE_PATH_CAPACITY - 1);
            memcpy(g_gpu.create_project, p->abs_path.data, project_length);
            g_gpu.create_project[project_length] = 0;
            memcpy(g_gpu.create_item, name.data, name.len);
            g_gpu.create_item[name.len] = 0;
            memcpy(g_gpu.create_version, version.data, version.len);
            g_gpu.create_version[version.len] = 0;
            g_gpu.create_request = kind;
            ui_create_dialog_close(ui, d);
            command = GPU_CMD_CREATE_RUN;
        }
    }
    return command;
}

// Draws the dialog; when Create is chosen with usable fields, closes it and
// returns the command that creates.
static u32 gpu_create_frame(Ui* ui) {
    Workspace* ws = &g_gpu.workspace;
    UiCreateDialog* d = &g_gpu.create;
    b32 solution = g_gpu.create_kind == SCAFFOLD_SOLUTION;
    if (!solution && !workspace_ready(ws)) {
        // The solution went away (it is being reloaded).
        ui_create_dialog_close(ui, d);
        return 0;
    }
    u32 kind = solution ? (u32)SCAFFOLD_SOLUTION : d->choice == 1 ? (u32)SCAFFOLD_CSHARP_PROJECT : (u32)SCAFFOLD_CPP_PROJECT;
    String name = str_trim(ui_text_field_string(&d->name));
    String location = str_trim(ui_text_field_string(&d->location));
    const char* error = scaffold_check_name(name);
    if (!error) error = scaffold_check_location(location);
    Arena* temp = &g_gpu.ui_memory.temp;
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
        if (!error && !solution && gpu_find_project(name) != INVALID_INDEX) {
            error = "The solution already has a project with this name.";
        }
        if (error) {
            snprintf(d->error, sizeof(d->error), "%s", error);
        } else {
            String sol_path = solution ? path : str_cstr(ws->path);
            String project = solution ? str_make("", 0) : path;
            memcpy(g_gpu.create_solution, sol_path.data, sol_path.len);
            g_gpu.create_solution[sol_path.len] = 0;
            memcpy(g_gpu.create_project, project.data, project.len);
            g_gpu.create_project[project.len] = 0;
            g_gpu.create_request = kind;
            g_gpu.create_flags = kind == SCAFFOLD_CSHARP_PROJECT && d->option ? (u32)SCAFFOLD_PROGRAM : 0u;
            if (solution) {
                snprintf(g_gpu.create_location, sizeof(g_gpu.create_location), "%.*s", (int)location.len, location.data);
            } else {
                g_gpu.create_template = d->choice;
            }
            ui_create_dialog_close(ui, d);
            // Creating closes the documents: it runs from the message loop,
            // after asking about unsaved changes.
            command = GPU_CMD_CREATE_RUN;
        }
    }
    arena_restore(mark);
    return command;
}

// Creates what the dialog asked for on the workspace's loader thread, then
// shows the solution.
static void gpu_create_run(void) {
    Workspace* ws = &g_gpu.workspace;
    u32 kind = g_gpu.create_request;
    g_gpu.create_request = SCAFFOLD_NONE;
    String solution = str_cstr(g_gpu.create_solution);
    String project = str_cstr(g_gpu.create_project);
    String item = str_cstr(g_gpu.create_item);
    // A project (or file) goes into the solution the dialog was shown for.
    if (kind != SCAFFOLD_SOLUTION && (!workspace_ready(ws) || strcmp(ws->path, g_gpu.create_solution) != 0)) return;
    if (kind == SCAFFOLD_SOLUTION) {
        if (g_gpu.watch_ready) watch_clear(&g_gpu.watch);
        g_gpu.watch_pending = 0;
        gpu_close_finder();
        finder_reset(&g_gpu.finder);
        gpu_close_all_documents();
        gpu_close_document(&g_gpu.welcome);
        gpu_reset_views();
        g_gpu.details_node = INVALID_INDEX;
    } else {
        // The solution that is open changes: the documents stay.
        gpu_prepare_reload();
    }
    u32 flags = kind == SCAFFOLD_CSHARP_PROJECT     ? g_gpu.create_flags
                : kind == SCAFFOLD_REMOVE_REFERENCE ? g_gpu.remove_kind
                                                    : 0u;
    if (!workspace_create(ws, kind, solution, project, item, flags, str_cstr(g_gpu.create_version))) {
        b32 adds = kind == SCAFFOLD_ITEM || kind == SCAFFOLD_PACKAGE_REFERENCE || kind == SCAFFOLD_ASSEMBLY_REFERENCE ||
                   kind == SCAFFOLD_REMOVE_REFERENCE;
        gpu_show_error(gpu_create_failure(kind), kind == SCAFFOLD_SOLUTION ? solution : adds ? item : project);
    }
    gpu_dirty();
}

// Selects the project or file just added (its tree node, found by the
// loader) in the Solution Explorer; a file also opens, a project shows its
// details (like Visual Studio, which does not open the project file).
static void gpu_reveal_created(u32 node) {
    u32 view = g_gpu.explorer_view;
    Explorer* e = gpu_view_explorer(view);
    if (!e || node >= g_gpu.workspace.tree.count) return;
    GpuExplorerView* v = &g_gpu.explorers[view];
    u32 row = explorer_reveal(e, node);
    v->tree.selected = row;
    v->tree.reveal = row;
    v->selected_node = node;
    if (g_gpu.workspace.tree.nodes[node].kind != NODE_PROJECT) {
        gpu_select_node(node);
        return;
    }
    g_gpu.selected_node = node;
    gpu_set_details(node, 0);
    gpu_show_document_panel(GPU_PANEL_DETAILS);
}

// The reference selected in the Solution Explorer when it can be removed (a
// package, assembly or project reference of a loaded C# project), with its
// project in *project; else INVALID_INDEX.
static u32 gpu_selected_reference(u32* project) {
    Workspace* ws = &g_gpu.workspace;
    *project = INVALID_INDEX;
    if (!workspace_ready(ws)) return INVALID_INDEX;
    u32 node = g_gpu.explorers[g_gpu.explorer_view].selected_node;
    if (node >= ws->tree.count || ws->tree.nodes[node].kind != NODE_REFERENCE) return INVALID_INDEX;
    u32 reference = ws->tree.nodes[node].ref;
    if (reference >= ws->sol.reference_count) return INVALID_INDEX;
    u32 kind = ws->sol.references[reference].kind;
    if (kind != REFERENCE_PACKAGE && kind != REFERENCE_ASSEMBLY && kind != REFERENCE_PROJECT) return INVALID_INDEX;
    u32 p = gpu_item_target_project();
    if (p >= ws->sol.project_count) return INVALID_INDEX;
    const Project* owner = &ws->sol.projects[p];
    if (owner->kind != PROJECT_KIND_CSHARP || !(owner->flags & PROJECT_FLAG_LOADED)) return INVALID_INDEX;
    if (reference < owner->first_reference || reference - owner->first_reference >= owner->reference_count) {
        return INVALID_INDEX;
    }
    *project = p;
    return reference;
}

// Removes the reference selected in the Solution Explorer from its project
// (on the loader thread, which then shows the solution again).
static void gpu_remove_reference(void) {
    Workspace* ws = &g_gpu.workspace;
    if (g_gpu.create.open || !workspace_ready(ws)) return;
    u32 project = INVALID_INDEX;
    u32 reference = gpu_selected_reference(&project);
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
        gpu_show_error("Unable to remove the reference:\n", name);
        return;
    }
    memcpy(g_gpu.create_solution, sol_path.data, sol_path.len);
    g_gpu.create_solution[sol_path.len] = 0;
    memcpy(g_gpu.create_project, project_path.data, project_path.len);
    g_gpu.create_project[project_path.len] = 0;
    memcpy(g_gpu.create_item, name.data, name.len);
    g_gpu.create_item[name.len] = 0;
    g_gpu.create_version[0] = 0;
    g_gpu.remove_kind = r->kind;
    g_gpu.create_request = SCAFFOLD_REMOVE_REFERENCE;
    gpu_create_run();
}

