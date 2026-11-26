// ui_dock.cpp - drawing and rearranging the docking layout.
#include "ui/ui_dock.h"

#include <math.h>
#include <string.h>

// Id spaces under the dock's id.
#define UI_DOCK_ID_SPLIT 0x10000u
#define UI_DOCK_ID_TABS 0x20000u
#define UI_DOCK_ID_PIN 0x30000u
#define UI_DOCK_ID_STRIP 0x40000u
#define UI_DOCK_ID_FLYOUT 0x50000u

static f32 ui_dock_round(f32 v) {
    return floorf(v + 0.5f);
}

void ui_dock_init(UiDock* ud, Dock* dock, UiDockPanelFn panel_fn, void* user) {
    memset(ud, 0, sizeof(*ud));
    ud->dock = dock;
    ud->panel_fn = panel_fn;
    ud->user = user;
    ud->drag_panel = INVALID_INDEX;
    ud->drag_window = INVALID_INDEX;
}

void ui_dock_result_init(UiDockResult* out) {
    memset(out, 0, sizeof(*out));
    out->activated = INVALID_INDEX;
    out->closed = INVALID_INDEX;
    out->context = INVALID_INDEX;
    out->float_panel = INVALID_INDEX;
}

static void ui_dock_describe(const UiDock* ud, u32 panel, UiDockPanel* out) {
    memset(out, 0, sizeof(*out));
    if (ud->panel_fn) ud->panel_fn(ud->user, panel, out);
}

static f32 ui_dock_min_size(const Ui* ui) {
    return ui_dock_round(60.0f * ui->m.scale);
}

void ui_dock_begin_drag(Ui* ui, UiDock* ud, u32 panel) {
    if (!dock_panel_used(ud->dock, panel)) return;
    ud->drag_panel = panel;
    ud->drag_window = INVALID_INDEX;
    ud->drag_inside = 0;
    memset(&ud->drop, 0, sizeof(ud->drop));
    ud->dock->flyout = INVALID_INDEX;
    // The mouse belongs to the drag now: nothing else reacts to it.
    ui->active = ui_id(ui, STR("##dock drag"));
    ui->active_viewport = ui->vp;
    ui->vp->needs_frame = 1;
}

void ui_dock_cancel_drag(Ui* ui, UiDock* ud) {
    ud->drag_panel = INVALID_INDEX;
    ud->drag_window = INVALID_INDEX;
    ud->drag_inside = 0;
    memset(&ud->drop, 0, sizeof(ud->drop));
    ui->active = 0;
    ui->active_viewport = 0;
    ui->vp->needs_frame = 1;
}

// ---------------------------------------------------------------------------
// Auto-hide strips.

static UiRect ui_dock_strip_label(Ui* ui, UiRect strip, u32 side, f32* cursor, String label, b32 has_icon) {
    f32 pad = ui->m.padding;
    f32 length = ui_text_width(ui, UI_FONT_UI, label) + 2.0f * pad;
    if (has_icon) length += ui->m.icon_size + ui_dock_round(4.0f * ui->m.scale);
    length = ui_dock_round(length);
    UiRect r = side == DOCK_LEFT || side == DOCK_RIGHT ? ui_rect(strip.x0, *cursor, strip.x1, *cursor + length)
                                                      : ui_rect(*cursor, strip.y0, *cursor + length, strip.y1);
    *cursor += length + ui_dock_round(2.0f * ui->m.scale);
    return r;
}

static void ui_dock_strips(Ui* ui, UiDock* ud, u32 window, UiRect* area, UiDockResult* out) {
    Dock* d = ud->dock;
    const UiColors* c = &ui->colors;
    f32 thickness = ui->m.tab_height;
    b32 any[4];
    for (u32 s = 0; s < 4; ++s) any[s] = d->window_hidden[window][s] != INVALID_INDEX;
    UiRect strips[4];
    // Left and right strips run the full height; top and bottom fit between.
    strips[DOCK_LEFT] = any[DOCK_LEFT] ? ui_cut_left(area, thickness) : ui_rect(0, 0, 0, 0);
    strips[DOCK_RIGHT] = any[DOCK_RIGHT] ? ui_cut_right(area, thickness) : ui_rect(0, 0, 0, 0);
    strips[DOCK_TOP] = any[DOCK_TOP] ? ui_cut_top(area, thickness) : ui_rect(0, 0, 0, 0);
    strips[DOCK_BOTTOM] = any[DOCK_BOTTOM] ? ui_cut_bottom(area, thickness) : ui_rect(0, 0, 0, 0);
    UiInput* input = &ui->vp->input;
    for (u32 s = 0; s < 4; ++s) {
        if (!any[s]) continue;
        UiRect strip = strips[s];
        ui_fill(ui, strip, c->tab_bar);
        b32 vertical = s == DOCK_LEFT || s == DOCK_RIGHT;
        f32 cursor = (vertical ? strip.y0 : strip.x0) + ui->m.padding;
        f32 line = MAX(ui_dock_round(2.0f * ui->m.scale), 1.0f);
        ui_set_clip(ui, strip);
        for (u32 p = d->window_hidden[window][s]; p != INVALID_INDEX; p = d->panel_next[p]) {
            UiDockPanel info;
            ui_dock_describe(ud, p, &info);
            UiRect r = ui_dock_strip_label(ui, strip, s, &cursor, info.label, info.icon.width != 0);
            UiResponse resp = ui_interact(ui, ui_id_int(ui, UI_DOCK_ID_STRIP + p), r, 0);
            b32 shown = d->flyout == p;
            if (resp.pressed) {
                if (shown) d->flyout = INVALID_INDEX;
                else dock_activate(d, p);
                out->activated = p;
                ui->vp->needs_frame = 1;
                shown = d->flyout == p;
            }
            if (resp.hovered && (input->buttons_released & (1 << UI_BUTTON_MIDDLE))) out->closed = p;
            if (resp.right_clicked) {
                out->context = p;
                out->context_x = input->mouse_x;
                out->context_y = input->mouse_y;
            }
            if (resp.hovered) ui_fill(ui, r, c->hover);
            // A bar along the inner edge marks each label; the shown one in the accent.
            UiRect mark = s == DOCK_LEFT ? ui_rect(r.x1 - line, r.y0, r.x1, r.y1)
                        : s == DOCK_RIGHT ? ui_rect(r.x0, r.y0, r.x0 + line, r.y1)
                        : s == DOCK_TOP ? ui_rect(r.x0, r.y1 - line, r.x1, r.y1)
                                        : ui_rect(r.x0, r.y0, r.x1, r.y0 + line);
            ui_fill(ui, mark, shown ? c->accent : c->border);
            UiRect body = vertical ? ui_rect(r.x0, r.y0 + ui->m.padding, r.x1, r.y1)
                                   : ui_rect(r.x0 + ui->m.padding, r.y0, r.x1, r.y1);
            if (info.icon.width) {
                f32 icon = ui->m.icon_size + ui_dock_round(4.0f * ui->m.scale);
                UiRect box = vertical ? ui_cut_top(&body, icon) : ui_cut_left(&body, icon);
                ui_image(ui, box, info.icon, DRAW_RGB(255, 255, 255));
            }
            u32 color = shown ? c->text : c->tab_text;
            if (vertical) ui_text_vertical(ui, UI_FONT_UI, body, info.label, color);
            else ui_text(ui, UI_FONT_UI, body, info.label, color, UI_ALIGN_LEFT);
        }
        ui_reset_clip(ui);
    }
}

// ---------------------------------------------------------------------------
// Groups and splitters.

static void ui_dock_group(Ui* ui, UiDock* ud, u32 node, UiDockResult* out) {
    Dock* d = ud->dock;
    const UiMetrics* m = &ui->m;
    UiRect r = d->node_rect[node];
    UiRect bar = ui_rect(r.x0, r.y0, r.x1, MIN(r.y0 + m->tab_height, r.y1));
    b32 tools = !dock_group_has_documents(d, node);
    if (tools && ui_width(bar) > 2.0f * m->tab_height) {
        // Auto Hide.
        UiRect pin = ui_cut_right(&bar, m->tab_height);
        UiResponse resp = ui_interact(ui, ui_id_int(ui, UI_DOCK_ID_PIN + node), pin, 0);
        ui_fill(ui, pin, resp.hovered ? ui->colors.hover : ui->colors.tab_bar);
        ui_icon(ui, pin, UI_ICON_PIN, ui->colors.tab_text);
        if (resp.clicked) {
            dock_auto_hide(d, node);
            out->changed = 1;
            ui->vp->needs_frame = 1;
            return;
        }
    }
    ArenaMark mark = arena_mark(ui->scratch);
    u32 count = dock_tab_count(d, node);
    u32* panels = ARENA_PUSH_ARRAY(ui->scratch, u32, count + 1);
    UiTab* tabs = ARENA_PUSH_ARRAY(ui->scratch, UiTab, count + 1);
    if (!panels || !tabs) {
        arena_restore(mark);
        return;
    }
    count = dock_tabs(d, node, panels, count);
    s32 active = -1;
    for (u32 i = 0; i < count; ++i) {
        UiDockPanel info;
        ui_dock_describe(ud, panels[i], &info);
        tabs[i].label = info.label;
        tabs[i].icon = info.icon;
        tabs[i].flags = info.flags;
        tabs[i].key = panels[i];
        tabs[i].tooltip = info.tooltip;
        if (panels[i] == d->node_active[node]) active = (s32)i;
    }
    b32 focused = dock_panel_used(d, d->active_panel) && d->panel_node[d->active_panel] == node;
    UiTabResult tab = ui_tab_bar(ui, ui_id_int(ui, UI_DOCK_ID_TABS + node), bar, tabs, count, active, focused);
    UiInput* input = &ui->vp->input;
    if (tab.closed >= 0) {
        out->closed = panels[tab.closed];
    } else if (tab.dragged >= 0) {
        ui_dock_begin_drag(ui, ud, panels[tab.dragged]);
    } else if (tab.moved >= 0) {
        dock_place(d, panels[tab.moved], node, DOCK_CENTER, (u32)tab.moved_to, 0.0f);
        out->changed = 1;
    } else if (tab.clicked >= 0) {
        dock_activate(d, panels[tab.clicked]);
        out->activated = panels[tab.clicked];
    }
    if (tab.context >= 0) {
        out->context = panels[tab.context];
        out->context_x = input->mouse_x;
        out->context_y = input->mouse_y;
    }
    arena_restore(mark);
}

static void ui_dock_splitter(Ui* ui, UiDock* ud, u32 node, UiDockResult* out) {
    Dock* d = ud->dock;
    UiRect r = d->node_rect[node];
    UiRect gap = dock_split_gap(d, node);
    b32 vertical = d->node_vertical[node];
    f32 thickness = ui->m.splitter;
    f32 start = vertical ? r.y0 : r.x0;
    f32 length = vertical ? ui_height(r) : ui_width(r);
    f32 avail = length - thickness;
    if (avail <= 0.0f) return;
    f32 min_size = MIN(ui_dock_min_size(ui), avail * 0.5f);
    f32 position = vertical ? gap.y0 : gap.x0;
    if (ui_splitter(ui, ui_id_int(ui, UI_DOCK_ID_SPLIT + node), gap, !vertical, &position, start + min_size,
                    start + avail - min_size)) {
        d->node_ratio[node] = MIN(MAX((position - start) / avail, DOCK_RATIO_MIN), 1.0f - DOCK_RATIO_MIN);
        ++d->version;
        out->changed = 1;
    }
}

void ui_dock(Ui* ui, UiDock* ud, u32 window, UiRect area, UiDockResult* out) {
    Dock* d = ud->dock;
    if (window >= DOCK_MAX_WINDOWS) return;
    ui_push_id(ui, ui_id_int(ui, 0xD0C0000u + window));
    ui_dock_strips(ui, ud, window, &area, out);
    dock_layout(d, window, area, ui->m.splitter, ui_dock_min_size(ui));
    if (d->window_root[window] == INVALID_INDEX) ui_fill(ui, area, ui->colors.background);
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_window[n] != window) continue;
        if (d->node_kind[n] == DOCK_NODE_SPLIT) ui_dock_splitter(ui, ud, n, out);
        else if (d->node_kind[n] == DOCK_NODE_TABS) ui_dock_group(ui, ud, n, out);
    }
    ui_pop_id(ui);
}

UiRect ui_dock_content(Ui* ui, const UiDock* ud, u32 node) {
    UiRect r = ud->dock->node_rect[node];
    r.y0 = MIN(r.y0 + ui->m.tab_height, r.y1);
    return r;
}

// ---------------------------------------------------------------------------
// The flyout.

static UiRect ui_dock_flyout_rect(const Dock* d, u32 panel) {
    u32 window = d->panel_window[panel];
    u32 side = d->panel_hidden[panel] - 1u;
    UiRect a = d->window_area[window];
    f32 size = d->panel_hidden_size[panel];
    f32 w = floorf(ui_width(a) * size + 0.5f);
    f32 h = floorf(ui_height(a) * size + 0.5f);
    switch (side) {
    case DOCK_LEFT: return ui_rect(a.x0, a.y0, a.x0 + w, a.y1);
    case DOCK_RIGHT: return ui_rect(a.x1 - w, a.y0, a.x1, a.y1);
    case DOCK_TOP: return ui_rect(a.x0, a.y0, a.x1, a.y0 + h);
    default: return ui_rect(a.x0, a.y1 - h, a.x1, a.y1);
    }
}

u32 ui_dock_flyout(Ui* ui, UiDock* ud, u32 window, UiRect* content, UiDockResult* out) {
    Dock* d = ud->dock;
    u32 panel = d->flyout;
    if (!dock_panel_used(d, panel) || !d->panel_hidden[panel] || d->panel_window[panel] != window) return INVALID_INDEX;
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiRect r = ui_dock_flyout_rect(d, panel);
    UiInput* input = &ui->vp->input;
    // A press anywhere else in the window's dock area slides it back in.
    UiRect area = d->window_area[window];
    if ((input->buttons_pressed & (1 << UI_BUTTON_LEFT)) && ui_contains(area, input->mouse_x, input->mouse_y) &&
        !ui_contains(r, input->mouse_x, input->mouse_y)) {
        d->flyout = INVALID_INDEX;
        ui->vp->needs_frame = 1;
        return INVALID_INDEX;
    }
    ui_push_id(ui, ui_id_int(ui, 0xD0C0000u + window));
    ui_register_hit(ui, ui_id_int(ui, UI_DOCK_ID_FLYOUT + panel), r, 0);
    ui_fill(ui, r, c->popup_border);
    UiRect inner = ui_shrink(r, m->border);
    ui_fill(ui, inner, c->panel);
    UiRect caption = ui_cut_top(&inner, m->tab_height);
    ui_fill(ui, caption, c->tab_bar);
    UiDockPanel info;
    ui_dock_describe(ud, panel, &info);
    UiRect hide = ui_cut_right(&caption, m->tab_height);
    UiRect pin = ui_cut_right(&caption, m->tab_height);
    UiResponse hide_resp = ui_interact(ui, ui_id_int(ui, UI_DOCK_ID_FLYOUT + DOCK_MAX_PANELS + panel), hide, 0);
    UiResponse pin_resp = ui_interact(ui, ui_id_int(ui, UI_DOCK_ID_FLYOUT + 2 * DOCK_MAX_PANELS + panel), pin, 0);
    if (hide_resp.hovered) ui_fill(ui, hide, c->hover);
    if (pin_resp.hovered) ui_fill(ui, pin, c->hover);
    ui_icon(ui, hide, UI_ICON_MINIMIZE, c->tab_text);
    ui_icon(ui, pin, UI_ICON_UNPIN, c->tab_text);
    ui_cut_left(&caption, m->padding);
    ui_text(ui, UI_FONT_UI, caption, info.label, c->text, UI_ALIGN_LEFT);
    ui_pop_id(ui);
    if (pin_resp.clicked) {
        dock_restore(d, panel);
        out->changed = 1;
        ui->vp->needs_frame = 1;
        return INVALID_INDEX;
    }
    if (hide_resp.clicked) {
        d->flyout = INVALID_INDEX;
        ui->vp->needs_frame = 1;
        return INVALID_INDEX;
    }
    *content = inner;
    return panel;
}

// ---------------------------------------------------------------------------
// Dragging.

#define UI_DOCK_GUIDES 10   // 5 for the group under the mouse, 4 window edges, 1 empty window

struct UiDockGuide {
    UiRect     rect;
    UiDockDrop drop;
};

static UiRect ui_dock_side_part(UiRect r, u32 side, f32 share) {
    f32 w = floorf(ui_width(r) * share + 0.5f);
    f32 h = floorf(ui_height(r) * share + 0.5f);
    switch (side) {
    case DOCK_LEFT: return ui_rect(r.x0, r.y0, r.x0 + w, r.y1);
    case DOCK_RIGHT: return ui_rect(r.x1 - w, r.y0, r.x1, r.y1);
    case DOCK_TOP: return ui_rect(r.x0, r.y0, r.x1, r.y0 + h);
    case DOCK_BOTTOM: return ui_rect(r.x0, r.y1 - h, r.x1, r.y1);
    default: return r;
    }
}

// The guides of window `window` with the mouse at (x, y); returns how many.
static u32 ui_dock_guides(Ui* ui, const UiDock* ud, u32 window, f32 x, f32 y, UiDockGuide* guides, u32* group_out) {
    const Dock* d = ud->dock;
    u32 count = 0;
    f32 g = ui_dock_round(32.0f * ui->m.scale);
    f32 gap = ui_dock_round(4.0f * ui->m.scale);
    u32 panel = ud->drag_panel;
    u32 own = d->panel_node[panel];
    b32 alone = own != INVALID_INDEX && dock_tab_count(d, own) == 1;
    // The group under the mouse: into it or beside it.
    u32 group = INVALID_INDEX;
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_kind[n] == DOCK_NODE_TABS && d->node_window[n] == window && ui_contains(d->node_rect[n], x, y)) {
            group = n;
        }
    }
    if (group != INVALID_INDEX && group == own && alone) group = INVALID_INDEX;
    *group_out = group;
    if (group != INVALID_INDEX) {
        UiRect r = d->node_rect[group];
        f32 cx = ui_dock_round((r.x0 + r.x1) * 0.5f);
        f32 cy = ui_dock_round((r.y0 + r.y1) * 0.5f);
        static const f32 offsets[5][2] = { { -1, 0 }, { 0, -1 }, { 1, 0 }, { 0, 1 }, { 0, 0 } };
        for (u32 side = 0; side <= DOCK_CENTER; ++side) {
            f32 ox = offsets[side][0] * (g + gap);
            f32 oy = offsets[side][1] * (g + gap);
            UiDockGuide* guide = &guides[count++];
            guide->rect = ui_rect(cx + ox - g * 0.5f, cy + oy - g * 0.5f, cx + ox + g * 0.5f, cy + oy + g * 0.5f);
            guide->drop.kind = UI_DOCK_DROP_GROUP;
            guide->drop.node = group;
            guide->drop.side = side;
            guide->drop.share = 0.5f;
            guide->drop.preview = ui_dock_side_part(r, side, 0.5f);
        }
    }
    // The window's edges (or its middle when it is empty).
    UiRect a = d->window_area[window];
    f32 cx = ui_dock_round((a.x0 + a.x1) * 0.5f);
    f32 cy = ui_dock_round((a.y0 + a.y1) * 0.5f);
    if (d->window_root[window] == INVALID_INDEX) {
        UiDockGuide* guide = &guides[count++];
        guide->rect = ui_rect(cx - g * 0.5f, cy - g * 0.5f, cx + g * 0.5f, cy + g * 0.5f);
        guide->drop.kind = UI_DOCK_DROP_EDGE;
        guide->drop.node = INVALID_INDEX;
        guide->drop.side = DOCK_LEFT;
        guide->drop.share = 1.0f;
        guide->drop.preview = a;
    } else {
        for (u32 side = 0; side < 4; ++side) {
            UiDockGuide* guide = &guides[count++];
            f32 gx = side == DOCK_LEFT ? a.x0 + gap : side == DOCK_RIGHT ? a.x1 - gap - g : cx - g * 0.5f;
            f32 gy = side == DOCK_TOP ? a.y0 + gap : side == DOCK_BOTTOM ? a.y1 - gap - g : cy - g * 0.5f;
            guide->rect = ui_rect(gx, gy, gx + g, gy + g);
            guide->drop.kind = UI_DOCK_DROP_EDGE;
            guide->drop.node = INVALID_INDEX;
            guide->drop.side = side;
            guide->drop.share = 0.25f;
            guide->drop.preview = ui_dock_side_part(a, side, 0.25f);
        }
    }
    return count;
}

// Where a release at (x, y) of window `window` puts the dragged panel.
static UiDockDrop ui_dock_find_drop(Ui* ui, const UiDock* ud, u32 window, f32 x, f32 y, const UiDockGuide* guides,
                                    u32 count, u32 group) {
    const Dock* d = ud->dock;
    UiDockDrop drop;
    memset(&drop, 0, sizeof(drop));
    for (u32 i = 0; i < count; ++i) {
        if (ui_contains(guides[i].rect, x, y)) return guides[i].drop;
    }
    // A tab bar takes the panel as a tab.
    if (group != INVALID_INDEX) {
        UiRect r = d->node_rect[group];
        if (y < r.y0 + ui->m.tab_height) {
            drop.kind = UI_DOCK_DROP_GROUP;
            drop.node = group;
            drop.side = DOCK_CENTER;
            drop.share = 0.5f;
            drop.preview = r;
        }
    }
    (void)window;
    return drop;
}

static void ui_dock_draw_guide(Ui* ui, const UiDockGuide* guide, b32 hot) {
    const UiColors* c = &ui->colors;
    f32 t = MAX(ui_dock_round(ui->m.scale), 1.0f);
    UiRect r = guide->rect;
    ui_fill(ui, r, hot ? c->accent : c->popup_border);
    ui_fill(ui, ui_shrink(r, t), c->popup);
    // The part of the box the panel would take, in the accent color.
    UiRect inner = ui_shrink(r, ui_dock_round(6.0f * ui->m.scale));
    u32 side = guide->drop.kind == UI_DOCK_DROP_EDGE && guide->drop.share >= 1.0f ? (u32)DOCK_CENTER : guide->drop.side;
    UiRect part = ui_dock_side_part(inner, side, 0.4f);
    ui_outline(ui, inner, t, c->accent);
    ui_fill(ui, part, c->accent);
}

void ui_dock_overlay(Ui* ui, UiDock* ud, u32 window, UiDockResult* out) {
    if (!ui_dock_dragging(ud)) return;
    Dock* d = ud->dock;
    if (!dock_panel_used(d, ud->drag_panel)) {
        ui_dock_cancel_drag(ui, ud);
        return;
    }
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    b32 source = ui->active_viewport == vp;
    if (source) {
        // The window holding the mouse tracks it.
        u32 target = window;
        f32 x = input->mouse_x;
        f32 y = input->mouse_y;
        b32 inside;
        if (ud->locate) {
            inside = ud->locate(ud->user, window, input->mouse_x, input->mouse_y, &target, &x, &y);
        } else {
            inside = x >= 0.0f && y >= 0.0f && x < vp->width && y < vp->height;
        }
        if (inside != ud->drag_inside || ud->drag_x != x || ud->drag_y != y || ud->drag_window != target) {
            vp->needs_frame = 1;
        }
        ud->drag_window = inside ? target : INVALID_INDEX;
        ud->drag_inside = inside;
        ud->drag_x = x;
        ud->drag_y = y;
    }
    if (ud->drag_window == window && ud->drag_inside) {
        UiDockGuide guides[UI_DOCK_GUIDES];
        u32 group = INVALID_INDEX;
        u32 count = ui_dock_guides(ui, ud, window, ud->drag_x, ud->drag_y, guides, &group);
        ud->drop = ui_dock_find_drop(ui, ud, window, ud->drag_x, ud->drag_y, guides, count, group);
        u32 previous = ui_set_layer(ui, UI_LAYER_OVERLAY);
        ui_reset_clip(ui);
        const UiColors* c = &ui->colors;
        if (ud->drop.kind != UI_DOCK_DROP_NONE) {
            u32 tint = (c->accent & 0x00FFFFFFu) | 0x50000000u;
            ui_fill(ui, ud->drop.preview, tint);
            ui_outline(ui, ud->drop.preview, MAX(ui_dock_round(2.0f * ui->m.scale), 1.0f), c->accent);
        }
        for (u32 i = 0; i < count; ++i) {
            b32 hot = ui_contains(guides[i].rect, ud->drag_x, ud->drag_y);
            ui_dock_draw_guide(ui, &guides[i], hot);
        }
        ui_set_layer(ui, previous);
    } else if (ud->drag_window == INVALID_INDEX) {
        memset(&ud->drop, 0, sizeof(ud->drop));
    }
    if (!source) return;
    if (ui_key(ui, UI_KEY_ESCAPE, 0)) {
        ui_dock_cancel_drag(ui, ud);
        return;
    }
    b32 released = (input->buttons_released & (1 << UI_BUTTON_LEFT)) != 0;
    if (!released && (input->buttons_down & (1 << UI_BUTTON_LEFT))) return;
    // The button went up: drop.
    u32 panel = ud->drag_panel;
    UiDockDrop drop = ud->drop;
    b32 placed = 0;
    if (ud->drag_window != INVALID_INDEX && drop.kind == UI_DOCK_DROP_GROUP) {
        placed = dock_place(d, panel, drop.node, drop.side, INVALID_INDEX, drop.share);
    } else if (ud->drag_window != INVALID_INDEX && drop.kind == UI_DOCK_DROP_EDGE) {
        placed = dock_place_edge(d, panel, ud->drag_window, drop.side, drop.share);
    } else if (released) {
        out->float_panel = panel;
        out->float_x = input->mouse_x;
        out->float_y = input->mouse_y;
    }
    if (placed) out->changed = 1;
    ui_dock_cancel_drag(ui, ud);
}
