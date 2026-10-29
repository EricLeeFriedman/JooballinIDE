// memory.h - the single up-front allocation and its partition into arenas.
//
// Every aspect of the program owns one arena:
//   permanent - application lifetime state (window handles, settings, ...)
//   files     - raw/decoded file contents; most parsed strings point here
//   strings   - strings constructed during loading (absolute paths, labels)
//   model     - the parsed solution model (flat arrays of projects/items/...)
//   tree      - the flattened solution explorer tree
//   scratch   - load temporaries, then the Solution Explorer rows until close
//   ui        - per-frame / per-message UI temporaries
//   search    - the file/symbol search index (search.h); its fixed-capacity
//               arrays are carved once and reused by every solution
// Loading a new solution resets files/strings/model/tree/scratch; nothing is
// ever freed individually. The search arena is never reset: the index owns
// it and rewinds its own counts once its background threads have stopped.
#pragma once

#include "base/arena.h"

struct MemoryBudget {
    u64 permanent;
    u64 files;
    u64 strings;
    u64 model;
    u64 tree;
    u64 scratch;
    u64 ui;
    u64 search;
};

struct Memory {
    void* block;
    u64   block_size;
    Arena permanent;
    Arena files;
    Arena strings;
    Arena model;
    Arena tree;
    Arena scratch;
    Arena ui;
    Arena search;
};

MemoryBudget memory_default_budget(void);
// Allocates the whole budget in one platform call. Returns 0 on failure.
b32  memory_init(Memory* memory, MemoryBudget budget);
void memory_shutdown(Memory* memory);
// Resets every arena that holds solution data.
void memory_reset_solution(Memory* memory);
