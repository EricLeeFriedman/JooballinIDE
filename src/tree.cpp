// tree.cpp - builds the Solution Explorer tree from the solution model.
#include "tree.h"
#include "platform.h"

#include <stdlib.h>

enum SortClass {
    SORT_GROUP = 0,
    SORT_FOLDER = 1,
    SORT_LEAF = 2,
    SORT_LAST = 3,
};

struct FolderIndex {
    u32* slots;
    u32  mask;
};

struct TreeBuild {
    Tree*       tree;
    Solution*   sol;
    Memory*     memory;
    FolderIndex folders;
};

s32 str_cmp_natural(String a, String b) {
    u32 i = 0, j = 0;
    while (i < a.len && j < b.len) {
        char ca = a.data[i];
        char cb = b.data[j];
        b32 da = ca >= '0' && ca <= '9';
        b32 db = cb >= '0' && cb <= '9';
        if (da && db) {
            // Compare digit runs by numeric value: skip leading zeros, then length, then digits.
            u32 si = i, sj = j;
            while (si < a.len && a.data[si] == '0') ++si;
            while (sj < b.len && b.data[sj] == '0') ++sj;
            u32 ei = si, ej = sj;
            while (ei < a.len && a.data[ei] >= '0' && a.data[ei] <= '9') ++ei;
            while (ej < b.len && b.data[ej] >= '0' && b.data[ej] <= '9') ++ej;
            u32 la = ei - si, lb = ej - sj;
            if (la != lb) return la < lb ? -1 : 1;
            for (u32 k = 0; k < la; ++k) {
                if (a.data[si + k] != b.data[sj + k]) return a.data[si + k] < b.data[sj + k] ? -1 : 1;
            }
            i = ei;
            j = ej;
            continue;
        }
        u8 la = (u8)char_lower(ca);
        u8 lb = (u8)char_lower(cb);
        if (la != lb) return la < lb ? -1 : 1;
        ++i;
        ++j;
    }
    if (i < a.len) return 1;
    if (j < b.len) return -1;
    return 0;
}

static u32 tree_add(TreeBuild* tb, u32 parent, NodeKind kind, String label, u32 ref, u32 sort_class, u32 flags) {
    Tree* tree = tb->tree;
    if (tree->count >= tree->capacity) {
        tree->truncated = 1;
        return INVALID_INDEX;
    }
    u32 index = tree->count++;
    TreeNode* node = &tree->nodes[index];
    node->label = label;
    node->parent = parent;
    node->first_child = INVALID_INDEX;
    node->last_child = INVALID_INDEX;
    node->next_sibling = INVALID_INDEX;
    node->child_count = 0;
    node->ref = ref;
    node->kind = (u8)kind;
    node->sort_class = (u8)sort_class;
    node->flags = (u16)flags;
    if (parent != INVALID_INDEX) {
        TreeNode* p = &tree->nodes[parent];
        if (p->last_child == INVALID_INDEX) p->first_child = index;
        else tree->nodes[p->last_child].next_sibling = index;
        p->last_child = index;
        ++p->child_count;
    }
    return index;
}

static u32 folder_hash(u32 parent, String name) {
    u64 h = str_hash_nocase(name) ^ ((u64)parent * 0x9E3779B97F4A7C15ull);
    return (u32)(h ^ (h >> 32));
}

// Finds or creates the folder `name` under `parent`.
static u32 tree_folder(TreeBuild* tb, u32 parent, String name) {
    Tree* tree = tb->tree;
    FolderIndex* index = &tb->folders;
    u32 slot = folder_hash(parent, name) & index->mask;
    for (u32 probe = 0; probe <= index->mask; ++probe) {
        u32 node = index->slots[slot];
        if (node == INVALID_INDEX) break;
        TreeNode* n = &tree->nodes[node];
        if (n->parent == parent && str_eq_nocase(n->label, name)) return node;
        slot = (slot + 1) & index->mask;
    }
    u32 node = tree_add(tb, parent, NODE_FOLDER, name, INVALID_INDEX, SORT_FOLDER, NODE_FLAG_SORT_CHILDREN);
    if (node != INVALID_INDEX && index->slots[slot] == INVALID_INDEX) index->slots[slot] = node;
    return node;
}

// Walks/creates the chain of folders for a virtual directory like "a\\b\\c".
static u32 tree_folder_path(TreeBuild* tb, u32 parent, String dir) {
    String rest = dir;
    String comp;
    u32 at = parent;
    while (rest.len) {
        u32 i = 0;
        while (i < rest.len && !char_is_sep(rest.data[i])) ++i;
        comp = str_trim(str_prefix(rest, i));
        rest = str_skip(rest, i < rest.len ? i + 1 : i);
        if (comp.len == 0 || comp == STR(".")) continue;
        u32 folder = tree_folder(tb, at, comp);
        if (folder == INVALID_INDEX) return at;
        at = folder;
    }
    return at;
}

static String label_with_detail(Arena* arena, String name, String detail) {
    if (detail.len == 0) return name;
    String open = str_concat3(arena, name, STR(" ("), detail);
    return str_concat(arena, open, STR(")"));
}

static String config_label(Arena* arena, String configuration, String platform) {
    if (platform.len == 0) return configuration;
    return str_concat3(arena, configuration, STR("|"), platform);
}

static String u32_to_string(Arena* arena, u32 value) {
    char buffer[16];
    u32 len = 0;
    do {
        buffer[len++] = (char)('0' + value % 10);
        value /= 10;
    } while (value && len < sizeof(buffer));
    char* out = (char*)arena_push(arena, len + 1, 1);
    if (!out) return str_make("", 0);
    for (u32 i = 0; i < len; ++i) out[i] = buffer[len - 1 - i];
    out[len] = 0;
    return str_make(out, len);
}

static void build_project(TreeBuild* tb, u32 parent, u32 project_index) {
    Solution* sol = tb->sol;
    Tree* tree = tb->tree;
    Arena* strings = &tb->memory->strings;
    Project* project = &sol->projects[project_index];
    b32 available = (project->flags & PROJECT_FLAG_LOADED) != 0;

    if (!available) {
        String label = str_concat(strings, project->name, STR(" (unavailable)"));
        u32 node = tree_add(tb, parent, NODE_PROJECT_UNAVAILABLE, label, project_index, SORT_LEAF, 0);
        if (node != INVALID_INDEX && project->load_error.len) {
            tree_add(tb, node, NODE_DIAGNOSTIC, project->load_error, INVALID_INDEX, SORT_GROUP, 0);
        }
        return;
    }
    ++tree->loaded_projects;
    u32 node = tree_add(tb, parent, NODE_PROJECT, project->name, project_index, SORT_LEAF, NODE_FLAG_SORT_CHILDREN);
    if (node == INVALID_INDEX) return;

    if (project->reference_count) {
        u32 group = tree_add(tb, node, NODE_GROUP, STR("References"), INVALID_INDEX, SORT_GROUP, NODE_FLAG_SORT_CHILDREN);
        for (u32 i = 0; group != INVALID_INDEX && i < project->reference_count; ++i) {
            u32 r = project->first_reference + i;
            ProjectReference* ref = &sol->references[r];
            String label = ref->kind == REFERENCE_PACKAGE ? label_with_detail(strings, ref->name, ref->detail) : ref->name;
            tree_add(tb, group, NODE_REFERENCE, label, r, SORT_LEAF, 0);
        }
    }
    if (project->config_count) {
        u32 group = tree_add(tb, node, NODE_GROUP, STR("Configurations"), INVALID_INDEX, SORT_GROUP, 0);
        for (u32 i = 0; group != INVALID_INDEX && i < project->config_count; ++i) {
            ProjectConfig* config = &sol->project_configs[project->first_config + i];
            tree_add(tb, group, NODE_CONFIGURATION, config_label(strings, config->configuration, config->platform),
                     project->first_config + i, SORT_LEAF, 0);
        }
    }
    if (project->property_count) {
        u32 group = tree_add(tb, node, NODE_GROUP, STR("Project Properties"), INVALID_INDEX, SORT_GROUP, 0);
        for (u32 i = 0; group != INVALID_INDEX && i < project->property_count; ++i) {
            u32 p = project->first_property + i;
            ProjectProperty* prop = &sol->properties[p];
            tree_add(tb, group, NODE_PROPERTY, str_concat3(strings, prop->name, STR(" = "), prop->value), p, SORT_LEAF, 0);
        }
    }
    if (project->target_count) {
        u32 group = tree_add(tb, node, NODE_GROUP, STR("Targets"), INVALID_INDEX, SORT_GROUP, 0);
        for (u32 i = 0; group != INVALID_INDEX && i < project->target_count; ++i) {
            u32 t = project->first_target + i;
            ProjectTarget* target = &sol->targets[t];
            tree_add(tb, group, NODE_TARGET, label_with_detail(strings, target->name, target->depends_on), t, SORT_LEAF, 0);
        }
    }

    for (u32 i = 0; i < project->item_count; ++i) {
        u32 item_index = project->first_item + i;
        ProjectItem* item = &sol->items[item_index];
        if (item->flags & ITEM_FLAG_REMOVED) continue;
        u32 folder = tree_folder_path(tb, node, item->virtual_dir);
        if (item->flags & ITEM_FLAG_FOLDER) continue;
        String name = path_file_name(item->include);
        if (name.len == 0) continue;
        if (tree_add(tb, folder, NODE_FILE, name, item_index, SORT_LEAF, 0) != INVALID_INDEX) ++tree->file_count;
    }
}

struct SortEntry {
    String label;
    u32    sort_class;
    u32    order;
    u32    node;
};

static int sort_entry_compare(const void* pa, const void* pb) {
    const SortEntry* a = (const SortEntry*)pa;
    const SortEntry* b = (const SortEntry*)pb;
    if (a->sort_class != b->sort_class) return a->sort_class < b->sort_class ? -1 : 1;
    // Groups keep their insertion order.
    if (a->sort_class != SORT_GROUP && a->sort_class != SORT_LAST) {
        s32 c = str_cmp_natural(a->label, b->label);
        if (c) return c;
    }
    return a->order < b->order ? -1 : (a->order > b->order ? 1 : 0);
}

static void tree_sort(Tree* tree, Arena* scratch) {
    u32 max_children = 0;
    for (u32 i = 0; i < tree->count; ++i) max_children = MAX(max_children, tree->nodes[i].child_count);
    if (max_children < 2) return;
    ArenaMark mark = arena_mark(scratch);
    SortEntry* entries = ARENA_PUSH_ARRAY_NOZERO(scratch, SortEntry, max_children);
    if (!entries) return;
    for (u32 i = 0; i < tree->count; ++i) {
        TreeNode* node = &tree->nodes[i];
        if (!(node->flags & NODE_FLAG_SORT_CHILDREN) || node->child_count < 2) continue;
        u32 n = 0;
        for (u32 c = node->first_child; c != INVALID_INDEX && n < max_children; c = tree->nodes[c].next_sibling) {
            entries[n].label = tree->nodes[c].label;
            entries[n].sort_class = tree->nodes[c].sort_class;
            entries[n].order = n;
            entries[n].node = c;
            ++n;
        }
        qsort(entries, n, sizeof(SortEntry), sort_entry_compare);
        node->first_child = entries[0].node;
        for (u32 k = 0; k + 1 < n; ++k) tree->nodes[entries[k].node].next_sibling = entries[k + 1].node;
        tree->nodes[entries[n - 1].node].next_sibling = INVALID_INDEX;
        node->last_child = entries[n - 1].node;
    }
    arena_restore(mark);
}

b32 tree_build(Tree* tree, Solution* sol, Memory* memory) {
    memset(tree, 0, sizeof(*tree));
    Arena* strings = &memory->strings;
    Arena* scratch = &memory->scratch;
    u64 capacity = arena_remaining(&memory->tree) / sizeof(TreeNode);
    if (capacity > 0x7FFFFFFF) capacity = 0x7FFFFFFF;
    tree->nodes = ARENA_PUSH_ARRAY_NOZERO(&memory->tree, TreeNode, capacity);
    if (!tree->nodes || capacity == 0) return 0;
    tree->capacity = (u32)capacity;

    ArenaMark mark = arena_mark(scratch);
    TreeBuild tb;
    tb.tree = tree;
    tb.sol = sol;
    tb.memory = memory;
    u64 slots = 64;
    u64 expected = (u64)sol->item_count + sol->folder_count + (u64)sol->project_count * 8 + 64;
    while (slots < expected * 2 && slots < tree->capacity * 2ull) slots <<= 1;
    tb.folders.slots = ARENA_PUSH_ARRAY_NOZERO(scratch, u32, slots);
    if (!tb.folders.slots) {
        arena_restore(mark);
        return 0;
    }
    memset(tb.folders.slots, 0xFF, (size_t)(slots * sizeof(u32)));
    tb.folders.mask = (u32)(slots - 1);

    // Root.
    u32 available = 0;
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].flags & PROJECT_FLAG_LOADED) ++available;
    }
    String label = str_concat3(strings, STR("Solution '"), sol->name, STR("' ("));
    label = str_concat3(strings, label, u32_to_string(strings, available), STR(" of "));
    label = str_concat3(strings, label, u32_to_string(strings, sol->project_count),
                        sol->project_count == 1 ? STR(" project)") : STR(" projects)"));
    u32 root = tree_add(&tb, INVALID_INDEX, NODE_SOLUTION, label, INVALID_INDEX, SORT_GROUP, NODE_FLAG_SORT_CHILDREN);

    if (sol->config_count) {
        u32 group = tree_add(&tb, root, NODE_GROUP, STR("Solution Configurations"), INVALID_INDEX, SORT_GROUP, 0);
        for (u32 i = 0; group != INVALID_INDEX && i < sol->config_count; ++i) {
            tree_add(&tb, group, NODE_CONFIGURATION, config_label(strings, sol->configs[i].configuration, sol->configs[i].platform),
                     i, SORT_LEAF, 0);
        }
    }

    // Solution folders, created parents-first without recursion.
    u32* folder_nodes = ARENA_PUSH_ARRAY_NOZERO(scratch, u32, (u64)sol->folder_count + 1);
    u32* chain = ARENA_PUSH_ARRAY_NOZERO(scratch, u32, (u64)sol->folder_count + 1);
    if (!folder_nodes || !chain) {
        arena_restore(mark);
        return 0;
    }
    for (u32 i = 0; i < sol->folder_count; ++i) folder_nodes[i] = INVALID_INDEX;
    for (u32 i = 0; i < sol->folder_count; ++i) {
        u32 chain_len = 0;
        u32 at = i;
        while (at != INVALID_INDEX && at < sol->folder_count && folder_nodes[at] == INVALID_INDEX && chain_len <= sol->folder_count) {
            chain[chain_len++] = at;
            at = sol->folders[at].parent_folder;
        }
        u32 parent_node = (at != INVALID_INDEX && at < sol->folder_count && folder_nodes[at] != INVALID_INDEX) ? folder_nodes[at] : root;
        while (chain_len) {
            u32 f = chain[--chain_len];
            if (folder_nodes[f] != INVALID_INDEX) { parent_node = folder_nodes[f]; continue; }
            u32 node = tree_add(&tb, parent_node, NODE_SOLUTION_FOLDER, sol->folders[f].name, f, SORT_FOLDER, NODE_FLAG_SORT_CHILDREN);
            folder_nodes[f] = node != INVALID_INDEX ? node : parent_node;
            parent_node = folder_nodes[f];
        }
    }

    for (u32 i = 0; i < sol->file_count; ++i) {
        SolutionFile* file = &sol->files[i];
        u32 parent = file->parent_folder < sol->folder_count ? folder_nodes[file->parent_folder] : root;
        if (tree_add(&tb, parent, NODE_SOLUTION_FILE, path_file_name(file->path), i, SORT_LEAF, 0) != INVALID_INDEX) {
            ++tree->file_count;
        }
    }

    for (u32 i = 0; i < sol->project_count; ++i) {
        u32 folder = sol->projects[i].parent_folder;
        u32 parent = folder < sol->folder_count ? folder_nodes[folder] : root;
        build_project(&tb, parent, i);
    }

    if (sol->diagnostic_count) {
        String warnings = str_concat3(strings, STR("Load Warnings ("), u32_to_string(strings, sol->diagnostic_count), STR(")"));
        u32 group = tree_add(&tb, root, NODE_GROUP, warnings, INVALID_INDEX, SORT_LAST, 0);
        for (u32 i = 0; group != INVALID_INDEX && i < sol->diagnostic_count; ++i) {
            tree_add(&tb, group, NODE_DIAGNOSTIC, sol->diagnostics[i], i, SORT_LEAF, 0);
        }
    }

    tree_sort(tree, scratch);
    arena_restore(mark);

    // Give the unused node capacity back to the tree arena.
    memory->tree.used -= (u64)(tree->capacity - tree->count) * sizeof(TreeNode);
    tree->capacity = tree->count;
    return 1;
}

u32 tree_find_child(Tree* tree, u32 parent, String label) {
    if (parent >= tree->count) return INVALID_INDEX;
    for (u32 c = tree->nodes[parent].first_child; c != INVALID_INDEX; c = tree->nodes[c].next_sibling) {
        if (tree->nodes[c].label == label) return c;
    }
    return INVALID_INDEX;
}

String tree_node_path(Tree* tree, Solution* sol, u32 node) {
    if (node >= tree->count) return str_make("", 0);
    TreeNode* n = &tree->nodes[node];
    switch (n->kind) {
    case NODE_SOLUTION: return sol->path;
    case NODE_SOLUTION_FILE: return n->ref < sol->file_count ? sol->files[n->ref].abs_path : str_make("", 0);
    case NODE_PROJECT:
    case NODE_PROJECT_UNAVAILABLE: return n->ref < sol->project_count ? sol->projects[n->ref].abs_path : str_make("", 0);
    case NODE_FILE: return n->ref < sol->item_count ? sol->items[n->ref].abs_path : str_make("", 0);
    default: return str_make("", 0);
    }
}

// ---------------------------------------------------------------------------
// Toggle Header/Source.

static const char* const g_header_extensions[] = { ".h", ".hpp", ".hh", ".hxx" };
static const char* const g_source_extensions[] = { ".cpp", ".cc", ".cxx", ".c" };

static u32 tree_extension_rank(String path, const char* const* extensions, u32 count) {
    String ext = path_extension(path);
    for (u32 i = 0; i < count; ++i) {
        if (str_eq_nocase(ext, str_cstr(extensions[i]))) return i;
    }
    return INVALID_INDEX;
}

u32 tree_counterpart_kind(String path) {
    if (tree_extension_rank(path, g_header_extensions, ARRAY_COUNT(g_header_extensions)) != INVALID_INDEX) {
        return COUNTERPART_HEADER;
    }
    if (tree_extension_rank(path, g_source_extensions, ARRAY_COUNT(g_source_extensions)) != INVALID_INDEX) {
        return COUNTERPART_SOURCE;
    }
    return COUNTERPART_NONE;
}

u32 tree_counterpart_extensions(u32 kind, const char* const** out) {
    *out = 0;
    if (kind == COUNTERPART_HEADER) {
        *out = g_source_extensions;
        return ARRAY_COUNT(g_source_extensions);
    }
    if (kind == COUNTERPART_SOURCE) {
        *out = g_header_extensions;
        return ARRAY_COUNT(g_header_extensions);
    }
    return 0;
}

// Splits off the next folder name of `path` (separators skipped); 0 when
// none is left.
static b32 tree_next_name(String* path, String* name) {
    u32 i = 0;
    while (i < path->len && char_is_sep(path->data[i])) ++i;
    u32 start = i;
    while (i < path->len && !char_is_sep(path->data[i])) ++i;
    *name = str_make(path->data + start, i - start);
    *path = str_skip(*path, i);
    return name->len > 0;
}

// How far apart folders `a` and `b` are: *shared is how many names they share
// from the root (ignoring case); returns how many names either has past them.
static u32 tree_folder_distance(String a, String b, u32* shared) {
    String name_a, name_b;
    b32 more_a = tree_next_name(&a, &name_a);
    b32 more_b = tree_next_name(&b, &name_b);
    u32 same = 0;
    while (more_a && more_b && str_eq_nocase(name_a, name_b)) {
        ++same;
        more_a = tree_next_name(&a, &name_a);
        more_b = tree_next_name(&b, &name_b);
    }
    u32 rest = 0;
    for (; more_a; more_a = tree_next_name(&a, &name_a)) ++rest;
    for (; more_b; more_b = tree_next_name(&b, &name_b)) ++rest;
    *shared = same;
    return rest;
}

u32 tree_find_counterpart(Tree* tree, Solution* sol, String path) {
    const char* const* extensions;
    u32 extension_count = tree_counterpart_extensions(tree_counterpart_kind(path), &extensions);
    if (!extension_count) return INVALID_INDEX;
    String stem = path_stem(path);
    String folder = path_directory(path);
    u32 best = INVALID_INDEX, best_shared = 0, best_distance = 0, best_rank = 0;
    for (u32 i = 0; i < tree->count; ++i) {
        u8 kind = tree->nodes[i].kind;
        if (kind != NODE_FILE && kind != NODE_SOLUTION_FILE) continue;
        String candidate = tree_node_path(tree, sol, i);
        if (!str_eq_nocase(path_stem(candidate), stem)) continue;
        u32 rank = tree_extension_rank(candidate, extensions, extension_count);
        if (rank == INVALID_INDEX) continue;
        u32 shared;
        u32 distance = tree_folder_distance(folder, path_directory(candidate), &shared);
        // The most folders shared, then the fewest apart (the same folder
        // has both), then the more usual extension.
        b32 better = best == INVALID_INDEX || shared > best_shared ||
                     (shared == best_shared && (distance < best_distance ||
                                                (distance == best_distance && rank < best_rank)));
        if (better) {
            best = i;
            best_shared = shared;
            best_distance = distance;
            best_rank = rank;
        }
    }
    return best;
}
