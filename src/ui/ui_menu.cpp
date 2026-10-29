// ui_menu.cpp - menu bar, popup menus, submenus and context menus.
//
// Popups are drawn into the popup layer of the window they belong to. The
// viewport keeps the stack of open popups (level 0 is a menu bar menu or a
// context menu, deeper levels are submenus); the items themselves are passed
// in every frame, so menus can change (checked state, recent files) freely.
#include "ui/ui.h"

// Returned by ui_popup_level when the keyboard leaves a level 0 menu sideways.
#define UI_POPUP_LEFT 0xFFFFFFF0u
#define UI_POPUP_RIGHT 0xFFFFFFF1u

static b32 ui_item_enabled(const UiMenuItem* item) {
    return !(item->flags & (UI_MENU_SEPARATOR | UI_MENU_DISABLED));
}

static u32 ui_mnemonic(String label) {
    for (u32 i = 0; i + 1 < label.len; ++i) {
        if (label.data[i] != '&') continue;
        char c = label.data[i + 1];
        if (c == '&') {
            ++i;
            continue;
        }
        return (u32)(u8)char_lower(c);
    }
    return 0;
}

// The letter or digit of a key event, lowercase, or 0.
static u32 ui_key_letter(u16 key) {
    if (key >= 'A' && key <= 'Z') return (u32)(key - 'A' + 'a');
    if (key >= '0' && key <= '9') return key;
    return 0;
}

void ui_close_popups(Ui* ui) {
    UiViewport* vp = ui->vp;
    if (vp->popup_count || vp->menu_bar_open >= 0) vp->needs_frame = 1;
    vp->popup_count = 0;
    vp->menu_bar_open = -1;
}

static void ui_close_levels_above(UiViewport* vp, u32 level) {
    if (vp->popup_count > level + 1) {
        vp->popup_count = level + 1;
        vp->needs_frame = 1;
    }
}

static void ui_open_popup(UiViewport* vp, u32 level, UiId owner, f32 x, f32 y, f32 flip_x, b32 keyboard) {
    if (level >= UI_MAX_POPUPS) return;
    UiPopup* popup = &vp->popups[level];
    memset(popup, 0, sizeof(*popup));
    popup->owner = owner;
    popup->x = x;
    popup->y = y;
    popup->flip_x = flip_x;
    popup->highlight = -1;
    popup->keyboard = keyboard;
    vp->popup_count = level + 1;
    vp->needs_frame = 1;
}

static s32 ui_next_enabled(const UiMenuItem* items, u32 count, s32 from, s32 step) {
    if (count == 0) return -1;
    s32 i = from;
    for (u32 tries = 0; tries < count; ++tries) {
        i += step;
        if (i < 0) i = (s32)count - 1;
        if (i >= (s32)count) i = 0;
        if (ui_item_enabled(&items[i])) return i;
    }
    return -1;
}

// Draws popup `level` and, recursively, its open submenu. Returns the command
// chosen, UI_POPUP_LEFT/RIGHT, or 0.
static u32 ui_popup_level(Ui* ui, u32 level, const UiMenuItem* items, u32 count) {
    UiViewport* vp = ui->vp;
    if (level >= vp->popup_count) return 0;
    UiPopup* popup = &vp->popups[level];
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    f32 check_w = m->popup_item_height + m->padding * 0.5f;
    f32 arrow_w = m->popup_item_height;

    // Size.
    f32 label_w = 0.0f;
    f32 shortcut_w = 0.0f;
    f32 height = 2.0f * m->popup_padding;
    for (u32 i = 0; i < count; ++i) {
        const UiMenuItem* item = &items[i];
        if (item->flags & UI_MENU_SEPARATOR) {
            height += m->separator_height;
            continue;
        }
        height += m->popup_item_height;
        label_w = MAX(label_w, ui_label_width(ui, UI_FONT_UI, item->label));
        if (item->shortcut.len) shortcut_w = MAX(shortcut_w, ui_text_width(ui, UI_FONT_UI, item->shortcut));
    }
    f32 width = check_w + label_w + (shortcut_w > 0.0f ? 3.0f * m->padding + shortcut_w : m->padding) + arrow_w;
    width = MAX(width, m->popup_min_width) + 2.0f * m->popup_padding;
    width = (f32)(s32)(width + 0.5f);

    // Position: keep inside the viewport; submenus flip to the left side of
    // their parent when there is no room on the right.
    f32 x = popup->x;
    f32 y = popup->y;
    if (x + width > vp->width) x = level > 0 ? popup->flip_x - width : vp->width - width;
    if (x < 0.0f) x = 0.0f;
    if (y + height > vp->height) y = MAX(0.0f, vp->height - height);
    UiRect rect = ui_rect(x, y, x + width, y + height);
    popup->rect = rect;
    popup->item_count = count;

    u32 previous_layer = ui_set_layer(ui, UI_LAYER_POPUP);
    ui_reset_clip(ui);
    ui_push_id(ui, ui_id_int(ui, popup->owner + level));
    ui_register_hit(ui, ui_id(ui, STR("##popup")), rect, 0);
    ui_fill(ui, rect, c->popup_border);
    ui_fill(ui, ui_shrink(rect, m->border), c->popup);

    u32 result = 0;
    b32 deepest = level + 1 == vp->popup_count;
    UiInput* input = &vp->input;
    f32 item_y = y + m->popup_padding;
    for (u32 i = 0; i < count; ++i) {
        const UiMenuItem* item = &items[i];
        if (item->flags & UI_MENU_SEPARATOR) {
            f32 mid = (f32)(s32)(item_y + m->separator_height * 0.5f);
            ui_fill(ui, ui_rect(x + m->popup_padding + check_w, mid, x + width - m->popup_padding, mid + m->border),
                    c->separator);
            item_y += m->separator_height;
            continue;
        }
        UiRect row = ui_rect(x + m->popup_padding, item_y, x + width - m->popup_padding, item_y + m->popup_item_height);
        item_y += m->popup_item_height;
        UiId id = ui_id_int(ui, i);
        UiResponse r = ui_interact(ui, id, row, 0);
        b32 enabled = ui_item_enabled(item);
        b32 has_children = item->child_count > 0;
        if (r.hovered && enabled && popup->highlight != (s32)i) {
            popup->highlight = (s32)i;
            popup->keyboard = 0;
            vp->needs_frame = 1;
            ui_close_levels_above(vp, level);
            if (has_children) {
                ui_open_popup(vp, level + 1, popup->owner, row.x1 - m->popup_padding, row.y0 - m->popup_padding,
                              row.x0 + m->popup_padding, 0);
            }
        }
        // Items fire on release, so a press on a menu title can be dragged
        // onto an item.
        if (r.hovered && enabled && !has_children && (input->buttons_released & (1 << UI_BUTTON_LEFT))) {
            result = item->command;
        }
        b32 highlighted = popup->highlight == (s32)i;
        if (highlighted && enabled) ui_fill(ui, row, c->popup_hover);
        u32 color = enabled ? c->text : c->text_disabled;
        UiRect cells = row;
        UiRect check = ui_cut_left(&cells, check_w);
        if (item->flags & UI_MENU_CHECKED) ui_icon(ui, check, UI_ICON_CHECK, color);
        UiRect arrow = ui_cut_right(&cells, arrow_w);
        if (has_children) ui_icon(ui, arrow, UI_ICON_CHEVRON_RIGHT, color);
        b32 underline = popup->keyboard || (input->modifiers & UI_MOD_ALT) || vp->menu_bar_focus >= 0;
        ui_label(ui, UI_FONT_UI, cells, item->label, color, UI_ALIGN_LEFT, underline);
        if (item->shortcut.len) ui_text(ui, UI_FONT_UI, cells, item->shortcut, enabled ? c->text_dim : color, UI_ALIGN_RIGHT);
    }
    ui_pop_id(ui);
    ui_set_layer(ui, previous_layer);

    // Keyboard: only the deepest open level listens, one key per frame so
    // every key acts on what the previous one showed.
    if (deepest && !result) {
        ui->in_menu = 1;
        UiKeyEvent* e = ui_next_key(ui);
        if (e) {
            e->consumed = 1;
            s32 h = popup->highlight;
            s32 open = -1;
            switch (e->key) {
            case UI_KEY_DOWN:
                popup->highlight = ui_next_enabled(items, count, h < 0 ? -1 : h, 1);
                popup->keyboard = 1;
                break;
            case UI_KEY_UP:
                popup->highlight = ui_next_enabled(items, count, h < 0 ? (s32)count : h, -1);
                popup->keyboard = 1;
                break;
            case UI_KEY_HOME:
                popup->highlight = ui_next_enabled(items, count, -1, 1);
                popup->keyboard = 1;
                break;
            case UI_KEY_END:
                popup->highlight = ui_next_enabled(items, count, (s32)count, -1);
                popup->keyboard = 1;
                break;
            case UI_KEY_ESCAPE:
                if (level > 0) vp->popup_count = level;
                else ui_close_popups(ui);
                popup = 0;
                break;
            case UI_KEY_ALT:
                // Alt closes every menu and leaves keyboard mode.
                ui_close_popups(ui);
                vp->menu_bar_focus = -1;
                popup = 0;
                break;
            case UI_KEY_LEFT:
                if (level > 0) {
                    vp->popup_count = level;
                    popup = 0;
                } else {
                    result = UI_POPUP_LEFT;
                }
                break;
            case UI_KEY_RIGHT:
                if (h >= 0 && items[h].child_count) open = h;
                else result = UI_POPUP_RIGHT;
                break;
            case UI_KEY_ENTER:
            case UI_KEY_SPACE:
                if (h >= 0 && items[h].child_count) open = h;
                else if (h >= 0) result = items[h].command;
                break;
            default: {
                // A letter chooses the item with that mnemonic.
                u32 letter = ui_key_letter(e->key);
                if (!letter || (e->modifiers & ~UI_MOD_ALT)) break;
                for (u32 i = 0; i < count; ++i) {
                    if (ui_item_enabled(&items[i]) && ui_mnemonic(items[i].label) == letter) {
                        popup->highlight = (s32)i;
                        if (items[i].child_count) open = (s32)i;
                        else result = items[i].command;
                        break;
                    }
                }
                break;
            }
            }
            if (open >= 0) {
                popup->highlight = open;
                // Find the row of the item to place the submenu next to it.
                f32 row_y = y + m->popup_padding;
                for (s32 i = 0; i < open; ++i) {
                    row_y += (items[i].flags & UI_MENU_SEPARATOR) ? m->separator_height : m->popup_item_height;
                }
                ui_open_popup(vp, level + 1, popup->owner, x + width - 2.0f * m->popup_padding, row_y - m->popup_padding,
                              x + 2.0f * m->popup_padding, 1);
                UiPopup* child = &vp->popups[level + 1];
                child->highlight = ui_next_enabled(items[open].children, items[open].child_count, -1, 1);
            }
            vp->needs_frame = 1;
            ui_defer_keys(ui);
        }
        ui->in_menu = 0;
    }

    // The open submenu belongs to the highlighted item of this level.
    if (!result && vp->popup_count > level + 1 && popup && popup->highlight >= 0 &&
        popup->highlight < (s32)count && items[popup->highlight].child_count) {
        const UiMenuItem* parent = &items[popup->highlight];
        u32 child = ui_popup_level(ui, level + 1, parent->children, parent->child_count);
        if (child != UI_POPUP_LEFT && child != UI_POPUP_RIGHT) result = child;
        else if (child == UI_POPUP_RIGHT && level == 0) result = UI_POPUP_RIGHT;
    }
    return result;
}

// ---------------------------------------------------------------------------
// Menu bar.

u32 ui_menu_bar(Ui* ui, UiRect r, const UiMenu* menus, u32 menu_count, f32* used_width) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    const UiColors* c = &ui->colors;
    UiId bar = ui_id(ui, STR("##menubar"));
    vp->menu_bar_id = bar;
    if (menu_count == 0) {
        if (used_width) *used_width = 0.0f;
        return 0;
    }
    if (vp->menu_bar_open >= (s32)menu_count) ui_close_popups(ui);
    if (vp->menu_bar_focus >= (s32)menu_count) vp->menu_bar_focus = -1;
    // A context menu (not ours) is open: the menu bar stays passive.
    b32 other_popup = vp->popup_count > 0 && vp->popups[0].owner != bar;

    // Keyboard before drawing so the frame shows the result.
    ui->in_menu = 1;
    UiInput* input = &vp->input;
    if (!other_popup && !vp->modal) {
        if (vp->menu_bar_open < 0 && vp->menu_bar_focus < 0) {
            // Alt (or F10) enters keyboard mode; Alt + mnemonic opens a menu.
            for (u32 k = 0; k < input->key_count; ++k) {
                UiKeyEvent* e = &input->keys[k];
                if (e->consumed) continue;
                if ((e->key == UI_KEY_ALT || e->key == UI_KEY_F1 + 9) && e->modifiers == 0) {
                    e->consumed = 1;
                    vp->menu_bar_focus = 0;
                } else if (ui_key_letter(e->key) && e->modifiers == UI_MOD_ALT) {
                    u32 letter = ui_key_letter(e->key);
                    for (u32 i = 0; i < menu_count; ++i) {
                        if (ui_mnemonic(menus[i].title) == letter) {
                            e->consumed = 1;
                            vp->menu_bar_focus = (s32)i;
                            vp->menu_bar_open = (s32)i;
                            vp->popup_count = 0;
                            break;
                        }
                    }
                }
                if (vp->menu_bar_focus >= 0) {
                    // Keys typed after it belong to the menus now.
                    vp->needs_frame = 1;
                    ui_defer_keys(ui);
                    break;
                }
            }
        } else if (vp->menu_bar_open < 0) {
            // Keyboard mode on the bar, no menu open: one key per frame.
            UiKeyEvent* e = ui_next_key(ui);
            if (e) {
                e->consumed = 1;
                s32 focus = vp->menu_bar_focus;
                switch (e->key) {
                case UI_KEY_RIGHT: focus = (focus + 1) % (s32)menu_count; break;
                case UI_KEY_LEFT: focus = (focus + (s32)menu_count - 1) % (s32)menu_count; break;
                case UI_KEY_ENTER:
                case UI_KEY_DOWN:
                case UI_KEY_UP:
                case UI_KEY_SPACE:
                    vp->menu_bar_open = focus;
                    vp->popup_count = 0;
                    break;
                default: {
                    u32 letter = ui_key_letter(e->key);
                    s32 found = -1;
                    for (u32 i = 0; letter && !(e->modifiers & ~UI_MOD_ALT) && i < menu_count; ++i) {
                        if (ui_mnemonic(menus[i].title) == letter) {
                            found = (s32)i;
                            break;
                        }
                    }
                    if (found >= 0) {
                        focus = found;
                        vp->menu_bar_open = found;
                        vp->popup_count = 0;
                    } else {
                        // Escape, Alt, F10 and any other key leave keyboard
                        // mode; the key itself is swallowed.
                        focus = -1;
                    }
                    break;
                }
                }
                vp->menu_bar_focus = focus;
                vp->needs_frame = 1;
                ui_defer_keys(ui);
            }
        }
    }
    ui->in_menu = 0;

    b32 keyboard_mode = vp->menu_bar_focus >= 0 || (input->modifiers & UI_MOD_ALT);
    f32 x = r.x0;
    f32 open_x = 0.0f;
    for (u32 i = 0; i < menu_count; ++i) {
        f32 w = ui_label_width(ui, UI_FONT_UI, menus[i].title) + 2.0f * m->menu_title_padding;
        UiRect title = ui_rect(x, r.y0, MIN(x + w, r.x1), r.y1);
        x += w;
        if (ui_width(title) <= 0.0f) break;
        UiId id = ui_id_int(ui, bar + i);
        UiResponse resp = ui_interact(ui, id, title, 0);
        if (!other_popup && !vp->modal) {
            if (resp.pressed) {
                if (vp->menu_bar_open == (s32)i) {
                    ui_close_popups(ui);
                    vp->menu_bar_focus = -1;
                } else {
                    vp->menu_bar_open = (s32)i;
                    vp->menu_bar_focus = -1;
                    vp->popup_count = 0;
                }
            } else if (vp->menu_bar_open >= 0 && resp.hovered && vp->menu_bar_open != (s32)i) {
                vp->menu_bar_open = (s32)i;
                vp->popup_count = 0;
            } else if (vp->dismissed_menu >= 0 && vp->hot == id && vp->dismissed_menu != (s32)i) {
                // The click that closed another menu landed on this title.
                vp->menu_bar_open = (s32)i;
                vp->popup_count = 0;
            }
        }
        b32 open = vp->menu_bar_open == (s32)i;
        if (open) open_x = title.x0;
        if (open) ui_fill(ui, title, c->popup);
        else if (resp.hovered || vp->menu_bar_focus == (s32)i) ui_fill(ui, title, c->hover);
        ui_label(ui, UI_FONT_UI, title, menus[i].title, c->title_text, UI_ALIGN_CENTER, keyboard_mode);
    }
    if (used_width) *used_width = MIN(x, r.x1) - r.x0;

    u32 command = 0;
    s32 open = vp->menu_bar_open;
    if (open >= 0) {
        if (vp->popup_count == 0) {
            b32 keyboard = vp->menu_bar_focus >= 0;
            ui_open_popup(vp, 0, bar, open_x, r.y1, 0.0f, keyboard);
            if (keyboard) vp->popups[0].highlight = ui_next_enabled(menus[open].items, menus[open].item_count, -1, 1);
        }
        u32 result = ui_popup_level(ui, 0, menus[open].items, menus[open].item_count);
        if (vp->popup_count == 0) {
            // Escape closed the menu: back to keyboard mode on the bar when
            // the menu came from the keyboard.
            vp->menu_bar_open = -1;
        } else if (result == UI_POPUP_LEFT || result == UI_POPUP_RIGHT) {
            s32 step = result == UI_POPUP_RIGHT ? 1 : (s32)menu_count - 1;
            s32 next = (open + step) % (s32)menu_count;
            vp->menu_bar_open = next;
            vp->menu_bar_focus = next;
            vp->popup_count = 0;
            vp->needs_frame = 1;
        } else if (result) {
            command = result;
            ui_close_popups(ui);
            vp->menu_bar_focus = -1;
        }
    }
    return command;
}

// ---------------------------------------------------------------------------
// Context menus.

void ui_open_context_menu(Ui* ui, UiId owner, f32 x, f32 y, b32 keyboard) {
    UiViewport* vp = ui->vp;
    ui_close_popups(ui);
    vp->menu_bar_focus = -1;
    ui_open_popup(vp, 0, owner, x, y, x, keyboard);
}

b32 ui_context_menu_open(Ui* ui, UiId owner) {
    UiViewport* vp = ui->vp;
    return vp->popup_count > 0 && vp->menu_bar_open < 0 && vp->popups[0].owner == owner;
}

u32 ui_context_menu(Ui* ui, UiId owner, const UiMenuItem* items, u32 item_count) {
    if (!ui_context_menu_open(ui, owner)) return 0;
    UiViewport* vp = ui->vp;
    if (vp->popups[0].keyboard && vp->popups[0].highlight < 0) {
        vp->popups[0].highlight = ui_next_enabled(items, item_count, -1, 1);
    }
    u32 result = ui_popup_level(ui, 0, items, item_count);
    if (result == UI_POPUP_LEFT || result == UI_POPUP_RIGHT) return 0;
    if (result) ui_close_popups(ui);
    return result;
}
