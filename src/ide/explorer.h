// explorer.h - the Solution Explorer's view of the tree: which nodes are
// expanded and which rows are visible.
//
// Visible rows are a flat array of node indices in display order with their
// depths, rebuilt in one pass over the visible nodes whenever a node is
// expanded or collapsed, so drawing a frame never walks the tree. Every
// array has one entry per tree node and is carved from an arena when a
// solution is loaded; expanding never allocates.
#pragma once

#include "solution/tree.h"

struct Explorer {
    const Tree* tree;
    u8*  expanded;    // per node
    u32* rows;        // visible nodes in display order
    u32* depths;      // per row
    u32* node_rows;   // row of each node, INVALID_INDEX when hidden
    u32  row_count;
};

// Carves the arrays for `tree` from `arena` and shows the root expanded.
b32  explorer_init(Explorer* explorer, Arena* arena, const Tree* tree);
u64  explorer_memory_required(u32 node_count);
void explorer_rebuild(Explorer* explorer);
b32  explorer_is_expanded(const Explorer* explorer, u32 node);
// Shows or hides the children of `node` (rebuilding the rows).
void explorer_set_expanded(Explorer* explorer, u32 node, b32 expanded);
void explorer_toggle(Explorer* explorer, u32 node);
// Expands every node with children; collapsing all leaves the root open.
void explorer_expand_all(Explorer* explorer);
void explorer_collapse_all(Explorer* explorer);
// Expands the ancestors of `node` so it is visible; returns its row.
u32  explorer_reveal(Explorer* explorer, u32 node);
// Row of a node, or INVALID_INDEX when it is hidden.
u32  explorer_row(const Explorer* explorer, u32 node);

// Expansion kept across a reload, by what the nodes are rather than their
// indices (which a reload changes): a node's key comes from its kind and
// label and those of its ancestors. Saving writes the keys of the expanded
// visible nodes (at most `capacity`, and none deeper than
// EXPLORER_KEEP_DEPTH) and returns how many; restoring expands the nodes of
// another tree with those keys (temporary memory from `scratch`; nothing
// changes when it is full) and rebuilds the rows.
#define EXPLORER_KEEP_DEPTH 256
u32  explorer_save_expanded(const Explorer* explorer, u64* keys, u32 capacity);
void explorer_restore_expanded(Explorer* explorer, Arena* scratch, const u64* keys, u32 count);
