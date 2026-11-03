// ui_update.cpp - the Sign In to GitHub for Updates dialog.
#include "ui/ui_update.h"

#include <math.h>
#include <stdio.h>

void ui_update_dialog_clear_token(UiUpdateDialog* d) {
    memset(d->token_text, 0, sizeof(d->token_text));
    ui_text_field_init(&d->token, d->token_text, sizeof(d->token_text));
}

void ui_update_dialog_open(UiUpdateDialog* d) {
    d->open = 1;
    ui_update_dialog_clear_token(d);
}

void ui_update_dialog_close(Ui* ui, UiUpdateDialog* d) {
    d->open = 0;
    ui_update_dialog_clear_token(d);
    ui_set_focus(ui, d->return_focus);
    if (ui->vp) {
        ui->vp->modal = 0;
        ui->vp->modal_seen = 0;
        ui->vp->needs_frame = 1;
    }
}

// A push button; the focused one gets a thicker border. A disabled one is
// dimmed and never clicked.
static b32 ui_update_button(Ui* ui, UiId id, UiRect r, String label, b32 focused, b32 enabled) {
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    UiResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (enabled) resp = ui_interact(ui, id, r, 0);
    u32 fill = resp.held ? c->pressed : resp.hovered ? c->hover : c->button;
    ui_fill(ui, r, focused && enabled ? c->focus : c->button_border);
    ui_fill(ui, ui_shrink(r, focused && enabled ? 2.0f * m->border : m->border), fill);
    u32 color = !enabled ? c->text_disabled : resp.held ? c->accent_text : c->text;
    ui_text(ui, UI_FONT_UI, r, label, color, UI_ALIGN_CENTER);
    return resp.clicked;
}

static f32 ui_update_button_width(Ui* ui, String label) {
    return MAX(floorf(88.0f * ui->m.scale), ui_text_width(ui, UI_FONT_UI, label) + 2.0f * ui->m.padding);
}

static const String g_ui_update_labels[UI_UPDATE_CONTROL_COUNT] = {
    STR("Sign In with Browser"), STR("Copy Code"), STR("Open Page"), STR(""), STR("Use Token"), STR("Sign Out"),
    STR("Close"),
};

static const u32 g_ui_update_actions[UI_UPDATE_CONTROL_COUNT] = {
    UI_UPDATE_BROWSER, UI_UPDATE_COPY_CODE, UI_UPDATE_OPEN_PAGE, UI_UPDATE_NONE, UI_UPDATE_USE_TOKEN,
    UI_UPDATE_SIGN_OUT, UI_UPDATE_CLOSE,
};

u32 ui_update_dialog(Ui* ui, UiId id, UiUpdateDialog* d, const UiUpdateText* text) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    UiId ids[UI_UPDATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_UPDATE_CONTROL_COUNT; ++i) ids[i] = ui_part_id(id, i + 1);
    b32 has_code = text->code.len != 0;
    b32 shown[UI_UPDATE_CONTROL_COUNT];
    b32 enabled[UI_UPDATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_UPDATE_CONTROL_COUNT; ++i) shown[i] = enabled[i] = 1;
    shown[UI_UPDATE_CONTROL_BROWSER] = text->browser;
    shown[UI_UPDATE_CONTROL_COPY] = shown[UI_UPDATE_CONTROL_OPEN] = has_code;
    shown[UI_UPDATE_CONTROL_SIGN_OUT] = text->signed_in;
    enabled[UI_UPDATE_CONTROL_BROWSER] = !text->busy;
    enabled[UI_UPDATE_CONTROL_USE] = !text->busy && d->token.length != 0;
    b32 usable[UI_UPDATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_UPDATE_CONTROL_COUNT; ++i) usable[i] = shown[i] && enabled[i];

    if (vp->modal != id) {
        // Shown now: menus close and the token field takes the keys.
        ui_close_popups(ui);
        vp->menu_bar_focus = -1;
        d->return_focus = ui->focus;
        ui_set_focus(ui, ids[UI_UPDATE_CONTROL_TOKEN]);
        vp->needs_frame = 1;
    }
    vp->modal = id;
    vp->modal_seen = 1;
    s32 focus = -1;
    for (u32 i = 0; i < UI_UPDATE_CONTROL_COUNT; ++i) {
        if (ui_has_focus(ui, ids[i]) && (usable[i] || i == UI_UPDATE_CONTROL_USE)) focus = (s32)i;
    }
    if (focus < 0) {
        focus = UI_UPDATE_CONTROL_TOKEN;
        ui_set_focus(ui, ids[UI_UPDATE_CONTROL_TOKEN]);
    }

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_OVERLAY);
    ui_reset_clip(ui);
    ui->in_modal = 1;
    UiRect screen = ui_rect(0.0f, 0.0f, vp->width, vp->height);
    ui_fill(ui, screen, c->backdrop);
    ui_register_hit(ui, ui_part_id(id, 100), screen, UI_HIT_BLOCK);

    f32 gap = m->padding;
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height);
    f32 code_h = ceilf(ui->font[UI_FONT_CODE].line_height * 1.5f);
    f32 width = MIN(floorf(600.0f * m->scale), vp->width - 2.0f * gap);
    f32 height = m->title_height + 4.0f * gap + 3.0f * line_h + gap;            // title, introduction, status
    if (text->browser) height += m->button_height + gap;                         // Sign In with Browser
    if (has_code) height += code_h + gap;                                        // the code and its buttons
    height += line_h + m->button_height + gap;                                   // the token
    height += 2.0f * line_h + gap + m->button_height + 2.0f * gap;               // the message, the buttons
    f32 x = floorf((vp->width - width) * 0.5f);
    f32 y = floorf(MAX(0.0f, (vp->height - height) * 0.5f));
    UiRect box = ui_rect(x, y, x + width, y + height);
    ui_register_hit(ui, ui_part_id(id, 101), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->panel);
    UiRect title_rect = ui_cut_top(&inner, m->title_height);
    ui_fill(ui, title_rect, c->title_bar);
    ui_text(ui, UI_FONT_UI, ui_shrink(title_rect, gap), STR("Sign In to GitHub for Updates"), c->title_text,
            UI_ALIGN_LEFT);
    UiRect body = ui_shrink(inner, 2.0f * gap);
    u32 action = UI_UPDATE_NONE;
    b32 changed = 0;

    // What signing in is for, and who is signed in.
    ui_set_clip(ui, body);
    char intro[UPDATE_NAME_CAPACITY + 96];
    int n = snprintf(intro, sizeof(intro), "Updates come from the releases of %.*s, a private repository.",
                     (int)MIN(text->repository.len, 200u), text->repository.data);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h), str_make(intro, (u32)MIN(MAX(n, 0), (int)sizeof(intro) - 1)),
            c->text_dim, UI_ALIGN_LEFT);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h), STR("Sign in as someone who can read it."), c->text_dim,
            UI_ALIGN_LEFT);
    ui_cut_top(&body, gap);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h), text->status, c->text, UI_ALIGN_LEFT);
    ui_reset_clip(ui);
    ui_cut_top(&body, gap);

    // Sign In with Browser, then the code to enter.
    if (text->browser) {
        UiRect row = ui_cut_top(&body, m->button_height);
        String label = g_ui_update_labels[UI_UPDATE_CONTROL_BROWSER];
        UiRect button = ui_cut_left(&row, ui_update_button_width(ui, label));
        if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_BROWSER], button, label, focus == UI_UPDATE_CONTROL_BROWSER,
                             enabled[UI_UPDATE_CONTROL_BROWSER])) {
            action = UI_UPDATE_BROWSER;
        }
        ui_cut_top(&body, gap);
    }
    if (has_code) {
        UiRect row = ui_cut_top(&body, code_h);
        String open = g_ui_update_labels[UI_UPDATE_CONTROL_OPEN];
        String copy = g_ui_update_labels[UI_UPDATE_CONTROL_COPY];
        f32 button_y = floorf(row.y0 + (code_h - m->button_height) * 0.5f);
        UiRect open_rect = ui_cut_right(&row, ui_update_button_width(ui, open));
        ui_cut_right(&row, gap);
        UiRect copy_rect = ui_cut_right(&row, ui_update_button_width(ui, copy));
        open_rect.y0 = copy_rect.y0 = button_y;
        open_rect.y1 = copy_rect.y1 = button_y + m->button_height;
        static const String prompt = STR("Enter this code at github.com/login/device:");
        f32 prompt_w = ui_text_width(ui, UI_FONT_UI, prompt) + gap;
        ui_set_clip(ui, row);
        ui_text(ui, UI_FONT_UI, ui_cut_left(&row, prompt_w), prompt, c->text, UI_ALIGN_LEFT);
        ui_text(ui, UI_FONT_CODE, row, text->code, c->accent, UI_ALIGN_LEFT);
        ui_reset_clip(ui);
        if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_COPY], copy_rect, copy, focus == UI_UPDATE_CONTROL_COPY, 1)) {
            action = UI_UPDATE_COPY_CODE;
        }
        if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_OPEN], open_rect, open, focus == UI_UPDATE_CONTROL_OPEN, 1)) {
            action = UI_UPDATE_OPEN_PAGE;
        }
        ui_cut_top(&body, gap);
    }

    // Or a token.
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h),
            text->browser ? STR("Or paste a fine-grained personal access token (Contents: Read on the repository):")
                          : STR("Paste a fine-grained personal access token (Contents: Read on the repository):"),
            c->text, UI_ALIGN_LEFT);
    UiRect row = ui_cut_top(&body, m->button_height);
    String use = g_ui_update_labels[UI_UPDATE_CONTROL_USE];
    UiRect use_rect = ui_cut_right(&row, ui_update_button_width(ui, use));
    ui_cut_right(&row, gap);
    u32 field = ui_text_field(ui, ids[UI_UPDATE_CONTROL_TOKEN], row, &d->token, STR("github_pat_..."));
    if (field & UI_TEXT_CHANGED) {
        changed = 1;
        enabled[UI_UPDATE_CONTROL_USE] = !text->busy && d->token.length != 0;
    }
    if ((field & UI_TEXT_SUBMITTED) && enabled[UI_UPDATE_CONTROL_USE]) action = UI_UPDATE_USE_TOKEN;
    if (field & UI_TEXT_CANCELLED) action = UI_UPDATE_CLOSE;
    if (ui_has_focus(ui, ids[UI_UPDATE_CONTROL_TOKEN])) focus = UI_UPDATE_CONTROL_TOKEN;
    if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_USE], use_rect, use, focus == UI_UPDATE_CONTROL_USE,
                         enabled[UI_UPDATE_CONTROL_USE])) {
        action = UI_UPDATE_USE_TOKEN;
    }
    ui_cut_top(&body, gap);

    // How the last step went.
    ui_set_clip(ui, body);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, 2.0f * line_h), text->message, c->text_dim, UI_ALIGN_LEFT);
    ui_reset_clip(ui);

    // Sign Out and Close on the right.
    UiRect buttons = ui_cut_bottom(&body, m->button_height);
    String close = g_ui_update_labels[UI_UPDATE_CONTROL_CLOSE];
    UiRect close_rect = ui_cut_right(&buttons, ui_update_button_width(ui, close));
    if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_CLOSE], close_rect, close, focus == UI_UPDATE_CONTROL_CLOSE, 1)) {
        action = UI_UPDATE_CLOSE;
    }
    if (text->signed_in) {
        String sign_out = g_ui_update_labels[UI_UPDATE_CONTROL_SIGN_OUT];
        ui_cut_right(&buttons, gap);
        UiRect sign_out_rect = ui_cut_right(&buttons, ui_update_button_width(ui, sign_out));
        if (ui_update_button(ui, ids[UI_UPDATE_CONTROL_SIGN_OUT], sign_out_rect, sign_out,
                             focus == UI_UPDATE_CONTROL_SIGN_OUT, 1)) {
            action = UI_UPDATE_SIGN_OUT;
        }
    }

    // Keys the field left, in the order they were typed.
    for (u32 i = 0; i < UI_UPDATE_CONTROL_COUNT; ++i) usable[i] = shown[i] && enabled[i];
    usable[UI_UPDATE_CONTROL_TOKEN] = 1;
    UiKeyEvent* e = 0;
    while (action == UI_UPDATE_NONE && (e = ui_next_key(ui)) != 0) {
        e->consumed = 1;
        u16 key = e->key;
        u8 mods = e->modifiers;
        if (key == UI_KEY_TAB && (mods & ~UI_MOD_SHIFT) == 0) {
            s32 step = (mods & UI_MOD_SHIFT) ? UI_UPDATE_CONTROL_COUNT - 1 : 1;
            do {
                focus = (focus + step) % UI_UPDATE_CONTROL_COUNT;
            } while (!usable[focus]);
            changed = 1;
        } else if (mods) {
            continue;
        } else if (key == UI_KEY_ESCAPE) {
            action = UI_UPDATE_CLOSE;
        } else if ((key == UI_KEY_ENTER || key == UI_KEY_SPACE) && focus != UI_UPDATE_CONTROL_TOKEN &&
                   usable[focus]) {
            action = g_ui_update_actions[focus];
        }
    }
    ui_set_focus(ui, ids[focus]);

    // Every other key is swallowed while the dialog is open.
    UiInput* input = &vp->input;
    for (u32 k = 0; k < input->key_count; ++k) input->keys[k].consumed = 1;
    input->text_count = 0;
    ui->in_modal = 0;
    ui_set_layer(ui, previous_layer);
    if (changed || action) vp->needs_frame = 1;
    if (action == UI_UPDATE_CLOSE) ui_update_dialog_close(ui, d);
    return action;
}
