// memory.cpp - up-front allocation and arena partitioning.
#include "base/memory.h"
#include "base/platform.h"

MemoryBudget memory_default_budget(void) {
    MemoryBudget budget;
    budget.permanent = MB(20);   // includes Rename's file buffers (rename_files.h)
    budget.files     = MB(160);
    budget.strings   = MB(48);
    budget.model     = MB(80);
    budget.tree      = MB(48);
    budget.scratch   = MB(128);
    budget.ui        = MB(24);
    budget.search    = MB(2048);
    return budget;
}

static u64 align_up(u64 value, u64 align) {
    return (value + align - 1) & ~(align - 1);
}

b32 memory_init(Memory* memory, MemoryBudget budget) {
    memset(memory, 0, sizeof(*memory));
    const u64 align = KB(64);
    u64 sizes[8] = {
        align_up(budget.permanent, align), align_up(budget.files, align), align_up(budget.strings, align),
        align_up(budget.model, align),     align_up(budget.tree, align),  align_up(budget.scratch, align),
        align_up(budget.ui, align),    align_up(budget.search, align),
    };
    u64 total = 0;
    for (u32 i = 0; i < ARRAY_COUNT(sizes); ++i) total += sizes[i];

    u8* block = (u8*)platform_alloc_block(total);
    if (!block) return 0;
    memory->block = block;
    memory->block_size = total;

    Arena* arenas[8] = {
        &memory->permanent, &memory->files, &memory->strings, &memory->model,
        &memory->tree,      &memory->scratch, &memory->ui, &memory->search,
    };
    const char* names[8] = { "permanent", "files", "strings", "model", "tree", "scratch", "ui", "search" };
    u64 offset = 0;
    for (u32 i = 0; i < ARRAY_COUNT(arenas); ++i) {
        arena_init(arenas[i], block + offset, sizes[i], names[i]);
        offset += sizes[i];
    }
    return 1;
}

void memory_shutdown(Memory* memory) {
    platform_free_block(memory->block, memory->block_size);
    memset(memory, 0, sizeof(*memory));
}

void memory_reset_solution(Memory* memory) {
    arena_reset(&memory->files);
    arena_reset(&memory->strings);
    arena_reset(&memory->model);
    arena_reset(&memory->tree);
    arena_reset(&memory->scratch);
}
