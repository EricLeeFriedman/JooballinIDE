// ui_widgets.cpp - images, scroll bars, splitters, tab bars and tree views.
//
// Widgets that show many items (the tree view) register one hit rectangle
// for the whole widget and work out the item under the mouse themselves, so
// a frame costs the same for ten rows or a million; only visible rows are
// asked for and drawn.
#include "ui/ui.h"

#include <math.h>

static f32 ui_widget_round(f32 v) {
    return floorf(v + 0.5f);
}

static f32 ui_clamp(f32 v, f32 lo, f32 hi) {
    if (v > hi) v = hi;
    if (v < lo) v = lo;
    return v;
}

UiId ui_part_id(UiId id, u64 part) {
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
    result.moved = -1;
    result.moved_to = -1;
    result.dragged = -1;
    result.context = -1;
    ui_fill(ui, r, c->tab_bar);
    // The line under the tabs takes the active tab's color.
    f32 line = MAX(ui_widget_round(2.0f * m->scale), 1.0f);
    UiRect bar = r;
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
    ArenaMark mark = arena_mark(ui->scratch);
    f32* edges = ARENA_PUSH_ARRAY(ui->scratch, f32, count + 1);
    if (!edges) return result;
    f32 total = 0.0f;
    for (u32 i = 0; i < count; ++i) {
        f32 w = pad + ui_text_width(ui, UI_FONT_UI, tabs[i].label) + close_w;
        if (tabs[i].icon.width) w += icon_w;
        if (tabs[i].flags & UI_TAB_DIRTY) w += ui_text_width(ui, UI_FONT_UI, STR("*"));
        edges[i + 1] = MIN(w, max_w);
        total += edges[i + 1];
    }
    f32 shrink = total > ui_width(r) ? ui_width(r) / total : 1.0f;
    edges[0] = r.x0;
    for (u32 i = 0; i < count; ++i) edges[i + 1] = edges[i] + ui_widget_round(MAX(edges[i + 1] * shrink, min_w));

    UiInput* input = &ui->vp->input;
    f32 slack = ui_height(bar);
    ui_set_clip(ui, r);
    for (u32 i = 0; i < count && edges[i] < r.x1; ++i) {
        const UiTab* tab = &tabs[i];
        UiRect t = ui_rect(edges[i], r.y0, edges[i + 1], r.y1);
        UiId tab_id = ui_part_id(id, 2 + tab->key * 2);
        UiId close_id = ui_part_id(id, 3 + tab->key * 2);
        UiResponse resp = ui_interact(ui, tab_id, t, 0);
        UiRect close = ui_rect(t.x1 - close_w, t.y0, t.x1, t.y1);
        b32 show_close = (s32)i == active || resp.hovered || ui->vp->hot == close_id;
        UiResponse close_resp;
        memset(&close_resp, 0, sizeof(close_resp));
        if (show_close) close_resp = ui_interact(ui, close_id, ui_shrink(close, ui_widget_round(3.0f * m->scale)), 0);
        // The tooltip (a document's full path) covers the close button too, so
        // it stays up while the mouse crosses the tab.
        ui_tooltip(ui, tab_id, tab->tooltip);
        if (show_close) ui_tooltip(ui, close_id, tab->tooltip);
        if (close_resp.clicked) result.closed = (s32)i;
        else if (resp.pressed) result.clicked = (s32)i;
        if ((resp.hovered || close_resp.hovered) && (input->buttons_released & (1 << UI_BUTTON_MIDDLE))) {
            result.closed = (s32)i;
        }
        if (resp.right_clicked) result.context = (s32)i;
        if (resp.held && !resp.pressed) {
            f32 x = input->mouse_x;
            f32 y = input->mouse_y;
            if (y < bar.y0 - slack || y > bar.y1 + slack || x < bar.x0 - slack || x > bar.x1 + slack) {
                result.dragged = (s32)i;
            } else {
                // Past the middle of a neighbor: swap places with it.
                for (u32 j = 0; j < count; ++j) {
                    f32 mid = (edges[j] + edges[j + 1]) * 0.5f;
                    if ((j > i && x > mid && x < edges[j + 1]) || (j < i && x < mid && x >= edges[j])) {
                        result.moved = (s32)i;
                        result.moved_to = (s32)j;
                    }
                }
            }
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
    arena_restore(mark);
    if (result.clicked >= 0 || result.closed >= 0 || result.moved >= 0 || result.dragged >= 0) ui->vp->needs_frame = 1;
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

// ---------------------------------------------------------------------------
// Text fields.

void ui_text_field_init(UiTextField* field, char* buffer, u32 capacity) {
    memset(field, 0, sizeof(*field));
    field->text = buffer;
    field->capacity = capacity;
    if (buffer && capacity) buffer[0] = 0;
}

static u32 ui_utf8_before(const char* text, u32 i) {
    if (i == 0) return 0;
    --i;
    while (i > 0 && ((u8)text[i] & 0xC0) == 0x80) --i;
    return i;
}

static u32 ui_utf8_after(const char* text, u32 length, u32 i) {
    if (i >= length) return length;
    ++i;
    while (i < length && ((u8)text[i] & 0xC0) == 0x80) ++i;
    return i;
}

// 0: space, 1: word (letters, digits, '_', non-ASCII), 2: punctuation.
static u32 ui_char_class(char c) {
    if (c == ' ' || c == '\t') return 0;
    u8 b = (u8)c;
    if ((b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_' || b >= 0x80) return 1;
    return 2;
}

static u32 ui_word_left(const char* text, u32 i) {
    while (i > 0 && ui_char_class(text[i - 1]) == 0) --i;
    if (i > 0) {
        u32 kind = ui_char_class(text[i - 1]);
        while (i > 0 && ui_char_class(text[i - 1]) == kind) --i;
    }
    return i;
}

static u32 ui_word_right(const char* text, u32 length, u32 i) {
    if (i < length) {
        u32 kind = ui_char_class(text[i]);
        while (i < length && ui_char_class(text[i]) == kind) ++i;
    }
    while (i < length && ui_char_class(text[i]) == 0) ++i;
    return i;
}

static void ui_field_delete(UiTextField* f, u32 from, u32 to) {
    if (to <= from) return;
    memmove(f->text + from, f->text + to, f->length - to);
    f->length -= to - from;
    f->text[f->length] = 0;
    f->cursor = f->anchor = from;
}

static b32 ui_field_delete_selection(UiTextField* f) {
    if (f->cursor == f->anchor) return 0;
    ui_field_delete(f, MIN(f->cursor, f->anchor), MAX(f->cursor, f->anchor));
    return 1;
}

// Inserts at the caret what fits (whole characters); line breaks end it.
static b32 ui_field_insert(UiTextField* f, String text) {
    b32 changed = ui_field_delete_selection(f);
    u32 n = 0;
    while (n < text.len && text.data[n] != '\r' && text.data[n] != '\n') ++n;
    u32 room = f->capacity > f->length + 1 ? f->capacity - 1 - f->length : 0;
    if (n > room) {
        n = room;
        while (n > 0 && n < text.len && ((u8)text.data[n] & 0xC0) == 0x80) --n;
    }
    if (n == 0) return changed;
    memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor);
    memcpy(f->text + f->cursor, text.data, n);
    f->length += n;
    f->text[f->length] = 0;
    f->cursor += n;
    f->anchor = f->cursor;
    return 1;
}

void ui_text_field_set(UiTextField* field, String text) {
    if (text.data == field->text && field->capacity) {
        // The field's own text (or the start of it) is kept.
        field->length = MIN(text.len, field->length);
        field->text[field->length] = 0;
    } else {
        field->length = 0;
        field->cursor = field->anchor = 0;
        if (field->capacity) field->text[0] = 0;
        ui_field_insert(field, text);
    }
    field->anchor = 0;
    field->cursor = field->length;
    field->scroll = 0.0f;
}

static void ui_field_copy(Ui* ui, UiTextField* f) {
    if (f->cursor == f->anchor || !ui->clipboard_set) return;
    u32 a = MIN(f->cursor, f->anchor);
    u32 b = MAX(f->cursor, f->anchor);
    ui->clipboard_set(ui->clipboard_user, str_make(f->text + a, b - a));
}

// Applies one key; returns 0 when the field does not use it.
static b32 ui_field_key(Ui* ui, UiTextField* f, const UiKeyEvent* e, u32* result) {
    b32 shift = (e->modifiers & UI_MOD_SHIFT) != 0;
    b32 ctrl = (e->modifiers & UI_MOD_CTRL) != 0;
    if (e->modifiers & UI_MOD_ALT) return 0;
    u32 lo = MIN(f->cursor, f->anchor);
    u32 hi = MAX(f->cursor, f->anchor);
    switch (e->key) {
    case UI_KEY_LEFT:
        if (!shift && lo != hi && !ctrl) f->cursor = lo;
        else f->cursor = ctrl ? ui_word_left(f->text, f->cursor) : ui_utf8_before(f->text, f->cursor);
        if (!shift) f->anchor = f->cursor;
        return 1;
    case UI_KEY_RIGHT:
        if (!shift && lo != hi && !ctrl) f->cursor = hi;
        else f->cursor = ctrl ? ui_word_right(f->text, f->length, f->cursor) : ui_utf8_after(f->text, f->length, f->cursor);
        if (!shift) f->anchor = f->cursor;
        return 1;
    case UI_KEY_HOME:
        f->cursor = 0;
        if (!shift) f->anchor = f->cursor;
        return 1;
    case UI_KEY_END:
        f->cursor = f->length;
        if (!shift) f->anchor = f->cursor;
        return 1;
    case UI_KEY_BACKSPACE:
        if (!ui_field_delete_selection(f)) {
            u32 from = ctrl ? ui_word_left(f->text, f->cursor) : ui_utf8_before(f->text, f->cursor);
            if (from == f->cursor) return 1;
            ui_field_delete(f, from, f->cursor);
        }
        *result |= UI_TEXT_CHANGED;
        return 1;
    case UI_KEY_DELETE:
        if (!ui_field_delete_selection(f)) {
            u32 to = ctrl ? ui_word_right(f->text, f->length, f->cursor) : ui_utf8_after(f->text, f->length, f->cursor);
            if (to == f->cursor) return 1;
            ui_field_delete(f, f->cursor, to);
        }
        *result |= UI_TEXT_CHANGED;
        return 1;
    case UI_KEY_ENTER:
        if (e->modifiers) return 0;
        *result |= UI_TEXT_SUBMITTED;
        return 1;
    case UI_KEY_ESCAPE:
        if (e->modifiers) return 0;
        *result |= UI_TEXT_CANCELLED;
        return 1;
    default:
        break;
    }
    if (e->modifiers != UI_MOD_CTRL) return 0;
    switch (e->key) {
    case 'A':
        f->anchor = 0;
        f->cursor = f->length;
        return 1;
    case 'C':
        ui_field_copy(ui, f);
        return 1;
    case 'X':
        ui_field_copy(ui, f);
        if (ui_field_delete_selection(f)) *result |= UI_TEXT_CHANGED;
        return 1;
    case 'V':
        if (ui->clipboard_get) {
            ArenaMark mark = arena_mark(ui->scratch);
            String text = ui->clipboard_get(ui->clipboard_user, ui->scratch);
            if (ui_field_insert(f, text)) *result |= UI_TEXT_CHANGED;
            arena_restore(mark);
        }
        return 1;
    default:
        return 0;
    }
}

static void ui_field_type(UiTextField* f, u32 codepoint, u32* result) {
    char utf8[4];
    u32 n = 0;
    if (codepoint < 0x80) {
        utf8[n++] = (char)codepoint;
    } else if (codepoint < 0x800) {
        utf8[n++] = (char)(0xC0 | (codepoint >> 6));
        utf8[n++] = (char)(0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        utf8[n++] = (char)(0xE0 | (codepoint >> 12));
        utf8[n++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        utf8[n++] = (char)(0x80 | (codepoint & 0x3F));
    } else {
        utf8[n++] = (char)(0xF0 | (codepoint >> 18));
        utf8[n++] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        utf8[n++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        utf8[n++] = (char)(0x80 | (codepoint & 0x3F));
    }
    if (ui_field_insert(f, str_make(utf8, n))) *result |= UI_TEXT_CHANGED;
}

static u32 ui_field_hit(Ui* ui, const UiTextField* f, f32 x) {
    return ui_text_hit(ui, UI_FONT_UI, ui_text_field_string(f), x);
}

u32 ui_text_field(Ui* ui, UiId id, UiRect r, UiTextField* field, String placeholder) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    u32 result = 0;
    if (field->cursor > field->length) field->cursor = field->length;
    if (field->anchor > field->length) field->anchor = field->length;
    UiResponse resp = ui_interact(ui, id, r, 0);
    if (resp.hovered || resp.held) ui->vp->cursor = UI_CURSOR_TEXT;
    UiRect inner = ui_shrink(r, m->padding * 0.5f);
    inner.x0 += ui_widget_round(2.0f * m->scale);
    if (resp.pressed) {
        ui_set_focus(ui, id);
        u32 at = ui_field_hit(ui, field, input->mouse_x - inner.x0 + field->scroll);
        if (resp.double_clicked) {
            u32 start = at, end = at;
            if (at < field->length && ui_char_class(field->text[at]) != 0) {
                u32 kind = ui_char_class(field->text[at]);
                while (start > 0 && ui_char_class(field->text[start - 1]) == kind) --start;
                while (end < field->length && ui_char_class(field->text[end]) == kind) ++end;
            }
            field->anchor = start;
            field->cursor = end;
        } else {
            field->cursor = at;
            if (!(input->modifiers & UI_MOD_SHIFT)) field->anchor = at;
        }
    } else if (resp.held) {
        field->cursor = ui_field_hit(ui, field, input->mouse_x - inner.x0 + field->scroll);
    }

    b32 focused = ui_has_focus(ui, id);
    if (focused && ui_keys_available(ui)) {
        // Keys and typed characters, in the order they were typed.
        u32 next_text = 0;
        for (u32 k = 0; k <= input->key_count; ++k) {
            while (next_text < input->text_count && input->text_keys[next_text] <= k) {
                u32 cp = input->text[next_text++];
                // Ctrl+letter arrives as a control character; AltGr text is kept.
                if (cp >= 32 && cp != 127) ui_field_type(field, cp, &result);
            }
            if (k == input->key_count) break;
            UiKeyEvent* e = &input->keys[k];
            if (e->consumed) continue;
            if (ui_field_key(ui, field, e, &result)) e->consumed = 1;
        }
        input->text_count = 0;
    }

    // Keep the caret visible.
    f32 caret_x = ui_text_width(ui, UI_FONT_UI, str_make(field->text, field->cursor));
    f32 width = MAX(ui_width(inner), 1.0f);
    if (caret_x - field->scroll > width) field->scroll = caret_x - width;
    if (caret_x < field->scroll) field->scroll = caret_x;
    if (field->scroll < 0.0f) field->scroll = 0.0f;

    ui_fill(ui, r, focused ? c->focus : c->button_border);
    ui_fill(ui, ui_shrink(r, m->border), c->background);
    ui_set_clip(ui, inner);
    f32 x = inner.x0 - floorf(field->scroll);
    if (field->cursor != field->anchor && focused) {
        u32 lo = MIN(field->cursor, field->anchor);
        u32 hi = MAX(field->cursor, field->anchor);
        f32 x0 = x + ui_text_width(ui, UI_FONT_UI, str_make(field->text, lo));
        f32 x1 = x + ui_text_width(ui, UI_FONT_UI, str_make(field->text, hi));
        ui_fill(ui, ui_snap(ui_rect(x0, inner.y0, x1, inner.y1)), c->selection);
    }
    UiRect text_rect = ui_rect(x, inner.y0, inner.x1 + field->scroll, inner.y1);
    if (field->length) ui_text(ui, UI_FONT_UI, text_rect, ui_text_field_string(field), c->text, UI_ALIGN_LEFT);
    else ui_text(ui, UI_FONT_UI, text_rect, placeholder, c->text_disabled, UI_ALIGN_LEFT);
    if (focused) {
        f32 cx = ui_widget_round(x + caret_x);
        f32 h = ui->font[UI_FONT_UI].line_height;
        f32 top = ui_widget_round(inner.y0 + (ui_height(inner) - h) * 0.5f);
        ui_fill(ui, ui_rect(cx, top, cx + m->border, top + ui_widget_round(h)), c->text);
    }
    ui_reset_clip(ui);
    if (result) ui->vp->needs_frame = 1;
    return result;
}

// ---------------------------------------------------------------------------
// List views.

void ui_list_view_init(UiListView* view) {
    view->scroll = 0.0f;
    view->selected = INVALID_INDEX;
    view->reveal = INVALID_INDEX;
    view->page_rows = 1;
}

u32 ui_list_view_move(UiListView* view, s32 delta, u32 row_count) {
    if (row_count == 0) {
        view->selected = INVALID_INDEX;
        return INVALID_INDEX;
    }
    s64 row = view->selected == INVALID_INDEX ? (delta > 0 ? -1 : 0) : (s64)view->selected;
    row += delta;
    if (row < 0) row = 0;
    if (row >= (s64)row_count) row = (s64)row_count - 1;
    view->selected = (u32)row;
    view->reveal = view->selected;
    return view->selected;
}

void ui_list_view(Ui* ui, UiId id, UiRect r, UiListView* view, u32 row_count, const UiListColumn* columns,
                  u32 column_count, UiListCellFn cell_fn, void* user, b32 keyboard, UiListResult* out) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    out->selected = INVALID_INDEX;
    out->activated = INVALID_INDEX;
    if (view->selected != INVALID_INDEX && view->selected >= row_count) {
        view->selected = row_count ? row_count - 1 : INVALID_INDEX;
    }
    f32 row_h = m->row_height;
    UiRect header = ui_cut_top(&r, row_h);
    f32 content = (f32)row_count * row_h;
    UiRect area = r;
    UiRect bar = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    if (content > ui_height(r)) bar = ui_cut_right(&area, m->scrollbar_width);
    f32 view_h = ui_height(area);
    view->page_rows = (u32)MAX(floorf(view_h / row_h), 1.0f);

    UiResponse resp = ui_interact(ui, id, area, 0);
    if (resp.pressed && keyboard) ui_set_focus(ui, id);
    u32 hover_row = INVALID_INDEX;
    if (resp.hovered) {
        u32 row = (u32)((input->mouse_y - area.y0 + view->scroll) / row_h);
        if (row < row_count) hover_row = row;
    }
    if (hover_row != INVALID_INDEX && resp.pressed) {
        if (hover_row != view->selected) out->selected = hover_row;
        view->selected = hover_row;
        if (resp.double_clicked) out->activated = hover_row;
    }
    if (keyboard && ui_has_focus(ui, id) && row_count) {
        s32 page = (s32)view->page_rows;
        u32 before = view->selected;
        if (ui_key(ui, UI_KEY_DOWN, 0)) ui_list_view_move(view, 1, row_count);
        if (ui_key(ui, UI_KEY_UP, 0)) ui_list_view_move(view, -1, row_count);
        if (ui_key(ui, UI_KEY_PAGE_DOWN, 0)) ui_list_view_move(view, page, row_count);
        if (ui_key(ui, UI_KEY_PAGE_UP, 0)) ui_list_view_move(view, -page, row_count);
        if (ui_key(ui, UI_KEY_HOME, 0)) ui_list_view_move(view, -(s32)row_count, row_count);
        if (ui_key(ui, UI_KEY_END, 0)) ui_list_view_move(view, (s32)row_count, row_count);
        if (view->selected != before) out->selected = view->selected;
        if (view->selected != INVALID_INDEX && ui_key(ui, UI_KEY_ENTER, 0)) out->activated = view->selected;
    }
    if (view->reveal != INVALID_INDEX) {
        f32 top = (f32)view->reveal * row_h;
        if (view->reveal < row_count) {
            if (top < view->scroll) view->scroll = top;
            else if (top + row_h > view->scroll + view_h) view->scroll = top + row_h - view_h;
        }
        view->reveal = INVALID_INDEX;
    }
    ui_wheel_scroll(ui, r, 3.0f * row_h, content - view_h, &view->scroll);
    if (bar.x1 > bar.x0) ui_scrollbar(ui, ui_part_id(id, 1), bar, 0, content, view_h, &view->scroll);
    view->scroll = ui_clamp(view->scroll, 0.0f, MAX(content - view_h, 0.0f));
    f32 scroll = floorf(view->scroll);

    // Column edges from the weights.
    f32 total_weight = 0.0f;
    for (u32 i = 0; i < column_count; ++i) total_weight += columns[i].weight;
    if (total_weight <= 0.0f) total_weight = 1.0f;
    f32 edges[17];
    u32 columns_used = MIN(column_count, 16u);
    edges[0] = area.x0;
    for (u32 i = 0; i < columns_used; ++i) {
        edges[i + 1] = ui_widget_round(edges[i] + ui_width(area) * columns[i].weight / total_weight);
    }
    edges[columns_used] = area.x1;
    f32 pad = m->padding;

    ui_fill(ui, header, c->panel);
    for (u32 i = 0; i < columns_used; ++i) {
        UiRect cell = ui_rect(edges[i] + pad, header.y0, edges[i + 1] - pad, header.y1);
        ui_set_clip(ui, ui_intersect(cell, header));
        ui_text(ui, UI_FONT_UI, cell, columns[i].title, c->text_dim, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
        if (i > 0) ui_fill(ui, ui_rect(edges[i], header.y0, edges[i] + m->border, header.y1), c->border);
    }
    ui_fill(ui, area, c->background);
    b32 focused = !keyboard || ui_has_focus(ui, id);
    char buffer[1024];
    u32 first = (u32)(scroll / row_h);
    for (u32 row = first; row < row_count; ++row) {
        f32 top = area.y0 + (f32)row * row_h - scroll;
        if (top >= area.y1) break;
        UiRect line = ui_rect(area.x0, top, area.x1, top + row_h);
        ui_set_clip(ui, area);
        if (row == view->selected) ui_fill(ui, line, focused ? c->selection : c->selection_inactive);
        else if (row == hover_row) ui_fill(ui, line, c->hover);
        for (u32 i = 0; i < columns_used; ++i) {
            UiRect cell = ui_rect(edges[i] + pad, line.y0, edges[i + 1] - pad, line.y1);
            ui_set_clip(ui, ui_intersect(cell, area));
            String text = cell_fn(user, row, i, buffer, sizeof(buffer));
            ui_text(ui, UI_FONT_UI, cell, text, i == 0 ? c->text : c->text_dim, UI_ALIGN_LEFT);
        }
    }
    ui_reset_clip(ui);
    if (out->selected != INVALID_INDEX || out->activated != INVALID_INDEX) ui->vp->needs_frame = 1;
}

// ---------------------------------------------------------------------------
// Drop-down lists.

#define UI_COMBO_VISIBLE_ROWS 16u
#define UI_COMBO_MEASURED 4096u   // items measured for the list's width

b32 ui_combo_open(Ui* ui, UiId id) {
    return ui_context_menu_open(ui, id);
}

static u32 ui_combo_letter_match(String label, u32 letter) {
    return label.len && (u32)(u8)char_lower(label.data[0]) == letter;
}

s32 ui_combo(Ui* ui, UiId id, UiRect r, u32 count, s32 selected, UiComboItemFn item_fn, void* user, b32 enabled) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    b32 open = ui_combo_open(ui, id);
    if (open && (!enabled || count == 0)) {
        ui_close_popups(ui);
        open = 0;
    }
    UiState* state = ui_state(ui, ui_part_id(id, 1), 0);
    f32 row_h = m->popup_item_height;
    UiResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (enabled) resp = ui_interact(ui, id, r, 0);
    if (resp.pressed && count) {
        // A press on the open box closed it in ui_begin_frame (and never
        // reaches here), so a press always opens.
        ui_open_context_menu(ui, id, r.x0, r.y1, 0);
        open = 1;
        UiPopup* popup = &vp->popups[0];
        popup->highlight = selected >= 0 && (u32)selected < count ? selected : 0;
        state->f[0] = -1.0f;   // centered on the selection once the list's size is known
        state->f[1] = input->mouse_x;
        state->f[2] = input->mouse_y;
        state->i[0] = 1;   // the opening press is held
        state->i[1] = 0;   // ... and has not moved over the list
    }

    // The box.
    u32 background = !enabled ? c->panel : open ? c->pressed : resp.hovered ? c->hover : c->button;
    ui_fill(ui, r, c->button_border);
    ui_fill(ui, ui_shrink(r, m->border), background);
    UiRect inner = ui_shrink(r, m->border);
    UiRect chevron = ui_cut_right(&inner, ui_height(r));
    u32 text_color = enabled ? c->text : c->text_disabled;
    ui_icon(ui, chevron, UI_ICON_CHEVRON_DOWN, text_color);
    inner.x0 += m->padding * 0.75f;
    if (selected >= 0 && (u32)selected < count) {
        ui_set_clip(ui, inner);
        ui_text(ui, UI_FONT_UI, inner, item_fn(user, (u32)selected), text_color, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    if (!open) return -1;

    // The list.
    UiPopup* popup = &vp->popups[0];
    if (popup->highlight < 0 || (u32)popup->highlight >= count) popup->highlight = 0;
    // Under the box, else above it, else wherever more rows fit.
    f32 pad = m->popup_padding;
    u32 visible = MIN(count, UI_COMBO_VISIBLE_ROWS);
    f32 below_rows = floorf((vp->height - r.y1 - 2.0f * pad) / row_h);
    f32 above_rows = floorf((r.y0 - 2.0f * pad) / row_h);
    b32 above = (f32)visible > below_rows && ((f32)visible <= above_rows || above_rows > below_rows);
    f32 fit = above ? above_rows : below_rows;
    if ((f32)visible > fit) visible = (u32)MAX(fit, 1.0f);
    b32 scrolls = count > visible;
    f32 label_w = 0.0f;
    for (u32 i = 0; i < MIN(count, UI_COMBO_MEASURED); ++i) label_w = MAX(label_w, ui_text_width(ui, UI_FONT_UI, item_fn(user, i)));
    f32 w = label_w + 2.0f * m->padding + 2.0f * pad + (scrolls ? m->scrollbar_width : 0.0f);
    w = ui_widget_round(MIN(MAX(w, ui_width(r)), vp->width));
    f32 h = (f32)visible * row_h + 2.0f * pad;
    f32 x = r.x0, y = above ? MAX(r.y0 - h, 0.0f) : r.y1;
    if (x + w > vp->width) x = MAX(0.0f, vp->width - w);
    UiRect rect = ui_rect(x, y, x + w, y + h);
    popup->rect = rect;
    popup->item_count = count;

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    ui_reset_clip(ui);
    UiId list_id = ui_part_id(id, 2);
    ui_register_hit(ui, list_id, rect, 0);
    ui_fill(ui, rect, c->popup_border);
    ui_fill(ui, ui_shrink(rect, m->border), c->popup);
    UiRect area = ui_shrink(rect, pad);
    UiRect bar = scrolls ? ui_cut_right(&area, m->scrollbar_width) : ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    f32 content = (f32)count * row_h;
    f32 view_h = ui_height(area);
    f32* scroll = &state->f[0];
    if (*scroll < 0.0f) {
        f32 top = (f32)popup->highlight * row_h;
        *scroll = ui_clamp(top - (view_h - row_h) * 0.5f, 0.0f, MAX(content - view_h, 0.0f));
    }

    s32 chosen = -1;
    b32 reveal = 0;
    // Keys: one per frame, so each acts on what the previous one showed.
    ui->in_menu = 1;
    UiKeyEvent* e = ui_next_key(ui);
    if (e) {
        e->consumed = 1;
        s32 h_row = popup->highlight;
        s32 page = (s32)visible - 1;
        switch (e->key) {
        case UI_KEY_DOWN: h_row += 1; break;
        case UI_KEY_UP: h_row -= 1; break;
        case UI_KEY_PAGE_DOWN: h_row += MAX(page, 1); break;
        case UI_KEY_PAGE_UP: h_row -= MAX(page, 1); break;
        case UI_KEY_HOME: h_row = 0; break;
        case UI_KEY_END: h_row = (s32)count - 1; break;
        case UI_KEY_ENTER:
        case UI_KEY_SPACE: chosen = h_row; break;
        case UI_KEY_ESCAPE:
        case UI_KEY_TAB:
        case UI_KEY_ALT: ui_close_popups(ui); break;
        default: {
            u32 letter = e->key >= 'A' && e->key <= 'Z' ? (u32)(e->key - 'A' + 'a')
                       : e->key >= '0' && e->key <= '9' ? (u32)e->key : 0u;
            for (u32 step = 1; letter && step <= count; ++step) {
                u32 i = ((u32)h_row + step) % count;
                if (ui_combo_letter_match(item_fn(user, i), letter)) {
                    h_row = (s32)i;
                    break;
                }
            }
            break;
        }
        }
        if (h_row < 0) h_row = 0;
        if (h_row >= (s32)count) h_row = (s32)count - 1;
        if (h_row != popup->highlight) reveal = 1;
        popup->highlight = h_row;
        vp->needs_frame = 1;
        ui_defer_keys(ui);
    }
    ui->in_menu = 0;

    // The mouse highlights rows it moves over and chooses on release.
    b32 over = ui_mouse_over(ui, area);
    u32 hover_row = INVALID_INDEX;
    if (over) {
        u32 row = (u32)((input->mouse_y - area.y0 + *scroll) / row_h);
        if (row < count) hover_row = row;
    }
    b32 moved = input->mouse_x != state->f[1] || input->mouse_y != state->f[2];
    state->f[1] = input->mouse_x;
    state->f[2] = input->mouse_y;
    if (hover_row != INVALID_INDEX && moved) {
        state->i[1] = 1;
        if (popup->highlight != (s32)hover_row) {
            popup->highlight = (s32)hover_row;
            vp->needs_frame = 1;
        }
    }
    if (input->buttons_released & (1 << UI_BUTTON_LEFT)) {
        // Releasing the press that opened the list chooses only after
        // dragging onto it.
        b32 opening = state->i[0] && !state->i[1];
        if (hover_row != INVALID_INDEX && !opening) chosen = (s32)hover_row;
        state->i[0] = 0;
    }

    if (reveal) {
        f32 top = (f32)popup->highlight * row_h;
        if (top < *scroll) *scroll = top;
        else if (top + row_h > *scroll + view_h) *scroll = top + row_h - view_h;
    }
    ui_wheel_scroll(ui, rect, 3.0f * row_h, content - view_h, scroll);
    if (scrolls) ui_scrollbar(ui, ui_part_id(id, 3), bar, 0, content, view_h, scroll);
    *scroll = ui_clamp(*scroll, 0.0f, MAX(content - view_h, 0.0f));
    f32 offset = floorf(*scroll);

    ui_set_clip(ui, area);
    for (u32 row = (u32)(offset / row_h); row < count; ++row) {
        f32 top = area.y0 + (f32)row * row_h - offset;
        if (top >= area.y1) break;
        UiRect line = ui_rect(area.x0, top, area.x1, top + row_h);
        if ((s32)row == popup->highlight) ui_fill(ui, line, c->popup_hover);
        UiRect label = line;
        label.x0 += m->padding;
        ui_text(ui, UI_FONT_UI, label, item_fn(user, row), (s32)row == selected ? c->accent : c->text, UI_ALIGN_LEFT);
    }
    ui_reset_clip(ui);
    ui_set_layer(ui, previous_layer);
    if (chosen >= 0) ui_close_popups(ui);
    return chosen;
}
