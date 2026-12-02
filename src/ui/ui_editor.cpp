// ui_editor.cpp - drawing and editing an EditorBuffer.
#include "ui/ui_editor.h"
#include "ui/ui_completion.h"

#include <math.h>
#include <stdio.h>

static f32 ued_width(const DrawFont* font, String line, u32 byte) {
    return draw_text_width(font, str_make(line.data, MIN(byte, line.len)));
}

static f32 ued_x_of(void* user, String line, u32 byte) {
    return ued_width((const DrawFont*)user, line, byte);
}

static u32 ued_hit(void* user, String line, f32 x) {
    return draw_text_hit((const DrawFont*)user, line, x);
}

EditorLayout ui_editor_layout(Ui* ui) {
    EditorLayout layout;
    layout.user = &ui->font[UI_FONT_CODE];
    layout.x_of = ued_x_of;
    layout.hit = ued_hit;
    return layout;
}

void ui_editor_view_init(UiEditorView* view) {
    memset(view, 0, sizeof(*view));
    view->visible_lines = 1;
}

// Where things are this frame.
struct UedGeometry {
    UiRect area;        // text and gutter, without scroll bars
    f32    text_left;   // left edge of the text area (right of the line numbers)
    f32    text_x;      // x of column 0 when not scrolled
    f32    top;         // y of line 0 when not scrolled
    f32    line_h;
};

static f32 ued_round(f32 v) {
    return floorf(v + 0.5f);
}

static u32 ued_line_at(const EditorBuffer* e, const UiEditorView* view, const UedGeometry* g, f32 y) {
    f32 row = floorf((y - g->top + view->scroll_y) / g->line_h);
    if (row < 0.0f) return 0;
    return MIN((u32)row, e->line_count - 1);
}

// Text x (relative to column 0) of a mouse x.
static f32 ued_text_x(const UiEditorView* view, const UedGeometry* g, f32 x) {
    return x - g->text_x + view->scroll_x;
}

static u32 ued_position_at(EditorBuffer* e, const UiEditorView* view, const UedGeometry* g, const EditorLayout* layout,
                           f32 x, f32 y) {
    u32 line = ued_line_at(e, view, g, y);
    String text = editor_line(e, line);
    u32 byte = layout->hit(layout->user, text, ued_text_x(view, g, x));
    return editor_line_start(e, line) + MIN(byte, text.len);
}

static f32 ued_caret_x(EditorBuffer* e, const EditorLayout* layout, u32 position) {
    u32 line = editor_line_of(e, position);
    String text = editor_line(e, line);
    return layout->x_of(layout->user, text, position - editor_line_start(e, line));
}

void ui_editor_copy(Ui* ui, EditorBuffer* e) {
    if (!ui->clipboard_set) return;
    b32 whole = 0;
    u32 needed = editor_copy_selection(e, 0, 0, &whole);
    ArenaMark mark = arena_mark(ui->scratch);
    char* text = (char*)arena_push(ui->scratch, (u64)needed + 1, 1);
    if (text) {
        u32 n = editor_copy_selection(e, text, needed, &whole);
        ui->clipboard_set(ui->clipboard_user, str_make(text, n));
    }
    arena_restore(mark);
}

// Pastes the clipboard with its line breaks turned into the document's.
b32 ui_editor_paste(Ui* ui, EditorBuffer* e) {
    if (!ui->clipboard_get) return 0;
    ArenaMark mark = arena_mark(ui->scratch);
    String text = ui->clipboard_get(ui->clipboard_user, ui->scratch);
    b32 ok = 0;
    if (text.len) {
        String br = editor_line_break(e);
        char* out = (char*)arena_push(ui->scratch, (u64)text.len * 2 + 1, 1);
        if (out) {
            u32 n = 0;
            for (u32 i = 0; i < text.len; ++i) {
                char c = text.data[i];
                if (c == '\r' || c == '\n') {
                    if (c == '\r' && i + 1 < text.len && text.data[i + 1] == '\n') ++i;
                    memcpy(out + n, br.data, br.len);
                    n += br.len;
                } else {
                    out[n++] = c;
                }
            }
            ok = editor_paste(e, str_make(out, n));
        }
    }
    arena_restore(mark);
    return ok;
}

static void ued_utf8(u32 cp, char* out, u32* n) {
    *n = 0;
    if (cp < 0x80) {
        out[(*n)++] = (char)cp;
    } else if (cp < 0x800) {
        out[(*n)++] = (char)(0xC0 | (cp >> 6));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[(*n)++] = (char)(0xE0 | (cp >> 12));
        out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[(*n)++] = (char)(0xF0 | (cp >> 18));
        out[(*n)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    }
}

// One key; returns 0 when the editor does not use it.
static b32 ued_key(Ui* ui, EditorBuffer* e, UiEditorView* view, const EditorLayout* layout, const UiKeyEvent* k) {
    b32 shift = (k->modifiers & UI_MOD_SHIFT) != 0;
    b32 ctrl = (k->modifiers & UI_MOD_CTRL) != 0;
    b32 alt = (k->modifiers & UI_MOD_ALT) != 0;
    u32 page = view->visible_lines > 1 ? view->visible_lines - 1 : 1;
    // Alt+Shift+arrows grow a column selection.
    if (alt && shift && !ctrl &&
        (k->key == UI_KEY_UP || k->key == UI_KEY_DOWN || k->key == UI_KEY_LEFT || k->key == UI_KEY_RIGHT)) {
        if (!view->column_keys) {
            const EditorCaret* c = &e->carets[e->primary];
            view->column_anchor_line = editor_line_of(e, c->anchor);
            view->column_anchor_x = ued_caret_x(e, layout, c->anchor);
            view->column_head_line = editor_line_of(e, c->head);
            view->column_head_x = ued_caret_x(e, layout, c->head);
            view->column_keys = 1;
        }
        f32 step = ued_x_of(layout->user, STR(" "), 1);
        if (k->key == UI_KEY_UP && view->column_head_line > 0) --view->column_head_line;
        if (k->key == UI_KEY_DOWN && view->column_head_line + 1 < e->line_count) ++view->column_head_line;
        if (k->key == UI_KEY_LEFT) view->column_head_x = MAX(view->column_head_x - step, 0.0f);
        if (k->key == UI_KEY_RIGHT) view->column_head_x += step;
        editor_column_select(e, view->column_anchor_line, view->column_anchor_x, view->column_head_line,
                             view->column_head_x, layout);
        return 1;
    }
    view->column_keys = 0;
    if (ctrl && alt && !shift && (k->key == UI_KEY_UP || k->key == UI_KEY_DOWN)) {
        editor_add_caret_vertical(e, k->key == UI_KEY_DOWN, layout);
        return 1;
    }
    if (alt) return 0;
    if (view->read_only) {
        b32 edits = k->key == UI_KEY_BACKSPACE || k->key == UI_KEY_DELETE || k->key == UI_KEY_ENTER ||
                    k->key == UI_KEY_TAB ||
                    (ctrl && (k->key == 'X' || k->key == 'V' || k->key == 'Z' || k->key == 'Y'));
        if (edits) return 0;
    }
    switch (k->key) {
    case UI_KEY_LEFT: editor_move(e, ctrl ? EDITOR_MOVE_WORD_LEFT : EDITOR_MOVE_LEFT, shift, 0, layout); return 1;
    case UI_KEY_RIGHT: editor_move(e, ctrl ? EDITOR_MOVE_WORD_RIGHT : EDITOR_MOVE_RIGHT, shift, 0, layout); return 1;
    case UI_KEY_UP:
        if (ctrl) {
            view->scroll_y -= ui->font[UI_FONT_CODE].line_height;
            return 1;
        }
        editor_move(e, EDITOR_MOVE_UP, shift, 0, layout);
        return 1;
    case UI_KEY_DOWN:
        if (ctrl) {
            view->scroll_y += ui->font[UI_FONT_CODE].line_height;
            return 1;
        }
        editor_move(e, EDITOR_MOVE_DOWN, shift, 0, layout);
        return 1;
    case UI_KEY_HOME:
        editor_move(e, ctrl ? EDITOR_MOVE_DOCUMENT_START : EDITOR_MOVE_HOME, shift, 0, layout);
        return 1;
    case UI_KEY_END:
        editor_move(e, ctrl ? EDITOR_MOVE_DOCUMENT_END : EDITOR_MOVE_END, shift, 0, layout);
        return 1;
    case UI_KEY_PAGE_UP:
        if (ctrl) return 0;
        editor_move(e, EDITOR_MOVE_PAGE_UP, shift, page, layout);
        view->scroll_y -= (f32)page * ui->font[UI_FONT_CODE].line_height;
        return 1;
    case UI_KEY_PAGE_DOWN:
        if (ctrl) return 0;
        editor_move(e, EDITOR_MOVE_PAGE_DOWN, shift, page, layout);
        view->scroll_y += (f32)page * ui->font[UI_FONT_CODE].line_height;
        return 1;
    case UI_KEY_BACKSPACE:
        if (shift) return 0;
        editor_delete(e, 0, ctrl);
        return 1;
    case UI_KEY_DELETE:
        if (shift) return 0;
        editor_delete(e, 1, ctrl);
        return 1;
    case UI_KEY_ENTER:
        if (ctrl || shift) return 0;
        editor_newline(e);
        return 1;
    case UI_KEY_TAB:
        if (ctrl) return 0;
        editor_indent(e, shift, EDITOR_INDENT_WIDTH);
        return 1;
    case UI_KEY_ESCAPE:
        if (k->modifiers || e->caret_count == 1) return 0;
        editor_single_caret(e);
        return 1;
    default: break;
    }
    if (!ctrl) return 0;
    switch (k->key) {
    case 'A':
        if (shift) return 0;
        editor_select_all(e);
        return 1;
    case 'C':
        if (shift) return 0;
        ui_editor_copy(ui, e);
        return 1;
    case 'X':
        if (shift) return 0;
        ui_editor_copy(ui, e);
        editor_cut(e);
        return 1;
    case 'V':
        if (shift) return 0;
        ui_editor_paste(ui, e);
        return 1;
    case 'Z':
        if (shift) editor_redo(e);
        else editor_undo(e);
        return 1;
    case 'Y':
        if (shift) return 0;
        editor_redo(e);
        return 1;
    default: return 0;
    }
}

static void ued_reveal(EditorBuffer* e, UiEditorView* view, const UedGeometry* g, const EditorLayout* layout) {
    const EditorCaret* c = &e->carets[e->primary];
    u32 line = editor_line_of(e, c->head);
    f32 view_h = g->area.y1 - g->top;
    f32 y = (f32)line * g->line_h;
    if (y < view->scroll_y) view->scroll_y = y;
    else if (y + g->line_h > view->scroll_y + view_h) view->scroll_y = y + g->line_h - view_h;
    f32 x = ued_caret_x(e, layout, c->head);
    f32 width = g->area.x1 - g->text_x;
    f32 margin = MIN(width * 0.25f, 4.0f * g->line_h);
    if (x < view->scroll_x) view->scroll_x = MAX(x - margin, 0.0f);
    else if (x > view->scroll_x + width - 2.0f) view->scroll_x = x - width + margin;
}

static char ued_fold(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

void ui_editor(Ui* ui, UiId id, UiRect r, EditorBuffer* e, UiEditorView* view, const u8* kinds, u32 kinds_length,
               UiEditorResult* out) {
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    memset(out, 0, sizeof(*out));
    const DrawFont* font = &ui->font[UI_FONT_CODE];
    EditorLayout layout = ui_editor_layout(ui);
    u32 version = e->version;
    f32 pad = m->padding;

    UedGeometry g;
    g.line_h = MAX(ceilf(font->line_height), 1.0f);
    char digits[16];
    int digit_count = snprintf(digits, sizeof(digits), "%u", e->line_count);
    f32 gutter_w = ued_round((f32)MAX(digit_count, 3) * draw_text_width(font, STR("0")) + 2.0f * pad);
    // Scroll bars when the content does not fit.
    f32 content_h = (f32)e->line_count * g.line_h + pad;
    g.area = r;
    UiRect vbar = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    UiRect hbar = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    if (content_h > ui_height(r) || view->vertical_bar) vbar = ui_cut_right(&g.area, m->scrollbar_width);
    if (view->content_width > ui_width(g.area) - gutter_w - pad) hbar = ui_cut_bottom(&g.area, m->scrollbar_width);
    if (vbar.x1 > vbar.x0) vbar.y1 = g.area.y1;
    g.text_left = g.area.x0 + gutter_w;
    g.text_x = g.text_left + pad * 0.5f;
    g.top = g.area.y0 + pad * 0.5f;
    f32 view_h = MAX(g.area.y1 - g.top, g.line_h);
    view->visible_lines = (u32)MAX(floorf(view_h / g.line_h), 1.0f);

    // Mouse.
    UiResponse resp = ui_interact(ui, id, g.area, 0);
    b32 over_text = resp.hovered && input->mouse_x >= g.text_left;
    if (over_text || (resp.held && view->dragging)) ui->vp->cursor = UI_CURSOR_TEXT;
    if (resp.pressed || resp.right_clicked) ui_set_focus(ui, id);
    out->pressed = resp.pressed || resp.right_clicked;
    if (resp.pressed) {
        u32 at = ued_position_at(e, view, &g, &layout, input->mouse_x, input->mouse_y);
        u8 mods = input->modifiers;
        view->column_keys = 0;
        if ((mods & UI_MOD_ALT) && !(mods & UI_MOD_CTRL)) {
            view->column_drag = 1;
            view->drag_line = ued_line_at(e, view, &g, input->mouse_y);
            view->drag_x = ued_text_x(view, &g, input->mouse_x);
            editor_column_select(e, view->drag_line, view->drag_x, view->drag_line, view->drag_x, &layout);
        } else if ((mods & UI_MOD_ALT) && (mods & UI_MOD_CTRL)) {
            editor_add_caret(e, at, at);
            view->column_drag = 0;
        } else if (resp.double_clicked) {
            u32 from, to;
            editor_word_at(e, at, &from, &to);
            editor_set_caret(e, to, from);
            view->column_drag = 0;
            out->double_clicked = 1;
        } else if (mods & UI_MOD_SHIFT) {
            u32 anchor = e->carets[e->primary].anchor;
            editor_set_caret(e, at, anchor);
            view->column_drag = 0;
        } else {
            editor_set_caret(e, at, at);
            view->column_drag = 0;
        }
        view->drag_anchor = e->carets[e->primary].anchor;
        view->dragging = !resp.double_clicked && !((mods & UI_MOD_ALT) && (mods & UI_MOD_CTRL));
    }
    if (resp.held && view->dragging) {
        // Dragging past the edges scrolls.
        f32 my = input->mouse_y;
        if (my < g.area.y0) view->scroll_y -= g.line_h;
        else if (my > g.area.y1) view->scroll_y += g.line_h;
        if (my < g.area.y0 || my > g.area.y1) ui->vp->needs_frame = 1;
        if (view->column_drag) {
            editor_column_select(e, view->drag_line, view->drag_x, ued_line_at(e, view, &g, my),
                                 ued_text_x(view, &g, input->mouse_x), &layout);
        } else {
            u32 at = ued_position_at(e, view, &g, &layout, input->mouse_x, my);
            editor_set_caret(e, at, view->drag_anchor);
        }
        view->reveal = 1;
    }
    if (!resp.held) view->dragging = 0;
    if (resp.right_clicked) {
        // A right click outside every selection moves the caret there first.
        u32 at = ued_position_at(e, view, &g, &layout, input->mouse_x, input->mouse_y);
        b32 inside = 0;
        for (u32 i = 0; i < e->caret_count; ++i) {
            const EditorCaret* k = &e->carets[i];
            if (editor_has_selection(k) && at >= editor_caret_start(k) && at <= editor_caret_end(k)) inside = 1;
        }
        if (!inside) editor_set_caret(e, at, at);
        out->context = 1;
        out->context_x = input->mouse_x;
        out->context_y = input->mouse_y;
    }

    // Keys and typed text, in typing order.
    b32 focused = ui_has_focus(ui, id);
    if (focused && ui_keys_available(ui)) {
        UiCompletion* completion = view->read_only ? 0 : view->completion;
        u32 next_text = 0;
        b32 acted = 0;
        u32 ctrl_space = INVALID_INDEX; // Windows types a space after Ctrl+Space
        for (u32 k = 0; k <= input->key_count; ++k) {
            while (next_text < input->text_count && input->text_keys[next_text] <= k) {
                u32 at = next_text;
                u32 cp = input->text[next_text++];
                if (cp < 32 || cp == 127 || view->read_only) continue;
                if (cp == ' ' && input->text_keys[at] == ctrl_space) continue;
                char utf8[4];
                u32 n;
                ued_utf8(cp, utf8, &n);
                view->column_keys = 0;
                editor_type(e, str_make(utf8, n));
                if (completion) ui_completion_edited(completion, e, 0, cp);
                acted = 1;
            }
            if (k == input->key_count) break;
            UiKeyEvent* key = &input->keys[k];
            if (key->key == UI_KEY_SPACE && (key->modifiers & UI_MOD_CTRL)) ctrl_space = k + 1;
            if (key->consumed) continue;
            if (completion && ui_completion_key(completion, ui, e, key)) {
                key->consumed = 1;
                acted = 1;
                continue;
            }
            if (ued_key(ui, e, view, &layout, key)) {
                key->consumed = 1;
                acted = 1;
                if (completion) ui_completion_edited(completion, e, key->key, 0);
            }
        }
        input->text_count = 0;
        if (acted) view->reveal = 1;
    }
    if (view->reveal) {
        ued_reveal(e, view, &g, &layout);
        view->reveal = 0;
    }

    // Scrolling.
    if (ui_mouse_over(ui, g.area) && !(input->modifiers & UI_MOD_CTRL)) {
        f32 sideways = input->wheel_x;
        if (input->modifiers & UI_MOD_SHIFT) {
            sideways += input->wheel;
            input->wheel = 0.0f;
        }
        if (sideways != 0.0f) {
            view->scroll_x += sideways * 4.0f * draw_text_width(font, STR(" "));
            input->wheel_x = 0.0f;
            ui->vp->needs_frame = 1;
        }
    }
    ui_wheel_scroll(ui, g.area, 3.0f * g.line_h, content_h - view_h, &view->scroll_y);
    if (vbar.x1 > vbar.x0) {
        // A bar shown while everything fits is an empty track.
        if (content_h <= view_h) ui_fill(ui, vbar, c->scrollbar);
        ui_scrollbar(ui, ui_id_int(ui, id ^ 1), vbar, 0, content_h, view_h, &view->scroll_y);
    }
    f32 text_w = MAX(g.area.x1 - g.text_left - pad, 1.0f);
    if (hbar.x1 > hbar.x0) ui_scrollbar(ui, ui_id_int(ui, id ^ 2), hbar, 1, view->content_width, text_w, &view->scroll_x);
    view->scroll_y = MAX(MIN(view->scroll_y, content_h - view_h), 0.0f);
    view->scroll_x = MAX(MIN(view->scroll_x, MAX(view->content_width - text_w, 0.0f)), 0.0f);
    // The end is shown when the last line is (revealing it leaves the
    // bottom padding below).
    view->scrolled_up = view->scroll_y + view_h < (f32)e->line_count * g.line_h - 0.5f;
    if (vbar.x1 > vbar.x0 && hbar.x1 > hbar.x0) {
        ui_fill(ui, ui_rect(vbar.x0, hbar.y0, vbar.x1, hbar.y1), c->scrollbar);
    }

    // Drawing.
    DrawList* list = &ui->layers[ui->layer];
    ui_fill(ui, g.area, c->background);
    f32 scroll_y = floorf(view->scroll_y);
    f32 scroll_x = floorf(view->scroll_x);
    u32 first = (u32)(scroll_y / g.line_h);
    f32 space_w = draw_text_width(font, STR(" "));
    u32 primary_line = editor_line_of(e, e->carets[e->primary].head);
    UiRect text_clip = ui_rect(g.text_left, g.area.y0, g.area.x1, g.area.y1);
    UiRect gutter = ui_rect(g.area.x0, g.area.y0, g.text_left, g.area.y1);
    f32 origin = g.text_x - scroll_x;
    u32 caret_color = c->caret;
    f32 caret_w = MAX(ued_round(2.0f * m->scale) - 1.0f, 1.0f);
    for (u32 line = first; line < e->line_count; ++line) {
        f32 y = g.top + (f32)line * g.line_h - scroll_y;
        if (y >= g.area.y1) break;
        UiRect row = ui_rect(g.area.x0, y, g.area.x1, y + g.line_h);
        f32 baseline = ued_round(y + (g.line_h + font->ascent - font->descent) * 0.5f);
        char number[16];
        int number_length = snprintf(number, sizeof(number), "%u", line + 1);
        ui_set_clip(ui, gutter);
        if (number_length > 0) {
            ui_text(ui, UI_FONT_CODE, ui_rect(gutter.x0, row.y0, gutter.x1 - pad, row.y1),
                    str_make(number, (u32)number_length), line == primary_line ? c->text : c->line_number,
                    UI_ALIGN_RIGHT);
        }
        ui_set_clip(ui, text_clip);
        u32 start = editor_line_start(e, line);
        String text = editor_line(e, line);
        u32 end = start + text.len;
        view->content_width = MAX(view->content_width, (f32)text.len * space_w + pad);
        // Selections (a selection covering the line break shows one space more).
        for (u32 i = 0; i < e->caret_count; ++i) {
            const EditorCaret* k = &e->carets[i];
            if (!editor_has_selection(k)) continue;
            u32 a = editor_caret_start(k), b = editor_caret_end(k);
            if (b < start || a > end) continue;
            f32 x0 = a > start ? ued_width(font, text, a - start) : 0.0f;
            f32 x1 = b <= end ? ued_width(font, text, b - start) : ued_width(font, text, text.len) + space_w;
            if (x1 <= x0) continue;
            ui_fill(ui, ui_snap(ui_rect(origin + x0, y, origin + x1, y + g.line_h)),
                    focused ? c->selection : c->selection_inactive);
        }
        // Find matches.
        if (view->find.len && view->find.len <= text.len) {
            for (u32 at = 0; at + view->find.len <= text.len; ++at) {
                u32 k = 0;
                while (k < view->find.len && ued_fold(text.data[at + k]) == ued_fold(view->find.data[k])) ++k;
                if (k < view->find.len) continue;
                f32 x0 = ued_width(font, text, at);
                f32 x1 = ued_width(font, text, at + view->find.len);
                ui_fill(ui, ui_snap(ui_rect(origin + x0, y, origin + x1, y + g.line_h)), c->match);
                at += view->find.len - 1;
            }
        }
        // Text, in runs of one color.
        f32 pen = origin;
        u32 i = 0;
        while (i < text.len && pen < g.area.x1) {
            u32 kind = kinds && start + i < kinds_length ? kinds[start + i] : 0;
            u32 j = i + 1;
            while (j < text.len && (kinds && start + j < kinds_length ? kinds[start + j] : 0u) == kind) ++j;
            pen = draw_text_at(list, font, origin, pen, baseline, str_make(text.data + i, j - i),
                               c->code[kind < UI_CODE_COLORS ? kind : 0]);
            i = j;
        }
        // Carets.
        if (focused) {
            for (u32 n = 0; n < e->caret_count; ++n) {
                u32 head = e->carets[n].head;
                if (head < start || head > end) continue;
                f32 x = ued_round(origin + ued_width(font, text, head - start));
                ui_fill(ui, ui_rect(x, y, x + caret_w, y + g.line_h), caret_color);
            }
        }
    }
    ui_reset_clip(ui);
    // Where the primary caret is, for popups beside it.
    {
        u32 head = e->carets[e->primary].head;
        u32 line = editor_line_of(e, head);
        f32 y = g.top + (f32)line * g.line_h - scroll_y;
        String text = editor_line(e, line);
        out->caret_x = ued_round(origin + ued_width(font, text, head - editor_line_start(e, line)));
        out->caret_y = y;
        out->line_height = g.line_h;
        out->caret_visible = y + g.line_h > g.area.y0 && y < g.area.y1 && out->caret_x >= g.text_left &&
                             out->caret_x <= g.area.x1;
    }
    out->changed = e->version != version;
    if (out->changed) ui->vp->needs_frame = 1;
}
