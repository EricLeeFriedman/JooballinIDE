// hash.cpp - StrMap implementation.
#include "base/hash.h"

b32 path_eq(String a, String b) {
    if (a.len != b.len) return 0;
    for (u32 i = 0; i < a.len; ++i) {
        char ca = a.data[i];
        char cb = b.data[i];
        if (char_is_sep(ca) && char_is_sep(cb)) continue;
        if (char_lower(ca) != char_lower(cb)) return 0;
    }
    return 1;
}

b32 strmap_init(StrMap* map, Arena* arena, u32 max_entries) {
    memset(map, 0, sizeof(*map));
    u64 cap = 16;
    while (cap < (u64)max_entries * 2) cap <<= 1;
    if (cap > 0x80000000ull) return 0;
    map->hashes = ARENA_PUSH_ARRAY(arena, u64, cap);
    map->keys = ARENA_PUSH_ARRAY_NOZERO(arena, String, cap);
    map->values = ARENA_PUSH_ARRAY_NOZERO(arena, u32, cap);
    if (!map->hashes || !map->keys || !map->values) {
        memset(map, 0, sizeof(*map));
        return 0;
    }
    map->capacity = (u32)cap;
    return 1;
}

static u64 strmap_hash(String key) {
    u64 h = str_hash_nocase(key);
    return h ? h : 1;
}

// Returns slot index of key or of the empty slot where it would go;
// INVALID_INDEX if the table has no capacity.
static u32 strmap_find_slot(StrMap* map, String key, u64 hash) {
    if (!map->capacity) return INVALID_INDEX;
    u32 mask = map->capacity - 1;
    u32 slot = (u32)hash & mask;
    for (u32 probe = 0; probe < map->capacity; ++probe) {
        u64 h = map->hashes[slot];
        if (h == 0) return slot;
        if (h == hash && path_eq(map->keys[slot], key)) return slot;
        slot = (slot + 1) & mask;
    }
    return INVALID_INDEX;
}

b32 strmap_insert(StrMap* map, String key, u32 value) {
    u64 hash = strmap_hash(key);
    u32 slot = strmap_find_slot(map, key, hash);
    if (slot == INVALID_INDEX || map->hashes[slot] != 0) return 0;
    // Keep load factor <= 0.75 so probes stay short.
    if ((u64)(map->count + 1) * 4 > (u64)map->capacity * 3) return 0;
    map->hashes[slot] = hash;
    map->keys[slot] = key;
    map->values[slot] = value;
    ++map->count;
    return 1;
}

u32 strmap_get_or_insert(StrMap* map, String key, u32 value) {
    u64 hash = strmap_hash(key);
    u32 slot = strmap_find_slot(map, key, hash);
    if (slot == INVALID_INDEX) return INVALID_INDEX;
    if (map->hashes[slot]) return map->values[slot];
    if ((u64)(map->count + 1) * 4 > (u64)map->capacity * 3) return INVALID_INDEX;
    map->hashes[slot] = hash;
    map->keys[slot] = key;
    map->values[slot] = value;
    ++map->count;
    return value;
}

u32 strmap_get(StrMap* map, String key) {
    u64 hash = strmap_hash(key);
    u32 slot = strmap_find_slot(map, key, hash);
    if (slot == INVALID_INDEX || map->hashes[slot] == 0) return INVALID_INDEX;
    return map->values[slot];
}

b32 strmap_set(StrMap* map, String key, u32 value) {
    u64 hash = strmap_hash(key);
    u32 slot = strmap_find_slot(map, key, hash);
    if (slot == INVALID_INDEX) return 0;
    if (map->hashes[slot] != 0) {
        map->values[slot] = value;
        return 1;
    }
    return strmap_insert(map, key, value);
}
