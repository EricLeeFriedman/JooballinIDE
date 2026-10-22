// sln_dump.cpp - console tool that loads a solution and prints the Solution
// Explorer tree. Useful for diagnostics, benchmarking and CI.
//
// usage: jooballin_dump [--kinds] [--quiet] <file.sln|file.slnx>
#include <stdio.h>

#include "../src/memory.h"
#include "../src/platform.h"
#include "../src/solution.h"
#include "../src/tree.h"

static const char* const kind_names[NODE_KIND_COUNT] = {
    "solution", "solution-folder", "solution-file", "project", "unavailable", "folder", "file",
    "group", "reference", "target", "configuration", "property", "diagnostic",
};

int main(int argc, char** argv) {
    b32 show_kinds = 0;
    b32 quiet = 0;
    const char* path = 0;
    for (int i = 1; i < argc; ++i) {
        String arg = str_cstr(argv[i]);
        if (arg == STR("--kinds")) show_kinds = 1;
        else if (arg == STR("--quiet")) quiet = 1;
        else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "usage: jooballin_dump [--kinds] [--quiet] <file.sln|file.slnx>\n");
        return 2;
    }

    Memory memory;
    if (!memory_init(&memory, memory_default_budget())) {
        fprintf(stderr, "error: unable to allocate memory\n");
        return 1;
    }
    Solution sol;
    if (!solution_load(&memory, str_cstr(path), solution_default_capacity(), &sol)) {
        fprintf(stderr, "error: unable to load '%s'\n", path);
        memory_shutdown(&memory);
        return 1;
    }
    u64 start = platform_ticks();
    Tree tree;
    if (!tree_build(&tree, &sol, &memory)) {
        fprintf(stderr, "error: unable to build tree\n");
        memory_shutdown(&memory);
        return 1;
    }
    f64 tree_ms = platform_ticks_to_ms(platform_ticks() - start);

    if (!quiet && tree.count) {
        // Iterative depth-first walk with an explicit stack.
        u32* stack = ARENA_PUSH_ARRAY_NOZERO(&memory.scratch, u32, tree.count);
        u32* depth = ARENA_PUSH_ARRAY_NOZERO(&memory.scratch, u32, tree.count);
        u32 top = 0;
        if (stack && depth) {
            stack[top] = 0;
            depth[top] = 0;
            ++top;
        }
        while (top) {
            --top;
            u32 node = stack[top];
            u32 d = depth[top];
            TreeNode* n = &tree.nodes[node];
            for (u32 i = 0; i < d; ++i) fputs("  ", stdout);
            if (show_kinds) printf("[%s] ", kind_names[n->kind]);
            printf("%.*s\n", (int)n->label.len, n->label.data);
            // Push children in reverse so they print in order.
            u32 count = 0;
            for (u32 c = n->first_child; c != INVALID_INDEX; c = tree.nodes[c].next_sibling) ++count;
            u32 base = top;
            top += count;
            u32 k = 0;
            for (u32 c = n->first_child; c != INVALID_INDEX; c = tree.nodes[c].next_sibling, ++k) {
                stack[base + count - 1 - k] = c;
                depth[base + count - 1 - k] = d + 1;
            }
        }
    }

    fprintf(stderr, "%u projects, %u files, %u nodes; load %.2f ms, tree %.2f ms\n", sol.project_count, tree.file_count,
            tree.count, sol.load_ms, tree_ms);
    Arena* arenas[] = { &memory.files, &memory.strings, &memory.model, &memory.tree, &memory.scratch };
    for (u32 i = 0; i < ARRAY_COUNT(arenas); ++i) {
        fprintf(stderr, "  arena %-8s %10llu / %10llu bytes (peak %llu)\n", arenas[i]->name, (unsigned long long)arenas[i]->used,
                (unsigned long long)arenas[i]->capacity, (unsigned long long)arenas[i]->high_water);
    }
    memory_shutdown(&memory);
    return 0;
}
