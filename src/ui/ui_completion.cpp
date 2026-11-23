// ui_completion.cpp - the completion list and parameter info (see ui_completion.h).
#include "ui/ui_completion.h"
#include "code/syntax.h"

#include <math.h>
#include <stdio.h>

static b32 ucp_ident_char(char c) {
    u8 b = (u8)c;
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_' || b >= 0x80;
}

static b32 ucp_single_caret(const EditorBuffer* e) {
    return e->caret_count == 1 && !editor_has_selection(&e->carets[0]);
}

static u32 ucp_head(const EditorBuffer* e) {
    return e->carets[e->primary].head;
}

// Where the word that ends at the caret starts.
static u32 ucp_word_start(const EditorBuffer* e) {
    u32 at = ucp_head(e);
    while (at > 0 && at - 1 < editor_length(e) && ucp_ident_char(editor_byte(e, at - 1)) &&
           ucp_head(e) - at < COMPLETION_NAME_CAP) {
        --at;
    }
    return at;
}

void ui_completion_init(UiCompletion* c, CompletionWorker* worker) {
    memset(c, 0, sizeof(*c));
    c->worker = worker;
    c->file = INVALID_INDEX;
}

// Anything shows or is on its way.
static b32 ucp_wanted(const UiCompletion* c) {
    return c->list_wanted || c->signature_wanted || c->quick_wanted || c->quick_open;
}

static void ucp_close_quick(UiCompletion* c) {
    c->quick_wanted = 0;
    c->quick_open = 0;
    c->quick_count = 0;
}

static void ucp_close_list(UiCompletion* c) {
    c->list_wanted = 0;
    c->open = 0;
    c->no_match = 0;
    c->explicit_open = 0;
    c->complete_word = 0;
    c->in_word = 0;
    c->navigated = 0;
    c->commit_pending = 0;
    c->scroll = 0.0f;
    c->count = 0;
    if (!ucp_wanted(c)) {
        c->editor = 0;
        c->pending = 0;
    }
}

void ui_completion_close(UiCompletion* c) {
    c->signature_wanted = 0;
    c->signature_open = 0;
    ucp_close_quick(c);
    ucp_close_list(c);
    c->editor = 0;
    c->pending = 0;
}

b32 ui_completion_waiting(const UiCompletion* c) {
    // An answer the worker published that no frame has taken yet is still
    // waited for: the worker can finish between the frame that posted the
    // request and this question, and nothing else would take it.
    b32 untaken = c->posted && (!c->result || c->result->seq < c->posted);
    return c->worker && c->editor && (c->list_wanted || c->signature_wanted || c->quick_wanted) &&
           (c->pending || untaken || completion_worker_busy(c->worker) || (c->result && c->result->searching));
}

// Sends the document as it is now and what is wanted of it.
static void ucp_post(UiCompletion* c, EditorBuffer* e) {
    c->pending = 0;
    if (!c->worker || (!c->list_wanted && !c->signature_wanted && !c->quick_wanted)) return;
    String text = editor_text(e);
    CompletionWorker* w = c->worker;
    if (text.len > w->text_capacity) {
        ui_completion_close(c);
        return;
    }
    CompletionRequest* r = completion_worker_request(w);
    memcpy(r->text, text.data, text.len);
    r->length = text.len;
    r->caret = ucp_head(e);
    r->language = (u32)c->language;
    r->file = c->use_index ? c->file : INVALID_INDEX;
    r->flags = (c->list_wanted ? (u32)COMPLETION_REQUEST_LIST : 0u) |
               (c->signature_wanted ? (u32)COMPLETION_REQUEST_SIGNATURE : 0u) |
               (c->quick_wanted ? (u32)COMPLETION_REQUEST_EXPLICIT_TYPE : 0u) |
               (c->use_index ? (u32)COMPLETION_REQUEST_INDEX : 0u);
    u32 word_start = ucp_word_start(e);
    r->refine_base = c->list_wanted && c->in_word && word_start == c->posted_word_start ? c->list_seq : 0u;
    u32 seq = completion_worker_post(w);
    c->posted = seq;
    if (c->list_wanted) {
        c->list_seq = seq;
        c->posted_word_start = word_start;
        c->in_word = 1;
    }
    if (c->signature_wanted) c->signature_seq = seq;
    if (c->quick_wanted) {
        c->quick_seq = seq;
        c->quick_version = e->version;
    }
    c->text_version = e->version;
    c->caret = r->caret;
}

const CompletionResult* ui_completion_take(UiCompletion* c) {
    const CompletionResult* newest = c->worker ? completion_worker_take(c->worker) : 0;
    if (newest) c->result = newest;
    return c->result;
}

u32 ui_completion_definition(UiCompletion* c, EditorBuffer* e) {
    if (!c->worker) return 0;
    ui_completion_close(c);
    String text = editor_text(e);
    CompletionWorker* w = c->worker;
    if (text.len > w->text_capacity) return 0;
    CompletionRequest* r = completion_worker_request(w);
    memcpy(r->text, text.data, text.len);
    r->length = text.len;
    r->caret = ucp_head(e);
    r->language = (u32)c->language;
    r->file = c->use_index ? c->file : INVALID_INDEX;
    r->flags = (u32)COMPLETION_REQUEST_DEFINITION | (c->use_index ? (u32)COMPLETION_REQUEST_INDEX : 0u);
    r->refine_base = 0;
    u32 seq = completion_worker_post(w);
    c->posted = seq;
    return seq;
}

static void ucp_select(UiCompletion* c, u32 row) {
    if (!c->count) {
        c->selected = 0;
        return;
    }
    c->selected = MIN(row, c->count - 1);
    c->selected_hash = c->result->items[c->order[c->selected]].hash;
    c->reveal = 1;
}

static const CompletionItem* ucp_chosen(const UiCompletion* c) {
    if (!c->count || !c->result || c->selected >= c->count) return 0;
    return &c->result->items[c->order[c->selected]];
}

// The newest list for the word at the caret now: its items re-ranked for
// the word as typed so far (best first, ties by name).
static void ucp_filter(UiCompletion* c, EditorBuffer* e) {
    c->count = 0;
    const CompletionResult* r = c->result;
    if (!r || !r->list_seq || !r->active) return;
    u32 head = ucp_head(e);
    u32 start = ucp_word_start(e);
    if (start != r->word_start || head < start || head - start >= COMPLETION_NAME_CAP) return;
    c->word_len = head - start;
    editor_copy(e, start, head, c->word);
    for (u32 i = 0; i < c->word_len; ++i) c->lower[i] = char_lower(c->word[i]);
    for (u32 i = 0; i < r->count; ++i) {
        const CompletionItem* it = &r->items[i];
        s32 match = completion_match(c->word, c->lower, c->word_len, it->name, it->name_len);
        if (match < 0) continue;
        s32 score = match + it->bonus;
        // Insertion keeps the worker's order among equal scores.
        u32 at = c->count++;
        while (at > 0 && c->rank[at - 1] < score) {
            c->order[at] = c->order[at - 1];
            c->rank[at] = c->rank[at - 1];
            --at;
        }
        c->order[at] = i;
        c->rank[at] = score;
    }
    // The chosen item stays chosen while it is listed.
    if (c->navigated) {
        for (u32 i = 0; i < c->count; ++i) {
            if (r->items[c->order[i]].hash == c->selected_hash) {
                c->selected = i;
                return;
            }
        }
    }
    c->navigated = 0;
    ucp_select(c, 0);
}

// Replaces the word being typed with the chosen item.
static void ucp_commit(UiCompletion* c, EditorBuffer* e) {
    ucp_filter(c, e);
    const CompletionItem* item = ucp_chosen(c);
    u32 head = ucp_head(e);
    u32 start = head - c->word_len;
    if (item && ucp_single_caret(e)) {
        editor_set_caret(e, head, start);
        editor_insert(e, str_make(item->name, item->name_len));
    }
    ucp_close_list(c);
}

// The newest result decides whether the list shows.
static void ucp_update_list(UiCompletion* c, EditorBuffer* e) {
    const CompletionResult* r = c->result;
    if (!c->list_wanted) return;
    ucp_filter(c, e);
    b32 answered = r && r->list_seq == c->list_seq && !c->pending;
    if (answered) {
        b32 keep = r->active;
        if (keep && !c->explicit_open) {
            // Opened by typing: a word, or a member access whose type is known.
            keep = r->access != COMPLETION_ACCESS_NONE ? (r->resolved || r->prefix_len > 0) : r->prefix_len > 0;
        }
        if (keep && !r->count && !r->searching) {
            if (r->prefix_len > 0) {
                // Nothing matches the word typed so far: hide the list but
                // keep following the word, so that Backspace or typing on
                // shows it again once something matches.
                c->no_match = 1;
                c->complete_word = 0;
                c->open = 0;
                return;
            }
            keep = 0;
        }
        c->no_match = 0;
        if (!keep) {
            ucp_close_list(c);
            return;
        }
        if (c->complete_word && !r->searching) {
            c->complete_word = 0;
            if (r->count == 1 && c->count == 1 && c->word_len) {
                ucp_commit(c, e);
                return;
            }
        }
    }
    c->open = c->count > 0;
}

static void ucp_start(UiCompletion* c, EditorBuffer* e, b32 explicit_open) {
    c->editor = e;
    c->list_wanted = 1;
    c->pending = 1;
    c->in_word = 0;
    c->navigated = 0;
    c->no_match = 0;
    c->explicit_open = explicit_open;
}

void ui_completion_list_members(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled || !c->worker) return;
    ucp_start(c, e, 1);
}

void ui_completion_complete_word(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled || !c->worker) return;
    ucp_start(c, e, 1);
    c->complete_word = 1;
}

void ui_completion_parameter_info(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled || !c->worker) return;
    c->signature_wanted = 1;
    c->editor = e;
    c->pending = 1;
    ucp_close_quick(c);
}

// Shows the quick actions menu: Use Explicit Type when `type` names a known
// type, then the host's commands offered when it was asked for.
static void ucp_open_quick(UiCompletion* c, EditorBuffer* e, const CompletionExplicitType* type) {
    c->quick_count = 0;
    if (type && type->var_len == 3 && type->len && type->len <= sizeof(type->text)) {
        c->action = *type;
        UiQuickItem* item = &c->quick_items[c->quick_count++];
        item->kind = UI_QUICK_EXPLICIT_TYPE;
        item->command = 0;
        item->label = STR("Use explicit type ");
        item->code = str_make(c->action.text, c->action.len);
    }
    for (u32 i = 0; i < c->quick_offered_count && c->quick_count < UI_QUICK_MAX_ITEMS; ++i) {
        UiQuickItem* item = &c->quick_items[c->quick_count++];
        item->kind = UI_QUICK_COMMAND;
        item->command = c->quick_offered[i].command;
        item->label = c->quick_offered[i].label;
        item->code = str_make("", 0);
    }
    c->quick_selected = 0;
    c->quick_open = 1;
    c->editor = e;
    c->text_version = e->version;
    c->caret = ucp_head(e);
}

void ui_completion_quick_actions(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled || !c->worker) return;
    ui_completion_close(c);
    c->quick_offered_count = 0;
    u32 offered = MIN(c->quick_command_count, (u32)UI_QUICK_MAX_COMMANDS);
    for (u32 i = 0; i < offered; ++i) {
        const UiQuickCommand* q = &c->quick_commands[i];
        if (q->command && q->label.len) c->quick_offered[c->quick_offered_count++] = *q;
    }
    if (c->language == SOURCE_CSHARP && ucp_single_caret(e)) {
        // The worker says whether the caret is on a var and what it stands for.
        c->editor = e;
        c->quick_wanted = 1;
        c->pending = 1;
    } else {
        ucp_open_quick(c, e, 0);
    }
}

u32 ui_completion_take_command(UiCompletion* c) {
    u32 command = c->quick_chosen;
    c->quick_chosen = 0;
    return command;
}

// Writes the type Use Explicit Type offers in place of its `var`, when the
// document is still the one it answers for.
static void ucp_apply_action(UiCompletion* c, EditorBuffer* e) {
    const CompletionExplicitType* a = &c->action;
    u32 end = a->var_start + a->var_len;
    char word[4] = {};
    b32 same = a->len && a->var_len == 3 && e->version == c->quick_version && end <= editor_length(e) &&
               ucp_single_caret(e);
    if (same) {
        editor_copy(e, a->var_start, end, word);
        same = memcmp(word, "var", 3) == 0;
    }
    ucp_close_quick(c);
    if (same) {
        editor_set_caret(e, end, a->var_start);
        editor_insert(e, str_make(a->text, a->len));
    }
    if (!ucp_wanted(c)) c->editor = 0;
}

// Runs the quick action chosen: Use Explicit Type here, a host command by
// handing it to the host.
static void ucp_run_quick(UiCompletion* c, EditorBuffer* e, u32 row) {
    if (row >= c->quick_count) {
        ucp_close_quick(c);
        if (!ucp_wanted(c)) c->editor = 0;
        return;
    }
    UiQuickItem item = c->quick_items[row];
    if (item.kind == UI_QUICK_EXPLICIT_TYPE) {
        ucp_apply_action(c, e);
        return;
    }
    ucp_close_quick(c);
    c->quick_chosen = item.command;
    if (!ucp_wanted(c)) c->editor = 0;
}

// ---------------------------------------------------------------------------
// Keys and typing

b32 ui_completion_key(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiKeyEvent* k) {
    (void)ui;
    if (!c->enabled || !c->worker) return 0;
    u8 mods = k->modifiers;
    if (k->key == UI_KEY_SPACE && mods == UI_MOD_CTRL) {
        ui_completion_complete_word(c, e);
        return 1;
    }
    if (k->key == UI_KEY_SPACE && mods == (UI_MOD_CTRL | UI_MOD_SHIFT)) {
        ui_completion_parameter_info(c, e);
        return 1;
    }
    if (k->key == 'J' && mods == UI_MOD_CTRL) {
        ui_completion_list_members(c, e);
        return 1;
    }
    if (k->key == UI_KEY_ENTER && mods == UI_MOD_ALT) {
        ui_completion_quick_actions(c, e);
        return 1;
    }
    if (c->editor != e) return 0;
    if (c->quick_wanted && mods == 0 && k->key == UI_KEY_ESCAPE) {
        ucp_close_quick(c);
        if (!ucp_wanted(c)) c->editor = 0;
        return 1;
    }
    if (c->quick_open) {
        if (mods == 0 && (k->key == UI_KEY_ENTER || k->key == UI_KEY_TAB)) {
            ucp_run_quick(c, e, c->quick_selected);
            return 1;
        }
        if (mods == 0 && (k->key == UI_KEY_UP || k->key == UI_KEY_DOWN)) {
            u32 n = c->quick_count;
            if (n) c->quick_selected = (c->quick_selected % n + (k->key == UI_KEY_UP ? n - 1 : 1)) % n;
            return 1;
        }
        b32 escape = mods == 0 && k->key == UI_KEY_ESCAPE;
        ucp_close_quick(c);
        if (!ucp_wanted(c)) c->editor = 0;
        if (escape) return 1;
        if (c->editor != e) return 0;
    }
    if (c->list_wanted) {
        // What the keys act on is what the word typed so far shows.
        ucp_filter(c, e);
        c->open = c->count > 0;
    }
    if (c->open) {
        s32 page = UI_COMPLETION_ROWS - 1;
        switch (k->key) {
        case UI_KEY_UP:
        case UI_KEY_DOWN:
        case UI_KEY_PAGE_UP:
        case UI_KEY_PAGE_DOWN: {
            if (mods) break;
            s32 delta = k->key == UI_KEY_UP ? -1 : k->key == UI_KEY_DOWN ? 1 : k->key == UI_KEY_PAGE_UP ? -page : page;
            s32 row = (s32)c->selected + delta;
            ucp_select(c, (u32)MAX(row, 0));
            c->navigated = 1;
            return 1;
        }
        case UI_KEY_ENTER:
        case UI_KEY_TAB: {
            if (mods) break;
            const CompletionItem* item = ucp_chosen(c);
            // A word typed out in full: the key does its usual work.
            if (!item || (item->name_len == c->word_len && memcmp(item->name, c->word, c->word_len) == 0)) {
                ucp_close_list(c);
                return 0;
            }
            ucp_commit(c, e);
            return 1;
        }
        case UI_KEY_ESCAPE:
            if (mods) break;
            ucp_close_list(c);
            return 1;
        case UI_KEY_LEFT:
        case UI_KEY_RIGHT:
        case UI_KEY_HOME:
        case UI_KEY_END:
            ucp_close_list(c);
            return 0;
        default: break;
        }
        return 0;
    }
    if (c->list_wanted && mods == 0 && (k->key == UI_KEY_ESCAPE || k->key == UI_KEY_ENTER || k->key == UI_KEY_TAB)) {
        // Nothing shows yet: the key does its usual work. Escape is used up
        // by a list still on its way, not by one hidden for matching nothing.
        b32 hidden = c->no_match;
        ucp_close_list(c);
        if (k->key == UI_KEY_ESCAPE && !c->signature_open && !hidden) return 1;
    }
    if (c->signature_open && mods == 0) {
        const CompletionSignature* sig = &c->result->signature;
        if ((k->key == UI_KEY_UP || k->key == UI_KEY_DOWN) && sig->overloads > 1) {
            u32 next = (sig->overload + (k->key == UI_KEY_UP ? sig->overloads - 1 : 1)) % sig->overloads;
            c->overload_seq = completion_worker_overload(c->worker, next);
            return 1;
        }
        if (k->key == UI_KEY_ESCAPE) {
            c->signature_wanted = 0;
            c->signature_open = 0;
            if (!ucp_wanted(c)) c->editor = 0;
            return 1;
        }
    }
    return 0;
}

void ui_completion_edited(UiCompletion* c, EditorBuffer* e, u16 key, u32 codepoint) {
    if (!c->enabled || !c->worker) return;
    if (!ucp_single_caret(e)) {
        ui_completion_close(c);
        return;
    }
    b32 here = c->editor == e;
    if (codepoint) {
        u32 head = ucp_head(e);
        u32 n = codepoint < 0x80 ? 1u : codepoint < 0x800 ? 2u : codepoint < 0x10000 ? 3u : 4u;
        char before = head > n ? editor_byte(e, head - n - 1) : 0;
        char typed = codepoint < 0x80 ? (char)codepoint : 'a';
        if (ucp_ident_char(typed)) {
            // Filter the list; a new word opens it.
            if (here && c->list_wanted) c->pending = 1;
            else if (!ucp_ident_char(before)) ucp_start(c, e, 0);
        } else if (typed == '.' || (typed == '>' && before == '-') || (typed == ':' && before == ':')) {
            ucp_start(c, e, 0);
        } else if (here && c->list_wanted) {
            ucp_close_list(c);
        }
        if (typed == '(') {
            c->signature_wanted = 1;
            c->editor = e;
            c->pending = 1;
        } else if (c->signature_wanted && c->editor == e) {
            c->pending = 1;
        }
        return;
    }
    if (!here) return;
    if ((key == UI_KEY_BACKSPACE || key == UI_KEY_DELETE) && c->list_wanted) {
        c->pending = 1;
    } else {
        ucp_close_list(c);
    }
    if (c->signature_wanted) {
        c->editor = e;
        c->pending = 1;
    }
}

// ---------------------------------------------------------------------------
// Drawing

static void ucp_kind_style(const UiColors* col, u32 kind, char* letter, u32* color) {
    *color = col->text;
    switch (kind) {
    case SYMBOL_NAMESPACE: *letter = 'N'; *color = col->text_dim; break;
    case SYMBOL_CLASS: *letter = 'C'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_STRUCT: *letter = 'S'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_UNION: *letter = 'U'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_INTERFACE: *letter = 'I'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_ENUM: *letter = 'E'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_TYPEDEF: *letter = 'T'; *color = col->code[SYNTAX_TYPE]; break;
    case SYMBOL_ENUMERATOR: *letter = 'e'; *color = col->code[SYNTAX_ENUMERATOR]; break;
    case SYMBOL_FUNCTION: *letter = 'f'; *color = col->code[SYNTAX_FUNCTION]; break;
    case SYMBOL_VARIABLE: *letter = 'v'; *color = col->accent; break;
    case SYMBOL_PROPERTY: *letter = 'p'; *color = col->accent; break;
    case SYMBOL_MACRO: *letter = '#'; *color = col->code[SYNTAX_PREPROCESSOR]; break;
    case COMPLETION_KIND_LOCAL: *letter = 'l'; break;
    case COMPLETION_KIND_PARAMETER: *letter = 'a'; break;
    case COMPLETION_KIND_KEYWORD: *letter = 'k'; *color = col->code[SYNTAX_KEYWORD]; break;
    default: *letter = 'w'; *color = col->text_dim; break;
    }
}

static u32 ucp_append(char* out, u32 n, u32 capacity, const char* text, u32 len) {
    u32 room = n + 1 < capacity ? capacity - 1 - n : 0;
    u32 k = MIN(room, len);
    memcpy(out + n, text, k);
    out[n + k] = 0;
    return n + k;
}

// Where the chosen item comes from: "function in Circle · Shapes.h:16".
static u32 ucp_origin(UiCompletion* c, const CompletionItem* item, char* out, u32 capacity) {
    const char* kind = completion_kind_name(item->kind);
    u32 n = ucp_append(out, 0, capacity, kind, (u32)strlen(kind));
    SearchIndex* x = c->use_index && c->worker ? c->worker->index : 0;
    String file = x && item->file != INVALID_INDEX ? search_file_name(x, item->file) : str_make("", 0);
    b32 member = item->detail_len && (item->detail_len != file.len || memcmp(item->detail, file.data, file.len) != 0);
    if (member && item->kind != COMPLETION_KIND_KEYWORD) {
        b32 typed = item->kind == COMPLETION_KIND_LOCAL || item->kind == COMPLETION_KIND_PARAMETER;
        n = ucp_append(out, n, capacity, typed ? " of type " : " in ", typed ? 9 : 4);
        n = ucp_append(out, n, capacity, item->detail, item->detail_len);
    }
    char where[64];
    int w = 0;
    if (file.len && item->line) {
        n = ucp_append(out, n, capacity, " \xC2\xB7 ", 4);
        n = ucp_append(out, n, capacity, file.data, file.len);
        w = snprintf(where, sizeof(where), ":%u", item->line);
    } else if (item->decl != INVALID_INDEX && item->line) {
        w = snprintf(where, sizeof(where), " \xC2\xB7 line %u", item->line);
    }
    if (w > 0) n = ucp_append(out, n, capacity, where, (u32)w);
    return n;
}

static f32 ucp_round(f32 v) {
    return floorf(v + 0.5f);
}

static void ucp_draw_list(UiCompletion* c, Ui* ui, const UiEditorResult* r) {
    if (!c->count) return;
    const CompletionItem* items = c->result->items;
    const UiColors* col = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiViewport* vp = ui->vp;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 row_h = ucp_round(MAX(code->line_height, ui->font[UI_FONT_UI].line_height) + 4.0f * m->scale);
    f32 pad = MAX(ucp_round(2.0f * m->scale), 1.0f);
    f32 icon_w = row_h;
    f32 gap = m->padding;
    u32 count = c->count;
    u32 visible = MIN(count, (u32)UI_COMPLETION_ROWS);
    b32 scrolls = count > visible;
    // As wide as the names shown first (and their details), within limits.
    f32 name_w = 0.0f, detail_w = 0.0f;
    for (u32 i = 0; i < MIN(count, 64u); ++i) {
        const CompletionItem* it = &items[c->order[i]];
        name_w = MAX(name_w, draw_text_width(code, str_make(it->name, it->name_len)));
        detail_w = MAX(detail_w, ui_text_width(ui, UI_FONT_UI, str_make(it->detail, it->detail_len)));
    }
    detail_w = MIN(detail_w, 220.0f * m->scale);
    // What the list leaves out because it did not fit, under it.
    String note = str_make(c->result->note, MIN(c->result->note_len, (u32)COMPLETION_NOTE_CAP));
    f32 note_h = note.len ? row_h + pad : 0.0f;
    f32 w = icon_w + name_w + detail_w + 3.0f * gap + 2.0f * pad + (scrolls ? m->scrollbar_width : 0.0f);
    if (note.len) w = MAX(w, ui_text_width(ui, UI_FONT_UI, note) + gap + 2.0f * pad);
    w = ucp_round(MIN(MAX(w, 260.0f * m->scale), MIN(680.0f * m->scale, vp->width)));
    const CompletionItem* chosen = ucp_chosen(c);
    char origin[192];
    u32 origin_len = chosen ? ucp_origin(c, chosen, origin, sizeof(origin)) : 0;
    u32 description_len = chosen && c->result->described == c->describe_seq ? c->result->description_len : 0;
    b32 describe = chosen && (description_len || origin_len);
    f32 describe_h = describe ? row_h * (description_len ? 2.0f : 1.0f) + pad : 0.0f;
    f32 list_h = (f32)visible * row_h;
    f32 h = list_h + 2.0f * pad + note_h + describe_h;
    // Under the caret's line with the names under the word, else above it.
    String word = str_make(c->word, c->word_len);
    f32 x = r->caret_x - draw_text_width(code, word) - icon_w - pad;
    f32 y = r->caret_y + r->line_height;
    if (y + h > vp->height && r->caret_y - h >= 0.0f) y = r->caret_y - h;
    if (x + w > vp->width) x = vp->width - w;
    x = MAX(x, 0.0f);
    UiRect rect = ui_snap(ui_rect(x, y, x + w, y + h));

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    ui_reset_clip(ui);
    UiId id = ui_id(ui, STR("completion list"));
    ui_register_hit(ui, id, rect, 0);
    ui_fill(ui, rect, col->popup_border);
    ui_fill(ui, ui_shrink(rect, m->border), col->popup);
    UiRect area = ui_shrink(rect, pad);
    UiRect list = ui_cut_top(&area, list_h);
    UiRect bar = scrolls ? ui_cut_right(&list, m->scrollbar_width) : ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    f32 content = (f32)count * row_h;
    f32 max_scroll = MAX(content - list_h, 0.0f);
    if (c->reveal) {
        f32 top = (f32)c->selected * row_h;
        if (top < c->scroll) c->scroll = top;
        else if (top + row_h > c->scroll + list_h) c->scroll = top + row_h - list_h;
        c->reveal = 0;
    }
    ui_wheel_scroll(ui, list, 3.0f * row_h, max_scroll, &c->scroll);
    if (scrolls) ui_scrollbar(ui, ui_part_id(id, 1), bar, 0, content, list_h, &c->scroll);
    c->scroll = MAX(MIN(c->scroll, max_scroll), 0.0f);

    ui_set_clip(ui, list);
    u32 first = (u32)(c->scroll / row_h);
    for (u32 row = first; row < count; ++row) {
        f32 ry = list.y0 + (f32)row * row_h - c->scroll;
        if (ry >= list.y1) break;
        const CompletionItem* it = &items[c->order[row]];
        UiRect rr = ui_rect(list.x0, ry, list.x1, ry + row_h);
        UiResponse resp = ui_interact(ui, ui_part_id(id, 16 + (u64)row), rr, 0);
        if (resp.pressed) {
            ucp_select(c, row);
            c->navigated = 1;
            vp->needs_frame = 1;
        }
        if (resp.double_clicked) c->commit_pending = 1;
        b32 selected = row == c->selected;
        if (selected) ui_fill(ui, rr, col->selection);
        else if (resp.hovered) ui_fill(ui, rr, col->popup_hover);
        // Kind.
        char letter;
        u32 kind_color;
        ucp_kind_style(col, it->kind, &letter, &kind_color);
        UiRect icon = ui_rect(rr.x0, rr.y0, rr.x0 + icon_w, rr.y1);
        UiRect box = ui_shrink(icon, MAX(ucp_round(3.0f * m->scale), 2.0f));
        ui_outline(ui, box, MAX(ucp_round(m->scale), 1.0f), kind_color);
        ui_text(ui, UI_FONT_UI, icon, str_make(&letter, 1), kind_color, UI_ALIGN_CENTER);
        // Name, with what the typing matched in another color.
        UiRect name = ui_rect(icon.x1 + gap * 0.5f, rr.y0, rr.x1 - gap, rr.y1);
        String label = str_make(it->name, it->name_len);
        f32 baseline = ucp_round(rr.y0 + (row_h + code->ascent - code->descent) * 0.5f);
        u32 match = INVALID_INDEX;
        if (c->word_len && c->word_len <= it->name_len) {
            for (u32 i = 0; i + c->word_len <= it->name_len && match == INVALID_INDEX; ++i) {
                u32 k = 0;
                while (k < c->word_len && char_lower(it->name[i + k]) == c->lower[k]) ++k;
                if (k == c->word_len) match = i;
            }
        }
        DrawList* dl = &ui->layers[ui->layer];
        f32 pen = name.x0;
        if (match != INVALID_INDEX) {
            pen = draw_text_at(dl, code, name.x0, pen, baseline, str_make(it->name, match), col->text);
            pen = draw_text_at(dl, code, name.x0, pen, baseline, str_make(it->name + match, c->word_len),
                               col->code[SYNTAX_KEYWORD]);
            u32 rest = match + c->word_len;
            pen = draw_text_at(dl, code, name.x0, pen, baseline, str_make(it->name + rest, it->name_len - rest), col->text);
        } else {
            pen = draw_text_at(dl, code, name.x0, pen, baseline, label, col->text);
        }
        // Detail on the right, where there is room.
        if (it->detail_len) {
            String detail = str_make(it->detail, it->detail_len);
            f32 dw = MIN(ui_text_width(ui, UI_FONT_UI, detail), detail_w);
            UiRect dr = ui_rect(MAX(name.x1 - dw, pen + gap), rr.y0, name.x1, rr.y1);
            if (dr.x1 > dr.x0 + gap) {
                ui_set_clip(ui, ui_intersect(dr, list));
                ui_text(ui, UI_FONT_UI, dr, detail, col->text_dim, UI_ALIGN_RIGHT);
                ui_set_clip(ui, list);
            }
        }
    }
    ui_reset_clip(ui);
    if (note.len) {
        UiRect d = ui_cut_top(&area, note_h);
        ui_fill(ui, ui_rect(rect.x0, d.y0, rect.x1, d.y0 + MAX(ucp_round(m->scale), 1.0f)), col->popup_border);
        d.y0 += pad;
        d.x0 += gap * 0.5f;
        d.x1 -= gap * 0.5f;
        ui_set_clip(ui, d);
        ui_text(ui, UI_FONT_UI, d, note, col->text_dim, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    if (describe) {
        UiRect d = area;
        ui_fill(ui, ui_rect(rect.x0, d.y0, rect.x1, d.y0 + MAX(ucp_round(m->scale), 1.0f)), col->popup_border);
        d.y0 += pad;
        d.x0 += gap * 0.5f;
        d.x1 -= gap * 0.5f;
        ui_set_clip(ui, d);
        if (description_len) {
            UiRect line = ui_cut_top(&d, row_h);
            f32 baseline = ucp_round(line.y0 + (row_h + code->ascent - code->descent) * 0.5f);
            draw_text_at(&ui->layers[ui->layer], code, line.x0, line.x0, baseline,
                         str_make(c->result->description, description_len), col->text);
        }
        ui_text(ui, UI_FONT_UI, ui_cut_top(&d, row_h), str_make(origin, origin_len), col->text_dim, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    ui_set_layer(ui, previous_layer);
}

static void ucp_draw_signature(UiCompletion* c, Ui* ui, const UiEditorResult* r) {
    const CompletionSignature* sig = &c->result->signature;
    if (!sig->length) return;
    const UiColors* col = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiViewport* vp = ui->vp;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 pad = m->padding * 0.5f;
    f32 row_h = ucp_round(code->line_height + 4.0f * m->scale);
    char counter[32];
    int counter_len = sig->overloads > 1 ? snprintf(counter, sizeof(counter), "%u of %u", sig->overload + 1, sig->overloads) : 0;
    String count_text = str_make(counter, (u32)MAX(counter_len, 0));
    f32 count_w = counter_len > 0 ? ui_text_width(ui, UI_FONT_UI, count_text) + 2.0f * pad : 0.0f;
    String text = str_make(sig->text, sig->length);
    f32 w = ucp_round(MIN(draw_text_width(code, text) + count_w + 3.0f * pad, vp->width));
    f32 h = row_h + 2.0f * pad;
    f32 x = MAX(MIN(r->caret_x - 2.0f * pad, vp->width - w), 0.0f);
    // Above the caret's line (the list goes under it), else under the list's place.
    f32 y = r->caret_y - h - pad;
    if (y < 0.0f) y = r->caret_y + r->line_height + pad;
    UiRect rect = ui_snap(ui_rect(x, y, x + w, y + h));
    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    ui_reset_clip(ui);
    ui_register_hit(ui, ui_id(ui, STR("parameter info")), rect, 0);
    ui_fill(ui, rect, col->popup_border);
    ui_fill(ui, ui_shrink(rect, m->border), col->popup);
    UiRect inner = ui_shrink(rect, pad);
    ui_set_clip(ui, inner);
    if (counter_len > 0) ui_text(ui, UI_FONT_UI, ui_cut_left(&inner, count_w), count_text, col->text_dim, UI_ALIGN_LEFT);
    inner.x0 += pad;
    f32 baseline = ucp_round(inner.y0 + (ui_height(inner) + code->ascent - code->descent) * 0.5f);
    DrawList* dl = &ui->layers[ui->layer];
    u32 ps = MIN(sig->param_start, sig->length);
    u32 pe = MIN(MAX(sig->param_end, ps), sig->length);
    f32 pen = draw_text_at(dl, code, inner.x0, inner.x0, baseline, str_make(sig->text, ps), col->text);
    pen = draw_text_at(dl, code, inner.x0, pen, baseline, str_make(sig->text + ps, pe - ps), col->code[SYNTAX_KEYWORD]);
    if (pe > ps) {
        // Underlined as well, for themes where the colors are close.
        f32 under = baseline + MAX(ucp_round(m->scale), 1.0f);
        f32 x0 = inner.x0 + draw_text_width(code, str_make(sig->text, ps));
        ui_fill(ui, ui_rect(x0, under, pen, under + MAX(ucp_round(m->scale), 1.0f)), col->code[SYNTAX_KEYWORD]);
    }
    draw_text_at(dl, code, inner.x0, pen, baseline, str_make(sig->text + pe, sig->length - pe), col->text);
    ui_reset_clip(ui);
    ui_set_layer(ui, previous_layer);
}

// The quick actions menu under the caret's line: one row per action, or
// that there is nothing to do here.
static void ucp_draw_quick(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* r) {
    const UiColors* col = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiViewport* vp = ui->vp;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 pad = MAX(ucp_round(2.0f * m->scale), 1.0f);
    f32 gap = m->padding;
    f32 row_h = ucp_round(MAX(code->line_height, ui->font[UI_FONT_UI].line_height) + 4.0f * m->scale);
    u32 count = c->quick_count;
    u32 rows = MAX(count, 1u);
    String none = STR("No quick actions here");
    f32 widest = count ? 0.0f : ui_text_width(ui, UI_FONT_UI, none);
    for (u32 i = 0; i < count; ++i) {
        const UiQuickItem* item = &c->quick_items[i];
        f32 w = ui_text_width(ui, UI_FONT_UI, item->label) + (item->code.len ? draw_text_width(code, item->code) : 0.0f);
        widest = MAX(widest, w);
    }
    f32 w = ucp_round(MIN(widest + 2.0f * gap + 2.0f * pad, vp->width));
    f32 h = row_h * (f32)rows + 2.0f * pad;
    f32 x = MAX(MIN(r->caret_x - gap, vp->width - w), 0.0f);
    f32 y = r->caret_y + r->line_height;
    if (y + h > vp->height && r->caret_y - h >= 0.0f) y = r->caret_y - h;
    UiRect rect = ui_snap(ui_rect(x, y, x + w, y + h));
    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    ui_reset_clip(ui);
    UiId id = ui_id(ui, STR("quick actions"));
    ui_register_hit(ui, id, rect, 0);
    ui_fill(ui, rect, col->popup_border);
    ui_fill(ui, ui_shrink(rect, m->border), col->popup);
    UiRect inner = ui_shrink(rect, pad);
    u32 pressed = INVALID_INDEX;
    for (u32 i = 0; i < rows; ++i) {
        UiRect row = ui_rect(inner.x0, inner.y0 + row_h * (f32)i, inner.x1, inner.y0 + row_h * (f32)(i + 1));
        row.y1 = MIN(row.y1, inner.y1);
        UiResponse resp = ui_interact(ui, ui_part_id(id, 1 + i), row, 0);
        ui_set_clip(ui, row);
        UiRect text = ui_rect(row.x0 + gap, row.y0, row.x1 - gap, row.y1);
        if (!count) {
            ui_text(ui, UI_FONT_UI, text, none, col->text_dim, UI_ALIGN_LEFT);
            if (resp.pressed) pressed = 0;
            ui_reset_clip(ui);
            continue;
        }
        const UiQuickItem* item = &c->quick_items[i];
        if (resp.hovered) ui_fill(ui, row, col->popup_hover);
        else if (i == c->quick_selected) ui_fill(ui, row, col->selection);
        ui_text(ui, UI_FONT_UI, text, item->label, col->text, UI_ALIGN_LEFT);
        if (item->code.len) {
            f32 label_w = ui_text_width(ui, UI_FONT_UI, item->label);
            f32 baseline = ucp_round(row.y0 + (row_h + code->ascent - code->descent) * 0.5f);
            draw_text_at(&ui->layers[ui->layer], code, text.x0 + label_w, text.x0 + label_w, baseline, item->code,
                         col->code[SYNTAX_TYPE]);
        }
        ui_reset_clip(ui);
        if (resp.pressed) pressed = i;
    }
    ui_set_layer(ui, previous_layer);
    if (pressed != INVALID_INDEX) {
        ucp_run_quick(c, e, pressed);
        vp->needs_frame = 1;
    }
}

// Parameter info shows what the worker found for the newest request asking for it.
static void ucp_update_signature(UiCompletion* c) {
    const CompletionResult* r = c->result;
    if (!c->signature_wanted) {
        c->signature_open = 0;
        return;
    }
    if (!r || c->pending || r->seq < c->signature_seq) return; // not answered yet: what shows stays
    c->signature_open = r->signature_seq == c->signature_seq && r->signature.length > 0;
    if (!c->signature_open) {
        c->signature_wanted = 0;
        if (!ucp_wanted(c)) c->editor = 0;
    }
}

// The quick actions menu shows once the worker has said whether the caret
// is on a var and what it stands for.
static void ucp_update_quick(UiCompletion* c, EditorBuffer* e) {
    const CompletionResult* r = c->result;
    if (!c->quick_wanted || !r || c->pending || r->seq < c->quick_seq) return;
    c->quick_wanted = 0;
    ucp_open_quick(c, e, r->explicit_seq == c->quick_seq ? &r->explicit_type : 0);
}

// Asks for the chosen item's declaration when the choice changed (or a newer
// list replaced the answer).
static void ucp_update_description(UiCompletion* c) {
    const CompletionItem* chosen = c->open ? ucp_chosen(c) : 0;
    if (!chosen) return;
    const CompletionResult* r = c->result;
    b32 lost = c->describe_seq && r->seq > c->describe_seq && r->described != c->describe_seq;
    if (chosen->hash != c->described_hash || lost) {
        c->describe_seq = completion_worker_describe(c->worker, chosen);
        c->described_hash = chosen->hash;
    }
}

void ui_completion_frame(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* result) {
    if (c->editor && c->editor != e) ui_completion_close(c);
    if (!c->enabled || !c->worker) {
        ui_completion_close(c);
        return;
    }
    ui_completion_take(c);
    if (result->pressed) {
        ucp_close_quick(c);
        ucp_close_list(c);
        if (c->signature_wanted) {
            c->editor = e;
            c->pending = 1;
        }
    }
    if (c->editor != e) return;
    // The text or caret changed elsewhere (menus, undo from another view):
    // the list closes, parameter info follows the caret.
    u32 head = ucp_head(e);
    if (!c->pending && (e->version != c->text_version || head != c->caret)) {
        ucp_close_quick(c);
        if (c->list_wanted) ucp_close_list(c);
        if (c->signature_wanted) {
            c->editor = e;
            c->pending = 1;
        }
    }
    if (c->editor != e) return;
    if (c->pending) ucp_post(c, e);
    u32 version = e->version;
    ucp_update_list(c, e);
    if (e->version != version) ui->vp->needs_frame = 1; // Complete Word inserted
    ucp_update_signature(c);
    ucp_update_quick(c, e);
    ucp_update_description(c);
    if (c->editor != e || !result->caret_visible) return;
    if (c->quick_open) {
        u32 before = e->version;
        ucp_draw_quick(c, ui, e, result);
        if (e->version != before) {
            // Written: the caret moved with it.
            c->text_version = e->version;
            c->caret = ucp_head(e);
        }
        if (c->editor != e) return;
    }
    if (c->signature_open) ucp_draw_signature(c, ui, result);
    if (c->open) ucp_draw_list(c, ui, result);
    if (c->commit_pending) {
        c->commit_pending = 0;
        ucp_commit(c, e);
        ui->vp->needs_frame = 1;
    }
}
