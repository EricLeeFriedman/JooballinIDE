// explorer.cpp - expansion state and visible rows of the Solution Explorer.
#include "ide/explorer.h"

u64 explorer_memory_required(u32 node_count) {
    return (u64)node_count * (sizeof(u8) + 3 * sizeof(u32)) + 4 * 64;
}

b32 explorer_init(Explorer* explorer, Arena* arena, const Tree* tree) {
    memset(explorer, 0, sizeof(*explorer));
    u32 count = tree->count;
    if (count == 0) {
        explorer->tree = tree;
        return 1;
    }
    explorer->expanded = ARENA_PUSH_ARRAY(arena, u8, count);
    explorer->rows = ARENA_PUSH_ARRAY_NOZERO(arena, u32, count);
    explorer->depths = ARENA_PUSH_ARRAY_NOZERO(arena, u32, count);
    explorer->node_rows = ARENA_PUSH_ARRAY_NOZERO(arena, u32, count);
    if (!explorer->expanded || !explorer->rows || !explorer->depths || !explorer->node_rows) {
        memset(explorer, 0, sizeof(*explorer));
        return 0;
    }
    explorer->tree = tree;
    explorer->expanded[0] = 1;
    explorer_rebuild(explorer);
    return 1;
}

void explorer_rebuild(Explorer* explorer) {
    const Tree* tree = explorer->tree;
    explorer->row_count = 0;
    if (!tree || tree->count == 0 || !explorer->rows) return;
    const TreeNode* nodes = tree->nodes;
    // Rows that were visible are reset; hidden nodes keep INVALID_INDEX.
    for (u32 i = 0; i < tree->count; ++i) explorer->node_rows[i] = INVALID_INDEX;
    // Pre-order walk over the visible nodes using the sibling links: descend
    // into expanded nodes, otherwise continue with the next sibling of the
    // node or of its nearest ancestor that has one, stopping at the root.
    u32 node = 0;
    u32 depth = 0;
    u32 count = 0;
    for (;;) {
        explorer->rows[count] = node;
        explorer->depths[count] = depth;
        explorer->node_rows[node] = count;
        ++count;
        if (explorer->expanded[node] && nodes[node].first_child != INVALID_INDEX) {
            node = nodes[node].first_child;
            ++depth;
            continue;
        }
        while (node != 0 && nodes[node].next_sibling == INVALID_INDEX) {
            node = nodes[node].parent;
            --depth;
        }
        if (node == 0) break;
        node = nodes[node].next_sibling;
    }
    explorer->row_count = count;
}

b32 explorer_is_expanded(const Explorer* explorer, u32 node) {
    return explorer->tree && node < explorer->tree->count && explorer->expanded[node];
}

void explorer_set_expanded(Explorer* explorer, u32 node, b32 expanded) {
    if (!explorer->tree || node >= explorer->tree->count) return;
    u8 value = expanded ? 1 : 0;
    if (explorer->expanded[node] == value) return;
    explorer->expanded[node] = value;
    explorer_rebuild(explorer);
}

void explorer_toggle(Explorer* explorer, u32 node) {
    if (!explorer->tree || node >= explorer->tree->count) return;
    explorer_set_expanded(explorer, node, !explorer->expanded[node]);
}

void explorer_expand_all(Explorer* explorer) {
    const Tree* tree = explorer->tree;
    if (!tree || tree->count == 0) return;
    for (u32 i = 0; i < tree->count; ++i) explorer->expanded[i] = tree->nodes[i].child_count != 0;
    explorer->expanded[0] = 1;
    explorer_rebuild(explorer);
}

void explorer_collapse_all(Explorer* explorer) {
    const Tree* tree = explorer->tree;
    if (!tree || tree->count == 0) return;
    memset(explorer->expanded, 0, tree->count);
    explorer->expanded[0] = 1;
    explorer_rebuild(explorer);
}

u32 explorer_reveal(Explorer* explorer, u32 node) {
    const Tree* tree = explorer->tree;
    if (!tree || node >= tree->count) return INVALID_INDEX;
    b32 changed = 0;
    for (u32 p = tree->nodes[node].parent; p != INVALID_INDEX && p < tree->count; p = tree->nodes[p].parent) {
        if (!explorer->expanded[p]) {
            explorer->expanded[p] = 1;
            changed = 1;
        }
        if (p == 0) break;
    }
    if (changed) explorer_rebuild(explorer);
    return explorer->node_rows[node];
}

u32 explorer_row(const Explorer* explorer, u32 node) {
    if (!explorer->tree || node >= explorer->tree->count || !explorer->node_rows) return INVALID_INDEX;
    return explorer->node_rows[node];
}

// ---------------------------------------------------------------------------
// Expansion kept across reloads.

// A node's key from its parent's key, its kind and its label; never 0 (an
// empty slot of the set below).
static u64 explorer_key(u64 parent, u32 kind, String label) {
    u64 h = (parent * 0x9E3779B97F4A7C15ull) ^ str_hash_nocase(label) ^ ((u64)kind << 56);
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
    return h | 1;
}

u32 explorer_save_expanded(const Explorer* explorer, u64* keys, u32 capacity) {
    const Tree* tree = explorer->tree;
    if (!tree || !tree->count || !explorer->rows) return 0;
    u64 path[EXPLORER_KEEP_DEPTH];
    memset(path, 0, sizeof(path));
    u32 count = 0;
    for (u32 row = 0; row < explorer->row_count && count < capacity; ++row) {
        u32 node = explorer->rows[row];
        u32 depth = explorer->depths[row];
        if (node >= tree->count || depth >= EXPLORER_KEEP_DEPTH) continue;
        const TreeNode* n = &tree->nodes[node];
        path[depth] = explorer_key(depth ? path[depth - 1] : 0, n->kind, n->label);
        if (explorer->expanded[node] && n->child_count) keys[count++] = path[depth];
    }
    return count;
}

void explorer_restore_expanded(Explorer* explorer, Arena* scratch, const u64* keys, u32 count) {
    const Tree* tree = explorer->tree;
    if (!tree || !tree->count || !explorer->rows || !count) return;
    u32 slots = 16;
    while (slots < count * 2 && slots < (1u << 30)) slots *= 2;
    ArenaMark mark = arena_mark(scratch);
    u64* set = ARENA_PUSH_ARRAY(scratch, u64, slots);
    u64* node_keys = ARENA_PUSH_ARRAY_NOZERO(scratch, u64, tree->count);
    if (set && node_keys) {
        u32 mask = slots - 1;
        for (u32 i = 0; i < count; ++i) {
            u64 key = keys[i] | 1;
            for (u32 s = (u32)(key ^ (key >> 32)) & mask;; s = (s + 1) & mask) {
                if (set[s] == key) break;
                if (!set[s]) {
                    set[s] = key;
                    break;
                }
            }
        }
        // Parents come before their children in the node array; only nodes
        // with children can be expanded (and be parents).
        for (u32 node = 0; node < tree->count; ++node) {
            const TreeNode* n = &tree->nodes[node];
            node_keys[node] = 0;
            if (!n->child_count) continue;
            u64 parent = 0;
            if (node) {
                if (n->parent >= node || !node_keys[n->parent]) continue;
                parent = node_keys[n->parent];
            }
            u64 key = explorer_key(parent, n->kind, n->label);
            node_keys[node] = key;
            for (u32 s = (u32)(key ^ (key >> 32)) & mask; set[s]; s = (s + 1) & mask) {
                if (set[s] != key) continue;
                explorer->expanded[node] = 1;
                break;
            }
        }
        explorer_rebuild(explorer);
    }
    arena_restore(mark);
}
