// ui_chrome.cpp - title bar, status bar and modal message boxes.
#include "ui/ui.h"

#include <math.h>

#include "render/render_cpu.h"

// ---------------------------------------------------------------------------
// Title bar.

u32 ui_title_bar(Ui* ui, UiRect r, String title, const UiMenu* menus, u32 menu_count, u32* command) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    if (command) *command = 0;
    ui_fill(ui, r, c->title_bar);
    // The background moves the window; everything drawn on top of it wins.
    ui_register_hit(ui, ui_id(ui, STR("##caption")), r, UI_HIT_CAPTION);

    UiRect rest = r;
    UiRect close = ui_cut_right(&rest, m->caption_button_width);
    UiRect maximize = ui_cut_right(&rest, m->caption_button_width);
    UiRect minimize = ui_cut_right(&rest, m->caption_button_width);

    UiRect mark_cell = ui_cut_left(&rest, m->title_height);
    f32 mark = floorf(UI_MARK_SIZE * m->scale + 0.5f);
    f32 mark_x = floorf(mark_cell.x0 + (ui_width(mark_cell) - mark) * 0.5f);
    f32 mark_y = floorf(mark_cell.y0 + (ui_height(mark_cell) - mark) * 0.5f);
    ui_draw_mark(&ui->layers[ui->layer], &ui->font[UI_FONT_UI], mark_x, mark_y, mark, c->accent, c->accent_text);

    f32 menu_width = 0.0f;
    u32 chosen = ui_menu_bar(ui, rest, menus, menu_count, &menu_width);
    if (command) *command = chosen;
    ui_cut_left(&rest, menu_width + m->padding);

    // The title is centered on the whole bar when it fits, otherwise it
    // follows the menus and is clipped.
    u32 title_color = vp->active ? c->title_text : c->title_text_inactive;
    f32 title_w = ui_text_width(ui, UI_FONT_UI, title);
    f32 centered = floorf(r.x0 + (ui_width(r) - title_w) * 0.5f);
    UiRect title_rect = rest;
    if (centered >= rest.x0 && centered + title_w <= rest.x1) title_rect.x0 = centered;
    if (ui_width(rest) > 0.0f) {
        ui_set_clip(ui, rest);
        ui_text(ui, UI_FONT_UI, title_rect, title, title_color, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
    }

    u32 action = UI_CHROME_NONE;
    struct Button {
        UiRect rect;
        u32 icon;
        u8 flag;
        u32 action;
        const char* name;
    };
    const Button buttons[3] = {
        { minimize, UI_ICON_MINIMIZE, UI_HIT_MINIMIZE, UI_CHROME_MINIMIZE, "##minimize" },
        { maximize, vp->maximized ? (u32)UI_ICON_RESTORE : (u32)UI_ICON_MAXIMIZE, UI_HIT_MAXIMIZE,
          vp->maximized ? (u32)UI_CHROME_RESTORE : (u32)UI_CHROME_MAXIMIZE, "##maximize" },
        { close, UI_ICON_CLOSE, UI_HIT_CLOSE, UI_CHROME_CLOSE, "##close" },
    };
    for (u32 i = 0; i < 3; ++i) {
        const Button* b = &buttons[i];
        if (ui_width(b->rect) <= 0.0f) continue;
        UiResponse resp = ui_interact(ui, ui_id(ui, str_cstr(b->name)), b->rect, b->flag);
        b32 is_close = b->action == UI_CHROME_CLOSE;
        u32 icon_color = title_color;
        if (resp.held || resp.hovered) {
            u32 fill = is_close ? c->close_hover : resp.held ? c->pressed : c->hover;
            if (is_close && resp.held) fill = DRAW_RGB(241, 112, 122);
            ui_fill(ui, b->rect, fill);
            if (is_close || resp.held) icon_color = DRAW_RGB(255, 255, 255);
        }
        ui_icon(ui, b->rect, b->icon, icon_color);
        if (resp.clicked) action = b->action;
    }
    return action;
}

void ui_draw_mark(DrawList* list, const DrawFont* font, f32 x, f32 y, f32 size, u32 fill, u32 text) {
    draw_rect(list, x, y, x + size, y + size, fill);
    if (!font->font) return;
    // Centered like ui_text.
    String initial = STR("J");
    f32 text_x = floorf(x + (size - draw_text_width(font, initial)) * 0.5f + 0.5f);
    f32 baseline = floorf(y + (size + font->ascent - font->descent) * 0.5f + 0.5f);
    draw_text(list, font, text_x, baseline, initial, text);
}

b32 ui_render_mark(const Font* font, u32 size, u32 fill, u32 text, u32* pixels, Arena* arena) {
    if (size == 0 || size > 1024) return 0;
    ArenaMark mark = arena_mark(arena);
    // Room for the initial (well under an em square) beside the solid corner.
    u32 atlas_size = MAX(64u, size + size / 2);
    GlyphAtlas atlas;
    DrawList list;
    b32 ok = glyph_atlas_init(&atlas, arena, atlas_size, atlas_size, 4) && draw_list_init(&list, arena, 8, 2);
    if (ok) {
        // The title bar's proportions: 12 pixel text in a 16 pixel square.
        f32 scale = (f32)size / UI_MARK_SIZE;
        DrawFont draw_font;
        draw_font_init(&draw_font, font, 0, 12.0f * scale);
        glyph_atlas_begin_frame(&atlas);
        draw_begin(&list, &atlas, arena, size, size);
        ui_draw_mark(&list, &draw_font, 0.0f, 0.0f, (f32)size, fill, text);
        ok = !list.overflowed && atlas.stats.failures == 0;
        render_cpu(&list, &atlas, pixels, size, size, fill);
    }
    arena_restore(mark);
    return ok;
}

void ui_status_bar(Ui* ui, UiRect r, String left, String right) {
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    ui_fill(ui, r, c->status_bar);
    UiRect inner = ui_rect(r.x0 + m->padding, r.y0, r.x1 - m->padding, r.y1);
    f32 right_w = ui_text_width(ui, UI_FONT_UI, right);
    UiRect left_rect = inner;
    left_rect.x1 = MAX(inner.x0, inner.x1 - right_w - 2.0f * m->padding);
    ui_set_clip(ui, left_rect);
    ui_text(ui, UI_FONT_UI, left_rect, left, c->status_text, UI_ALIGN_LEFT);
    ui_reset_clip(ui);
    ui_text(ui, UI_FONT_UI, inner, right, c->status_text, UI_ALIGN_RIGHT);
}

// ---------------------------------------------------------------------------
// Message boxes.

#define UI_MESSAGE_MAX_LINES 32

// Splits `text` into lines of at most `width` pixels, breaking at spaces
// (a single word wider than the line gets a line of its own) and at line
// breaks.
static u32 ui_wrap(Ui* ui, String text, f32 width, String* lines, u32 capacity) {
    u32 count = 0;
    u32 start = 0;
    for (;;) {
        u32 paragraph_end = start;
        while (paragraph_end < text.len && text.data[paragraph_end] != '\n') ++paragraph_end;
        u32 line_start = start;
        for (;;) {
            if (count >= capacity) return count;
            u32 best = INVALID_INDEX;
            for (u32 i = line_start; i <= paragraph_end; ++i) {
                if (i != paragraph_end && text.data[i] != ' ') continue;
                f32 w = ui_text_width(ui, UI_FONT_UI, str_make(text.data + line_start, i - line_start));
                if (w <= width || best == INVALID_INDEX) best = i;
                if (w > width) break;
            }
            lines[count++] = str_make(text.data + line_start, best - line_start);
            if (best >= paragraph_end) break;
            line_start = best + 1;
        }
        if (paragraph_end >= text.len) return count;
        start = paragraph_end + 1;
    }
}

u32 ui_message_box(Ui* ui, UiId id, String title, String message, const String* buttons, u32 button_count,
                   u32 default_button) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    if (button_count == 0) return 0;
    b32 shown = vp->modal != id;
    if (shown) {
        // A new dialog closes menus.
        ui_close_popups(ui);
        vp->menu_bar_focus = -1;
        vp->needs_frame = 1;
    }
    vp->modal = id;
    vp->modal_seen = 1;
    b32 created = 0;
    UiState* state = ui_state(ui, id, &created);
    // Every time the dialog is shown it starts on its default button.
    if (state && (created || shown)) state->i[0] = (s32)MIN(default_button, button_count - 1);
    s32 focused = state ? state->i[0] : (s32)default_button;

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_OVERLAY);
    ui_reset_clip(ui);
    ui_push_id(ui, id);
    UiRect screen = ui_rect(0.0f, 0.0f, vp->width, vp->height);
    ui_fill(ui, screen, c->backdrop);
    ui_register_hit(ui, ui_id(ui, STR("##backdrop")), screen, UI_HIT_BLOCK);

    f32 width = MIN(floorf(440.0f * m->scale), vp->width - 2.0f * m->padding);
    f32 text_width = width - 4.0f * m->padding;
    String lines[UI_MESSAGE_MAX_LINES];
    u32 line_count = ui_wrap(ui, message, text_width, lines, UI_MESSAGE_MAX_LINES);
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height);
    f32 height = m->title_height + 2.0f * m->padding + (f32)line_count * line_h + 2.0f * m->padding +
                 m->button_height + 2.0f * m->padding;
    f32 x = floorf((vp->width - width) * 0.5f);
    f32 y = floorf(MAX(0.0f, (vp->height - height) * 0.5f));
    UiRect box = ui_rect(x, y, x + width, y + height);
    ui_register_hit(ui, ui_id(ui, STR("##dialog")), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->panel);
    UiRect title_rect = ui_cut_top(&inner, m->title_height);
    ui_fill(ui, title_rect, c->title_bar);
    ui_text(ui, UI_FONT_UI, ui_shrink(title_rect, m->padding), title, c->title_text, UI_ALIGN_LEFT);

    UiRect body = ui_shrink(inner, 2.0f * m->padding);
    f32 line_y = body.y0;
    for (u32 i = 0; i < line_count; ++i) {
        ui_text(ui, UI_FONT_UI, ui_rect(body.x0, line_y, body.x1, line_y + line_h), lines[i], c->text, UI_ALIGN_LEFT);
        line_y += line_h;
    }

    // Buttons, right aligned in the given order.
    UiRect row = ui_cut_bottom(&body, m->button_height);
    f32 min_w = floorf(88.0f * m->scale);
    u32 result = 0;
    f32 bx = row.x1;
    for (u32 i = button_count; i-- > 0;) {
        f32 w = MAX(min_w, ui_text_width(ui, UI_FONT_UI, buttons[i]) + 2.0f * m->padding);
        UiRect b = ui_rect(bx - w, row.y0, bx, row.y1);
        bx -= w + m->padding;
        UiResponse resp = ui_interact(ui, ui_id_int(ui, i), b, 0);
        b32 is_focused = focused == (s32)i;
        u32 fill = resp.held ? c->pressed : resp.hovered ? c->hover : c->button;
        ui_fill(ui, b, is_focused ? c->focus : c->button_border);
        ui_fill(ui, ui_shrink(b, is_focused ? 2.0f * m->border : m->border), fill);
        ui_text(ui, UI_FONT_UI, b, buttons[i], resp.held ? c->accent_text : c->text, UI_ALIGN_CENTER);
        if (resp.clicked) result = i + 1;
    }

    ui->in_modal = 1;
    u8 mods = 0;
    if (ui_key(ui, UI_KEY_ENTER, 0) || ui_key(ui, UI_KEY_SPACE, 0)) result = (u32)focused + 1;
    else if (ui_key(ui, UI_KEY_ESCAPE, 0)) result = button_count;
    else if (ui_key(ui, UI_KEY_RIGHT, 0)) focused = (focused + 1) % (s32)button_count;
    else if (ui_key(ui, UI_KEY_LEFT, 0)) focused = (focused + (s32)button_count - 1) % (s32)button_count;
    else if (ui_key_any(ui, UI_KEY_TAB, &mods)) {
        s32 step = (mods & UI_MOD_SHIFT) ? (s32)button_count - 1 : 1;
        focused = (focused + step) % (s32)button_count;
    }
    // Every other key is swallowed while the dialog is open.
    UiInput* input = &vp->input;
    for (u32 k = 0; k < input->key_count; ++k) input->keys[k].consumed = 1;
    input->text_count = 0;
    ui->in_modal = 0;
    if (state && state->i[0] != focused) {
        state->i[0] = focused;
        vp->needs_frame = 1;
    }

    ui_pop_id(ui);
    ui_set_layer(ui, previous_layer);
    if (result) {
        vp->modal = 0;
        vp->modal_seen = 0;
        vp->needs_frame = 1;
        // Forget the focused button so the next dialog starts at its default.
        if (state) state->i[0] = (s32)default_button;
    }
    return result;
}
