// explorer.cpp - expansion state and visible rows of the Solution Explorer.
#include "explorer.h"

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
