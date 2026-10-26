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

#include "arena.h"
#include "platform.h"
#include "render_cpu.h"
#include "ui.h"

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
    arena_restore(mark);
}

int main(void) {
    const u64 size = MB(64);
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
    test_goldens();

    platform_free_block(block, size);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
