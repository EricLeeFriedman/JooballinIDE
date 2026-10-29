// ui_memory.cpp - carving the application's UI sub-arenas out of the ui arena.
#include "ui/ui_memory.h"

#define UI_ARENA_ALIGN 64

UiBudget ui_default_budget(void) {
    UiBudget budget;
    budget.frame   = MB(8);
    budget.fonts   = MB(24);
    budget.glyphs  = MB(8);
    budget.scratch = MB(4);
    budget.render  = MB(1);
    budget.widgets = MB(4);
    budget.temp    = MB(4);
    return budget;
}

static u64 ui_align(u64 size) {
    return (size + UI_ARENA_ALIGN - 1) & ~(u64)(UI_ARENA_ALIGN - 1);
}

u64 ui_budget_total(UiBudget budget) {
    return 2 * ui_align(budget.frame) + ui_align(budget.fonts) + ui_align(budget.glyphs) +
           ui_align(budget.scratch) + ui_align(budget.render) + ui_align(budget.widgets) + ui_align(budget.temp) +
           UI_ARENA_ALIGN;
}

b32 ui_memory_init(UiMemory* memory, Arena* parent, UiBudget budget) {
    memset(memory, 0, sizeof(*memory));
    u64 total = ui_budget_total(budget);
    if (total > arena_remaining(parent)) return 0;
    u8* block = (u8*)arena_push(parent, total - UI_ARENA_ALIGN, UI_ARENA_ALIGN);
    if (!block) return 0;
    Arena* arenas[8] = { &memory->frame[0], &memory->frame[1], &memory->fonts, &memory->glyphs,
                         &memory->scratch,  &memory->render,   &memory->widgets, &memory->temp };
    u64 sizes[8] = { ui_align(budget.frame),   ui_align(budget.frame),  ui_align(budget.fonts),
                     ui_align(budget.glyphs),  ui_align(budget.scratch), ui_align(budget.render),
                     ui_align(budget.widgets), ui_align(budget.temp) };
    const char* names[8] = { "ui.frame0", "ui.frame1", "ui.fonts", "ui.glyphs", "ui.scratch",
                             "ui.render", "ui.widgets", "ui.temp" };
    u64 offset = 0;
    for (u32 i = 0; i < 8; ++i) {
        arena_init(arenas[i], block + offset, sizes[i], names[i]);
        offset += sizes[i];
    }
    return 1;
}

Arena* ui_memory_next_frame(UiMemory* memory) {
    memory->frame_index ^= 1;
    Arena* frame = &memory->frame[memory->frame_index];
    arena_reset(frame);
    return frame;
}

Arena* ui_memory_frame(UiMemory* memory) {
    return &memory->frame[memory->frame_index];
}

Arena* ui_memory_previous_frame(UiMemory* memory) {
    return &memory->frame[memory->frame_index ^ 1];
}
