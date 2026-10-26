// ui_widgets.cpp - images, scroll bars, splitters, tab bars and tree views.
//
// Widgets that show many items (the tree view) register one hit rectangle
// for the whole widget and work out the item under the mouse themselves, so
// a frame costs the same for ten rows or a million; only visible rows are
// asked for and drawn.
#include "ui.h"

#include <math.h>

static f32 ui_widget_round(f32 v) {
    return floorf(v + 0.5f);
}

static f32 ui_clamp(f32 v, f32 lo, f32 hi) {
    if (v > hi) v = hi;
    if (v < lo) v = lo;
    return v;
}

// A second id derived from a widget's id, for its parts.
static UiId ui_part_id(UiId id, u64 part) {
    u64 h = (id ^ (part * 0x9E3779B97F4A7C15ull)) * 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
    return h ? h : 1;
}

void ui_image(Ui* ui, UiRect r, DrawImage image, u32 tint) {
    if (image.width == 0 || image.height == 0) return;
    f32 x = ui_widget_round(r.x0 + (ui_width(r) - (f32)image.width) * 0.5f);
    f32 y = ui_widget_round(r.y0 + (ui_height(r) - (f32)image.height) * 0.5f);
    draw_image(&ui->layers[ui->layer], x, y, x + (f32)image.width, y + (f32)image.height, image, tint);
}

b32 ui_mouse_over(Ui* ui, UiRect r) {
    UiViewport* vp = ui->vp;
    const UiInput* input = &vp->input;
    if (!input->mouse_inside || !ui_contains(r, input->mouse_x, input->mouse_y)) return 0;
    if (vp->hot_layer > ui->layer) return 0;
    if ((vp->hot_flags & UI_HIT_BLOCK) || (vp->modal && !ui->in_modal)) return 0;
    if (ui->active && ui->active_viewport == vp) return 0;
    return 1;
}

b32 ui_wheel_scroll(Ui* ui, UiRect r, f32 step, f32 max_offset, f32* offset) {
    UiInput* input = &ui->vp->input;
    if (input->wheel == 0.0f || (input->modifiers & UI_MOD_CTRL) || !ui_mouse_over(ui, r)) return 0;
    f32 before = *offset;
    *offset = ui_clamp(*offset - input->wheel * step, 0.0f, MAX(max_offset, 0.0f));
    input->wheel = 0.0f;
    if (*offset != before) ui->vp->needs_frame = 1;
    return *offset != before;
}

// ---------------------------------------------------------------------------
// Scroll bars.

b32 ui_scrollbar(Ui* ui, UiId id, UiRect r, b32 horizontal, f32 content, f32 view, f32* offset) {
    const UiColors* c = &ui->colors;
    f32 max_offset = MAX(content - view, 0.0f);
    f32 before = *offset;
    *offset = ui_clamp(*offset, 0.0f, max_offset);
    if (max_offset <= 0.0f || view <= 0.0f) return *offset != before;

    f32 start = horizontal ? r.x0 : r.y0;
    f32 length = horizontal ? ui_width(r) : ui_height(r);
    f32 thumb_length = MIN(MAX(length * view / content, 20.0f * ui->m.scale), length);
    f32 travel = length - thumb_length;
    f32 thumb_start = start + (travel > 0.0f ? travel * (*offset / max_offset) : 0.0f);
    UiRect thumb = horizontal ? ui_rect(thumb_start, r.y0, thumb_start + thumb_length, r.y1)
                              : ui_rect(r.x0, thumb_start, r.x1, thumb_start + thumb_length);

    UiInput* input = &ui->vp->input;
    f32 mouse = horizontal ? input->mouse_x : input->mouse_y;
    UiId thumb_id = ui_part_id(id, 1);
    UiResponse track = ui_interact(ui, id, r, 0);
    UiResponse grip = ui_interact(ui, thumb_id, thumb, 0);
    UiState* state = ui_state(ui, thumb_id, 0);
    if (grip.pressed && state) state->f[0] = mouse - thumb_start;
    if (grip.held && state && travel > 0.0f) {
        f32 position = ui_clamp(mouse - start - state->f[0], 0.0f, travel);
        *offset = position / travel * max_offset;
    }
    if (track.pressed) {
        // Page towards the mouse.
        f32 page = MAX(view - 20.0f * ui->m.scale, view * 0.5f);
        *offset = ui_clamp(*offset + (mouse < thumb_start ? -page : page), 0.0f, max_offset);
    }

    ui_fill(ui, r, c->scrollbar);
    f32 inset = ui_widget_round(3.0f * ui->m.scale);
    UiRect body = horizontal ? ui_rect(thumb.x0, thumb.y0 + inset, thumb.x1, thumb.y1 - inset)
                             : ui_rect(thumb.x0 + inset, thumb.y0, thumb.x1 - inset, thumb.y1);
    // Draw where the thumb is now, so dragging shows no lag.
    f32 moved = travel > 0.0f ? start + travel * (*offset / max_offset) - thumb_start : 0.0f;
    if (horizontal) {
        body.x0 += moved;
        body.x1 += moved;
    } else {
        body.y0 += moved;
        body.y1 += moved;
    }
    ui_fill(ui, ui_snap(body), grip.hovered || grip.held ? c->thumb_hover : c->thumb);
    if (*offset != before) ui->vp->needs_frame = 1;
    return *offset != before;
}

// ---------------------------------------------------------------------------
// Splitters.

b32 ui_splitter(Ui* ui, UiId id, UiRect r, b32 vertical, f32* position, f32 min, f32 max) {
    UiResponse resp = ui_interact(ui, id, r, 0);
    UiState* state = ui_state(ui, id, 0);
    f32 before = *position;
    if (resp.pressed && state) state->f[0] = *position;
    if (resp.held && state) {
        const UiInput* input = &ui->vp->input;
        f32 delta = vertical ? input->mouse_x - ui->press_x : input->mouse_y - ui->press_y;
        *position = state->f[0] + delta;
    }
    if (max < min) max = min;
    *position = ui_widget_round(ui_clamp(*position, min, max));
    if (resp.hovered || resp.held) ui->vp->cursor = vertical ? UI_CURSOR_SIZE_WE : UI_CURSOR_SIZE_NS;
    ui_fill(ui, r, ui->colors.background);
    if (*position != before) ui->vp->needs_frame = 1;
    return *position != before;
}

// ---------------------------------------------------------------------------
// Tab bars.

UiTabResult ui_tab_bar(Ui* ui, UiId id, UiRect r, const UiTab* tabs, u32 count, s32 active, b32 focused) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiTabResult result;
    result.clicked = -1;
    result.closed = -1;
    ui_fill(ui, r, c->tab_bar);
    // The line under the tabs takes the active tab's color.
    f32 line = MAX(ui_widget_round(2.0f * m->scale), 1.0f);
    UiRect strip = ui_cut_bottom(&r, line);
    u32 active_color = focused ? c->tab_active : c->tab_active_inactive;
    if (active >= 0) ui_fill(ui, strip, active_color);
    if (count == 0) return result;

    f32 pad = m->padding;
    f32 close_w = ui_height(r);
    f32 icon_w = m->icon_size + ui_widget_round(4.0f * m->scale);
    f32 max_w = ui_widget_round(260.0f * m->scale);
    f32 min_w = ui_widget_round(64.0f * m->scale);
    // Natural widths, then shrink every tab alike when they do not fit.
    f32 total = 0.0f;
    for (u32 i = 0; i < count; ++i) {
        f32 w = pad + ui_text_width(ui, UI_FONT_UI, tabs[i].label) + close_w;
        if (tabs[i].icon.width) w += icon_w;
        if (tabs[i].flags & UI_TAB_DIRTY) w += ui_text_width(ui, UI_FONT_UI, STR("*"));
        total += MIN(w, max_w);
    }
    f32 shrink = total > ui_width(r) ? ui_width(r) / total : 1.0f;

    UiInput* input = &ui->vp->input;
    ui_set_clip(ui, r);
    f32 x = r.x0;
    for (u32 i = 0; i < count && x < r.x1; ++i) {
        const UiTab* tab = &tabs[i];
        f32 w = pad + ui_text_width(ui, UI_FONT_UI, tab->label) + close_w;
        if (tab->icon.width) w += icon_w;
        if (tab->flags & UI_TAB_DIRTY) w += ui_text_width(ui, UI_FONT_UI, STR("*"));
        w = ui_widget_round(MAX(MIN(w, max_w) * shrink, min_w));
        UiRect t = ui_rect(x, r.y0, x + w, r.y1);
        x += w;
        UiId tab_id = ui_part_id(id, 2 + (u64)i * 2);
        UiId close_id = ui_part_id(id, 3 + (u64)i * 2);
        UiResponse resp = ui_interact(ui, tab_id, t, 0);
        UiRect close = ui_rect(t.x1 - close_w, t.y0, t.x1, t.y1);
        b32 show_close = (s32)i == active || resp.hovered || ui->vp->hot == close_id;
        UiResponse close_resp;
        memset(&close_resp, 0, sizeof(close_resp));
        if (show_close) close_resp = ui_interact(ui, close_id, ui_shrink(close, ui_widget_round(3.0f * m->scale)), 0);
        if (close_resp.clicked) result.closed = (s32)i;
        else if (resp.pressed) result.clicked = (s32)i;
        if ((resp.hovered || close_resp.hovered) && (input->buttons_released & (1 << UI_BUTTON_MIDDLE))) {
            result.closed = (s32)i;
        }

        b32 is_active = (s32)i == active;
        u32 fill = is_active ? active_color : (resp.hovered || close_resp.hovered ? c->hover : c->tab_bar);
        u32 text = is_active && focused ? c->accent_text : c->tab_text;
        ui_fill(ui, t, fill);
        UiRect body = t;
        ui_cut_left(&body, pad);
        ui_cut_right(&body, close_w);
        if (tab->icon.width) ui_image(ui, ui_cut_left(&body, icon_w), tab->icon, DRAW_RGB(255, 255, 255));
        ui_set_clip(ui, ui_intersect(body, r));
        f32 end = ui_text(ui, UI_FONT_UI, body, tab->label, text, UI_ALIGN_LEFT);
        if (tab->flags & UI_TAB_DIRTY) {
            ui_text(ui, UI_FONT_UI, ui_rect(end, body.y0, body.x1, body.y1), STR("*"), text, UI_ALIGN_LEFT);
        }
        ui_set_clip(ui, r);
        if (show_close) {
            UiRect button = ui_shrink(close, ui_widget_round(3.0f * m->scale));
            if (close_resp.hovered) ui_fill(ui, button, is_active ? c->hover : c->pressed);
            ui_icon(ui, close, UI_ICON_CLOSE, close_resp.hovered && !is_active ? c->accent_text : text);
        }
    }
    ui_reset_clip(ui);
    if (result.clicked >= 0 || result.closed >= 0) ui->vp->needs_frame = 1;
    return result;
}

// ---------------------------------------------------------------------------
// Tree views.

void ui_tree_view_init(UiTreeView* view) {
    view->scroll = 0.0f;
    view->selected = INVALID_INDEX;
    view->reveal = INVALID_INDEX;
}

static void ui_tree_reveal(UiTreeView* view, u32 row, f32 row_h, f32 view_h) {
    f32 top = (f32)row * row_h;
    if (top < view->scroll) view->scroll = top;
    else if (top + row_h > view->scroll + view_h) view->scroll = top + row_h - view_h;
}

static void ui_tree_result_init(UiTreeResult* out) {
    memset(out, 0, sizeof(*out));
    out->selected = INVALID_INDEX;
    out->toggled = INVALID_INDEX;
    out->activated = INVALID_INDEX;
    out->context = INVALID_INDEX;
}

// The keys of a focused tree; returns 1 when the selection moved.
static b32 ui_tree_keys(Ui* ui, UiTreeView* view, u32 row_count, UiTreeRowFn row_fn, void* user, f32 page_rows,
                        UiRect area, UiTreeResult* out) {
    UiInput* input = &ui->vp->input;
    if (!ui_next_key(ui)) return 0;
    b32 moved = 0;
    for (u32 k = 0; k < input->key_count; ++k) {
        UiKeyEvent* e = &input->keys[k];
        if (e->consumed || e->modifiers != 0) continue;
        u32 sel = view->selected;
        u32 page = (u32)MAX(page_rows, 1.0f);
        b32 handled = 1;
        UiTreeRow row;
        switch (e->key) {
        case UI_KEY_DOWN:
            sel = sel == INVALID_INDEX ? 0 : MIN(sel + 1, row_count - 1);
            break;
        case UI_KEY_UP:
            sel = sel == INVALID_INDEX ? 0 : (sel > 0 ? sel - 1 : 0);
            break;
        case UI_KEY_PAGE_DOWN:
            sel = sel == INVALID_INDEX ? 0 : MIN(sel + page, row_count - 1);
            break;
        case UI_KEY_PAGE_UP:
            sel = sel == INVALID_INDEX || sel < page ? 0 : sel - page;
            break;
        case UI_KEY_HOME: sel = 0; break;
        case UI_KEY_END: sel = row_count - 1; break;
        case UI_KEY_RIGHT:
            if (sel == INVALID_INDEX) break;
            row_fn(user, sel, &row);
            if ((row.flags & UI_TREE_HAS_CHILDREN) && !(row.flags & UI_TREE_EXPANDED)) {
                out->toggled = sel;
            } else if ((row.flags & UI_TREE_EXPANDED) && sel + 1 < row_count) {
                sel = sel + 1;
            }
            break;
        case UI_KEY_LEFT: {
            if (sel == INVALID_INDEX) break;
            row_fn(user, sel, &row);
            if (row.flags & UI_TREE_EXPANDED) {
                out->toggled = sel;
                break;
            }
            // The parent is the nearest row above with a smaller depth.
            u32 depth = row.depth;
            for (u32 i = sel; i-- > 0;) {
                row_fn(user, i, &row);
                if (row.depth < depth) {
                    sel = i;
                    break;
                }
            }
            break;
        }
        case UI_KEY_ENTER:
            if (sel != INVALID_INDEX) out->activated = sel;
            break;
        case UI_KEY_MENU:
            if (sel != INVALID_INDEX) {
                out->context = sel;
                out->context_keyboard = 1;
                f32 row_h = ui->m.row_height;
                out->context_x = area.x0 + ui->m.padding * 2.0f;
                out->context_y = ui_clamp(area.y0 + (f32)(sel + 1) * row_h - view->scroll, area.y0, area.y1);
            }
            break;
        default: handled = 0; break;
        }
        if (!handled) continue;
        e->consumed = 1;
        if (sel != view->selected && sel < row_count) {
            view->selected = sel;
            out->selected = sel;
            moved = 1;
        }
        // The rows change after a toggle; the remaining keys wait for them.
        if (out->toggled != INVALID_INDEX || out->activated != INVALID_INDEX || out->context != INVALID_INDEX) {
            ui_defer_keys(ui);
            break;
        }
    }
    return moved;
}

void ui_tree_view(Ui* ui, UiId id, UiRect r, UiTreeView* view, u32 row_count, UiTreeRowFn row_fn, void* user,
                  UiTreeResult* out) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    ui_tree_result_init(out);
    if (view->selected != INVALID_INDEX && view->selected >= row_count) {
        view->selected = row_count ? row_count - 1 : INVALID_INDEX;
    }

    f32 row_h = m->row_height;
    f32 content = (f32)row_count * row_h;
    UiRect area = r;
    UiRect bar = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    if (content > ui_height(r)) bar = ui_cut_right(&area, m->scrollbar_width);
    f32 view_h = ui_height(area);
    f32 page_rows = floorf(view_h / row_h);
    b32 focused = ui_has_focus(ui, id);

    // Mouse: one hit rectangle for every row.
    UiResponse resp = ui_interact(ui, id, area, 0);
    if (resp.pressed || resp.right_clicked) ui_set_focus(ui, id);
    u32 hover_row = INVALID_INDEX;
    if (resp.hovered && input->mouse_y >= area.y0) {
        f32 y = input->mouse_y - area.y0 + view->scroll;
        u32 row = (u32)(y / row_h);
        if (row < row_count) hover_row = row;
    }
    if (hover_row != INVALID_INDEX && (resp.pressed || resp.right_clicked)) {
        UiTreeRow row;
        row_fn(user, hover_row, &row);
        f32 chevron_x = area.x0 + m->padding * 0.5f + (f32)row.depth * m->indent;
        b32 on_chevron = input->mouse_x >= chevron_x && input->mouse_x < chevron_x + m->indent;
        if (hover_row != view->selected) {
            view->selected = hover_row;
            out->selected = hover_row;
        }
        if (resp.pressed && (row.flags & UI_TREE_HAS_CHILDREN) && (on_chevron || resp.double_clicked)) {
            out->toggled = hover_row;
        } else if (resp.pressed && resp.double_clicked) {
            out->activated = hover_row;
        }
        if (resp.right_clicked) {
            out->context = hover_row;
            out->context_x = input->mouse_x;
            out->context_y = input->mouse_y;
        }
    }
    if (focused && row_count) {
        if (ui_tree_keys(ui, view, row_count, row_fn, user, page_rows, area, out)) {
            ui_tree_reveal(view, view->selected, row_h, view_h);
        }
    }
    if (view->reveal != INVALID_INDEX) {
        if (view->reveal < row_count) ui_tree_reveal(view, view->reveal, row_h, view_h);
        view->reveal = INVALID_INDEX;
    }
    ui_wheel_scroll(ui, r, 3.0f * row_h, content - view_h, &view->scroll);
    if (bar.x1 > bar.x0) ui_scrollbar(ui, ui_part_id(id, 1), bar, 0, content, view_h, &view->scroll);
    view->scroll = ui_clamp(view->scroll, 0.0f, MAX(content - view_h, 0.0f));
    // Rows sit on whole pixels.
    f32 scroll = floorf(view->scroll);

    ui_set_clip(ui, area);
    u32 first = (u32)(scroll / row_h);
    f32 text_gap = ui_widget_round(4.0f * m->scale);
    for (u32 i = first; i < row_count; ++i) {
        f32 top = area.y0 + (f32)i * row_h - scroll;
        if (top >= area.y1) break;
        UiRect line = ui_rect(area.x0, top, area.x1, top + row_h);
        UiTreeRow row;
        row_fn(user, i, &row);
        if (i == view->selected) ui_fill(ui, line, focused ? c->selection : c->selection_inactive);
        else if (i == hover_row) ui_fill(ui, line, c->hover);
        f32 x = area.x0 + m->padding * 0.5f + (f32)row.depth * m->indent;
        UiRect chevron = ui_rect(x, top, x + m->indent, top + row_h);
        if (row.flags & UI_TREE_HAS_CHILDREN) {
            ui_icon(ui, chevron, (row.flags & UI_TREE_EXPANDED) ? UI_ICON_CHEVRON_DOWN : UI_ICON_CHEVRON_RIGHT,
                    c->text_dim);
        }
        x = chevron.x1;
        if (row.icon.width) {
            UiRect icon = ui_rect(x, top, x + m->icon_size, top + row_h);
            ui_image(ui, icon, row.icon, DRAW_RGB(255, 255, 255));
            x = icon.x1;
        }
        UiRect label = ui_rect(x + text_gap, top, area.x1, top + row_h);
        ui_text(ui, UI_FONT_UI, label, row.label, (row.flags & UI_TREE_DIM) ? c->text_dim : c->text, UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);
    if (out->selected != INVALID_INDEX || out->toggled != INVALID_INDEX) ui->vp->needs_frame = 1;
}
