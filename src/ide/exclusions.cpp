// exclusions.cpp - antivirus exclusion folder suggestions.
#include "ide/exclusions.h"

static inline b32 is_sep(char c) {
    return c == '/' || c == '\\';
}

static inline char fold(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c == '/' ? '\\' : c;
}

static String trim_separators(String s) {
    while (s.len && is_sep(s.data[s.len - 1])) --s.len;
    return s;
}

// Length of the volume prefix: "C:", "\\server\share", or 0 for POSIX paths.
static u32 volume_len(String p) {
    if (p.len >= 2 && p.data[1] == ':') return 2;
    if (p.len >= 2 && is_sep(p.data[0]) && is_sep(p.data[1])) {
        u32 i = 2, parts = 0;
        for (; i < p.len; ++i) {
            if (is_sep(p.data[i]) && ++parts == 2) break;
        }
        return i;
    }
    return 0;
}

// Number of folder names after the volume prefix.
static u32 path_depth(String p) {
    u32 depth = 0;
    b32 in_name = 0;
    for (u32 i = volume_len(p); i < p.len; ++i) {
        if (is_sep(p.data[i])) in_name = 0;
        else if (!in_name) in_name = 1, ++depth;
    }
    return depth;
}

static b32 same_volume(String a, String b) {
    u32 n = volume_len(a);
    if (n != volume_len(b)) return 0;
    for (u32 i = 0; i < n; ++i) {
        if (fold(a.data[i]) != fold(b.data[i])) return 0;
    }
    return 1;
}

// Length of the deepest folder that contains both `a` and `b`.
static u32 common_dir_len(String a, String b) {
    u32 n = 0;
    while (n < a.len && n < b.len && fold(a.data[n]) == fold(b.data[n])) ++n;
    if ((n == a.len || is_sep(a.data[n])) && (n == b.len || is_sep(b.data[n]))) return n;
    while (n && !is_sep(a.data[n - 1])) --n;
    while (n && is_sep(a.data[n - 1])) --n;
    return n;
}

b32 exclusion_path_contains(String dir, String path) {
    dir = trim_separators(dir);
    if (!dir.len || dir.len > path.len) return 0;
    for (u32 i = 0; i < dir.len; ++i) {
        if (fold(dir.data[i]) != fold(path.data[i])) return 0;
    }
    return dir.len == path.len || is_sep(path.data[dir.len]);
}

static b32 is_protected(ExclusionRoots* r, String dir) {
    if (path_depth(dir) == 0) return 1;
    for (u32 i = 0; i < r->protected_count; ++i) {
        String p = trim_separators(r->protected_dirs[i]);
        if (p.len && exclusion_path_contains(dir, p)) return 1;
    }
    return 0;
}

void exclusion_roots_begin(ExclusionRoots* r, String solution_dir, const String* protected_dirs, u32 protected_count) {
    memset(r, 0, sizeof(*r));
    r->protected_dirs = protected_dirs;
    r->protected_count = protected_count;
    // Slot 0 always belongs to the solution directory; a protected one is
    // left empty so it neither covers nor absorbs other files.
    r->roots[0] = trim_separators(solution_dir);
    if (is_protected(r, r->roots[0])) r->roots[0].len = 0;
    r->count = 1;
}

void exclusion_roots_add_file(ExclusionRoots* r, String file_path) {
    String dir = trim_separators(path_directory(file_path));
    if (!dir.len) return;
    for (u32 i = 0; i < r->count; ++i) {
        if (exclusion_path_contains(r->roots[i], dir)) return;
    }
    // Widen a folder found earlier (never the solution's own directory) when
    // the shared parent is still narrow and allowed.
    for (u32 i = 1; i < r->count; ++i) {
        if (!same_volume(r->roots[i], dir)) continue;
        String shared = str_make(r->roots[i].data, common_dir_len(r->roots[i], dir));
        if (path_depth(shared) >= 2 && !is_protected(r, shared)) {
            r->roots[i] = shared;
            return;
        }
    }
    if (r->count < EXCLUSION_MAX_ROOTS) r->roots[r->count++] = dir;
}

void exclusion_roots_finish(ExclusionRoots* r) {
    b32 keep[EXCLUSION_MAX_ROOTS];
    for (u32 i = 0; i < r->count; ++i) keep[i] = r->roots[i].len && !is_protected(r, r->roots[i]);
    for (u32 i = 0; i < r->count; ++i) {
        for (u32 j = 0; j < r->count && keep[i]; ++j) {
            if (j == i || !keep[j] || !exclusion_path_contains(r->roots[j], r->roots[i])) continue;
            // Inside another root; of two equal roots the first stays.
            if (r->roots[j].len < r->roots[i].len || j < i) keep[i] = 0;
        }
    }
    u32 count = 0;
    for (u32 i = 0; i < r->count; ++i) {
        if (keep[i]) r->roots[count++] = r->roots[i];
    }
    r->count = count;
}

b32 exclusion_worth_offering(const ExclusionEvidence* e) {
    return e->antimalware_running && e->files_parsed >= EXCLUSION_MIN_FILES &&
           e->antimalware_ms >= EXCLUSION_MIN_SCANNER_MS && e->antimalware_ms * 2 >= e->process_ms;
}
