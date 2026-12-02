// dock.h - the docking layout: where every panel is.
//
// Panels (tool windows and documents alike) live in tab groups, and tab
// groups are the leaves of a binary split tree, one tree per window: window
// 0 is the main window, the others float. A panel can also be auto-hidden on
// a side of a window, where it shows as a tab on that side's strip and
// slides out (the flyout) when chosen. Nothing ties a panel kind to a place:
// any panel can be moved into any group, beside any group, to any window edge
// or into its own window.
//
// The layout is plain arrays of fixed capacity inside Dock (structure of
// arrays, indexed by panel and node handles); changing it never allocates.
// Operations that would need more panels, nodes or windows than there are
// fail and leave the layout as it was.
//
// Documents open in a documents group (DOCK_NODE_DOCUMENTS). The last such
// group of the main window stays when its last panel leaves, so documents
// always have a place to open; every other group disappears when it empties
// and its sibling takes the space.
//
// The tab history is the order documents were activated in, like a browser's:
// activating a document other than the current entry drops the entries ahead
// of it and adds it; stepping back and forward moves along the entries
// without changing them. A closed document leaves the history.
//
// The recent documents list orders every document by when it was last
// activated, most recent first, for Ctrl+Tab as in Visual Studio. Stepping
// through it (a cycle, while Ctrl is held) shows each document without
// reordering anything; ending the cycle (Ctrl released) makes the document
// shown the most recent. So a quick Ctrl+Tab goes to the previous document
// and the next one comes back.
#pragma once

#include "ui/ui.h"

#define DOCK_MAX_PANELS 256
#define DOCK_MAX_NODES 512
#define DOCK_MAX_WINDOWS 16
#define DOCK_RATIO_MIN 0.05f
#define DOCK_HISTORY 64          // tab history entries; the oldest go first

enum DockNodeKind {
    DOCK_NODE_FREE = 0,
    DOCK_NODE_SPLIT,
    DOCK_NODE_TABS,
};

enum DockNodeFlags {
    DOCK_NODE_DOCUMENTS = 1,   // documents open here
};

enum DockSide {
    DOCK_LEFT = 0,
    DOCK_TOP,
    DOCK_RIGHT,
    DOCK_BOTTOM,
    DOCK_CENTER,               // into the group, as a tab
};

enum DockPanelFlags {
    DOCK_PANEL_USED = 1,
    DOCK_PANEL_DOCUMENT = 2,   // not saved with the layout; opens in a documents group
};

struct Dock {
    // Panels.
    u32    panel_count;                         // handles in use are below this
    u8     panel_flags[DOCK_MAX_PANELS];
    u16    panel_kind[DOCK_MAX_PANELS];         // the application's panel kind
    u32    panel_instance[DOCK_MAX_PANELS];     // which one of its kind
    u32    panel_node[DOCK_MAX_PANELS];         // tab group, or INVALID_INDEX (hidden or not placed)
    u32    panel_next[DOCK_MAX_PANELS];         // next tab of the group, or next panel on a hidden strip
    u8     panel_hidden[DOCK_MAX_PANELS];       // auto-hidden: 1 + DockSide
    u8     panel_window[DOCK_MAX_PANELS];       // auto-hidden: the window
    u32    panel_hidden_group[DOCK_MAX_PANELS]; // panels hidden together come back together
    f32    panel_hidden_size[DOCK_MAX_PANELS];  // share of the window the group had

    // Nodes: splits and tab groups.
    u8     node_kind[DOCK_MAX_NODES];
    u8     node_flags[DOCK_MAX_NODES];
    u8     node_vertical[DOCK_MAX_NODES];       // split: children above and below (else side by side)
    u8     node_window[DOCK_MAX_NODES];
    f32    node_ratio[DOCK_MAX_NODES];          // split: share of the first child
    u32    node_parent[DOCK_MAX_NODES];         // INVALID_INDEX for a root; free list link when free
    u32    node_child[DOCK_MAX_NODES][2];
    u32    node_first[DOCK_MAX_NODES];          // tabs: first panel
    u32    node_active[DOCK_MAX_NODES];         // tabs: the panel shown
    UiRect node_rect[DOCK_MAX_NODES];           // the last layout
    u32    node_free;
    u32    node_count;                          // nodes in use

    // Windows.
    u8     window_used[DOCK_MAX_WINDOWS];
    u32    window_root[DOCK_MAX_WINDOWS];
    s32    window_x[DOCK_MAX_WINDOWS];          // floating windows: placement in screen pixels
    s32    window_y[DOCK_MAX_WINDOWS];
    s32    window_w[DOCK_MAX_WINDOWS];
    s32    window_h[DOCK_MAX_WINDOWS];
    u32    window_hidden[DOCK_MAX_WINDOWS][4];  // auto-hidden panels per side
    UiRect window_area[DOCK_MAX_WINDOWS];       // the last layout's area

    u32    active_panel;       // the panel activated last
    u32    active_document;    // the document panel activated last
    u32    flyout;             // the auto-hidden panel shown, or INVALID_INDEX
    u32    hidden_groups;      // counter for panel_hidden_group
    u32    version;            // changes whenever the layout changes

    // Tab history: document panels, oldest first, no two neighbors equal.
    u32    history[DOCK_HISTORY];
    u32    history_count;
    u32    history_position;   // the current entry (below history_count when there is one)

    // Recent documents: document panels, most recently activated first, each once.
    u32    recent[DOCK_MAX_PANELS];
    u32    recent_count;
    u32    recent_cycle;       // the entry shown while cycling (below recent_count)
    b32    recent_cycling;     // a Ctrl+Tab cycle is under way
};

void dock_init(Dock* d);

// ---------------------------------------------------------------------------
// Panels.

// A new panel, not placed anywhere yet. INVALID_INDEX when the table is full.
u32  dock_panel_add(Dock* d, u32 kind, u32 instance, u32 flags);
// Takes the panel out of the layout and frees it.
void dock_panel_remove(Dock* d, u32 panel);
u32  dock_find(const Dock* d, u32 kind, u32 instance);
inline b32 dock_panel_used(const Dock* d, u32 panel) {
    return panel < d->panel_count && (d->panel_flags[panel] & DOCK_PANEL_USED);
}
inline b32 dock_is_document(const Dock* d, u32 panel) {
    return dock_panel_used(d, panel) && (d->panel_flags[panel] & DOCK_PANEL_DOCUMENT);
}
// The window a panel is in (docked or hidden), or INVALID_INDEX.
u32  dock_panel_window(const Dock* d, u32 panel);
// Whether the panel is drawn: the active tab of its group, or the flyout.
b32  dock_panel_shown(const Dock* d, u32 panel);
// Makes the panel its group's shown tab and the active panel. An auto-hidden
// panel slides out.
void dock_activate(Dock* d, u32 panel);

// The document `step` entries back (negative) or forward (positive) in the
// tab history, made the current entry; INVALID_INDEX (and nothing changes)
// when the history does not go that far. The caller activates it.
u32  dock_history_step(Dock* d, s32 step);
// Whether the tab history goes back (step < 0) or forward (step > 0) by one.
b32  dock_history_can_step(const Dock* d, s32 step);

// The document `step` entries further (positive) or back (negative) in the
// recent documents list, wrapping around, from the one the cycle shows (the
// most recent when no cycle is under way, which starts one). INVALID_INDEX
// (and nothing changes) when there are fewer than two documents. The caller
// activates it; activating it keeps the cycle going, activating any other
// document ends it first.
u32  dock_recent_step(Dock* d, s32 step);
// Ends the cycle: the document it shows becomes the most recent and enters
// the tab history. Does nothing when no cycle is under way.
void dock_recent_end(Dock* d);

// ---------------------------------------------------------------------------
// Placing panels. Each moves the panel from wherever it is; returns 0 (and
// changes nothing) when the layout is full or the target is invalid.

// Into tab group `node` at tab `index` (past the end: last), or beside it on
// `side` taking `share` of its space.
b32  dock_place(Dock* d, u32 panel, u32 node, u32 side, u32 index, f32 share);
// Along an edge of a window, taking `share` of it.
b32  dock_place_edge(Dock* d, u32 panel, u32 window, u32 side, f32 share);
// Into a new floating window placed at the given screen rectangle; returns
// the window or INVALID_INDEX.
u32  dock_float(Dock* d, u32 panel, s32 x, s32 y, s32 w, s32 h);
// The group documents open in: the active document's, else a documents
// group (the main window's first), else a new one beside the main window's
// layout. INVALID_INDEX when the layout is full.
u32  dock_document_group(Dock* d);
// Opens a document panel where documents go.
b32  dock_place_document(Dock* d, u32 panel);

// Auto-hides every panel of tab group `node` on the window side it is
// nearest to (by the last layout).
b32  dock_auto_hide(Dock* d, u32 node);
// Docks the panels hidden together with `panel` again, along their side.
b32  dock_restore(Dock* d, u32 panel);

// ---------------------------------------------------------------------------
// Reading the layout.

inline b32 dock_is_group(const Dock* d, u32 node) {
    return node < DOCK_MAX_NODES && d->node_kind[node] == DOCK_NODE_TABS;
}
u32  dock_tab_count(const Dock* d, u32 node);
// Panels of a group in tab order; returns the count.
u32  dock_tabs(const Dock* d, u32 node, u32* out, u32 capacity);
u32  dock_tab_index(const Dock* d, u32 panel);
// Whether a group is a documents group or holds a document.
b32  dock_group_has_documents(const Dock* d, u32 node);

// Lays out window `window` in `area`: split children get node_ratio of their
// parent's space minus the `gap` between them, never less than `min_size`
// when there is room.
void dock_layout(Dock* d, u32 window, UiRect area, f32 gap, f32 min_size);
// The gap between the children of split `node` (from the last layout).
UiRect dock_split_gap(const Dock* d, u32 node);

// ---------------------------------------------------------------------------
// Saving: a line based text format of every window, the split tree with its
// ratios, the tool panels in their groups (documents are not saved) and the
// auto-hidden panels. `kind_names` names each panel kind.

u32  dock_save(const Dock* d, const char* const* kind_names, u32 kind_count, char* out, u32 capacity);
// Replaces the layout with a saved one. Panels of unknown kinds are skipped;
// groups left empty disappear. Returns 0 (with `d` reset) when the text is
// not a valid layout.
b32  dock_load(Dock* d, String text, const char* const* kind_names, u32 kind_count);
// Checks the layout's invariants (tests).
b32  dock_validate(const Dock* d);
