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

#include "render/draw.h"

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
    UI_KEY_BACKQUOTE,  // the key left of 1 (` on US keyboards)
    UI_KEY_F1 = 0x120, // UI_KEY_F1 + n - 1 for Fn
    UI_KEY_BACK = 0x140, // the mouse's back button (or Browser Back); sent without modifiers
    UI_KEY_FORWARD,      // the mouse's forward button (or Browser Forward)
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
    u8  text_keys[UI_MAX_TEXT]; // key events that came before each character
    b32 focused;            // the window has the keyboard focus
    b32 mouse_rested;       // the mouse has rested since it last moved (tooltips)
};

void ui_input_mouse_move(UiInput* input, f32 x, f32 y);
void ui_input_mouse_leave(UiInput* input);
// The mouse has rested where it is for the system's hover time (Windows
// reports WM_MOUSEHOVER). Moving it, pressing a button, turning the wheel or
// leaving the window ends the rest.
void ui_input_mouse_rest(UiInput* input);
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
#define UI_ICON_CHEVRON_DOWN 0xE70D
#define UI_ICON_CHECK 0xE73E
#define UI_ICON_PIN 0xE718      // docked: Auto Hide
#define UI_ICON_UNPIN 0xE77A    // auto-hidden: dock again
#define UI_ICON_SWITCH 0xE8AB   // two arrows, right and left: Track Active Item

#define UI_CODE_COLORS 12        // one per SyntaxKind (syntax.h)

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
    u32 selection_inactive;   // selected rows of a widget without the focus
    u32 scrollbar;            // track
    u32 thumb;
    u32 thumb_hover;
    u32 tab_bar;
    u32 tab_active;           // the active tab of the focused tab bar
    u32 tab_active_inactive;  // the active tab of another tab bar
    u32 tab_text;             // text of tabs that are not active
    u32 code[UI_CODE_COLORS]; // source text by SyntaxKind (syntax.h)
    u32 caret;
    u32 match;                // background of find matches
    u32 line_number;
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
    f32 scrollbar_width;
    f32 row_height;       // tree and list rows
    f32 indent;           // tree depth step
    f32 icon_size;        // small icons (16 px at 96 DPI)
    f32 tab_height;
    f32 splitter;         // the draggable gap between panes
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
    UiId      tooltip_id;     // widget whose tooltip shows, or 0
    f32       tooltip_x;      // where the mouse was when it appeared
    f32       tooltip_y;
    String    tooltip_text;   // this frame's tooltip (the caller's text)
    b32       tooltip_seen;   // a widget asked for its tooltip this frame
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

// The platform's clipboard, as UTF-8. `get` returns text copied into `arena`.
typedef String (*UiClipboardGetFn)(void* user, Arena* arena);
typedef void (*UiClipboardSetFn)(void* user, String text);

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
    UiClipboardGetFn clipboard_get; // optional
    UiClipboardSetFn clipboard_set;
    void*        clipboard_user;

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
// Forgets everything about the viewport (input, popups, hits) but keeps its
// hit list storage, for a window made again.
void ui_viewport_reset(UiViewport* vp);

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
// A second id derived from `id` (independent of the id stack), for the
// parts of a widget or for ids the application computes.
UiId ui_part_id(UiId id, u64 part);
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
// Byte offset of the character boundary nearest to `x` pixels into the text.
u32  ui_text_hit(Ui* ui, u32 font, String text, f32 x);
// Draws a line of text vertically centered in `r`; returns its right edge.
f32  ui_text(Ui* ui, u32 font, UiRect r, String text, u32 color, u32 align);
// Draws a line of text written top to bottom (glyphs turned a quarter turn
// clockwise), horizontally centered in `r` from its top; returns its bottom.
f32  ui_text_vertical(Ui* ui, u32 font, UiRect r, String text, u32 color);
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
// Whether keys may go to ordinary widgets now (not while a menu or a modal
// dialog of the viewport takes them).
b32  ui_keys_available(const Ui* ui);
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

// A tooltip for widget `id`: `text` in a small box under the mouse, drawn
// above everything at the end of the frame. It appears once the mouse rests
// on the widget, stays while the mouse is over it, moves straight to the
// next widget with a tooltip while one shows (as Windows tooltips do), and
// hides on a press. Call it every frame the widget is drawn; `text` must
// stay valid until ui_end_frame. Empty text shows nothing.
void ui_tooltip(Ui* ui, UiId id, String text);

// Keyboard focus: the widget that receives keys typed without a modifier.
inline void ui_set_focus(Ui* ui, UiId id) { ui->focus = id; }
inline b32  ui_has_focus(const Ui* ui, UiId id) { return id != 0 && ui->focus == id; }

// ---------------------------------------------------------------------------
// Widgets (ui_widgets.cpp).

// Draws an image of the atlas's image page at its own size, centered in `r`.
void ui_image(Ui* ui, UiRect r, DrawImage image, u32 tint);

// Whether the mouse is over `r` and nothing drawn in a higher layer covers it.
b32  ui_mouse_over(Ui* ui, UiRect r);
// Scrolls *offset by `step` pixels per wheel notch when the mouse is over `r`
// (without Ctrl, which is left for zooming), clamped to [0, max_offset].
// The wheel is consumed so enclosing views do not scroll as well. Returns 1
// when the offset changed.
b32  ui_wheel_scroll(Ui* ui, UiRect r, f32 step, f32 max_offset, f32* offset);

// A scroll bar for `content` pixels shown in a view of `view` pixels. The
// thumb can be dragged; pressing the track pages towards the mouse. *offset
// is clamped to [0, content - view]. Nothing is drawn when everything fits.
// Returns 1 when the offset changed.
b32  ui_scrollbar(Ui* ui, UiId id, UiRect r, b32 horizontal, f32 content, f32 view, f32* offset);

// The gap between two panes. Dragging it moves *position (a coordinate along
// the axis the gap separates: x for a vertical gap) with the mouse, clamped
// to [min, max]. Returns 1 when the position changed.
b32  ui_splitter(Ui* ui, UiId id, UiRect r, b32 vertical, f32* position, f32 min, f32 max);

enum UiTabFlags {
    UI_TAB_DIRTY = 1,   // unsaved changes: the label gets a '*'
};

struct UiTab {
    String    label;
    DrawImage icon;
    u32       flags;
    u64       key;      // stays with the tab when tabs move (unique in the bar)
    String    tooltip;  // shown when the mouse rests on the tab (a file's full path); empty: none
};

struct UiTabResult {
    s32 clicked;        // tab pressed this frame, or -1
    s32 closed;         // tab whose close button or middle click closed it, or -1
    s32 moved;          // tab dragged along the bar past a neighbor, or -1 ...
    s32 moved_to;       // ... and the index it should move to
    s32 dragged;        // tab dragged out of the bar, or -1
    s32 context;        // tab right clicked, or -1 (at the mouse)
};

// A row of tabs. `active` is the selected tab (-1 for none); `focused` draws
// it in the accent color. Tabs shrink to share the width when they do not
// fit. Dragging a tab along the bar reports where it should move (the
// caller reorders the tabs; keys keep the drag going); dragging it away from
// the bar reports `dragged` while the button is held.
UiTabResult ui_tab_bar(Ui* ui, UiId id, UiRect r, const UiTab* tabs, u32 count, s32 active, b32 focused);

enum UiTreeRowFlags {
    UI_TREE_HAS_CHILDREN = 1,
    UI_TREE_EXPANDED = 2,
    UI_TREE_DIM = 4,     // drawn with the dim text color
};

struct UiTreeRow {
    String    label;
    DrawImage icon;
    u32       depth;
    u32       flags;     // UiTreeRowFlags
};

// Describes one visible row; called only for rows on screen (and for the
// rows keyboard navigation walks over).
typedef void (*UiTreeRowFn)(void* user, u32 row, UiTreeRow* out);

// Retained state of a tree view, owned by the caller.
struct UiTreeView {
    f32 scroll;      // pixels
    u32 selected;    // selected row, or INVALID_INDEX
    u32 reveal;      // row to scroll into view in the next frame, or INVALID_INDEX
};

// What the user did in one frame. Rows are INVALID_INDEX when nothing
// happened. Expanding or collapsing is left to the caller (`toggled`), which
// then passes the new rows in the next frame.
struct UiTreeResult {
    u32 selected;    // row newly selected (mouse or keys)
    u32 toggled;     // row whose children to show or hide
    u32 activated;   // row double clicked (without children) or Enter
    u32 context;     // row whose context menu was asked for
    f32 context_x;
    f32 context_y;
    b32 context_keyboard;
};

void ui_tree_view_init(UiTreeView* view);
// A virtualized tree: only the visible rows are described and drawn, so the
// cost does not depend on the number of rows. Click selects, a click on the
// chevron or a double click on a row with children toggles it; with the
// focus, arrows, Home, End and Page Up/Down move the selection, Right and
// Left expand, collapse or move to the first child or the parent, Enter
// activates and the Menu key asks for the context menu.
void ui_tree_view(Ui* ui, UiId id, UiRect r, UiTreeView* view, u32 row_count, UiTreeRowFn row_fn, void* user,
                  UiTreeResult* out);

// A single-line UTF-8 text field. The buffer is the caller's; text that does
// not fit `capacity - 1` bytes is not inserted.
struct UiTextField {
    char* text;
    u32   length;
    u32   capacity;
    u32   cursor;      // byte offset of the caret
    u32   anchor;      // other end of the selection (== cursor: none)
    f32   scroll;      // pixels scrolled to keep the caret visible
};

enum UiTextFieldResult {
    UI_TEXT_CHANGED = 1,
    UI_TEXT_SUBMITTED = 2,    // Enter
    UI_TEXT_CANCELLED = 4,    // Escape
};

void ui_text_field_init(UiTextField* field, char* buffer, u32 capacity);
// Replaces the text and selects all of it (given the field's own text, it
// only selects it).
void ui_text_field_set(UiTextField* field, String text);
inline String ui_text_field_string(const UiTextField* field) { return str_make(field->text, field->length); }
// With the focus the field takes typed text, Backspace, Delete, Left, Right,
// Home and End (with Shift to select, Ctrl for words), Ctrl+A, Ctrl+C, Ctrl+X
// and Ctrl+V, Enter and Escape; other keys (Up, Down, Page Up/Down) are left
// for the caller. The mouse places the caret, drags a selection and selects
// a word on double click. Returns UiTextFieldResult bits.
u32  ui_text_field(Ui* ui, UiId id, UiRect r, UiTextField* field, String placeholder);

struct UiListColumn {
    String title;
    f32    weight;     // share of the width
};

// Text of one cell: written into `buffer` or pointing elsewhere.
typedef String (*UiListCellFn)(void* user, u32 row, u32 column, char* buffer, u32 capacity);

struct UiListView {
    f32 scroll;
    u32 selected;      // INVALID_INDEX for none
    u32 reveal;        // row to scroll into view in the next frame, or INVALID_INDEX
    u32 page_rows;     // rows that fit, from the last frame
};

struct UiListResult {
    u32 selected;      // row newly selected by the mouse or keys, or INVALID_INDEX
    u32 activated;     // row double clicked or Enter, or INVALID_INDEX
};

void ui_list_view_init(UiListView* view);
// Moves the selection by `delta` rows (clamped) and reveals it; returns the
// new row. For callers that route keys from elsewhere (a search field).
u32  ui_list_view_move(UiListView* view, s32 delta, u32 row_count);
// A virtualized list with a header row of columns. Only visible cells are
// asked for. With `keyboard`, arrows, Home, End, Page Up/Down and Enter work
// on the list (otherwise the caller routes them with ui_list_view_move).
void ui_list_view(Ui* ui, UiId id, UiRect r, UiListView* view, u32 row_count, const UiListColumn* columns,
                  u32 column_count, UiListCellFn cell_fn, void* user, b32 keyboard, UiListResult* out);

// The label of item `index` of a drop-down list.
typedef String (*UiComboItemFn)(void* user, u32 index);

// A drop-down list (combo box): a box showing the selected item and a
// chevron. Pressing it opens the list under it (above when there is no room)
// in the popup layer, as wide as the widest item: the mouse highlights and a
// click (or a release after dragging from the box) chooses; the wheel and a
// scroll bar scroll long lists; Up, Down, Page Up/Down, Home and End move
// the highlight, Enter or Space chooses, Escape closes, and a letter
// highlights the next item starting with it. Returns the item chosen this
// frame (it may be the selected one), or -1. A disabled box draws dim and
// does not open.
s32 ui_combo(Ui* ui, UiId id, UiRect r, u32 count, s32 selected, UiComboItemFn item_fn, void* user, b32 enabled);
b32 ui_combo_open(Ui* ui, UiId id);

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

// The app mark: an accent square with the initial. The title bar draws it
// UI_MARK_SIZE pixels wide per unit of scale with the UI font (12 pixels per
// em per unit of scale); the window icons are the same mark at their size.
#define UI_MARK_SIZE 16.0f
void ui_draw_mark(DrawList* list, const DrawFont* font, f32 x, f32 y, f32 size, u32 fill, u32 text);
// Renders the mark filling a size x size image (DRAW_RGBA pixels, opaque) as
// the title bar would draw it at that size, for window icons. `font` is the
// UI font. Temporaries come from `arena` and are released. Returns 0 when
// they do not fit (the pixels are then undefined).
b32  ui_render_mark(const Font* font, u32 size, u32 fill, u32 text, u32* pixels, Arena* arena);
void ui_status_bar(Ui* ui, UiRect r, String left, String right);
