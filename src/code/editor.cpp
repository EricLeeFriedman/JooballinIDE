// editor.cpp - gap buffer, line index, carets, multi-caret edits and undo.
#include "code/editor.h"

// One replacement of a multi-caret edit: [from, to) becomes `text`.
struct EditorEdit {
    u32    from;
    u32    to;
    String text;
};

u64 editor_memory_required(u32 text_capacity, u32 line_capacity, u32 undo_records, u32 undo_text) {
    return (u64)text_capacity + (u64)line_capacity * sizeof(u32) + (u64)EDITOR_MAX_CARETS * sizeof(EditorCaret) +
           (u64)undo_records * sizeof(EditorUndo) + undo_text + (u64)EDITOR_MAX_CARETS * sizeof(EditorEdit) +
           (u64)EDITOR_MAX_CARETS * EDITOR_SCRATCH + 8 * 64;
}

// Scratch edit lists live after the carets (one command at a time).
static EditorEdit* editor_edits(EditorBuffer* e) {
    return (EditorEdit*)(e->carets + EDITOR_MAX_CARETS);
}

b32 editor_init(EditorBuffer* e, Arena* arena, u32 text_capacity, u32 line_capacity, u32 undo_records,
                u32 undo_text) {
    memset(e, 0, sizeof(*e));
    if (text_capacity == 0 || line_capacity == 0) return 0;
    e->data = (char*)arena_push(arena, text_capacity, 64);
    e->line_starts = ARENA_PUSH_ARRAY_NOZERO(arena, u32, line_capacity);
    // Carets and the scratch edit list share one block.
    e->carets = (EditorCaret*)arena_push(arena, (u64)EDITOR_MAX_CARETS * (sizeof(EditorCaret) + sizeof(EditorEdit)), 64);
    e->undo = undo_records ? ARENA_PUSH_ARRAY_NOZERO(arena, EditorUndo, undo_records) : 0;
    e->undo_text = undo_text ? (char*)arena_push(arena, undo_text, 64) : 0;
    e->scratch = (char*)arena_push(arena, (u64)EDITOR_MAX_CARETS * EDITOR_SCRATCH, 64);
    if (!e->data || !e->line_starts || !e->carets || (undo_records && !e->undo) || (undo_text && !e->undo_text) ||
        !e->scratch) {
        memset(e, 0, sizeof(*e));
        return 0;
    }
    e->capacity = text_capacity;
    e->line_capacity = line_capacity;
    e->undo_capacity = undo_records;
    e->undo_text_capacity = undo_text;
    return editor_set_text(e, str_make("", 0));
}

static u32 editor_gap(const EditorBuffer* e) {
    return e->gap_end - e->gap_start;
}

b32 editor_set_text(EditorBuffer* e, String text) {
    u32 lines = 1;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') ++lines;
    }
    if (text.len > e->capacity || lines > e->line_capacity) return 0;
    memcpy(e->data, text.data, text.len);
    e->gap_start = text.len;
    e->gap_end = e->capacity;
    u32 line = 0;
    e->line_starts[line++] = 0;
    e->crlf = 0;
    b32 first_break = 1;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] != '\n') continue;
        if (first_break) e->crlf = i > 0 && text.data[i - 1] == '\r';
        first_break = 0;
        e->line_starts[line++] = i + 1;
    }
    e->line_count = lines;
    e->caret_count = 1;
    e->carets[0].head = e->carets[0].anchor = 0;
    e->carets[0].goal_x = -1.0f;
    e->primary = 0;
    e->undo_count = e->undo_position = 0;
    e->undo_text_used = 0;
    e->group = 0;
    e->group_open = 0;
    e->saved_position = 0;
    e->overflowed = 0;
    ++e->version;
    return 1;
}

// ---------------------------------------------------------------------------
// Reading.

char editor_byte(const EditorBuffer* e, u32 position) {
    return position < e->gap_start ? e->data[position] : e->data[position + editor_gap(e)];
}

void editor_copy(const EditorBuffer* e, u32 from, u32 to, char* out) {
    if (to <= from) return;
    if (from < e->gap_start) {
        u32 n = MIN(to, e->gap_start) - from;
        memcpy(out, e->data + from, n);
        out += n;
        from += n;
    }
    if (from < to) memcpy(out, e->data + from + editor_gap(e), to - from);
}

u32 editor_line_of(const EditorBuffer* e, u32 position) {
    u32 lo = 0, hi = e->line_count;
    while (hi - lo > 1) {
        u32 mid = (lo + hi) / 2;
        if (e->line_starts[mid] <= position) lo = mid;
        else hi = mid;
    }
    return lo;
}

u32 editor_line_start(const EditorBuffer* e, u32 line) {
    return line < e->line_count ? e->line_starts[line] : editor_length(e);
}

u32 editor_line_end(const EditorBuffer* e, u32 line) {
    if (line + 1 >= e->line_count) return editor_length(e);
    u32 end = e->line_starts[line + 1] - 1;   // the '\n'
    if (end > e->line_starts[line] && editor_byte(e, end - 1) == '\r') --end;
    return end;
}

static void editor_move_gap(EditorBuffer* e, u32 position) {
    if (position < e->gap_start) {
        u32 n = e->gap_start - position;
        memmove(e->data + e->gap_end - n, e->data + position, n);
        e->gap_start -= n;
        e->gap_end -= n;
    } else if (position > e->gap_start) {
        u32 n = position - e->gap_start;
        memmove(e->data + e->gap_start, e->data + e->gap_end, n);
        e->gap_start += n;
        e->gap_end += n;
    }
}

String editor_line(EditorBuffer* e, u32 line) {
    u32 start = editor_line_start(e, line);
    u32 end = editor_line_end(e, line);
    if (e->gap_start > start && e->gap_start < end) editor_move_gap(e, end);
    const char* base = start < e->gap_start ? e->data + start : e->data + start + editor_gap(e);
    return str_make(base, end - start);
}

String editor_text(EditorBuffer* e) {
    editor_move_gap(e, editor_length(e));
    return str_make(e->data, editor_length(e));
}

// ---------------------------------------------------------------------------
// Characters and words.

static b32 editor_continuation(char c) {
    return ((u8)c & 0xC0) == 0x80;
}

u32 editor_next_char(const EditorBuffer* e, u32 position) {
    u32 length = editor_length(e);
    if (position >= length) return length;
    char c = editor_byte(e, position++);
    if (c == '\r' && position < length && editor_byte(e, position) == '\n') return position + 1;
    while (position < length && editor_continuation(editor_byte(e, position))) ++position;
    return position;
}

u32 editor_prev_char(const EditorBuffer* e, u32 position) {
    if (position == 0) return 0;
    --position;
    if (editor_byte(e, position) == '\n' && position > 0 && editor_byte(e, position - 1) == '\r') return position - 1;
    while (position > 0 && editor_continuation(editor_byte(e, position))) --position;
    return position;
}

// 0: space, 1: word, 2: punctuation, 3: line break.
static u32 editor_class(char c) {
    if (c == '\n' || c == '\r') return 3;
    if (c == ' ' || c == '\t') return 0;
    u8 b = (u8)c;
    if ((b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_' || b >= 0x80) return 1;
    return 2;
}

u32 editor_word_right(const EditorBuffer* e, u32 position) {
    u32 length = editor_length(e);
    if (position >= length) return length;
    u32 kind = editor_class(editor_byte(e, position));
    if (kind == 3) return editor_next_char(e, position);
    while (position < length && editor_class(editor_byte(e, position)) == kind) ++position;
    while (position < length && editor_class(editor_byte(e, position)) == 0) ++position;
    return position;
}

u32 editor_word_left(const EditorBuffer* e, u32 position) {
    if (position == 0) return 0;
    while (position > 0 && editor_class(editor_byte(e, position - 1)) == 0) --position;
    if (position == 0) return 0;
    u32 kind = editor_class(editor_byte(e, position - 1));
    if (kind == 3) return editor_prev_char(e, position);
    while (position > 0 && editor_class(editor_byte(e, position - 1)) == kind) --position;
    return position;
}

void editor_word_at(const EditorBuffer* e, u32 position, u32* from, u32* to) {
    u32 length = editor_length(e);
    u32 at = position;
    if ((at >= length || editor_class(editor_byte(e, at)) != 1) && at > 0 &&
        editor_class(editor_byte(e, at - 1)) == 1) {
        --at;
    }
    *from = *to = position;
    if (at >= length || editor_class(editor_byte(e, at)) != 1) return;
    u32 a = at, b = at;
    while (a > 0 && editor_class(editor_byte(e, a - 1)) == 1) --a;
    while (b < length && editor_class(editor_byte(e, b)) == 1) ++b;
    *from = a;
    *to = b;
}

// ---------------------------------------------------------------------------
// Carets.

void editor_normalize(EditorBuffer* e) {
    // Insertion sort by start (caret counts are small and mostly sorted).
    u32 primary_head = e->carets[e->primary].head;
    u32 primary_anchor = e->carets[e->primary].anchor;
    for (u32 i = 1; i < e->caret_count; ++i) {
        EditorCaret c = e->carets[i];
        u32 j = i;
        while (j > 0 && editor_caret_start(&e->carets[j - 1]) > editor_caret_start(&c)) {
            e->carets[j] = e->carets[j - 1];
            --j;
        }
        e->carets[j] = c;
    }
    // Merge carets that overlap or touch (two empty carets at one place).
    u32 out = 0;
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret c = e->carets[i];
        if (out > 0) {
            EditorCaret* last = &e->carets[out - 1];
            u32 last_end = editor_caret_end(last);
            b32 overlap = editor_caret_start(&c) < last_end ||
                          (editor_caret_start(&c) == last_end && (!editor_has_selection(&c) || !editor_has_selection(last)));
            if (overlap) {
                u32 start = MIN(editor_caret_start(last), editor_caret_start(&c));
                u32 end = MAX(last_end, editor_caret_end(&c));
                b32 forward = last->head >= last->anchor;
                last->head = forward ? end : start;
                last->anchor = forward ? start : end;
                continue;
            }
        }
        e->carets[out++] = c;
    }
    e->caret_count = out ? out : 1;
    // The primary caret is the one now covering its old place.
    e->primary = 0;
    for (u32 i = 0; i < e->caret_count; ++i) {
        u32 start = editor_caret_start(&e->carets[i]);
        u32 end = editor_caret_end(&e->carets[i]);
        if (start <= MIN(primary_head, primary_anchor) && end >= MAX(primary_head, primary_anchor)) {
            e->primary = i;
            break;
        }
    }
}

void editor_set_caret(EditorBuffer* e, u32 head, u32 anchor) {
    u32 length = editor_length(e);
    e->caret_count = 1;
    e->primary = 0;
    e->carets[0].head = MIN(head, length);
    e->carets[0].anchor = MIN(anchor, length);
    e->carets[0].goal_x = -1.0f;
    e->group_open = 0;
}

b32 editor_add_caret(EditorBuffer* e, u32 head, u32 anchor) {
    if (e->caret_count >= EDITOR_MAX_CARETS) return 0;
    u32 length = editor_length(e);
    EditorCaret* c = &e->carets[e->caret_count];
    c->head = MIN(head, length);
    c->anchor = MIN(anchor, length);
    c->goal_x = -1.0f;
    e->primary = e->caret_count++;
    e->group_open = 0;
    editor_normalize(e);
    return 1;
}

void editor_single_caret(EditorBuffer* e) {
    EditorCaret primary = e->carets[e->primary];
    e->carets[0] = primary;
    e->caret_count = 1;
    e->primary = 0;
}

void editor_select_all(EditorBuffer* e) {
    editor_set_caret(e, editor_length(e), 0);
}

static f32 editor_x(EditorBuffer* e, u32 line, u32 position, const EditorLayout* layout) {
    String text = editor_line(e, line);
    u32 offset = position - editor_line_start(e, line);
    return layout ? layout->x_of(layout->user, text, MIN(offset, text.len)) : (f32)offset;
}

static u32 editor_at_x(EditorBuffer* e, u32 line, f32 x, const EditorLayout* layout) {
    String text = editor_line(e, line);
    u32 offset = layout ? layout->hit(layout->user, text, x) : (u32)MAX(x, 0.0f);
    return editor_line_start(e, line) + MIN(offset, text.len);
}

void editor_column_select(EditorBuffer* e, u32 anchor_line, f32 anchor_x, u32 head_line, f32 head_x,
                          const EditorLayout* layout) {
    anchor_line = MIN(anchor_line, e->line_count - 1);
    head_line = MIN(head_line, e->line_count - 1);
    u32 first = MIN(anchor_line, head_line);
    u32 last = MAX(anchor_line, head_line);
    if (last - first + 1 > EDITOR_MAX_CARETS) {
        if (head_line > anchor_line) first = last + 1 - EDITOR_MAX_CARETS;
        else last = first + EDITOR_MAX_CARETS - 1;
    }
    e->caret_count = 0;
    for (u32 line = first; line <= last; ++line) {
        EditorCaret* c = &e->carets[e->caret_count++];
        c->anchor = editor_at_x(e, line, anchor_x, layout);
        c->head = editor_at_x(e, line, head_x, layout);
        c->goal_x = head_x;
        if (line == head_line) e->primary = e->caret_count - 1;
    }
    e->group_open = 0;
}

static u32 editor_move_one(EditorBuffer* e, EditorCaret* c, u32 motion, b32 select, u32 lines,
                           const EditorLayout* layout) {
    u32 head = c->head;
    u32 line = editor_line_of(e, head);
    switch (motion) {
    case EDITOR_MOVE_LEFT:
        if (!select && editor_has_selection(c)) return editor_caret_start(c);
        return editor_prev_char(e, head);
    case EDITOR_MOVE_RIGHT:
        if (!select && editor_has_selection(c)) return editor_caret_end(c);
        return editor_next_char(e, head);
    case EDITOR_MOVE_WORD_LEFT: return editor_word_left(e, head);
    case EDITOR_MOVE_WORD_RIGHT: return editor_word_right(e, head);
    case EDITOR_MOVE_HOME: {
        u32 start = editor_line_start(e, line);
        u32 end = editor_line_end(e, line);
        u32 text = start;
        while (text < end && editor_class(editor_byte(e, text)) == 0) ++text;
        return head == text ? start : text;
    }
    case EDITOR_MOVE_END: return editor_line_end(e, line);
    case EDITOR_MOVE_DOCUMENT_START: return 0;
    case EDITOR_MOVE_DOCUMENT_END: return editor_length(e);
    default: break;
    }
    // Vertical: keep the pixel column.
    if (c->goal_x < 0.0f) c->goal_x = editor_x(e, line, head, layout);
    u32 step = motion == EDITOR_MOVE_UP || motion == EDITOR_MOVE_DOWN ? 1 : MAX(lines, 1u);
    b32 down = motion == EDITOR_MOVE_DOWN || motion == EDITOR_MOVE_PAGE_DOWN;
    u32 target;
    if (down) {
        if (line + 1 >= e->line_count) return motion == EDITOR_MOVE_PAGE_DOWN ? editor_length(e) : head;
        target = MIN(line + step, e->line_count - 1);
    } else {
        if (line == 0) return motion == EDITOR_MOVE_PAGE_UP ? 0 : head;
        target = line > step ? line - step : 0;
    }
    return editor_at_x(e, target, c->goal_x, layout);
}

void editor_move(EditorBuffer* e, u32 motion, b32 select, u32 lines, const EditorLayout* layout) {
    b32 vertical = motion == EDITOR_MOVE_UP || motion == EDITOR_MOVE_DOWN || motion == EDITOR_MOVE_PAGE_UP ||
                   motion == EDITOR_MOVE_PAGE_DOWN;
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret* c = &e->carets[i];
        if (!vertical) c->goal_x = -1.0f;
        u32 head = editor_move_one(e, c, motion, select, lines, layout);
        c->head = head;
        if (!select) c->anchor = head;
    }
    e->group_open = 0;
    editor_normalize(e);
}

void editor_add_caret_vertical(EditorBuffer* e, b32 down, const EditorLayout* layout) {
    EditorCaret c = e->carets[e->primary];
    u32 line = editor_line_of(e, c.head);
    if ((down && line + 1 >= e->line_count) || (!down && line == 0)) return;
    if (c.goal_x < 0.0f) c.goal_x = editor_x(e, line, c.head, layout);
    u32 head = editor_at_x(e, down ? line + 1 : line - 1, c.goal_x, layout);
    if (editor_add_caret(e, head, head)) {
        // Keep the column for the next one.
        for (u32 i = 0; i < e->caret_count; ++i) {
            if (e->carets[i].head == head) e->carets[i].goal_x = c.goal_x;
        }
    }
}

// ---------------------------------------------------------------------------
// Raw edits and the line index.

// Replaces [from, to) with `text` in the gap buffer and the line index. The
// caller checked that it fits.
static void editor_replace_raw(EditorBuffer* e, u32 from, u32 to, String text) {
    u32 first = editor_line_of(e, from);
    u32 removed_last = to > from ? editor_line_of(e, to) : first;
    u32 removed = removed_last > first && e->line_starts[removed_last] > from ? removed_last - first : 0;
    u32 added = 0;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') ++added;
    }
    s64 delta = (s64)text.len - (s64)(to - from);
    // Lines after the removed ones move and shift.
    u32 tail = first + 1 + removed;
    if (added != removed) {
        memmove(e->line_starts + first + 1 + added, e->line_starts + tail,
                (size_t)(e->line_count - tail) * sizeof(u32));
    }
    e->line_count = e->line_count - removed + added;
    for (u32 i = first + 1 + added; i < e->line_count; ++i) e->line_starts[i] = (u32)((s64)e->line_starts[i] + delta);
    u32 line = first + 1;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') e->line_starts[line++] = from + i + 1;
    }
    // The text itself.
    editor_move_gap(e, from);
    e->gap_end += to - from;
    memcpy(e->data + e->gap_start, text.data, text.len);
    e->gap_start += text.len;
    ++e->version;
}

// Replaces [from, to) with `text` when neither holds a line break, leaving
// the line index for editor_relines to bring up to date once for many edits
// (one by one it would shift every later line each time).
static void editor_replace_text(EditorBuffer* e, u32 from, u32 to, String text) {
    editor_move_gap(e, from);
    e->gap_end += to - from;
    memcpy(e->data + e->gap_start, text.data, text.len);
    e->gap_start += text.len;
    ++e->version;
}

// Brings the line index up to date after editor_replace_text calls that
// changed only [lo, hi) (in the new text), growing it by `delta` bytes.
// Line starts up to `lo` hold; those inside are found again; later ones shift.
static void editor_relines(EditorBuffer* e, u32 lo, u32 hi, s64 delta) {
    u32 line = editor_line_of(e, lo);
    u32 length = editor_length(e);
    hi = MIN(hi, length);
    for (u32 p = lo; p < hi; ++p) {
        if (editor_byte(e, p) == '\n' && line + 1 < e->line_count) e->line_starts[++line] = p + 1;
    }
    for (u32 i = line + 1; i < e->line_count; ++i) e->line_starts[i] = (u32)((s64)e->line_starts[i] + delta);
}

u32 editor_append(EditorBuffer* e, String text) {
    // A text too large for half the buffer keeps its newest whole lines (or
    // the end of a line longer than that).
    u32 half = e->capacity / 2;
    if (text.len > half) {
        String tail = str_skip(text, text.len - half);
        u32 first_break = str_find_char(tail, '\n', 0);
        b32 whole = first_break != INVALID_INDEX && first_break + 1 < tail.len;
        text = whole ? str_skip(tail, first_break + 1) : tail;
    }
    u32 added = 0;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') ++added;
    }
    // Likewise for more lines than half the line index holds.
    u32 max_lines = MAX(e->line_capacity / 2, 1u);
    if (added > max_lines) {
        u32 at = text.len, seen = 0;
        while (at > 0) {
            if (text.data[at - 1] == '\n' && ++seen > max_lines) break;
            --at;
        }
        text = str_skip(text, at);
        added = max_lines;
    }
    u32 length = editor_length(e);
    u32 dropped = 0;
    if (length + text.len > e->capacity || e->line_count + added > e->line_capacity) {
        // Drop whole lines from the start, a quarter more than needed so
        // appends do not drop on every call.
        u32 bytes = length + text.len > e->capacity ? length + text.len - e->capacity + e->capacity / 4 : 0;
        u32 lines = e->line_count + added > e->line_capacity ? e->line_count + added - e->line_capacity + e->line_capacity / 4 : 0;
        u32 line = lines;
        while (line < e->line_count && e->line_starts[line] < bytes) ++line;
        dropped = line < e->line_count ? e->line_starts[line] : length;
        editor_replace_raw(e, 0, dropped, str_make("", 0));
        for (u32 i = 0; i < e->caret_count; ++i) {
            EditorCaret* c = &e->carets[i];
            c->head = c->head > dropped ? c->head - dropped : 0;
            c->anchor = c->anchor > dropped ? c->anchor - dropped : 0;
        }
        editor_normalize(e);
        length = editor_length(e);
    }
    if (text.len) editor_replace_raw(e, length, length, text);
    // Positions in the undo log no longer mean anything.
    e->undo_count = e->undo_position = 0;
    e->undo_text_used = 0;
    e->group_open = 0;
    e->saved_position = 0;
    return dropped;
}

static u32 editor_count_breaks(const EditorBuffer* e, u32 from, u32 to) {
    u32 n = 0;
    for (u32 i = from; i < to; ++i) {
        if (editor_byte(e, i) == '\n') ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Undo log.

// Drops the `count` oldest records.
static void editor_drop_oldest(EditorBuffer* e, u32 count) {
    if (count == 0) return;
    count = MIN(count, e->undo_count);
    u32 text = count < e->undo_count ? e->undo[count].text : e->undo_text_used;
    memmove(e->undo_text, e->undo_text + text, e->undo_text_used - text);
    e->undo_text_used -= text;
    memmove(e->undo, e->undo + count, (size_t)(e->undo_count - count) * sizeof(EditorUndo));
    e->undo_count -= count;
    for (u32 i = 0; i < e->undo_count; ++i) e->undo[i].text -= text;
    e->undo_position = e->undo_position > count ? e->undo_position - count : 0;
    if (e->saved_position != INVALID_INDEX) {
        e->saved_position = e->saved_position >= count ? e->saved_position - count : INVALID_INDEX;
    }
}

// Makes room for `records` records holding `bytes` of text: forgets what can
// be redone, then the oldest groups. Returns 0 when even an empty log is too
// small (the log is cleared; the edit is still made).
static b32 editor_undo_room(EditorBuffer* e, u32 records, u32 bytes) {
    // A new edit replaces what could be redone (and a saved state there).
    if (e->undo_position < e->undo_count) {
        if (e->saved_position != INVALID_INDEX && e->saved_position > e->undo_position) e->saved_position = INVALID_INDEX;
        e->undo_text_used = e->undo[e->undo_position].text;
        e->undo_count = e->undo_position;
    }
    if (records > e->undo_capacity || bytes > e->undo_text_capacity) {
        // Too large to log: the history ends here and the saved state can no
        // longer be reached by undoing.
        e->undo_count = e->undo_position = 0;
        e->undo_text_used = 0;
        e->saved_position = INVALID_INDEX;
        return 0;
    }
    while (e->undo_count + records > e->undo_capacity || e->undo_text_used + bytes > e->undo_text_capacity) {
        // Drop the oldest whole group.
        u32 group = e->undo[0].group;
        u32 n = 1;
        while (n < e->undo_count && e->undo[n].group == group) ++n;
        editor_drop_oldest(e, n);
    }
    return 1;
}

// An ascending, non-overlapping edit list: either explicit edits, or `count`
// ranges of `length` bytes at `starts` that all become `text` (Rename).
struct EditorEditList {
    const EditorEdit* edits;
    const u32* starts;
    u32    length;
    String text;
    u32    count;
};

static inline EditorEdit editor_edit_at(const EditorEditList* list, u32 i) {
    if (list->edits) return list->edits[i];
    EditorEdit edit;
    edit.from = list->starts[i];
    edit.to = list->starts[i] + list->length;
    edit.text = list->text;
    return edit;
}

// Maps a caret end through an edit list.
static u32 editor_map(const EditorEditList* list, u32 p, b32 selection_end) {
    s64 delta = 0;
    for (u32 i = 0; i < list->count; ++i) {
        EditorEdit edit = editor_edit_at(list, i);
        if (p < edit.from) break;
        if (p > edit.to) {
            delta += (s64)edit.text.len - (s64)(edit.to - edit.from);
            continue;
        }
        // Inside the replaced range, or at a pure insertion.
        if (edit.from == edit.to && p == edit.from && selection_end) return (u32)((s64)p + delta);
        return (u32)((s64)edit.from + delta + (s64)edit.text.len);
    }
    return (u32)((s64)p + delta);
}

// How editor_apply_list logs: by default each list is a new undo group (or
// joins open typing). A command too large for one list applies several:
// the later ones join the first's group, and when the whole command cannot
// be logged none of them is.
enum EditorApplyFlags {
    EDITOR_APPLY_JOIN = 1,       // add to the newest group
    EDITOR_APPLY_UNLOGGED = 2,   // the history was already ended for this command
    EDITOR_APPLY_KEEP_LINES = 4, // no line breaks change; the caller calls editor_relines once
};

// Applies an edit list as one undo group, moving every caret through it.
// Returns 0 (changing nothing) when it does not fit.
static b32 editor_apply_list(EditorBuffer* e, const EditorEditList* list, u32 kind, u32 flags) {
    u32 count = list->count;
    if (count == 0) return 1;
    // Does it fit?
    s64 growth = 0;
    s64 lines = 0;
    u64 undo_bytes = 0;
    b32 any = 0;
    b32 breaks = 0;   // an edit adds or removes a line break
    for (u32 i = 0; i < count; ++i) {
        EditorEdit edit = editor_edit_at(list, i);
        growth += (s64)edit.text.len - (s64)(edit.to - edit.from);
        for (u32 k = 0; k < edit.text.len; ++k) {
            if (edit.text.data[k] == '\n') {
                ++lines;
                breaks = 1;
            }
        }
        u32 removed_breaks = editor_count_breaks(e, edit.from, edit.to);
        lines -= removed_breaks;
        if (removed_breaks) breaks = 1;
        undo_bytes += (u64)(edit.to - edit.from) + edit.text.len;
        if (edit.to > edit.from || edit.text.len) any = 1;
    }
    if (!any) return 1;
    if (growth > (s64)editor_gap(e) || (s64)e->line_count + lines > (s64)e->line_capacity) {
        e->overflowed = 1;
        return 0;
    }
    // Typing joins the previous group while it stays open.
    b32 join = e->group_open && e->group_kind == kind && kind != EDITOR_GROUP_OTHER && e->undo_position == e->undo_count &&
               e->undo_position > 0;
    // (A log too small for it ends the history; the edit is still made.)
    b32 logged = !(flags & EDITOR_APPLY_UNLOGGED) && e->undo_capacity &&
                 editor_undo_room(e, count, (u32)MIN(undo_bytes, (u64)0xFFFFFFFFu));
    if (join && (!logged || e->undo_count == 0 || e->undo[e->undo_count - 1].group != e->group)) join = 0;
    if (flags & EDITOR_APPLY_JOIN) join = 1;
    if (!join) ++e->group;
    // New caret places, computed in the old coordinates.
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret* c = &e->carets[i];
        b32 selection = editor_has_selection(c);
        c->head = editor_map(list, c->head, selection);
        c->anchor = editor_map(list, c->anchor, selection);
        c->goal_x = -1.0f;
    }
    // Apply from the last edit to the first so earlier positions hold.
    for (u32 i = count; i-- > 0;) {
        EditorEdit edit = editor_edit_at(list, i);
        if (edit.to == edit.from && edit.text.len == 0) continue;
        if (logged) {
            EditorUndo* record = &e->undo[e->undo_count++];
            record->position = edit.from;
            record->removed = edit.to - edit.from;
            record->inserted = edit.text.len;
            record->text = e->undo_text_used;
            record->group = e->group;
            editor_copy(e, edit.from, edit.to, e->undo_text + e->undo_text_used);
            memcpy(e->undo_text + e->undo_text_used + record->removed, edit.text.data, edit.text.len);
            e->undo_text_used += record->removed + record->inserted;
        }
        if (breaks) editor_replace_raw(e, edit.from, edit.to, edit.text);
        else editor_replace_text(e, edit.from, edit.to, edit.text);
    }
    if (!breaks && !(flags & EDITOR_APPLY_KEEP_LINES)) editor_relines(e, editor_edit_at(list, 0).from, (u32)((s64)editor_edit_at(list, count - 1).to + growth), growth);
    if (logged) e->undo_position = e->undo_count;
    e->group_kind = kind;
    e->group_open = kind != EDITOR_GROUP_OTHER;
    editor_normalize(e);
    return 1;
}

static b32 editor_apply(EditorBuffer* e, EditorEdit* edits, u32 count, u32 kind) {
    EditorEditList list;
    memset(&list, 0, sizeof(list));
    list.edits = edits;
    list.count = count;
    return editor_apply_list(e, &list, kind, 0);
}

// One part of a command split over several edit lists (see EditorApplyFlags).
static void editor_apply_part(EditorBuffer* e, EditorEdit* edits, u32 count, u32 flags) {
    EditorEditList list;
    memset(&list, 0, sizeof(list));
    list.edits = edits;
    list.count = count;
    editor_apply_list(e, &list, EDITOR_GROUP_OTHER, flags);
}

b32 editor_replace_ranges(EditorBuffer* e, const u32* starts, u32 count, u32 length, String text) {
    // Ranges must be ascending, apart and inside the text.
    u32 end = 0;
    u32 total = editor_length(e);
    for (u32 i = 0; i < count; ++i) {
        if (starts[i] < end || starts[i] > total || length > total - starts[i]) return 0;
        end = starts[i] + length;
        if (length == 0) ++end;  // pure insertions must not share a place
    }
    // The whole change must fit the undo log, so one undo puts it back.
    u64 undo_bytes = (u64)count * ((u64)length + text.len);
    if (!e->undo_capacity || count > e->undo_capacity || undo_bytes > e->undo_text_capacity) return 0;
    EditorEditList list;
    memset(&list, 0, sizeof(list));
    list.starts = starts;
    list.length = length;
    list.text = text;
    list.count = count;
    e->group_open = 0;
    return editor_apply_list(e, &list, EDITOR_GROUP_OTHER, 0);
}

// What a group's replay changed, for editor_relines when no record holds a
// line break: [lo, hi) of the new text, grown by `delta` bytes.
struct EditorReplayRange {
    b32 text_only;
    b32 one_caret;   // too many records for a caret each: select [lo, hi) after
    u32 lo;
    u32 hi;
    s64 delta;
};

// Applies one undo record backwards (undo) or forwards (redo), shifting the
// carets and adding one where the change happened.
static void editor_replay(EditorBuffer* e, const EditorUndo* r, b32 undo, EditorReplayRange* range) {
    String removed = str_make(e->undo_text + r->text, r->removed);
    String inserted = str_make(e->undo_text + r->text + r->removed, r->inserted);
    String put = undo ? removed : inserted;
    u32 take = undo ? r->inserted : r->removed;
    s64 delta = (s64)put.len - (s64)take;
    // Carets after the change shift; carets inside it (or right at an
    // insertion) end up after the new text.
    for (u32 i = 0; i < e->caret_count && !range->one_caret; ++i) {
        EditorCaret* c = &e->carets[i];
        u32* ends[2] = { &c->head, &c->anchor };
        for (u32 k = 0; k < 2; ++k) {
            u32 p = *ends[k];
            if (p < r->position) continue;
            *ends[k] = p >= r->position + take ? (u32)((s64)p + delta) : r->position + put.len;
        }
    }
    if (range->text_only) {
        editor_replace_text(e, r->position, r->position + take, put);
        u32 end = r->position + put.len;
        if (range->hi > r->position && r->position + take <= range->hi) {
            range->hi = (u32)MAX((s64)range->hi + delta, (s64)end);
        } else {
            range->hi = MAX(range->hi, end);
        }
        range->lo = MIN(range->lo, r->position);
        range->delta += delta;
    } else {
        editor_replace_raw(e, r->position, r->position + take, put);
    }
    if (e->caret_count < EDITOR_MAX_CARETS && !range->one_caret) {
        EditorCaret* c = &e->carets[e->caret_count++];
        c->head = c->anchor = r->position + put.len;
        c->goal_x = -1.0f;
    }
}

// Replays the newest done group backwards (undo) or the next one forwards
// (redo).
static void editor_replay_group(EditorBuffer* e, b32 undo) {
    u32 first = e->undo_position;
    u32 end = e->undo_position;
    if (undo) {
        u32 group = e->undo[end - 1].group;
        while (first > 0 && e->undo[first - 1].group == group) --first;
    } else {
        u32 group = e->undo[first].group;
        while (end < e->undo_count && e->undo[end].group == group) ++end;
    }
    // Without a line break in any record, the line index is fixed once.
    EditorReplayRange range;
    memset(&range, 0, sizeof(range));
    range.text_only = 1;
    range.lo = INVALID_INDEX;
    for (u32 i = first; i < end && range.text_only; ++i) {
        const EditorUndo* r = &e->undo[i];
        const char* text = e->undo_text + r->text;
        for (u32 k = 0; k < r->removed + r->inserted; ++k) {
            if (text[k] == '\n') {
                range.text_only = 0;
                break;
            }
        }
    }
    // A group with more records than carets (indenting thousands of lines)
    // comes back as one selection of everything it changed.
    range.one_caret = range.text_only && end - first > EDITOR_MAX_CARETS;
    e->caret_count = 0;
    e->primary = 0;
    if (undo) {
        for (u32 i = end; i-- > first;) editor_replay(e, &e->undo[i], 1, &range);
        e->undo_position = first;
    } else {
        for (u32 i = first; i < end; ++i) editor_replay(e, &e->undo[i], 0, &range);
        e->undo_position = end;
    }
    if (range.text_only && range.lo != INVALID_INDEX) editor_relines(e, range.lo, range.hi, range.delta);
    if (range.one_caret && range.lo != INVALID_INDEX) {
        u32 hi = MIN(range.hi, editor_length(e));
        editor_set_caret(e, editor_line_end(e, editor_line_of(e, hi)), range.lo);
    }
    e->primary = e->caret_count ? e->caret_count - 1 : 0;
    if (e->caret_count == 0) editor_set_caret(e, 0, 0);
    e->group_open = 0;
    editor_normalize(e);
}

b32 editor_undo(EditorBuffer* e) {
    if (e->undo_position == 0) return 0;
    editor_replay_group(e, 1);
    return 1;
}

b32 editor_redo(EditorBuffer* e) {
    if (e->undo_position >= e->undo_count) return 0;
    editor_replay_group(e, 0);
    return 1;
}

// ---------------------------------------------------------------------------
// Finding.

static char editor_fold(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static b32 editor_matches_at(const EditorBuffer* e, String needle, u32 at) {
    for (u32 k = 0; k < needle.len; ++k) {
        if (editor_fold(editor_byte(e, at + k)) != editor_fold(needle.data[k])) return 0;
    }
    return 1;
}

u32 editor_find(const EditorBuffer* e, String needle, u32 from, b32 forward) {
    u32 length = editor_length(e);
    if (needle.len == 0 || needle.len > length) return INVALID_INDEX;
    u32 last = length - needle.len;
    from = MIN(from, length);
    if (forward) {
        for (u32 at = from; at <= last; ++at) {
            if (editor_matches_at(e, needle, at)) return at;
        }
        for (u32 at = 0; at < from && at <= last; ++at) {
            if (editor_matches_at(e, needle, at)) return at;
        }
    } else {
        for (u32 at = MIN(from, last + 1); at-- > 0;) {
            if (editor_matches_at(e, needle, at)) return at;
        }
        for (u32 at = last + 1; at-- > from;) {
            if (editor_matches_at(e, needle, at)) return at;
        }
    }
    return INVALID_INDEX;
}

u32 editor_count_matches(const EditorBuffer* e, String needle, u32 limit) {
    u32 length = editor_length(e);
    if (needle.len == 0 || needle.len > length) return 0;
    u32 count = 0;
    for (u32 at = 0; at + needle.len <= length && count < limit;) {
        if (editor_matches_at(e, needle, at)) {
            ++count;
            at += needle.len;
        } else {
            ++at;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// Commands.

b32 editor_insert(EditorBuffer* e, String text) {
    EditorEdit* edits = editor_edits(e);
    // One typed character (typing over a selection starts a new run).
    b32 typing = text.len > 0 && text.len <= 4 && text.data[0] != '\n' && text.data[0] != '\r';
    for (u32 i = 0; i < e->caret_count; ++i) {
        if (editor_has_selection(&e->carets[i])) e->group_open = 0;
        edits[i].from = editor_caret_start(&e->carets[i]);
        edits[i].to = editor_caret_end(&e->carets[i]);
        edits[i].text = text;
    }
    return editor_apply(e, edits, e->caret_count, typing ? EDITOR_GROUP_TYPING : EDITOR_GROUP_OTHER);
}

b32 editor_paste(EditorBuffer* e, String text) {
    // One line per caret when the counts match.
    u32 lines = 1;
    for (u32 i = 0; i < text.len; ++i) {
        if (text.data[i] == '\n') ++lines;
    }
    if (text.len && text.data[text.len - 1] == '\n') --lines;
    if (e->caret_count == 1 || lines != e->caret_count) return editor_insert(e, text);
    EditorEdit* edits = editor_edits(e);
    u32 at = 0;
    for (u32 i = 0; i < e->caret_count; ++i) {
        u32 end = at;
        while (end < text.len && text.data[end] != '\n') ++end;
        u32 stop = end > at && text.data[end - 1] == '\r' ? end - 1 : end;
        edits[i].from = editor_caret_start(&e->carets[i]);
        edits[i].to = editor_caret_end(&e->carets[i]);
        edits[i].text = str_make(text.data + at, stop - at);
        at = MIN(end + 1, text.len);
    }
    return editor_apply(e, edits, e->caret_count, EDITOR_GROUP_OTHER);
}

// ---------------------------------------------------------------------------
// Typing a closing bracket.

#define EDITOR_RECENT_OPENS 64

// What one line holds of one kind of bracket, lexed as C/C++ with string
// and character literals and comments skipped.
struct EditorBracketScan {
    u32 opens;               // code `open` brackets
    u32 closes;              // code `close` brackets
    u32 match;               // see editor_scan_brackets; INVALID_INDEX: none
    b32 starts_in_comment;   // a "*/" ended a comment the line began in (text before it is ignored)
    b32 ends_in_comment;     // a "/*" is still open at the end
};

// The bytes the bracket lexer acts on: comment and literal delimiters and
// brackets.
static b32 editor_lexed(u8 c) {
    const u64 low = (1ull << '"') | (1ull << '\'') | (1ull << '(') | (1ull << ')') | (1ull << '*') | (1ull << '/');
    const u64 high = (1ull << ('[' - 64)) | (1ull << (']' - 64)) | (1ull << ('{' - 64)) | (1ull << ('}' - 64));
    return c < 64 ? (b32)((low >> c) & 1) : c < 128 ? (b32)((high >> (c - 64)) & 1) : 0;
}

// A byte of a line: from `base` when the gap does not split the line,
// otherwise through the gap.
static char editor_read(const EditorBuffer* e, const char* base, u32 p) {
    return base ? base[p] : editor_byte(e, p);
}

enum EditorLexKind {
    EDITOR_LEX_END = 0,        // end of the text, or a "//" comment
    EDITOR_LEX_CODE,           // one code character
    EDITOR_LEX_SKIPPED,        // a literal or a closed block comment
    EDITOR_LEX_COMMENT_END,    // a "*/" outside any comment: the line began inside one
    EDITOR_LEX_COMMENT_OPEN,   // a "/*" not closed before the end
};

// Lexes the next token of [*at, to) as C/C++ and advances `*at` past it.
// For code, `*code` is the character.
static u32 editor_lex(const EditorBuffer* e, const char* base, u32* at, u32 to, char* code) {
    u32 p = *at;
    if (base) {
        while (p < to && !editor_lexed((u8)base[p])) ++p;   // most bytes are none of these
    }
    *at = to;
    if (p >= to) return EDITOR_LEX_END;
    char ch = editor_read(e, base, p);
    char next = p + 1 < to ? editor_read(e, base, p + 1) : 0;
    if (ch == '/' && next == '/') return EDITOR_LEX_END;
    if (ch == '/' && next == '*') {
        p += 2;
        while (p + 1 < to && !(editor_read(e, base, p) == '*' && editor_read(e, base, p + 1) == '/')) ++p;
        if (p + 1 >= to) return EDITOR_LEX_COMMENT_OPEN;
        *at = p + 2;
        return EDITOR_LEX_SKIPPED;
    }
    if (ch == '*' && next == '/') {
        *at = p + 2;
        return EDITOR_LEX_COMMENT_END;
    }
    if (ch == '"' || ch == '\'') {
        ++p;
        while (p < to) {
            char c = editor_read(e, base, p++);
            if (c == '\\') ++p;
            else if (c == ch) break;
        }
        *at = MIN(p, to);
        return EDITOR_LEX_SKIPPED;
    }
    *code = ch;
    *at = p + 1;
    return EDITOR_LEX_CODE;
}

// Scans [from, to), which lies on one line, in a single pass. Fills `*scan`;
// `match` is the rightmost `open` a backward scan stops at when it arrives
// at `to` with `depth` closers still unmatched (INVALID_INDEX when there is
// none on the line). The bytes are read in place: the gap does not move.
static void editor_scan_brackets(const EditorBuffer* e, u32 from, u32 to, char open, char close, u32 depth,
                                 EditorBracketScan* scan) {
    memset(scan, 0, sizeof(*scan));
    scan->match = INVALID_INDEX;
    u32 gap = editor_gap(e);
    const char* base = to <= e->gap_start ? e->data : from >= e->gap_start ? e->data + gap : 0;
    // The newest openers with the balance (closes - opens) before each.
    u32 recent[EDITOR_RECENT_OPENS];
    s64 balance_at[EDITOR_RECENT_OPENS];
    u32 recent_count = 0;    // openers recorded in total (the ring keeps the newest)
    u32 opens = 0;
    u32 closes = 0;
    for (u32 p = from;;) {
        char ch = 0;
        u32 kind = editor_lex(e, base, &p, to, &ch);
        if (kind == EDITOR_LEX_END) break;
        if (kind == EDITOR_LEX_COMMENT_OPEN) {
            scan->ends_in_comment = 1;
            break;
        }
        if (kind == EDITOR_LEX_COMMENT_END) {
            // Everything before it was inside a comment.
            opens = closes = recent_count = 0;
            scan->starts_in_comment = 1;
            continue;
        }
        if (kind != EDITOR_LEX_CODE) continue;
        if (ch == open) {
            u32 slot = recent_count++ % EDITOR_RECENT_OPENS;
            recent[slot] = p - 1;
            balance_at[slot] = (s64)closes - (s64)opens;
            ++opens;
        } else if (ch == close) {
            ++closes;
        }
    }
    scan->opens = opens;
    scan->closes = closes;
    if (opens == 0 || depth == INVALID_INDEX) return;
    // A backward scan stops at the opener where the brackets after it leave
    // `depth` closers unmatched: depth + (closes after) == (opens after),
    // that is where closes - opens before it is depth + closes - opens + 1.
    s64 target = (s64)depth + (s64)closes - (s64)opens + 1;
    u32 kept = MIN(recent_count, (u32)EDITOR_RECENT_OPENS);
    for (u32 k = 0; k < kept; ++k) {
        u32 slot = (recent_count - 1 - k) % EDITOR_RECENT_OPENS;
        if (balance_at[slot] == target) {
            scan->match = recent[slot];
            return;
        }
    }
    if (recent_count <= EDITOR_RECENT_OPENS) return;
    // The match is older than the ring holds: walk the line once more.
    s64 balance = 0;
    for (u32 p = from;;) {
        char ch = 0;
        u32 kind = editor_lex(e, base, &p, to, &ch);
        if (kind == EDITOR_LEX_END || kind == EDITOR_LEX_COMMENT_OPEN) break;
        if (kind == EDITOR_LEX_COMMENT_END) {
            balance = 0;
            scan->match = INVALID_INDEX;
            continue;
        }
        if (kind != EDITOR_LEX_CODE) continue;
        if (ch == open) {
            if (balance == target) scan->match = p - 1;
            --balance;
        } else if (ch == close) {
            ++balance;
        }
    }
}

// Whether a line's first non-blank character is a lone '*' (" * text").
static b32 editor_starts_with_star(const EditorBuffer* e, u32 start, u32 end) {
    u32 p = start;
    while (p < end && (editor_byte(e, p) == ' ' || editor_byte(e, p) == '\t')) ++p;
    if (p == end || editor_byte(e, p) != '*') return 0;
    char next = p + 1 < end ? editor_byte(e, p + 1) : ' ';
    return next == ' ' || next == '\t' || next == '*';
}

#define EDITOR_COMMENT_LOOKBACK 256   // " * text" lines followed up to their "/*"

// Whether `line` (whose scan is `*scan`) looks like the inside of a block
// comment: it opens one it does not close, or it starts with a lone '*' and
// the lines above it lead, through more such lines, to an unclosed "/*". A
// leading '*' that continues an expression ("  * b;") is code. The lines
// above are charged to `*budget`; when it runs out the answer is 1, which
// leaves the text alone.
static b32 editor_comment_line(const EditorBuffer* e, u32 line, const EditorBracketScan* scan, u32* budget) {
    if (scan->ends_in_comment) return 1;
    if (scan->starts_in_comment) return 0;
    if (!editor_starts_with_star(e, editor_line_start(e, line), editor_line_end(e, line))) return 0;
    for (u32 k = 0; k < EDITOR_COMMENT_LOOKBACK && line > 0; ++k) {
        --line;
        u32 start = editor_line_start(e, line);
        u32 end = editor_line_end(e, line);
        if (end - start > *budget) {
            *budget = 0;
            return 1;
        }
        *budget -= end - start;
        u32 p = start;
        while (p < end && (editor_byte(e, p) == ' ' || editor_byte(e, p) == '\t')) ++p;
        if (p == end) continue;
        EditorBracketScan above = {};
        editor_scan_brackets(e, start, end, '{', '}', INVALID_INDEX, &above);
        if (above.ends_in_comment) return 1;
        if (above.starts_in_comment || !editor_starts_with_star(e, start, end)) return 0;
    }
    return 0;
}

// The opening bracket matching a `close` typed at the start of `line`
// (INVALID_INDEX when there is none, when it lies further back than
// `*budget` bytes, which the scan spends, or when the caret looks to be
// inside a block comment).
static u32 editor_find_open(const EditorBuffer* e, u32 line, char open, char close, u32* budget) {
    u32 depth = 0;
    b32 in_comment = 0;   // the line's end is inside a block comment closed further down
    b32 first = 1;        // no non-blank line seen yet
    while (line-- > 0) {
        u32 start = editor_line_start(e, line);
        u32 end = editor_line_end(e, line);
        if (end - start > *budget) {
            *budget = 0;
            return INVALID_INDEX;
        }
        *budget -= end - start;
        u32 limit = end;
        if (in_comment) {
            // Only the text before the comment's "/*" is code.
            limit = INVALID_INDEX;
            for (u32 p = end; p > start + 1; --p) {
                if (editor_byte(e, p - 2) == '/' && editor_byte(e, p - 1) == '*') {
                    limit = p - 2;
                    break;
                }
            }
            if (limit == INVALID_INDEX) continue;
        }
        EditorBracketScan scan = {};
        editor_scan_brackets(e, start, limit, open, close, depth, &scan);
        if (first) {
            u32 p = start;
            while (p < limit && (editor_byte(e, p) == ' ' || editor_byte(e, p) == '\t')) ++p;
            if (p < limit) {
                first = 0;
                if (!in_comment && editor_comment_line(e, line, &scan, budget)) return INVALID_INDEX;
            }
        }
        if (scan.match != INVALID_INDEX) return scan.match;
        in_comment = scan.starts_in_comment;
        depth = depth + scan.closes - scan.opens;
    }
    return INVALID_INDEX;
}

b32 editor_type(EditorBuffer* e, String text) {
    char close = text.len == 1 ? text.data[0] : 0;
    char open = close == '}' ? '{' : close == ')' ? '(' : close == ']' ? '[' : 0;
    if (!open) return editor_insert(e, text);
    // A closing bracket typed where only blanks precede it on the line
    // takes the indentation of the line with its opening bracket.
    EditorEdit* edits = editor_edits(e);
    u32 budget = EDITOR_BRACKET_SCAN;
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret* c = &e->carets[i];
        if (editor_has_selection(c)) e->group_open = 0;
        u32 from = editor_caret_start(c);
        u32 to = editor_caret_end(c);
        edits[i].from = from;
        edits[i].to = to;
        edits[i].text = text;
        if (from != to || budget == 0) {
            continue;
        }
        u32 line = editor_line_of(e, from);
        u32 start = editor_line_start(e, line);
        // Only the first caret of a line, after nothing but blanks.
        if (i > 0 && editor_caret_end(&e->carets[i - 1]) >= start) continue;
        b32 blank = 1;
        for (u32 p = start; p < from && blank; ++p) {
            char ch = editor_byte(e, p);
            blank = ch == ' ' || ch == '\t';
        }
        if (!blank) continue;
        u32 match = editor_find_open(e, line, open, close, &budget);
        if (match == INVALID_INDEX) continue;
        u32 match_start = editor_line_start(e, editor_line_of(e, match));
        u32 indent = 0;
        while (match_start + indent < match) {
            char ch = editor_byte(e, match_start + indent);
            if (ch != ' ' && ch != '\t') break;
            ++indent;
        }
        if (indent + 1 > EDITOR_SCRATCH) continue;   // keeps its indentation
        char* out = e->scratch + (u64)i * EDITOR_SCRATCH;
        editor_copy(e, match_start, match_start + indent, out);
        out[indent] = close;
        edits[i].from = start;
        edits[i].text = str_make(out, indent + 1);
    }
    return editor_apply(e, edits, e->caret_count, EDITOR_GROUP_TYPING);
}

// Whether the last code character of [start, end) on one line is an
// opening brace (not one in a comment or a literal, nor on a line that looks
// like the inside of a block comment). Spends `*budget` like
// editor_find_open; when it runs out the answer is 0.
static b32 editor_opens_scope(const EditorBuffer* e, u32 line, u32 start, u32 end, u32* budget) {
    if (end - start > *budget) {
        *budget = 0;
        return 0;
    }
    *budget -= end - start;
    u32 last = end;
    while (last > start && (editor_byte(e, last - 1) == ' ' || editor_byte(e, last - 1) == '\t')) --last;
    if (last == start || editor_byte(e, last - 1) != '{') return 0;
    EditorBracketScan scan = {};
    editor_scan_brackets(e, start, last, '{', '}', 0, &scan);
    return scan.match == last - 1 && !editor_comment_line(e, line, &scan, budget);
}

b32 editor_newline(EditorBuffer* e) {
    // Each caret's text, the break and then its line's indentation (up to
    // what fits the caret's scratch bytes), is built in the scratch area.
    // After an opening brace the new line goes one level deeper, and a
    // closing brace right after the caret moves to a line of its own at the
    // opening line's indentation (a second edit), leaving the caret between.
    static const char spaces[] = "        ";
    EditorEdit* edits = editor_edits(e);
    String br = editor_line_break(e);
    u32 count = 0;
    u32 budget = EDITOR_BRACKET_SCAN;   // for all carets together
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret* c = &e->carets[i];
        u32 from = editor_caret_start(c);
        u32 to = editor_caret_end(c);
        u32 line = editor_line_of(e, from);
        u32 start = editor_line_start(e, line);
        char* text = e->scratch + (u64)i * EDITOR_SCRATCH;
        memcpy(text, br.data, br.len);
        u32 n = br.len;
        b32 tabs = 0;
        for (u32 p = start; p < from && n < EDITOR_SCRATCH; ++p) {
            char ch = editor_byte(e, p);
            if (ch != ' ' && ch != '\t') break;
            tabs |= ch == '\t';
            text[n++] = ch;
        }
        u32 indent = n - br.len;
        String unit = tabs ? STR("\t") : str_make(spaces, EDITOR_INDENT_WIDTH);
        b32 deeper = n + unit.len <= EDITOR_SCRATCH && editor_opens_scope(e, line, start, from, &budget);
        u32 close = INVALID_INDEX;
        if (deeper) {
            memcpy(text + n, unit.data, unit.len);
            n += unit.len;
            // "{|}": the closing brace gets its own line.
            u32 end = editor_line_end(e, line);
            u32 p = to;
            while (p < end && (editor_byte(e, p) == ' ' || editor_byte(e, p) == '\t')) ++p;
            b32 room = n + br.len + indent <= EDITOR_SCRATCH && count + 2 + (e->caret_count - i - 1) <= EDITOR_MAX_CARETS;
            b32 alone = i + 1 == e->caret_count || editor_caret_start(&e->carets[i + 1]) > p;
            if (p < end && editor_byte(e, p) == '}' && room && alone) close = p;
        }
        edits[count].from = from;
        edits[count].to = close == INVALID_INDEX ? to : close;
        edits[count].text = str_make(text, n);
        ++count;
        if (close != INVALID_INDEX) {
            char* tail = text + n;
            memcpy(tail, br.data, br.len);
            memcpy(tail + br.len, text + br.len, indent);
            edits[count].from = edits[count].to = close;
            edits[count].text = str_make(tail, br.len + indent);
            ++count;
        }
    }
    return editor_apply(e, edits, count, EDITOR_GROUP_OTHER);
}

b32 editor_delete(EditorBuffer* e, b32 forward, b32 word) {
    EditorEdit* edits = editor_edits(e);
    u32 count = 0;
    u32 previous_end = 0;
    for (u32 i = 0; i < e->caret_count; ++i) {
        EditorCaret* c = &e->carets[i];
        u32 from = editor_caret_start(c);
        u32 to = editor_caret_end(c);
        if (from == to) {
            if (forward) to = word ? editor_word_right(e, from) : editor_next_char(e, from);
            else from = word ? editor_word_left(e, to) : editor_prev_char(e, to);
        }
        // Ranges of neighboring carets must not overlap.
        if (count > 0 && from < previous_end) from = previous_end;
        if (to < from) to = from;
        edits[count].from = from;
        edits[count].to = to;
        edits[count].text = str_make("", 0);
        previous_end = to;
        ++count;
    }
    b32 had_selection = 0;
    for (u32 i = 0; i < e->caret_count; ++i) had_selection |= editor_has_selection(&e->carets[i]);
    return editor_apply(e, edits, count, had_selection || word ? EDITOR_GROUP_OTHER : EDITOR_GROUP_DELETING);
}

// The range a caret copies or cuts: its selection, or its whole line
// (including the break) when nothing is selected anywhere.
static void editor_copy_range(const EditorBuffer* e, const EditorCaret* c, b32 whole, u32* from, u32* to) {
    if (!whole) {
        *from = editor_caret_start(c);
        *to = editor_caret_end(c);
        return;
    }
    u32 line = editor_line_of(e, c->head);
    *from = editor_line_start(e, line);
    *to = line + 1 < e->line_count ? editor_line_start(e, line + 1) : editor_length(e);
}

u32 editor_copy_selection(EditorBuffer* e, char* out, u32 capacity, b32* whole_lines) {
    b32 any = 0;
    for (u32 i = 0; i < e->caret_count; ++i) any |= editor_has_selection(&e->carets[i]);
    *whole_lines = !any;
    String br = editor_line_break(e);
    u32 used = 0;
    u32 previous_line = INVALID_INDEX;
    for (u32 i = 0; i < e->caret_count; ++i) {
        const EditorCaret* c = &e->carets[i];
        if (any && !editor_has_selection(c)) continue;
        if (!any) {
            // Several carets on one line copy it once.
            u32 line = editor_line_of(e, c->head);
            if (line == previous_line) continue;
            previous_line = line;
        }
        u32 from, to;
        editor_copy_range(e, c, !any, &from, &to);
        if (any && used > 0) {
            if (used + br.len <= capacity) memcpy(out + used, br.data, br.len);
            used += br.len;
        }
        if (used + (to - from) <= capacity) editor_copy(e, from, to, out + used);
        used += to - from;
        // A last line without a break still copies as a whole line.
        if (!any && (to == from || editor_byte(e, to - 1) != '\n')) {
            if (used + br.len <= capacity) memcpy(out + used, br.data, br.len);
            used += br.len;
        }
    }
    return used;
}

b32 editor_cut(EditorBuffer* e) {
    b32 any = 0;
    for (u32 i = 0; i < e->caret_count; ++i) any |= editor_has_selection(&e->carets[i]);
    EditorEdit* edits = editor_edits(e);
    u32 count = 0;
    u32 previous_end = 0;
    for (u32 i = 0; i < e->caret_count; ++i) {
        u32 from, to;
        editor_copy_range(e, &e->carets[i], !any, &from, &to);
        if (count > 0 && from < previous_end) from = previous_end;
        if (to < from) to = from;
        edits[count].from = from;
        edits[count].to = to;
        edits[count].text = str_make("", 0);
        previous_end = to;
        ++count;
    }
    return editor_apply(e, edits, count, EDITOR_GROUP_OTHER);
}

b32 editor_indent(EditorBuffer* e, b32 outdent, u32 tab_size) {
    static const char spaces[] = "                                ";
    tab_size = MAX(1u, MIN(tab_size, (u32)sizeof(spaces) - 1));
    EditorEdit* edits = editor_edits(e);
    u32 count = 0;
    b32 any = 0;
    for (u32 i = 0; i < e->caret_count; ++i) any |= editor_has_selection(&e->carets[i]);
    if (!any && !outdent) {
        // Spaces up to the next tab stop at every caret.
        for (u32 i = 0; i < e->caret_count; ++i) {
            u32 head = e->carets[i].head;
            u32 start = editor_line_start(e, editor_line_of(e, head));
            u32 column = 0;
            for (u32 p = start; p < head; p = editor_next_char(e, p)) {
                column = editor_byte(e, p) == '\t' ? (column / tab_size + 1) * tab_size : column + 1;
            }
            edits[count].from = edits[count].to = head;
            edits[count].text = str_make(spaces, tab_size - column % tab_size);
            ++count;
        }
        return editor_apply(e, edits, count, EDITOR_GROUP_OTHER);
    }
    // Every line touched by a caret (a selection ending at a line start does
    // not touch that line), each once: [first, last] per caret, in the
    // scratch area. Indenting keeps every line number, so these hold while
    // the edits are made.
    u32* ranges = (u32*)e->scratch;
    for (u32 i = 0; i < e->caret_count; ++i) {
        const EditorCaret* c = &e->carets[i];
        u32 first = editor_line_of(e, editor_caret_start(c));
        u32 last = editor_line_of(e, editor_caret_end(c));
        if (last > first && editor_line_start(e, last) == editor_caret_end(c)) --last;
        ranges[2 * i] = first;
        ranges[2 * i + 1] = last;
    }
    // First count the lines that change and the bytes involved, so that the
    // whole command is checked (and refused whole) before anything changes.
    // The edit list holds EDITOR_MAX_CARETS edits, so more lines are made in
    // parts; the line index is brought up to date once at the end, and until
    // then a line's start is its old start plus what earlier parts added.
    u64 lines = 0;
    u64 bytes = 0;
    u32 flags = EDITOR_APPLY_KEEP_LINES;
    s64 shift = 0;   // bytes the parts made so far added (or removed)
    s64 part = 0;    // bytes the part being built adds (or removes)
    u32 first_from = INVALID_INDEX;   // old offsets of the first and last edits
    u32 last_to = 0;
    for (u32 pass = 0; pass < 2; ++pass) {
        u32 next_line = 0;
        count = 0;
        b32 started = 0;
        for (u32 i = 0; i < e->caret_count; ++i) {
            for (u32 line = MAX(ranges[2 * i], next_line); line <= ranges[2 * i + 1]; ++line) {
                u32 old_start = e->line_starts[line];
                u32 start = (u32)((s64)old_start + shift);
                u32 end = editor_length(e);
                if (line + 1 < e->line_count) {
                    end = (u32)((s64)e->line_starts[line + 1] + shift) - 1;   // the '\n'
                    if (end > start && editor_byte(e, end - 1) == '\r') --end;
                }
                u32 p = start;
                if (outdent) {
                    if (p < end && editor_byte(e, p) == '\t') {
                        ++p;
                    } else {
                        while (p < end && p - start < tab_size && editor_byte(e, p) == ' ') ++p;
                    }
                    if (p == start) continue;
                } else if (end == start) {
                    continue;   // empty lines stay empty
                }
                if (pass == 0) {
                    ++lines;
                    bytes += outdent ? p - start : tab_size;
                    continue;
                }
                if (first_from == INVALID_INDEX) first_from = old_start;
                last_to = old_start + (p - start);
                edits[count].from = start;
                edits[count].to = p;
                edits[count].text = outdent ? str_make("", 0) : str_make(spaces, tab_size);
                part += outdent ? -(s64)(p - start) : (s64)tab_size;
                if (++count == EDITOR_MAX_CARETS) {
                    // The edit list is full: make these and go on in the same
                    // undo group.
                    editor_apply_part(e, edits, count, started ? flags | EDITOR_APPLY_JOIN : flags);
                    started = 1;
                    count = 0;
                    shift += part;
                    part = 0;
                }
            }
            next_line = MAX(next_line, ranges[2 * i + 1] + 1);
        }
        if (pass == 0) {
            if (lines == 0) return 1;
            if (!outdent && bytes > editor_gap(e)) {
                e->overflowed = 1;
                return 0;
            }
            // One undo group for the whole command, or no history at all.
            b32 logged = e->undo_capacity && lines <= 0xFFFFFFFFu && bytes <= 0xFFFFFFFFu &&
                         editor_undo_room(e, (u32)lines, (u32)bytes);
            if (!logged) flags |= EDITOR_APPLY_UNLOGGED;
        } else if (count) {
            editor_apply_part(e, edits, count, started ? flags | EDITOR_APPLY_JOIN : flags);
            shift += part;
        }
    }
    if (first_from != INVALID_INDEX) editor_relines(e, first_from, (u32)((s64)last_to + shift), shift);
    return 1;
}
