// ui_dock.h - drawing and rearranging the docking layout (dock.h).
//
// A frame of a window draws its dock in three steps around the caller's
// panels:
//   ui_dock          lays the window out and draws each tab group's tab bar
//                    (with an Auto Hide button on tool groups), the
//                    splitters between groups (dragging one changes its
//                    ratio) and the auto-hide strips along the window's
//                    sides. The caller then draws each group's shown panel
//                    in ui_dock_content().
//   ui_dock_flyout   draws the frame of the auto-hidden panel that slid out
//                    above the docked panels; the caller draws its content.
//   ui_dock_overlay  while a tab is being dragged, draws the drop guides and
//                    a preview of where the panel would go, and moves the
//                    panel when the mouse button is released.
//
// Dragging a tab along its bar reorders it. Dragging it away starts moving
// the panel: guides appear over the group under the mouse (into it, or
// beside it on any side) and at the window's edges; dropping on a tab bar
// adds the panel to that group. With a locate function the drag can cross
// into the dock's other windows: the window under the mouse draws the guides
// when it draws its frame. Dropping anywhere else asks the caller to float
// the panel (UiDockResult::float_panel); Escape cancels.
#pragma once

#include "ui/dock.h"

struct UiDockPanel {
    String    label;
    DrawImage icon;
    u32       flags;     // UiTabFlags
    String    tooltip;   // the tab's tooltip (a document's full path); empty: none
};

// Describes a panel for its tab.
typedef void (*UiDockPanelFn)(void* user, u32 panel, UiDockPanel* out);
// Finds the dock window under point (x, y) of window `source` while a panel
// is dragged, and the point in that window; 0 when the point is over none.
typedef b32 (*UiDockLocateFn)(void* user, u32 source, f32 x, f32 y, u32* window, f32* window_x, f32* window_y);

enum UiDockDropKind {
    UI_DOCK_DROP_NONE = 0,
    UI_DOCK_DROP_GROUP,    // into or beside `node`
    UI_DOCK_DROP_EDGE,     // along the window's edge `side`
};

struct UiDockDrop {
    u32    kind;           // UiDockDropKind
    u32    node;
    u32    side;           // DockSide
    f32    share;
    UiRect preview;        // where the panel would go
};

// The docking UI of every window: the layout and the drag in progress.
struct UiDock {
    Dock*         dock;
    UiDockPanelFn panel_fn;
    UiDockLocateFn locate;       // null: drags stay in the window they start in
    void*         user;
    u32           drag_panel;    // the panel being moved, or INVALID_INDEX
    u32           drag_window;   // the window the mouse is over while moving
    f32           drag_x;        // the mouse in that window
    f32           drag_y;
    b32           drag_inside;   // the mouse is over one of the dock's windows
    UiDockDrop    drop;          // where a release would put the panel
};

struct UiDockResult {
    u32 activated;    // panel whose tab was pressed (now active), or INVALID_INDEX
    u32 closed;       // panel whose tab was closed, or INVALID_INDEX
    u32 context;      // panel whose tab was right clicked, or INVALID_INDEX ...
    f32 context_x;    // ... at this point
    f32 context_y;
    b32 changed;      // the layout changed
    u32 float_panel;  // panel dropped where nothing docks, or INVALID_INDEX ...
    f32 float_x;      // ... at this point of the window it was dragged from
    f32 float_y;
};

void ui_dock_init(UiDock* ud, Dock* dock, UiDockPanelFn panel_fn, void* user);
void ui_dock_result_init(UiDockResult* out);
// Lays out and draws window `window` of the dock in `area`.
void ui_dock(Ui* ui, UiDock* ud, u32 window, UiRect area, UiDockResult* out);
// Where group `node` draws its shown panel (below its tab bar).
UiRect ui_dock_content(Ui* ui, const UiDock* ud, u32 node);
// Draws the flyout's frame when window `window` shows one; returns its panel
// (INVALID_INDEX when none) and where to draw it.
u32  ui_dock_flyout(Ui* ui, UiDock* ud, u32 window, UiRect* content, UiDockResult* out);
// Drop guides and the drop itself while a panel is dragged.
void ui_dock_overlay(Ui* ui, UiDock* ud, u32 window, UiDockResult* out);
// Starts moving `panel` as if its tab had been dragged out (tests, menus).
void ui_dock_begin_drag(Ui* ui, UiDock* ud, u32 panel);
inline b32 ui_dock_dragging(const UiDock* ud) { return ud->drag_panel != INVALID_INDEX; }
// Ends a drag without moving anything.
void ui_dock_cancel_drag(Ui* ui, UiDock* ud);
