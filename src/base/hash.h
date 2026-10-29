// hash.h - fixed capacity, open addressing String -> u32 map.
//
// Keys are compared case-insensitively and '\\' equals '/', which matches how
// Windows treats file paths and how MSBuild compares GUIDs and item names.
// The table never grows: capacity is chosen at init from an arena.
#pragma once

#include "base/arena.h"

struct StrMap {
    u64*    hashes;   // 0 marks an empty slot
    String* keys;
    u32*    values;
    u32     capacity; // power of two
    u32     count;
};

b32  strmap_init(StrMap* map, Arena* arena, u32 max_entries);
// Inserts when absent. Returns 1 when inserted, 0 when the key already exists
// (the existing value is left untouched) or the table is full.
b32  strmap_insert(StrMap* map, String key, u32 value);
// Returns the existing value, or inserts and returns `value`. INVALID_INDEX
// signals a full table; callers must not use it as an inserted value.
u32  strmap_get_or_insert(StrMap* map, String key, u32 value);
// Returns the value or INVALID_INDEX.
u32  strmap_get(StrMap* map, String key);
// Overwrites the value of an existing key or inserts it.
b32  strmap_set(StrMap* map, String key, u32 value);

b32  path_eq(String a, String b); // case-insensitive, separator agnostic
