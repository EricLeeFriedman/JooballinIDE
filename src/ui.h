// ui.h - the immediate-mode user interface core.
//
// Widgets are function calls made every frame: they lay themselves out by
// cutting rectangles, record quads into draw lists and report how the user
// interacted with them. Nothing about a widget is stored unless it has to
// survive between frames; such state lives in a fixed table keyed by the
// widget's id (UiState).
//
// Hit testing uses the geometry of the previous frame, which is what is on
// the screen when the user clicks: interactive widgets register their
// rectangles in the frame's hit list, and at the start of the next frame the
// topmost rectangle under the mouse names the hot widget. Popups and overlays
// draw into higher layers, which are also hit first.
//
// One Ui serves every OS window. Each window owns a UiViewport with its own
// input, hit lists, popups and DPI scale; frames are built one viewport at a
// time. All memory is carved out at init (state table, hit lists) or from the
// caller's frame arena (draw lists); building a frame never allocates
// otherwise.
#pragma once

#include "draw.h"

typedef u64 UiId;

// ---------------------------------------------------------------------------
// Rectangles and layout.

struct UiRect {
    f32 x0, y0, x1, y1;
};

inline UiRect ui_rect(f32 x0, f32 y0, f32 x1, f32 y1) {
    UiRect r;
    r.x0 = x0;
    r.y0 = y0;
    r.x1 = x1;
    r.y1 = y1;
    return r;
}

inline f32 ui_width(UiRect r) { return r.x1 - r.x0; }
inline f32 ui_height(UiRect r) { return r.y1 - r.y0; }
inline b32 ui_contains(UiRect r, f32 x, f32 y) { return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1; }

// Rectangle cutting: each call removes a strip from one side of `r` and
// returns it. Cuts larger than the rectangle take all of it.
UiRect ui_cut_left(UiRect* r, f32 amount);
UiRect ui_cut_right(UiRect* r, f32 amount);
UiRect ui_cut_top(UiRect* r, f32 amount);
UiRect ui_cut_bottom(UiRect* r, f32 amount);
UiRect ui_shrink(UiRect r, f32 amount);
UiRect ui_intersect(UiRect a, UiRect b);
// Rounds to whole pixels.
UiRect ui_snap(UiRect r);

// ---------------------------------------------------------------------------
// Input.

enum UiButton {
    UI_BUTTON_LEFT = 0,
    UI_BUTTON_RIGHT,
    UI_BUTTON_MIDDLE,
    UI_BUTTON_COUNT,
};

enum UiModifier {
    UI_MOD_CTRL = 1,
    UI_MOD_SHIFT = 2,
    UI_MOD_ALT = 4,
};

// Key codes. Letters and digits use their (uppercase) ASCII codes.
enum UiKey {
    UI_KEY_NONE = 0,
    UI_KEY_BACKSPACE = 8,
    UI_KEY_TAB = 9,
    UI_KEY_ENTER = 13,
    UI_KEY_ESCAPE = 27,
    UI_KEY_SPACE = 32,
    UI_KEY_LEFT = 0x100,
    UI_KEY_RIGHT,
    UI_KEY_UP,
    UI_KEY_DOWN,
    UI_KEY_HOME,
    UI_KEY_END,
    UI_KEY_PAGE_UP,
    UI_KEY_PAGE_DOWN,
    UI_KEY_INSERT,
    UI_KEY_DELETE,
    UI_KEY_PLUS,
    UI_KEY_MINUS,
    UI_KEY_ALT,        // Alt pressed and released on its own, or F10: menu bar keyboard mode
    UI_KEY_MENU,       // the context menu key (or Shift+F10)
    UI_KEY_F1 = 0x120, // UI_KEY_F1 + n - 1 for Fn
};

#define UI_MAX_KEYS 64
#define UI_MAX_TEXT 64

struct UiKeyEvent {
    u16 key;
    u8  modifiers;
    u8  consumed;
};

// Input gathered between two frames of one viewport. The platform layer
// feeds events in; ui_end_frame clears the per-frame events.
struct UiInput {
    f32 mouse_x;
    f32 mouse_y;
    b32 mouse_inside;
    u8  buttons_down;       // bit (1 << UiButton) per button
    u8  buttons_pressed;    // went down since the last frame
    u8  buttons_released;   // went up since the last frame
    u8  double_clicks;      // presses that were double clicks
    u8  modifiers;          // UiModifier bits currently held
    f32 wheel;              // notches, positive away from the user
    f32 wheel_x;            // notches, positive to the right
    u32 key_count;
    UiKeyEvent keys[UI_MAX_KEYS];
    u32 text_count;
    u32 text[UI_MAX_TEXT];  // typed characters (Unicode code points)
    b32 focused;            // the window has the keyboard focus
};

void ui_input_mouse_move(UiInput* input, f32 x, f32 y);
void ui_input_mouse_leave(UiInput* input);
void ui_input_button(UiInput* input, u32 button, b32 down, b32 double_click);
void ui_input_wheel(UiInput* input, f32 notches, f32 horizontal_notches);
void ui_input_key(UiInput* input, u16 key, u8 modifiers);
void ui_input_char(UiInput* input, u32 codepoint);
// Clears the events of a frame (presses, releases, wheel, keys, text).
void ui_input_clear_events(UiInput* input);

// ---------------------------------------------------------------------------
// Theme.

enum UiFont {
    UI_FONT_UI = 0,
    UI_FONT_CODE,
    UI_FONT_ICON,   // optional symbol font (Segoe Fluent Icons / Segoe MDL2 Assets)
    UI_FONT_COUNT,
};

// Code points in the symbol font.
#define UI_ICON_MINIMIZE 0xE921
#define UI_ICON_MAXIMIZE 0xE922
#define UI_ICON_RESTORE 0xE923
#define UI_ICON_CLOSE 0xE8BB
#define UI_ICON_CHEVRON_RIGHT 0xE76C
#define UI_ICON_CHECK 0xE73E

struct UiColors {
    u32 background;
    u32 panel;
    u32 border;
    u32 title_bar;
    u32 title_text;
    u32 title_text_inactive;
    u32 text;
    u32 text_dim;
    u32 text_disabled;
    u32 accent;
    u32 accent_text;
    u32 hover;
    u32 pressed;
    u32 selection;
    u32 popup;
    u32 popup_border;
    u32 popup_hover;
    u32 separator;
    u32 status_bar;
    u32 status_text;
    u32 close_hover;
    u32 backdrop;       // dims the window behind modal dialogs
    u32 button;
    u32 button_border;
    u32 focus;
};

// Sizes in pixels at the viewport's scale.
struct UiMetrics {
    f32 scale;
    f32 padding;
    f32 title_height;
    f32 caption_button_width;
    f32 menu_title_padding;
    f32 popup_padding;
    f32 popup_item_height;
    f32 popup_min_width;
    f32 separator_height;
    f32 status_height;
    f32 resize_border;    // the draggable top edge of a window without a native caption
    f32 border;
    f32 button_height;
};

// ---------------------------------------------------------------------------
// Hit lists.

enum UiHitFlags {
    UI_HIT_CAPTION = 1,    // moves the window (title bar background)
    UI_HIT_MINIMIZE = 2,
    UI_HIT_MAXIMIZE = 4,
    UI_HIT_CLOSE = 8,
    UI_HIT_BLOCK = 16,     // swallows input for everything below (modal backdrop)
};

enum UiLayer {
    UI_LAYER_BASE = 0,
    UI_LAYER_POPUP,
    UI_LAYER_OVERLAY,
    UI_LAYER_COUNT,
};

struct UiHitList {
    UiId*   ids;
    UiRect* rects;
    u8*     layers;
    u8*     flags;
    u32     count;
    u32     capacity;
};

// ---------------------------------------------------------------------------
// Retained widget state.

// Small general-purpose state of one widget. Fresh entries are zeroed.
struct UiState {
    f32 f[4];
    s32 i[4];
};

struct UiStateTable {
    u64*     keys;        // open addressing, 0 = empty
    u32*     slots;
    u32      mask;
    UiState* states;
    UiId*    slot_ids;
    u64*     last_frame;
    u32      capacity;
    u32      count;
};

// ---------------------------------------------------------------------------
// Viewports.

#define UI_MAX_POPUPS 4

// An open popup menu. Level 0 is a menu bar menu or a context menu; deeper
// levels are submenus.
struct UiPopup {
    UiId   owner;       // menu bar or context menu that opened it
    f32    x, y;        // requested top-left corner
    f32    flip_x;      // right edge of the parent item, for submenus that flip left
    s32    highlight;   // highlighted item, or -1
    UiRect rect;        // where it was drawn last
    u32    item_count;
    b32    keyboard;    // opened or driven by the keyboard
};

struct UiViewport {
    UiInput   input;
    f32       width;
    f32       height;
    f32       scale;          // DPI / 96
    b32       maximized;
    b32       active;         // the window is the foreground window
    UiHitList hits[2];        // the frame being built and the last complete one
    u32       hit_current;
    UiId      hot;            // topmost widget under the mouse
    u8        hot_layer;
    u8        hot_flags;
    u32       cursor;         // UiCursor requested by the frame
    b32       needs_frame;    // the frame changed what the next one shows
    UiPopup   popups[UI_MAX_POPUPS];
    u32       popup_count;
    s32       menu_bar_focus; // keyboard-selected menu bar title, or -1
    s32       menu_bar_open;  // menu bar menu that is open, or -1
    UiId      menu_bar_id;
    s32       dismissed_menu; // menu bar menu closed by a click this frame, or -1
    UiId      modal;          // the modal dialog shown in this viewport, or 0
    b32       modal_seen;     // the modal dialog was drawn this frame
    b32       defer_keys;     // keep unconsumed key events for the next frame
};

enum UiCursor {
    UI_CURSOR_ARROW = 0,
    UI_CURSOR_TEXT,
    UI_CURSOR_HAND,
    UI_CURSOR_SIZE_WE,
    UI_CURSOR_SIZE_NS,
    UI_CURSOR_SIZE_ALL,
};

// ---------------------------------------------------------------------------
// The UI.

#define UI_ID_STACK 64
#define UI_CLIP_STACK 32

struct Ui {
    UiColors     colors;
    b32          light;
    const Font*  fonts[UI_FONT_COUNT];   // null for missing fonts
    f32          font_points[UI_FONT_COUNT];
    GlyphAtlas*  atlas;
    Arena*       scratch;
    UiStateTable state;
    u64          frame;
    UiId         active;            // widget holding the mouse
    UiViewport*  active_viewport;
    f32          press_x, press_y;  // where the active widget was pressed
    UiId         focus;             // widget receiving keys and text

    // The frame being built.
    UiViewport*  vp;
    UiMetrics    m;
    DrawFont     font[UI_FONT_COUNT];
    DrawList     layers[UI_LAYER_COUNT];
    const DrawList* layer_lists[UI_LAYER_COUNT];
    u32          layer;
    b32          in_menu;           // menu code is reading keys
    b32          in_modal;          // the modal dialog is reading keys
    UiId         id_stack[UI_ID_STACK];
    u32          id_depth;
};

// Carves the state table from `arena`.
b32  ui_init(Ui* ui, Arena* arena, u32 state_capacity);
u64  ui_memory_required(u32 state_capacity);
void ui_set_theme(Ui* ui, b32 light);
// `font_id` values passed to the glyph atlas are the UiFont indexes.
void ui_set_fonts(Ui* ui, const Font* text, f32 text_points, const Font* code, f32 code_points, const Font* icon);
b32  ui_viewport_init(UiViewport* vp, Arena* arena, u32 hit_capacity);
u64  ui_viewport_memory_required(u32 hit_capacity);

// Starts building a frame of `vp` (whose width, height and scale are set by
// the caller). Draw lists for every layer are carved from `frame_arena`,
// `quad_capacity` quads in total.
b32  ui_begin_frame(Ui* ui, UiViewport* vp, GlyphAtlas* atlas, Arena* scratch, Arena* frame_arena,
                    u32 quad_capacity);
// Finishes the frame: returns the layer draw lists (UI_LAYER_COUNT of them,
// in drawing order) and clears the frame's input events.
const DrawList* const* ui_end_frame(Ui* ui);

// Ids: hashes of a label or number combined with the enclosing ids.
UiId ui_id(Ui* ui, String label);
UiId ui_id_int(Ui* ui, u64 value);
void ui_push_id(Ui* ui, UiId id);
void ui_pop_id(Ui* ui);

// Retained state of `id` (zeroed on first use). Entries untouched for the
// longest time are reused when the table is full.
UiState* ui_state(Ui* ui, UiId id, b32* created);

// Topmost hit at a point in the last complete frame of `vp` (0 when none).
// Call it between frames (the platform layer answering hit tests).
UiId ui_hit_test(const UiViewport* vp, f32 x, f32 y, u8* out_flags, u8* out_layer);

// ---------------------------------------------------------------------------
// Drawing.

enum UiAlign {
    UI_ALIGN_LEFT = 0,
    UI_ALIGN_CENTER,
    UI_ALIGN_RIGHT,
};

// Switches the layer drawn to; returns the previous one.
u32  ui_set_layer(Ui* ui, u32 layer);
void ui_set_clip(Ui* ui, UiRect clip);
void ui_reset_clip(Ui* ui);
void ui_fill(Ui* ui, UiRect r, u32 color);
void ui_outline(Ui* ui, UiRect r, f32 thickness, u32 color);
f32  ui_text_width(Ui* ui, u32 font, String text);
// Draws a line of text vertically centered in `r`; returns its right edge.
f32  ui_text(Ui* ui, u32 font, UiRect r, String text, u32 color, u32 align);
// Draws a label whose '&' marks the mnemonic character, which is underlined
// when `underline` is set. Returns its width.
f32  ui_label_width(Ui* ui, u32 font, String label);
f32  ui_label(Ui* ui, u32 font, UiRect r, String label, u32 color, u32 align, b32 underline);
// Draws a symbol from the icon font (or a simple fallback shape when the
// font is missing) centered in `r`.
void ui_icon(Ui* ui, UiRect r, u32 icon, u32 color);

// ---------------------------------------------------------------------------
// Interaction.

struct UiResponse {
    b32 hovered;
    b32 pressed;         // left button went down on the widget this frame
    b32 held;            // the widget holds the mouse
    b32 clicked;         // left button released over the widget it was pressed on
    b32 double_clicked;
    b32 right_clicked;   // right button released over the widget
};

// Registers `r` for hit testing under `id` in the current layer.
void ui_register_hit(Ui* ui, UiId id, UiRect r, u8 flags);
// Button behavior: registers the hit and tracks press, hold and click.
UiResponse ui_interact(Ui* ui, UiId id, UiRect r, u8 flags);
// Consumes an unconsumed key press with exactly these modifiers.
b32  ui_key(Ui* ui, u16 key, u8 modifiers);
// Consumes an unconsumed key press regardless of modifiers; returns them.
b32  ui_key_any(Ui* ui, u16 key, u8* modifiers);
// The first key event nobody has consumed, for widgets that handle keys in
// order (null when there is none, or when keys belong to a menu or dialog).
UiKeyEvent* ui_next_key(Ui* ui);
// Keeps this frame's unconsumed key events for the next frame. Used when a
// key changes who receives keys (a menu opening or closing), so the keys
// typed after it reach their new receiver in order.
void ui_defer_keys(Ui* ui);

// ---------------------------------------------------------------------------
// Menus.

enum UiMenuFlags {
    UI_MENU_SEPARATOR = 1,
    UI_MENU_CHECKED = 2,
    UI_MENU_DISABLED = 4,
};

struct UiMenuItem {
    String label;               // '&' marks the mnemonic
    String shortcut;            // shown on the right, e.g. "Ctrl+O"
    u32    command;             // returned when chosen (0 for separators and submenus)
    u32    flags;
    const UiMenuItem* children; // submenu items
    u32    child_count;
};

struct UiMenu {
    String title;               // '&' marks the mnemonic
    const UiMenuItem* items;
    u32    item_count;
};

// A row of menu titles laid out from the left of `r`. Returns the command
// chosen this frame (0 when none) and the width used in *used_width. Clicks,
// hovering while open, Alt (keyboard mode), Alt+mnemonic, arrows, Enter,
// Escape and item mnemonics work as in Windows menus.
u32  ui_menu_bar(Ui* ui, UiRect r, const UiMenu* menus, u32 menu_count, f32* used_width);
// Opens the context menu of `owner` at a point. Menus opened from the
// keyboard start with their first item highlighted.
void ui_open_context_menu(Ui* ui, UiId owner, f32 x, f32 y, b32 keyboard);
b32  ui_context_menu_open(Ui* ui, UiId owner);
// Draws the context menu of `owner` when it is open; returns the command
// chosen this frame.
u32  ui_context_menu(Ui* ui, UiId owner, const UiMenuItem* items, u32 item_count);
void ui_close_popups(Ui* ui);

// ---------------------------------------------------------------------------
// Dialogs and window chrome.

// A modal message box centered in the viewport. Call it every frame while it
// should be shown. Returns 1 + the index of the button chosen (Enter chooses
// `default_button`, Escape the last button), or 0 while it stays open.
u32  ui_message_box(Ui* ui, UiId id, String title, String message, const String* buttons, u32 button_count,
                    u32 default_button);

enum UiChromeAction {
    UI_CHROME_NONE = 0,
    UI_CHROME_MINIMIZE,
    UI_CHROME_MAXIMIZE,
    UI_CHROME_RESTORE,
    UI_CHROME_CLOSE,
};

// The title bar of a window without a native caption: an app mark, the menu
// bar, the title and the minimize, maximize/restore and close buttons. The
// background is registered as UI_HIT_CAPTION and the buttons with their own
// flags so the platform layer can answer non-client hit tests. Returns the
// window button chosen; the menu command chosen goes to *command.
u32  ui_title_bar(Ui* ui, UiRect r, String title, const UiMenu* menus, u32 menu_count, u32* command);
void ui_status_bar(Ui* ui, UiRect r, String left, String right);
