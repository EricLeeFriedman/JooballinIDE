// ui_tests.cpp - tests for the immediate-mode UI core (every platform).
//
// They drive the UI with input events frame by frame, the way the platform
// layer does, and check what users rely on: clicks land on what is on screen,
// held widgets keep the mouse, popups and dialogs take input before what is
// below them, menus work with the mouse and the keyboard like Windows menus,
// window chrome answers non-client hit tests, and frames neither allocate nor
// change their memory use once nothing changes. Golden images pin down what
// menus and dialogs look like.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "base/arena.h"
#include "base/platform.h"
#include "render/render_cpu.h"
#include "ui/ui.h"
#include "ui/ui_dock.h"
#include "ui/ui_completion.h"
#include "ui/ui_create.h"
#include "ui/ui_editor.h"
#include "ui/ui_terminal.h"

#include "test_font.h"
#include "test_png.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                             \
    } while (0)

static Arena g_arena;
static u8 g_font_data[16384];
static Font g_font;

// A UI with one viewport, frame arenas and a glyph atlas.
struct Rig {
    Ui ui;
    UiViewport vp;
    GlyphAtlas atlas;
    Arena frames[2];
    Arena scratch;
    u32 frame_index;
    const DrawList* const* lists;
};

static void rig_init(Rig* rig, f32 width, f32 height) {
    memset(rig, 0, sizeof(*rig));
    CHECK(ui_init(&rig->ui, &g_arena, 256));
    CHECK(ui_viewport_init(&rig->vp, &g_arena, 1024));
    CHECK(glyph_atlas_init(&rig->atlas, &g_arena, 512, 512, 1024));
    for (u32 i = 0; i < 2; ++i) arena_init(&rig->frames[i], arena_push(&g_arena, MB(2), 64), MB(2), "frame");
    arena_init(&rig->scratch, arena_push(&g_arena, MB(2), 64), MB(2), "scratch");
    ui_set_fonts(&rig->ui, &g_font, 9.0f, &g_font, 10.0f, 0);
    rig->vp.width = width;
    rig->vp.height = height;
    rig->vp.scale = 1.0f;
    rig->vp.active = 1;
}

static Ui* rig_begin(Rig* rig) {
    rig->frame_index ^= 1;
    Arena* frame = &rig->frames[rig->frame_index];
    arena_reset(frame);
    glyph_atlas_begin_frame(&rig->atlas);
    CHECK(ui_begin_frame(&rig->ui, &rig->vp, &rig->atlas, &rig->scratch, frame, 8192));
    return &rig->ui;
}

static void rig_end(Rig* rig) {
    rig->lists = ui_end_frame(&rig->ui);
}

// Whether the last frame filled exactly `r` (to within half a pixel) with
// `color` on the base layer.
static b32 rig_filled(const Rig* rig, UiRect r, u32 color) {
    const DrawList* list = &rig->ui.layers[UI_LAYER_BASE];
    for (u32 i = 0; i < list->quad_count; ++i) {
        const DrawQuad* q = &list->quads[i];
        if (q->color != color) continue;
        if (fabsf(q->x0 - r.x0) <= 0.5f && fabsf(q->x1 - r.x1) <= 0.5f && fabsf(q->y0 - r.y0) <= 0.5f &&
            fabsf(q->y1 - r.y1) <= 0.5f) {
            return 1;
        }
    }
    return 0;
}

static void rig_move(Rig* rig, f32 x, f32 y) {
    ui_input_mouse_move(&rig->vp.input, x, y);
}

static void rig_press(Rig* rig, u32 button) {
    ui_input_button(&rig->vp.input, button, 1, 0);
}

static void rig_release(Rig* rig, u32 button) {
    ui_input_button(&rig->vp.input, button, 0, 0);
}

static void rig_key(Rig* rig, u16 key, u8 modifiers) {
    ui_input_key(&rig->vp.input, key, modifiers);
}

// ---------------------------------------------------------------------------
// Layout, ids and state

static void test_layout_cuts(void) {
    UiRect r = ui_rect(0.0f, 0.0f, 100.0f, 50.0f);
    UiRect left = ui_cut_left(&r, 30.0f);
    UiRect top = ui_cut_top(&r, 10.0f);
    UiRect right = ui_cut_right(&r, 20.0f);
    UiRect bottom = ui_cut_bottom(&r, 5.0f);
    CHECK(left.x0 == 0.0f && left.x1 == 30.0f && left.y1 == 50.0f);
    CHECK(top.x0 == 30.0f && top.y1 == 10.0f && top.x1 == 100.0f);
    CHECK(right.x0 == 80.0f && right.y0 == 10.0f);
    CHECK(bottom.y0 == 45.0f && bottom.x1 == 80.0f);
    CHECK(r.x0 == 30.0f && r.y0 == 10.0f && r.x1 == 80.0f && r.y1 == 45.0f);
    // Cuts larger than the rectangle take all of it; negative cuts nothing.
    UiRect all = ui_cut_left(&r, 1000.0f);
    CHECK(all.x1 == 80.0f && ui_width(r) == 0.0f);
    UiRect none = ui_cut_top(&r, -5.0f);
    CHECK(ui_height(none) == 0.0f);
    UiRect s = ui_shrink(ui_rect(0.0f, 0.0f, 10.0f, 10.0f), 8.0f);
    CHECK(ui_width(s) == 0.0f && s.x0 == 5.0f);
    UiRect i = ui_intersect(ui_rect(0.0f, 0.0f, 10.0f, 10.0f), ui_rect(5.0f, 20.0f, 15.0f, 30.0f));
    CHECK(ui_width(i) == 5.0f && ui_height(i) == 0.0f);
    UiRect snapped = ui_snap(ui_rect(0.4f, 0.6f, 9.5f, 10.49f));
    CHECK(snapped.x0 == 0.0f && snapped.y0 == 1.0f && snapped.x1 == 10.0f && snapped.y1 == 10.0f);
    CHECK(ui_contains(ui_rect(0.0f, 0.0f, 10.0f, 10.0f), 0.0f, 9.99f));
    CHECK(!ui_contains(ui_rect(0.0f, 0.0f, 10.0f, 10.0f), 10.0f, 5.0f));
}

static void test_ids(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 100.0f, 100.0f);
    Ui* ui = rig_begin(&rig);
    UiId a = ui_id(ui, STR("button"));
    CHECK(a != 0 && a == ui_id(ui, STR("button")));
    CHECK(a != ui_id(ui, STR("buttom")));
    ui_push_id(ui, ui_id(ui, STR("panel 1")));
    UiId inside = ui_id(ui, STR("button"));
    ui_pop_id(ui);
    ui_push_id(ui, ui_id(ui, STR("panel 2")));
    UiId other = ui_id(ui, STR("button"));
    ui_pop_id(ui);
    CHECK(inside != a && other != a && inside != other);
    CHECK(ui_id_int(ui, 1) != ui_id_int(ui, 2) && ui_id_int(ui, 0) != 0);
    CHECK(ui_id(ui, STR("")) != 0);
    rig_end(&rig);
    arena_restore(mark);
}

static void test_state_table(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Ui ui;
    CHECK(ui_init(&ui, &g_arena, 4));
    b32 created = 0;
    UiState* s = ui_state(&ui, 100, &created);
    CHECK(s && created && s->f[0] == 0.0f && s->i[3] == 0);
    s->i[0] = 7;
    CHECK(ui_state(&ui, 100, &created) == s && !created && s->i[0] == 7);
    CHECK(ui_state(&ui, 0, &created) == 0);
    ++ui.frame;
    ui_state(&ui, 101, 0);
    ++ui.frame;
    ui_state(&ui, 102, 0);
    ui_state(&ui, 103, 0);
    // Full: the least recently used entry (100) is reused, freshly zeroed.
    ++ui.frame;
    UiState* t = ui_state(&ui, 104, &created);
    CHECK(t && created && t->i[0] == 0);
    CHECK(ui_state(&ui, 101, &created) && !created);
    ui_state(&ui, 100, &created);
    CHECK(created);
    // Entries used in the current frame are never reused.
    ui_state(&ui, 102, 0);
    ui_state(&ui, 103, 0);
    ui_state(&ui, 104, 0);
    CHECK(ui_state(&ui, 105, &created) == 0);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Interaction

struct ButtonsResult {
    UiResponse a;
    UiResponse b;
};

static ButtonsResult build_buttons(Rig* rig) {
    Ui* ui = rig_begin(rig);
    ButtonsResult r;
    r.a = ui_interact(ui, ui_id(ui, STR("a")), ui_rect(10.0f, 10.0f, 60.0f, 30.0f), 0);
    r.b = ui_interact(ui, ui_id(ui, STR("b")), ui_rect(70.0f, 10.0f, 120.0f, 30.0f), 0);
    rig_end(rig);
    return r;
}

static void test_click_behavior(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 200.0f, 100.0f);
    rig_move(&rig, 20.0f, 20.0f);
    // Hover comes from the previous frame's geometry: nothing on frame one.
    ButtonsResult r = build_buttons(&rig);
    CHECK(!r.a.hovered);
    r = build_buttons(&rig);
    CHECK(r.a.hovered && !r.b.hovered);
    // A press and release in one frame is a click.
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    r = build_buttons(&rig);
    CHECK(r.a.pressed && r.a.clicked && !r.a.held && rig.ui.active == 0);
    // Press, hold over several frames, release: one click.
    rig_press(&rig, UI_BUTTON_LEFT);
    r = build_buttons(&rig);
    CHECK(r.a.pressed && r.a.held && !r.a.clicked);
    r = build_buttons(&rig);
    CHECK(!r.a.pressed && r.a.held);
    rig_release(&rig, UI_BUTTON_LEFT);
    r = build_buttons(&rig);
    CHECK(r.a.clicked && !r.a.held);
    r = build_buttons(&rig);
    CHECK(!r.a.clicked);
    // Press on a, drag onto b, release: no click anywhere; b is not hovered
    // while a holds the mouse.
    rig_press(&rig, UI_BUTTON_LEFT);
    r = build_buttons(&rig);
    rig_move(&rig, 80.0f, 20.0f);
    r = build_buttons(&rig);
    CHECK(r.a.held && !r.b.hovered);
    rig_release(&rig, UI_BUTTON_LEFT);
    r = build_buttons(&rig);
    CHECK(!r.a.clicked && !r.b.clicked && rig.ui.active == 0);
    r = build_buttons(&rig);
    CHECK(r.b.hovered);
    // Right clicks report on release; double clicks on the press.
    rig_press(&rig, UI_BUTTON_RIGHT);
    r = build_buttons(&rig);
    CHECK(!r.b.right_clicked);
    rig_release(&rig, UI_BUTTON_RIGHT);
    r = build_buttons(&rig);
    CHECK(r.b.right_clicked);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    r = build_buttons(&rig);
    CHECK(r.b.pressed && r.b.double_clicked);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_buttons(&rig);
    // A held widget that disappears releases the mouse when the button goes up.
    rig_press(&rig, UI_BUTTON_LEFT);
    build_buttons(&rig);
    CHECK(rig.ui.active != 0);
    rig_release(&rig, UI_BUTTON_LEFT);
    rig_begin(&rig);
    rig_end(&rig);
    CHECK(rig.ui.active == 0);
    // The mouse leaving the window clears hover.
    ui_input_mouse_leave(&rig.vp.input);
    build_buttons(&rig);
    r = build_buttons(&rig);
    CHECK(!r.a.hovered && !r.b.hovered);
    arena_restore(mark);
}

static void test_layers_and_clipping(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 200.0f, 100.0f);
    rig_move(&rig, 30.0f, 20.0f);
    UiResponse base, popup;
    memset(&base, 0, sizeof(base));
    memset(&popup, 0, sizeof(popup));
    for (u32 frame = 0; frame < 2; ++frame) {
        Ui* ui = rig_begin(&rig);
        // Drawn after the base button but in the popup layer: on top.
        u32 previous = ui_set_layer(ui, UI_LAYER_POPUP);
        popup = ui_interact(ui, ui_id(ui, STR("popup")), ui_rect(20.0f, 0.0f, 40.0f, 40.0f), 0);
        ui_set_layer(ui, previous);
        base = ui_interact(ui, ui_id(ui, STR("base")), ui_rect(0.0f, 0.0f, 100.0f, 100.0f), 0);
        rig_end(&rig);
    }
    CHECK(popup.hovered && !base.hovered);
    u8 layer = 0;
    CHECK(ui_hit_test(&rig.vp, 30.0f, 20.0f, 0, &layer) != 0 && layer == UI_LAYER_POPUP);
    // A clipped widget cannot be hit where it is hidden.
    rig_move(&rig, 150.0f, 50.0f);
    UiResponse clipped;
    memset(&clipped, 0, sizeof(clipped));
    for (u32 frame = 0; frame < 2; ++frame) {
        Ui* ui = rig_begin(&rig);
        ui_set_clip(ui, ui_rect(0.0f, 0.0f, 120.0f, 100.0f));
        clipped = ui_interact(ui, ui_id(ui, STR("wide")), ui_rect(0.0f, 0.0f, 200.0f, 100.0f), 0);
        ui_reset_clip(ui);
        rig_end(&rig);
    }
    CHECK(!clipped.hovered);
    CHECK(ui_hit_test(&rig.vp, 150.0f, 50.0f, 0, 0) == 0);
    CHECK(ui_hit_test(&rig.vp, 100.0f, 50.0f, 0, 0) != 0);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Menus

enum {
    CMD_OPEN = 1,
    CMD_SAVE,
    CMD_EXIT,
    CMD_RECENT_A,
    CMD_RECENT_B,
    CMD_DISABLED,
    CMD_ZOOM,
    CMD_DARK,
    CMD_CUT,
};

static const UiMenuItem g_recent[] = {
    { STR("&alpha.sln"), STR(""), CMD_RECENT_A, 0, 0, 0 },
    { STR("&beta.sln"), STR(""), CMD_RECENT_B, 0, 0, 0 },
};
static const UiMenuItem g_file[] = {
    { STR("&Open"), STR("Ctrl+O"), CMD_OPEN, 0, 0, 0 },
    { STR("&Save"), STR("Ctrl+S"), CMD_SAVE, 0, 0, 0 },
    { STR(""), STR(""), 0, UI_MENU_SEPARATOR, 0, 0 },
    { STR("&Recent"), STR(""), 0, 0, g_recent, 2 },
    { STR("&Disabled"), STR(""), CMD_DISABLED, UI_MENU_DISABLED, 0, 0 },
    { STR("E&xit"), STR("Alt+F4"), CMD_EXIT, 0, 0, 0 },
};
static const UiMenuItem g_view[] = {
    { STR("&Zoom"), STR(""), CMD_ZOOM, 0, 0, 0 },
    { STR("&Dark"), STR(""), CMD_DARK, UI_MENU_CHECKED, 0, 0 },
};
static const UiMenu g_menus[] = {
    { STR("&File"), g_file, ARRAY_COUNT(g_file) },
    { STR("&View"), g_view, ARRAY_COUNT(g_view) },
};
static const UiMenuItem g_context[] = {
    { STR("Cu&t"), STR("Ctrl+X"), CMD_CUT, 0, 0, 0 },
    { STR("&Zoom"), STR(""), CMD_ZOOM, 0, 0, 0 },
};

struct ShellResult {
    u32 command;
    u32 action;
    UiResponse below;      // a widget under the menus
    b32 below_key;         // a base widget got the Down key
};

// Title bar (with the menu bar), a big widget below it and a context menu.
static ShellResult build_shell(Rig* rig) {
    Ui* ui = rig_begin(rig);
    ShellResult r;
    memset(&r, 0, sizeof(r));
    UiRect screen = ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height);
    UiRect title = ui_cut_top(&screen, ui->m.title_height);
    r.action = ui_title_bar(ui, title, STR("Title"), g_menus, ARRAY_COUNT(g_menus), &r.command);
    UiId below = ui_id(ui, STR("below"));
    r.below = ui_interact(ui, below, screen, 0);
    if (r.below.right_clicked) ui_open_context_menu(ui, below, rig->vp.input.mouse_x, rig->vp.input.mouse_y, 0);
    u32 context = ui_context_menu(ui, below, g_context, ARRAY_COUNT(g_context));
    if (context) r.command = context;
    r.below_key = ui_key(ui, UI_KEY_DOWN, 0);
    rig_end(rig);
    return r;
}

// Frames until the UI settles (hover follows new geometry).
static ShellResult settle(Rig* rig) {
    ShellResult r = build_shell(rig);
    for (u32 i = 0; i < 16 && rig->vp.needs_frame; ++i) r = build_shell(rig);
    return r;
}

// One key, one frame.
static ShellResult press_key(Rig* rig, u16 key, u8 modifiers) {
    rig_key(rig, key, modifiers);
    return build_shell(rig);
}

// Center of the hit rectangle registered last frame under `id`.
static b32 find_hit(Rig* rig, UiId id, f32* x, f32* y) {
    const UiHitList* list = &rig->vp.hits[rig->vp.hit_current];
    for (u32 i = 0; i < list->count; ++i) {
        if (list->ids[i] != id) continue;
        *x = 0.5f * (list->rects[i].x0 + list->rects[i].x1);
        *y = 0.5f * (list->rects[i].y0 + list->rects[i].y1);
        return 1;
    }
    return 0;
}

// The center of menu item `index` of popup `level`, from its last drawn rect.
static void popup_item_center(Rig* rig, u32 level, const UiMenuItem* items, u32 index, f32* x, f32* y) {
    const UiPopup* popup = &rig->vp.popups[level];
    const UiMetrics* m = &rig->ui.m;
    f32 top = popup->rect.y0 + m->popup_padding;
    for (u32 i = 0; i < index; ++i) top += (items[i].flags & UI_MENU_SEPARATOR) ? m->separator_height : m->popup_item_height;
    f32 height = (items[index].flags & UI_MENU_SEPARATOR) ? m->separator_height : m->popup_item_height;
    *x = 0.5f * (popup->rect.x0 + popup->rect.x1);
    *y = top + height * 0.5f;
}

// Moves and clicks; the next frame sees both (hover comes from the last
// frame's geometry at the new mouse position).
static void click(Rig* rig, f32 x, f32 y) {
    rig_move(rig, x, y);
    rig_press(rig, UI_BUTTON_LEFT);
    rig_release(rig, UI_BUTTON_LEFT);
}

static void test_menu_bar_with_the_mouse(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    settle(&rig);
    // Find the File title: the first menu bar hit.
    f32 fx = 0.0f, fy = 0.0f;
    rig_move(&rig, 0.0f, 0.0f);
    ShellResult r = build_shell(&rig);
    UiId bar = rig.vp.menu_bar_id;
    CHECK(find_hit(&rig, ui_id_int(&rig.ui, bar + 0), &fx, &fy));
    f32 vx = 0.0f, vy = 0.0f;
    CHECK(find_hit(&rig, ui_id_int(&rig.ui, bar + 1), &vx, &vy));
    CHECK(vx > fx && fy < rig.ui.m.title_height);

    click(&rig, fx, fy);
    r = settle(&rig);
    CHECK(rig.vp.menu_bar_open == 0 && rig.vp.popup_count == 1 && r.command == 0);
    // Hovering View switches menus while one is open.
    rig_move(&rig, vx, vy);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == 1);
    rig_move(&rig, fx, fy);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == 0);
    // Click Save.
    f32 ix, iy;
    popup_item_center(&rig, 0, g_file, 1, &ix, &iy);
    click(&rig, ix, iy);
    r = build_shell(&rig);
    CHECK(r.command == CMD_SAVE);
    CHECK(rig.vp.popup_count == 0 && rig.vp.menu_bar_open == -1);

    // The submenu opens on hover and its items fire.
    click(&rig, fx, fy);
    settle(&rig);
    popup_item_center(&rig, 0, g_file, 3, &ix, &iy);
    rig_move(&rig, ix, iy);
    settle(&rig);
    CHECK(rig.vp.popup_count == 2);
    f32 sx, sy;
    popup_item_center(&rig, 1, g_recent, 1, &sx, &sy);
    CHECK(sx > ix);
    click(&rig, sx, sy);
    r = build_shell(&rig);
    CHECK(r.command == CMD_RECENT_B && rig.vp.popup_count == 0);

    // Disabled items and separators do nothing.
    click(&rig, fx, fy);
    settle(&rig);
    popup_item_center(&rig, 0, g_file, 4, &ix, &iy);
    click(&rig, ix, iy);
    r = build_shell(&rig);
    CHECK(r.command == 0 && rig.vp.popup_count == 1);
    popup_item_center(&rig, 0, g_file, 2, &ix, &iy);
    click(&rig, ix, iy);
    r = build_shell(&rig);
    CHECK(r.command == 0 && rig.vp.popup_count == 1);

    // A click outside closes the menu and goes nowhere else.
    click(&rig, 600.0f, 300.0f);
    r = build_shell(&rig);
    CHECK(rig.vp.popup_count == 0 && !r.below.pressed && !r.below.clicked);
    // The next click reaches the widget.
    click(&rig, 600.0f, 300.0f);
    r = build_shell(&rig);
    CHECK(r.below.clicked);
    // Clicking the open menu's title closes it.
    click(&rig, fx, fy);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == 0);
    click(&rig, fx, fy);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == -1 && rig.vp.popup_count == 0);
    arena_restore(mark);
}

static void test_menu_bar_with_the_keyboard(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    settle(&rig);
    // Alt alone: keyboard mode on the first title; arrows move along the bar.
    press_key(&rig, UI_KEY_ALT, 0);
    CHECK(rig.vp.menu_bar_focus == 0 && rig.vp.menu_bar_open == -1);
    press_key(&rig, UI_KEY_RIGHT, 0);
    CHECK(rig.vp.menu_bar_focus == 1);
    press_key(&rig, UI_KEY_RIGHT, 0);
    CHECK(rig.vp.menu_bar_focus == 0);
    // Down opens with the first item highlighted; keys stay in the menu.
    ShellResult r = press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(rig.vp.menu_bar_open == 0 && rig.vp.popup_count == 1 && rig.vp.popups[0].highlight == 0);
    CHECK(!r.below_key);
    r = press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(rig.vp.popups[0].highlight == 1 && !r.below_key);
    // Down skips the separator and the disabled item and wraps around.
    press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(rig.vp.popups[0].highlight == 3);
    press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(rig.vp.popups[0].highlight == 5);
    press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(rig.vp.popups[0].highlight == 0);
    press_key(&rig, UI_KEY_UP, 0);
    CHECK(rig.vp.popups[0].highlight == 5);
    press_key(&rig, UI_KEY_UP, 0);
    CHECK(rig.vp.popups[0].highlight == 3);
    // Right on a submenu item opens it; Left closes it; Right elsewhere
    // moves to the next menu and Left back.
    press_key(&rig, UI_KEY_RIGHT, 0);
    CHECK(rig.vp.popup_count == 2 && rig.vp.popups[1].highlight == 0);
    press_key(&rig, UI_KEY_LEFT, 0);
    CHECK(rig.vp.popup_count == 1);
    press_key(&rig, UI_KEY_UP, 0);
    press_key(&rig, UI_KEY_RIGHT, 0);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == 1 && rig.vp.popup_count == 1);
    press_key(&rig, UI_KEY_LEFT, 0);
    settle(&rig);
    CHECK(rig.vp.menu_bar_open == 0);
    // Enter on a submenu item opens it; Enter in it chooses.
    press_key(&rig, UI_KEY_END, 0);
    press_key(&rig, UI_KEY_UP, 0);
    CHECK(rig.vp.popups[0].highlight == 3);
    press_key(&rig, UI_KEY_ENTER, 0);
    CHECK(rig.vp.popup_count == 2);
    press_key(&rig, UI_KEY_DOWN, 0);
    r = press_key(&rig, UI_KEY_ENTER, 0);
    CHECK(r.command == CMD_RECENT_B && rig.vp.popup_count == 0 && rig.vp.menu_bar_focus == -1);

    // Alt+mnemonic opens a menu; a letter chooses an item.
    press_key(&rig, 'V', UI_MOD_ALT);
    CHECK(rig.vp.menu_bar_open == 1);
    r = press_key(&rig, 'Z', 0);
    CHECK(r.command == CMD_ZOOM && rig.vp.popup_count == 0);
    // Escape closes the menu, a second one leaves keyboard mode.
    press_key(&rig, UI_KEY_ALT, 0);
    press_key(&rig, UI_KEY_ENTER, 0);
    CHECK(rig.vp.menu_bar_open == 0);
    press_key(&rig, UI_KEY_ESCAPE, 0);
    CHECK(rig.vp.menu_bar_open == -1 && rig.vp.menu_bar_focus == 0);
    press_key(&rig, UI_KEY_ESCAPE, 0);
    CHECK(rig.vp.menu_bar_focus == -1);
    // Keys reach the rest of the window again.
    r = press_key(&rig, UI_KEY_DOWN, 0);
    CHECK(r.below_key);
    // An unrelated key leaves keyboard mode and is swallowed.
    press_key(&rig, UI_KEY_ALT, 0);
    r = press_key(&rig, 'Q', 0);
    CHECK(rig.vp.menu_bar_focus == -1 && !r.below_key);
    // Alt while a menu is open closes everything.
    press_key(&rig, 'F', UI_MOD_ALT);
    CHECK(rig.vp.menu_bar_open == 0);
    press_key(&rig, UI_KEY_ALT, 0);
    CHECK(rig.vp.menu_bar_open == -1 && rig.vp.menu_bar_focus == -1 && rig.vp.popup_count == 0);
    // Keys typed together are handled in order across frames.
    rig_key(&rig, UI_KEY_ALT, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    r = settle(&rig);
    CHECK(rig.vp.menu_bar_open == 0 && rig.vp.popups[0].highlight == 1);
    // Enter closes the menu; the Down typed after it reaches the window.
    rig_key(&rig, UI_KEY_ENTER, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    r = build_shell(&rig);
    CHECK(r.command == CMD_SAVE && r.below_key);
    r = build_shell(&rig);
    CHECK(!r.below_key);
    arena_restore(mark);
}

static void test_context_menu(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    // Right click near the bottom right corner: the menu stays inside.
    rig_move(&rig, 630.0f, 395.0f);
    settle(&rig);
    rig_press(&rig, UI_BUTTON_RIGHT);
    rig_release(&rig, UI_BUTTON_RIGHT);
    settle(&rig);
    CHECK(rig.vp.popup_count == 1 && ui_context_menu_open(&rig.ui, ui_id(&rig.ui, STR("below"))));
    const UiPopup* popup = &rig.vp.popups[0];
    CHECK(popup->rect.x1 <= 640.0f && popup->rect.y1 <= 400.0f && popup->rect.x0 >= 0.0f);
    f32 x, y;
    popup_item_center(&rig, 0, g_context, 0, &x, &y);
    click(&rig, x, y);
    ShellResult r = build_shell(&rig);
    CHECK(r.command == CMD_CUT && rig.vp.popup_count == 0);
    // A right click elsewhere while open moves the menu there.
    rig_move(&rig, 100.0f, 100.0f);
    settle(&rig);
    rig_press(&rig, UI_BUTTON_RIGHT);
    rig_release(&rig, UI_BUTTON_RIGHT);
    settle(&rig);
    rig_move(&rig, 300.0f, 200.0f);
    settle(&rig);
    rig_press(&rig, UI_BUTTON_RIGHT);
    rig_release(&rig, UI_BUTTON_RIGHT);
    settle(&rig);
    CHECK(rig.vp.popup_count == 1 && rig.vp.popups[0].rect.x0 == 300.0f);
    // Escape closes it; keyboard-opened menus start highlighted.
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    settle(&rig);
    CHECK(rig.vp.popup_count == 0);
    Ui* ui = rig_begin(&rig);
    ui_open_context_menu(ui, ui_id(ui, STR("below")), 50.0f, 60.0f, 1);
    rig_end(&rig);
    settle(&rig);
    CHECK(rig.vp.popups[0].highlight == 0);
    press_key(&rig, UI_KEY_DOWN, 0);
    r = press_key(&rig, UI_KEY_ENTER, 0);
    CHECK(r.command == CMD_ZOOM);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Dialogs and chrome

struct DialogResult {
    u32 chosen;
    UiResponse below;
    b32 below_key;
};

static DialogResult build_dialog(Rig* rig, b32 show) {
    Ui* ui = rig_begin(rig);
    DialogResult r;
    memset(&r, 0, sizeof(r));
    r.below = ui_interact(ui, ui_id(ui, STR("below")), ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height), 0);
    r.below_key = ui_key(ui, 'A', 0);
    static const String buttons[] = { STR("Save"), STR("Discard"), STR("Cancel") };
    if (show) {
        r.chosen = ui_message_box(ui, ui_id(ui, STR("dialog")), STR("Unsaved"),
                                  STR("Save changes to aaa before closing?"), buttons, 3, 0);
    }
    rig_end(rig);
    return r;
}

static void test_message_box(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    rig_move(&rig, 10.0f, 10.0f);
    build_dialog(&rig, 1);
    // The backdrop takes the mouse and keys from everything below.
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    rig_key(&rig, 'A', 0);
    DialogResult r = build_dialog(&rig, 1);
    CHECK(!r.below.hovered && !r.below.clicked && !r.below_key && r.chosen == 0);
    CHECK(rig.vp.modal != 0);
    // Enter chooses the default, Escape the last button.
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_dialog(&rig, 1);
    CHECK(r.chosen == 1);
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    r = build_dialog(&rig, 1);
    CHECK(r.chosen == 3);
    // Tab and arrows move the focus.
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_TAB, 0);
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_RIGHT, 0);
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_TAB, UI_MOD_SHIFT);
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_dialog(&rig, 1);
    CHECK(r.chosen == 2);
    // Clicking a button: find "Discard" from the hit list.
    build_dialog(&rig, 1);
    f32 x, y;
    rig.ui.id_depth = 0;
    ui_push_id(&rig.ui, ui_id(&rig.ui, STR("dialog")));
    UiId discard = ui_id_int(&rig.ui, 1);
    ui_pop_id(&rig.ui);
    CHECK(find_hit(&rig, discard, &x, &y));
    click(&rig, x, y);
    r = build_dialog(&rig, 1);
    CHECK(r.chosen == 2);
    // Without the dialog, input reaches the window again.
    build_dialog(&rig, 0);
    CHECK(rig.vp.modal == 0);
    rig_key(&rig, 'A', 0);
    r = build_dialog(&rig, 0);
    CHECK(r.below_key);
    // Shown again, the dialog starts on its default button, not on the one
    // focused when it was last closed.
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_RIGHT, 0);
    build_dialog(&rig, 1);
    build_dialog(&rig, 0);
    build_dialog(&rig, 1);
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_dialog(&rig, 1);
    CHECK(r.chosen == 1);
    arena_restore(mark);
}

static void test_title_bar_hits(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    settle(&rig);
    const UiMetrics* m = &rig.ui.m;
    f32 y = m->title_height * 0.5f;
    f32 w = m->caption_button_width;
    u8 flags = 0;
    CHECK(ui_hit_test(&rig.vp, 640.0f - w * 0.5f, y, &flags, 0) != 0 && flags == UI_HIT_CLOSE);
    CHECK(ui_hit_test(&rig.vp, 640.0f - w * 1.5f, y, &flags, 0) != 0 && flags == UI_HIT_MAXIMIZE);
    CHECK(ui_hit_test(&rig.vp, 640.0f - w * 2.5f, y, &flags, 0) != 0 && flags == UI_HIT_MINIMIZE);
    CHECK(ui_hit_test(&rig.vp, 400.0f, y, &flags, 0) != 0 && flags == UI_HIT_CAPTION);
    f32 fx, fy;
    CHECK(find_hit(&rig, ui_id_int(&rig.ui, rig.vp.menu_bar_id), &fx, &fy));
    CHECK(ui_hit_test(&rig.vp, fx, fy, &flags, 0) != 0 && flags == 0);
    CHECK(ui_hit_test(&rig.vp, 300.0f, 300.0f, &flags, 0) != 0 && flags == 0);
    // Buttons act on click.
    click(&rig, 640.0f - w * 0.5f, y);
    ShellResult r = build_shell(&rig);
    CHECK(r.action == UI_CHROME_CLOSE);
    click(&rig, 640.0f - w * 1.5f, y);
    r = build_shell(&rig);
    CHECK(r.action == UI_CHROME_MAXIMIZE);
    rig.vp.maximized = 1;
    click(&rig, 640.0f - w * 1.5f, y);
    r = build_shell(&rig);
    CHECK(r.action == UI_CHROME_RESTORE);
    click(&rig, 640.0f - w * 2.5f, y);
    r = build_shell(&rig);
    CHECK(r.action == UI_CHROME_MINIMIZE);
    arena_restore(mark);
}

static void test_frames_settle_and_stay_constant(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    rig_move(&rig, 300.0f, 300.0f);
    settle(&rig);
    // Nothing changes: frames do not ask for more frames.
    build_shell(&rig);
    CHECK(!rig.vp.needs_frame);
    // Opening a menu asks for one more frame (hover follows the popup).
    rig_key(&rig, 'F', UI_MOD_ALT);
    build_shell(&rig);
    CHECK(rig.vp.needs_frame);
    settle(&rig);
    // Same frame again and again: same memory, no new glyphs, no heap.
    build_shell(&rig);
    u64 used = rig.frames[rig.frame_index].used;
    u32 rasterized = rig.atlas.stats.rasterized;
    u32 states = rig.ui.state.count;
    PlatformMemoryCounters before, after;
    platform_memory_counters(&before);
    for (u32 i = 0; i < 20; ++i) {
        build_shell(&rig);
        CHECK(rig.frames[rig.frame_index].used == used);
    }
    platform_memory_counters(&after);
    CHECK(rig.atlas.stats.rasterized == rasterized && rig.ui.state.count == states);
    CHECK(after.heap_bytes == before.heap_bytes);
    CHECK(!rig.vp.needs_frame);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Widgets

// A tree in pre-order: every node's children follow it.
#define TEST_TREE_MAX 2048

struct TestTree {
    u32 count;
    u32 parent[TEST_TREE_MAX];
    u32 depth[TEST_TREE_MAX];
    b32 expanded[TEST_TREE_MAX];
    b32 has_children[TEST_TREE_MAX];
    char labels[TEST_TREE_MAX][16];
    u32 rows[TEST_TREE_MAX];
    u32 row_count;
    u32 calls;            // row callbacks in the last frame
    DrawImage icon;
};

static void test_tree_add(TestTree* t, u32 parent, const char* label) {
    u32 i = t->count++;
    t->parent[i] = parent;
    t->depth[i] = parent == INVALID_INDEX ? 0 : t->depth[parent] + 1;
    t->expanded[i] = 0;
    t->has_children[i] = 0;
    if (parent != INVALID_INDEX) t->has_children[parent] = 1;
    snprintf(t->labels[i], sizeof(t->labels[i]), "%s", label);
}

static void test_tree_rows(TestTree* t) {
    static b32 visible[TEST_TREE_MAX];
    t->row_count = 0;
    for (u32 i = 0; i < t->count; ++i) {
        u32 p = t->parent[i];
        visible[i] = p == INVALID_INDEX || (visible[p] && t->expanded[p]);
        if (visible[i]) t->rows[t->row_count++] = i;
    }
}

static void test_tree_row(void* user, u32 row, UiTreeRow* out) {
    TestTree* t = (TestTree*)user;
    u32 node = t->rows[row];
    ++t->calls;
    out->label = str_cstr(t->labels[node]);
    out->icon = t->icon;
    out->depth = t->depth[node];
    out->flags = (t->has_children[node] ? (u32)UI_TREE_HAS_CHILDREN : 0u) | (t->expanded[node] ? (u32)UI_TREE_EXPANDED : 0u);
}

// Builds a frame with only the tree in `r`; applies toggles like an app.
static UiTreeResult build_tree(Rig* rig, TestTree* t, UiTreeView* view, UiRect r) {
    Ui* ui = rig_begin(rig);
    t->calls = 0;
    UiTreeResult result;
    ui_tree_view(ui, ui_id(ui, STR("tree")), r, view, t->row_count, test_tree_row, t, &result);
    rig_end(rig);
    if (result.toggled != INVALID_INDEX) {
        u32 node = t->rows[result.toggled];
        t->expanded[node] = !t->expanded[node];
        u32 selected = view->selected == INVALID_INDEX ? INVALID_INDEX : t->rows[view->selected];
        test_tree_rows(t);
        for (u32 i = 0; i < t->row_count; ++i) {
            if (t->rows[i] == selected) view->selected = i;
        }
    }
    return result;
}

static TestTree g_tree;

static void test_tree_view_large_list(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 300.0f, 220.0f);
    TestTree* t = &g_tree;
    memset(t, 0, sizeof(*t));
    for (u32 i = 0; i < 2000; ++i) {
        char label[16];
        snprintf(label, sizeof(label), "item %u", i);
        test_tree_add(t, INVALID_INDEX, label);
    }
    test_tree_rows(t);
    UiTreeView view;
    ui_tree_view_init(&view);
    UiRect r = ui_rect(0.0f, 0.0f, 300.0f, 220.0f);
    build_tree(&rig, t, &view, r);
    f32 row_h = rig.ui.m.row_height;
    u32 visible = (u32)(220.0f / row_h) + 1;
    // Only the rows on screen are described.
    CHECK(t->calls <= visible + 1);
    CHECK(view.selected == INVALID_INDEX);

    // A click selects the row under the mouse and takes the focus.
    click(&rig, 100.0f, row_h * 3.5f);
    UiTreeResult res = build_tree(&rig, t, &view, r);
    CHECK(res.selected == 3 && view.selected == 3 && res.activated == INVALID_INDEX);
    CHECK(ui_has_focus(&rig.ui, ui_id(&rig.ui, STR("tree"))));
    // Keys move the selection and keep it in view.
    rig_key(&rig, UI_KEY_DOWN, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(view.selected == 5 && res.selected == 5);
    rig_key(&rig, UI_KEY_END, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(view.selected == 1999);
    CHECK(view.scroll == 2000.0f * row_h - 220.0f);
    build_tree(&rig, t, &view, r);
    CHECK(t->calls <= visible + 1);
    rig_key(&rig, UI_KEY_HOME, 0);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 0 && view.scroll == 0.0f);
    u32 page = (u32)floorf(220.0f / row_h);
    rig_key(&rig, UI_KEY_PAGE_DOWN, 0);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == page);
    rig_key(&rig, UI_KEY_PAGE_UP, 0);
    rig_key(&rig, UI_KEY_UP, 0);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 0);
    // Keys with modifiers are left for shortcuts.
    rig_key(&rig, UI_KEY_DOWN, UI_MOD_CTRL);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 0);

    // The wheel scrolls three rows per notch, within bounds.
    rig_move(&rig, 100.0f, 100.0f);
    ui_input_wheel(&rig.vp.input, -2.0f, 0.0f);
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll == 6.0f * row_h);
    ui_input_wheel(&rig.vp.input, 10.0f, 0.0f);
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll == 0.0f);
    // Revealing a row scrolls just enough.
    view.reveal = 100;
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll == 101.0f * row_h - 220.0f);
    // Without the focus, keys go elsewhere.
    ui_set_focus(&rig.ui, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 0);

    // The scroll bar thumb drags the view.
    ui_set_focus(&rig.ui, ui_id(&rig.ui, STR("tree")));
    view.scroll = 0.0f;
    build_tree(&rig, t, &view, r);
    f32 bar_x = 300.0f - rig.ui.m.scrollbar_width * 0.5f;
    rig_move(&rig, bar_x, 5.0f);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll == 0.0f);
    rig_move(&rig, bar_x, 5.0f + 100.0f);
    build_tree(&rig, t, &view, r);
    f32 content = 2000.0f * row_h;
    f32 thumb = MAX(220.0f * 220.0f / content, 20.0f);
    f32 expected = 100.0f / (220.0f - thumb) * (content - 220.0f);
    CHECK(fabsf(view.scroll - expected) < 0.5f);
    // Far past the end it stops at the bottom.
    rig_move(&rig, bar_x, 1000.0f);
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll == content - 220.0f);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_tree(&rig, t, &view, r);
    // Pressing the track above the thumb pages up.
    rig_move(&rig, bar_x, 10.0f);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_tree(&rig, t, &view, r);
    CHECK(view.scroll < content - 220.0f - 100.0f);
    arena_restore(mark);
}

static void test_tree_view_expand_and_navigate(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 300.0f, 220.0f);
    TestTree* t = &g_tree;
    memset(t, 0, sizeof(*t));
    test_tree_add(t, INVALID_INDEX, "Solution");   // 0
    test_tree_add(t, 0, "Game");                    // 1
    test_tree_add(t, 1, "main.cpp");                // 2
    test_tree_add(t, 1, "game.h");                  // 3
    test_tree_add(t, 0, "Tools");                   // 4
    test_tree_add(t, 4, "tool.cs");                 // 5
    test_tree_rows(t);
    CHECK(t->row_count == 1);
    UiTreeView view;
    ui_tree_view_init(&view);
    UiRect r = ui_rect(0.0f, 0.0f, 300.0f, 220.0f);
    build_tree(&rig, t, &view, r);
    const UiMetrics* m = &rig.ui.m;
    f32 row_h = m->row_height;

    // A click on the chevron toggles; elsewhere on the row it only selects.
    click(&rig, m->padding * 0.5f + m->indent * 0.5f, row_h * 0.5f);
    UiTreeResult res = build_tree(&rig, t, &view, r);
    CHECK(res.toggled == 0 && res.selected == 0 && t->row_count == 3);
    click(&rig, 150.0f, row_h * 1.5f);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.toggled == INVALID_INDEX && res.selected == 1 && t->row_count == 3);
    // A double click on a row with children toggles it.
    rig_move(&rig, 150.0f, row_h * 1.5f);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.toggled == 1 && t->row_count == 5 && res.activated == INVALID_INDEX);
    // A double click on a leaf activates it.
    rig_move(&rig, 150.0f, row_h * 2.5f);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.activated == 2 && res.toggled == INVALID_INDEX && view.selected == 2);

    // Left on a leaf goes to the parent; Left on an expanded row collapses it.
    rig_key(&rig, UI_KEY_LEFT, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(view.selected == 1 && res.selected == 1);
    rig_key(&rig, UI_KEY_LEFT, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.toggled == 1 && t->row_count == 3 && view.selected == 1);
    // Right expands, then moves to the first child.
    rig_key(&rig, UI_KEY_RIGHT, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.toggled == 1 && t->row_count == 5);
    rig_key(&rig, UI_KEY_RIGHT, 0);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 2);
    // Keys typed after a toggle wait for the new rows.
    rig_key(&rig, UI_KEY_LEFT, 0);
    rig_key(&rig, UI_KEY_LEFT, 0);
    rig_key(&rig, UI_KEY_DOWN, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(view.selected == 1 && res.toggled == 1 && t->row_count == 3);
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 2 && t->rows[view.selected] == 4);
    // Enter activates; the Menu key asks for the context menu at the row.
    rig_key(&rig, UI_KEY_ENTER, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.activated == 2);
    rig_key(&rig, UI_KEY_MENU, 0);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.context == 2 && res.context_keyboard && res.context_y > 2.0f * row_h);
    // A right click selects the row and asks for its context menu there.
    click(&rig, 150.0f, row_h * 0.5f);
    build_tree(&rig, t, &view, r);
    rig_move(&rig, 120.0f, row_h * 1.5f);
    rig_press(&rig, UI_BUTTON_RIGHT);
    rig_release(&rig, UI_BUTTON_RIGHT);
    res = build_tree(&rig, t, &view, r);
    CHECK(res.context == 1 && !res.context_keyboard && res.context_x == 120.0f && view.selected == 1);
    // Rows that disappear take the selection with them.
    t->row_count = 1;
    build_tree(&rig, t, &view, r);
    CHECK(view.selected == 0);
    arena_restore(mark);
}

static void build_split_tabs(Rig* rig, f32* position, UiTab* tabs, u32 count, s32 active, UiTabResult* out) {
    Ui* ui = rig_begin(rig);
    UiRect splitter = ui_rect(*position, 30.0f, *position + 5.0f, 200.0f);
    ui_splitter(ui, ui_id(ui, STR("split")), splitter, 1, position, 50.0f, 300.0f);
    *out = ui_tab_bar(ui, ui_id(ui, STR("tabs")), ui_rect(0.0f, 0.0f, 400.0f, 30.0f), tabs, count, active, 1);
    rig_end(rig);
}

static void test_splitter_and_tabs(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 400.0f, 200.0f);
    f32 position = 150.0f;
    UiTab tabs[3];
    tabs[0].label = STR("first.cpp");
    tabs[1].label = STR("second.h");
    tabs[2].label = STR("third.txt");
    for (u32 i = 0; i < 3; ++i) {
        memset(&tabs[i].icon, 0, sizeof(tabs[i].icon));
        tabs[i].flags = i == 1 ? (u32)UI_TAB_DIRTY : 0u;
        tabs[i].key = i;
        tabs[i].tooltip = str_make(0, 0);
    }
    s32 active = 0;
    UiTabResult tab_result;
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    // Dragging the splitter moves it with the mouse, within its limits.
    rig_move(&rig, 152.0f, 100.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(rig.vp.cursor == UI_CURSOR_SIZE_WE);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    rig_move(&rig, 182.0f, 120.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(position == 180.0f);
    rig_move(&rig, 0.0f, 120.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(position == 50.0f && rig.vp.cursor == UI_CURSOR_SIZE_WE);
    rig_move(&rig, 399.0f, 120.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(position == 300.0f);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);

    // Tabs: a press selects, the close button and a middle click close.
    rig_move(&rig, 10.0f, 10.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    // The second tab starts after the first one's label and close button.
    f32 first_w = rig.ui.m.padding + ui_text_width(&rig.ui, UI_FONT_UI, tabs[0].label) + 28.0f;
    click(&rig, first_w + 10.0f, 10.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(tab_result.clicked == 1 && tab_result.closed == -1);
    active = 1;
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    rig_move(&rig, 10.0f, 10.0f);
    rig_press(&rig, UI_BUTTON_MIDDLE);
    rig_release(&rig, UI_BUTTON_MIDDLE);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(tab_result.closed == 0 && tab_result.clicked == -1);
    // The close button of the first tab appears on hover.
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    click(&rig, first_w - 14.0f, 14.0f);
    build_split_tabs(&rig, &position, tabs, 3, active, &tab_result);
    CHECK(tab_result.closed == 0 && tab_result.clicked == -1);
    // Too many tabs shrink to fit (down to a minimum width).
    UiTab many[8];
    for (u32 i = 0; i < 8; ++i) {
        many[i] = tabs[i % 3];
        many[i].key = i;
    }
    build_split_tabs(&rig, &position, many, 8, 7, &tab_result);
    const UiHitList* hits = &rig.vp.hits[rig.vp.hit_current];
    f32 right = 0.0f;
    for (u32 i = 0; i < hits->count; ++i) {
        if (hits->rects[i].y1 <= 30.0f) right = MAX(right, hits->rects[i].x1);
    }
    CHECK(right <= 400.0f && right > 380.0f);
    arena_restore(mark);
}

// The tooltip box the last frame drew (the popup-colored quad of the
// overlay layer); 0 when there is none.
static b32 rig_tooltip(const Rig* rig, UiRect* out) {
    const DrawList* list = &rig->ui.layers[UI_LAYER_OVERLAY];
    for (u32 i = 0; i < list->quad_count; ++i) {
        const DrawQuad* q = &list->quads[i];
        if (q->color != rig->ui.colors.popup) continue;
        *out = ui_rect(q->x0, q->y0, q->x1, q->y1);
        return 1;
    }
    return 0;
}

static void build_tabs(Rig* rig, UiTab* tabs, u32 count, UiTabResult* out) {
    Ui* ui = rig_begin(rig);
    *out = ui_tab_bar(ui, ui_id(ui, STR("tabs")), ui_rect(0.0f, 0.0f, rig->vp.width, 30.0f), tabs, count, 0, 1);
    rig_end(rig);
}

static void test_tab_tooltip(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 400.0f, 200.0f);
    UiTab tabs[3];
    memset(tabs, 0, sizeof(tabs));
    tabs[0].label = STR("a.cpp");
    tabs[0].tooltip = STR("C:\\src\\a.cpp");
    tabs[1].label = STR("b.h");
    tabs[1].tooltip = STR("C:\\src\\include\\deeper\\b.h");
    tabs[2].label = STR("Details");   // no file: no tooltip
    for (u32 i = 0; i < 3; ++i) tabs[i].key = i;
    UiTabResult result;
    UiRect box = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    // Tabs are as wide as their label and close button, 64 pixels at least.
    f32 first_w = roundf(MAX(rig.ui.m.padding + ui_text_width(&rig.ui, UI_FONT_UI, tabs[0].label) + 28.0f, 64.0f));
    f32 second_w = roundf(MAX(rig.ui.m.padding + ui_text_width(&rig.ui, UI_FONT_UI, tabs[1].label) + 28.0f, 64.0f));
    f32 pad = 8.0f;   // 4 pixels each side at scale 1

    // Hovering alone shows nothing: the tooltip waits for the mouse to rest.
    rig_move(&rig, 10.0f, 10.0f);
    build_tabs(&rig, tabs, 3, &result);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    // Once it rests, the full path shows in a box under the mouse.
    ui_input_mouse_rest(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &box));
    CHECK(box.x0 == 10.0f && box.y0 >= 30.0f && box.y0 <= 40.0f);
    CHECK(fabsf(ui_width(box) - (ui_text_width(&rig.ui, UI_FONT_UI, tabs[0].tooltip) + pad)) <= 1.0f);
    // Small moves over the same tab keep it, in place.
    rig_move(&rig, 14.0f, 12.0f);
    build_tabs(&rig, tabs, 3, &result);
    UiRect kept = ui_rect(0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(rig_tooltip(&rig, &kept) && kept.x0 == box.x0 && kept.y0 == box.y0);
    // Over the tab's close button it stays too.
    rig_move(&rig, first_w - 14.0f, 14.0f);
    build_tabs(&rig, tabs, 3, &result);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &kept) && kept.x0 == box.x0);
    // While it shows, moving to the next tab shows that tab's path at once.
    rig_move(&rig, first_w + 10.0f, 10.0f);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &box));
    CHECK(fabsf(ui_width(box) - (ui_text_width(&rig.ui, UI_FONT_UI, tabs[1].tooltip) + pad)) <= 1.0f);
    CHECK(fabsf(box.x0 - (first_w + 10.0f)) <= 0.5f);
    // A tab without a path shows none, and ends the tooltip.
    rig_move(&rig, first_w + second_w + 10.0f, 10.0f);
    build_tabs(&rig, tabs, 3, &result);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    ui_input_mouse_rest(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    // Back on a tab, it waits for a rest again.
    rig_move(&rig, 10.0f, 10.0f);
    build_tabs(&rig, tabs, 3, &result);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    // Leaving the bar hides it.
    ui_input_mouse_rest(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &box));
    rig_move(&rig, 10.0f, 100.0f);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    ui_input_mouse_leave(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    // A press hides it, and it stays hidden until the mouse rests again.
    rig_move(&rig, 10.0f, 10.0f);
    build_tabs(&rig, tabs, 3, &result);
    ui_input_mouse_rest(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &box));
    rig_press(&rig, UI_BUTTON_LEFT);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(result.clicked == 0 && !rig_tooltip(&rig, &box));
    rig_release(&rig, UI_BUTTON_LEFT);
    build_tabs(&rig, tabs, 3, &result);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(!rig_tooltip(&rig, &box));
    ui_input_mouse_rest(&rig.vp.input);
    build_tabs(&rig, tabs, 3, &result);
    CHECK(rig_tooltip(&rig, &box));
    arena_restore(mark);

    // A path wider than the room to its right stays inside the window; with
    // no room below the mouse, the box goes above it.
    mark = arena_mark(&g_arena);
    Rig narrow;
    rig_init(&narrow, 120.0f, 40.0f);
    rig_move(&narrow, 60.0f, 10.0f);
    build_tabs(&narrow, tabs, 2, &result);
    build_tabs(&narrow, tabs, 2, &result);
    ui_input_mouse_rest(&narrow.vp.input);
    build_tabs(&narrow, tabs, 2, &result);
    CHECK(rig_tooltip(&narrow, &box));
    CHECK(box.x0 >= 0.0f && box.x1 <= 120.0f && box.y0 >= 0.0f && box.y1 <= 40.0f);
    arena_restore(mark);
}

// A clipboard for the tests.
static char g_clipboard[256];

static String test_clipboard_get(void* user, Arena* arena) {
    (void)user;
    u32 n = (u32)strlen(g_clipboard);
    char* copy = (char*)arena_push(arena, n, 1);
    if (copy) memcpy(copy, g_clipboard, n);
    return str_make(copy, copy ? n : 0);
}

static void test_clipboard_set(void* user, String text) {
    (void)user;
    u32 n = MIN(text.len, (u32)sizeof(g_clipboard) - 1);
    memcpy(g_clipboard, text.data, n);
    g_clipboard[n] = 0;
}

static u32 build_field(Rig* rig, UiTextField* field) {
    Ui* ui = rig_begin(rig);
    u32 result = ui_text_field(ui, ui_id(ui, STR("field")), ui_rect(10.0f, 10.0f, 210.0f, 36.0f), field, STR("Type"));
    rig_end(rig);
    return result;
}

static void type_text(Rig* rig, const char* text) {
    for (const char* c = text; *c; ++c) ui_input_char(&rig->vp.input, (u8)*c);
}

static void test_text_field(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 300.0f, 100.0f);
    rig.ui.clipboard_get = test_clipboard_get;
    rig.ui.clipboard_set = test_clipboard_set;
    char buffer[16];
    UiTextField field;
    ui_text_field_init(&field, buffer, sizeof(buffer));
    // Without the focus typing goes nowhere; a click gives the focus.
    type_text(&rig, "x");
    CHECK(build_field(&rig, &field) == 0 && field.length == 0);
    click(&rig, 50.0f, 20.0f);
    build_field(&rig, &field);
    CHECK(ui_has_focus(&rig.ui, ui_id(&rig.ui, STR("field"))) && rig.vp.cursor == UI_CURSOR_TEXT);
    type_text(&rig, "hello world");
    CHECK(build_field(&rig, &field) == UI_TEXT_CHANGED);
    CHECK(ui_text_field_string(&field) == STR("hello world") && field.cursor == 11 && field.anchor == 11);
    // Keys and characters apply in the order they were typed.
    rig_key(&rig, UI_KEY_BACKSPACE, UI_MOD_CTRL);
    type_text(&rig, "there");
    rig_key(&rig, UI_KEY_HOME, 0);
    type_text(&rig, ">");
    build_field(&rig, &field);
    CHECK(ui_text_field_string(&field) == STR(">hello there"));
    // Shift selects; typing replaces the selection.
    rig_key(&rig, UI_KEY_RIGHT, UI_MOD_CTRL | UI_MOD_SHIFT);
    build_field(&rig, &field);
    CHECK(field.anchor == 1 && field.cursor == 7);
    type_text(&rig, "hi ");
    build_field(&rig, &field);
    CHECK(ui_text_field_string(&field) == STR(">hi there"));
    // Copy, cut and paste through the clipboard; the buffer limits the text.
    rig_key(&rig, 'A', UI_MOD_CTRL);
    rig_key(&rig, 'C', UI_MOD_CTRL);
    rig_key(&rig, UI_KEY_END, 0);
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_field(&rig, &field);
    CHECK(strcmp(g_clipboard, ">hi there") == 0);
    CHECK(ui_text_field_string(&field) == STR(">hi there>hi th") && field.length == sizeof(buffer) - 1);
    rig_key(&rig, UI_KEY_LEFT, UI_MOD_SHIFT);
    rig_key(&rig, UI_KEY_LEFT, UI_MOD_SHIFT);
    rig_key(&rig, 'X', UI_MOD_CTRL);
    build_field(&rig, &field);
    CHECK(strcmp(g_clipboard, "th") == 0 && ui_text_field_string(&field) == STR(">hi there>hi "));
    // Multi-byte characters move and delete as one.
    ui_text_field_set(&field, STR("a\xC3\xA9" "b"));
    CHECK(field.anchor == 0 && field.cursor == 4);
    rig_key(&rig, UI_KEY_END, 0);
    rig_key(&rig, UI_KEY_LEFT, 0);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_field(&rig, &field);
    CHECK(ui_text_field_string(&field) == STR("ab") && field.cursor == 1);
    rig_key(&rig, UI_KEY_DELETE, 0);
    build_field(&rig, &field);
    CHECK(ui_text_field_string(&field) == STR("a"));
    // Line breaks end a paste; Enter and Escape are reported.
    strcpy(g_clipboard, "one\r\ntwo");
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_field(&rig, &field);
    CHECK(ui_text_field_string(&field) == STR("aone"));
    rig_key(&rig, UI_KEY_ENTER, 0);
    CHECK(build_field(&rig, &field) == UI_TEXT_SUBMITTED);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    CHECK(build_field(&rig, &field) == UI_TEXT_CANCELLED);
    // Keys the field does not use stay for others.
    rig_key(&rig, UI_KEY_DOWN, 0);
    Ui* ui = rig_begin(&rig);
    ui_text_field(ui, ui_id(ui, STR("field")), ui_rect(10.0f, 10.0f, 210.0f, 36.0f), &field, STR(""));
    CHECK(ui_key(ui, UI_KEY_DOWN, 0));
    rig_end(&rig);
    // A double click selects a word; a click places the caret.
    ui_text_field_set(&field, STR("alpha beta"));
    rig_move(&rig, 12.0f + ui_text_width(&rig.ui, UI_FONT_UI, STR("alpha be")), 20.0f);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_field(&rig, &field);
    CHECK(field.anchor == 6 && field.cursor == 10);
    click(&rig, 12.0f + ui_text_width(&rig.ui, UI_FONT_UI, STR("al")) + 0.5f, 20.0f);
    build_field(&rig, &field);
    CHECK(field.anchor == 2 && field.cursor == 2);
    // Setting the field's own text selects it and keeps it.
    ui_text_field_set(&field, ui_text_field_string(&field));
    CHECK(ui_text_field_string(&field) == STR("alpha beta") && field.anchor == 0 && field.cursor == 10);
    // A long text scrolls to keep the caret visible.
    char long_buffer[256];
    UiTextField wide;
    ui_text_field_init(&wide, long_buffer, sizeof(long_buffer));
    ui_text_field_set(&wide, STR("the quick brown fox jumps over the lazy dog again and again"));
    wide.anchor = wide.cursor;
    build_field(&rig, &wide);
    CHECK(wide.scroll > 0.0f);
    rig_key(&rig, UI_KEY_HOME, 0);
    build_field(&rig, &wide);
    CHECK(wide.scroll == 0.0f);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// The New Blank Solution / Add New Project dialog

struct CreateResult {
    u32 action;
    UiResponse below;
    b32 below_key;
};

static CreateResult build_create(Rig* rig, UiCreateDialog* d) {
    static const String choices[] = { STR("Empty Project (C++)"), STR("Empty Project (C#)") };
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Add New Project");
    text.choice_label = STR("Template");
    text.choices = choices;
    text.choice_count = ARRAY_COUNT(choices);
    text.detail = STR("Creates C:\\src\\Game\\Game.vcxproj");
    Ui* ui = rig_begin(rig);
    CreateResult r;
    memset(&r, 0, sizeof(r));
    r.below = ui_interact(ui, ui_id(ui, STR("below")), ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height), 0);
    r.below_key = ui_key(ui, 'A', 0);
    if (d->open) r.action = ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text);
    rig_end(rig);
    return r;
}

static UiId create_part(Rig* rig, u64 part) {
    rig->ui.id_depth = 0;
    return ui_part_id(ui_id(&rig->ui, STR("create")), part);
}

static void test_create_dialog(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 700.0f, 420.0f);
    static UiCreateDialog d;
    UiId before = ui_id(&rig.ui, STR("explorer"));
    ui_set_focus(&rig.ui, before);
    ui_create_dialog_open(&d, STR("Project1"), STR("C:\\src"), 0);
    CreateResult r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_NONE && rig.vp.modal != 0 && d.open);
    // The name has the focus, selected: typing replaces it.
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_NAME)));
    type_text(&rig, "Game");
    build_create(&rig, &d);
    CHECK(ui_text_field_string(&d.name) == STR("Game"));
    // Nothing reaches the window below: keys, the mouse.
    rig_move(&rig, 5.0f, 5.0f);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    rig_key(&rig, 'A', 0);
    r = build_create(&rig, &d);
    CHECK(!r.below.hovered && !r.below.clicked && !r.below_key && r.action == UI_CREATE_NONE);
    // Tab moves to the location (selected), Shift+Tab back and on to the
    // choices, where Up and Down choose.
    rig_key(&rig, UI_KEY_TAB, 0);
    build_create(&rig, &d);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_LOCATION)));
    CHECK(d.location.anchor == 0 && d.location.cursor == d.location.length);
    CHECK(ui_text_field_string(&d.location) == STR("C:\\src"));
    rig_key(&rig, UI_KEY_TAB, UI_MOD_SHIFT);
    rig_key(&rig, UI_KEY_TAB, UI_MOD_SHIFT);
    build_create(&rig, &d);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_CHOICES)));
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_create(&rig, &d);
    CHECK(d.choice == 1);
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_create(&rig, &d);
    CHECK(d.choice == 1);
    rig_key(&rig, UI_KEY_UP, 0);
    build_create(&rig, &d);
    CHECK(d.choice == 0);
    // Enter asks to create; the caller keeps it open with a reason, which
    // goes away once a field changes.
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_OK && d.open);
    snprintf(d.error, sizeof(d.error), "A project named Game is already in the solution.");
    rig_key(&rig, UI_KEY_TAB, 0);
    build_create(&rig, &d);
    type_text(&rig, "Core");
    r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_NONE && d.error[0] == 0 && ui_text_field_string(&d.name) == STR("Core"));
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_OK);
    // The mouse chooses a template and places the caret in the location.
    f32 x, y;
    CHECK(find_hit(&rig, create_part(&rig, 200 + 1), &x, &y));
    click(&rig, x, y);
    build_create(&rig, &d);
    CHECK(d.choice == 1 && ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_CHOICES)));
    CHECK(find_hit(&rig, create_part(&rig, 1 + UI_CREATE_LOCATION), &x, &y));
    click(&rig, x, y);
    build_create(&rig, &d);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_LOCATION)));
    rig_key(&rig, UI_KEY_END, 0);
    type_text(&rig, "\\Game");
    build_create(&rig, &d);
    CHECK(ui_text_field_string(&d.location) == STR("C:\\src\\Game"));
    // Space presses the focused button: from the location, Tab twice is
    // Cancel.
    rig_key(&rig, UI_KEY_TAB, 0);
    rig_key(&rig, UI_KEY_TAB, 0);
    rig_key(&rig, UI_KEY_SPACE, 0);
    type_text(&rig, " ");
    r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_CANCEL && !d.open);
    // Cancelling gives the focus back and frees the window below.
    CHECK(ui_has_focus(&rig.ui, before));
    build_create(&rig, &d);
    CHECK(rig.vp.modal == 0);
    rig_key(&rig, 'A', 0);
    r = build_create(&rig, &d);
    CHECK(r.below_key);
    // Shown again: Escape cancels; Create, once accepted, closes it.
    ui_create_dialog_open(&d, STR("Solution1"), STR("C:\\src"), 1);
    build_create(&rig, &d);
    CHECK(ui_text_field_string(&d.name) == STR("Solution1") && d.choice == 1 && d.error[0] == 0);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    r = build_create(&rig, &d);
    CHECK(r.action == UI_CREATE_CANCEL && !d.open && ui_has_focus(&rig.ui, before));
    ui_create_dialog_open(&d, STR("Solution1"), STR("C:\\src"), 0);
    build_create(&rig, &d);
    CHECK(find_hit(&rig, create_part(&rig, 1 + UI_CREATE_CREATE_BUTTON), &x, &y));
    click(&rig, x, y);
    Ui* ui = rig_begin(&rig);
    static const String formats[] = { STR(".slnx"), STR(".sln") };
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("New Blank Solution");
    text.choice_label = STR("Format");
    text.choices = formats;
    text.choice_count = 2;
    CHECK(ui_create_dialog(ui, ui_id(ui, STR("create")), &d, &text) == UI_CREATE_OK);
    ui_create_dialog_close(ui, &d);
    rig_end(&rig);
    CHECK(!d.open && rig.vp.modal == 0 && ui_has_focus(&rig.ui, before));
    arena_restore(mark);
}

static u32 build_clone(Rig* rig, UiCreateDialog* d) {
    UiCreateText text;
    memset(&text, 0, sizeof(text));
    text.title = STR("Clone a Repository");
    text.name_label = STR("Repository location");
    text.name_hint = STR("https://github.com/owner/name");
    text.location_label = STR("Path");
    text.option = STR("Open the folder when the clone is done");
    text.button = STR("Clone");
    Ui* ui = rig_begin(rig);
    u32 action = d->open ? ui_create_dialog(ui, ui_id(ui, STR("create")), d, &text) : 0u;
    rig_end(rig);
    return action;
}

// Without choices (Clone Repository) the dialog has no list: Tab and the
// mouse never reach one, and the name takes a whole URL.
static void test_create_dialog_without_choices(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 700.0f, 420.0f);
    static UiCreateDialog d;
    ui_create_dialog_open(&d, STR(""), STR("C:\\src"), 0);
    CHECK(build_clone(&rig, &d) == UI_CREATE_NONE && d.open);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_NAME)));
    f32 x, y;
    CHECK(!find_hit(&rig, create_part(&rig, 200), &x, &y));
    CHECK(find_hit(&rig, create_part(&rig, 1 + UI_CREATE_CREATE_BUTTON), &x, &y));
    // Shift+Tab from the name wraps to Cancel, past where the list would be.
    rig_key(&rig, UI_KEY_TAB, UI_MOD_SHIFT);
    build_clone(&rig, &d);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_CANCEL_BUTTON)));
    rig_key(&rig, UI_KEY_TAB, 0);
    build_clone(&rig, &d);
    CHECK(ui_has_focus(&rig.ui, create_part(&rig, 1 + UI_CREATE_NAME)));
    // A URL longer than any project name fits.
    char url[300];
    int n = snprintf(url, sizeof(url), "https://github.com/octo/");
    while (n + 1 < (int)sizeof(url)) url[n++] = 'a';
    url[n] = 0;
    for (int at = 0; at < n; at += 32) {   // a frame takes UI_MAX_TEXT characters
        char piece[33];
        snprintf(piece, sizeof(piece), "%.32s", url + at);
        type_text(&rig, piece);
        build_clone(&rig, &d);
    }
    CHECK(ui_text_field_string(&d.name) == str_make(url, (u32)n));
    // The check box starts checked; Enter asks to clone.
    CHECK(d.option);
    rig_key(&rig, UI_KEY_ENTER, 0);
    CHECK(build_clone(&rig, &d) == UI_CREATE_OK && d.open);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    CHECK(build_clone(&rig, &d) == UI_CREATE_CANCEL && !d.open);
    arena_restore(mark);
}

static String test_cell(void* user, u32 row, u32 column, char* buffer, u32 capacity) {
    u32* calls = (u32*)user;
    ++*calls;
    int n = snprintf(buffer, capacity, "r%u c%u", row, column);
    return str_make(buffer, (u32)MAX(n, 0));
}

static void build_list(Rig* rig, UiListView* view, const UiListColumn* columns, u32* calls, UiRect r, u32 rows,
                       b32 keyboard, UiListResult* out) {
    Ui* ui = rig_begin(rig);
    *calls = 0;
    ui_list_view(ui, ui_id(ui, STR("list")), r, view, rows, columns, 2, test_cell, calls, keyboard, out);
    rig_end(rig);
}

static void test_list_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 300.0f, 200.0f);
    UiListView view;
    ui_list_view_init(&view);
    const UiListColumn columns[] = { { STR("Name"), 2.0f }, { STR("Where"), 1.0f } };
    u32 calls = 0;
    UiListResult res;
    UiRect r = ui_rect(0.0f, 0.0f, 300.0f, 200.0f);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    f32 row_h = rig.ui.m.row_height;   // metrics exist once a frame was built
    // Only visible cells are asked for; the header takes one row.
    u32 visible = (u32)((200.0f - row_h) / row_h) + 1;
    CHECK(calls <= 2 * (visible + 1) && view.page_rows == (u32)floorf((200.0f - row_h) / row_h));
    // A click selects (and focuses); a double click activates.
    click(&rig, 50.0f, row_h * 3.5f);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    CHECK(res.selected == 2 && view.selected == 2 && res.activated == INVALID_INDEX);
    rig_move(&rig, 50.0f, row_h * 3.5f);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    CHECK(res.activated == 2);
    // Keys move the selection and keep it visible; Enter activates.
    rig_key(&rig, UI_KEY_END, 0);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    CHECK(view.selected == 999 && res.selected == 999);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    CHECK(view.scroll == 1000.0f * row_h - (200.0f - row_h));
    rig_key(&rig, UI_KEY_PAGE_UP, 0);
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_list(&rig, &view, columns, &calls, r, 1000, 1, &res);
    CHECK(view.selected == 999 - view.page_rows && res.activated == view.selected);
    // Routed moves for callers that keep keys elsewhere.
    CHECK(ui_list_view_move(&view, -5000, 1000) == 0 && view.reveal == 0);
    CHECK(ui_list_view_move(&view, 3, 1000) == 3);
    ui_list_view_init(&view);
    CHECK(ui_list_view_move(&view, 1, 1000) == 0);
    CHECK(ui_list_view_move(&view, 1, 0) == INVALID_INDEX);
    // Without keyboard handling, keys are left alone.
    rig_key(&rig, UI_KEY_DOWN, 0);
    Ui* ui = rig_begin(&rig);
    ui_list_view(ui, ui_id(ui, STR("list")), r, &view, 1000, columns, 2, test_cell, &calls, 0, &res);
    CHECK(ui_key(ui, UI_KEY_DOWN, 0));
    rig_end(&rig);
    // Fewer rows keep the selection in range.
    view.selected = 500;
    build_list(&rig, &view, columns, &calls, r, 10, 1, &res);
    CHECK(view.selected == 9);
    arena_restore(mark);
}

static EditorBuffer g_editor;

static UiEditorResult build_editor(Rig* rig, UiEditorView* view, const u8* kinds, u32 kinds_length) {
    Ui* ui = rig_begin(rig);
    UiEditorResult result;
    ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height), &g_editor, view,
              kinds, kinds_length, &result);
    rig_end(rig);
    return result;
}

// Window coordinates of a document position as the view draws it.
static void editor_point(Rig* rig, UiEditorView* view, u32 position, f32* x, f32* y) {
    Ui* ui = &rig->ui;
    const DrawFont* font = &ui->font[UI_FONT_CODE];
    f32 line_h = ceilf(font->line_height);
    f32 pad = ui->m.padding;
    char digits[16];
    int n = snprintf(digits, sizeof(digits), "%u", g_editor.line_count);
    f32 gutter = floorf((f32)MAX(n, 3) * draw_text_width(font, STR("0")) + 2.0f * pad + 0.5f);
    u32 line = editor_line_of(&g_editor, position);
    String text = editor_line(&g_editor, line);
    *x = gutter + pad * 0.5f - floorf(view->scroll_x) +
         draw_text_width(font, str_make(text.data, position - editor_line_start(&g_editor, line)));
    *y = pad * 0.5f + ((f32)line + 0.5f) * line_h - floorf(view->scroll_y);
}

static void test_editor_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 400.0f, 200.0f);
    rig.ui.clipboard_get = test_clipboard_get;
    rig.ui.clipboard_set = test_clipboard_set;
    CHECK(editor_init(&g_editor, &g_arena, 65536, 4096, 1024, 65536));
    CHECK(editor_set_text(&g_editor, STR("ABCD abcd\nBAD cab\n\tDEAD")));
    UiEditorView view;
    ui_editor_view_init(&view);
    build_editor(&rig, &view, 0, 0);
    // A click places the caret and takes the focus; typing inserts.
    f32 x, y;
    editor_point(&rig, &view, 2, &x, &y);
    click(&rig, x + 0.4f, y);
    build_editor(&rig, &view, 0, 0);
    CHECK(ui_has_focus(&rig.ui, ui_id(&rig.ui, STR("editor"))) && g_editor.carets[0].head == 2);
    CHECK(rig.vp.cursor == UI_CURSOR_TEXT);
    type_text(&rig, "xy");
    UiEditorResult res = build_editor(&rig, &view, 0, 0);
    CHECK(res.changed && editor_line(&g_editor, 0) == STR("ABxyCD abcd") && g_editor.carets[0].head == 4);
    // Keys in typing order; Shift selects; Ctrl+Z undoes the typing at once.
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    type_text(&rig, "z");
    rig_key(&rig, UI_KEY_END, UI_MOD_SHIFT);
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line(&g_editor, 0) == STR("ABxzCD abcd") && g_editor.carets[0].anchor == 4 &&
          g_editor.carets[0].head == 11);
    rig_key(&rig, 'C', UI_MOD_CTRL);
    rig_key(&rig, UI_KEY_DOWN, 0);
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(strcmp(g_clipboard, "CD abcd") == 0 && editor_line(&g_editor, 1) == STR("BAD cabCD abcd"));
    rig_key(&rig, 'Z', UI_MOD_CTRL);
    rig_key(&rig, 'Z', UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line(&g_editor, 0) == STR("ABxCD abcd") && editor_line(&g_editor, 1) == STR("BAD cab"));
    rig_key(&rig, 'Y', UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line(&g_editor, 0) == STR("ABxzCD abcd"));
    // Pasting CRLF text into an LF document converts the breaks.
    strcpy(g_clipboard, "1\r\n2");
    rig_key(&rig, UI_KEY_HOME, UI_MOD_CTRL);
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line(&g_editor, 0) == STR("1") && editor_line(&g_editor, 1) == STR("2ABxzCD abcd"));
    rig_key(&rig, 'Z', UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);

    // A double click selects a word (and says so, for the Output panel's
    // jump to an error); Shift+click extends.
    editor_point(&rig, &view, 7, &x, &y);
    rig_move(&rig, x + 1.0f, y);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    UiEditorResult clicked = build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.carets[0].anchor == 7 && g_editor.carets[0].head == 11);
    CHECK(clicked.pressed && clicked.double_clicked);
    editor_point(&rig, &view, 2, &x, &y);
    rig_move(&rig, x, y);
    rig.vp.input.modifiers = UI_MOD_SHIFT;
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    clicked = build_editor(&rig, &view, 0, 0);
    rig.vp.input.modifiers = 0;
    CHECK(g_editor.carets[0].anchor == 7 && g_editor.carets[0].head == 2);
    CHECK(clicked.pressed && !clicked.double_clicked);
    // A drag selects from the press to the mouse.
    editor_point(&rig, &view, 1, &x, &y);
    rig_move(&rig, x, y);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    f32 x2, y2;
    editor_point(&rig, &view, 15, &x2, &y2);
    rig_move(&rig, x2, y2);
    build_editor(&rig, &view, 0, 0);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.carets[0].anchor == 1 && g_editor.carets[0].head == 15);
    // Alt+drag selects a column; typing goes to every line.
    editor_point(&rig, &view, 0, &x, &y);
    rig_move(&rig, x, y);
    rig.vp.input.modifiers = UI_MOD_ALT;
    rig_press(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    editor_point(&rig, &view, 13, &x2, &y2);   // line 1, column 1
    rig_move(&rig, x2, y2);
    build_editor(&rig, &view, 0, 0);
    rig_release(&rig, UI_BUTTON_LEFT);
    rig.vp.input.modifiers = 0;
    build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.caret_count == 2 && editor_caret_end(&g_editor.carets[1]) - editor_caret_start(&g_editor.carets[1]) == 1);
    type_text(&rig, "#");
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line(&g_editor, 0) == STR("#BxzCD abcd") && editor_line(&g_editor, 1) == STR("#AD cab"));
    // Escape goes back to one caret; Ctrl+Alt+click adds one.
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.caret_count == 1);
    editor_point(&rig, &view, 4, &x, &y);
    rig_move(&rig, x, y);
    rig.vp.input.modifiers = UI_MOD_ALT | UI_MOD_CTRL;
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    rig.vp.input.modifiers = 0;
    CHECK(g_editor.caret_count == 2);
    // Alt+Shift+Down makes a column of carets from the primary one.
    editor_set_caret(&g_editor, 1, 1);
    rig_key(&rig, UI_KEY_DOWN, UI_MOD_ALT | UI_MOD_SHIFT);
    rig_key(&rig, UI_KEY_DOWN, UI_MOD_ALT | UI_MOD_SHIFT);
    build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.caret_count == 3);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    // Without many carets Escape is left for others.
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    Ui* ui = rig_begin(&rig);
    UiEditorResult r;
    ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, 400.0f, 200.0f), &g_editor, &view, 0, 0, &r);
    CHECK(ui_key(ui, UI_KEY_ESCAPE, 0) && g_editor.caret_count == 1);
    rig_end(&rig);
    // A right click outside the selection moves the caret and asks for a menu.
    editor_point(&rig, &view, 3, &x, &y);
    rig_move(&rig, x, y);
    rig_press(&rig, UI_BUTTON_RIGHT);
    rig_release(&rig, UI_BUTTON_RIGHT);
    res = build_editor(&rig, &view, 0, 0);
    CHECK(res.context && res.context_x == x && g_editor.carets[0].head == 3);

    // Read only: carets move and copy, nothing edits.
    view.read_only = 1;
    String before = editor_text(&g_editor);
    u32 before_length = before.len;
    type_text(&rig, "q");
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    rig_key(&rig, 'V', UI_MOD_CTRL);
    rig_key(&rig, UI_KEY_RIGHT, UI_MOD_SHIFT);
    rig_key(&rig, 'C', UI_MOD_CTRL);
    res = build_editor(&rig, &view, 0, 0);
    CHECK(!res.changed && editor_length(&g_editor) == before_length && g_editor.carets[0].head == 4);
    CHECK(strcmp(g_clipboard, "z") == 0);
    view.read_only = 0;

    // Long documents: the wheel scrolls; keys keep the caret in view.
    static char lines[64 * 1024];
    u32 n = 0;
    for (u32 i = 0; i < 2000; ++i) n += (u32)snprintf(lines + n, sizeof(lines) - n, "line %u\n", i);
    CHECK(editor_set_text(&g_editor, str_make(lines, n)));
    ui_editor_view_init(&view);
    rig_move(&rig, 200.0f, 100.0f);
    build_editor(&rig, &view, 0, 0);
    f32 line_h = ceilf(rig.ui.font[UI_FONT_CODE].line_height);
    ui_input_wheel(&rig.vp.input, -2.0f, 0.0f);
    build_editor(&rig, &view, 0, 0);
    CHECK(view.scroll_y == 6.0f * line_h);
    rig_key(&rig, UI_KEY_END, UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(g_editor.carets[0].head == editor_length(&g_editor) && view.scroll_y > 1990.0f * line_h - 200.0f);
    rig_key(&rig, UI_KEY_PAGE_UP, 0);
    build_editor(&rig, &view, 0, 0);
    CHECK(editor_line_of(&g_editor, g_editor.carets[0].head) == 2000 - (view.visible_lines - 1));

    // The view says whether it shows the end: revealing the last line does,
    // the wheel up leaves it, the wheel back down returns to it.
    rig_key(&rig, UI_KEY_END, UI_MOD_CTRL);
    build_editor(&rig, &view, 0, 0);
    CHECK(!view.scrolled_up);
    ui_input_wheel(&rig.vp.input, 1.0f, 0.0f);
    build_editor(&rig, &view, 0, 0);
    CHECK(view.scrolled_up);
    ui_input_wheel(&rig.vp.input, -1.0f, 0.0f);
    build_editor(&rig, &view, 0, 0);
    CHECK(!view.scrolled_up);
    // Dragging the scroll bar's thumb to the top scrolls up as well.
    f32 bar_x = rig.vp.width - rig.ui.m.scrollbar_width * 0.5f;
    rig_move(&rig, bar_x, rig.vp.height - 2.0f);
    build_editor(&rig, &view, 0, 0);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    rig_move(&rig, bar_x, -200.0f);
    build_editor(&rig, &view, 0, 0);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_editor(&rig, &view, 0, 0);
    CHECK(view.scroll_y == 0.0f && view.scrolled_up);

    // Short text: no scroll bar unless the view asks for one, then an empty
    // track; the end is shown.
    UiRect bar = ui_rect(rig.vp.width - rig.ui.m.scrollbar_width, 0.0f, rig.vp.width, rig.vp.height);
    CHECK(editor_set_text(&g_editor, STR("short\n")));
    ui_editor_view_init(&view);
    build_editor(&rig, &view, 0, 0);
    CHECK(!view.scrolled_up && !rig_filled(&rig, bar, rig.ui.colors.scrollbar));
    view.vertical_bar = 1;
    build_editor(&rig, &view, 0, 0);
    CHECK(!view.scrolled_up && view.scroll_y == 0.0f && rig_filled(&rig, bar, rig.ui.colors.scrollbar));
    arena_restore(mark);
}

static void build_widgets_scene(Rig* rig, TestTree* t, UiTreeView* view) {
    Ui* ui = rig_begin(rig);
    UiRect screen = ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height);
    UiTab tabs[2];
    tabs[0].label = STR("main.cpp");
    tabs[0].icon = t->icon;
    tabs[0].flags = UI_TAB_DIRTY;
    tabs[0].key = 0;
    tabs[1].key = 1;
    tabs[1].label = STR("notes.txt");
    tabs[1].icon = t->icon;
    tabs[1].flags = 0;
    tabs[0].tooltip = str_make(0, 0);
    tabs[1].tooltip = str_make(0, 0);
    UiRect left = ui_cut_left(&screen, 180.0f);
    ui_fill(ui, left, ui->colors.panel);
    UiTreeResult result;
    ui_tree_view(ui, ui_id(ui, STR("tree")), left, view, t->row_count, test_tree_row, t, &result);
    f32 split = 180.0f;
    ui_splitter(ui, ui_id(ui, STR("split")), ui_cut_left(&screen, 5.0f), 1, &split, 0.0f, 400.0f);
    ui_tab_bar(ui, ui_id(ui, STR("tabs")), ui_cut_top(&screen, ui->m.tab_height), tabs, 2, 0, 1);
    ui_fill(ui, screen, ui->colors.background);
    rig_end(rig);
}

// ---------------------------------------------------------------------------
// Golden images

static void render_golden(Rig* rig, const char* name) {
    u32 w = (u32)rig->vp.width;
    u32 h = (u32)rig->vp.height;
    ArenaMark mark = arena_mark(&g_arena);
    u32* pixels = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)w * h);
    CHECK(pixels != 0);
    if (pixels) {
        render_cpu_lists(rig->lists, UI_LAYER_COUNT, &rig->atlas, pixels, w, h, rig->ui.colors.background);
        CHECK(golden_check(JOOBALLIN_GOLDEN_DIR, name, pixels, w, h, 1, 1, &g_arena));
    }
    arena_restore(mark);
}

// The window icons are the title bar's mark: at the size the title bar draws
// it, the icon has the same pixels, and at every size it is an opaque accent
// square with the initial on it.
static void test_app_mark(void) {
    for (u32 scale = 1; scale <= 3; ++scale) {
        ArenaMark mark = arena_mark(&g_arena);
        Rig rig;
        rig_init(&rig, 200.0f * (f32)scale, 40.0f * (f32)scale);
        rig.vp.scale = (f32)scale;
        Ui* ui = rig_begin(&rig);
        UiRect screen = ui_rect(0.0f, 0.0f, rig.vp.width, rig.vp.height);
        ui_title_bar(ui, ui_cut_top(&screen, ui->m.title_height), STR("Title"), g_menus, ARRAY_COUNT(g_menus), 0);
        rig_end(&rig);
        const UiColors* c = &rig.ui.colors;
        u32 w = (u32)rig.vp.width;
        u32 h = (u32)rig.vp.height;
        u32 size = (u32)UI_MARK_SIZE * scale;
        u32 offset = ((u32)ui->m.title_height - size) / 2;
        u32* screen_pixels = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)w * h);
        u32* icon = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)size * size);
        CHECK(screen_pixels && icon);
        if (screen_pixels && icon) {
            render_cpu_lists(rig.lists, UI_LAYER_COUNT, &rig.atlas, screen_pixels, w, h, c->background);
            CHECK(ui_render_mark(&g_font, size, c->accent, c->accent_text, icon, &g_arena));
            u32 same = 0;
            u32 initial = 0;
            b32 opaque = 1;
            for (u32 y = 0; y < size; ++y) {
                for (u32 x = 0; x < size; ++x) {
                    u32 p = icon[y * size + x];
                    same += p == screen_pixels[(offset + y) * w + offset + x];
                    initial += p != c->accent;
                    opaque &= (p >> 24) == 255;
                }
            }
            CHECK(same == size * size);
            CHECK(opaque);
            CHECK(initial > 0 && initial < size * size / 2);
            // The square fills the icon edge to edge.
            CHECK(icon[0] == c->accent && icon[size * size - 1] == c->accent);
        }
        arena_restore(mark);
    }
    // Larger icons, and a size that is no multiple of the title bar's.
    const u32 sizes[] = { 20, 48, 256 };
    for (u32 i = 0; i < ARRAY_COUNT(sizes); ++i) {
        ArenaMark mark = arena_mark(&g_arena);
        u32 size = sizes[i];
        u32* icon = ARENA_PUSH_ARRAY(&g_arena, u32, (u64)size * size);
        CHECK(icon && ui_render_mark(&g_font, size, DRAW_RGB(0, 122, 204), DRAW_RGB(255, 255, 255), icon, &g_arena));
        u32 initial = 0;
        for (u32 p = 0; icon && p < size * size; ++p) initial += icon[p] != DRAW_RGB(0, 122, 204);
        CHECK(initial > 0 && initial < size * size / 2);
        arena_restore(mark);
    }
    // Temporaries are released, and a tiny arena fails cleanly.
    ArenaMark mark = arena_mark(&g_arena);
    u32 pixels[16 * 16];
    u64 before = g_arena.used;
    CHECK(ui_render_mark(&g_font, 16, DRAW_RGB(0, 122, 204), DRAW_RGB(255, 255, 255), pixels, &g_arena));
    CHECK(g_arena.used == before);
    Arena tiny;
    arena_init(&tiny, arena_push(&g_arena, 256, 64), 256, "tiny");
    CHECK(!ui_render_mark(&g_font, 16, DRAW_RGB(0, 122, 204), DRAW_RGB(255, 255, 255), pixels, &tiny));
    CHECK(!ui_render_mark(&g_font, 0, DRAW_RGB(0, 122, 204), DRAW_RGB(255, 255, 255), pixels, &g_arena));
    arena_restore(mark);
}

// Every syntax kind is drawn in a color of its own, in both themes.
static void test_code_colors(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 64.0f, 64.0f);
    for (u32 light = 0; light < 2; ++light) {
        ui_set_theme(&rig.ui, light);
        const u32* code = rig.ui.colors.code;
        for (u32 a = 0; a < UI_CODE_COLORS; ++a) {
            for (u32 b = a + 1; b < UI_CODE_COLORS; ++b) CHECK(code[a] != code[b]);
        }
    }
    arena_restore(mark);
}

static void test_goldens(void) {
    ArenaMark mark = arena_mark(&g_arena);
    for (u32 light = 0; light < 2; ++light) {
        Rig rig;
        rig_init(&rig, 480.0f, 220.0f);
        ui_set_theme(&rig.ui, light);
        // File menu open from the keyboard with the submenu open and an item
        // of it highlighted.
        rig_move(&rig, 470.0f, 210.0f);
        settle(&rig);
        rig_key(&rig, 'F', UI_MOD_ALT);
        settle(&rig);
        for (u32 i = 0; i < 2; ++i) rig_key(&rig, UI_KEY_DOWN, 0);
        rig_key(&rig, UI_KEY_RIGHT, 0);
        settle(&rig);
        rig_key(&rig, UI_KEY_DOWN, 0);
        settle(&rig);
        CHECK(rig.vp.popup_count == 2);
        render_golden(&rig, light ? "ui_menus_light" : "ui_menus");
    }
    Rig rig;
    rig_init(&rig, 360.0f, 220.0f);
    rig_move(&rig, 5.0f, 5.0f);
    build_dialog(&rig, 1);
    build_dialog(&rig, 1);
    render_golden(&rig, "ui_dialog");

    // Tree (focused, with a selection and icons), splitter and tabs.
    Rig widgets;
    rig_init(&widgets, 360.0f, 160.0f);
    CHECK(glyph_atlas_init_images(&widgets.atlas, &g_arena, 64, 64));
    u32 icon[12 * 12];
    for (u32 i = 0; i < 12 * 12; ++i) icon[i] = (i % 12 == 0 || i % 12 == 11 || i < 12 || i >= 132)
                                                     ? DRAW_RGB(220, 180, 60) : DRAW_RGBA(250, 210, 90, 200);
    TestTree* t = &g_tree;
    memset(t, 0, sizeof(*t));
    CHECK(glyph_atlas_add_image(&widgets.atlas, icon, 12, 12, 12, &t->icon));
    test_tree_add(t, INVALID_INDEX, "Solution");
    test_tree_add(t, 0, "Game");
    test_tree_add(t, 1, "main.cpp");
    test_tree_add(t, 1, "game.h");
    test_tree_add(t, 0, "Tools");
    test_tree_add(t, 4, "tool.cs");
    t->expanded[0] = t->expanded[1] = 1;
    test_tree_rows(t);
    UiTreeView view;
    ui_tree_view_init(&view);
    view.selected = 2;
    ui_set_focus(&widgets.ui, ui_id(&widgets.ui, STR("tree")));
    rig_move(&widgets, 350.0f, 150.0f);
    build_widgets_scene(&widgets, t, &view);
    build_widgets_scene(&widgets, t, &view);
    render_golden(&widgets, "ui_widgets");

    // A focused search field with a selection over a list with a header,
    // a selected row and a scroll bar.
    Rig search;
    rig_init(&search, 320.0f, 150.0f);
    char text[32];
    UiTextField field;
    ui_text_field_init(&field, text, sizeof(text));
    ui_text_field_set(&field, STR("Widget"));
    field.anchor = 2;
    ui_set_focus(&search.ui, ui_id(&search.ui, STR("field")));
    UiListView list;
    ui_list_view_init(&list);
    list.selected = 1;
    const UiListColumn columns[] = { { STR("File"), 1.0f }, { STR("Location"), 1.0f } };
    rig_move(&search, 315.0f, 145.0f);
    for (u32 frame = 0; frame < 2; ++frame) {
        Ui* ui = rig_begin(&search);
        UiRect r = ui_rect(0.0f, 0.0f, 320.0f, 150.0f);
        ui_fill(ui, r, ui->colors.popup);
        r = ui_shrink(r, 8.0f);
        ui_text_field(ui, ui_id(ui, STR("field")), ui_cut_top(&r, ui->m.button_height), &field, STR(""));
        ui_cut_top(&r, 4.0f);
        UiListResult result;
        u32 calls = 0;
        ui_list_view(ui, ui_id(ui, STR("list")), r, &list, 12, columns, 2, test_cell, &calls, 0, &result);
        rig_end(&search);
    }
    render_golden(&search, "ui_search");

    // The editor: line numbers, syntax colors, a selection, two carets and
    // a highlighted find match.
    Rig code;
    rig_init(&code, 320.0f, 120.0f);
    CHECK(editor_init(&g_editor, &g_arena, 4096, 256, 64, 4096));
    CHECK(editor_set_text(&g_editor, STR("ABC abc DE\n\tBAD cab\nEDCBA")));
    u8 kinds[64];
    memset(kinds, 0, sizeof(kinds));
    kinds[0] = kinds[1] = kinds[2] = 1;        // keyword
    memset(kinds + 4, 2, 3);                   // string
    memset(kinds + 13, 3, 3);                  // comment
    memset(kinds + 21, 6, 5);                  // type
    editor_set_caret(&g_editor, 6, 4);
    CHECK(editor_add_caret(&g_editor, 16, 16));
    UiEditorView code_view;
    ui_editor_view_init(&code_view);
    code_view.find = STR("de");
    ui_set_focus(&code.ui, ui_id(&code.ui, STR("editor")));
    rig_move(&code, 315.0f, 115.0f);
    for (u32 frame = 0; frame < 2; ++frame) {
        Ui* ui = rig_begin(&code);
        UiEditorResult result;
        ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, 320.0f, 120.0f), &g_editor, &code_view, kinds,
                  sizeof(kinds), &result);
        rig_end(&code);
    }
    render_golden(&code, "ui_editor");
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Completion

static UiCompletion g_completion;
static CompletionWorker g_worker; // no solution: the document's own names

static UiEditorResult build_frame(Rig* rig, UiEditorView* view) {
    Ui* ui = rig_begin(rig);
    UiEditorResult result;
    ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height), &g_editor, view, 0, 0,
              &result);
    ui_completion_frame(&g_completion, ui, &g_editor, &result);
    rig_end(rig);
    return result;
}

// A frame, then (as the IDE's timer does while results are expected) more
// frames once the worker answered.
static UiEditorResult build_completion(Rig* rig, UiEditorView* view) {
    UiEditorResult result = build_frame(rig, view);
    for (u32 i = 0; i < 4 && ui_completion_waiting(&g_completion); ++i) {
        completion_worker_wait(&g_worker);
        UiEditorResult more = build_frame(rig, view);
        result.changed |= more.changed;
    }
    return result;
}

static String completion_choice(void) {
    if (g_completion.selected >= g_completion.count) return str_make("", 0);
    const CompletionItem* it = &g_completion.result->items[g_completion.order[g_completion.selected]];
    return str_make(it->name, it->name_len);
}

static String caret_line(void) {
    return editor_line(&g_editor, editor_line_of(&g_editor, g_editor.carets[0].head));
}

// Where row `row` of the list is on screen (from the last frame's hits).
static b32 completion_row_point(Rig* rig, u32 row, f32* x, f32* y) {
    UiId want = ui_part_id(ui_id(&rig->ui, STR("completion list")), 16 + (u64)row);
    for (f32 py = 0.5f; py < rig->vp.height; py += 1.0f) {
        for (f32 px = 0.5f; px < rig->vp.width; px += 8.0f) {
            u8 flags, layer;
            if (ui_hit_test(&rig->vp, px, py, &flags, &layer) == want) {
                *x = px + 8.0f;
                *y = py + 2.0f;
                return 1;
            }
        }
    }
    return 0;
}

static void test_completion_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 480.0f, 240.0f);
    CHECK(editor_init(&g_editor, &g_arena, 65536, 4096, 1024, 65536));
    CHECK(editor_set_text(&g_editor, STR("int alpha_value = 1;\nint alpha_other = 2;\nvoid f() {\n    \n}\n")));
    u32 indented = editor_line_start(&g_editor, 3) + 4; // line 4, after the indentation
    editor_set_caret(&g_editor, indented, indented);
    CHECK(caret_line() == STR("    "));
    UiEditorView view;
    ui_editor_view_init(&view);
    ui_completion_init(&g_completion, &g_worker);
    view.completion = &g_completion;
    g_completion.enabled = 1;
    g_completion.language = SOURCE_C_FAMILY;
    ui_set_focus(&rig.ui, ui_id(&rig.ui, STR("editor")));
    build_completion(&rig, &view);
    CHECK(!g_completion.open);

    // Typing a word opens the list with the best match chosen; Down and
    // Enter insert another one in place of the word.
    type_text(&rig, "al");
    build_completion(&rig, &view);
    CHECK(g_completion.open && completion_choice() == STR("alpha_other"));
    CHECK(g_completion.count >= 4); // both globals, alignas, alignof
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_completion(&rig, &view);
    CHECK(completion_choice() == STR("alpha_value"));
    rig_key(&rig, UI_KEY_ENTER, 0);
    UiEditorResult res = build_completion(&rig, &view);
    CHECK(res.changed && caret_line() == STR("    alpha_value") && !g_completion.open);
    CHECK(g_editor.line_count == 6);                      // Enter did not also break the line

    // Other characters close the list; Tab inserts too.
    type_text(&rig, ";");
    rig_key(&rig, UI_KEY_ENTER, 0);
    type_text(&rig, "alpha_o");
    // The worker can answer before anyone asks whether to keep polling (the
    // IDE's timer stops once nothing is expected): an answer no frame has
    // taken yet is still waited for, so the list shows.
    build_frame(&rig, &view);
    completion_worker_wait(&g_worker);
    CHECK(ui_completion_waiting(&g_completion));
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 1);
    CHECK(!ui_completion_waiting(&g_completion));
    rig_key(&rig, UI_KEY_TAB, 0);
    build_completion(&rig, &view);
    CHECK(caret_line() == STR("    alpha_other") && !g_completion.open);
    type_text(&rig, " ");
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_other "));

    // Escape closes the list (and is used up); typing on does not reopen it.
    type_text(&rig, "= al");
    build_completion(&rig, &view);
    CHECK(g_completion.open);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    Ui* ui = rig_begin(&rig);
    UiEditorResult r;
    ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, rig.vp.width, rig.vp.height), &g_editor, &view, 0, 0, &r);
    ui_completion_frame(&g_completion, ui, &g_editor, &r);
    CHECK(!ui_key(ui, UI_KEY_ESCAPE, 0) && !g_completion.open);
    rig_end(&rig);
    type_text(&rig, "p");
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_other = alp"));
    // Backspace widens an open list; deleting the whole word closes it.
    rig_key(&rig, UI_KEY_BACKSPACE, UI_MOD_CTRL);
    rig_key(&rig, UI_KEY_END, 0);
    type_text(&rig, "alpha_v");
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 1);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 2);
    for (u32 i = 0; i < 6; ++i) rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_other = "));

    // A typo that matches nothing hides the list; Backspace back to a word
    // that matches shows it again, and typing on keeps filtering it.
    type_text(&rig, "alpha_vq");
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 1 && completion_choice() == STR("alpha_value"));
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    type_text(&rig, "qq");
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 2);
    type_text(&rig, "o");
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 1 && completion_choice() == STR("alpha_other"));
    // Typing on after the typo, without Backspace, keeps it hidden; Escape
    // on a hidden list is not used up by it.
    type_text(&rig, "q");
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    ui = rig_begin(&rig);
    ui_editor(ui, ui_id(ui, STR("editor")), ui_rect(0.0f, 0.0f, rig.vp.width, rig.vp.height), &g_editor, &view, 0, 0, &r);
    ui_completion_frame(&g_completion, ui, &g_editor, &r);
    CHECK(ui_key(ui, UI_KEY_ESCAPE, 0) && !g_completion.open && !g_completion.list_wanted);
    rig_end(&rig);
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_other = alpha_o"));
    rig_key(&rig, UI_KEY_BACKSPACE, UI_MOD_CTRL);
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_other = "));

    // A word typed out in full: Enter breaks the line as usual.
    type_text(&rig, "alpha_value");
    build_completion(&rig, &view);
    CHECK(g_completion.open);
    u32 lines = g_editor.line_count;
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_completion(&rig, &view);
    CHECK(g_editor.line_count == lines + 1 && !g_completion.open);

    // Typed ahead in one frame: the keys act on the list as the letters
    // typed before them filter it, before the worker answers.
    type_text(&rig, "alph");
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count == 2);
    type_text(&rig, "a_o");
    rig_key(&rig, UI_KEY_TAB, 0);
    build_frame(&rig, &view);
    CHECK(caret_line() == STR("    alpha_other"));
    build_completion(&rig, &view);

    // Ctrl+Space completes a word with only one match at once and types no
    // space; with more matches it shows them.
    rig_key(&rig, UI_KEY_ENTER, 0);
    type_text(&rig, "alpha_v");
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    rig_key(&rig, UI_KEY_SPACE, UI_MOD_CTRL);
    ui_input_char(&rig.vp.input, ' ');
    build_completion(&rig, &view);
    CHECK(caret_line() == STR("    alpha_value") && !g_completion.open);
    rig_key(&rig, UI_KEY_ENTER, 0);
    type_text(&rig, "x");
    rig_key(&rig, UI_KEY_BACKSPACE, 0);
    rig_key(&rig, UI_KEY_SPACE, UI_MOD_CTRL);
    ui_input_char(&rig.vp.input, ' ');
    build_completion(&rig, &view);
    CHECK(g_completion.open && g_completion.count > 20 && caret_line() == STR("    "));

    // The mouse chooses with a click and inserts with a double click; a
    // click in the text closes the list.
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    type_text(&rig, "alpha");
    build_completion(&rig, &view);
    build_completion(&rig, &view);
    f32 x = 0.0f, y = 0.0f;
    CHECK(g_completion.open && completion_row_point(&rig, 1, &x, &y));
    rig_move(&rig, x, y);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_completion(&rig, &view);
    CHECK(g_completion.open && completion_choice() == STR("alpha_value") && caret_line() == STR("    alpha"));
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_completion(&rig, &view);
    CHECK(!g_completion.open && caret_line() == STR("    alpha_value"));
    type_text(&rig, " + alp");
    build_completion(&rig, &view);
    CHECK(g_completion.open);
    rig_move(&rig, 400.0f, 10.0f);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_completion(&rig, &view);
    CHECK(!g_completion.open);

    // Nothing opens in comments, with several carets, in read-only or
    // disabled views.
    rig_key(&rig, UI_KEY_END, UI_MOD_CTRL);
    type_text(&rig, "// al");
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    rig_key(&rig, UI_KEY_ENTER, 0);
    g_completion.enabled = 0;
    type_text(&rig, "al");
    build_completion(&rig, &view);
    CHECK(!g_completion.open);
    g_completion.enabled = 1;
    // Without a solution there is no parameter info.
    type_text(&rig, "(");
    build_completion(&rig, &view);
    CHECK(!g_completion.signature_open);
    arena_restore(mark);
}

// Where row `row` of the quick actions menu is on screen (from the last frame's hits).
static b32 quick_action_point(Rig* rig, u32 row, f32* x, f32* y) {
    UiId want = ui_part_id(ui_id(&rig->ui, STR("quick actions")), 1 + (u64)row);
    for (f32 py = 0.5f; py < rig->vp.height; py += 1.0f) {
        for (f32 px = 0.5f; px < rig->vp.width; px += 4.0f) {
            u8 flags, layer;
            if (ui_hit_test(&rig->vp, px, py, &flags, &layer) == want) {
                *x = px + 4.0f;
                *y = py + 2.0f;
                return 1;
            }
        }
    }
    return 0;
}

static void caret_at(const char* find, u32 offset) {
    String text = editor_text(&g_editor);
    u32 n = (u32)strlen(find);
    for (u32 i = 0; i + n <= text.len; ++i) {
        if (memcmp(text.data + i, find, n) == 0) {
            editor_set_caret(&g_editor, i + offset, i + offset);
            return;
        }
    }
    CHECK(!"caret_at: text not found");
}

static String quick_label(u32 row) {
    return row < g_completion.quick_count ? g_completion.quick_items[row].label : str_make("", 0);
}

static void test_quick_actions_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 480.0f, 240.0f);
    CHECK(editor_init(&g_editor, &g_arena, 65536, 4096, 1024, 65536));
    CHECK(editor_set_text(&g_editor, STR("class P {\n"
                                         "    void F() {\n"
                                         "        var list = new List<string>();\n"
                                         "        var count = 5;\n"
                                         "        var u = Unknown();\n"
                                         "        F();\n"
                                         "    }\n"
                                         "}\n")));
    UiEditorView view;
    ui_editor_view_init(&view);
    ui_completion_init(&g_completion, &g_worker);
    view.completion = &g_completion;
    g_completion.enabled = 1;
    g_completion.language = SOURCE_CSHARP;
    ui_set_focus(&rig.ui, ui_id(&rig.ui, STR("editor")));
    build_completion(&rig, &view);

    // Alt+Enter on a var offers Use Explicit Type; Enter writes it, and one
    // undo brings the var back. Alt+Enter types nothing.
    caret_at("var list", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 1);
    CHECK(g_completion.quick_items[0].kind == UI_QUICK_EXPLICIT_TYPE);
    CHECK(g_completion.quick_items[0].code == STR("List<string>"));
    CHECK(caret_line() == STR("        var list = new List<string>();"));
    f32 x = 0.0f, y = 0.0f;
    CHECK(quick_action_point(&rig, 0, &x, &y));
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        List<string> list = new List<string>();"));
    CHECK(editor_undo(&g_editor) && caret_line() == STR("        var list = new List<string>();"));
    build_completion(&rig, &view);

    // Ctrl+Shift+Space is parameter info only: it offers no quick action.
    caret_at("var count", 1);
    rig_key(&rig, UI_KEY_SPACE, UI_MOD_CTRL | UI_MOD_SHIFT);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        var count = 5;"));

    // Escape closes it, and so does any other key, which does its usual work.
    caret_at("var count", 0);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_items[0].code == STR("int"));
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        var count = 5;"));
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open);
    rig_key(&rig, UI_KEY_END, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        var count = 5;"));

    // A click writes it.
    caret_at("var count", 3);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && quick_action_point(&rig, 0, &x, &y));
    rig_move(&rig, x, y);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        int count = 5;"));

    // Only what applies is offered: a var whose type is not known offers
    // nothing, and the menu says so; Enter then writes nothing.
    caret_at("var u", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 0);
    CHECK(quick_action_point(&rig, 0, &x, &y));
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        var u = Unknown();"));
    CHECK(ui_completion_take_command(&g_completion) == 0);

    // The host's commands follow (Rename in the IDE). Up and Down choose;
    // Enter hands the chosen command to the host instead of running it.
    g_completion.quick_commands[0].label = STR("Rename...");
    g_completion.quick_commands[0].command = 42;
    g_completion.quick_commands[1].label = STR("Other...");
    g_completion.quick_commands[1].command = 7;
    g_completion.quick_command_count = 2;
    caret_at("int count", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 2);
    CHECK(quick_label(0) == STR("Rename...") && quick_label(1) == STR("Other..."));
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_selected == 1);
    rig_key(&rig, UI_KEY_DOWN, 0);   // wraps
    build_completion(&rig, &view);
    CHECK(g_completion.quick_selected == 0);
    rig_key(&rig, UI_KEY_UP, 0);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_selected == 1);
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_completion(&rig, &view);
    u32 taken = ui_completion_take_command(&g_completion);
    CHECK(!g_completion.quick_open && taken == 7 && ui_completion_take_command(&g_completion) == 0);
    CHECK(caret_line() == STR("        int count = 5;"));

    // On a var, Use Explicit Type comes first, then the host's commands; a
    // click on a command hands it over.
    g_completion.quick_command_count = 1;
    caret_at("var list", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 2);
    CHECK(g_completion.quick_items[0].kind == UI_QUICK_EXPLICIT_TYPE && quick_label(1) == STR("Rename..."));
    CHECK(quick_action_point(&rig, 1, &x, &y));
    rig_move(&rig, x, y);
    rig_press(&rig, UI_BUTTON_LEFT);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && ui_completion_take_command(&g_completion) == 42);
    CHECK(caret_line() == STR("        var list = new List<string>();"));
    rig_move(&rig, 1.0f, 1.0f);

    // Outside C# the host's commands show at once (no question to the worker).
    g_completion.language = SOURCE_C_FAMILY;
    caret_at("F();", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_frame(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 1 && quick_label(0) == STR("Rename..."));
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    build_frame(&rig, &view);
    CHECK(!g_completion.quick_open);
    g_completion.language = SOURCE_CSHARP;
    g_completion.quick_command_count = 0;

    // A document changed between the question and the choice is left alone.
    caret_at("var u", 1);
    rig_key(&rig, UI_KEY_ENTER, UI_MOD_ALT);
    build_completion(&rig, &view);
    CHECK(g_completion.quick_open && g_completion.quick_count == 0);
    g_completion.action.var_start += 1;   // as if the text moved under it
    g_completion.action.var_len = 3;
    g_completion.action.len = 3;
    g_completion.quick_items[0].kind = UI_QUICK_EXPLICIT_TYPE;
    g_completion.quick_count = 1;
    rig_key(&rig, UI_KEY_ENTER, 0);
    build_completion(&rig, &view);
    CHECK(!g_completion.quick_open && caret_line() == STR("        var u = Unknown();"));
    arena_restore(mark);
}

static void test_completion_golden(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 320.0f, 160.0f);
    CHECK(editor_init(&g_editor, &g_arena, 4096, 256, 64, 4096));
    CHECK(editor_set_text(&g_editor, STR("int beta;\nint bead = 1;\nvoid f(int bend) {\n  \n}")));
    editor_set_caret(&g_editor, 45, 45);
    UiEditorView view;
    ui_editor_view_init(&view);
    ui_completion_init(&g_completion, &g_worker);
    view.completion = &g_completion;
    g_completion.enabled = 1;
    g_completion.language = SOURCE_C_FAMILY;
    ui_set_focus(&rig.ui, ui_id(&rig.ui, STR("editor")));
    rig_move(&rig, 315.0f, 155.0f);
    build_completion(&rig, &view);
    type_text(&rig, "be");
    build_completion(&rig, &view);
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_completion(&rig, &view);
    build_completion(&rig, &view);
    CHECK(g_completion.open && completion_choice() == STR("bead"));
    render_golden(&rig, "ui_completion");
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Docking

enum DockTestKind {
    DOCK_TEST_DOCUMENT = 0,
    DOCK_TEST_EXPLORER,
    DOCK_TEST_OUTPUT,
    DOCK_TEST_STATS,
};

static Dock g_test_dock;

static void dock_test_panel(void* user, u32 panel, UiDockPanel* out) {
    const Dock* d = (const Dock*)user;
    static const char* const documents[] = { "main.cpp", "notes.txt", "third.h" };
    switch (d->panel_kind[panel]) {
    case DOCK_TEST_DOCUMENT: out->label = str_cstr(documents[d->panel_instance[panel] % 3]); break;
    case DOCK_TEST_EXPLORER: out->label = STR("Solution Explorer"); break;
    case DOCK_TEST_OUTPUT: out->label = STR("Output"); break;
    default: out->label = STR("Statistics"); break;
    }
}

struct DockPanels {
    u32 explorer, output, stats, doc_a, doc_b, documents;
};

// Explorer | (documents above output), statistics on the right.
static void dock_test_layout(Dock* d, DockPanels* p) {
    dock_init(d);
    p->explorer = dock_panel_add(d, DOCK_TEST_EXPLORER, 0, 0);
    dock_place_edge(d, p->explorer, 0, DOCK_LEFT, 0.25f);
    p->documents = dock_document_group(d);
    p->doc_a = dock_panel_add(d, DOCK_TEST_DOCUMENT, 0, DOCK_PANEL_DOCUMENT);
    p->doc_b = dock_panel_add(d, DOCK_TEST_DOCUMENT, 1, DOCK_PANEL_DOCUMENT);
    dock_place_document(d, p->doc_a);
    dock_place_document(d, p->doc_b);
    p->output = dock_panel_add(d, DOCK_TEST_OUTPUT, 0, 0);
    dock_place(d, p->output, p->documents, DOCK_BOTTOM, 0, 0.3f);
    p->stats = dock_panel_add(d, DOCK_TEST_STATS, 0, 0);
    dock_place_edge(d, p->stats, 0, DOCK_RIGHT, 0.2f);
    dock_activate(d, p->doc_a);
}

static UiDockResult build_dock(Rig* rig, UiDock* ud) {
    Ui* ui = rig_begin(rig);
    UiDockResult out;
    ui_dock_result_init(&out);
    UiRect area = ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height);
    ui_dock(ui, ud, 0, area, &out);
    Dock* d = ud->dock;
    for (u32 n = 0; n < DOCK_MAX_NODES; ++n) {
        if (d->node_kind[n] != DOCK_NODE_TABS || d->node_window[n] != 0) continue;
        UiRect r = ui_dock_content(ui, ud, n);
        ui_fill(ui, r, dock_group_has_documents(d, n) ? ui->colors.background : ui->colors.panel);
        if (d->node_active[n] != INVALID_INDEX) {
            UiDockPanel info;
            dock_test_panel(d, d->node_active[n], &info);
            ui_text(ui, UI_FONT_UI, ui_rect(r.x0 + 6.0f, r.y0 + 4.0f, r.x1, r.y0 + 20.0f), info.label, ui->colors.text,
                    UI_ALIGN_LEFT);
        }
    }
    UiRect content;
    if (ui_dock_flyout(ui, ud, 0, &content, &out) != INVALID_INDEX) ui_fill(ui, content, ui->colors.popup);
    ui_dock_overlay(ui, ud, 0, &out);
    rig_end(rig);
    return out;
}

// The x of the middle of tab `index` of group `node` (labels only, no icons).
static f32 dock_tab_x(Rig* rig, const Dock* d, u32 node, u32 index) {
    const UiMetrics* m = &rig->ui.m;
    f32 close_w = m->tab_height - MAX(floorf(2.0f * m->scale + 0.5f), 1.0f);
    f32 x = d->node_rect[node].x0;
    u32 panels[8];
    u32 count = dock_tabs(d, node, panels, 8);
    for (u32 i = 0; i < count; ++i) {
        UiDockPanel info;
        dock_test_panel((void*)d, panels[i], &info);
        f32 w = floorf(MAX(m->padding + ui_text_width(&rig->ui, UI_FONT_UI, info.label) + close_w, 64.0f) + 0.5f);
        if (i == index) return x + floorf(w * 0.25f);
        x += w;
    }
    return x;
}

static f32 dock_bar_y(Rig* rig, const Dock* d, u32 node) {
    return d->node_rect[node].y0 + rig->ui.m.tab_height * 0.5f;
}

// Presses a tab and drags it to (x, y) (more than a tab height away first,
// so the panel starts moving).
static void dock_drag_tab(Rig* rig, UiDock* ud, u32 node, u32 index, f32 x, f32 y) {
    rig_move(rig, dock_tab_x(rig, ud->dock, node, index), dock_bar_y(rig, ud->dock, node));
    build_dock(rig, ud);
    rig_press(rig, UI_BUTTON_LEFT);
    build_dock(rig, ud);
    rig_move(rig, x, y);
    build_dock(rig, ud);
    build_dock(rig, ud);
}

static UiRect dock_guide(Rig* rig, const Dock* d, u32 node, u32 side) {
    f32 g = floorf(32.0f * rig->ui.m.scale + 0.5f);
    f32 gap = floorf(4.0f * rig->ui.m.scale + 0.5f);
    UiRect r = node == INVALID_INDEX ? d->window_area[0] : d->node_rect[node];
    f32 cx = floorf((r.x0 + r.x1) * 0.5f + 0.5f);
    f32 cy = floorf((r.y0 + r.y1) * 0.5f + 0.5f);
    if (node == INVALID_INDEX) {
        f32 gx = side == DOCK_LEFT ? r.x0 + gap : side == DOCK_RIGHT ? r.x1 - gap - g : cx - g * 0.5f;
        f32 gy = side == DOCK_TOP ? r.y0 + gap : side == DOCK_BOTTOM ? r.y1 - gap - g : cy - g * 0.5f;
        return ui_rect(gx, gy, gx + g, gy + g);
    }
    f32 ox = side == DOCK_LEFT ? -(g + gap) : side == DOCK_RIGHT ? g + gap : 0.0f;
    f32 oy = side == DOCK_TOP ? -(g + gap) : side == DOCK_BOTTOM ? g + gap : 0.0f;
    return ui_rect(cx + ox - g * 0.5f, cy + oy - g * 0.5f, cx + ox + g * 0.5f, cy + oy + g * 0.5f);
}

static void test_dock_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    Dock* d = &g_test_dock;
    DockPanels p;
    dock_test_layout(d, &p);
    UiDock ud;
    ui_dock_init(&ud, d, dock_test_panel, d);
    rig_move(&rig, 600.0f, 390.0f);
    build_dock(&rig, &ud);
    build_dock(&rig, &ud);
    CHECK(dock_validate(d));
    UiRect docs = d->node_rect[p.documents];
    CHECK(docs.x0 > 100.0f && docs.x1 < 520.0f && docs.y1 < 300.0f);

    // Pressing a tab activates its panel.
    click(&rig, dock_tab_x(&rig, d, p.documents, 1), dock_bar_y(&rig, d, p.documents));
    UiDockResult out = build_dock(&rig, &ud);
    CHECK(out.activated == p.doc_b && d->node_active[p.documents] == p.doc_b && d->active_document == p.doc_b);

    // Dragging a tab along its bar reorders the tabs.
    rig_move(&rig, dock_tab_x(&rig, d, p.documents, 0), dock_bar_y(&rig, d, p.documents));
    build_dock(&rig, &ud);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    rig_move(&rig, dock_tab_x(&rig, d, p.documents, 1) + 40.0f, dock_bar_y(&rig, d, p.documents));
    out = build_dock(&rig, &ud);
    CHECK(out.changed && dock_tab_index(d, p.doc_a) == 1 && dock_tab_index(d, p.doc_b) == 0);
    CHECK(!ui_dock_dragging(&ud));
    rig_release(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    CHECK(dock_tab_index(d, p.doc_a) == 1 && !ui_dock_dragging(&ud) && dock_validate(d));

    // Dragging a tab away moves the panel: guides appear over the group under
    // the mouse; the right guide puts it beside that group.
    u32 output_group = d->panel_node[p.output];
    UiRect right = dock_guide(&rig, d, p.documents, DOCK_RIGHT);
    dock_drag_tab(&rig, &ud, output_group, 0, (right.x0 + right.x1) * 0.5f, (right.y0 + right.y1) * 0.5f);
    CHECK(ui_dock_dragging(&ud) && ud.drag_panel == p.output);
    CHECK(ud.drop.kind == UI_DOCK_DROP_GROUP && ud.drop.node == p.documents && ud.drop.side == DOCK_RIGHT);
    CHECK(ud.drop.preview.x0 > docs.x0 && ud.drop.preview.x1 == docs.x1);
    rig_release(&rig, UI_BUTTON_LEFT);
    out = build_dock(&rig, &ud);
    CHECK(out.changed && !ui_dock_dragging(&ud) && dock_validate(d));
    u32 parent = d->node_parent[d->panel_node[p.output]];
    CHECK(d->node_child[parent][0] == p.documents && !d->node_vertical[parent]);
    build_dock(&rig, &ud);

    // A window edge guide docks along the whole window.
    UiRect bottom = dock_guide(&rig, d, INVALID_INDEX, DOCK_BOTTOM);
    dock_drag_tab(&rig, &ud, d->panel_node[p.explorer], 0, (bottom.x0 + bottom.x1) * 0.5f, (bottom.y0 + bottom.y1) * 0.5f);
    CHECK(ud.drop.kind == UI_DOCK_DROP_EDGE && ud.drop.side == DOCK_BOTTOM);
    rig_release(&rig, UI_BUTTON_LEFT);
    out = build_dock(&rig, &ud);
    CHECK(out.changed && dock_validate(d));
    CHECK(d->node_child[d->window_root[0]][1] == d->panel_node[p.explorer] && d->node_vertical[d->window_root[0]]);
    build_dock(&rig, &ud);

    // Dropping on a tab bar adds the panel to that group.
    u32 explorer_group = d->panel_node[p.explorer];
    dock_drag_tab(&rig, &ud, explorer_group, 0, d->node_rect[p.documents].x1 - 30.0f, dock_bar_y(&rig, d, p.documents));
    CHECK(ud.drop.kind == UI_DOCK_DROP_GROUP && ud.drop.side == DOCK_CENTER && ud.drop.node == p.documents);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    CHECK(d->panel_node[p.explorer] == p.documents && dock_tab_index(d, p.explorer) == 2 && dock_validate(d));
    build_dock(&rig, &ud);

    // Released where nothing docks, the panel is offered for floating.
    UiRect content = ui_dock_content(&rig.ui, &ud, p.documents);
    u32 node_count = d->node_count;
    dock_drag_tab(&rig, &ud, p.documents, 2, content.x0 + 10.0f, content.y1 - 10.0f);
    CHECK(ud.drop.kind == UI_DOCK_DROP_NONE);
    rig_release(&rig, UI_BUTTON_LEFT);
    out = build_dock(&rig, &ud);
    CHECK(out.float_panel == p.explorer && out.float_x == content.x0 + 10.0f);
    CHECK(d->panel_node[p.explorer] == p.documents && d->node_count == node_count);
    CHECK(!ui_dock_dragging(&ud));
    build_dock(&rig, &ud);
    // Escape cancels a drag.
    dock_drag_tab(&rig, &ud, p.documents, 2, (right.x0 + right.x1) * 0.5f, (right.y0 + right.y1) * 0.5f);
    CHECK(ui_dock_dragging(&ud));
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    build_dock(&rig, &ud);
    CHECK(!ui_dock_dragging(&ud) && d->panel_node[p.explorer] == p.documents);
    rig_release(&rig, UI_BUTTON_LEFT);
    out = build_dock(&rig, &ud);
    CHECK(out.float_panel == INVALID_INDEX && d->panel_node[p.explorer] == p.documents && d->node_count == node_count);

    // Auto Hide: the pin of a tool group hides it on the nearest side.
    u32 stats_group = d->panel_node[p.stats];
    UiRect sr = d->node_rect[stats_group];
    click(&rig, sr.x1 - rig.ui.m.tab_height * 0.5f, sr.y0 + rig.ui.m.tab_height * 0.5f);
    out = build_dock(&rig, &ud);
    CHECK(out.changed && d->panel_hidden[p.stats] == DOCK_RIGHT + 1 && dock_validate(d));
    build_dock(&rig, &ud);
    // Its label on the right strip slides it out over the docked panels...
    f32 strip_x = rig.vp.width - rig.ui.m.tab_height * 0.5f;
    click(&rig, strip_x, 30.0f);
    out = build_dock(&rig, &ud);
    CHECK(out.activated == p.stats && d->flyout == p.stats);
    UiRect area = d->window_area[0];
    CHECK(area.x1 == rig.vp.width - rig.ui.m.tab_height);
    // ... and a press elsewhere slides it back.
    click(&rig, area.x0 + 20.0f, area.y1 - 20.0f);
    build_dock(&rig, &ud);
    CHECK(d->flyout == INVALID_INDEX && d->panel_hidden[p.stats]);
    click(&rig, strip_x, 30.0f);
    build_dock(&rig, &ud);
    build_dock(&rig, &ud);
    CHECK(d->flyout == p.stats);
    // The flyout's pin docks it again.
    f32 flyout_pin = area.x1 - rig.ui.m.tab_height * 1.5f;
    click(&rig, flyout_pin, area.y0 + rig.ui.m.tab_height * 0.5f);
    out = build_dock(&rig, &ud);
    CHECK(out.changed && !d->panel_hidden[p.stats] && d->panel_node[p.stats] != INVALID_INDEX && dock_validate(d));
    CHECK(d->flyout == INVALID_INDEX);
    build_dock(&rig, &ud);

    // Splitters change their split's ratio.
    u32 root = d->window_root[0];
    UiRect gap = dock_split_gap(d, root);
    f32 ratio = d->node_ratio[root];
    rig_move(&rig, (gap.x0 + gap.x1) * 0.5f, (gap.y0 + gap.y1) * 0.5f);
    build_dock(&rig, &ud);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    rig_move(&rig, (gap.x0 + gap.x1) * 0.5f + (d->node_vertical[root] ? 0.0f : -40.0f),
             (gap.y0 + gap.y1) * 0.5f + (d->node_vertical[root] ? -40.0f : 0.0f));
    out = build_dock(&rig, &ud);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    CHECK(out.changed && d->node_ratio[root] < ratio - 0.05f);
    arena_restore(mark);
}

// A locate function standing in for several windows: points right of x =
// 600 are over none of the dock's windows; the others map into window 0
// shifted 100 pixels left (as if the drag came from another window).
static b32 dock_test_locate(void* user, u32 source, f32 x, f32 y, u32* window, f32* wx, f32* wy) {
    (void)user;
    (void)source;
    if (x > 600.0f) return 0;
    *window = 0;
    *wx = x - 100.0f;
    *wy = y;
    return 1;
}

static void test_dock_locate(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 640.0f, 400.0f);
    Dock* d = &g_test_dock;
    DockPanels p;
    dock_test_layout(d, &p);
    UiDock ud;
    ui_dock_init(&ud, d, dock_test_panel, d);
    ud.locate = dock_test_locate;
    rig_move(&rig, 630.0f, 390.0f);
    build_dock(&rig, &ud);
    build_dock(&rig, &ud);
    // Guides are found where the locate function says the mouse is.
    UiRect right = dock_guide(&rig, d, p.documents, DOCK_RIGHT);
    f32 gx = (right.x0 + right.x1) * 0.5f + 100.0f;
    f32 gy = (right.y0 + right.y1) * 0.5f;
    dock_drag_tab(&rig, &ud, d->panel_node[p.output], 0, gx, gy);
    CHECK(ud.drag_inside && ud.drag_window == 0 && ud.drag_x == gx - 100.0f);
    CHECK(ud.drop.kind == UI_DOCK_DROP_GROUP && ud.drop.node == p.documents && ud.drop.side == DOCK_RIGHT);
    // Over none of the windows: a release floats the panel.
    rig_move(&rig, 620.0f, gy);
    build_dock(&rig, &ud);
    CHECK(!ud.drag_inside && ud.drag_window == INVALID_INDEX);
    rig_release(&rig, UI_BUTTON_LEFT);
    UiDockResult out = build_dock(&rig, &ud);
    CHECK(out.float_panel == p.output && out.float_x == 620.0f && !ui_dock_dragging(&ud));
    arena_restore(mark);
}

// The dock with an auto-hidden panel, the right strip and the drop guides of
// a drag over the documents group.
static void test_dock_golden(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 480.0f, 280.0f);
    Dock* d = &g_test_dock;
    DockPanels p;
    dock_test_layout(d, &p);
    UiDock ud;
    ui_dock_init(&ud, d, dock_test_panel, d);
    rig_move(&rig, 470.0f, 270.0f);
    build_dock(&rig, &ud);
    CHECK(dock_auto_hide(d, d->panel_node[p.stats]));
    build_dock(&rig, &ud);
    UiRect top = dock_guide(&rig, d, p.documents, DOCK_TOP);
    dock_drag_tab(&rig, &ud, d->panel_node[p.output], 0, (top.x0 + top.x1) * 0.5f, (top.y0 + top.y1) * 0.5f);
    CHECK(ud.drop.kind == UI_DOCK_DROP_GROUP && ud.drop.side == DOCK_TOP);
    render_golden(&rig, "ui_dock");
    rig_release(&rig, UI_BUTTON_LEFT);
    build_dock(&rig, &ud);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Drop-down lists

static char g_combo_labels[200][16];

static String combo_item(void* user, u32 index) {
    (void)user;
    return str_cstr(g_combo_labels[index]);
}

struct ComboResult {
    s32 chosen;
    UiResponse below;
};

// A combo box at the top left over an area that reacts to clicks.
static ComboResult build_combo(Rig* rig, u32 count, s32 selected, b32 enabled) {
    Ui* ui = rig_begin(rig);
    ComboResult r;
    UiRect screen = ui_rect(0.0f, 0.0f, rig->vp.width, rig->vp.height);
    UiRect box = ui_rect(10.0f, 10.0f, 110.0f, 10.0f + ui->m.button_height);
    // Registered first, so the box is on top of it.
    r.below = ui_interact(ui, ui_id(ui, STR("below")), screen, 0);
    r.chosen = ui_combo(ui, ui_id(ui, STR("combo")), box, count, selected, combo_item, 0, enabled);
    rig_end(rig);
    return r;
}

// The center of row `row` of the open list.
static void combo_row(Rig* rig, u32 row, f32 scroll, f32* x, f32* y) {
    const UiPopup* popup = &rig->vp.popups[0];
    *x = popup->rect.x0 + 30.0f;
    *y = popup->rect.y0 + rig->ui.m.popup_padding + ((f32)row + 0.5f) * rig->ui.m.popup_item_height - scroll;
}

static void test_combo(void) {
    ArenaMark mark = arena_mark(&g_arena);
    for (u32 i = 0; i < ARRAY_COUNT(g_combo_labels); ++i) snprintf(g_combo_labels[i], 16, "Item %03u", i);
    snprintf(g_combo_labels[3], 16, "Release");
    snprintf(g_combo_labels[5], 16, "Retail");
    Rig rig;
    rig_init(&rig, 400.0f, 500.0f);
    UiId id = ui_id(&rig.ui, STR("combo"));
    build_combo(&rig, 8, 2, 1);
    CHECK(!ui_combo_open(&rig.ui, id));

    // A click opens the list under the box with the selection highlighted;
    // releasing that click chooses nothing.
    click(&rig, 50.0f, 20.0f);
    ComboResult r = build_combo(&rig, 8, 2, 1);
    CHECK(ui_combo_open(&rig.ui, id) && r.chosen == -1 && !r.below.clicked);
    const UiPopup* popup = &rig.vp.popups[0];
    CHECK(popup->rect.y0 == 10.0f + rig.ui.m.button_height && popup->highlight == 2);
    CHECK(popup->rect.x1 - popup->rect.x0 >= 100.0f);
    // A click on a row chooses it and closes the list.
    f32 x, y;
    combo_row(&rig, 4, 0.0f, &x, &y);
    click(&rig, x, y);
    r = build_combo(&rig, 8, 2, 1);
    CHECK(r.chosen == 4 && !ui_combo_open(&rig.ui, id) && !r.below.clicked);

    // Keys: Down moves the highlight, a letter jumps to the next item
    // starting with it, Enter chooses.
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 4, 1);
    rig_move(&rig, 300.0f, 250.0f);   // away from the list
    rig_key(&rig, UI_KEY_DOWN, 0);
    build_combo(&rig, 8, 4, 1);
    CHECK(rig.vp.popups[0].highlight == 5);
    rig_key(&rig, 'R', 0);
    build_combo(&rig, 8, 4, 1);
    CHECK(rig.vp.popups[0].highlight == 3);   // wraps around to "Release"
    rig_key(&rig, 'R', 0);
    build_combo(&rig, 8, 4, 1);
    CHECK(rig.vp.popups[0].highlight == 5);
    rig_key(&rig, UI_KEY_HOME, 0);
    build_combo(&rig, 8, 4, 1);
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_combo(&rig, 8, 4, 1);
    CHECK(r.chosen == 0 && !ui_combo_open(&rig.ui, id));
    // Escape closes without choosing.
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 0, 1);
    rig_key(&rig, UI_KEY_ESCAPE, 0);
    r = build_combo(&rig, 8, 0, 1);
    CHECK(r.chosen == -1 && !ui_combo_open(&rig.ui, id));
    // A click outside closes it and goes nowhere else; so does a click on
    // the box itself.
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 0, 1);
    click(&rig, 300.0f, 250.0f);
    r = build_combo(&rig, 8, 0, 1);
    CHECK(r.chosen == -1 && !ui_combo_open(&rig.ui, id) && !r.below.clicked);
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 0, 1);
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 0, 1);
    CHECK(!ui_combo_open(&rig.ui, id));

    // Long lists scroll: 16 rows show, End reveals the last item, and the
    // list opens scrolled to the selection.
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 200, 0, 1);
    popup = &rig.vp.popups[0];
    f32 shown = popup->rect.y1 - popup->rect.y0 - 2.0f * rig.ui.m.popup_padding;
    CHECK(shown == 16.0f * rig.ui.m.popup_item_height);
    rig_key(&rig, UI_KEY_END, 0);
    build_combo(&rig, 200, 0, 1);
    rig_key(&rig, UI_KEY_ENTER, 0);
    r = build_combo(&rig, 200, 0, 1);
    CHECK(r.chosen == 199);
    // The list does not fit under the box in a short window: it is clamped
    // inside the window with fewer rows.
    rig.vp.height = 200.0f;
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 200, 150, 1);
    popup = &rig.vp.popups[0];
    CHECK(popup->rect.y0 >= 0.0f && popup->rect.y1 <= 200.0f);
    f32 scroll = ui_state(&rig.ui, ui_part_id(id, 1), 0)->f[0];
    CHECK(scroll > 0.0f);
    // The wheel scrolls it; a click chooses the row under the mouse.
    combo_row(&rig, 150, scroll, &x, &y);
    rig_move(&rig, x, y);
    build_combo(&rig, 200, 150, 1);
    ui_input_wheel(&rig.vp.input, -1.0f, 0.0f);
    build_combo(&rig, 200, 150, 1);
    f32 scrolled = ui_state(&rig.ui, ui_part_id(id, 1), 0)->f[0];
    CHECK(scrolled > scroll);
    u32 row = (u32)(scrolled / rig.ui.m.popup_item_height) + 2;
    combo_row(&rig, row, scrolled, &x, &y);
    click(&rig, x, y);
    r = build_combo(&rig, 200, 150, 1);
    CHECK(r.chosen == (s32)row && row > 150);
    rig.vp.height = 500.0f;

    // Disabled boxes do not open.
    click(&rig, 50.0f, 20.0f);
    build_combo(&rig, 8, 0, 0);
    build_combo(&rig, 8, 0, 0);
    CHECK(!ui_combo_open(&rig.ui, id));
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Terminal view

static TerminalScreen g_terminal;
static char g_terminal_out[4096];
static u32 g_terminal_length;

// Builds a frame with the terminal in (10, 10)-(410, 210); the keys the view
// left are checked by the caller before the frame ends.
static UiTerminalResult build_terminal_begin(Rig* rig, UiTerminalView* view) {
    Ui* ui = rig_begin(rig);
    UiTerminalResult result;
    ui_terminal(ui, ui_id(ui, STR("terminal")), ui_rect(10.0f, 10.0f, 410.0f, 210.0f), &g_terminal, view,
                g_terminal_out, &g_terminal_length, sizeof(g_terminal_out), &result);
    return result;
}

static UiTerminalResult build_terminal(Rig* rig, UiTerminalView* view) {
    UiTerminalResult result = build_terminal_begin(rig, view);
    rig_end(rig);
    return result;
}

static void test_feed_terminal(const char* text) {
    terminal_screen_feed(&g_terminal, text, (u32)strlen(text));
}

static b32 terminal_sent(const char* text, u32 length) {
    b32 same = g_terminal_length == length && memcmp(g_terminal_out, text, length) == 0;
    g_terminal_length = 0;
    return same;
}

#define TERMINAL_SENT(literal) terminal_sent((literal), (u32)sizeof(literal) - 1)

// The middle of a cell of the terminal drawn by build_terminal.
static void terminal_cell(Rig* rig, u32 column, u32 row, f32* x, f32* y) {
    const DrawFont* font = &rig->ui.font[UI_FONT_CODE];
    f32 cell_w = draw_text_width(font, STR(" "));
    f32 line_h = ceilf(font->line_height);
    f32 pad = rig->ui.m.padding * 0.5f;
    *x = 10.0f + pad + ((f32)column + 0.5f) * cell_w;
    *y = 10.0f + pad + ((f32)row + 0.5f) * line_h;
}

static void test_terminal_keys(void) {
    char out[32];
    u32 n;
#define KEY_IS(key, mods, modes, expected) \
    (n = ui_terminal_key_bytes((key), (mods), (modes), out, sizeof(out)), \
     n == sizeof(expected) - 1 && memcmp(out, (expected), n) == 0)
    CHECK(KEY_IS(UI_KEY_UP, 0, 0, "\x1b[A") && KEY_IS(UI_KEY_LEFT, 0, 0, "\x1b[D"));
    CHECK(KEY_IS(UI_KEY_UP, 0, TERMINAL_MODE_CURSOR_KEYS, "\x1bOA"));
    CHECK(KEY_IS(UI_KEY_RIGHT, UI_MOD_CTRL, 0, "\x1b[1;5C") && KEY_IS(UI_KEY_HOME, UI_MOD_SHIFT, 0, "\x1b[1;2H"));
    CHECK(KEY_IS(UI_KEY_END, 0, 0, "\x1b[F") && KEY_IS(UI_KEY_DELETE, 0, 0, "\x1b[3~"));
    CHECK(KEY_IS(UI_KEY_DELETE, UI_MOD_CTRL, 0, "\x1b[3;5~") && KEY_IS(UI_KEY_PAGE_UP, 0, 0, "\x1b[5~"));
    CHECK(KEY_IS(UI_KEY_F1, 0, 0, "\x1bOP") && KEY_IS(UI_KEY_F1 + 11, 0, 0, "\x1b[24~"));
    CHECK(KEY_IS(UI_KEY_F1 + 2, UI_MOD_SHIFT, 0, "\x1b[1;2R") && KEY_IS(UI_KEY_F1 + 7, 0, 0, "\x1b[19~"));
    CHECK(KEY_IS(UI_KEY_ENTER, 0, 0, "\r") && KEY_IS(UI_KEY_ENTER, UI_MOD_ALT, 0, "\x1b\r"));
    CHECK(KEY_IS(UI_KEY_BACKSPACE, 0, 0, "\x7f") && KEY_IS(UI_KEY_BACKSPACE, UI_MOD_CTRL, 0, "\x08"));
    CHECK(KEY_IS(UI_KEY_TAB, 0, 0, "\t") && KEY_IS(UI_KEY_TAB, UI_MOD_SHIFT, 0, "\x1b[Z"));
    CHECK(KEY_IS(UI_KEY_ESCAPE, 0, 0, "\x1b"));
    CHECK(KEY_IS('A', UI_MOD_CTRL, 0, "\x01") && KEY_IS('C', UI_MOD_CTRL, 0, "\x03") && KEY_IS('Z', UI_MOD_CTRL, 0, "\x1a"));
    CHECK(KEY_IS('X', UI_MOD_ALT, 0, "\x1bx") && KEY_IS('7', UI_MOD_ALT, 0, "\x1b" "7"));
    CHECK(ui_terminal_key_bytes(UI_KEY_SPACE, UI_MOD_CTRL, 0, out, sizeof(out)) == 1 && out[0] == 0);
    // Typed text comes as characters, not keys.
    CHECK(ui_terminal_key_bytes('A', 0, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes('A', UI_MOD_SHIFT, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes(UI_KEY_SPACE, 0, 0, out, sizeof(out)) == 0);
    // The application's keys: F5, F9, Ctrl+Shift, Alt+Shift and Ctrl+Alt
    // with letters, Ctrl with digits, plus and minus, Ctrl+`.
    CHECK(ui_terminal_key_bytes(UI_KEY_F1 + 4, 0, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes(UI_KEY_F1 + 4, UI_MOD_CTRL, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes(UI_KEY_F1 + 8, 0, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes('B', UI_MOD_CTRL | UI_MOD_SHIFT, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes('O', UI_MOD_ALT | UI_MOD_SHIFT, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes('O', UI_MOD_CTRL | UI_MOD_ALT, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes('0', UI_MOD_CTRL, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes(UI_KEY_PLUS, UI_MOD_CTRL, 0, out, sizeof(out)) == 0);
    CHECK(ui_terminal_key_bytes(UI_KEY_BACKQUOTE, UI_MOD_CTRL, 0, out, sizeof(out)) == 0);
    // Nothing is written past the buffer.
    CHECK(ui_terminal_key_bytes(UI_KEY_DELETE, UI_MOD_CTRL, 0, out, 3) == 0);
#undef KEY_IS
}

static void test_terminal_view(void) {
    ArenaMark mark = arena_mark(&g_arena);
    Rig rig;
    rig_init(&rig, 420.0f, 220.0f);
    rig.ui.clipboard_get = test_clipboard_get;
    rig.ui.clipboard_set = test_clipboard_set;
    CHECK(terminal_screen_init(&g_terminal, &g_arena, 200, 100, 200, 80, 24));
    UiTerminalView view;
    ui_terminal_view_init(&view);
    g_terminal_length = 0;
    // The screen gets the size that fits.
    UiTerminalResult result = build_terminal(&rig, &view);
    u32 columns = 0, rows = 0;
    ui_terminal_fit(&rig.ui, ui_rect(10.0f, 10.0f, 410.0f, 210.0f), &columns, &rows);
    CHECK(result.resized && view.columns == columns && view.rows == rows);
    CHECK(g_terminal.columns == columns && g_terminal.rows == rows && columns > 10 && rows > 3);
    CHECK(!build_terminal(&rig, &view).resized);
    // Nothing goes to the program without the focus; a click gives it.
    ui_input_char(&rig.vp.input, 'q');
    build_terminal(&rig, &view);
    CHECK(g_terminal_length == 0);
    f32 x, y;
    terminal_cell(&rig, 2, 1, &x, &y);
    click(&rig, x, y);
    result = build_terminal(&rig, &view);
    CHECK(ui_has_focus(&rig.ui, ui_id(&rig.ui, STR("terminal"))) && g_terminal_length == 0);
    CHECK(rig.vp.cursor == UI_CURSOR_TEXT);
    // Text and keys, in typing order.
    ui_input_char(&rig.vp.input, 'l');
    ui_input_char(&rig.vp.input, 's');
    rig_key(&rig, UI_KEY_LEFT, 0);
    ui_input_char(&rig.vp.input, 0xE9);
    rig_key(&rig, UI_KEY_ENTER, 0);
    result = build_terminal(&rig, &view);
    CHECK(result.typed && TERMINAL_SENT("ls\x1b[D\xC3\xA9\r"));
    // A key that types a character sends only the character (letters,
    // AltGr); Ctrl+letters are control characters.
    rig_key(&rig, 'Q', 0);
    ui_input_char(&rig.vp.input, 'q');
    rig_key(&rig, 'Q', UI_MOD_CTRL | UI_MOD_ALT);
    ui_input_char(&rig.vp.input, '@');
    rig_key(&rig, 'C', UI_MOD_CTRL);
    rig_key(&rig, UI_KEY_SPACE, UI_MOD_CTRL);
    ui_input_char(&rig.vp.input, ' ');
    build_terminal(&rig, &view);
    CHECK(terminal_sent("q@\x03\0", 4));
    // The application's keys stay for its shortcuts.
    rig_key(&rig, 'B', UI_MOD_CTRL | UI_MOD_SHIFT);
    rig_key(&rig, UI_KEY_F1 + 4, 0);
    rig_key(&rig, 'P', UI_MOD_CTRL);
    build_terminal_begin(&rig, &view);
    CHECK(!rig.vp.input.keys[0].consumed && !rig.vp.input.keys[1].consumed && rig.vp.input.keys[2].consumed);
    rig_end(&rig);
    CHECK(TERMINAL_SENT("\x10"));

    // Output shows; the cursor follows it.
    const char* text = "hello world\r\nsecond line";
    terminal_screen_feed(&g_terminal, text, (u32)strlen(text));
    build_terminal(&rig, &view);
    CHECK(g_terminal.cursor.x == 11 && g_terminal.cursor.y == 1);
    // Dragging selects; Ctrl+C copies the selection (not an interrupt).
    f32 x2, y2;
    terminal_cell(&rig, 0, 0, &x, &y);
    terminal_cell(&rig, 4, 0, &x2, &y2);
    rig_move(&rig, x, y);
    build_terminal(&rig, &view);
    rig_press(&rig, UI_BUTTON_LEFT);
    build_terminal(&rig, &view);
    rig_move(&rig, x2, y2);
    build_terminal(&rig, &view);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_terminal(&rig, &view);
    CHECK(view.selected);
    g_clipboard[0] = 0;
    rig_key(&rig, 'C', UI_MOD_CTRL);
    build_terminal(&rig, &view);
    CHECK(strcmp(g_clipboard, "hello") == 0 && g_terminal_length == 0 && !view.selected);
    // Selections across lines end lines with CRLF and drop trailing spaces.
    view.selected = 1;
    view.anchor_line = g_terminal.lines_dropped;
    view.anchor_column = 6;
    view.head_line = g_terminal.lines_dropped + 1;
    view.head_column = 5;
    char copied[64];
    u32 n = ui_terminal_selection_text(&g_terminal, &view, copied, sizeof(copied));
    CHECK(str_make(copied, n) == STR("world\r\nsecond"));
    CHECK(ui_terminal_selection_text(&g_terminal, &view, copied, 4) <= 4);
    // A double click selects a word; a right click copies it.
    terminal_cell(&rig, 8, 0, &x, &y);
    rig_move(&rig, x, y);
    ui_input_button(&rig.vp.input, UI_BUTTON_LEFT, 1, 1);
    rig_release(&rig, UI_BUTTON_LEFT);
    build_terminal(&rig, &view);
    CHECK(view.selected && view.anchor_column == 6 && view.head_column == 10);
    ui_input_button(&rig.vp.input, UI_BUTTON_RIGHT, 1, 0);
    ui_input_button(&rig.vp.input, UI_BUTTON_RIGHT, 0, 0);
    build_terminal(&rig, &view);
    CHECK(strcmp(g_clipboard, "world") == 0 && !view.selected && g_terminal_length == 0);
    // Without a selection a right click pastes; line breaks become Enter.
    strcpy(g_clipboard, "dir\r\ncd ..\n");
    ui_input_button(&rig.vp.input, UI_BUTTON_RIGHT, 1, 0);
    ui_input_button(&rig.vp.input, UI_BUTTON_RIGHT, 0, 0);
    build_terminal(&rig, &view);
    CHECK(TERMINAL_SENT("dir\rcd ..\r"));
    // With bracketed paste the text is framed and keeps no escapes.
    test_feed_terminal("\x1b[?2004h");
    strcpy(g_clipboard, "a\x1b[201~b");
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_terminal(&rig, &view);
    CHECK(TERMINAL_SENT("\x1b[200~a[201~b\x1b[201~"));
    test_feed_terminal("\x1b[?2004l");
    // A paste that does not fit is refused whole.
    g_terminal_length = sizeof(g_terminal_out) - 4;
    strcpy(g_clipboard, "too long");
    rig_key(&rig, 'V', UI_MOD_CTRL);
    build_terminal(&rig, &view);
    CHECK(g_terminal_length == sizeof(g_terminal_out) - 4);
    g_terminal_length = 0;

    // The wheel scrolls into the scrollback; output keeps the view in place;
    // typing returns to the screen.
    for (u32 i = 0; i < 60; ++i) {
        char line[32];
        int len = snprintf(line, sizeof(line), "\r\nline %u", i);
        terminal_screen_feed(&g_terminal, line, (u32)len);
    }
    build_terminal(&rig, &view);
    CHECK(terminal_scrollback_count(&g_terminal) > 40 && view.scroll_back == 0);
    rig_move(&rig, 200.0f, 100.0f);
    ui_input_wheel(&rig.vp.input, 1.0f, 0.0f);
    build_terminal(&rig, &view);
    CHECK(view.scroll_back == 3);
    test_feed_terminal("\r\nmore\r\nlines");
    build_terminal(&rig, &view);
    CHECK(view.scroll_back == 5);
    rig_key(&rig, UI_KEY_PAGE_UP, UI_MOD_SHIFT);
    build_terminal(&rig, &view);
    CHECK(view.scroll_back == 5 + rows && g_terminal_length == 0);
    ui_input_char(&rig.vp.input, 'x');
    build_terminal(&rig, &view);
    CHECK(view.scroll_back == 0 && TERMINAL_SENT("x"));

    // The scroll bar is always there: an empty track without scrollback.
    UiRect bar = ui_rect(410.0f - rig.ui.m.scrollbar_width, 10.0f, 410.0f, 210.0f);
    test_feed_terminal("\x1b[?1049h");
    build_terminal(&rig, &view);
    CHECK(terminal_scrollback_count(&g_terminal) == 0 && rig_filled(&rig, bar, rig.ui.colors.scrollbar));
    // On the alternate screen (a pager, an editor) the wheel sends Up and
    // Down, one per line, in the program's cursor key mode.
    rig_move(&rig, 200.0f, 100.0f);
    ui_input_wheel(&rig.vp.input, 1.0f, 0.0f);
    build_terminal(&rig, &view);
    CHECK(view.scroll_back == 0 && TERMINAL_SENT("\x1b[A\x1b[A\x1b[A"));
    test_feed_terminal("\x1b[?1h");
    ui_input_wheel(&rig.vp.input, -0.25f, 0.0f);
    build_terminal(&rig, &view);
    CHECK(TERMINAL_SENT("\x1bOB"));
    // Lines that do not all fit the input are not sent at all.
    g_terminal_length = sizeof(g_terminal_out) - 4;
    ui_input_wheel(&rig.vp.input, 1.0f, 0.0f);
    build_terminal(&rig, &view);
    CHECK(g_terminal_length == sizeof(g_terminal_out) - 4);
    g_terminal_length = 0;
    // Ctrl + wheel is left to the application (zoom).
    rig.vp.input.modifiers = UI_MOD_CTRL;
    ui_input_wheel(&rig.vp.input, 1.0f, 0.0f);
    build_terminal(&rig, &view);
    rig.vp.input.modifiers = 0;
    CHECK(g_terminal_length == 0);
    test_feed_terminal("\x1b[?1l\x1b[?1049l");
    build_terminal(&rig, &view);
    CHECK(terminal_scrollback_count(&g_terminal) > 40 && g_terminal_length == 0);

    // Steady frames use the same memory and no heap.
    build_terminal(&rig, &view);
    build_terminal(&rig, &view);
    u64 used = rig.frames[rig.frame_index].used;
    PlatformMemoryCounters before, after;
    platform_memory_counters(&before);
    for (u32 i = 0; i < 10; ++i) {
        build_terminal(&rig, &view);
        CHECK(rig.frames[rig.frame_index].used == used);
    }
    platform_memory_counters(&after);
    CHECK(after.heap_bytes == before.heap_bytes);
    arena_restore(mark);
}

int main(void) {
    const u64 size = MB(96);
    void* block = platform_alloc_block(size);
    if (!block) {
        printf("cannot allocate test memory\n");
        return 1;
    }
    arena_init(&g_arena, block, size, "ui tests");
    u32 font_size = test_font_build(g_font_data, sizeof(g_font_data));
    CHECK(font_size > 0 && font_init(&g_font, g_font_data, font_size, 0));

    test_layout_cuts();
    test_ids();
    test_state_table();
    test_click_behavior();
    test_layers_and_clipping();
    test_menu_bar_with_the_mouse();
    test_menu_bar_with_the_keyboard();
    test_context_menu();
    test_message_box();
    test_title_bar_hits();
    test_frames_settle_and_stay_constant();
    test_tree_view_large_list();
    test_tree_view_expand_and_navigate();
    test_splitter_and_tabs();
    test_tab_tooltip();
    test_text_field();
    test_create_dialog();
    test_create_dialog_without_choices();
    test_list_view();
    test_combo();
    test_editor_view();
    test_code_colors();
    test_app_mark();
    test_goldens();
    {
        u64 worker_size = completion_worker_memory_required(65536);
        // Most of it the assemblies' types and members (with the types their signatures name), the metadata of
        // the one being read, and the three snapshots of the types C# colors.
        CHECK(completion_worker_init(&g_worker, &g_arena, 0, 65536, 0, 0, 0) &&
              worker_size < MB(27) + DOTNET_METADATA_BYTES + COMPLETION_BUFFERS * dotnet_colors_memory_required());
        CHECK(dotnet_colors_memory_required() < MB(4));
    }
    test_completion_view();
    test_quick_actions_view();
    test_completion_golden();
    completion_worker_shutdown(&g_worker);
    test_dock_view();
    test_dock_locate();
    test_dock_golden();
    test_terminal_keys();
    test_terminal_view();

    platform_free_block(block, size);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
