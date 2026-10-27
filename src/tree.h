// tree.h - the flattened Solution Explorer tree.
//
// The tree is a single array of nodes linked by indices (first child / next
// sibling). It is derived from the Solution model in one pass and sorted the
// way Visual Studio's Solution Explorer sorts (groups, then folders, then
// files, each in natural "logical" order). The UI only reads this array.
#pragma once

#include "solution.h"

enum NodeKind {
    NODE_SOLUTION = 0,
    NODE_SOLUTION_FOLDER,
    NODE_SOLUTION_FILE,       // ref = Solution::files index
    NODE_PROJECT,             // ref = Solution::projects index
    NODE_PROJECT_UNAVAILABLE, // ref = Solution::projects index
    NODE_FOLDER,              // virtual folder / filter / directory inside a project
    NODE_FILE,                // ref = Solution::items index
    NODE_GROUP,               // "References", "Configurations", "Targets", ...
    NODE_REFERENCE,           // ref = Solution::references index
    NODE_TARGET,              // ref = Solution::targets index
    NODE_CONFIGURATION,
    NODE_PROPERTY,            // ref = Solution::properties index
    NODE_DIAGNOSTIC,
    NODE_KIND_COUNT,
};

enum NodeFlags {
    NODE_FLAG_SORT_CHILDREN = 1 << 0,
};

struct TreeNode {
    String label;
    u32    parent;
    u32    first_child;
    u32    last_child;
    u32    next_sibling;
    u32    child_count;
    u32    ref;
    u8     kind;
    u8     sort_class;
    u16    flags;
};

struct Tree {
    TreeNode* nodes;
    u32       count;
    u32       capacity;
    b32       truncated;
    u32       file_count;     // files shown (project items + solution items)
    u32       loaded_projects;
};

// Builds the tree into memory->tree (labels go to memory->strings, temporary
// data to memory->scratch). The root is always node 0 when count > 0.
b32    tree_build(Tree* tree, Solution* sol, Memory* memory);
u32    tree_find_child(Tree* tree, u32 parent, String label);
// Absolute path of the file/project/solution a node stands for, or "".
String tree_node_path(Tree* tree, Solution* sol, u32 node);
// Toggle Header/Source: whether `path` is a C/C++ header, a source file or
// neither, by extension.
enum CounterpartKind {
    COUNTERPART_NONE = 0,
    COUNTERPART_HEADER,     // .h, .hpp, .hh, .hxx
    COUNTERPART_SOURCE,     // .cpp, .cc, .cxx, .c
};
u32    tree_counterpart_kind(String path);
// The extensions that pair with `path`'s kind, most usual first (.cpp before
// .c, .h before .hpp). Returns how many (0 for COUNTERPART_NONE).
u32    tree_counterpart_extensions(u32 kind, const char* const** out);
// The file node that pairs with the C/C++ file at `path`: a source file's
// header or a header's source file, of the same name ignoring case. The one
// in `path`'s folder wins, then the one whose folder shares the most of it
// and is the fewest folders away (Public/Foo.h and Private/Foo.cpp), then the
// more usual extension, then tree order. INVALID_INDEX when none.
u32    tree_find_counterpart(Tree* tree, Solution* sol, String path);
// Natural ("logical") case-insensitive comparison: "file2" < "file10".
s32    str_cmp_natural(String a, String b);
