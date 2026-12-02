// dock.cpp - the docking layout.
#include "ui/dock.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Nodes.

static u32 dock_node_alloc(Dock* d, u32 kind, u32 window) {
    u32 n = d->node_free;
    if (n == INVALID_INDEX) return INVALID_INDEX;
    d->node_free = d->node_parent[n];
    d->node_kind[n] = (u8)kind;
    d->node_flags[n] = 0;
    d->node_vertical[n] = 0;
    d->node_window[n] = (u8)window;
    d->node_ratio[n] = 0.5f;
    d->node_parent[n] = INVALID_INDEX;
    d->node_child[n][0] = INVALID_INDEX;
    d->node_child[n][1] = INVALID_INDEX;
    d->node_first[n] = INVALID_INDEX;
    d->node_active[n] = INVALID_INDEX;
    d->node_rect[n] = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    ++d->node_count;
    return n;
}

static void dock_node_free(Dock* d, u32 n) {
    d->node_kind[n] = DOCK_NODE_FREE;
    d->node_parent[n] = d->node_free;
    d->node_free = n;
    --d->node_count;
}

static u32 dock_nodes_left(const Dock* d) {
    return DOCK_MAX_NODES - d->node_count;
}

void dock_init(Dock* d) {
    memset(d, 0, sizeof(*d));
    for (u32 i = 0; i < DOCK_MAX_NODES; ++i) d->node_parent[i] = i + 1 < DOCK_MAX_NODES ? i + 1 : INVALID_INDEX;
    d->node_free = 0;
    for (u32 w = 0; w < DOCK_MAX_WINDOWS; ++w) {
        d->window_root[w] = INVALID_INDEX;
        for (u32 s = 0; s < 4; ++s) d->window_hidden[w][s] = INVALID_INDEX;
    }
    d->window_used[0] = 1;
    d->active_panel = INVALID_INDEX;
    d->active_document = INVALID_INDEX;
    d->flyout = INVALID_INDEX;
}

// Floating windows close when nothing is left in them.
static void dock_window_check(Dock* d, u32 window) {
    if (window == 0 || d->window_root[window] != INVALID_INDEX) return;
    for (u32 s = 0; s < 4; ++s) {
        if (d->window_hidden[window][s] != INVALID_INDEX) return;
    }
    d->window_used[window] = 0;
}

static b32 dock_has_documents_flag(const Dock* d, u32 node) {
    return (d->node_flags[node] & DOCK_NODE_DOCUMENTS) != 0;
}

// Takes leaf `node` out of its window's tree; its sibling takes its place.
static void dock_node_remove(Dock* d, u32 node) {
    u32 window = d->node_window[node];
    u32 parent = d->node_parent[node];
    if (parent == INVALID_INDEX) {
        d->window_root[window] = INVALID_INDEX;
    } else {
        u32 sibling = d->node_child[parent][0] == node ? d->node_child[parent][1] : d->node_child[parent][0];
        u32 grand = d->node_parent[parent];
        d->node_parent[sibling] = grand;
        if (grand == INVALID_INDEX) {
            d->window_root[window] = sibling;
        } else {
            u32 which = d->node_child[grand][0] == parent ? 0u : 1u;
            d->node_child[grand][which] = sibling;
        }
        dock_node_free(d, parent);
    }
    dock_node_free(d, node);
    dock_window_check(d, window);
}

// The main window keeps its last documents group.
static b32 dock_keeps_group(const Dock* d, u32 node) {
    if (!dock_has_documents_flag(d, node) || d->node_window[node] != 0) return 0;
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (n != node && d->node_kind[n] == DOCK_NODE_TABS && d->node_window[n] == 0 && dock_has_documents_flag(d, n)) {
            return 0;
        }
    }
    return 1;
}

static void dock_group_emptied(Dock* d, u32 node) {
    if (!dock_keeps_group(d, node)) dock_node_remove(d, node);
}

// ---------------------------------------------------------------------------
// Panels.

u32 dock_panel_add(Dock* d, u32 kind, u32 instance, u32 flags) {
    u32 p = INVALID_INDEX;
    for (u32 i = 0; i < d->panel_count; ++i) {
        if (!(d->panel_flags[i] & DOCK_PANEL_USED)) {
            p = i;
            break;
        }
    }
    if (p == INVALID_INDEX) {
        if (d->panel_count >= DOCK_MAX_PANELS) return INVALID_INDEX;
        p = d->panel_count++;
    }
    d->panel_flags[p] = (u8)(DOCK_PANEL_USED | (flags & DOCK_PANEL_DOCUMENT));
    d->panel_kind[p] = (u16)kind;
    d->panel_instance[p] = instance;
    d->panel_node[p] = INVALID_INDEX;
    d->panel_next[p] = INVALID_INDEX;
    d->panel_hidden[p] = 0;
    d->panel_window[p] = 0;
    d->panel_hidden_group[p] = 0;
    d->panel_hidden_size[p] = 0.0f;
    ++d->version;
    return p;
}

u32 dock_find(const Dock* d, u32 kind, u32 instance) {
    for (u32 i = 0; i < d->panel_count; ++i) {
        if ((d->panel_flags[i] & DOCK_PANEL_USED) && d->panel_kind[i] == kind && d->panel_instance[i] == instance) {
            return i;
        }
    }
    return INVALID_INDEX;
}

static u32 dock_last_tab(const Dock* d, u32 node) {
    u32 last = INVALID_INDEX;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) last = p;
    return last;
}

// Takes a panel out of its group or hidden strip (a group left empty goes).
static void dock_unlink(Dock* d, u32 panel) {
    u32 node = d->panel_node[panel];
    if (node != INVALID_INDEX) {
        u32* link = &d->node_first[node];
        while (*link != panel) link = &d->panel_next[*link];
        *link = d->panel_next[panel];
        if (d->node_active[node] == panel) {
            u32 next = d->panel_next[panel];
            d->node_active[node] = next != INVALID_INDEX ? next : dock_last_tab(d, node);
        }
        d->panel_node[panel] = INVALID_INDEX;
        d->panel_next[panel] = INVALID_INDEX;
        if (d->node_first[node] == INVALID_INDEX) dock_group_emptied(d, node);
    } else if (d->panel_hidden[panel]) {
        u32 window = d->panel_window[panel];
        u32* link = &d->window_hidden[window][d->panel_hidden[panel] - 1];
        while (*link != panel) link = &d->panel_next[*link];
        *link = d->panel_next[panel];
        d->panel_next[panel] = INVALID_INDEX;
        d->panel_hidden[panel] = 0;
        if (d->flyout == panel) d->flyout = INVALID_INDEX;
        dock_window_check(d, window);
    }
}

// Inserts a free panel into a group at tab `index`.
static void dock_insert(Dock* d, u32 panel, u32 node, u32 index) {
    u32* link = &d->node_first[node];
    for (u32 i = 0; i < index && *link != INVALID_INDEX; ++i) link = &d->panel_next[*link];
    d->panel_next[panel] = *link;
    *link = panel;
    d->panel_node[panel] = node;
    if (d->node_active[node] == INVALID_INDEX) d->node_active[node] = panel;
    if (d->panel_flags[panel] & DOCK_PANEL_DOCUMENT) d->node_flags[node] |= DOCK_NODE_DOCUMENTS;
}

// ---------------------------------------------------------------------------
// Tab history.

// Makes `panel` the current entry, dropping the entries ahead of the current
// one, unless it is the current entry already.
static void dock_history_add(Dock* d, u32 panel) {
    if (d->history_count && d->history[d->history_position] == panel) return;
    u32 count = d->history_count ? d->history_position + 1 : 0;
    if (count == DOCK_HISTORY) {
        memmove(d->history, d->history + 1, (DOCK_HISTORY - 1) * sizeof(d->history[0]));
        --count;
    }
    d->history[count] = panel;
    d->history_count = count + 1;
    d->history_position = count;
}

// Takes every entry of `panel` out, then joins neighbors left equal.
static void dock_history_remove(Dock* d, u32 panel) {
    u32 kept = 0;
    u32 position = 0;
    for (u32 i = 0; i < d->history_count; ++i) {
        u32 p = d->history[i];
        if (i == d->history_position) position = kept ? kept - 1 : 0;
        if (p == panel || (kept && d->history[kept - 1] == p)) continue;
        d->history[kept++] = p;
        if (i == d->history_position) position = kept - 1;
    }
    d->history_count = kept;
    d->history_position = kept ? MIN(position, kept - 1) : 0;
}

u32 dock_history_step(Dock* d, s32 step) {
    if (!dock_history_can_step(d, step)) return INVALID_INDEX;
    d->history_position = (u32)((s32)d->history_position + step);
    return d->history[d->history_position];
}

b32 dock_history_can_step(const Dock* d, s32 step) {
    if (!d->history_count || step == 0) return 0;
    s64 target = (s64)d->history_position + step;
    return target >= 0 && target < (s64)d->history_count;
}

// ---------------------------------------------------------------------------
// Recent documents.

static void dock_recent_remove(Dock* d, u32 panel) {
    u32 kept = 0;
    for (u32 i = 0; i < d->recent_count; ++i) {
        if (d->recent[i] != panel) d->recent[kept++] = d->recent[i];
    }
    d->recent_count = kept;
}

// Makes `panel` the most recent document.
static void dock_recent_add(Dock* d, u32 panel) {
    dock_recent_remove(d, panel);
    if (d->recent_count >= DOCK_MAX_PANELS) return;   // cannot happen: one entry per panel
    memmove(d->recent + 1, d->recent, d->recent_count * sizeof(d->recent[0]));
    d->recent[0] = panel;
    ++d->recent_count;
}

u32 dock_recent_step(Dock* d, s32 step) {
    if (d->recent_count < 2) return INVALID_INDEX;
    if (!d->recent_cycling) {
        // The cycle starts from the document shown, wherever it is listed.
        d->recent_cycle = 0;
        for (u32 i = 0; i < d->recent_count; ++i) {
            if (d->recent[i] == d->active_document) d->recent_cycle = i;
        }
        d->recent_cycling = 1;
    }
    s64 count = (s64)d->recent_count;
    s64 target = ((s64)d->recent_cycle + (s64)step) % count;
    if (target < 0) target += count;
    d->recent_cycle = (u32)target;
    return d->recent[d->recent_cycle];
}

void dock_recent_end(Dock* d) {
    if (!d->recent_cycling) return;
    d->recent_cycling = 0;
    if (d->recent_cycle >= d->recent_count) return;
    u32 panel = d->recent[d->recent_cycle];
    if (!dock_is_document(d, panel)) return;
    dock_recent_add(d, panel);
    dock_history_add(d, panel);
}

void dock_panel_remove(Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel)) return;
    dock_recent_end(d);
    dock_recent_remove(d, panel);
    dock_unlink(d, panel);
    d->panel_flags[panel] = 0;
    if (d->active_panel == panel) d->active_panel = INVALID_INDEX;
    if (d->active_document == panel) {
        // The document shown next in the group documents open in.
        d->active_document = INVALID_INDEX;
        for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
            if (d->node_kind[n] == DOCK_NODE_TABS && dock_is_document(d, d->node_active[n])) {
                d->active_document = d->node_active[n];
                if (d->node_window[n] == 0) break;
            }
        }
    }
    dock_history_remove(d, panel);
    if (dock_is_document(d, d->active_document)) {
        dock_history_add(d, d->active_document);
        dock_recent_add(d, d->active_document);
    }
    while (d->panel_count && !(d->panel_flags[d->panel_count - 1] & DOCK_PANEL_USED)) --d->panel_count;
    ++d->version;
}

u32 dock_panel_window(const Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel)) return INVALID_INDEX;
    if (d->panel_node[panel] != INVALID_INDEX) return d->node_window[d->panel_node[panel]];
    if (d->panel_hidden[panel]) return d->panel_window[panel];
    return INVALID_INDEX;
}

b32 dock_panel_shown(const Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel)) return 0;
    u32 node = d->panel_node[panel];
    if (node != INVALID_INDEX) return d->node_active[node] == panel;
    return d->flyout == panel;
}

void dock_activate(Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel)) return;
    u32 node = d->panel_node[panel];
    if (node != INVALID_INDEX) d->node_active[node] = panel;
    else if (d->panel_hidden[panel]) d->flyout = panel;
    d->active_panel = panel;
    if (d->panel_flags[panel] & DOCK_PANEL_DOCUMENT) {
        d->active_document = panel;
        // The document a Ctrl+Tab cycle shows keeps the lists as they are
        // until the cycle ends; any other document ends it.
        if (!d->recent_cycling || d->recent[d->recent_cycle] != panel) {
            dock_recent_end(d);
            dock_history_add(d, panel);
            dock_recent_add(d, panel);
        }
    }
    ++d->version;
}

// ---------------------------------------------------------------------------
// Placing.

// Splits `target` (a node of any kind) to put a new empty group on `side`
// with `share` of the space; returns the group.
static u32 dock_split(Dock* d, u32 target, u32 side, f32 share) {
    u32 window = d->node_window[target];
    u32 split = dock_node_alloc(d, DOCK_NODE_SPLIT, window);
    u32 group = dock_node_alloc(d, DOCK_NODE_TABS, window);
    u32 parent = d->node_parent[target];
    d->node_parent[split] = parent;
    if (parent == INVALID_INDEX) {
        d->window_root[window] = split;
    } else {
        u32 which = d->node_child[parent][0] == target ? 0u : 1u;
        d->node_child[parent][which] = split;
    }
    b32 first = side == DOCK_LEFT || side == DOCK_TOP;
    d->node_vertical[split] = (u8)(side == DOCK_TOP || side == DOCK_BOTTOM);
    d->node_child[split][0] = first ? group : target;
    d->node_child[split][1] = first ? target : group;
    d->node_parent[target] = split;
    d->node_parent[group] = split;
    share = MIN(MAX(share, DOCK_RATIO_MIN), 1.0f - DOCK_RATIO_MIN);
    d->node_ratio[split] = first ? share : 1.0f - share;
    return group;
}

b32 dock_place(Dock* d, u32 panel, u32 node, u32 side, u32 index, f32 share) {
    if (!dock_panel_used(d, panel) || !dock_is_group(d, node) || side > DOCK_CENTER) return 0;
    if (side == DOCK_CENTER) {
        if (d->panel_node[panel] == node) {
            // Reordering within the group.
            u32* link = &d->node_first[node];
            while (*link != panel) link = &d->panel_next[*link];
            *link = d->panel_next[panel];
            dock_insert(d, panel, node, index);
        } else {
            dock_unlink(d, panel);
            dock_insert(d, panel, node, index);
        }
    } else {
        if (d->panel_node[panel] == node && dock_tab_count(d, node) == 1) return 1;
        if (dock_nodes_left(d) < 2) return 0;
        dock_unlink(d, panel);
        u32 group = dock_split(d, node, side, share);
        dock_insert(d, panel, group, 0);
    }
    dock_activate(d, panel);
    return 1;
}

b32 dock_place_edge(Dock* d, u32 panel, u32 window, u32 side, f32 share) {
    if (!dock_panel_used(d, panel) || window >= DOCK_MAX_WINDOWS || side >= DOCK_CENTER) return 0;
    if (!d->window_used[window]) return 0;
    if (dock_nodes_left(d) < 2) return 0;
    dock_unlink(d, panel);
    d->window_used[window] = 1;
    u32 root = d->window_root[window];
    u32 group;
    if (root == INVALID_INDEX) {
        group = dock_node_alloc(d, DOCK_NODE_TABS, window);
        d->window_root[window] = group;
    } else {
        group = dock_split(d, root, side, share);
    }
    dock_insert(d, panel, group, 0);
    dock_activate(d, panel);
    return 1;
}

u32 dock_float(Dock* d, u32 panel, s32 x, s32 y, s32 w, s32 h) {
    if (!dock_panel_used(d, panel)) return INVALID_INDEX;
    u32 node = d->panel_node[panel];
    u32 window = INVALID_INDEX;
    if (node != INVALID_INDEX && d->node_window[node] != 0 && d->window_root[d->node_window[node]] == node &&
        dock_tab_count(d, node) == 1) {
        // Already alone in a floating window: just move it.
        window = d->node_window[node];
    } else {
        for (u32 i = 1; i < DOCK_MAX_WINDOWS; ++i) {
            if (!d->window_used[i]) {
                window = i;
                break;
            }
        }
        if (window == INVALID_INDEX || dock_nodes_left(d) < 1) return INVALID_INDEX;
        dock_unlink(d, panel);
        u32 group = dock_node_alloc(d, DOCK_NODE_TABS, window);
        d->window_used[window] = 1;
        d->window_root[window] = group;
        for (u32 s = 0; s < 4; ++s) d->window_hidden[window][s] = INVALID_INDEX;
        dock_insert(d, panel, group, 0);
    }
    d->window_x[window] = x;
    d->window_y[window] = y;
    d->window_w[window] = MAX(w, 1);
    d->window_h[window] = MAX(h, 1);
    dock_activate(d, panel);
    return window;
}

u32 dock_document_group(Dock* d) {
    if (dock_is_document(d, d->active_document) && d->panel_node[d->active_document] != INVALID_INDEX) {
        return d->panel_node[d->active_document];
    }
    u32 found = INVALID_INDEX;
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_kind[n] == DOCK_NODE_TABS && dock_has_documents_flag(d, n)) {
            if (d->node_window[n] == 0) return n;
            if (found == INVALID_INDEX) found = n;
        }
    }
    if (found != INVALID_INDEX) return found;
    u32 group;
    if (d->window_root[0] == INVALID_INDEX) {
        group = dock_node_alloc(d, DOCK_NODE_TABS, 0);
        if (group == INVALID_INDEX) return INVALID_INDEX;
        d->window_root[0] = group;
    } else {
        if (dock_nodes_left(d) < 2) return INVALID_INDEX;
        group = dock_split(d, d->window_root[0], DOCK_RIGHT, 0.75f);
    }
    d->node_flags[group] |= DOCK_NODE_DOCUMENTS;
    ++d->version;
    return group;
}

b32 dock_place_document(Dock* d, u32 panel) {
    u32 group = dock_document_group(d);
    if (group == INVALID_INDEX) return 0;
    return dock_place(d, panel, group, DOCK_CENTER, INVALID_INDEX, 0.0f);
}

b32 dock_group_has_documents(const Dock* d, u32 node) {
    if (!dock_is_group(d, node)) return 0;
    if (dock_has_documents_flag(d, node)) return 1;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) {
        if (d->panel_flags[p] & DOCK_PANEL_DOCUMENT) return 1;
    }
    return 0;
}

b32 dock_auto_hide(Dock* d, u32 node) {
    if (!dock_is_group(d, node) || dock_group_has_documents(d, node) || d->node_first[node] == INVALID_INDEX) return 0;
    u32 window = d->node_window[node];
    UiRect area = d->window_area[window];
    UiRect r = d->node_rect[node];
    // The nearest edge; between edges it touches alike (a corner), the one
    // it is thinnest against.
    f32 distance[4] = { r.x0 - area.x0, r.y0 - area.y0, area.x1 - r.x1, area.y1 - r.y1 };
    f32 w = MAX(ui_width(area), 1.0f);
    f32 h = MAX(ui_height(area), 1.0f);
    f32 share[4] = { ui_width(r) / w, ui_height(r) / h, ui_width(r) / w, ui_height(r) / h };
    static const u32 order[4] = { DOCK_LEFT, DOCK_RIGHT, DOCK_BOTTOM, DOCK_TOP };
    u32 side = DOCK_LEFT;
    for (u32 i = 1; i < 4; ++i) {
        u32 s = order[i];
        if (distance[s] < distance[side] - 0.5f ||
            (distance[s] < distance[side] + 0.5f && share[s] < share[side])) {
            side = s;
        }
    }
    b32 across = side == DOCK_LEFT || side == DOCK_RIGHT;
    f32 whole = across ? ui_width(area) : ui_height(area);
    f32 size = whole > 0.0f ? (across ? ui_width(r) : ui_height(r)) / whole : 0.25f;
    size = MIN(MAX(size, 0.1f), 0.9f);
    u32 panels[DOCK_MAX_PANELS];
    u32 count = dock_tabs(d, node, panels, DOCK_MAX_PANELS);
    u32 group = ++d->hidden_groups;
    for (u32 i = 0; i < count; ++i) {
        u32 p = panels[i];
        dock_unlink(d, p);
        u32* link = &d->window_hidden[window][side];
        while (*link != INVALID_INDEX) link = &d->panel_next[*link];
        *link = p;
        d->panel_next[p] = INVALID_INDEX;
        d->panel_hidden[p] = (u8)(side + 1);
        d->panel_window[p] = (u8)window;
        d->panel_hidden_group[p] = group;
        d->panel_hidden_size[p] = size;
    }
    d->window_used[window] = 1;
    d->flyout = INVALID_INDEX;
    ++d->version;
    return 1;
}

b32 dock_restore(Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel) || !d->panel_hidden[panel]) return 0;
    u32 window = d->panel_window[panel];
    u32 side = d->panel_hidden[panel] - 1u;
    u32 group_id = d->panel_hidden_group[panel];
    f32 size = d->panel_hidden_size[panel];
    u32 panels[DOCK_MAX_PANELS];
    u32 count = 0;
    for (u32 p = d->window_hidden[window][side]; p != INVALID_INDEX; p = d->panel_next[p]) {
        if (d->panel_hidden_group[p] == group_id) panels[count++] = p;
    }
    if (!dock_place_edge(d, panels[0], window, side, size)) return 0;
    u32 group = d->panel_node[panels[0]];
    for (u32 i = 1; i < count; ++i) dock_place(d, panels[i], group, DOCK_CENTER, INVALID_INDEX, 0.0f);
    dock_activate(d, panel);
    d->flyout = INVALID_INDEX;
    return 1;
}

// ---------------------------------------------------------------------------
// Reading.

u32 dock_tab_count(const Dock* d, u32 node) {
    if (!dock_is_group(d, node)) return 0;
    u32 count = 0;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) ++count;
    return count;
}

u32 dock_tabs(const Dock* d, u32 node, u32* out, u32 capacity) {
    if (!dock_is_group(d, node)) return 0;
    u32 count = 0;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX && count < capacity; p = d->panel_next[p]) out[count++] = p;
    return count;
}

u32 dock_tab_index(const Dock* d, u32 panel) {
    if (!dock_panel_used(d, panel) || d->panel_node[panel] == INVALID_INDEX) return INVALID_INDEX;
    u32 index = 0;
    for (u32 p = d->node_first[d->panel_node[panel]]; p != panel; p = d->panel_next[p]) ++index;
    return index;
}

// ---------------------------------------------------------------------------
// Layout.

static void dock_layout_node(Dock* d, u32 node, UiRect r, f32 gap, f32 min_size) {
    d->node_rect[node] = r;
    if (d->node_kind[node] != DOCK_NODE_SPLIT) return;
    b32 vertical = d->node_vertical[node];
    f32 length = vertical ? ui_height(r) : ui_width(r);
    f32 avail = MAX(length - gap, 0.0f);
    f32 first = floorf(avail * d->node_ratio[node] + 0.5f);
    if (avail >= 2.0f * min_size) first = MIN(MAX(first, min_size), avail - min_size);
    first = MIN(MAX(first, 0.0f), avail);
    UiRect a = r;
    UiRect b = r;
    if (vertical) {
        a.y1 = r.y0 + first;
        b.y0 = MIN(a.y1 + gap, r.y1);
    } else {
        a.x1 = r.x0 + first;
        b.x0 = MIN(a.x1 + gap, r.x1);
    }
    dock_layout_node(d, d->node_child[node][0], a, gap, min_size);
    dock_layout_node(d, d->node_child[node][1], b, gap, min_size);
}

void dock_layout(Dock* d, u32 window, UiRect area, f32 gap, f32 min_size) {
    if (window >= DOCK_MAX_WINDOWS) return;
    d->window_area[window] = area;
    if (d->window_root[window] != INVALID_INDEX) dock_layout_node(d, d->window_root[window], area, gap, min_size);
}

UiRect dock_split_gap(const Dock* d, u32 node) {
    UiRect r = d->node_rect[node];
    if (d->node_kind[node] != DOCK_NODE_SPLIT) return ui_rect(r.x0, r.y0, r.x0, r.y0);
    UiRect a = d->node_rect[d->node_child[node][0]];
    UiRect b = d->node_rect[d->node_child[node][1]];
    return d->node_vertical[node] ? ui_rect(r.x0, a.y1, r.x1, b.y0) : ui_rect(a.x1, r.y0, b.x0, r.y1);
}

// ---------------------------------------------------------------------------
// Saving.

struct DockWriter {
    char* out;
    u32   capacity;
    u32   length;     // bytes needed so far
};

static void dock_write(DockWriter* w, const char* format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0) return;
    u32 len = MIN((u32)n, (u32)sizeof(line) - 1);
    if (w->length + len < w->capacity) memcpy(w->out + w->length, line, len);
    w->length += len;
}

static u32 dock_ratio_units(f32 ratio) {
    return (u32)(MIN(MAX(ratio, 0.0f), 1.0f) * 10000.0f + 0.5f);
}

static void dock_save_panel(const Dock* d, DockWriter* w, u32 panel, const char* const* names, u32 kind_count) {
    u32 kind = d->panel_kind[panel];
    dock_write(w, "panel %s %u\n", kind < kind_count ? names[kind] : "unknown", d->panel_instance[panel]);
}

static b32 dock_saved_panel(const Dock* d, u32 panel, u32 kind_count) {
    return !(d->panel_flags[panel] & DOCK_PANEL_DOCUMENT) && d->panel_kind[panel] < kind_count;
}

static void dock_save_node(const Dock* d, DockWriter* w, u32 node, const char* const* names, u32 kind_count) {
    if (d->node_kind[node] == DOCK_NODE_SPLIT) {
        dock_write(w, "split %u %u\n", (u32)d->node_vertical[node], dock_ratio_units(d->node_ratio[node]));
        dock_save_node(d, w, d->node_child[node][0], names, kind_count);
        dock_save_node(d, w, d->node_child[node][1], names, kind_count);
        return;
    }
    u32 count = 0;
    u32 active = 0;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) {
        if (!dock_saved_panel(d, p, kind_count)) continue;
        if (p == d->node_active[node]) active = count;
        ++count;
    }
    dock_write(w, "tabs %u %u %u\n", (u32)d->node_flags[node], active, count);
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) {
        if (dock_saved_panel(d, p, kind_count)) dock_save_panel(d, w, p, names, kind_count);
    }
}

u32 dock_save(const Dock* d, const char* const* kind_names, u32 kind_count, char* out, u32 capacity) {
    DockWriter w;
    w.out = out;
    w.capacity = capacity;
    w.length = 0;
    dock_write(&w, "jooballin-layout 1\n");
    for (u32 window = 0; window < DOCK_MAX_WINDOWS; ++window) {
        if (!d->window_used[window]) continue;
        dock_write(&w, "window %u %d %d %d %d\n", window, d->window_x[window], d->window_y[window],
                   d->window_w[window], d->window_h[window]);
        if (d->window_root[window] == INVALID_INDEX) dock_write(&w, "empty\n");
        else dock_save_node(d, &w, d->window_root[window], kind_names, kind_count);
        for (u32 side = 0; side < 4; ++side) {
            u32 p = d->window_hidden[window][side];
            while (p != INVALID_INDEX) {
                // One entry per group of panels hidden together.
                u32 group = d->panel_hidden_group[p];
                u32 count = 0;
                for (u32 q = p; q != INVALID_INDEX && d->panel_hidden_group[q] == group; q = d->panel_next[q]) {
                    if (dock_saved_panel(d, q, kind_count)) ++count;
                }
                if (count) dock_write(&w, "hidden %u %u %u\n", side, dock_ratio_units(d->panel_hidden_size[p]), count);
                while (p != INVALID_INDEX && d->panel_hidden_group[p] == group) {
                    if (count && dock_saved_panel(d, p, kind_count)) dock_save_panel(d, &w, p, kind_names, kind_count);
                    p = d->panel_next[p];
                }
            }
        }
    }
    dock_write(&w, "end\n");
    if (w.length < capacity) out[w.length] = 0;
    else if (capacity) out[capacity - 1] = 0;
    return w.length;
}

// ---------------------------------------------------------------------------
// Loading.

#define DOCK_LOAD_MAX_DEPTH 64
#define DOCK_LOAD_MAX_TOKENS 8

struct DockReader {
    String text;
    u32    position;
    String tokens[DOCK_LOAD_MAX_TOKENS];
    u32    token_count;
    const char* const* names;
    u32    kind_count;
};

// Reads the next non-empty line into tokens; 0 at the end.
static b32 dock_read_line(DockReader* r) {
    while (r->position < r->text.len) {
        u32 start = r->position;
        u32 end = start;
        while (end < r->text.len && r->text.data[end] != '\n') ++end;
        r->position = end < r->text.len ? end + 1 : end;
        r->token_count = 0;
        u32 i = start;
        while (i < end) {
            while (i < end && (r->text.data[i] == ' ' || r->text.data[i] == '\t' || r->text.data[i] == '\r')) ++i;
            if (i >= end) break;
            u32 token = i;
            while (i < end && r->text.data[i] != ' ' && r->text.data[i] != '\t' && r->text.data[i] != '\r') ++i;
            if (r->token_count >= DOCK_LOAD_MAX_TOKENS) return 0;
            r->tokens[r->token_count++] = str_make(r->text.data + token, i - token);
        }
        if (r->token_count) return 1;
    }
    return 0;
}

static b32 dock_token_is(const DockReader* r, u32 index, const char* word) {
    return index < r->token_count && r->tokens[index] == str_cstr(word);
}

static b32 dock_token_int(const DockReader* r, u32 index, s64 min, s64 max, s64* out) {
    if (index >= r->token_count) return 0;
    String t = r->tokens[index];
    u32 i = 0;
    b32 negative = 0;
    if (t.len && t.data[0] == '-') {
        negative = 1;
        i = 1;
    }
    if (i >= t.len || t.len - i > 10) return 0;
    s64 value = 0;
    for (; i < t.len; ++i) {
        if (t.data[i] < '0' || t.data[i] > '9') return 0;
        value = value * 10 + (t.data[i] - '0');
    }
    if (negative) value = -value;
    if (value < min || value > max) return 0;
    *out = value;
    return 1;
}

// Reads `count` panel lines into group `node` (or onto a hidden strip when
// `node` is INVALID_INDEX). Returns 0 on malformed lines.
static b32 dock_load_panels(Dock* d, DockReader* r, u32 count, u32 node, u32 window, u32 side, f32 size,
                            u32 active) {
    u32 group = node == INVALID_INDEX ? ++d->hidden_groups : 0u;
    for (u32 i = 0; i < count; ++i) {
        s64 instance;
        if (!dock_read_line(r) || !dock_token_is(r, 0, "panel") || r->token_count != 3 ||
            !dock_token_int(r, 2, 0, 0xFFFFFFFFll, &instance)) {
            return 0;
        }
        u32 kind = INVALID_INDEX;
        for (u32 k = 0; k < r->kind_count; ++k) {
            if (r->tokens[1] == str_cstr(r->names[k])) kind = k;
        }
        if (kind == INVALID_INDEX || dock_find(d, kind, (u32)instance) != INVALID_INDEX) continue;
        u32 panel = dock_panel_add(d, kind, (u32)instance, 0);
        if (panel == INVALID_INDEX) continue;
        if (node != INVALID_INDEX) {
            dock_insert(d, panel, node, INVALID_INDEX);
            if (i == active) d->node_active[node] = panel;
        } else {
            u32* link = &d->window_hidden[window][side];
            while (*link != INVALID_INDEX) link = &d->panel_next[*link];
            *link = panel;
            d->panel_hidden[panel] = (u8)(side + 1);
            d->panel_window[panel] = (u8)window;
            d->panel_hidden_group[panel] = group;
            d->panel_hidden_size[panel] = size;
        }
    }
    return 1;
}

static u32 dock_load_node(Dock* d, DockReader* r, u32 window, u32 depth) {
    if (depth > DOCK_LOAD_MAX_DEPTH || !dock_read_line(r)) return INVALID_INDEX;
    s64 a, b, c;
    if (dock_token_is(r, 0, "split") && r->token_count == 3 && dock_token_int(r, 1, 0, 1, &a) &&
        dock_token_int(r, 2, 0, 10000, &b)) {
        u32 node = dock_node_alloc(d, DOCK_NODE_SPLIT, window);
        if (node == INVALID_INDEX) return INVALID_INDEX;
        d->node_vertical[node] = (u8)a;
        d->node_ratio[node] = MIN(MAX((f32)b / 10000.0f, DOCK_RATIO_MIN), 1.0f - DOCK_RATIO_MIN);
        for (u32 i = 0; i < 2; ++i) {
            u32 child = dock_load_node(d, r, window, depth + 1);
            if (child == INVALID_INDEX) return INVALID_INDEX;
            d->node_child[node][i] = child;
            d->node_parent[child] = node;
        }
        return node;
    }
    if (dock_token_is(r, 0, "tabs") && r->token_count == 4 && dock_token_int(r, 1, 0, 255, &a) &&
        dock_token_int(r, 2, 0, DOCK_MAX_PANELS, &b) && dock_token_int(r, 3, 0, DOCK_MAX_PANELS, &c)) {
        u32 node = dock_node_alloc(d, DOCK_NODE_TABS, window);
        if (node == INVALID_INDEX) return INVALID_INDEX;
        d->node_flags[node] = (u8)(a & DOCK_NODE_DOCUMENTS);
        if (!dock_load_panels(d, r, (u32)c, node, window, 0, 0.0f, (u32)b)) return INVALID_INDEX;
        return node;
    }
    return INVALID_INDEX;
}

// Removes the groups left empty (a saved group whose panels are unknown now).
static void dock_prune(Dock* d) {
    b32 changed = 1;
    while (changed) {
        changed = 0;
        for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
            if (d->node_kind[n] == DOCK_NODE_TABS && d->node_first[n] == INVALID_INDEX && !dock_keeps_group(d, n)) {
                dock_node_remove(d, n);
                changed = 1;
            }
        }
    }
    for (u32 w = 1; w < DOCK_MAX_WINDOWS; ++w) {
        if (d->window_used[w]) dock_window_check(d, w);
    }
}

b32 dock_load(Dock* d, String text, const char* const* kind_names, u32 kind_count) {
    dock_init(d);
    DockReader r;
    memset(&r, 0, sizeof(r));
    r.text = text;
    r.names = kind_names;
    r.kind_count = kind_count;
    b32 ok = dock_read_line(&r) && dock_token_is(&r, 0, "jooballin-layout") && dock_token_is(&r, 1, "1");
    b32 ended = 0;
    u32 window = INVALID_INDEX;
    b32 tree_read = 0;
    while (ok && !ended && dock_read_line(&r)) {
        s64 v[5];
        if (dock_token_is(&r, 0, "end")) {
            ended = 1;
        } else if (dock_token_is(&r, 0, "window") && r.token_count == 6 &&
                   dock_token_int(&r, 1, 0, DOCK_MAX_WINDOWS - 1, &v[0]) &&
                   dock_token_int(&r, 2, -1000000, 1000000, &v[1]) && dock_token_int(&r, 3, -1000000, 1000000, &v[2]) &&
                   dock_token_int(&r, 4, 0, 1000000, &v[3]) && dock_token_int(&r, 5, 0, 1000000, &v[4])) {
            window = (u32)v[0];
            if (window != 0 && d->window_used[window]) {
                ok = 0;
                break;
            }
            if (window == 0 && tree_read) {
                ok = 0;
                break;
            }
            d->window_used[window] = 1;
            d->window_x[window] = (s32)v[1];
            d->window_y[window] = (s32)v[2];
            d->window_w[window] = (s32)v[3];
            d->window_h[window] = (s32)v[4];
            if (window == 0) tree_read = 1;
            // The tree follows: "empty" or its nodes.
            u32 mark = r.position;
            if (dock_read_line(&r) && dock_token_is(&r, 0, "empty") && r.token_count == 1) continue;
            r.position = mark;
            u32 root = dock_load_node(d, &r, window, 0);
            if (root == INVALID_INDEX) {
                ok = 0;
                break;
            }
            d->window_root[window] = root;
        } else if (dock_token_is(&r, 0, "hidden") && window != INVALID_INDEX && r.token_count == 4 &&
                   dock_token_int(&r, 1, 0, 3, &v[0]) && dock_token_int(&r, 2, 0, 10000, &v[1]) &&
                   dock_token_int(&r, 3, 0, DOCK_MAX_PANELS, &v[2])) {
            f32 size = MIN(MAX((f32)v[1] / 10000.0f, 0.1f), 0.9f);
            if (!dock_load_panels(d, &r, (u32)v[2], INVALID_INDEX, window, (u32)v[0], size, 0)) ok = 0;
        } else {
            ok = 0;
        }
    }
    if (!ok || !ended) {
        dock_init(d);
        return 0;
    }
    d->window_used[0] = 1;
    dock_prune(d);
    ++d->version;
    return dock_validate(d) ? 1 : (dock_init(d), 0);
}

// ---------------------------------------------------------------------------
// Invariants.

static b32 dock_validate_node(const Dock* d, u32 node, u32 parent, u32 window, u32 depth, u32* seen) {
    if (node >= DOCK_MAX_NODES || depth > DOCK_MAX_NODES) return 0;
    if (d->node_kind[node] == DOCK_NODE_FREE || d->node_parent[node] != parent || d->node_window[node] != window) {
        return 0;
    }
    ++*seen;
    if (d->node_kind[node] == DOCK_NODE_SPLIT) {
        return dock_validate_node(d, d->node_child[node][0], node, window, depth + 1, seen) &&
               dock_validate_node(d, d->node_child[node][1], node, window, depth + 1, seen);
    }
    u32 count = 0;
    b32 active_found = 0;
    for (u32 p = d->node_first[node]; p != INVALID_INDEX; p = d->panel_next[p]) {
        if (!dock_panel_used(d, p) || d->panel_node[p] != node || ++count > DOCK_MAX_PANELS) return 0;
        if (p == d->node_active[node]) active_found = 1;
    }
    if (count == 0) return dock_keeps_group(d, node) && d->node_active[node] == INVALID_INDEX;
    return active_found;
}

b32 dock_validate(const Dock* d) {
    u32 seen = 0;
    if (!d->window_used[0]) return 0;
    for (u32 w = 0; w < DOCK_MAX_WINDOWS; ++w) {
        if (!d->window_used[w]) {
            if (d->window_root[w] != INVALID_INDEX) return 0;
            continue;
        }
        if (d->window_root[w] != INVALID_INDEX &&
            !dock_validate_node(d, d->window_root[w], INVALID_INDEX, w, 0, &seen)) {
            return 0;
        }
        b32 empty = d->window_root[w] == INVALID_INDEX;
        for (u32 s = 0; s < 4; ++s) {
            u32 count = 0;
            for (u32 p = d->window_hidden[w][s]; p != INVALID_INDEX; p = d->panel_next[p]) {
                if (!dock_panel_used(d, p) || d->panel_node[p] != INVALID_INDEX || d->panel_hidden[p] != s + 1 ||
                    d->panel_window[p] != w || ++count > DOCK_MAX_PANELS) {
                    return 0;
                }
                empty = 0;
            }
        }
        if (w != 0 && empty) return 0;
    }
    if (seen != d->node_count) return 0;
    u32 free_count = 0;
    for (u32 n = d->node_free; n != INVALID_INDEX; n = d->node_parent[n]) {
        if (n >= DOCK_MAX_NODES || d->node_kind[n] != DOCK_NODE_FREE || ++free_count > DOCK_MAX_NODES) return 0;
    }
    if (free_count + d->node_count != DOCK_MAX_NODES) return 0;
    for (u32 p = 0; p < d->panel_count; ++p) {
        if (!(d->panel_flags[p] & DOCK_PANEL_USED)) continue;
        u32 node = d->panel_node[p];
        if (node != INVALID_INDEX && (node >= DOCK_MAX_NODES || d->node_kind[node] != DOCK_NODE_TABS)) return 0;
        if (node != INVALID_INDEX && d->panel_hidden[p]) return 0;
    }
    if (d->flyout != INVALID_INDEX && (!dock_panel_used(d, d->flyout) || !d->panel_hidden[d->flyout])) return 0;
    if (d->history_count > DOCK_HISTORY || (d->history_count && d->history_position >= d->history_count)) return 0;
    for (u32 i = 0; i < d->history_count; ++i) {
        if (!dock_is_document(d, d->history[i]) || (i && d->history[i - 1] == d->history[i])) return 0;
    }
    if (d->recent_count > DOCK_MAX_PANELS || (d->recent_cycling && d->recent_cycle >= d->recent_count)) return 0;
    for (u32 i = 0; i < d->recent_count; ++i) {
        if (!dock_is_document(d, d->recent[i])) return 0;
        for (u32 j = 0; j < i; ++j) {
            if (d->recent[j] == d->recent[i]) return 0;
        }
    }
    return 1;
}
