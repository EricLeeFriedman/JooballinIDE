// ui_create.cpp - the New Blank Solution / Add New Project dialog.
#include "ui_create.h"

#include <math.h>

void ui_create_dialog_open(UiCreateDialog* d, String name, String location, u32 choice) {
    d->open = 1;
    d->choice = choice;
    d->error[0] = 0;
    ui_text_field_init(&d->name, d->name_text, sizeof(d->name_text));
    ui_text_field_init(&d->location, d->location_text, sizeof(d->location_text));
    ui_text_field_set(&d->name, name);
    ui_text_field_set(&d->location, location);
}

void ui_create_dialog_close(Ui* ui, UiCreateDialog* d) {
    d->open = 0;
    ui_set_focus(ui, d->return_focus);
    if (ui->vp) {
        ui->vp->modal = 0;
        ui->vp->modal_seen = 0;
        ui->vp->needs_frame = 1;
    }
}

// A push button; the focused one (and Create while Cancel does not have the
// focus: Enter presses it) gets a thicker border.
static b32 ui_create_button(Ui* ui, UiId id, UiRect r, String label, b32 emphasized) {
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    UiResponse resp = ui_interact(ui, id, r, 0);
    u32 fill = resp.held ? c->pressed : resp.hovered ? c->hover : c->button;
    ui_fill(ui, r, emphasized ? c->focus : c->button_border);
    ui_fill(ui, ui_shrink(r, emphasized ? 2.0f * m->border : m->border), fill);
    ui_text(ui, UI_FONT_UI, r, label, resp.held ? c->accent_text : c->text, UI_ALIGN_CENTER);
    return resp.clicked;
}

static f32 ui_create_button_width(Ui* ui, String label) {
    return MAX(floorf(88.0f * ui->m.scale), ui_text_width(ui, UI_FONT_UI, label) + 2.0f * ui->m.padding);
}

u32 ui_create_dialog(Ui* ui, UiId id, UiCreateDialog* d, const UiCreateText* text) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    u32 choice_count = MIN(text->choice_count, (u32)UI_CREATE_MAX_CHOICES);
    if (d->choice >= choice_count) d->choice = 0;
    UiId ids[UI_CREATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_CREATE_CONTROL_COUNT; ++i) ids[i] = ui_part_id(id, i + 1);

    if (vp->modal != id) {
        // Shown now: menus close and the name takes the keys.
        ui_close_popups(ui);
        vp->menu_bar_focus = -1;
        d->return_focus = ui->focus;
        ui_set_focus(ui, ids[UI_CREATE_NAME]);
        vp->needs_frame = 1;
    }
    vp->modal = id;
    vp->modal_seen = 1;
    s32 focus = -1;
    for (u32 i = 0; i < UI_CREATE_CONTROL_COUNT; ++i) {
        if (ui_has_focus(ui, ids[i])) focus = (s32)i;
    }
    if (focus < 0) {
        focus = UI_CREATE_NAME;
        ui_set_focus(ui, ids[UI_CREATE_NAME]);
    }

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_OVERLAY);
    ui_reset_clip(ui);
    ui->in_modal = 1;
    UiRect screen = ui_rect(0.0f, 0.0f, vp->width, vp->height);
    ui_fill(ui, screen, c->backdrop);
    ui_register_hit(ui, ui_part_id(id, 100), screen, UI_HIT_BLOCK);

    // Layout: labels on the left, controls on the right.
    f32 gap = m->padding;
    f32 line_h = ceilf(ui->font[UI_FONT_UI].line_height);
    f32 list_h = (f32)MAX(choice_count, 1u) * m->row_height + 2.0f * m->border;
    f32 width = MIN(floorf(560.0f * m->scale), vp->width - 2.0f * gap);
    f32 height = m->title_height + 2.0f * gap + list_h + gap + 2.0f * (m->button_height + gap) + 2.0f * line_h + gap +
                 m->button_height + 2.0f * gap;
    f32 x = floorf((vp->width - width) * 0.5f);
    f32 y = floorf(MAX(0.0f, (vp->height - height) * 0.5f));
    UiRect box = ui_rect(x, y, x + width, y + height);
    ui_register_hit(ui, ui_part_id(id, 101), box, 0);
    ui_fill(ui, box, c->popup_border);
    UiRect inner = ui_shrink(box, m->border);
    ui_fill(ui, inner, c->panel);
    UiRect title_rect = ui_cut_top(&inner, m->title_height);
    ui_fill(ui, title_rect, c->title_bar);
    ui_text(ui, UI_FONT_UI, ui_shrink(title_rect, gap), text->title, c->title_text, UI_ALIGN_LEFT);
    UiRect body = ui_shrink(inner, 2.0f * gap);
    static const String labels[] = { STR("Name"), STR("Location") };
    f32 label_w = ui_text_width(ui, UI_FONT_UI, text->choice_label);
    for (u32 i = 0; i < ARRAY_COUNT(labels); ++i) label_w = MAX(label_w, ui_text_width(ui, UI_FONT_UI, labels[i]));
    label_w = ceilf(label_w + 2.0f * gap);

    u32 action = UI_CREATE_NONE;
    b32 changed = 0;

    // The choices.
    UiRect row = ui_cut_top(&body, list_h);
    UiRect label = ui_cut_left(&row, label_w);
    label.y1 = label.y0 + m->row_height + 2.0f * m->border;   // beside the first choice
    ui_text(ui, UI_FONT_UI, label, text->choice_label, c->text, UI_ALIGN_LEFT);
    b32 list_focused = focus == UI_CREATE_CHOICES;
    ui_fill(ui, row, list_focused ? c->focus : c->button_border);
    UiRect list = ui_shrink(row, m->border);
    ui_fill(ui, list, c->background);
    for (u32 i = 0; i < choice_count; ++i) {
        UiRect item = ui_rect(list.x0, list.y0 + (f32)i * m->row_height, list.x1, list.y0 + (f32)(i + 1) * m->row_height);
        UiResponse resp = ui_interact(ui, ui_part_id(id, 200 + i), item, 0);
        if (resp.pressed) {
            changed = d->choice != i || !list_focused;
            d->choice = i;
            focus = UI_CREATE_CHOICES;
            list_focused = 1;
            ui_set_focus(ui, ids[UI_CREATE_CHOICES]);
        }
        if (d->choice == i) ui_fill(ui, item, list_focused ? c->selection : c->selection_inactive);
        else if (resp.hovered) ui_fill(ui, item, c->hover);
        ui_text(ui, UI_FONT_UI, ui_rect(item.x0 + gap, item.y0, item.x1 - gap, item.y1), text->choices[i], c->text,
                UI_ALIGN_LEFT);
    }
    ui_cut_top(&body, gap);

    // Name and location.
    row = ui_cut_top(&body, m->button_height);
    ui_text(ui, UI_FONT_UI, ui_cut_left(&row, label_w), labels[0], c->text, UI_ALIGN_LEFT);
    u32 name_result = ui_text_field(ui, ids[UI_CREATE_NAME], row, &d->name, STR(""));
    ui_cut_top(&body, gap);
    row = ui_cut_top(&body, m->button_height);
    ui_text(ui, UI_FONT_UI, ui_cut_left(&row, label_w), labels[1], c->text, UI_ALIGN_LEFT);
    u32 location_result = ui_text_field(ui, ids[UI_CREATE_LOCATION], row, &d->location, STR(""));
    ui_cut_top(&body, gap);
    if ((name_result | location_result) & UI_TEXT_CHANGED) d->error[0] = 0;
    if ((name_result | location_result) & UI_TEXT_SUBMITTED) action = UI_CREATE_OK;
    if ((name_result | location_result) & UI_TEXT_CANCELLED) action = UI_CREATE_CANCEL;
    for (u32 i = UI_CREATE_NAME; i <= UI_CREATE_LOCATION; ++i) {
        if (ui_has_focus(ui, ids[i])) focus = (s32)i;
    }

    // What Create makes, and what is wrong.
    ui_set_clip(ui, body);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h), text->detail, c->text_dim, UI_ALIGN_LEFT);
    ui_text(ui, UI_FONT_UI, ui_cut_top(&body, line_h), str_cstr(d->error), c->close_hover, UI_ALIGN_LEFT);
    ui_reset_clip(ui);

    // Buttons: Create and Cancel on the right, in that order.
    static const String create = STR("Create");
    static const String cancel = STR("Cancel");
    UiRect buttons = ui_cut_bottom(&body, m->button_height);
    UiRect cancel_rect = ui_cut_right(&buttons, ui_create_button_width(ui, cancel));
    ui_cut_right(&buttons, gap);
    UiRect create_rect = ui_cut_right(&buttons, ui_create_button_width(ui, create));
    if (ui_create_button(ui, ids[UI_CREATE_CREATE_BUTTON], create_rect, create, focus != UI_CREATE_CANCEL_BUTTON)) {
        action = UI_CREATE_OK;
    }
    if (ui_create_button(ui, ids[UI_CREATE_CANCEL_BUTTON], cancel_rect, cancel, focus == UI_CREATE_CANCEL_BUTTON)) {
        action = UI_CREATE_CANCEL;
    }

    // Keys the fields left, in the order they were typed.
    UiKeyEvent* e = 0;
    while (action == UI_CREATE_NONE && (e = ui_next_key(ui)) != 0) {
        e->consumed = 1;
        u16 key = e->key;
        u8 mods = e->modifiers;
        if (key == UI_KEY_TAB && (mods & ~UI_MOD_SHIFT) == 0) {
            s32 step = (mods & UI_MOD_SHIFT) ? UI_CREATE_CONTROL_COUNT - 1 : 1;
            focus = (focus + step) % UI_CREATE_CONTROL_COUNT;
            // Like Windows, a field reached with Tab has its text selected.
            if (focus == UI_CREATE_NAME) ui_text_field_set(&d->name, ui_text_field_string(&d->name));
            if (focus == UI_CREATE_LOCATION) ui_text_field_set(&d->location, ui_text_field_string(&d->location));
            changed = 1;
        } else if (mods) {
            continue;
        } else if (focus == UI_CREATE_CHOICES && choice_count &&
                   (key == UI_KEY_UP || key == UI_KEY_DOWN || key == UI_KEY_HOME || key == UI_KEY_END)) {
            if (key == UI_KEY_UP && d->choice > 0) --d->choice;
            if (key == UI_KEY_DOWN && d->choice + 1 < choice_count) ++d->choice;
            if (key == UI_KEY_HOME) d->choice = 0;
            if (key == UI_KEY_END) d->choice = choice_count - 1;
            changed = 1;
        } else if (key == UI_KEY_ENTER || (key == UI_KEY_SPACE && focus >= UI_CREATE_CREATE_BUTTON)) {
            action = focus == UI_CREATE_CANCEL_BUTTON ? UI_CREATE_CANCEL : UI_CREATE_OK;
        } else if (key == UI_KEY_ESCAPE) {
            action = UI_CREATE_CANCEL;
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
    if (action == UI_CREATE_CANCEL) ui_create_dialog_close(ui, d);
    return action;
}
