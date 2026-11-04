// ui_terminal.cpp - the terminal view (see ui_terminal.h).
#include "ui/ui_terminal.h"

#include <math.h>
#include <stdio.h>

// Windows Terminal's Campbell colors on the dark theme; on the light theme
// the light colors are darkened so they stay readable on white.
static const u32 g_terminal_dark[16] = {
    DRAW_RGB(12, 12, 12),    DRAW_RGB(197, 15, 31),  DRAW_RGB(19, 161, 14),  DRAW_RGB(193, 156, 0),
    DRAW_RGB(0, 55, 218),    DRAW_RGB(136, 23, 152), DRAW_RGB(58, 150, 221), DRAW_RGB(204, 204, 204),
    DRAW_RGB(118, 118, 118), DRAW_RGB(231, 72, 86),  DRAW_RGB(22, 198, 12),  DRAW_RGB(249, 241, 165),
    DRAW_RGB(59, 120, 255),  DRAW_RGB(180, 0, 158),  DRAW_RGB(97, 214, 214), DRAW_RGB(242, 242, 242),
};
static const u32 g_terminal_light[16] = {
    DRAW_RGB(12, 12, 12),    DRAW_RGB(197, 15, 31),  DRAW_RGB(14, 128, 10),  DRAW_RGB(140, 110, 0),
    DRAW_RGB(0, 55, 218),    DRAW_RGB(136, 23, 152), DRAW_RGB(20, 115, 175), DRAW_RGB(110, 110, 110),
    DRAW_RGB(118, 118, 118), DRAW_RGB(200, 40, 55),  DRAW_RGB(14, 138, 10),  DRAW_RGB(150, 120, 0),
    DRAW_RGB(40, 90, 230),   DRAW_RGB(170, 0, 150),  DRAW_RGB(14, 130, 130), DRAW_RGB(60, 60, 60),
};

void ui_terminal_view_init(UiTerminalView* view) {
    memset(view, 0, sizeof(*view));
}

static u32 ut_bytes(char* out, u32 capacity, const char* text, int length) {
    if (length <= 0 || (u32)length > capacity) return 0;
    memcpy(out, text, (u32)length);
    return (u32)length;
}

u32 ui_terminal_key_bytes(u32 key, u32 modifiers, u32 screen_modes, char* out, u32 capacity) {
    b32 ctrl = (modifiers & UI_MOD_CTRL) != 0;
    b32 shift = (modifiers & UI_MOD_SHIFT) != 0;
    b32 alt = (modifiers & UI_MOD_ALT) != 0;
    u32 mod = 1 + (shift ? 1u : 0u) + (alt ? 2u : 0u) + (ctrl ? 4u : 0u);   // xterm's modifier parameter
    char text[32];
    int n = 0;
    char final = 0;
    u32 tilde = 0;
    switch (key) {
    case UI_KEY_ENTER:
        n = alt ? 2 : 1;
        memcpy(text, alt ? "\x1b\r" : "\r", (u32)n);
        break;
    case UI_KEY_BACKSPACE:
        if (alt) text[n++] = 0x1B;
        text[n++] = ctrl ? (char)0x08 : (char)0x7F;
        break;
    case UI_KEY_TAB:
        if (ctrl || alt) return 0;
        n = shift ? snprintf(text, sizeof(text), "\x1b[Z") : snprintf(text, sizeof(text), "\t");
        break;
    case UI_KEY_ESCAPE:
        text[n++] = 0x1B;
        break;
    case UI_KEY_SPACE:
        if (ctrl && !alt && !shift) {
            text[n++] = 0;
        } else if (alt && !ctrl && !shift) {
            text[n++] = 0x1B;
            text[n++] = ' ';
        }
        break;
    case UI_KEY_UP: final = 'A'; break;
    case UI_KEY_DOWN: final = 'B'; break;
    case UI_KEY_RIGHT: final = 'C'; break;
    case UI_KEY_LEFT: final = 'D'; break;
    case UI_KEY_HOME: final = 'H'; break;
    case UI_KEY_END: final = 'F'; break;
    case UI_KEY_INSERT: tilde = 2; break;
    case UI_KEY_DELETE: tilde = 3; break;
    case UI_KEY_PAGE_UP: tilde = 5; break;
    case UI_KEY_PAGE_DOWN: tilde = 6; break;
    default:
        if (key >= UI_KEY_F1 && key < UI_KEY_F1 + 12) {
            u32 f = key - UI_KEY_F1 + 1;
            // F5 and F9 start debugging and toggle breakpoints.
            if (f == 5 || f == 9) return 0;
            if (f <= 4) {
                n = mod == 1 ? snprintf(text, sizeof(text), "\x1bO%c", (char)('P' + f - 1))
                             : snprintf(text, sizeof(text), "\x1b[1;%u%c", mod, (char)('P' + f - 1));
            } else {
                static const u8 codes[13] = { 0, 0, 0, 0, 0, 15, 17, 18, 19, 20, 21, 23, 24 };
                tilde = codes[f];
            }
        } else if (key >= 'A' && key <= 'Z') {
            // Ctrl+Shift, Alt+Shift and Ctrl+Alt are the application's (or
            // AltGr typing); the rest is typed text.
            if (ctrl && !alt && !shift) {
                text[n++] = (char)(key - 'A' + 1);
            } else if (alt && !ctrl && !shift) {
                text[n++] = 0x1B;
                text[n++] = (char)(key - 'A' + 'a');
            }
        } else if (key >= '0' && key <= '9') {
            if (alt && !ctrl && !shift) {
                text[n++] = 0x1B;
                text[n++] = (char)key;
            }
        }
        break;
    }
    if (final) {
        if (mod == 1 && (screen_modes & TERMINAL_MODE_CURSOR_KEYS)) {
            n = snprintf(text, sizeof(text), "\x1bO%c", final);
        } else if (mod == 1) {
            n = snprintf(text, sizeof(text), "\x1b[%c", final);
        } else {
            n = snprintf(text, sizeof(text), "\x1b[1;%u%c", mod, final);
        }
    } else if (tilde) {
        n = mod == 1 ? snprintf(text, sizeof(text), "\x1b[%u~", tilde) : snprintf(text, sizeof(text), "\x1b[%u;%u~", tilde, mod);
    }
    return ut_bytes(out, capacity, text, n);
}

static void ut_metrics(Ui* ui, f32* cell_w, f32* line_h) {
    const DrawFont* font = &ui->font[UI_FONT_CODE];
    *cell_w = MAX(draw_text_width(font, STR(" ")), 1.0f);
    *line_h = MAX(ceilf(font->line_height), 1.0f);
}

void ui_terminal_fit(Ui* ui, UiRect r, u32* columns, u32* rows) {
    f32 cell_w = 1.0f, line_h = 1.0f;
    ut_metrics(ui, &cell_w, &line_h);
    f32 pad = ui->m.padding * 0.5f;
    // Room for the scroll bar is kept, so it appearing changes nothing.
    f32 w = ui_width(r) - 2.0f * pad - ui->m.scrollbar_width;
    f32 h = ui_height(r) - 2.0f * pad;
    *columns = (u32)MAX(floorf(w / cell_w), 1.0f);
    *rows = (u32)MAX(floorf(h / line_h), 1.0f);
}

// Selection ends in order.
static void ut_selection(const UiTerminalView* view, u64* a_line, u32* a_column, u64* b_line, u32* b_column) {
    b32 anchor_first = view->anchor_line < view->head_line ||
                       (view->anchor_line == view->head_line && view->anchor_column <= view->head_column);
    *a_line = anchor_first ? view->anchor_line : view->head_line;
    *a_column = anchor_first ? view->anchor_column : view->head_column;
    *b_line = anchor_first ? view->head_line : view->anchor_line;
    *b_column = anchor_first ? view->head_column : view->anchor_column;
}

u32 ui_terminal_selection_text(const TerminalScreen* s, const UiTerminalView* view, char* out, u32 capacity) {
    if (!view->selected) return 0;
    u64 a_line = 0, b_line = 0;
    u32 a_column = 0, b_column = 0;
    ut_selection(view, &a_line, &a_column, &b_line, &b_column);
    u64 base = s->alternate ? 0 : s->lines_dropped;
    u32 n = 0;
    for (u64 line = MAX(a_line, base); line <= b_line; ++line) {
        u8 flags = 0;
        u64 index = line - base;
        if (index > 0xFFFFFFFFull || !terminal_line(s, (u32)index, &flags)) break;
        u32 from = line == a_line ? a_column : 0;
        u32 to = line == b_line ? b_column + 1 : s->columns;
        b32 last = line == b_line;
        b32 wrapped = !last && (flags & TERMINAL_LINE_WRAPPED);
        if (n + 2 > capacity) break;
        u32 k = terminal_line_text(s, (u32)index, from, MIN(to, s->columns), out + n, capacity - n - 2);
        if (!wrapped) {
            while (k && out[n + k - 1] == ' ') --k;
        }
        n += k;
        if (!last && !wrapped) {
            out[n++] = '\r';
            out[n++] = '\n';
        }
    }
    return n;
}

static b32 ut_append(char* out, u32* length, u32 capacity, const char* data, u32 n) {
    if (n > capacity - *length) return 0;
    memcpy(out + *length, data, n);
    *length += n;
    return 1;
}

static void ut_copy(Ui* ui, const TerminalScreen* s, const UiTerminalView* view) {
    if (!ui->clipboard_set || !view->selected) return;
    ArenaMark mark = arena_mark(ui->scratch);
    u32 capacity = (u32)MIN(arena_remaining(ui->scratch) / 2, (u64)MB(2));
    char* text = capacity ? (char*)arena_push(ui->scratch, capacity, 1) : 0;
    if (text) {
        u32 n = ui_terminal_selection_text(s, view, text, capacity);
        if (n) ui->clipboard_set(ui->clipboard_user, str_make(text, n));
    }
    arena_restore(mark);
}

// Pastes the clipboard: line breaks become Enter (a carriage return); with
// bracketed paste the text is framed and keeps no escape characters that
// could end the frame early.
static b32 ut_paste(Ui* ui, const TerminalScreen* s, char* out, u32* length, u32 capacity) {
    if (!ui->clipboard_get) return 0;
    ArenaMark mark = arena_mark(ui->scratch);
    String text = ui->clipboard_get(ui->clipboard_user, ui->scratch);
    b32 bracketed = (s->modes & TERMINAL_MODE_BRACKETED_PASTE) != 0;
    b32 ok = 0;
    char* buffer = text.len ? (char*)arena_push(ui->scratch, (u64)text.len + 12, 1) : 0;
    if (buffer) {
        u32 n = 0;
        if (bracketed) {
            memcpy(buffer, "\x1b[200~", 6);
            n = 6;
        }
        for (u32 i = 0; i < text.len; ++i) {
            char ch = text.data[i];
            if (ch == '\r' && i + 1 < text.len && text.data[i + 1] == '\n') continue;
            if (ch == '\n') ch = '\r';
            if (ch == 0x1B && bracketed) continue;
            buffer[n++] = ch;
        }
        if (bracketed) {
            memcpy(buffer + n, "\x1b[201~", 6);
            n += 6;
        }
        ok = ut_append(out, length, capacity, buffer, n);
    }
    arena_restore(mark);
    return ok;
}

static b32 ut_is_space(const TerminalCell* cell) {
    u32 cp = cell->ch & TERMINAL_CODE_POINT_MASK;
    return !(cell->ch & TERMINAL_WIDE_TAIL) && (cp == 0 || cp == ' ');
}

static void ut_colors(const UiColors* c, const u32* palette, const TerminalCell* cell, u32* fg, u32* bg) {
    u32 ch = cell->ch;
    u16 f = cell->fg, b = cell->bg;
    // Bold makes the first eight colors bright, as consoles do.
    if ((ch & TERMINAL_BOLD) && f >= 1 && f <= 8) f = (u16)(f + 8);
    u32 front = f ? terminal_color_rgba(f, palette) : (ch & TERMINAL_FAINT) ? c->text_dim : c->text;
    u32 back = b ? terminal_color_rgba(b, palette) : 0;
    if (ch & TERMINAL_INVERSE) {
        u32 t = front;
        front = back ? back : c->background;
        back = t;
    }
    if (ch & TERMINAL_HIDDEN) front = back ? back : c->background;
    *fg = front;
    *bg = back;   // 0: the background
}

static b32 ut_selected(u64 line, u32 column, u64 a_line, u32 a_column, u64 b_line, u32 b_column) {
    if (line < a_line || line > b_line) return 0;
    if (line == a_line && column < a_column) return 0;
    if (line == b_line && column > b_column) return 0;
    return 1;
}

void ui_terminal(Ui* ui, UiId id, UiRect r, TerminalScreen* s, UiTerminalView* view, char* out, u32* length,
                 u32 capacity, UiTerminalResult* result) {
    memset(result, 0, sizeof(*result));
    const UiColors* c = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiInput* input = &ui->vp->input;
    const DrawFont* font = &ui->font[UI_FONT_CODE];
    f32 cell_w = 1.0f, line_h = 1.0f;
    ut_metrics(ui, &cell_w, &line_h);
    f32 pad = m->padding * 0.5f;
    ui_fill(ui, r, c->background);

    // The screen gets the size that fits.
    u32 columns = 1, rows = 1;
    ui_terminal_fit(ui, r, &columns, &rows);
    terminal_screen_resize(s, columns, rows);
    if (view->columns != s->columns || view->rows != s->rows) {
        view->columns = s->columns;
        view->rows = s->rows;
        result->resized = 1;
    }
    columns = s->columns;
    rows = s->rows;
    if (s->alternate != view->alternate_seen) {
        view->alternate_seen = s->alternate;
        view->selected = 0;
        view->dragging = 0;
        view->scroll_back = 0;
    }
    // Lines that moved into the scrollback keep what is shown in place
    // while the view is scrolled up.
    u64 pushed = s->lines_pushed;
    if (view->scroll_back) view->scroll_back += (u32)MIN(pushed - view->pushed_seen, (u64)0xFFFFFFFFu);
    view->pushed_seen = pushed;
    u32 scrollback = terminal_scrollback_count(s);
    view->scroll_back = MIN(view->scroll_back, scrollback);

    UiRect area = r;
    UiRect bar = ui_cut_right(&area, m->scrollbar_width);
    f32 x0 = area.x0 + pad;
    f32 y0 = area.y0 + pad;
    u64 base = s->alternate ? 0 : s->lines_dropped;

    // The mouse: drag to select, double click for a word, right click to
    // copy or paste, the wheel scrolls.
    UiResponse resp = ui_interact(ui, id, area, 0);
    if (resp.hovered || (resp.held && view->dragging)) ui->vp->cursor = UI_CURSOR_TEXT;
    if (resp.pressed || resp.right_clicked) {
        ui_set_focus(ui, id);
        result->pressed = 1;
    }
    f32 mouse_row = floorf((input->mouse_y - y0) / line_h);
    f32 mouse_column = floorf((input->mouse_x - x0) / cell_w);
    u32 row_at = (u32)MIN(MAX(mouse_row, 0.0f), (f32)(rows - 1));
    u32 column_at = (u32)MIN(MAX(mouse_column, 0.0f), (f32)(columns - 1));
    if (resp.pressed) {
        u64 line = base + (scrollback - view->scroll_back) + row_at;
        if (resp.double_clicked) {
            const TerminalCell* cells = terminal_line(s, (u32)(line - base), 0);
            if (cells && !ut_is_space(&cells[column_at])) {
                u32 from = column_at, to = column_at;
                while (from > 0 && !ut_is_space(&cells[from - 1])) --from;
                while (to + 1 < columns && !ut_is_space(&cells[to + 1])) ++to;
                view->anchor_line = view->head_line = line;
                view->anchor_column = from;
                view->head_column = to;
                view->selected = 1;
            }
            view->dragging = 0;
        } else {
            view->anchor_line = view->head_line = line;
            view->anchor_column = view->head_column = column_at;
            view->selected = 0;
            view->dragging = 1;
        }
    }
    if (resp.held && view->dragging) {
        // Dragging past the edges scrolls.
        if (input->mouse_y < area.y0 && view->scroll_back < scrollback) {
            ++view->scroll_back;
            ui->vp->needs_frame = 1;
        } else if (input->mouse_y > area.y1 && view->scroll_back > 0) {
            --view->scroll_back;
            ui->vp->needs_frame = 1;
        }
        view->head_line = base + (scrollback - view->scroll_back) + row_at;
        view->head_column = column_at;
        if (view->head_line != view->anchor_line || view->head_column != view->anchor_column) view->selected = 1;
    }
    if (!resp.held) view->dragging = 0;
    if (resp.right_clicked) {
        if (view->selected) {
            ut_copy(ui, s, view);
            view->selected = 0;
        } else if (ut_paste(ui, s, out, length, capacity)) {
            result->typed = 1;
        }
    }
    if (input->wheel != 0.0f && !(input->modifiers & UI_MOD_CTRL) && ui_mouse_over(ui, area)) {
        f32 lines = roundf(input->wheel * 3.0f);
        if (lines == 0.0f) lines = input->wheel > 0.0f ? 1.0f : -1.0f;
        if (s->alternate) {
            // A full-screen program (a pager, an editor) has no scrollback:
            // like Windows Terminal, the wheel sends it Up or Down per line,
            // all of them or (when the input is full) none.
            char bytes[16];
            char keys[64 * sizeof(bytes)];
            u32 n = ui_terminal_key_bytes(lines > 0.0f ? UI_KEY_UP : UI_KEY_DOWN, 0, s->modes, bytes, sizeof(bytes));
            u32 count = (u32)MIN(fabsf(lines), 64.0f);
            u32 total = 0;
            for (u32 i = 0; i < count && n; ++i) {
                memcpy(keys + total, bytes, n);
                total += n;
            }
            if (total && ut_append(out, length, capacity, keys, total)) result->typed = 1;
        } else {
            s32 back = (s32)view->scroll_back + (s32)lines;
            u32 before = view->scroll_back;
            view->scroll_back = (u32)MIN(MAX(back, 0), (s32)scrollback);
            if (view->scroll_back != before) ui->vp->needs_frame = 1;
        }
        input->wheel = 0.0f;
    }

    // Keys and typed text, in typing order.
    b32 focused = ui_has_focus(ui, id);
    if (focused && ui_keys_available(ui)) {
        u32 next_text = 0;
        u32 ctrl_space = INVALID_INDEX;   // Windows types a space after Ctrl+Space
        for (u32 k = 0; k <= input->key_count; ++k) {
            while (next_text < input->text_count && input->text_keys[next_text] <= k) {
                u32 at = next_text;
                u32 cp = input->text[next_text++];
                if (cp < 32 || cp == 127 || cp > 0x10FFFF) continue;
                if (cp == ' ' && input->text_keys[at] == ctrl_space) continue;
                char utf8[4];
                u32 n;
                if (cp < 0x80) {
                    utf8[0] = (char)cp;
                    n = 1;
                } else if (cp < 0x800) {
                    utf8[0] = (char)(0xC0 | (cp >> 6));
                    utf8[1] = (char)(0x80 | (cp & 0x3F));
                    n = 2;
                } else if (cp < 0x10000) {
                    utf8[0] = (char)(0xE0 | (cp >> 12));
                    utf8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[2] = (char)(0x80 | (cp & 0x3F));
                    n = 3;
                } else {
                    utf8[0] = (char)(0xF0 | (cp >> 18));
                    utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[3] = (char)(0x80 | (cp & 0x3F));
                    n = 4;
                }
                if (ut_append(out, length, capacity, utf8, n)) result->typed = 1;
            }
            if (k == input->key_count) break;
            UiKeyEvent* key = &input->keys[k];
            if (key->key == UI_KEY_SPACE && (key->modifiers & UI_MOD_CTRL)) ctrl_space = k + 1;
            if (key->consumed) continue;
            u8 mods = key->modifiers;
            // A character typed with this key (letters, AltGr) is sent as text.
            b32 typed_text = next_text < input->text_count && input->text_keys[next_text] == k + 1;
            if ((key->key == 'C' && mods == UI_MOD_CTRL && view->selected) ||
                (key->key == 'C' && mods == (UI_MOD_CTRL | UI_MOD_SHIFT))) {
                ut_copy(ui, s, view);
                view->selected = 0;
                key->consumed = 1;
                continue;
            }
            if ((key->key == 'V' && (mods == UI_MOD_CTRL || mods == (UI_MOD_CTRL | UI_MOD_SHIFT))) ||
                (key->key == UI_KEY_INSERT && mods == UI_MOD_SHIFT)) {
                if (ut_paste(ui, s, out, length, capacity)) result->typed = 1;
                key->consumed = 1;
                continue;
            }
            if ((key->key == UI_KEY_PAGE_UP || key->key == UI_KEY_PAGE_DOWN) && mods == UI_MOD_SHIFT) {
                s32 back = (s32)view->scroll_back + (key->key == UI_KEY_PAGE_UP ? (s32)rows : -(s32)rows);
                view->scroll_back = (u32)MIN(MAX(back, 0), (s32)scrollback);
                key->consumed = 1;
                continue;
            }
            if (typed_text && key->key < 0x100 && (!(mods & UI_MOD_CTRL) || (mods & UI_MOD_ALT))) {
                key->consumed = 1;
                continue;
            }
            char bytes[32];
            u32 n = ui_terminal_key_bytes(key->key, mods, s->modes, bytes, sizeof(bytes));
            if (n) {
                if (ut_append(out, length, capacity, bytes, n)) result->typed = 1;
                key->consumed = 1;
            }
        }
        input->text_count = 0;
        if (result->typed) {
            view->scroll_back = 0;
            view->selected = 0;
        }
    }

    // The scroll bar: an empty track while there is no scrollback.
    if (!scrollback) ui_fill(ui, bar, c->scrollbar);
    {
        f32 content = (f32)(scrollback + rows) * line_h;
        f32 shown = (f32)rows * line_h;
        f32 offset = (f32)(scrollback - view->scroll_back) * line_h;
        if (ui_scrollbar(ui, ui_part_id(id, 1), bar, 0, content, shown, &offset)) {
            f32 first = MIN(MAX(floorf(offset / line_h + 0.5f), 0.0f), (f32)scrollback);
            view->scroll_back = scrollback - (u32)first;
        }
    }

    // Drawing: backgrounds and the selection, then text in runs of one
    // color, then the cursor.
    DrawList* list = &ui->layers[ui->layer];
    const u32* palette = ui->light ? g_terminal_light : g_terminal_dark;
    u32 top = scrollback - view->scroll_back;
    u64 a_line = 0, b_line = 0;
    u32 a_column = 0, b_column = 0;
    if (view->selected) ut_selection(view, &a_line, &a_column, &b_line, &b_column);
    u32 selection_color = focused ? c->selection : c->selection_inactive;
    ui_set_clip(ui, area);
    char run[512];
    for (u32 row = 0; row < rows; ++row) {
        u32 index = top + row;
        const TerminalCell* cells = terminal_line(s, index, 0);
        if (!cells) break;
        f32 y = y0 + (f32)row * line_h;
        if (y >= area.y1) break;
        u64 line = base + index;
        f32 baseline = floorf(y + (line_h + font->ascent - font->descent) * 0.5f + 0.5f);
        for (u32 x = 0; x < columns;) {
            u32 fg = 0, bg = 0;
            ut_colors(c, palette, &cells[x], &fg, &bg);
            b32 selected = view->selected && ut_selected(line, x, a_line, a_column, b_line, b_column);
            u32 color = selected ? selection_color : bg;
            u32 end = x + 1;
            while (end < columns) {
                u32 fg2 = 0, bg2 = 0;
                ut_colors(c, palette, &cells[end], &fg2, &bg2);
                b32 selected2 = view->selected && ut_selected(line, end, a_line, a_column, b_line, b_column);
                if ((selected2 ? selection_color : bg2) != color) break;
                ++end;
            }
            if (color) ui_fill(ui, ui_snap(ui_rect(x0 + (f32)x * cell_w, y, x0 + (f32)end * cell_w, y + line_h)), color);
            x = end;
        }
        for (u32 x = 0; x < columns;) {
            const TerminalCell* cell = &cells[x];
            if (ut_is_space(cell) || (cell->ch & TERMINAL_WIDE_TAIL)) {
                ++x;
                continue;
            }
            u32 fg = 0, bg = 0;
            ut_colors(c, palette, cell, &fg, &bg);
            u32 decoration = cell->ch & (TERMINAL_UNDERLINE | TERMINAL_STRIKE);
            // A run of one color and decoration; a wide character is a run
            // of its own, drawn at its cell.
            u32 start = x;
            u32 n = 0;
            b32 wide = (cell->ch & TERMINAL_WIDE) != 0;
            while (x < columns) {
                const TerminalCell* next = &cells[x];
                if (next->ch & TERMINAL_WIDE_TAIL) break;
                u32 fg2 = 0, bg2 = 0;
                ut_colors(c, palette, next, &fg2, &bg2);
                if (x > start && (fg2 != fg || (next->ch & (TERMINAL_UNDERLINE | TERMINAL_STRIKE)) != decoration ||
                                  (next->ch & TERMINAL_WIDE))) {
                    break;
                }
                if (n + 4 > sizeof(run)) break;
                n += terminal_line_text(s, index, x, x + 1, run + n, (u32)sizeof(run) - n);
                ++x;
                if (wide) break;
            }
            u32 cells_used = wide ? 2u : x - start;
            f32 left = x0 + (f32)start * cell_w;
            draw_text_at(list, font, left, left, baseline, str_make(run, n), fg);
            if (decoration & TERMINAL_UNDERLINE) {
                f32 uy = MIN(baseline + 1.0f, y + line_h - 1.0f);
                ui_fill(ui, ui_rect(left, uy, left + (f32)cells_used * cell_w, uy + 1.0f), fg);
            }
            if (decoration & TERMINAL_STRIKE) {
                f32 sy = floorf(y + line_h * 0.5f);
                ui_fill(ui, ui_rect(left, sy, left + (f32)cells_used * cell_w, sy + 1.0f), fg);
            }
        }
    }
    // The cursor, where the program writes (on the screen, not the scrollback).
    if (!(s->modes & TERMINAL_MODE_HIDE_CURSOR)) {
        u32 index = terminal_scrollback_count(s) + s->cursor.y;
        if (index >= top && index < top + rows) {
            u32 row = index - top;
            u32 x = MIN(s->cursor.x, columns - 1);
            const TerminalCell* cells = terminal_line(s, index, 0);
            f32 y = y0 + (f32)row * line_h;
            u32 width = cells && (cells[x].ch & TERMINAL_WIDE) ? 2u : 1u;
            UiRect box = ui_snap(ui_rect(x0 + (f32)x * cell_w, y, x0 + (f32)(x + width) * cell_w, y + line_h));
            if (focused) {
                ui_fill(ui, box, c->caret);
                if (cells && !ut_is_space(&cells[x]) && !(cells[x].ch & TERMINAL_WIDE_TAIL)) {
                    u32 n = terminal_line_text(s, index, x, x + 1, run, (u32)sizeof(run));
                    f32 baseline = floorf(y + (line_h + font->ascent - font->descent) * 0.5f + 0.5f);
                    draw_text_at(list, font, box.x0, box.x0, baseline, str_make(run, n), c->background);
                }
            } else {
                ui_outline(ui, box, 1.0f, c->caret);
            }
        }
    }
    ui_reset_clip(ui);
}
