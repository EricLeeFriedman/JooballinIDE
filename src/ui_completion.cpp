// ui_completion.cpp - the completion list and parameter info (see ui_completion.h).
#include "ui_completion.h"
#include "syntax.h"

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

static CompletionSource ucp_source(UiCompletion* c, EditorBuffer* e) {
    String text = editor_text(e);
    CompletionSource src;
    src.text = text.data;
    src.length = text.len;
    src.caret = ucp_head(e);
    src.language = c->language;
    src.file = c->file;
    src.file_text = c->file_text;
    src.user = c->user;
    return src;
}

void ui_completion_init(UiCompletion* c) {
    memset(c, 0, sizeof(*c));
    c->file = INVALID_INDEX;
}

static void ucp_close_list(UiCompletion* c) {
    c->open = 0;
    c->pending = 0;
    c->narrow = 0;
    c->explicit_open = 0;
    c->complete_word = 0;
    c->navigated = 0;
    c->commit_pending = 0;
    c->scroll = 0.0f;
    if (!c->signature_open && !c->signature_pending) c->editor = 0;
}

void ui_completion_close(UiCompletion* c) {
    c->signature_open = 0;
    c->signature_pending = 0;
    ucp_close_list(c);
    c->editor = 0;
}

static void ucp_select(UiCompletion* c, u32 row) {
    CompletionSession* s = &c->session;
    if (!s->count) {
        c->selected = 0;
        return;
    }
    c->selected = MIN(row, s->count - 1);
    c->selected_hash = completion_item(s, c->selected)->hash;
    c->reveal = 1;
}

// After the items changed: the best item, or the one chosen before.
static void ucp_keep_selection(UiCompletion* c) {
    CompletionSession* s = &c->session;
    if (c->navigated) {
        for (u32 i = 0; i < s->count; ++i) {
            if (completion_item(s, i)->hash == c->selected_hash) {
                c->selected = i;
                return;
            }
        }
    }
    c->navigated = 0;
    ucp_select(c, 0);
}

static void ucp_commit(UiCompletion* c, EditorBuffer* e);

// Completes again at the caret; opens, filters or closes the list.
static void ucp_refresh(UiCompletion* c, EditorBuffer* e) {
    c->pending = 0;
    if (!c->enabled || !ucp_single_caret(e)) {
        ucp_close_list(c);
        return;
    }
    CompletionSource src = ucp_source(c, e);
    b32 ok = c->narrow ? completion_refine(&c->session, c->index, &src) : completion_begin(&c->session, c->index, &src);
    c->narrow = 0;
    completion_step(&c->session, UI_COMPLETION_BUDGET);
    c->caret = src.caret;
    c->text_version = e->version;
    CompletionSession* s = &c->session;
    b32 keep = ok;
    if (keep && !c->explicit_open) {
        // Opened by typing: a word, or a member access whose type is known.
        keep = s->access != COMPLETION_ACCESS_NONE ? (s->resolved || s->prefix_len > 0) : s->prefix_len > 0;
    }
    if (keep && !s->count && s->scan_done) keep = 0;
    if (!keep) {
        ucp_close_list(c);
        return;
    }
    if (c->complete_word && s->scan_done && s->count == 1 && s->prefix_len) {
        ucp_select(c, 0);
        ucp_commit(c, e);
        return;
    }
    c->complete_word = 0;
    c->open = 1;
    c->editor = e;
    ucp_keep_selection(c);
}

// Replaces the word being typed with the chosen item.
static void ucp_commit(UiCompletion* c, EditorBuffer* e) {
    if (c->pending) ucp_refresh(c, e);
    const CompletionItem* item = c->open || c->complete_word ? completion_item(&c->session, c->selected) : 0;
    u32 start = c->session.context.word_start;
    u32 head = ucp_head(e);
    if (item && ucp_single_caret(e) && head == c->caret && start <= head) {
        editor_set_caret(e, head, start);
        editor_insert(e, str_make(item->name, item->name_len));
    }
    ucp_close_list(c);
}

static void ucp_signature_refresh(UiCompletion* c, EditorBuffer* e) {
    c->signature_pending = 0;
    if (!c->enabled || !ucp_single_caret(e)) {
        c->signature_open = 0;
        return;
    }
    CompletionSource src = ucp_source(c, e);
    u32 paren = c->signature.call_paren;
    u32 overload = c->signature.overload;
    b32 was_open = c->signature_open;
    c->signature_open = completion_signature(c->index, &src, &c->scratch, &c->signature);
    // The same call keeps the overload chosen for it.
    if (c->signature_open && was_open && c->signature.call_paren == paren && overload < c->signature.overloads &&
        overload != c->signature.overload) {
        completion_signature_select(c->index, &src, &c->signature, (s32)overload - (s32)c->signature.overload);
    }
    c->signature_caret = src.caret;
    c->signature_version = e->version;
    if (c->signature_open) c->editor = e;
    else if (!c->open) c->editor = 0;
}

static void ucp_start(UiCompletion* c, EditorBuffer* e, b32 explicit_open) {
    c->editor = e;
    c->pending = 1;
    c->narrow = 0;
    c->navigated = 0;
    c->explicit_open = explicit_open;
}

void ui_completion_list_members(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled) return;
    ucp_start(c, e, 1);
}

void ui_completion_complete_word(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled) return;
    ucp_start(c, e, 1);
    c->complete_word = 1;
}

void ui_completion_parameter_info(UiCompletion* c, EditorBuffer* e) {
    if (!c->enabled) return;
    c->signature_pending = 1;
    c->signature_open = 0;
    c->editor = e;
}

// ---------------------------------------------------------------------------
// Hooks

static b32 ucp_key(void* user, Ui* ui, EditorBuffer* e, const UiKeyEvent* k) {
    (void)ui;
    UiCompletion* c = (UiCompletion*)user;
    if (!c->enabled) return 0;
    u8 mods = k->modifiers;
    if (k->key == UI_KEY_SPACE && mods == UI_MOD_CTRL) {
        ui_completion_complete_word(c, e);
        ucp_refresh(c, e);
        return 1;
    }
    if (k->key == UI_KEY_SPACE && mods == (UI_MOD_CTRL | UI_MOD_SHIFT)) {
        ui_completion_parameter_info(c, e);
        ucp_signature_refresh(c, e);
        return 1;
    }
    if (k->key == 'J' && mods == UI_MOD_CTRL) {
        ui_completion_list_members(c, e);
        ucp_refresh(c, e);
        return 1;
    }
    if (c->editor != e) return 0;
    if ((c->open || c->pending) && mods == 0) {
        b32 uses = k->key == UI_KEY_UP || k->key == UI_KEY_DOWN || k->key == UI_KEY_PAGE_UP ||
                   k->key == UI_KEY_PAGE_DOWN || k->key == UI_KEY_ENTER || k->key == UI_KEY_TAB ||
                   k->key == UI_KEY_ESCAPE;
        if (uses && c->pending) ucp_refresh(c, e);
    }
    if (c->open) {
        CompletionSession* s = &c->session;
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
            const CompletionItem* item = completion_item(s, c->selected);
            // A word typed out in full: the key does its usual work.
            if (!item || (item->name_len == s->prefix_len && memcmp(item->name, s->prefix, s->prefix_len) == 0)) {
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
    if (c->signature_open && mods == 0) {
        if ((k->key == UI_KEY_UP || k->key == UI_KEY_DOWN) && c->signature.overloads > 1) {
            CompletionSource src = ucp_source(c, e);
            completion_signature_select(c->index, &src, &c->signature, k->key == UI_KEY_UP ? -1 : 1);
            return 1;
        }
        if (k->key == UI_KEY_ESCAPE) {
            c->signature_open = 0;
            if (!c->open) c->editor = 0;
            return 1;
        }
    }
    return 0;
}

static void ucp_after(void* user, Ui* ui, EditorBuffer* e, u16 key, u32 codepoint) {
    (void)ui;
    UiCompletion* c = (UiCompletion*)user;
    if (!c->enabled) return;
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
            if (here && (c->open || c->pending)) {
                c->narrow = c->open || c->narrow;
                c->pending = 1;
            } else if (!ucp_ident_char(before)) {
                ucp_start(c, e, 0);
            }
        } else if (typed == '.' || (typed == '>' && before == '-') || (typed == ':' && before == ':')) {
            ucp_start(c, e, 0);
        } else if (here || c->open) {
            ucp_close_list(c);
        }
        if (typed == '(') {
            c->signature_pending = 1;
            c->editor = e;
        } else if (c->signature_open && c->editor == e) {
            c->signature_pending = 1;
        }
        return;
    }
    if (!here) return;
    if ((key == UI_KEY_BACKSPACE || key == UI_KEY_DELETE) && (c->open || c->pending)) {
        c->narrow = c->open || c->narrow;
        c->pending = 1;
    } else {
        ucp_close_list(c);
        c->editor = c->signature_open ? e : 0;
    }
    if (c->signature_open) c->signature_pending = 1;
}

void ui_completion_attach(UiCompletion* c, UiEditorView* view) {
    view->hooks.user = c;
    view->hooks.key = ucp_key;
    view->hooks.after = ucp_after;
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

// The chosen item's declaration and where it comes from.
static void ucp_describe(UiCompletion* c, EditorBuffer* e, const CompletionItem* item) {
    u32 key = item->hash ^ ((u32)item->kind << 24) ^ item->line;
    if (c->described_hash == key && c->described_version == c->session.version) return;
    c->described_hash = key;
    c->described_version = c->session.version;
    CompletionSource src = ucp_source(c, e);
    c->description_len = completion_declaration(&c->session, item, &src, c->description, sizeof(c->description));
    const char* kind = completion_kind_name(item->kind);
    u32 n = ucp_append(c->origin, 0, sizeof(c->origin), kind, (u32)strlen(kind));
    SearchIndex* x = c->session.index;
    String file = x && item->file != INVALID_INDEX ? search_file_name(x, item->file) : str_make("", 0);
    b32 member = item->detail_len && (item->detail_len != file.len || memcmp(item->detail, file.data, file.len) != 0);
    if (member && item->kind != COMPLETION_KIND_KEYWORD) {
        b32 typed = item->kind == COMPLETION_KIND_LOCAL || item->kind == COMPLETION_KIND_PARAMETER;
        n = ucp_append(c->origin, n, sizeof(c->origin), typed ? " of type " : " in ", typed ? 9 : 4);
        n = ucp_append(c->origin, n, sizeof(c->origin), item->detail, item->detail_len);
    }
    char where[64];
    int w = 0;
    if (file.len && item->line) {
        n = ucp_append(c->origin, n, sizeof(c->origin), " \xC2\xB7 ", 4);
        n = ucp_append(c->origin, n, sizeof(c->origin), file.data, file.len);
        w = snprintf(where, sizeof(where), ":%u", item->line);
    } else if (item->decl != INVALID_INDEX && item->line) {
        w = snprintf(where, sizeof(where), " \xC2\xB7 line %u", item->line);
    }
    if (w > 0) n = ucp_append(c->origin, n, sizeof(c->origin), where, (u32)w);
    c->origin_len = n;
}

static f32 ucp_round(f32 v) {
    return floorf(v + 0.5f);
}

static void ucp_draw_list(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* r) {
    CompletionSession* s = &c->session;
    if (!s->count) return;
    const UiColors* col = &ui->colors;
    const UiMetrics* m = &ui->m;
    UiViewport* vp = ui->vp;
    const DrawFont* code = &ui->font[UI_FONT_CODE];
    f32 row_h = ucp_round(MAX(code->line_height, ui->font[UI_FONT_UI].line_height) + 4.0f * m->scale);
    f32 pad = MAX(ucp_round(2.0f * m->scale), 1.0f);
    f32 icon_w = row_h;
    f32 gap = m->padding;
    u32 count = s->count;
    u32 visible = MIN(count, (u32)UI_COMPLETION_ROWS);
    b32 scrolls = count > visible;
    // As wide as the names shown first (and their details), within limits.
    f32 name_w = 0.0f, detail_w = 0.0f;
    for (u32 i = 0; i < MIN(count, 64u); ++i) {
        const CompletionItem* it = completion_item(s, i);
        name_w = MAX(name_w, draw_text_width(code, str_make(it->name, it->name_len)));
        detail_w = MAX(detail_w, ui_text_width(ui, UI_FONT_UI, str_make(it->detail, it->detail_len)));
    }
    detail_w = MIN(detail_w, 220.0f * m->scale);
    f32 w = icon_w + name_w + detail_w + 3.0f * gap + 2.0f * pad + (scrolls ? m->scrollbar_width : 0.0f);
    w = ucp_round(MIN(MAX(w, 260.0f * m->scale), MIN(680.0f * m->scale, vp->width)));
    const CompletionItem* chosen = completion_item(s, c->selected);
    if (chosen) ucp_describe(c, e, chosen);
    b32 describe = chosen && (c->description_len || c->origin_len);
    f32 describe_h = describe ? row_h * (c->description_len ? 2.0f : 1.0f) + pad : 0.0f;
    f32 list_h = (f32)visible * row_h;
    f32 h = list_h + 2.0f * pad + describe_h;
    // Under the caret's line with the names under the word, else above it.
    String word = str_make(s->prefix, s->prefix_len);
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
        const CompletionItem* it = completion_item(s, row);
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
        if (s->prefix_len && s->prefix_len <= it->name_len) {
            for (u32 i = 0; i + s->prefix_len <= it->name_len && match == INVALID_INDEX; ++i) {
                u32 k = 0;
                while (k < s->prefix_len && char_lower(it->name[i + k]) == s->lower[k]) ++k;
                if (k == s->prefix_len) match = i;
            }
        }
        DrawList* dl = &ui->layers[ui->layer];
        f32 pen = name.x0;
        if (match != INVALID_INDEX) {
            pen = draw_text_at(dl, code, name.x0, pen, baseline, str_make(it->name, match), col->text);
            pen = draw_text_at(dl, code, name.x0, pen, baseline, str_make(it->name + match, s->prefix_len),
                               col->code[SYNTAX_KEYWORD]);
            u32 rest = match + s->prefix_len;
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
    if (describe) {
        UiRect d = area;
        ui_fill(ui, ui_rect(rect.x0, d.y0, rect.x1, d.y0 + MAX(ucp_round(m->scale), 1.0f)), col->popup_border);
        d.y0 += pad;
        d.x0 += gap * 0.5f;
        d.x1 -= gap * 0.5f;
        ui_set_clip(ui, d);
        if (c->description_len) {
            UiRect line = ui_cut_top(&d, row_h);
            f32 baseline = ucp_round(line.y0 + (row_h + code->ascent - code->descent) * 0.5f);
            draw_text_at(&ui->layers[ui->layer], code, line.x0, line.x0, baseline,
                         str_make(c->description, c->description_len), col->text);
        }
        ui_text(ui, UI_FONT_UI, ui_cut_top(&d, row_h), str_make(c->origin, c->origin_len), col->text_dim, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }
    ui_set_layer(ui, previous_layer);
}

static void ucp_draw_signature(UiCompletion* c, Ui* ui, const UiEditorResult* r) {
    const CompletionSignature* sig = &c->signature;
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

void ui_completion_frame(UiCompletion* c, Ui* ui, EditorBuffer* e, const UiEditorResult* result) {
    // The solution is reloading: its index is no longer read.
    if (c->session.index && c->session.index != c->index) {
        c->session.index = 0;
        c->session.scan_done = 1;
    }
    if (c->editor && c->editor != e) ui_completion_close(c);
    if (!c->enabled) {
        ui_completion_close(c);
        return;
    }
    if (result->pressed) {
        ucp_close_list(c);
        if (c->signature_open) {
            c->editor = e;
            c->signature_pending = 1;
        }
    }
    if (c->editor != e) return;
    // The text or caret changed elsewhere (menus, undo from another view).
    u32 head = ucp_head(e);
    if (c->open && !c->pending && (e->version != c->text_version || head != c->caret)) ucp_close_list(c);
    if (c->pending) ucp_refresh(c, e);
    if (c->open && !c->session.scan_done) {
        u32 version = c->session.version;
        completion_step(&c->session, UI_COMPLETION_BUDGET);
        if (c->session.version != version) ucp_keep_selection(c);
        if (!c->session.scan_done) ui->vp->needs_frame = 1;
        else if (!c->session.count) ucp_close_list(c);
    }
    if (c->signature_pending ||
        (c->signature_open && (e->version != c->signature_version || head != c->signature_caret))) {
        ucp_signature_refresh(c, e);
    }
    if (c->editor != e || !result->caret_visible) return;
    if (c->signature_open) ucp_draw_signature(c, ui, result);
    if (c->open) ucp_draw_list(c, ui, e, result);
    if (c->commit_pending) {
        c->commit_pending = 0;
        ucp_commit(c, e);
        ui->vp->needs_frame = 1;
    }
}
