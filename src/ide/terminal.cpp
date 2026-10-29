// terminal.cpp - the terminal emulator and the shell's runner (see
// terminal.h).
#include "ide/terminal.h"

#include <stdio.h>

// ---------------------------------------------------------------------------
// Characters and colors.

struct TerminalRange {
    u32 first, last;
};

// Combining marks and zero width characters: drawn with the character before
// them, so they take no cell (and are not kept).
static const TerminalRange g_zero_width[] = {
    { 0x0300, 0x036F }, { 0x0483, 0x0489 }, { 0x0591, 0x05BD }, { 0x0610, 0x061A }, { 0x064B, 0x065F },
    { 0x0E31, 0x0E31 }, { 0x0E34, 0x0E3A }, { 0x0E47, 0x0E4E }, { 0x1AB0, 0x1AFF }, { 0x1DC0, 0x1DFF },
    { 0x200B, 0x200F }, { 0x202A, 0x202E }, { 0x2060, 0x2064 }, { 0x20D0, 0x20FF }, { 0xFE00, 0xFE0F },
    { 0xFE20, 0xFE2F }, { 0xFEFF, 0xFEFF }, { 0xE0100, 0xE01EF },
};

// East Asian wide and fullwidth characters and emoji: two cells, as ConPTY
// and Windows Terminal count them.
static const TerminalRange g_wide[] = {
    { 0x1100, 0x115F }, { 0x231A, 0x231B }, { 0x2329, 0x232A }, { 0x23E9, 0x23EC }, { 0x23F0, 0x23F0 },
    { 0x23F3, 0x23F3 }, { 0x25FD, 0x25FE }, { 0x2614, 0x2615 }, { 0x2648, 0x2653 }, { 0x267F, 0x267F },
    { 0x2693, 0x2693 }, { 0x26A1, 0x26A1 }, { 0x26AA, 0x26AB }, { 0x26BD, 0x26BE }, { 0x26C4, 0x26C5 },
    { 0x26CE, 0x26CE }, { 0x26D4, 0x26D4 }, { 0x26EA, 0x26EA }, { 0x26F2, 0x26F3 }, { 0x26F5, 0x26F5 },
    { 0x26FA, 0x26FA }, { 0x26FD, 0x26FD }, { 0x2705, 0x2705 }, { 0x270A, 0x270B }, { 0x2728, 0x2728 },
    { 0x274C, 0x274C }, { 0x274E, 0x274E }, { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2795, 0x2797 },
    { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF }, { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 },
    { 0x2E80, 0x303E }, { 0x3041, 0x33FF }, { 0x3400, 0x4DBF }, { 0x4E00, 0x9FFF }, { 0xA000, 0xA4CF },
    { 0xA960, 0xA97F }, { 0xAC00, 0xD7A3 }, { 0xF900, 0xFAFF }, { 0xFE10, 0xFE19 }, { 0xFE30, 0xFE6F },
    { 0xFF00, 0xFF60 }, { 0xFFE0, 0xFFE6 }, { 0x16FE0, 0x16FE4 }, { 0x17000, 0x18CFF }, { 0x1B000, 0x1B2FF },
    { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF }, { 0x1F18E, 0x1F18E }, { 0x1F191, 0x1F19A }, { 0x1F200, 0x1F251 },
    { 0x1F300, 0x1F320 }, { 0x1F32D, 0x1F335 }, { 0x1F337, 0x1F37C }, { 0x1F37E, 0x1F393 }, { 0x1F3A0, 0x1F3CA },
    { 0x1F3CF, 0x1F3D3 }, { 0x1F3E0, 0x1F3F0 }, { 0x1F3F4, 0x1F3F4 }, { 0x1F3F8, 0x1F43E }, { 0x1F440, 0x1F440 },
    { 0x1F442, 0x1F4FC }, { 0x1F4FF, 0x1F53D }, { 0x1F54B, 0x1F54E }, { 0x1F550, 0x1F567 }, { 0x1F57A, 0x1F57A },
    { 0x1F595, 0x1F596 }, { 0x1F5A4, 0x1F5A4 }, { 0x1F5FB, 0x1F64F }, { 0x1F680, 0x1F6C5 }, { 0x1F6CC, 0x1F6CC },
    { 0x1F6D0, 0x1F6D2 }, { 0x1F6D5, 0x1F6D7 }, { 0x1F6EB, 0x1F6EC }, { 0x1F6F4, 0x1F6FC }, { 0x1F7E0, 0x1F7EB },
    { 0x1F90C, 0x1F93A }, { 0x1F93C, 0x1F945 }, { 0x1F947, 0x1F9FF }, { 0x1FA70, 0x1FAFF }, { 0x20000, 0x2FFFD },
    { 0x30000, 0x3FFFD },
};

static b32 terminal_in(const TerminalRange* ranges, u32 count, u32 cp) {
    u32 lo = 0, hi = count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (cp < ranges[mid].first) hi = mid;
        else if (cp > ranges[mid].last) lo = mid + 1;
        else return 1;
    }
    return 0;
}

u32 terminal_char_width(u32 cp) {
    if (cp < 0x300) return 1;
    if (terminal_in(g_zero_width, ARRAY_COUNT(g_zero_width), cp)) return 0;
    return terminal_in(g_wide, ARRAY_COUNT(g_wide), cp) ? 2u : 1u;
}

static u32 terminal_rgba(u32 r, u32 g, u32 b) {
    return r | (g << 8) | (b << 16) | (0xFFu << 24);
}

u32 terminal_color_rgba(u16 color, const u32* palette16) {
    if (color & TERMINAL_COLOR_RGB) {
        u32 r = (color >> 10) & 31, g = (color >> 5) & 31, b = color & 31;
        return terminal_rgba((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2));
    }
    u32 index = color ? (u32)color - 1 : 0;
    if (index < 16) return palette16[index];
    if (index < 232) {
        static const u8 levels[6] = { 0, 95, 135, 175, 215, 255 };
        index -= 16;
        return terminal_rgba(levels[index / 36], levels[(index / 6) % 6], levels[index % 6]);
    }
    if (index < 256) {
        u32 gray = 8 + 10 * (index - 232);
        return terminal_rgba(gray, gray, gray);
    }
    return palette16[7];
}

// ---------------------------------------------------------------------------
// The screen.

enum TerminalParseState {
    TS_GROUND = 0,
    TS_ESCAPE,
    TS_ESCAPE_CHARSET,   // ESC ( and friends: one more byte
    TS_CSI,
    TS_STRING,           // OSC, DCS, SOS, PM, APC: skipped up to BEL or ST
    TS_STRING_ESCAPE,    // ESC inside one
};

u64 terminal_screen_memory_required(u32 max_columns, u32 max_rows, u32 scrollback) {
    u64 lines = (u64)scrollback + max_rows;
    return (lines + max_rows) * max_columns * sizeof(TerminalCell) + lines + max_rows + 4 * 64;
}

static TerminalCell* ts_row(TerminalScreen* s, u32 row) {
    if (s->alternate) return s->alt + (u64)row * s->max_columns;
    u32 index = (s->line_first + s->line_count - s->rows + row) % s->line_capacity;
    return s->lines + (u64)index * s->max_columns;
}

static u8* ts_row_flags(TerminalScreen* s, u32 row) {
    if (s->alternate) return s->alt_flags + row;
    return s->line_flags + (s->line_first + s->line_count - s->rows + row) % s->line_capacity;
}

static void ts_clear_cells(TerminalCell* cells, u32 from, u32 to, u16 bg) {
    for (u32 i = from; i < to; ++i) {
        cells[i].ch = 0;
        cells[i].fg = TERMINAL_COLOR_DEFAULT;
        cells[i].bg = bg;
    }
}

static void ts_clear_row(TerminalScreen* s, u32 row, u16 bg) {
    ts_clear_cells(ts_row(s, row), 0, s->max_columns, bg);
    *ts_row_flags(s, row) = 0;
}

static void ts_default_cursor(TerminalCursor* c) {
    memset(c, 0, sizeof(*c));
}

void terminal_screen_reset(TerminalScreen* s) {
    s->alternate = 0;
    s->line_first = 0;
    s->line_count = s->rows;
    for (u32 i = 0; i < s->line_capacity; ++i) {
        ts_clear_cells(s->lines + (u64)i * s->max_columns, 0, s->max_columns, TERMINAL_COLOR_DEFAULT);
        s->line_flags[i] = 0;
    }
    for (u32 i = 0; i < s->max_rows; ++i) {
        ts_clear_cells(s->alt + (u64)i * s->max_columns, 0, s->max_columns, TERMINAL_COLOR_DEFAULT);
        s->alt_flags[i] = 0;
    }
    ts_default_cursor(&s->cursor);
    ts_default_cursor(&s->saved);
    s->scroll_top = 0;
    s->scroll_bottom = s->rows - 1;
    s->modes = 0;
    s->state = TS_GROUND;
    s->utf8_left = 0;
    s->param_count = 0;
    s->answer_length = 0;
    ++s->version;
}

b32 terminal_screen_init(TerminalScreen* s, Arena* arena, u32 max_columns, u32 max_rows, u32 scrollback,
                         u32 columns, u32 rows) {
    memset(s, 0, sizeof(*s));
    if (max_columns == 0 || max_rows == 0) return 0;
    s->max_columns = max_columns;
    s->max_rows = max_rows;
    s->line_capacity = scrollback + max_rows;
    s->lines = ARENA_PUSH_ARRAY_NOZERO(arena, TerminalCell, (u64)s->line_capacity * max_columns);
    s->line_flags = (u8*)arena_push(arena, s->line_capacity, 64);
    s->alt = ARENA_PUSH_ARRAY_NOZERO(arena, TerminalCell, (u64)max_rows * max_columns);
    s->alt_flags = (u8*)arena_push(arena, max_rows, 64);
    if (!s->lines || !s->line_flags || !s->alt || !s->alt_flags) return 0;
    s->columns = MAX(MIN(columns, max_columns), 1u);
    s->rows = MAX(MIN(rows, max_rows), 1u);
    terminal_screen_reset(s);
    return 1;
}

const TerminalCell* terminal_line(const TerminalScreen* s, u32 index, u8* flags) {
    if (s->alternate) {
        if (index >= s->rows) return 0;
        if (flags) *flags = s->alt_flags[index];
        return s->alt + (u64)index * s->max_columns;
    }
    if (index >= s->line_count) return 0;
    u32 at = (s->line_first + index) % s->line_capacity;
    if (flags) *flags = s->line_flags[at];
    return s->lines + (u64)at * s->max_columns;
}

static u32 ts_utf8(u32 cp, char* out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

u32 terminal_line_text(const TerminalScreen* s, u32 index, u32 from, u32 to, char* out, u32 capacity) {
    const TerminalCell* cells = terminal_line(s, index, 0);
    if (!cells) return 0;
    to = MIN(to, s->max_columns);
    u32 n = 0;
    for (u32 x = from; x < to; ++x) {
        u32 ch = cells[x].ch;
        if (ch & TERMINAL_WIDE_TAIL) continue;
        u32 cp = ch & TERMINAL_CODE_POINT_MASK;
        if (cp == 0) cp = ' ';
        char utf8[4];
        u32 len = ts_utf8(cp, utf8);
        if (n + len > capacity) break;
        memcpy(out + n, utf8, len);
        n += len;
    }
    return n;
}

// A new line at the end of the ring (the oldest goes when it is full).
static void ts_append_line(TerminalScreen* s) {
    if (s->line_count < s->line_capacity) {
        ++s->line_count;
    } else {
        s->line_first = (s->line_first + 1) % s->line_capacity;
        ++s->lines_dropped;
    }
    u32 at = (s->line_first + s->line_count - 1) % s->line_capacity;
    ts_clear_cells(s->lines + (u64)at * s->max_columns, 0, s->max_columns, s->cursor.bg);
    s->line_flags[at] = 0;
}

static void ts_copy_row(TerminalScreen* s, u32 to, u32 from) {
    memcpy(ts_row(s, to), ts_row(s, from), (u64)s->max_columns * sizeof(TerminalCell));
    *ts_row_flags(s, to) = *ts_row_flags(s, from);
}

// Scrolls rows [top, bottom] up by n. Lines leaving the top of the whole
// main screen go to the scrollback when `keep` is set.
static void ts_scroll_up(TerminalScreen* s, u32 top, u32 bottom, u32 n, b32 keep) {
    if (top > bottom || bottom >= s->rows) return;
    n = MIN(n, bottom - top + 1);
    if (n == 0) return;
    if (keep && !s->alternate && top == 0 && bottom == s->rows - 1) {
        for (u32 i = 0; i < n; ++i) {
            ts_append_line(s);
            ++s->lines_pushed;
        }
        return;
    }
    for (u32 row = top; row + n <= bottom; ++row) ts_copy_row(s, row, row + n);
    for (u32 row = bottom + 1 - n; row <= bottom; ++row) ts_clear_row(s, row, s->cursor.bg);
}

static void ts_scroll_down(TerminalScreen* s, u32 top, u32 bottom, u32 n) {
    if (top > bottom || bottom >= s->rows) return;
    n = MIN(n, bottom - top + 1);
    if (n == 0) return;
    for (u32 row = bottom; row >= top + n; --row) ts_copy_row(s, row, row - n);
    for (u32 row = top; row < top + n; ++row) ts_clear_row(s, row, s->cursor.bg);
}

static void ts_index(TerminalScreen* s) {
    TerminalCursor* c = &s->cursor;
    if (c->y == s->scroll_bottom) ts_scroll_up(s, s->scroll_top, s->scroll_bottom, 1, 1);
    else if (c->y + 1 < s->rows) ++c->y;
}

static void ts_reverse_index(TerminalScreen* s) {
    TerminalCursor* c = &s->cursor;
    if (c->y == s->scroll_top) ts_scroll_down(s, s->scroll_top, s->scroll_bottom, 1);
    else if (c->y > 0) --c->y;
}

// Clears whatever is left of a wide character whose other half the cell at
// x is about to lose.
static void ts_break_wide(TerminalScreen* s, TerminalCell* cells, u32 x) {
    if (cells[x].ch & TERMINAL_WIDE_TAIL) {
        if (x > 0) ts_clear_cells(cells, x - 1, x, cells[x - 1].bg);
    } else if ((cells[x].ch & TERMINAL_WIDE) && x + 1 < s->max_columns) {
        ts_clear_cells(cells, x + 1, x + 2, cells[x + 1].bg);
    }
}

static void ts_print(TerminalScreen* s, u32 cp) {
    u32 width = terminal_char_width(cp);
    if (width == 0) return;
    TerminalCursor* c = &s->cursor;
    b32 autowrap = !(s->modes & TERMINAL_MODE_NO_AUTOWRAP);
    if (width > s->columns) return;
    if (c->wrap_pending || c->x + width > s->columns) {
        if (autowrap) {
            *ts_row_flags(s, c->y) |= TERMINAL_LINE_WRAPPED;
            c->x = 0;
            ts_index(s);
        } else {
            c->x = s->columns - width;
        }
        c->wrap_pending = 0;
    }
    TerminalCell* cells = ts_row(s, c->y);
    ts_break_wide(s, cells, c->x);
    if (width == 2) ts_break_wide(s, cells, c->x + 1);
    u32 attributes = c->attributes;
    cells[c->x].ch = cp | attributes | (width == 2 ? (u32)TERMINAL_WIDE : 0u);
    cells[c->x].fg = c->fg;
    cells[c->x].bg = c->bg;
    if (width == 2) {
        cells[c->x + 1].ch = TERMINAL_WIDE_TAIL | attributes;
        cells[c->x + 1].fg = c->fg;
        cells[c->x + 1].bg = c->bg;
    }
    if (c->x + width >= s->columns) {
        c->x = s->columns - 1;
        c->wrap_pending = autowrap;
    } else {
        c->x += width;
    }
}

static void ts_answer(TerminalScreen* s, const char* text, u32 length) {
    if (s->answer_length + length > TERMINAL_ANSWER_CAPACITY) return;
    memcpy(s->answer + s->answer_length, text, length);
    s->answer_length += length;
}

static u32 ts_param(const TerminalScreen* s, u32 index, u32 fallback) {
    u32 value = index < s->param_count ? s->params[index] : 0;
    return value ? value : fallback;
}

// Rows CUP and VPA can reach: the scroll region in origin mode.
static void ts_move_to(TerminalScreen* s, u32 x, u32 y) {
    TerminalCursor* c = &s->cursor;
    u32 top = c->origin ? s->scroll_top : 0;
    u32 bottom = c->origin ? s->scroll_bottom : s->rows - 1;
    c->x = MIN(x, s->columns - 1);
    c->y = MIN(top + y, bottom);
    c->wrap_pending = 0;
}

static void ts_erase_display(TerminalScreen* s, u32 mode) {
    TerminalCursor* c = &s->cursor;
    if (mode == 3) {
        // The scrollback.
        if (!s->alternate && s->line_count > s->rows) {
            s->line_first = (s->line_first + s->line_count - s->rows) % s->line_capacity;
            s->line_count = s->rows;
        }
        return;
    }
    u32 from = mode == 0 ? c->y + 1 : 0;
    u32 to = mode == 1 ? c->y : s->rows;
    for (u32 row = from; row < to; ++row) ts_clear_row(s, row, c->bg);
    TerminalCell* cells = ts_row(s, c->y);
    if (mode == 0) {
        ts_break_wide(s, cells, c->x);
        ts_clear_cells(cells, c->x, s->max_columns, c->bg);
        *ts_row_flags(s, c->y) = 0;
    } else if (mode == 1) {
        ts_break_wide(s, cells, c->x);
        ts_clear_cells(cells, 0, c->x + 1, c->bg);
    } else {
        ts_clear_row(s, c->y, c->bg);
    }
}

static void ts_erase_line(TerminalScreen* s, u32 mode) {
    TerminalCursor* c = &s->cursor;
    TerminalCell* cells = ts_row(s, c->y);
    ts_break_wide(s, cells, c->x);
    if (mode == 0) {
        ts_clear_cells(cells, c->x, s->max_columns, c->bg);
        *ts_row_flags(s, c->y) = 0;
    } else if (mode == 1) {
        ts_clear_cells(cells, 0, c->x + 1, c->bg);
    } else {
        ts_clear_row(s, c->y, c->bg);
    }
}

static u16 ts_rgb(u32 r, u32 g, u32 b) {
    return (u16)(TERMINAL_COLOR_RGB | ((MIN(r, 255u) >> 3) << 10) | ((MIN(g, 255u) >> 3) << 5) | (MIN(b, 255u) >> 3));
}

static void ts_sgr(TerminalScreen* s) {
    TerminalCursor* c = &s->cursor;
    if (s->param_count == 0) {
        c->attributes = 0;
        c->fg = c->bg = TERMINAL_COLOR_DEFAULT;
        return;
    }
    for (u32 i = 0; i < s->param_count; ++i) {
        u32 p = s->params[i];
        switch (p) {
        case 0:
            c->attributes = 0;
            c->fg = c->bg = TERMINAL_COLOR_DEFAULT;
            break;
        case 1: c->attributes |= TERMINAL_BOLD; break;
        case 2: c->attributes |= TERMINAL_FAINT; break;
        case 3: c->attributes |= TERMINAL_ITALIC; break;
        case 4: c->attributes |= TERMINAL_UNDERLINE; break;
        case 7: c->attributes |= TERMINAL_INVERSE; break;
        case 8: c->attributes |= TERMINAL_HIDDEN; break;
        case 9: c->attributes |= TERMINAL_STRIKE; break;
        case 21:
        case 22: c->attributes &= ~(u32)(TERMINAL_BOLD | TERMINAL_FAINT); break;
        case 23: c->attributes &= ~(u32)TERMINAL_ITALIC; break;
        case 24: c->attributes &= ~(u32)TERMINAL_UNDERLINE; break;
        case 27: c->attributes &= ~(u32)TERMINAL_INVERSE; break;
        case 28: c->attributes &= ~(u32)TERMINAL_HIDDEN; break;
        case 29: c->attributes &= ~(u32)TERMINAL_STRIKE; break;
        case 39: c->fg = TERMINAL_COLOR_DEFAULT; break;
        case 49: c->bg = TERMINAL_COLOR_DEFAULT; break;
        case 38:
        case 48: {
            u16 color = TERMINAL_COLOR_DEFAULT;
            b32 valid = 0;
            u32 mode = i + 1 < s->param_count ? s->params[i + 1] : 0;
            if (mode == 5 && i + 2 < s->param_count) {
                color = (u16)(1 + MIN(s->params[i + 2], 255u));
                valid = 1;
                i += 2;
            } else if (mode == 2 && i + 4 < s->param_count) {
                color = ts_rgb(s->params[i + 2], s->params[i + 3], s->params[i + 4]);
                valid = 1;
                i += 4;
            } else {
                i = s->param_count;   // malformed: the rest means nothing
            }
            if (valid) {
                if (p == 38) c->fg = color;
                else c->bg = color;
            }
            break;
        }
        default:
            if (p >= 30 && p <= 37) c->fg = (u16)(1 + p - 30);
            else if (p >= 40 && p <= 47) c->bg = (u16)(1 + p - 40);
            else if (p >= 90 && p <= 97) c->fg = (u16)(1 + 8 + p - 90);
            else if (p >= 100 && p <= 107) c->bg = (u16)(1 + 8 + p - 100);
            break;
        }
    }
}

static void ts_set_alternate(TerminalScreen* s, b32 on, b32 save_cursor, b32 clear) {
    if (on == s->alternate) return;
    if (on) {
        if (save_cursor) s->saved = s->cursor;
        s->alternate = 1;
        if (clear) {
            for (u32 row = 0; row < s->rows; ++row) ts_clear_row(s, row, TERMINAL_COLOR_DEFAULT);
        }
    } else {
        if (clear) {
            for (u32 row = 0; row < s->rows; ++row) ts_clear_row(s, row, TERMINAL_COLOR_DEFAULT);
        }
        s->alternate = 0;
        if (save_cursor) s->cursor = s->saved;
    }
    s->cursor.x = MIN(s->cursor.x, s->columns - 1);
    s->cursor.y = MIN(s->cursor.y, s->rows - 1);
    s->cursor.wrap_pending = 0;
}

static void ts_set_mode(TerminalScreen* s, b32 on) {
    if (s->private_marker != '?') return;   // ANSI modes (insert, ...) are not supported
    for (u32 i = 0; i < s->param_count; ++i) {
        u32 flag = 0;
        switch (s->params[i]) {
        case 1: flag = TERMINAL_MODE_CURSOR_KEYS; break;
        case 6:
            s->cursor.origin = on;
            ts_move_to(s, 0, 0);
            break;
        case 7:
            if (on) s->modes &= ~(u32)TERMINAL_MODE_NO_AUTOWRAP;
            else s->modes |= TERMINAL_MODE_NO_AUTOWRAP;
            break;
        case 25:
            if (on) s->modes &= ~(u32)TERMINAL_MODE_HIDE_CURSOR;
            else s->modes |= TERMINAL_MODE_HIDE_CURSOR;
            break;
        case 47: ts_set_alternate(s, on, 0, 0); break;
        case 1047: ts_set_alternate(s, on, 0, !on); break;
        case 1049: ts_set_alternate(s, on, 1, on); break;
        case 2004: flag = TERMINAL_MODE_BRACKETED_PASTE; break;
        default: break;
        }
        if (flag) {
            if (on) s->modes |= flag;
            else s->modes &= ~flag;
        }
    }
}

static void ts_csi(TerminalScreen* s, char final) {
    TerminalCursor* c = &s->cursor;
    u32 n = ts_param(s, 0, 1);
    if (s->intermediate) {
        // DECSTR (CSI ! p) is a soft reset; cursor shapes (CSI SP q) and the
        // rest are not supported.
        if (s->intermediate == '!' && final == 'p') {
            c->attributes = 0;
            c->fg = c->bg = TERMINAL_COLOR_DEFAULT;
            c->origin = 0;
            s->modes &= ~(u32)(TERMINAL_MODE_CURSOR_KEYS | TERMINAL_MODE_HIDE_CURSOR | TERMINAL_MODE_NO_AUTOWRAP);
            s->scroll_top = 0;
            s->scroll_bottom = s->rows - 1;
        }
        return;
    }
    if (s->private_marker && final != 'h' && final != 'l' && final != 'c') return;
    switch (final) {
    case 'A': c->y = c->y >= s->scroll_top && c->y - MIN(n, c->y) < s->scroll_top ? s->scroll_top : c->y - MIN(n, c->y);
              c->wrap_pending = 0; break;
    case 'B': c->y = c->y <= s->scroll_bottom ? MIN(c->y + n, s->scroll_bottom) : MIN(c->y + n, s->rows - 1);
              c->wrap_pending = 0; break;
    case 'C':
    case 'a': c->x = MIN(c->x + MIN(n, s->columns), s->columns - 1); c->wrap_pending = 0; break;
    case 'D': c->x -= MIN(n, c->x); c->wrap_pending = 0; break;
    case 'E': c->x = 0; c->y = MIN(c->y + n, s->rows - 1); c->wrap_pending = 0; break;
    case 'F': c->x = 0; c->y -= MIN(n, c->y); c->wrap_pending = 0; break;
    case 'G':
    case '`': c->x = MIN(n - 1, s->columns - 1); c->wrap_pending = 0; break;
    case 'H':
    case 'f': ts_move_to(s, ts_param(s, 1, 1) - 1, ts_param(s, 0, 1) - 1); break;
    case 'd': ts_move_to(s, c->x, n - 1); break;
    case 'e': c->y = MIN(c->y + n, s->rows - 1); c->wrap_pending = 0; break;
    case 'I':
        for (u32 i = 0; i < MIN(n, s->columns); ++i) c->x = MIN((c->x / 8 + 1) * 8, s->columns - 1);
        c->wrap_pending = 0;
        break;
    case 'Z':
        for (u32 i = 0; i < MIN(n, s->columns) && c->x > 0; ++i) c->x = (c->x - 1) / 8 * 8;
        c->wrap_pending = 0;
        break;
    case 'J': ts_erase_display(s, s->param_count ? s->params[0] : 0); break;
    case 'K': ts_erase_line(s, s->param_count ? s->params[0] : 0); break;
    case 'X': {
        TerminalCell* cells = ts_row(s, c->y);
        u32 end = MIN(c->x + MIN(n, s->columns), s->columns);
        ts_break_wide(s, cells, c->x);
        if (end < s->max_columns) ts_break_wide(s, cells, end - 1);
        ts_clear_cells(cells, c->x, end, c->bg);
        c->wrap_pending = 0;
        break;
    }
    case 'P': {
        TerminalCell* cells = ts_row(s, c->y);
        n = MIN(n, s->columns - c->x);
        ts_break_wide(s, cells, c->x);
        memmove(cells + c->x, cells + c->x + n, (u64)(s->columns - c->x - n) * sizeof(TerminalCell));
        ts_clear_cells(cells, s->columns - n, s->columns, c->bg);
        c->wrap_pending = 0;
        break;
    }
    case '@': {
        TerminalCell* cells = ts_row(s, c->y);
        n = MIN(n, s->columns - c->x);
        ts_break_wide(s, cells, c->x);
        memmove(cells + c->x + n, cells + c->x, (u64)(s->columns - c->x - n) * sizeof(TerminalCell));
        ts_clear_cells(cells, c->x, c->x + n, c->bg);
        c->wrap_pending = 0;
        break;
    }
    case 'L':
        if (c->y >= s->scroll_top && c->y <= s->scroll_bottom) ts_scroll_down(s, c->y, s->scroll_bottom, n);
        c->x = 0;
        c->wrap_pending = 0;
        break;
    case 'M':
        if (c->y >= s->scroll_top && c->y <= s->scroll_bottom) ts_scroll_up(s, c->y, s->scroll_bottom, n, 0);
        c->x = 0;
        c->wrap_pending = 0;
        break;
    case 'S': ts_scroll_up(s, s->scroll_top, s->scroll_bottom, n, 0); break;
    case 'T': ts_scroll_down(s, s->scroll_top, s->scroll_bottom, n); break;
    case 'm': ts_sgr(s); break;
    case 'r': {
        u32 top = ts_param(s, 0, 1) - 1;
        u32 bottom = ts_param(s, 1, s->rows) - 1;
        bottom = MIN(bottom, s->rows - 1);
        if (top < bottom) {
            s->scroll_top = top;
            s->scroll_bottom = bottom;
            ts_move_to(s, 0, 0);
        }
        break;
    }
    case 's': s->saved = s->cursor; break;
    case 'u':
        s->cursor = s->saved;
        s->cursor.x = MIN(s->cursor.x, s->columns - 1);
        s->cursor.y = MIN(s->cursor.y, s->rows - 1);
        break;
    case 'h': ts_set_mode(s, 1); break;
    case 'l': ts_set_mode(s, 0); break;
    case 'n':
        if (s->params[0] == 5 && s->param_count) {
            ts_answer(s, "\x1b[0n", 4);
        } else if (s->params[0] == 6 && s->param_count) {
            char text[32];
            u32 row = c->y - (c->origin ? s->scroll_top : 0);
            int length = snprintf(text, sizeof(text), "\x1b[%u;%uR", row + 1, c->x + 1);
            if (length > 0) ts_answer(s, text, (u32)length);
        }
        break;
    case 'c':
        if (s->param_count && s->params[0]) break;
        if (s->private_marker == '>') ts_answer(s, "\x1b[>0;10;1c", 10);
        else if (!s->private_marker) ts_answer(s, "\x1b[?1;2c", 7);
        break;
    default: break;
    }
}

static void ts_escape(TerminalScreen* s, u8 b) {
    TerminalCursor* c = &s->cursor;
    s->state = TS_GROUND;
    switch (b) {
    case '[':
        s->state = TS_CSI;
        s->param_count = 0;
        s->param_started = 0;
        s->private_marker = 0;
        s->intermediate = 0;
        memset(s->params, 0, sizeof(s->params));
        break;
    case ']':
    case 'P':
    case 'X':
    case '^':
    case '_': s->state = TS_STRING; break;
    case '(':
    case ')':
    case '*':
    case '+':
    case '#':
    case '%': s->state = TS_ESCAPE_CHARSET; break;
    case '7': s->saved = s->cursor; break;
    case '8':
        s->cursor = s->saved;
        c->x = MIN(c->x, s->columns - 1);
        c->y = MIN(c->y, s->rows - 1);
        break;
    case 'D': ts_index(s); c->wrap_pending = 0; break;
    case 'E': c->x = 0; ts_index(s); c->wrap_pending = 0; break;
    case 'M': ts_reverse_index(s); c->wrap_pending = 0; break;
    case 'c': terminal_screen_reset(s); break;
    default: break;
    }
}

// C0 controls (also inside escape sequences, as xterm executes them).
static void ts_control(TerminalScreen* s, u8 b) {
    TerminalCursor* c = &s->cursor;
    switch (b) {
    case 8:
        if (c->wrap_pending) c->wrap_pending = 0;
        else if (c->x > 0) --c->x;
        break;
    case 9:
        c->x = MIN((c->x / 8 + 1) * 8, s->columns - 1);
        c->wrap_pending = 0;
        break;
    case 10:
    case 11:
    case 12:
        ts_index(s);
        c->wrap_pending = 0;
        break;
    case 13:
        c->x = 0;
        c->wrap_pending = 0;
        break;
    default: break;
    }
}

void terminal_screen_feed(TerminalScreen* s, const char* data, u32 size) {
    if (size) ++s->version;
    for (u32 i = 0; i < size; ++i) {
        u8 b = (u8)data[i];
        // CAN and SUB end any sequence; ESC starts a new one (except where
        // it may be the string terminator).
        if (b == 0x18 || b == 0x1A) {
            if (s->utf8_left) ts_print(s, 0xFFFD);
            s->utf8_left = 0;
            s->state = TS_GROUND;
            continue;
        }
        if (s->utf8_left && (b & 0xC0) != 0x80) {
            // A sequence cut short.
            s->utf8_left = 0;
            ts_print(s, 0xFFFD);
        }
        switch (s->state) {
        case TS_GROUND:
            if (s->utf8_left) {
                s->utf8_code = (s->utf8_code << 6) | (b & 0x3F);
                if (--s->utf8_left == 0) {
                    u32 cp = s->utf8_code;
                    // Overlong forms, surrogates and values past U+10FFFF.
                    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) || cp < s->utf8_min) cp = 0xFFFD;
                    ts_print(s, cp);
                }
            } else if (b == 0x1B) {
                s->state = TS_ESCAPE;
            } else if (b < 0x20) {
                ts_control(s, b);
            } else if (b < 0x7F) {
                ts_print(s, b);
            } else if (b == 0x7F) {
                // DEL is ignored.
            } else if (b >= 0xC2 && b <= 0xDF) {
                s->utf8_code = b & 0x1F;
                s->utf8_left = 1;
                s->utf8_min = 0x80;
            } else if (b >= 0xE0 && b <= 0xEF) {
                s->utf8_code = b & 0x0F;
                s->utf8_left = 2;
                s->utf8_min = 0x800;
            } else if (b >= 0xF0 && b <= 0xF4) {
                s->utf8_code = b & 0x07;
                s->utf8_left = 3;
                s->utf8_min = 0x10000;
            } else {
                ts_print(s, 0xFFFD);
            }
            break;
        case TS_ESCAPE:
            if (b < 0x20 && b != 0x1B) ts_control(s, b);
            else if (b == 0x1B) s->state = TS_ESCAPE;
            else ts_escape(s, b);
            break;
        case TS_ESCAPE_CHARSET:
            s->state = b == 0x1B ? TS_ESCAPE : TS_GROUND;
            break;
        case TS_CSI:
            if (b >= '0' && b <= '9') {
                if (s->param_count == 0) s->param_count = 1;
                if (s->param_count <= TERMINAL_MAX_PARAMS) {
                    u32* p = &s->params[s->param_count - 1];
                    *p = MIN(*p * 10 + (u32)(b - '0'), 65535u);
                }
                s->param_started = 1;
            } else if (b == ';' || b == ':') {
                if (s->param_count == 0) s->param_count = 1;
                if (s->param_count < TERMINAL_MAX_PARAMS) ++s->param_count;
                else s->param_count = TERMINAL_MAX_PARAMS + 1;   // the rest is ignored
            } else if (b >= 0x3C && b <= 0x3F) {
                if (!s->param_started && s->param_count == 0) s->private_marker = (char)b;
            } else if (b >= 0x20 && b <= 0x2F) {
                s->intermediate = (char)b;
            } else if (b >= 0x40 && b <= 0x7E) {
                s->param_count = MIN(s->param_count, (u32)TERMINAL_MAX_PARAMS);
                s->state = TS_GROUND;
                ts_csi(s, (char)b);
            } else if (b == 0x1B) {
                s->state = TS_ESCAPE;
            } else if (b < 0x20) {
                ts_control(s, b);
            } else {
                s->state = TS_GROUND;   // not a CSI byte: the sequence is dropped
            }
            break;
        case TS_STRING:
            if (b == 0x07) s->state = TS_GROUND;
            else if (b == 0x1B) s->state = TS_STRING_ESCAPE;
            break;
        case TS_STRING_ESCAPE:
            if (b == '\\') {
                s->state = TS_GROUND;
            } else if (b == 0x1B) {
                s->state = TS_STRING_ESCAPE;
            } else {
                s->state = TS_ESCAPE;
                ts_escape(s, b);
            }
            break;
        default: s->state = TS_GROUND; break;
        }
    }
}

// The main screen's rows change; `cursor_y` is the main screen's cursor row.
static void ts_resize_main(TerminalScreen* s, u32 rows, u32* cursor_y) {
    if (rows > s->rows) {
        // Blank lines below (the oldest scrollback lines go when the ring is full).
        for (u32 i = s->rows; i < rows; ++i) ts_append_line(s);
    } else if (rows < s->rows) {
        // Lines below the cursor go first; then lines above it move into
        // the scrollback.
        u32 remove = s->rows - rows;
        u32 below = s->rows - 1 - MIN(*cursor_y, s->rows - 1);
        u32 dropped = MIN(below, remove);
        s->line_count -= dropped;
        u32 up = remove - dropped;
        *cursor_y = MIN(*cursor_y, s->rows - 1) - up;
        s->lines_pushed += up;
    }
}

void terminal_screen_resize(TerminalScreen* s, u32 columns, u32 rows) {
    columns = MAX(MIN(columns, s->max_columns), 1u);
    rows = MAX(MIN(rows, s->max_rows), 1u);
    if (columns == s->columns && rows == s->rows) return;
    u32 old_rows = s->rows;
    TerminalCursor* main_cursor = s->alternate ? &s->saved : &s->cursor;
    ts_resize_main(s, rows, &main_cursor->y);
    if (rows > old_rows) {
        for (u32 row = old_rows; row < rows; ++row) {
            ts_clear_cells(s->alt + (u64)row * s->max_columns, 0, s->max_columns, TERMINAL_COLOR_DEFAULT);
            s->alt_flags[row] = 0;
        }
    }
    s->columns = columns;
    s->rows = rows;
    s->scroll_top = 0;
    s->scroll_bottom = rows - 1;
    TerminalCursor* cursors[2] = { &s->cursor, &s->saved };
    for (u32 i = 0; i < 2; ++i) {
        cursors[i]->x = MIN(cursors[i]->x, columns - 1);
        cursors[i]->y = MIN(cursors[i]->y, rows - 1);
        cursors[i]->wrap_pending = 0;
    }
    ++s->version;
}

// ---------------------------------------------------------------------------
// The shell.

// `dir`/`name` when that file exists, as a quoted argument.
static b32 terminal_try_shell(Arena* scratch, String dir, String name, char* out, u32* length, u32 capacity) {
    dir = str_trim(dir);
    if (dir.len >= 2 && dir.data[0] == '"' && dir.data[dir.len - 1] == '"') dir = str_make(dir.data + 1, dir.len - 2);
    while (dir.len > 1 && char_is_sep(dir.data[dir.len - 1])) --dir.len;
    if (dir.len == 0) return 0;
    ArenaMark mark = arena_mark(scratch);
    String path = str_concat3(scratch, dir, STR(PATH_SEP_STR), name);
    b32 found = path.len && platform_file_exists(scratch, path);
    if (found) {
        *length = 0;
        out[0] = 0;
        found = platform_append_argument(out, length, capacity, path);
    }
    arena_restore(mark);
    return found;
}

b32 terminal_shell_command(Arena* scratch, String path_list, String system_root, char* out, u32 capacity) {
    if (capacity == 0) return 0;
    out[0] = 0;
    u32 length = 0;
#if defined(_WIN32)
    const char separator = ';';
    String pwsh = STR("pwsh.exe");
#else
    const char separator = ':';
    String pwsh = STR("pwsh");
#endif
    String dir;
    b32 found = 0;
    while (!found && str_next_token(&path_list, separator, &dir)) {
        found = terminal_try_shell(scratch, dir, pwsh, out, &length, capacity);
    }
    if (found) return platform_append_argument(out, &length, capacity, STR("-NoLogo"));
#if defined(_WIN32)
    // Windows PowerShell is part of Windows.
    if (!system_root.len) system_root = STR("C:\\Windows");
    while (system_root.len > 1 && char_is_sep(system_root.data[system_root.len - 1])) --system_root.len;
    ArenaMark mark = arena_mark(scratch);
    String path = str_concat(scratch, system_root, STR("\\System32\\WindowsPowerShell\\v1.0\\powershell.exe"));
    b32 ok = path.len && platform_append_argument(out, &length, capacity, path) &&
             platform_append_argument(out, &length, capacity, STR("-NoLogo"));
    arena_restore(mark);
    return ok;
#else
    (void)system_root;
    return platform_append_argument(out, &length, capacity, STR("/bin/sh"));
#endif
}

static void tr_lock(volatile u32* lock) {
    while (atomic_cas_u32(lock, 0, 1) != 0) cpu_relax();
}

static void tr_unlock(volatile u32* lock) {
    atomic_store_u32(lock, 0);
}

static void tr_notify(TerminalRunner* r) {
    if (r->notify && atomic_cas_u32(&r->notify_pending, 0, 1) == 0) r->notify(r->user);
}

static void tr_set_state(TerminalRunner* r, u32 state) {
    atomic_store_u32(&r->state, state);
    // A state change always reaches the UI, even while output is pending.
    atomic_store_u32(&r->notify_pending, 0);
    tr_notify(r);
}

// Appends to the output ring, waiting while the UI has not drained it (the
// shell then waits too: nothing is lost).
static void tr_output(TerminalRunner* r, const char* data, u32 size) {
    while (size) {
        u64 head = r->output_head;
        u64 tail = atomic_load_u64(&r->output_tail);
        u64 room = TERMINAL_OUTPUT_RING - (head - tail);
        if (room == 0) {
            if (atomic_load_u32(&r->quit)) return;
            tr_notify(r);
            platform_sleep_ms(2);
            continue;
        }
        u32 n = (u32)MIN((u64)size, room);
        u32 at = (u32)(head & (TERMINAL_OUTPUT_RING - 1));
        u32 first = MIN(n, (u32)(TERMINAL_OUTPUT_RING - at));
        memcpy(r->output + at, data, first);
        memcpy(r->output, data + first, n - first);
        atomic_store_u64(&r->output_head, head + n);
        data += n;
        size -= n;
    }
    tr_notify(r);
}

static void tr_print(TerminalRunner* r, const char* text) {
    tr_output(r, text, (u32)strlen(text));
}

// Starts the session the UI asked for, ending the one that runs first.
static void tr_start(TerminalRunner* r, b32* active) {
    if (*active) {
        tr_lock(&r->pty_lock);
        if (atomic_load_u32(&r->pty_live)) platform_terminal_kill(&r->pty);
        tr_unlock(&r->pty_lock);
        platform_semaphore_wait(&r->ended);
        *active = 0;
    }
    arena_reset(&r->scratch);
    tr_lock(&r->request_lock);
    String command = str_copy(&r->scratch, str_cstr(r->command));
    String directory = str_copy(&r->scratch, str_cstr(r->directory));
    u32 columns = r->columns, rows = r->rows;
    tr_unlock(&r->request_lock);
    // Input typed for the session that ended is dropped.
    atomic_store_u64(&r->input_tail, atomic_load_u64(&r->input_head));
    atomic_store_u32(&r->state, TERMINAL_STARTING);
    if (!command.len) {
        char* line = (char*)arena_push(&r->scratch, TERMINAL_COMMAND_CAPACITY, 1);
        String path_list = str_make("", 0), system_root = str_make("", 0);
        platform_environment(&r->scratch, &r->scratch, "PATH", &path_list);
        platform_environment(&r->scratch, &r->scratch, "SystemRoot", &system_root);
        if (line && terminal_shell_command(&r->scratch, path_list, system_root, line, TERMINAL_COMMAND_CAPACITY)) {
            command = str_cstr(line);
        }
    }
    // The new session's output starts here.
    atomic_store_u64(&r->session_head, r->output_head);
    atomic_add_u32(&r->session, 1);
    b32 ok = command.len && platform_terminal_start(&r->pty, &r->scratch, command, directory, columns, rows);
    // A folder that is gone: the IDE's instead.
    if (!ok && command.len && directory.len) {
        ok = platform_terminal_start(&r->pty, &r->scratch, command, str_make("", 0), columns, rows);
    }
    if (!ok) {
        char text[512];
        snprintf(text, sizeof(text), "Unable to start %.*s\r\n", (int)MIN(command.len, 400u), command.data);
        tr_print(r, command.len ? text : "No shell to start.\r\n");
        tr_set_state(r, TERMINAL_FAILED);
        return;
    }
    tr_lock(&r->pty_lock);
    atomic_store_u32(&r->pty_live, 1);
    tr_unlock(&r->pty_lock);
    *active = 1;
    platform_semaphore_signal(&r->reader_wake, 1);
    platform_semaphore_signal(&r->watcher_wake, 1);
    tr_set_state(r, TERMINAL_RUNNING);
}

static void tr_drain_input(TerminalRunner* r) {
    for (;;) {
        u64 tail = r->input_tail;
        u64 head = atomic_load_u64(&r->input_head);
        u32 n = (u32)MIN(head - tail, (u64)TERMINAL_INPUT_RING);
        if (n == 0) return;
        u32 at = (u32)(tail & (TERMINAL_INPUT_RING - 1));
        u32 first = MIN(n, (u32)(TERMINAL_INPUT_RING - at));
        memcpy(r->chunk, r->input + at, first);
        memcpy(r->chunk + first, r->input, n - first);
        atomic_store_u64(&r->input_tail, tail + n);
        tr_lock(&r->pty_lock);
        if (atomic_load_u32(&r->pty_live)) platform_terminal_write(&r->pty, r->chunk, n);
        tr_unlock(&r->pty_lock);
    }
}

static void tr_control_thread(void* data) {
    TerminalRunner* r = (TerminalRunner*)data;
    b32 active = 0;
    for (;;) {
        platform_semaphore_wait(&r->control_wake);
        if (atomic_load_u32(&r->quit)) break;
        if (atomic_cas_u32(&r->start_pending, 1, 0) == 1) tr_start(r, &active);
        if (atomic_cas_u32(&r->resize_pending, 1, 0) == 1) {
            tr_lock(&r->request_lock);
            u32 columns = r->columns, rows = r->rows;
            tr_unlock(&r->request_lock);
            tr_lock(&r->pty_lock);
            if (atomic_load_u32(&r->pty_live)) platform_terminal_resize(&r->pty, columns, rows);
            tr_unlock(&r->pty_lock);
        }
        tr_drain_input(r);
    }
}

static void tr_reader_thread(void* data) {
    TerminalRunner* r = (TerminalRunner*)data;
    for (;;) {
        platform_semaphore_wait(&r->reader_wake);
        if (atomic_load_u32(&r->quit)) break;
        for (;;) {
            u32 n = platform_terminal_read(&r->pty, r->read_buffer, (u32)KB(16));
            if (n == 0) break;
            tr_output(r, r->read_buffer, n);
        }
        platform_semaphore_signal(&r->reader_done, 1);
    }
}

static void tr_watcher_thread(void* data) {
    TerminalRunner* r = (TerminalRunner*)data;
    for (;;) {
        platform_semaphore_wait(&r->watcher_wake);
        if (atomic_load_u32(&r->quit)) break;
        s32 code = platform_terminal_wait(&r->pty);
        // Whatever the shell left running ends; the output ends once read.
        tr_lock(&r->pty_lock);
        platform_terminal_hangup(&r->pty);
        tr_unlock(&r->pty_lock);
        platform_semaphore_wait(&r->reader_done);
        tr_lock(&r->pty_lock);
        atomic_store_u32(&r->pty_live, 0);
        platform_terminal_close(&r->pty);
        tr_unlock(&r->pty_lock);
        atomic_store_u32(&r->exit_code, (u32)code);
        // Before `ended`: a start waiting for it sets the next state.
        tr_set_state(r, TERMINAL_EXITED);
        platform_semaphore_signal(&r->ended, 1);
    }
}

u64 terminal_runner_memory_required(void) {
    return TERMINAL_OUTPUT_RING + 2 * TERMINAL_INPUT_RING + KB(16) + TERMINAL_SCRATCH_CAPACITY + 5 * 64;
}

b32 terminal_runner_init(TerminalRunner* r, Arena* arena, TerminalNotifyFn notify, void* user) {
    memset(r, 0, sizeof(*r));
    r->notify = notify;
    r->user = user;
    r->output = (char*)arena_push(arena, TERMINAL_OUTPUT_RING, 64);
    r->input = (char*)arena_push(arena, TERMINAL_INPUT_RING, 64);
    r->chunk = (char*)arena_push(arena, TERMINAL_INPUT_RING, 64);
    r->read_buffer = (char*)arena_push(arena, KB(16), 64);
    void* scratch = arena_push(arena, TERMINAL_SCRATCH_CAPACITY, 64);
    if (!r->output || !r->input || !r->chunk || !r->read_buffer || !scratch) return 0;
    arena_init(&r->scratch, scratch, TERMINAL_SCRATCH_CAPACITY, "terminal");
    PlatformSemaphore* semaphores[5] = { &r->control_wake, &r->reader_wake, &r->watcher_wake, &r->reader_done,
                                         &r->ended };
    for (u32 i = 0; i < 5; ++i) {
        if (!platform_semaphore_init(semaphores[i])) {
            while (i--) platform_semaphore_destroy(semaphores[i]);
            return 0;
        }
    }
    // Threads that started stay parked on their semaphores when a later one
    // fails; the runner is then unusable but harmless.
    if (!platform_thread_start(&r->reader, tr_reader_thread, r) ||
        !platform_thread_start(&r->watcher, tr_watcher_thread, r) ||
        !platform_thread_start(&r->control, tr_control_thread, r)) {
        return 0;
    }
    r->started = 1;
    return 1;
}

b32 terminal_runner_start(TerminalRunner* r, String command, String directory, u32 columns, u32 rows) {
    if (!r->started || command.len >= TERMINAL_COMMAND_CAPACITY || directory.len >= TERMINAL_PATH_CAPACITY) return 0;
    tr_lock(&r->request_lock);
    memcpy(r->command, command.data, command.len);
    r->command[command.len] = 0;
    memcpy(r->directory, directory.data, directory.len);
    r->directory[directory.len] = 0;
    r->columns = MAX(columns, 1u);
    r->rows = MAX(rows, 1u);
    tr_unlock(&r->request_lock);
    atomic_store_u32(&r->state, TERMINAL_STARTING);
    atomic_store_u32(&r->start_pending, 1);
    platform_semaphore_signal(&r->control_wake, 1);
    return 1;
}

void terminal_runner_resize(TerminalRunner* r, u32 columns, u32 rows) {
    if (!r->started) return;
    tr_lock(&r->request_lock);
    r->columns = MAX(columns, 1u);
    r->rows = MAX(rows, 1u);
    tr_unlock(&r->request_lock);
    atomic_store_u32(&r->resize_pending, 1);
    platform_semaphore_signal(&r->control_wake, 1);
}

b32 terminal_runner_write(TerminalRunner* r, const char* data, u32 size) {
    if (!r->started) return 0;
    u64 head = r->input_head;
    u64 tail = atomic_load_u64(&r->input_tail);
    if ((u64)size > TERMINAL_INPUT_RING - (head - tail)) return 0;
    u32 at = (u32)(head & (TERMINAL_INPUT_RING - 1));
    u32 first = MIN(size, (u32)(TERMINAL_INPUT_RING - at));
    memcpy(r->input + at, data, first);
    memcpy(r->input, data + first, size - first);
    atomic_store_u64(&r->input_head, head + size);
    platform_semaphore_signal(&r->control_wake, 1);
    return 1;
}

u32 terminal_runner_read(TerminalRunner* r, char* out, u32 capacity, u32* session, b32* restarted) {
    *restarted = 0;
    u64 head = 0;
    for (;;) {
        u32 current = atomic_load_u32(&r->session);
        if (current != *session) {
            atomic_store_u64(&r->output_tail, atomic_load_u64(&r->session_head));
            *session = current;
            *restarted = 1;
        }
        head = atomic_load_u64(&r->output_head);
        // Everything up to `head` belongs to this session unless another
        // one started meanwhile.
        if (atomic_load_u32(&r->session) == current) break;
    }
    u64 tail = r->output_tail;
    u32 n = (u32)MIN(head - tail, (u64)capacity);
    u32 at = (u32)(tail & (TERMINAL_OUTPUT_RING - 1));
    u32 first = MIN(n, (u32)(TERMINAL_OUTPUT_RING - at));
    memcpy(out, r->output + at, first);
    memcpy(out + first, r->output, n - first);
    atomic_store_u64(&r->output_tail, tail + n);
    return n;
}

b32 terminal_runner_pending(TerminalRunner* r) {
    return atomic_load_u64(&r->output_head) != atomic_load_u64(&r->output_tail);
}
