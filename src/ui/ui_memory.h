// ui_memory.h - the partition of the UI arena used by the application.
//
// The GPU user interface draws from fixed sub-arenas carved once out of the
// application's `ui` arena (memory.h):
//   frame[2] - per-frame data (draw lists, layout); frames alternate so the
//              previous frame's results (for hit testing) stay readable
//   fonts    - font file contents
//   glyphs   - the glyph atlas: CPU pixels, cache tables and shelf records
//   scratch  - short lived temporaries (glyph rasterization, conversions)
//   render   - renderer bookkeeping (backend state, surfaces)
//   widgets  - retained UI state: the widget state table and the viewports'
//              hit lists
//   temp     - temporaries of UI thread work outside frames (path
//              conversions, opening files, details text); always restored
// Later parts of the UI (dock layout, editor buffers) get their own
// sub-arenas here as they are added.
#pragma once

#include "base/arena.h"

struct UiBudget {
    u64 frame;     // each of the two frame arenas
    u64 fonts;
    u64 glyphs;
    u64 scratch;
    u64 render;
    u64 widgets;
    u64 temp;
};

struct UiMemory {
    Arena frame[2];
    Arena fonts;
    Arena glyphs;
    Arena scratch;
    Arena render;
    Arena widgets;
    Arena temp;
    u32   frame_index;   // frame[frame_index] is the current frame
};

UiBudget ui_default_budget(void);
// Total bytes ui_memory_init takes from its parent arena.
u64  ui_budget_total(UiBudget budget);
// Carves every sub-arena from `parent`. Returns 0 (taking nothing) when the
// parent cannot hold the budget.
b32  ui_memory_init(UiMemory* memory, Arena* parent, UiBudget budget);
// Switches to the other frame arena and resets it. Returns the new frame arena.
Arena* ui_memory_next_frame(UiMemory* memory);
Arena* ui_memory_frame(UiMemory* memory);
Arena* ui_memory_previous_frame(UiMemory* memory);
