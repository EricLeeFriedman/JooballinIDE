// tests_dock.cpp - tests of the docking layout.
#include "tests.h"

enum TestPanelKind {
    TEST_PANEL_DOCUMENT = 0,
    TEST_PANEL_EXPLORER,
    TEST_PANEL_OUTPUT,
    TEST_PANEL_STATS,
    TEST_PANEL_KINDS,
};

static const char* const g_test_panel_names[TEST_PANEL_KINDS] = { "document", "explorer", "output", "stats" };

static Dock g_dock;

static Dock g_dock_loaded;

// The default layout: explorer | documents.
static void test_dock_default(Dock* d, u32* explorer, u32* documents) {
    dock_init(d);
    *explorer = dock_panel_add(d, TEST_PANEL_EXPLORER, 0, 0);
    dock_place_edge(d, *explorer, 0, DOCK_LEFT, 0.25f);
    *documents = dock_document_group(d);
}

static void test_dock_layout_and_moves(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    CHECK(dock_validate(d) && dock_is_group(d, documents) && d->node_count == 3);
    CHECK(dock_panel_window(d, explorer) == 0 && dock_panel_shown(d, explorer));
    UiRect area = ui_rect(0.0f, 0.0f, 1000.0f, 600.0f);
    dock_layout(d, 0, area, 4.0f, 50.0f);
    UiRect er = d->node_rect[d->panel_node[explorer]];
    UiRect dr = d->node_rect[documents];
    CHECK(er.x0 == 0.0f && er.x1 == 249.0f && dr.x0 == 253.0f && dr.x1 == 1000.0f && dr.y1 == 600.0f);
    UiRect gap = dock_split_gap(d, d->window_root[0]);
    CHECK(gap.x0 == 249.0f && gap.x1 == 253.0f && gap.y0 == 0.0f && gap.y1 == 600.0f);
    // Children never get less than the minimum when there is room.
    d->node_ratio[d->window_root[0]] = 0.01f;
    dock_layout(d, 0, area, 4.0f, 50.0f);
    CHECK(ui_width(d->node_rect[d->panel_node[explorer]]) == 50.0f);
    d->node_ratio[d->window_root[0]] = 0.25f;

    // Documents open in the documents group; the active one is shown.
    u32 a = dock_panel_add(d, TEST_PANEL_DOCUMENT, 1, DOCK_PANEL_DOCUMENT);
    u32 b = dock_panel_add(d, TEST_PANEL_DOCUMENT, 2, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, a) && dock_place_document(d, b));
    CHECK(d->panel_node[a] == documents && dock_tab_count(d, documents) == 2 && dock_tab_index(d, b) == 1);
    CHECK(dock_panel_shown(d, b) && !dock_panel_shown(d, a) && d->active_document == b);
    CHECK(dock_find(d, TEST_PANEL_DOCUMENT, 2) == b && dock_find(d, TEST_PANEL_DOCUMENT, 3) == INVALID_INDEX);
    // Reordering tabs.
    CHECK(dock_place(d, b, documents, DOCK_CENTER, 0, 0.0f) && dock_tab_index(d, b) == 0 && dock_tab_index(d, a) == 1);
    // A new document group beside the first (like New Vertical Document Group).
    CHECK(dock_place(d, a, documents, DOCK_RIGHT, 0, 0.5f));
    u32 second = d->panel_node[a];
    CHECK(second != documents && dock_group_has_documents(d, second) && d->node_count == 5 && dock_validate(d));
    // New documents open next to the active document.
    u32 c = dock_panel_add(d, TEST_PANEL_DOCUMENT, 3, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, c) && d->panel_node[c] == second);
    // A group that empties disappears and its sibling takes the space.
    dock_panel_remove(d, a);
    dock_panel_remove(d, c);
    CHECK(d->node_count == 3 && dock_validate(d) && d->active_document == b);
    // The main window's last documents group stays when it empties.
    dock_panel_remove(d, b);
    CHECK(d->node_count == 3 && dock_is_group(d, documents) && dock_tab_count(d, documents) == 0);
    CHECK(d->active_document == INVALID_INDEX && dock_validate(d));

    // Any panel can go anywhere: the explorer below the documents...
    CHECK(dock_place(d, explorer, documents, DOCK_BOTTOM, 0, 0.3f));
    CHECK(d->window_root[0] == d->node_parent[documents] && d->node_vertical[d->window_root[0]] && dock_validate(d));
    dock_layout(d, 0, area, 4.0f, 50.0f);
    CHECK(d->node_rect[d->panel_node[explorer]].y0 > 400.0f);
    // ... into the documents group as a tab ...
    CHECK(dock_place(d, explorer, documents, DOCK_CENTER, INVALID_INDEX, 0.0f));
    CHECK(d->window_root[0] == documents && d->node_count == 1 && dock_validate(d));
    // ... and along a window edge.
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    CHECK(dock_place_edge(d, output, 0, DOCK_BOTTOM, 0.25f));
    CHECK(dock_place_edge(d, explorer, 0, DOCK_LEFT, 0.2f) && dock_validate(d) && d->node_count == 5);
    // Placing a panel beside its own single-tab group changes nothing.
    u32 output_group = d->panel_node[output];
    CHECK(dock_place(d, output, output_group, DOCK_TOP, 0, 0.5f) && d->panel_node[output] == output_group);
    CHECK(d->node_count == 5 && dock_validate(d));
}

static void test_dock_hide_and_float(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    u32 output2 = dock_panel_add(d, TEST_PANEL_OUTPUT, 1, 0);
    CHECK(dock_place(d, output, documents, DOCK_BOTTOM, 0, 0.25f));
    CHECK(dock_place(d, output2, d->panel_node[output], DOCK_CENTER, INVALID_INDEX, 0.0f));
    dock_layout(d, 0, ui_rect(0.0f, 0.0f, 1000.0f, 800.0f), 4.0f, 50.0f);
    // Documents groups never auto-hide.
    CHECK(!dock_auto_hide(d, documents));
    // A group auto-hides on the side it is nearest to, as one hidden group.
    u32 group = d->panel_node[output];
    CHECK(dock_auto_hide(d, group) && dock_validate(d));
    CHECK(d->panel_hidden[output] == DOCK_BOTTOM + 1 && d->panel_hidden[output2] == DOCK_BOTTOM + 1);
    CHECK(d->window_hidden[0][DOCK_BOTTOM] == output && d->panel_next[output] == output2);
    CHECK(d->panel_hidden_size[output] > 0.2f && d->panel_hidden_size[output] < 0.3f);
    CHECK(!dock_panel_shown(d, output) && dock_panel_window(d, output) == 0);
    CHECK(!dock_is_group(d, group) || d->panel_node[output] == INVALID_INDEX);
    // Activating a hidden panel slides it out; activating another hides it.
    dock_activate(d, output2);
    CHECK(d->flyout == output2 && dock_panel_shown(d, output2) && !dock_panel_shown(d, output));
    // Restoring docks the panels hidden together along their side.
    CHECK(dock_restore(d, output2) && dock_validate(d) && d->flyout == INVALID_INDEX);
    CHECK(d->panel_node[output] == d->panel_node[output2] && dock_panel_shown(d, output2));
    CHECK(d->window_hidden[0][DOCK_BOTTOM] == INVALID_INDEX);
    CHECK(d->node_parent[d->panel_node[output]] == d->window_root[0]);
    CHECK(d->node_vertical[d->window_root[0]] && d->node_child[d->window_root[0]][1] == d->panel_node[output]);

    // Floating: a panel gets its own window; floating it again moves it.
    u32 w = dock_float(d, output, 100, 200, 300, 400);
    CHECK(w == 1 && d->window_used[1] && d->window_root[1] == d->panel_node[output] && dock_validate(d));
    CHECK(dock_panel_window(d, output) == 1 && d->window_x[1] == 100 && d->window_h[1] == 400);
    CHECK(dock_float(d, output, 5, 6, 300, 400) == 1 && d->window_x[1] == 5 && dock_validate(d));
    u32 w2 = dock_float(d, output2, 0, 0, 200, 200);
    CHECK(w2 == 2 && dock_validate(d));
    // Docking a floating window's last panel elsewhere closes the window.
    CHECK(dock_place(d, output2, d->panel_node[output], DOCK_CENTER, INVALID_INDEX, 0.0f));
    CHECK(!d->window_used[2] && d->window_root[2] == INVALID_INDEX && dock_validate(d));
    CHECK(dock_float(d, output2, 0, 0, 200, 200) == 2 && dock_validate(d));
    // Documents float into documents groups, and new documents still open in
    // the main window's group unless a floating document is active.
    u32 doc = dock_panel_add(d, TEST_PANEL_DOCUMENT, 9, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, doc) && d->panel_node[doc] == documents);
    u32 w3 = dock_float(d, doc, 0, 0, 100, 100);
    CHECK(w3 == 3 && dock_group_has_documents(d, d->panel_node[doc]) && dock_tab_count(d, documents) == 0);
    u32 doc2 = dock_panel_add(d, TEST_PANEL_DOCUMENT, 10, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place_document(d, doc2) && d->panel_node[doc2] == d->panel_node[doc]);
    CHECK(dock_validate(d));
    // Hidden panels keep a floating window open.
    dock_layout(d, 1, ui_rect(0.0f, 0.0f, 300.0f, 400.0f), 4.0f, 50.0f);
    CHECK(dock_auto_hide(d, d->panel_node[output]) && d->window_used[1] && d->window_root[1] == INVALID_INDEX);
    CHECK(dock_validate(d));
    dock_panel_remove(d, output);
    CHECK(!d->window_used[1] && dock_validate(d));

    // Every panel can have a group of its own; the panel table is the limit.
    dock_init(d);
    u32 first = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    CHECK(dock_place_edge(d, first, 0, DOCK_LEFT, 0.5f));
    u32 placed = 1;
    for (u32 i = 1; i < DOCK_MAX_PANELS; ++i) {
        u32 p = dock_panel_add(d, TEST_PANEL_OUTPUT, i, 0);
        if (p == INVALID_INDEX || !dock_place(d, p, d->panel_node[first], DOCK_RIGHT, 0, 0.5f)) break;
        ++placed;
    }
    CHECK(placed == DOCK_MAX_PANELS && dock_validate(d) && d->node_count == 2 * DOCK_MAX_PANELS - 1);
    CHECK(dock_panel_add(d, TEST_PANEL_STATS, 0, 0) == INVALID_INDEX);
    dock_panel_remove(d, first);
    CHECK(dock_validate(d) && dock_panel_add(d, TEST_PANEL_STATS, 0, 0) == first);
}

static void test_dock_save_load(void) {
    Dock* d = &g_dock;
    u32 explorer, documents;
    test_dock_default(d, &explorer, &documents);
    u32 explorer2 = dock_panel_add(d, TEST_PANEL_EXPLORER, 1, 0);
    u32 output = dock_panel_add(d, TEST_PANEL_OUTPUT, 0, 0);
    u32 stats = dock_panel_add(d, TEST_PANEL_STATS, 0, 0);
    u32 doc = dock_panel_add(d, TEST_PANEL_DOCUMENT, 0, DOCK_PANEL_DOCUMENT);
    CHECK(dock_place(d, explorer2, d->panel_node[explorer], DOCK_CENTER, INVALID_INDEX, 0.0f));
    dock_activate(d, explorer);
    CHECK(dock_place_document(d, doc));
    CHECK(dock_place(d, output, documents, DOCK_BOTTOM, 0, 0.3f));
    dock_layout(d, 0, ui_rect(0.0f, 0.0f, 1000.0f, 800.0f), 4.0f, 50.0f);
    CHECK(dock_auto_hide(d, d->panel_node[output]));
    CHECK(dock_float(d, stats, -50, 60, 320, 240) == 1);
    static char text[4096];
    u32 length = dock_save(d, g_test_panel_names, TEST_PANEL_KINDS, text, sizeof(text));
    CHECK(length < sizeof(text) && length == (u32)strlen(text));
    CHECK(strstr(text, "panel document") == 0);
    Dock* l = &g_dock_loaded;
    CHECK(dock_load(l, str_make(text, length), g_test_panel_names, TEST_PANEL_KINDS) && dock_validate(l));
    // The same layout without the documents.
    u32 le = dock_find(l, TEST_PANEL_EXPLORER, 0);
    u32 le2 = dock_find(l, TEST_PANEL_EXPLORER, 1);
    u32 lo = dock_find(l, TEST_PANEL_OUTPUT, 0);
    u32 ls = dock_find(l, TEST_PANEL_STATS, 0);
    CHECK(le != INVALID_INDEX && le2 != INVALID_INDEX && lo != INVALID_INDEX && ls != INVALID_INDEX);
    CHECK(l->panel_node[le] == l->panel_node[le2] && dock_panel_shown(l, le) && dock_tab_index(l, le2) == 1);
    CHECK(l->panel_hidden[lo] == d->panel_hidden[output] && l->window_hidden[0][l->panel_hidden[lo] - 1] == lo);
    CHECK(dock_panel_window(l, ls) == 1 && l->window_x[1] == -50 && l->window_y[1] == 60 && l->window_w[1] == 320);
    u32 lg = dock_document_group(l);
    CHECK(dock_is_group(l, lg) && l->node_window[lg] == 0 && dock_tab_count(l, lg) == 0);
    CHECK(l->node_count == d->node_count);
    f32 ratio = l->node_ratio[l->window_root[0]];
    CHECK(ratio > d->node_ratio[d->window_root[0]] - 0.001f && ratio < d->node_ratio[d->window_root[0]] + 0.001f);
    // Saving the loaded layout gives the same text.
    static char again[4096];
    CHECK(dock_save(l, g_test_panel_names, TEST_PANEL_KINDS, again, sizeof(again)) == length && strcmp(text, again) == 0);
    // A short buffer reports the length needed.
    char small[16];
    CHECK(dock_save(d, g_test_panel_names, TEST_PANEL_KINDS, small, sizeof(small)) == length && strlen(small) < 16);

    // Unknown panel kinds are dropped with their groups.
    const char* names_without_stats[] = { "document", "explorer", "output" };
    CHECK(dock_load(l, str_make(text, length), names_without_stats, 3) && dock_validate(l));
    CHECK(!l->window_used[1] && dock_find(l, TEST_PANEL_EXPLORER, 1) != INVALID_INDEX);
    // Malformed layouts are refused and leave an empty layout.
    static const char* const bad[] = {
        "",
        "jooballin-layout 2\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nsplit 0 5000\ntabs 0 0 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\ntabs 0 0 2\npanel explorer 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nsplit 2 5000\ntabs 0 0 0\ntabs 0 0 0\nend\n",
        "jooballin-layout 1\nwindow 16 0 0 0 0\nempty\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nbogus\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nhidden 4 2500 0\nend\n",
        "jooballin-layout 1\nwindow 0 0 0 0 0\nempty\nwindow 0 0 0 0 0\nempty\nend\n",
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        CHECK(!dock_load(l, str_cstr(bad[i]), g_test_panel_names, TEST_PANEL_KINDS));
        CHECK(l->node_count == 0 && l->panel_count == 0 && dock_validate(l));
    }
    // Deep nesting is refused instead of recursing without bound.
    static char deep[16384];
    u32 used = (u32)snprintf(deep, sizeof(deep), "jooballin-layout 1\nwindow 0 0 0 0 0\n");
    for (u32 i = 0; i < 200; ++i) used += (u32)snprintf(deep + used, sizeof(deep) - used, "split 0 5000\n");
    CHECK(!dock_load(l, str_make(deep, used), g_test_panel_names, TEST_PANEL_KINDS));
    // Duplicate panels load once.
    const char dup[] = "jooballin-layout 1\nwindow 0 0 0 0 0\ntabs 0 1 2\npanel output 0\npanel output 0\nend\n";
    CHECK(dock_load(l, str_cstr(dup), g_test_panel_names, TEST_PANEL_KINDS) && l->panel_count == 1 && dock_validate(l));
}

void run_dock_tests(void) {
    test_dock_layout_and_moves();
    test_dock_hide_and_float();
    test_dock_save_load();
}
