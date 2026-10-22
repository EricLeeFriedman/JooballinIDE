// arena.h - linear (bump) allocators carved out of one up-front memory block.
//
// The application never calls malloc/new after start-up. All memory is
// reserved and committed once (see memory.h) and handed out to arenas that
// each serve a single aspect of the program. An arena that runs out of space
// returns null and remembers that it overflowed; callers degrade gracefully
// instead of crashing.
#pragma once

#include "base.h"

struct Arena {
    u8*         base;
    u64         capacity;
    u64         used;
    u64         high_water;
    const char* name;
    b32         overflowed;
};

struct ArenaMark {
    Arena* arena;
    u64    used;
};

void  arena_init(Arena* arena, void* memory, u64 capacity, const char* name);
// Returns null (and sets arena->overflowed) when the arena is full.
void* arena_push(Arena* arena, u64 size, u64 align);
void* arena_push_zero(Arena* arena, u64 size, u64 align);
void  arena_reset(Arena* arena);
u64   arena_remaining(Arena* arena);

ArenaMark arena_mark(Arena* arena);
void      arena_restore(ArenaMark mark);

#define ARENA_PUSH_STRUCT(arena, Type) ((Type*)arena_push_zero((arena), sizeof(Type), alignof(Type)))
#define ARENA_PUSH_ARRAY(arena, Type, count) ((Type*)arena_push_zero((arena), (u64)sizeof(Type) * (u64)(count), alignof(Type)))
#define ARENA_PUSH_ARRAY_NOZERO(arena, Type, count) ((Type*)arena_push((arena), (u64)sizeof(Type) * (u64)(count), alignof(Type)))

// String construction. All results are additionally null terminated (the
// terminator is not counted in len) so they can be handed to OS APIs. On
// overflow an empty string is returned.
String str_copy(Arena* arena, String s);
String str_concat(Arena* arena, String a, String b);
String str_concat3(Arena* arena, String a, String b, String c);

// Joins `base` and `rel` (unless `rel` is absolute), resolves "." and ".."
// components and converts every separator to `sep`.
String path_join_normalize(Arena* arena, String base, String rel, char sep);
