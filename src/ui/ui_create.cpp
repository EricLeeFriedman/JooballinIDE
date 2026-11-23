// ui_create.cpp - the New Blank Solution / Add New Project dialog.
#include "ui/ui_create.h"

#include <math.h>

void ui_create_dialog_open(UiCreateDialog* d, String name, String location, u32 choice) {
    d->open = 1;
    d->option = 1;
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

// A check box and its label in `r`. Returns 1 when it was clicked.
static b32 ui_create_check_box(Ui* ui, UiId id, UiRect r, String label, b32 checked, b32 enabled, b32 focused) {
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    f32 side = floorf(MIN(ui_height(r), 16.0f * m->scale));
    f32 y = floorf(r.y0 + (ui_height(r) - side) * 0.5f);
    UiRect box = ui_rect(r.x0, y, r.x0 + side, y + side);
    f32 label_x = box.x1 + m->padding;
    UiRect hit = ui_rect(r.x0, r.y0, MIN(r.x1, label_x + ui_text_width(ui, UI_FONT_UI, label)), r.y1);
    UiResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (enabled) resp = ui_interact(ui, id, hit, 0);
    ui_fill(ui, box, focused ? c->focus : c->button_border);
    ui_fill(ui, ui_shrink(box, focused ? 2.0f * m->border : m->border),
            resp.held ? c->pressed : resp.hovered ? c->hover : c->background);
    u32 color = enabled ? c->text : c->text_disabled;
    if (checked) ui_icon(ui, box, UI_ICON_CHECK, color);
    ui_text(ui, UI_FONT_UI, ui_rect(label_x, r.y0, r.x1, r.y1), label, color, UI_ALIGN_LEFT);
    return resp.clicked;
}

u32 ui_create_dialog(Ui* ui, UiId id, UiCreateDialog* d, const UiCreateText* text) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    u32 choice_count = MIN(text->choice_count, (u32)UI_CREATE_MAX_CHOICES);
    if (d->choice >= choice_count) d->choice = 0;
    UiId ids[UI_CREATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_CREATE_CONTROL_COUNT; ++i) ids[i] = ui_part_id(id, i + 1);
    // Controls that are not shown (or cannot change) cannot have the focus.
    b32 has_option = text->option.len != 0;
    b32 usable[UI_CREATE_CONTROL_COUNT];
    for (u32 i = 0; i < UI_CREATE_CONTROL_COUNT; ++i) usable[i] = 1;
    usable[UI_CREATE_CHOICES] = choice_count != 0;
    usable[UI_CREATE_LOCATION] = !text->no_location;
    usable[UI_CREATE_OPTION] = has_option && !text->option_disabled;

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
        if (ui_has_focus(ui, ids[i]) && usable[i]) focus = (s32)i;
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
    f32 list_h = choice_count ? (f32)choice_count * m->row_height + 2.0f * m->border : 0.0f;
    f32 list_gap = choice_count ? gap : 0.0f;
    f32 width = MIN(floorf(560.0f * m->scale), vp->width - 2.0f * gap);
    f32 rows = has_option ? 3.0f : 2.0f;
    f32 height = m->title_height + 2.0f * gap + list_h + list_gap + rows * (m->button_height + gap) + 2.0f * line_h + gap +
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
    const String labels[] = { text->name_label.len ? text->name_label : STR("Name"),
                              text->location_label.len ? text->location_label : STR("Location") };
    f32 label_w = choice_count ? ui_text_width(ui, UI_FONT_UI, text->choice_label) : 0.0f;
    for (u32 i = 0; i < ARRAY_COUNT(labels); ++i) label_w = MAX(label_w, ui_text_width(ui, UI_FONT_UI, labels[i]));
    label_w = ceilf(label_w + 2.0f * gap);

    u32 action = UI_CREATE_NONE;
    b32 changed = 0;

    // The choices.
    UiRect row = ui_cut_top(&body, list_h);
    UiRect list = row;
    b32 list_focused = focus == UI_CREATE_CHOICES;
    if (choice_count) {
        UiRect label = ui_cut_left(&row, label_w);
        label.y1 = label.y0 + m->row_height + 2.0f * m->border;   // beside the first choice
        ui_text(ui, UI_FONT_UI, label, text->choice_label, c->text, UI_ALIGN_LEFT);
        ui_fill(ui, row, list_focused ? c->focus : c->button_border);
        list = ui_shrink(row, m->border);
        ui_fill(ui, list, c->background);
    }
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
    ui_cut_top(&body, list_gap);

    // Name and location.
    row = ui_cut_top(&body, m->button_height);
    ui_text(ui, UI_FONT_UI, ui_cut_left(&row, label_w), labels[0], c->text, UI_ALIGN_LEFT);
    u32 name_result = ui_text_field(ui, ids[UI_CREATE_NAME], row, &d->name, text->name_hint);
    ui_cut_top(&body, gap);
    row = ui_cut_top(&body, m->button_height);
    u32 location_result = 0;
    if (usable[UI_CREATE_LOCATION]) {
        ui_text(ui, UI_FONT_UI, ui_cut_left(&row, label_w), labels[1], c->text, UI_ALIGN_LEFT);
        location_result = ui_text_field(ui, ids[UI_CREATE_LOCATION], row, &d->location, text->location_hint);
    }
    ui_cut_top(&body, gap);
    if (has_option) {
        row = ui_cut_top(&body, m->button_height);
        ui_cut_left(&row, label_w);
        if (ui_create_check_box(ui, ids[UI_CREATE_OPTION], row, text->option, d->option, usable[UI_CREATE_OPTION],
                                focus == UI_CREATE_OPTION)) {
            d->option = !d->option;
            focus = UI_CREATE_OPTION;
            changed = 1;
        }
        ui_cut_top(&body, gap);
    }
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
    const String create = text->button.len ? text->button : STR("Create");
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
            do {
                focus = (focus + step) % UI_CREATE_CONTROL_COUNT;
            } while (!usable[focus]);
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
        } else if (key == UI_KEY_SPACE && focus == UI_CREATE_OPTION) {
            d->option = !d->option;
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
