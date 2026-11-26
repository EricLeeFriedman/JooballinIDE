// ui.cpp - UI core: layout, input, ids, retained state, hit testing, drawing.
#include "ui/ui.h"

#include <math.h>

// ---------------------------------------------------------------------------
// Rectangles.

UiRect ui_cut_left(UiRect* r, f32 amount) {
    f32 x = MIN(r->x0 + MAX(amount, 0.0f), r->x1);
    UiRect cut = ui_rect(r->x0, r->y0, x, r->y1);
    r->x0 = x;
    return cut;
}

UiRect ui_cut_right(UiRect* r, f32 amount) {
    f32 x = MAX(r->x1 - MAX(amount, 0.0f), r->x0);
    UiRect cut = ui_rect(x, r->y0, r->x1, r->y1);
    r->x1 = x;
    return cut;
}

UiRect ui_cut_top(UiRect* r, f32 amount) {
    f32 y = MIN(r->y0 + MAX(amount, 0.0f), r->y1);
    UiRect cut = ui_rect(r->x0, r->y0, r->x1, y);
    r->y0 = y;
    return cut;
}

UiRect ui_cut_bottom(UiRect* r, f32 amount) {
    f32 y = MAX(r->y1 - MAX(amount, 0.0f), r->y0);
    UiRect cut = ui_rect(r->x0, y, r->x1, r->y1);
    r->y1 = y;
    return cut;
}

UiRect ui_shrink(UiRect r, f32 amount) {
    UiRect s = ui_rect(r.x0 + amount, r.y0 + amount, r.x1 - amount, r.y1 - amount);
    if (s.x1 < s.x0) s.x0 = s.x1 = 0.5f * (r.x0 + r.x1);
    if (s.y1 < s.y0) s.y0 = s.y1 = 0.5f * (r.y0 + r.y1);
    return s;
}

UiRect ui_intersect(UiRect a, UiRect b) {
    UiRect r = ui_rect(MAX(a.x0, b.x0), MAX(a.y0, b.y0), MIN(a.x1, b.x1), MIN(a.y1, b.y1));
    if (r.x1 < r.x0) r.x1 = r.x0;
    if (r.y1 < r.y0) r.y1 = r.y0;
    return r;
}

static f32 ui_round(f32 v) {
    return floorf(v + 0.5f);
}

UiRect ui_snap(UiRect r) {
    return ui_rect(ui_round(r.x0), ui_round(r.y0), ui_round(r.x1), ui_round(r.y1));
}

// ---------------------------------------------------------------------------
// Input.

void ui_input_mouse_move(UiInput* input, f32 x, f32 y) {
    if (x != input->mouse_x || y != input->mouse_y || !input->mouse_inside) input->mouse_rested = 0;
    input->mouse_x = x;
    input->mouse_y = y;
    input->mouse_inside = 1;
}

void ui_input_mouse_leave(UiInput* input) {
    input->mouse_inside = 0;
    input->mouse_rested = 0;
}

void ui_input_mouse_rest(UiInput* input) {
    if (input->mouse_inside && !input->buttons_down) input->mouse_rested = 1;
}

void ui_input_button(UiInput* input, u32 button, b32 down, b32 double_click) {
    if (button >= UI_BUTTON_COUNT) return;
    u8 bit = (u8)(1u << button);
    if (down) {
        input->mouse_rested = 0;
        input->buttons_down |= bit;
        input->buttons_pressed |= bit;
        if (double_click) input->double_clicks |= bit;
    } else {
        input->buttons_down &= (u8)~bit;
        input->buttons_released |= bit;
    }
}

void ui_input_wheel(UiInput* input, f32 notches, f32 horizontal_notches) {
    input->wheel += notches;
    input->wheel_x += horizontal_notches;
    input->mouse_rested = 0;
}

void ui_input_key(UiInput* input, u16 key, u8 modifiers) {
    if (input->key_count >= UI_MAX_KEYS) return;
    UiKeyEvent* event = &input->keys[input->key_count++];
    event->key = key;
    event->modifiers = modifiers;
    event->consumed = 0;
}

void ui_input_char(UiInput* input, u32 codepoint) {
    if (input->text_count >= UI_MAX_TEXT) return;
    input->text_keys[input->text_count] = (u8)MIN(input->key_count, 255u);
    input->text[input->text_count++] = codepoint;
}

void ui_input_clear_events(UiInput* input) {
    input->buttons_pressed = 0;
    input->buttons_released = 0;
    input->double_clicks = 0;
    input->wheel = 0.0f;
    input->wheel_x = 0.0f;
    input->key_count = 0;
    input->text_count = 0;
}

// ---------------------------------------------------------------------------
// Theme.

void ui_set_theme(Ui* ui, b32 light) {
    UiColors* c = &ui->colors;
    ui->light = light;
    if (light) {
        c->background = DRAW_RGB(255, 255, 255);
        c->panel = DRAW_RGB(245, 245, 245);
        c->border = DRAW_RGB(204, 206, 219);
        c->title_bar = DRAW_RGB(238, 238, 242);
        c->title_text = DRAW_RGB(30, 30, 30);
        c->title_text_inactive = DRAW_RGB(128, 128, 128);
        c->text = DRAW_RGB(30, 30, 30);
        c->text_dim = DRAW_RGB(100, 100, 100);
        c->text_disabled = DRAW_RGB(162, 164, 165);
        c->accent = DRAW_RGB(0, 122, 204);
        c->accent_text = DRAW_RGB(255, 255, 255);
        c->hover = DRAW_RGB(220, 224, 236);
        c->pressed = DRAW_RGB(0, 122, 204);
        c->selection = DRAW_RGB(173, 214, 255);
        c->popup = DRAW_RGB(246, 246, 246);
        c->popup_border = DRAW_RGB(204, 206, 219);
        c->popup_hover = DRAW_RGB(201, 222, 245);
        c->separator = DRAW_RGB(215, 215, 215);
        c->status_bar = DRAW_RGB(0, 122, 204);
        c->status_text = DRAW_RGB(255, 255, 255);
        c->close_hover = DRAW_RGB(232, 17, 35);
        c->backdrop = DRAW_RGBA(0, 0, 0, 80);
        c->button = DRAW_RGB(236, 236, 240);
        c->button_border = DRAW_RGB(204, 206, 219);
        c->focus = DRAW_RGB(0, 122, 204);
        c->selection_inactive = DRAW_RGB(204, 206, 219);
        c->scrollbar = DRAW_RGB(245, 245, 245);
        c->thumb = DRAW_RGB(194, 195, 201);
        c->thumb_hover = DRAW_RGB(104, 104, 104);
        c->tab_bar = DRAW_RGB(238, 238, 242);
        c->tab_active = DRAW_RGB(0, 122, 204);
        c->tab_active_inactive = DRAW_RGB(204, 206, 219);
        c->tab_text = DRAW_RGB(30, 30, 30);
        const u32 code[UI_CODE_COLORS] = { DRAW_RGB(30, 30, 30),  DRAW_RGB(0, 70, 180), DRAW_RGB(163, 21, 21),
                                           DRAW_RGB(0, 110, 40),  DRAW_RGB(9, 110, 94), DRAW_RGB(128, 0, 128),
                                           DRAW_RGB(0, 100, 120), DRAW_RGB(121, 80, 0), DRAW_RGB(198, 93, 0),
                                           DRAW_RGB(43, 145, 175), DRAW_RGB(0, 128, 96), DRAW_RGB(31, 55, 127) };
        memcpy(c->code, code, sizeof(code));
        c->caret = DRAW_RGB(0, 0, 0);
        c->match = DRAW_RGB(246, 185, 77);
        c->line_number = DRAW_RGB(43, 145, 175);
    } else {
        c->background = DRAW_RGB(30, 30, 30);
        c->panel = DRAW_RGB(37, 37, 38);
        c->border = DRAW_RGB(63, 63, 70);
        c->title_bar = DRAW_RGB(31, 31, 31);
        c->title_text = DRAW_RGB(204, 204, 204);
        c->title_text_inactive = DRAW_RGB(128, 128, 128);
        c->text = DRAW_RGB(220, 220, 220);
        c->text_dim = DRAW_RGB(150, 150, 150);
        c->text_disabled = DRAW_RGB(101, 101, 101);
        c->accent = DRAW_RGB(0, 122, 204);
        c->accent_text = DRAW_RGB(255, 255, 255);
        c->hover = DRAW_RGB(62, 62, 64);
        c->pressed = DRAW_RGB(0, 122, 204);
        c->selection = DRAW_RGB(38, 79, 120);
        c->popup = DRAW_RGB(27, 27, 28);
        c->popup_border = DRAW_RGB(63, 63, 70);
        c->popup_hover = DRAW_RGB(51, 51, 52);
        c->separator = DRAW_RGB(51, 51, 55);
        c->status_bar = DRAW_RGB(0, 122, 204);
        c->status_text = DRAW_RGB(255, 255, 255);
        c->close_hover = DRAW_RGB(232, 17, 35);
        c->backdrop = DRAW_RGBA(0, 0, 0, 110);
        c->button = DRAW_RGB(51, 51, 55);
        c->button_border = DRAW_RGB(85, 85, 85);
        c->focus = DRAW_RGB(0, 122, 204);
        c->selection_inactive = DRAW_RGB(63, 63, 70);
        c->scrollbar = DRAW_RGB(37, 37, 38);
        c->thumb = DRAW_RGB(77, 77, 80);
        c->thumb_hover = DRAW_RGB(158, 158, 158);
        c->tab_bar = DRAW_RGB(37, 37, 38);
        c->tab_active = DRAW_RGB(0, 122, 204);
        c->tab_active_inactive = DRAW_RGB(63, 63, 70);
        c->tab_text = DRAW_RGB(220, 220, 220);
        const u32 code[UI_CODE_COLORS] = { DRAW_RGB(220, 220, 220), DRAW_RGB(86, 156, 214),  DRAW_RGB(206, 145, 120),
                                           DRAW_RGB(106, 153, 85),  DRAW_RGB(181, 206, 168), DRAW_RGB(197, 134, 192),
                                           DRAW_RGB(78, 201, 176),  DRAW_RGB(220, 220, 170), DRAW_RGB(79, 193, 255),
                                           DRAW_RGB(184, 215, 163), DRAW_RGB(134, 198, 145), DRAW_RGB(156, 220, 254) };
        memcpy(c->code, code, sizeof(code));
        c->caret = DRAW_RGB(220, 220, 220);
        c->match = DRAW_RGB(101, 81, 30);
        c->line_number = DRAW_RGB(43, 145, 175);
    }
}

void ui_set_fonts(Ui* ui, const Font* text, f32 text_points, const Font* code, f32 code_points, const Font* icon) {
    ui->fonts[UI_FONT_UI] = text;
    ui->fonts[UI_FONT_CODE] = code ? code : text;
    ui->fonts[UI_FONT_ICON] = icon;
    ui->font_points[UI_FONT_UI] = text_points;
    ui->font_points[UI_FONT_CODE] = code_points;
    ui->font_points[UI_FONT_ICON] = 7.5f; // 10 px at 96 DPI, the size of Windows caption glyphs
}

static void ui_compute_metrics(UiMetrics* m, f32 s) {
    m->scale = s;
    m->padding = ui_round(8.0f * s);
    m->title_height = ui_round(32.0f * s);
    m->caption_button_width = ui_round(46.0f * s);
    m->menu_title_padding = ui_round(8.0f * s);
    m->popup_padding = ui_round(4.0f * s);
    m->popup_item_height = ui_round(24.0f * s);
    m->popup_min_width = ui_round(180.0f * s);
    m->separator_height = ui_round(9.0f * s);
    m->status_height = ui_round(22.0f * s);
    m->resize_border = ui_round(5.0f * s);
    m->border = MAX(1.0f, floorf(s));
    m->button_height = ui_round(26.0f * s);
    m->scrollbar_width = ui_round(14.0f * s);
    m->row_height = ui_round(22.0f * s);
    m->indent = ui_round(16.0f * s);
    m->icon_size = ui_round(16.0f * s);
    m->tab_height = ui_round(26.0f * s);
    m->splitter = ui_round(5.0f * s);
}

// ---------------------------------------------------------------------------
// Setup.

static u32 ui_table_size(u32 capacity) {
    u32 size = 16;
    while (size < capacity * 2) size <<= 1;
    return size;
}

u64 ui_memory_required(u32 state_capacity) {
    u64 table = ui_table_size(state_capacity);
    return table * (sizeof(u64) + sizeof(u32)) +
           (u64)state_capacity * (sizeof(UiState) + sizeof(UiId) + sizeof(u64)) + 6 * 64;
}

b32 ui_init(Ui* ui, Arena* arena, u32 state_capacity) {
    memset(ui, 0, sizeof(*ui));
    if (state_capacity == 0) return 0;
    u32 table = ui_table_size(state_capacity);
    UiStateTable* t = &ui->state;
    t->keys = ARENA_PUSH_ARRAY(arena, u64, table);
    t->slots = ARENA_PUSH_ARRAY(arena, u32, table);
    t->states = ARENA_PUSH_ARRAY(arena, UiState, state_capacity);
    t->slot_ids = ARENA_PUSH_ARRAY(arena, UiId, state_capacity);
    t->last_frame = ARENA_PUSH_ARRAY(arena, u64, state_capacity);
    if (!t->keys || !t->slots || !t->states || !t->slot_ids || !t->last_frame) {
        memset(ui, 0, sizeof(*ui));
        return 0;
    }
    t->mask = table - 1;
    t->capacity = state_capacity;
    ui_set_theme(ui, 0);
    ui->frame = 1;
    return 1;
}

u64 ui_viewport_memory_required(u32 hit_capacity) {
    return 2 * ((u64)hit_capacity * (sizeof(UiId) + sizeof(UiRect) + 2) + 4 * 64);
}

b32 ui_viewport_init(UiViewport* vp, Arena* arena, u32 hit_capacity) {
    memset(vp, 0, sizeof(*vp));
    for (u32 i = 0; i < 2; ++i) {
        UiHitList* h = &vp->hits[i];
        h->ids = ARENA_PUSH_ARRAY(arena, UiId, hit_capacity);
        h->rects = ARENA_PUSH_ARRAY(arena, UiRect, hit_capacity);
        h->layers = ARENA_PUSH_ARRAY(arena, u8, hit_capacity);
        h->flags = ARENA_PUSH_ARRAY(arena, u8, hit_capacity);
        if (!h->ids || !h->rects || !h->layers || !h->flags) {
            memset(vp, 0, sizeof(*vp));
            return 0;
        }
        h->capacity = hit_capacity;
    }
    ui_viewport_reset(vp);
    return 1;
}

void ui_viewport_reset(UiViewport* vp) {
    UiHitList hits[2] = { vp->hits[0], vp->hits[1] };
    memset(vp, 0, sizeof(*vp));
    for (u32 i = 0; i < 2; ++i) {
        vp->hits[i] = hits[i];
        vp->hits[i].count = 0;
    }
    vp->scale = 1.0f;
    vp->menu_bar_focus = -1;
    vp->menu_bar_open = -1;
    vp->dismissed_menu = -1;
    vp->active = 1;
}

// ---------------------------------------------------------------------------
// Ids.

static u64 ui_mix(u64 h) {
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31;
    return h;
}

static UiId ui_parent_id(const Ui* ui) {
    return ui->id_depth ? ui->id_stack[ui->id_depth - 1] : 0x9E3779B97F4A7C15ull;
}

UiId ui_id(Ui* ui, String label) {
    u64 h = 0xCBF29CE484222325ull ^ ui_parent_id(ui);
    for (u32 i = 0; i < label.len; ++i) {
        h ^= (u8)label.data[i];
        h *= 0x100000001B3ull;
    }
    h = ui_mix(h);
    return h ? h : 1;
}

UiId ui_id_int(Ui* ui, u64 value) {
    u64 h = ui_mix(ui_parent_id(ui) ^ ui_mix(value + 0x632BE59BD9B4E019ull));
    return h ? h : 1;
}

void ui_push_id(Ui* ui, UiId id) {
    if (ui->id_depth < UI_ID_STACK) ui->id_stack[ui->id_depth] = id;
    ++ui->id_depth;
}

void ui_pop_id(Ui* ui) {
    if (ui->id_depth) --ui->id_depth;
}

// ---------------------------------------------------------------------------
// Retained state.

static u32 ui_state_home(const UiStateTable* t, UiId id) {
    return (u32)(ui_mix(id) & t->mask);
}

static u32 ui_state_find(const UiStateTable* t, UiId id) {
    u32 i = ui_state_home(t, id);
    for (;;) {
        if (t->keys[i] == id) return i;
        if (t->keys[i] == 0) return INVALID_INDEX;
        i = (i + 1) & t->mask;
    }
}

static void ui_state_remove(UiStateTable* t, UiId id) {
    u32 hole = ui_state_find(t, id);
    if (hole == INVALID_INDEX) return;
    u32 j = hole;
    for (;;) {
        j = (j + 1) & t->mask;
        u64 k = t->keys[j];
        if (k == 0) break;
        u32 home = ui_state_home(t, k);
        b32 stays = hole <= j ? (home > hole && home <= j) : (home > hole || home <= j);
        if (stays) continue;
        t->keys[hole] = k;
        t->slots[hole] = t->slots[j];
        hole = j;
    }
    t->keys[hole] = 0;
}

UiState* ui_state(Ui* ui, UiId id, b32* created) {
    UiStateTable* t = &ui->state;
    if (created) *created = 0;
    if (id == 0 || t->capacity == 0) return 0;
    u32 bucket = ui_state_find(t, id);
    if (bucket != INVALID_INDEX) {
        u32 slot = t->slots[bucket];
        t->last_frame[slot] = ui->frame;
        return &t->states[slot];
    }
    u32 slot;
    if (t->count < t->capacity) {
        slot = t->count++;
    } else {
        // Reuse the entry untouched for the longest time (never one used in
        // this frame).
        slot = INVALID_INDEX;
        u64 oldest = ui->frame;
        for (u32 i = 0; i < t->capacity; ++i) {
            if (t->last_frame[i] < oldest) {
                oldest = t->last_frame[i];
                slot = i;
            }
        }
        if (slot == INVALID_INDEX) return 0;
        ui_state_remove(t, t->slot_ids[slot]);
    }
    u32 i = ui_state_home(t, id);
    while (t->keys[i] != 0) i = (i + 1) & t->mask;
    t->keys[i] = id;
    t->slots[i] = slot;
    t->slot_ids[slot] = id;
    t->last_frame[slot] = ui->frame;
    memset(&t->states[slot], 0, sizeof(UiState));
    if (created) *created = 1;
    return &t->states[slot];
}

// ---------------------------------------------------------------------------
// Hit testing.

static u32 ui_hit_index(const UiHitList* list, f32 x, f32 y) {
    u32 best = INVALID_INDEX;
    s32 best_layer = -1;
    for (u32 i = list->count; i-- > 0;) {
        if ((s32)list->layers[i] <= best_layer) continue;
        if (!ui_contains(list->rects[i], x, y)) continue;
        best = i;
        best_layer = list->layers[i];
    }
    return best;
}

UiId ui_hit_test(const UiViewport* vp, f32 x, f32 y, u8* out_flags, u8* out_layer) {
    // Between frames, the current list is the one the last frame built.
    const UiHitList* list = &vp->hits[vp->hit_current];
    u32 i = ui_hit_index(list, x, y);
    if (out_flags) *out_flags = i == INVALID_INDEX ? 0 : list->flags[i];
    if (out_layer) *out_layer = i == INVALID_INDEX ? 0 : list->layers[i];
    return i == INVALID_INDEX ? 0 : list->ids[i];
}

// ---------------------------------------------------------------------------
// Frames.

static f32 ui_font_pixels(const Ui* ui, u32 font, f32 scale) {
    return ui->font_points[font] * 96.0f / 72.0f * scale;
}

b32 ui_begin_frame(Ui* ui, UiViewport* vp, GlyphAtlas* atlas, Arena* scratch, Arena* frame_arena,
                   u32 quad_capacity) {
    if (!(vp->scale > 0.0f)) vp->scale = 1.0f;
    ++ui->frame;
    ui->vp = vp;
    ui->atlas = atlas;
    ui->scratch = scratch;
    ui->id_depth = 0;
    ui->layer = UI_LAYER_BASE;
    ui->in_menu = 0;
    ui->in_modal = 0;
    ui_compute_metrics(&ui->m, vp->scale);
    for (u32 i = 0; i < UI_FONT_COUNT; ++i) {
        const Font* font = ui->fonts[i] ? ui->fonts[i] : ui->fonts[UI_FONT_UI];
        if (font && (ui->fonts[i] || i != UI_FONT_ICON)) {
            draw_font_init(&ui->font[i], font, ui->fonts[i] ? i : (u32)UI_FONT_UI, ui_font_pixels(ui, i, vp->scale));
        } else {
            memset(&ui->font[i], 0, sizeof(ui->font[i]));
        }
    }

    u32 capacities[UI_LAYER_COUNT] = { quad_capacity - quad_capacity / 4, quad_capacity / 8, 0 };
    capacities[UI_LAYER_OVERLAY] = quad_capacity - capacities[0] - capacities[1];
    const u32 batches[UI_LAYER_COUNT] = { 2048, 256, 128 };
    for (u32 i = 0; i < UI_LAYER_COUNT; ++i) {
        if (!draw_list_init(&ui->layers[i], frame_arena, MAX(capacities[i], 16u), batches[i])) return 0;
        draw_begin(&ui->layers[i], atlas, scratch, (u32)vp->width, (u32)vp->height);
        ui->layer_lists[i] = &ui->layers[i];
    }

    // Hover comes from the last frame's geometry (what is on screen).
    UiHitList* previous = &vp->hits[vp->hit_current];
    vp->hit_current ^= 1;
    vp->hits[vp->hit_current].count = 0;
    vp->hot = 0;
    vp->hot_layer = 0;
    vp->hot_flags = 0;
    UiInput* input = &vp->input;
    if (input->mouse_inside) {
        u32 hit = ui_hit_index(previous, input->mouse_x, input->mouse_y);
        if (hit != INVALID_INDEX) {
            vp->hot = previous->ids[hit];
            vp->hot_layer = previous->layers[hit];
            vp->hot_flags = previous->flags[hit];
        }
    }
    vp->cursor = UI_CURSOR_ARROW;
    vp->needs_frame = 0;
    vp->modal_seen = 0;
    vp->dismissed_menu = -1;
    vp->tooltip_seen = 0;
    // A press hides the tooltip until the mouse rests again.
    if (input->buttons_pressed) vp->tooltip_id = 0;

    // A press outside the open popups closes them and goes nowhere else.
    const u8 any_button = (1 << UI_BUTTON_LEFT) | (1 << UI_BUTTON_RIGHT) | (1 << UI_BUTTON_MIDDLE);
    if (vp->popup_count > 0 && (input->buttons_pressed & any_button) && vp->hot_layer < UI_LAYER_POPUP) {
        vp->dismissed_menu = vp->menu_bar_open;
        ui_close_popups(ui);
        vp->menu_bar_focus = -1;
        input->buttons_pressed = 0;
        input->double_clicks = 0;
    }
    return 1;
}

static void ui_draw_tooltip(Ui* ui);

const DrawList* const* ui_end_frame(Ui* ui) {
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    if (ui->active && ui->active_viewport == vp && !(input->buttons_down & (1 << UI_BUTTON_LEFT))) {
        // The widget holding the mouse was not drawn when the button went up.
        ui->active = 0;
        ui->active_viewport = 0;
    }
    if (!vp->modal_seen) vp->modal = 0;
    if (vp->tooltip_seen) {
        ui_draw_tooltip(ui);
    } else {
        vp->tooltip_id = 0;
        vp->tooltip_text = str_make(0, 0);
    }
    // When this frame's geometry puts a different widget under the mouse, the
    // next frame shows a different hover state.
    if (input->mouse_inside) {
        u32 hit = ui_hit_index(&vp->hits[vp->hit_current], input->mouse_x, input->mouse_y);
        UiId hot = hit == INVALID_INDEX ? 0 : vp->hits[vp->hit_current].ids[hit];
        if (hot != vp->hot) vp->needs_frame = 1;
    }
    if (vp->defer_keys) {
        // Keep the unconsumed keys, in order, for the next frame.
        u32 kept = 0;
        for (u32 i = 0; i < input->key_count; ++i) {
            if (!input->keys[i].consumed) input->keys[kept++] = input->keys[i];
        }
        ui_input_clear_events(input);
        input->key_count = kept;
        vp->defer_keys = 0;
        if (kept) vp->needs_frame = 1;
    } else {
        ui_input_clear_events(input);
    }
    ui->layer = UI_LAYER_BASE;
    return ui->layer_lists;
}

// ---------------------------------------------------------------------------
// Drawing.

static DrawList* ui_list(Ui* ui) {
    return &ui->layers[ui->layer];
}

u32 ui_set_layer(Ui* ui, u32 layer) {
    u32 previous = ui->layer;
    if (layer < UI_LAYER_COUNT) ui->layer = layer;
    return previous;
}

static DrawRect ui_draw_rect(UiRect r) {
    UiRect s = ui_snap(r);
    DrawRect d;
    d.x0 = (s32)s.x0;
    d.y0 = (s32)s.y0;
    d.x1 = (s32)s.x1;
    d.y1 = (s32)s.y1;
    return d;
}

void ui_set_clip(Ui* ui, UiRect clip) {
    draw_set_clip(ui_list(ui), ui_draw_rect(clip));
}

void ui_reset_clip(Ui* ui) {
    draw_reset_clip(ui_list(ui));
}

void ui_fill(Ui* ui, UiRect r, u32 color) {
    UiRect s = ui_snap(r);
    draw_rect(ui_list(ui), s.x0, s.y0, s.x1, s.y1, color);
}

void ui_outline(Ui* ui, UiRect r, f32 thickness, u32 color) {
    UiRect s = ui_snap(r);
    f32 t = MAX(1.0f, ui_round(thickness));
    DrawList* list = ui_list(ui);
    draw_rect(list, s.x0, s.y0, s.x1, s.y0 + t, color);
    draw_rect(list, s.x0, s.y1 - t, s.x1, s.y1, color);
    draw_rect(list, s.x0, s.y0 + t, s.x0 + t, s.y1 - t, color);
    draw_rect(list, s.x1 - t, s.y0 + t, s.x1, s.y1 - t, color);
}

static const DrawFont* ui_font(Ui* ui, u32 font) {
    if (font >= UI_FONT_COUNT || !ui->font[font].font) font = UI_FONT_UI;
    return &ui->font[font];
}

f32 ui_text_width(Ui* ui, u32 font, String text) {
    const DrawFont* f = ui_font(ui, font);
    return f->font ? draw_text_width(f, text) : 0.0f;
}

u32 ui_text_hit(Ui* ui, u32 font, String text, f32 x) {
    const DrawFont* f = ui_font(ui, font);
    return f->font ? draw_text_hit(f, text, x) : 0;
}

static f32 ui_baseline(const DrawFont* f, UiRect r) {
    return ui_round(r.y0 + (ui_height(r) + f->ascent - f->descent) * 0.5f);
}

f32 ui_text(Ui* ui, u32 font, UiRect r, String text, u32 color, u32 align) {
    const DrawFont* f = ui_font(ui, font);
    if (!f->font) return r.x0;
    f32 x = r.x0;
    if (align != UI_ALIGN_LEFT) {
        f32 w = draw_text_width(f, text);
        x = align == UI_ALIGN_CENTER ? r.x0 + (ui_width(r) - w) * 0.5f : r.x1 - w;
        x = ui_round(x);
    }
    return draw_text(ui_list(ui), f, x, ui_baseline(f, r), text, color);
}

f32 ui_text_vertical(Ui* ui, u32 font, UiRect r, String text, u32 color) {
    const DrawFont* f = ui_font(ui, font);
    if (!f->font) return r.y0;
    // Glyphs reach `ascent` right of the baseline and `descent` left of it.
    f32 baseline = ui_round(r.x0 + (ui_width(r) - f->ascent - f->descent) * 0.5f + f->descent);
    return draw_text_vertical(ui_list(ui), f, baseline, r.y0, text, color);
}

// Copies a label without its '&' markers ("&&" stays a literal '&') and
// reports the position of the mnemonic character.
static String ui_strip_label(String label, char* buffer, u32 capacity, u32* mnemonic) {
    u32 n = 0;
    *mnemonic = INVALID_INDEX;
    for (u32 i = 0; i < label.len && n < capacity; ++i) {
        char c = label.data[i];
        if (c == '&' && i + 1 < label.len) {
            ++i;
            c = label.data[i];
            if (c != '&' && *mnemonic == INVALID_INDEX) *mnemonic = n;
        }
        buffer[n++] = c;
    }
    return str_make(buffer, n);
}

f32 ui_label_width(Ui* ui, u32 font, String label) {
    char buffer[256];
    u32 mnemonic;
    return ui_text_width(ui, font, ui_strip_label(label, buffer, sizeof(buffer), &mnemonic));
}

f32 ui_label(Ui* ui, u32 font, UiRect r, String label, u32 color, u32 align, b32 underline) {
    char buffer[256];
    u32 mnemonic;
    String text = ui_strip_label(label, buffer, sizeof(buffer), &mnemonic);
    const DrawFont* f = ui_font(ui, font);
    if (!f->font) return 0.0f;
    f32 w = draw_text_width(f, text);
    f32 x = align == UI_ALIGN_LEFT ? r.x0 : align == UI_ALIGN_CENTER ? r.x0 + (ui_width(r) - w) * 0.5f : r.x1 - w;
    x = ui_round(x);
    f32 baseline = ui_baseline(f, r);
    draw_text(ui_list(ui), f, x, baseline, text, color);
    if (underline && mnemonic != INVALID_INDEX) {
        f32 before = draw_text_width(f, str_make(text.data, mnemonic));
        u32 next = mnemonic;
        utf8_next(text, &next);
        f32 glyph = draw_text_width(f, str_make(text.data + mnemonic, next - mnemonic));
        f32 y = baseline + MAX(1.0f, ui_round(f->descent * 0.5f));
        ui_fill(ui, ui_rect(x + before, y, x + before + glyph, y + ui->m.border), color);
    }
    return w;
}

static u32 ui_encode_utf8(u32 cp, char* out) {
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

// A diagonal stroke of `steps` square dots, `size` pixels each.
static void ui_dots(Ui* ui, f32 x, f32 y, f32 dx, f32 dy, u32 steps, f32 size, u32 color) {
    for (u32 i = 0; i < steps; ++i) {
        f32 px = ui_round(x + dx * (f32)i);
        f32 py = ui_round(y + dy * (f32)i);
        draw_rect(ui_list(ui), px, py, px + size, py + size, color);
    }
}

void ui_icon(Ui* ui, UiRect r, u32 icon, u32 color) {
    const DrawFont* f = &ui->font[UI_FONT_ICON];
    if (f->font && font_glyph_index(f->font, icon) != 0) {
        char utf8[4];
        String text = str_make(utf8, ui_encode_utf8(icon, utf8));
        f32 w = draw_text_width(f, text);
        draw_text(ui_list(ui), f, ui_round(r.x0 + (ui_width(r) - w) * 0.5f), ui_baseline(f, r), text, color);
        return;
    }
    // Simple shapes when the symbol font is missing.
    f32 s = ui->m.scale;
    f32 t = ui->m.border;
    f32 size = ui_round(10.0f * s);
    f32 x = ui_round(r.x0 + (ui_width(r) - size) * 0.5f);
    f32 y = ui_round(r.y0 + (ui_height(r) - size) * 0.5f);
    switch (icon) {
    case UI_ICON_MINIMIZE:
        ui_fill(ui, ui_rect(x, y + size * 0.5f, x + size, y + size * 0.5f + t), color);
        break;
    case UI_ICON_MAXIMIZE:
        ui_outline(ui, ui_rect(x, y, x + size, y + size), t, color);
        break;
    case UI_ICON_RESTORE: {
        f32 o = ui_round(2.0f * s);
        ui_outline(ui, ui_rect(x, y + o, x + size - o, y + size), t, color);
        ui_fill(ui, ui_rect(x + o, y, x + size, y + t), color);
        ui_fill(ui, ui_rect(x + size - t, y, x + size, y + size - o), color);
        break;
    }
    case UI_ICON_CLOSE: {
        u32 steps = (u32)size;
        ui_dots(ui, x, y, 1.0f, 1.0f, steps, t, color);
        ui_dots(ui, x + size - t, y, -1.0f, 1.0f, steps, t, color);
        break;
    }
    case UI_ICON_CHEVRON_RIGHT: {
        f32 half = ui_round(size * 0.4f);
        ui_dots(ui, x + size * 0.3f, y + size * 0.5f - half, 1.0f, 1.0f, (u32)half + 1, t, color);
        ui_dots(ui, x + size * 0.3f, y + size * 0.5f + half, 1.0f, -1.0f, (u32)half + 1, t, color);
        break;
    }
    case UI_ICON_CHEVRON_DOWN: {
        f32 half = ui_round(size * 0.4f);
        ui_dots(ui, x + size * 0.5f - half, y + size * 0.3f, 1.0f, 1.0f, (u32)half + 1, t, color);
        ui_dots(ui, x + size * 0.5f + half, y + size * 0.3f, -1.0f, 1.0f, (u32)half + 1, t, color);
        break;
    }
    case UI_ICON_PIN: {
        // A pin standing up: head, bar and needle.
        f32 mid = ui_round(x + size * 0.5f);
        ui_outline(ui, ui_rect(mid - size * 0.25f, y, mid + size * 0.25f, y + size * 0.5f), t, color);
        ui_fill(ui, ui_rect(x + size * 0.1f, y + size * 0.5f, x + size * 0.9f, y + size * 0.5f + t), color);
        ui_fill(ui, ui_rect(mid - t * 0.5f, y + size * 0.5f, mid + t * 0.5f, y + size), color);
        break;
    }
    case UI_ICON_UNPIN: {
        // The pin lying down, needle to the left.
        f32 mid = ui_round(y + size * 0.5f);
        ui_outline(ui, ui_rect(x + size * 0.5f, mid - size * 0.25f, x + size, mid + size * 0.25f), t, color);
        ui_fill(ui, ui_rect(x + size * 0.5f - t, y + size * 0.1f, x + size * 0.5f, y + size * 0.9f), color);
        ui_fill(ui, ui_rect(x, mid - t * 0.5f, x + size * 0.5f, mid + t * 0.5f), color);
        break;
    }
    case UI_ICON_SWITCH: {
        // An arrow pointing right above one pointing left.
        f32 head = ui_round(size * 0.3f);
        f32 top = y + head;
        f32 bottom = y + size - head - t;
        f32 tip = x + size - t;
        ui_fill(ui, ui_rect(x, top, x + size, top + t), color);
        ui_dots(ui, tip - head, top - head, 1.0f, 1.0f, (u32)head + 1, t, color);
        ui_dots(ui, tip - head, top + head, 1.0f, -1.0f, (u32)head + 1, t, color);
        ui_fill(ui, ui_rect(x, bottom, x + size, bottom + t), color);
        ui_dots(ui, x + head, bottom - head, -1.0f, 1.0f, (u32)head + 1, t, color);
        ui_dots(ui, x + head, bottom + head, -1.0f, -1.0f, (u32)head + 1, t, color);
        break;
    }
    case UI_ICON_CHECK: {
        f32 third = ui_round(size / 3.0f);
        ui_dots(ui, x, y + size * 0.5f, 1.0f, 1.0f, (u32)third + 1, t, color);
        ui_dots(ui, x + third, y + size * 0.5f + third, 1.0f, -1.0f, (u32)(2.0f * third) + 1, t, color);
        break;
    }
    default:
        ui_outline(ui, ui_rect(x, y, x + size, y + size), t, color);
        break;
    }
}

// ---------------------------------------------------------------------------
// Interaction.

void ui_register_hit(Ui* ui, UiId id, UiRect r, u8 flags) {
    UiViewport* vp = ui->vp;
    UiHitList* list = &vp->hits[vp->hit_current];
    if (list->count >= list->capacity) return;
    // Parts hidden by the current clip rectangle cannot be hit.
    DrawRect clip = ui_list(ui)->clip;
    UiRect visible = ui_intersect(r, ui_rect((f32)clip.x0, (f32)clip.y0, (f32)clip.x1, (f32)clip.y1));
    if (ui_width(visible) <= 0.0f || ui_height(visible) <= 0.0f) return;
    u32 i = list->count++;
    list->ids[i] = id;
    list->rects[i] = visible;
    list->layers[i] = (u8)ui->layer;
    list->flags[i] = flags;
}

UiResponse ui_interact(Ui* ui, UiId id, UiRect r, u8 flags) {
    UiResponse response;
    memset(&response, 0, sizeof(response));
    ui_register_hit(ui, id, r, flags);
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    const u8 left = 1 << UI_BUTTON_LEFT;
    b32 over = vp->hot == id;
    response.hovered = over && (ui->active == 0 || ui->active == id);
    if (response.hovered && (input->buttons_pressed & left)) {
        ui->active = id;
        ui->active_viewport = vp;
        ui->press_x = input->mouse_x;
        ui->press_y = input->mouse_y;
        response.pressed = 1;
        response.double_clicked = (input->double_clicks & left) != 0;
    }
    if (ui->active == id) {
        response.held = 1;
        if (input->buttons_released & left) {
            response.clicked = over;
            response.held = 0;
            ui->active = 0;
            ui->active_viewport = 0;
        }
    }
    if (over && (input->buttons_released & (1 << UI_BUTTON_RIGHT))) response.right_clicked = 1;
    return response;
}

void ui_tooltip(Ui* ui, UiId id, String text) {
    UiViewport* vp = ui->vp;
    UiInput* input = &vp->input;
    if (id == 0 || text.len == 0 || vp->hot != id || !input->mouse_inside || input->buttons_down || ui->active) {
        return;
    }
    if (vp->tooltip_id != id) {
        // A new tooltip waits for the mouse to rest, unless one shows already.
        if (vp->tooltip_id == 0 && !input->mouse_rested) return;
        // Moving between the parts of one widget that share the text (a tab
        // and its close button) keeps the box where it is. The old text is
        // only compared, never read: its owner may have freed it.
        b32 same_text = vp->tooltip_id != 0 && vp->tooltip_text.data == text.data && vp->tooltip_text.len == text.len;
        if (!same_text) {
            vp->tooltip_x = input->mouse_x;
            vp->tooltip_y = input->mouse_y;
        }
        vp->tooltip_id = id;
    }
    vp->tooltip_text = text;
    vp->tooltip_seen = 1;
}

// Draws the frame's tooltip in the overlay layer, under the mouse (above it
// when there is no room below), kept inside the viewport.
static void ui_draw_tooltip(Ui* ui) {
    UiViewport* vp = ui->vp;
    const UiMetrics* m = &ui->m;
    u32 previous = ui_set_layer(ui, UI_LAYER_OVERLAY);
    ui_reset_clip(ui);
    f32 pad = ui_round(4.0f * m->scale);
    f32 w = ui_text_width(ui, UI_FONT_UI, vp->tooltip_text) + 2.0f * pad;
    f32 h = m->popup_item_height;
    f32 x = vp->tooltip_x;
    f32 y = vp->tooltip_y + ui_round(20.0f * m->scale);   // below the cursor
    if (y + h > vp->height) y = vp->tooltip_y - h - ui_round(4.0f * m->scale);
    if (x + w > vp->width) x = vp->width - w;
    if (x < 0.0f) x = 0.0f;
    if (y < 0.0f) y = 0.0f;
    UiRect r = ui_snap(ui_rect(x, y, x + w, y + h));
    ui_fill(ui, r, ui->colors.popup);
    ui_outline(ui, r, m->border, ui->colors.popup_border);
    UiRect body = r;
    ui_cut_left(&body, pad);
    ui_cut_right(&body, pad);
    ui_set_clip(ui, body);
    ui_text(ui, UI_FONT_UI, body, vp->tooltip_text, ui->colors.text, UI_ALIGN_LEFT);
    ui_reset_clip(ui);
    ui_set_layer(ui, previous);
}

// Keys go to the open modal dialog first, then to open menus, and only then
// to everything else.
b32 ui_keys_available(const Ui* ui) {
    const UiViewport* vp = ui->vp;
    if (vp->modal && !ui->in_modal) return 0;
    if (!vp->modal && (vp->popup_count > 0 || vp->menu_bar_focus >= 0) && !ui->in_menu) return 0;
    return 1;
}

b32 ui_key(Ui* ui, u16 key, u8 modifiers) {
    if (!ui_keys_available(ui)) return 0;
    UiInput* input = &ui->vp->input;
    for (u32 i = 0; i < input->key_count; ++i) {
        UiKeyEvent* e = &input->keys[i];
        if (!e->consumed && e->key == key && e->modifiers == modifiers) {
            e->consumed = 1;
            return 1;
        }
    }
    return 0;
}

b32 ui_key_any(Ui* ui, u16 key, u8* modifiers) {
    if (!ui_keys_available(ui)) return 0;
    UiInput* input = &ui->vp->input;
    for (u32 i = 0; i < input->key_count; ++i) {
        UiKeyEvent* e = &input->keys[i];
        if (!e->consumed && e->key == key) {
            e->consumed = 1;
            if (modifiers) *modifiers = e->modifiers;
            return 1;
        }
    }
    return 0;
}

UiKeyEvent* ui_next_key(Ui* ui) {
    if (!ui_keys_available(ui)) return 0;
    UiInput* input = &ui->vp->input;
    for (u32 i = 0; i < input->key_count; ++i) {
        if (!input->keys[i].consumed) return &input->keys[i];
    }
    return 0;
}

void ui_defer_keys(Ui* ui) {
    ui->vp->defer_keys = 1;
}
