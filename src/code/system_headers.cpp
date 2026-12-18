// system_headers.cpp - see system_headers.h.
#include "code/system_headers.h"

#include <string.h>

u64 system_headers_memory_required(void) {
    u64 cap = 16;
    while (cap < (u64)SYSTEM_HEADER_MAX * 2) cap <<= 1;
    u64 map = cap * (sizeof(u64) + sizeof(String) + sizeof(u32));
    return map + (u64)SYSTEM_HEADER_MAX * (sizeof(u32) + sizeof(u16) + sizeof(u8)) + SYSTEM_HEADER_CHARS + 64 * 5;
}

b32 system_headers_init(SystemHeaders* h, Arena* arena) {
    memset(h, 0, sizeof(*h));
    h->rel = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SYSTEM_HEADER_MAX);
    h->rel_len = ARENA_PUSH_ARRAY_NOZERO(arena, u16, SYSTEM_HEADER_MAX);
    h->dir = ARENA_PUSH_ARRAY_NOZERO(arena, u8, SYSTEM_HEADER_MAX);
    h->chars = (char*)arena_push(arena, SYSTEM_HEADER_CHARS, 16);
    if (!h->rel || !h->rel_len || !h->dir || !h->chars || !strmap_init(&h->map, arena, SYSTEM_HEADER_MAX)) {
        memset(h, 0, sizeof(*h));
        return 0;
    }
    return 1;
}

void system_headers_clear(SystemHeaders* h) {
    h->dir_count = 0;
    h->dir_used = 0;
    h->count = 0;
    h->chars_used = 0;
    h->truncated = 0;
    if (h->map.capacity) memset(h->map.hashes, 0, (u64)h->map.capacity * sizeof(u64));
    h->map.count = 0;
}

// ---------------------------------------------------------------------------
// Finding the directories

static b32 sh_is_sep(char c) {
    return c == '/' || c == '\\';
}

// Compares dotted version numbers ("10.0.22621.0", "14.44.35207"): > 0 when
// a is newer. Parts that are not numbers compare as 0.
static s32 sh_version_compare(String a, String b) {
    u32 i = 0, j = 0;
    while (i < a.len || j < b.len) {
        u64 x = 0, y = 0;
        while (i < a.len && a.data[i] != '.') {
            if (a.data[i] >= '0' && a.data[i] <= '9' && x < 100000000ull) x = x * 10 + (u64)(a.data[i] - '0');
            ++i;
        }
        while (j < b.len && b.data[j] != '.') {
            if (b.data[j] >= '0' && b.data[j] <= '9' && y < 100000000ull) y = y * 10 + (u64)(b.data[j] - '0');
            ++j;
        }
        if (x != y) return x > y ? 1 : -1;
        if (i < a.len) ++i;
        if (j < b.len) ++j;
    }
    return 0;
}

static b32 sh_is_version(String s) {
    if (!s.len || s.data[0] < '0' || s.data[0] > '9') return 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (!((c >= '0' && c <= '9') || c == '.')) return 0;
    }
    return 1;
}

#define SH_NAME_CAP 128

// The newest version-named folder of a listing that passes a check.
struct ShBest {
    Arena* scratch;
    String parent;
    const char* must_have;  // a path under the candidate that must exist, or 0
    b32 found;
    char name[SH_NAME_CAP];
    u32 len;
};

static void sh_visit_version(void* user, String name, b32 is_directory) {
    ShBest* b = (ShBest*)user;
    if (!is_directory || !sh_is_version(name) || name.len >= SH_NAME_CAP) return;
    if (b->found && sh_version_compare(name, str_make(b->name, b->len)) <= 0) return;
    if (b->must_have) {
        ArenaMark mark = arena_mark(b->scratch);
        String path = str_concat3(b->scratch, b->parent, STR(PATH_SEP_STR), name);
        path = str_concat3(b->scratch, path, STR(PATH_SEP_STR), str_cstr(b->must_have));
        b32 there = path.len && (platform_file_exists(b->scratch, path) || platform_directory_exists(b->scratch, path));
        arena_restore(mark);
        if (!there) return;
    }
    memcpy(b->name, name.data, name.len);
    b->len = name.len;
    b->found = 1;
}

// The newest version folder of `dir` that holds `must_have`, copied into
// `arena` as a full path; empty when none.
static String sh_newest(Arena* arena, Arena* scratch, String dir, const char* must_have) {
    ShBest best;
    memset(&best, 0, sizeof(best));
    best.scratch = scratch;
    best.parent = dir;
    best.must_have = must_have;
    ArenaMark mark = arena_mark(scratch);
    platform_list_directory(scratch, dir, sh_visit_version, &best);
    arena_restore(mark);
    if (!best.found) return str_make("", 0);
    return str_concat3(arena, dir, STR(PATH_SEP_STR), str_make(best.name, best.len));
}

// Visual Studio version folders: "2017".."2022" are years, "18" and on are
// major versions (Visual Studio 2026 and later), which are newer.
static u32 sh_studio_rank(String name) {
    if (!name.len || name.len > 6) return 0;
    u32 v = 0;
    for (u32 i = 0; i < name.len; ++i) {
        if (name.data[i] < '0' || name.data[i] > '9') return 0;
        v = v * 10 + (u32)(name.data[i] - '0');
    }
    return v < 1000 ? 100000 + v : v;
}

static u32 sh_edition_rank(String name) {
    static const char* const order[] = { "Enterprise", "Professional", "Community", "BuildTools" };
    for (u32 i = 0; i < ARRAY_COUNT(order); ++i) {
        if (str_eq_nocase(name, str_cstr(order[i]))) return 10 - i;
    }
    return 1;
}

#define SH_MAX_CANDIDATES 32

struct ShNames {
    u32 count;
    char name[SH_MAX_CANDIDATES][SH_NAME_CAP];
    u32 len[SH_MAX_CANDIDATES];
};

static void sh_visit_dirs(void* user, String name, b32 is_directory) {
    ShNames* n = (ShNames*)user;
    if (!is_directory || name.len >= SH_NAME_CAP || n->count >= SH_MAX_CANDIDATES) return;
    memcpy(n->name[n->count], name.data, name.len);
    n->len[n->count] = name.len;
    ++n->count;
}

// The MSVC toolset folder (...\VC\Tools\MSVC\<version>) of the newest
// Visual Studio under `roots`, copied into `arena`; empty when none.
static String sh_find_msvc(Arena* arena, Arena* scratch, const String* roots, u32 root_count) {
    String best = str_make("", 0);
    u32 best_rank = 0;
    for (u32 r = 0; r < root_count; ++r) {
        if (!roots[r].len) continue;
        ArenaMark mark = arena_mark(scratch);
        String studio = str_concat(scratch, roots[r], STR(PATH_SEP_STR "Microsoft Visual Studio"));
        ShNames* versions = ARENA_PUSH_STRUCT(scratch, ShNames);
        ShNames* editions = ARENA_PUSH_STRUCT(scratch, ShNames);
        if (!studio.len || !versions || !editions) {
            arena_restore(mark);
            continue;
        }
        platform_list_directory(scratch, studio, sh_visit_dirs, versions);
        for (u32 v = 0; v < versions->count; ++v) {
            String version = str_make(versions->name[v], versions->len[v]);
            u32 version_rank = sh_studio_rank(version);
            if (!version_rank) continue;
            String vdir = str_concat3(scratch, studio, STR(PATH_SEP_STR), version);
            editions->count = 0;
            platform_list_directory(scratch, vdir, sh_visit_dirs, editions);
            for (u32 e = 0; e < editions->count; ++e) {
                String edition = str_make(editions->name[e], editions->len[e]);
                u32 rank = version_rank * 16 + sh_edition_rank(edition);
                if (rank <= best_rank) continue;
                String tools = str_concat3(scratch, vdir, STR(PATH_SEP_STR), edition);
                tools = str_concat(scratch, tools, STR(PATH_SEP_STR "VC" PATH_SEP_STR "Tools" PATH_SEP_STR "MSVC"));
                String toolset = sh_newest(arena, scratch, tools, "include");
                if (!toolset.len) continue;
                best = toolset;
                best_rank = rank;
            }
        }
        arena_restore(mark);
    }
    return best;
}

static u32 sh_add_dir(Arena* arena, Arena* scratch, String base, const char* sub, String* out, u32 count,
                      u32 capacity) {
    if (count >= capacity || !base.len) return count;
    String path = str_concat3(arena, base, STR(PATH_SEP_STR), str_cstr(sub));
    if (!path.len || !platform_directory_exists(scratch, path)) return count;
    out[count] = path;
    return count + 1;
}

u32 system_headers_find_dirs(Arena* arena, Arena* scratch, const String* roots, u32 root_count, String* out,
                             u32 capacity) {
    u32 count = 0;
    String msvc = sh_find_msvc(arena, scratch, roots, root_count);
    count = sh_add_dir(arena, scratch, msvc, "include", out, count, capacity);
    count = sh_add_dir(arena, scratch, msvc, "atlmfc" PATH_SEP_STR "include", out, count, capacity);
    String sdk = str_make("", 0);
    for (u32 r = 0; r < root_count; ++r) {
        if (!roots[r].len) continue;
        String include = str_concat(scratch, roots[r], STR(PATH_SEP_STR "Windows Kits" PATH_SEP_STR "10" PATH_SEP_STR "Include"));
        String found = include.len ? sh_newest(scratch, scratch, include, "um" PATH_SEP_STR "Windows.h") : include;
        if (found.len && (!sdk.len || sh_version_compare(path_file_name(found), path_file_name(sdk)) > 0)) sdk = found;
    }
    if (sdk.len) {
        sdk = str_concat(arena, sdk, STR(""));
        static const char* const parts[] = { "ucrt", "um", "shared", "winrt", "cppwinrt" };
        for (u32 i = 0; i < ARRAY_COUNT(parts); ++i) count = sh_add_dir(arena, scratch, sdk, parts[i], out, count, capacity);
    }
    return count;
}

u32 system_headers_default_dirs(Arena* arena, Arena* scratch, String* out, u32 capacity) {
#if defined(_WIN32)
    String value = str_make("", 0);
    if (platform_environment(arena, scratch, "INCLUDE", &value) && value.len) {
        u32 count = 0;
        u32 start = 0;
        for (u32 i = 0; i <= value.len && count < capacity; ++i) {
            if (i < value.len && value.data[i] != ';') continue;
            String part = str_trim(str_make(value.data + start, i - start));
            while (part.len > 1 && sh_is_sep(part.data[part.len - 1])) --part.len;
            if (part.len) out[count++] = part;
            start = i + 1;
        }
        if (count) return count;
    }
    String roots[2] = { str_make("", 0), str_make("", 0) };
    platform_environment(arena, scratch, "ProgramFiles", &roots[0]);
    platform_environment(arena, scratch, "ProgramFiles(x86)", &roots[1]);
    return system_headers_find_dirs(arena, scratch, roots, 2, out, capacity);
#else
    (void)arena;
    (void)scratch;
    (void)out;
    (void)capacity;
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// The table

#define SH_MAX_FOLDERS 2048
#define SH_FOLDER_CHARS KB(64)

// A breadth-first walk: folders wait in a queue (relative paths ending in a
// separator) so only one listing is open at a time.
struct ShScan {
    SystemHeaders* h;
    u8   dir;
    u32  current;                    // the folder being listed
    u32  folder_count;
    u32  folder_at[SH_MAX_FOLDERS];  // in pool
    u16  folder_len[SH_MAX_FOLDERS];
    u8   folder_depth[SH_MAX_FOLDERS];
    u32  pool_used;
    char pool[SH_FOLDER_CHARS];
};

static void sh_visit_file(void* user, String name, b32 is_directory) {
    ShScan* s = (ShScan*)user;
    SystemHeaders* h = s->h;
    String folder = str_make(s->pool + s->folder_at[s->current], s->folder_len[s->current]);
    if (!name.len) return;
    if (is_directory) {
        u32 len = folder.len + name.len + 1;
        if (s->folder_depth[s->current] >= SYSTEM_HEADER_DEPTH) return;
        if (s->folder_count >= SH_MAX_FOLDERS || s->pool_used + len > SH_FOLDER_CHARS || len > 0xFFFF) {
            h->truncated = 1;
            return;
        }
        char* at = s->pool + s->pool_used;
        memcpy(at, folder.data, folder.len);
        memcpy(at + folder.len, name.data, name.len);
        at[len - 1] = PATH_SEP;
        s->folder_at[s->folder_count] = s->pool_used;
        s->folder_len[s->folder_count] = (u16)len;
        s->folder_depth[s->folder_count] = (u8)(s->folder_depth[s->current] + 1);
        ++s->folder_count;
        s->pool_used += len;
        return;
    }
    u32 len = folder.len + name.len;
    if (len > 0xFFFF || h->count >= SYSTEM_HEADER_MAX || h->chars_used + len > SYSTEM_HEADER_CHARS) {
        h->truncated = 1;
        return;
    }
    char* at = h->chars + h->chars_used;
    memcpy(at, folder.data, folder.len);
    memcpy(at + folder.len, name.data, name.len);
    String key = str_make(at, len);
    u32 index = h->count;
    u32 got = strmap_get_or_insert(&h->map, key, index);
    if (got == INVALID_INDEX) {
        h->truncated = 1;
        return;
    }
    if (got != index) return;  // an earlier directory has it
    h->rel[index] = h->chars_used;
    h->rel_len[index] = (u16)len;
    h->dir[index] = s->dir;
    h->chars_used += len;
    h->count = index + 1;
}

void system_headers_scan(SystemHeaders* h, Arena* scratch, const String* dirs, u32 count) {
    system_headers_clear(h);
    if (!h->chars) return;
    for (u32 i = 0; i < count && h->dir_count < SYSTEM_HEADER_MAX_DIRS; ++i) {
        String d = dirs[i];
        while (d.len > 1 && sh_is_sep(d.data[d.len - 1])) --d.len;
        if (!d.len || h->dir_used + d.len > SYSTEM_HEADER_DIR_CHARS) {
            h->truncated |= d.len != 0;
            continue;
        }
        memcpy(h->dir_chars + h->dir_used, d.data, d.len);
        h->dirs[h->dir_count++] = str_make(h->dir_chars + h->dir_used, d.len);
        h->dir_used += d.len;
    }
    ArenaMark outer = arena_mark(scratch);
    ShScan* s = ARENA_PUSH_STRUCT(scratch, ShScan);
    if (!s) {
        h->truncated = h->dir_count != 0;
        return;
    }
    s->h = h;
    for (u32 d = 0; d < h->dir_count; ++d) {
        s->dir = (u8)d;
        s->folder_count = 1;
        s->folder_at[0] = 0;
        s->folder_len[0] = 0;
        s->folder_depth[0] = 0;
        s->pool_used = 0;
        for (s->current = 0; s->current < s->folder_count; ++s->current) {
            ArenaMark mark = arena_mark(scratch);
            u32 len = s->folder_len[s->current];
            String path = len ? str_concat3(scratch, h->dirs[d], STR(PATH_SEP_STR),
                                            str_make(s->pool + s->folder_at[s->current], len - 1))
                              : h->dirs[d];
            if (path.len) platform_list_directory(scratch, path, sh_visit_file, s);
            arena_restore(mark);
        }
    }
    arena_restore(outer);
}

// Joins `folder` (may be empty) and `name` into `out` with '.' and '..'
// parts resolved. Returns the length, 0 when it climbs out or does not fit.
static u32 sh_normalize(String folder, String name, char* out, u32 capacity) {
    u32 n = 0;
    for (u32 pass = 0; pass < 2; ++pass) {
        String part = pass == 0 ? folder : name;
        u32 i = 0;
        while (i < part.len) {
            u32 start = i;
            while (i < part.len && !sh_is_sep(part.data[i])) ++i;
            String seg = str_make(part.data + start, i - start);
            if (i < part.len) ++i;
            if (!seg.len || (seg.len == 1 && seg.data[0] == '.')) continue;
            if (seg.len == 2 && seg.data[0] == '.' && seg.data[1] == '.') {
                if (!n) return 0;
                --n;   // the separator after the last part
                while (n && out[n - 1] != PATH_SEP) --n;
                continue;
            }
            if (n + seg.len + 1 >= capacity) return 0;
            memcpy(out + n, seg.data, seg.len);
            n += seg.len;
            out[n++] = PATH_SEP;
        }
    }
    return n ? n - 1 : 0;  // without the last separator
}

u32 system_headers_find(const SystemHeaders* h, String name, b32 quoted, u32 from) {
    name = str_trim(name);
    if (!h->count || !name.len || sh_is_sep(name.data[0]) || (name.len > 1 && name.data[1] == ':')) return INVALID_INDEX;
    char buffer[1024];
    StrMap* map = (StrMap*)&h->map;
    if (quoted && from < h->count) {
        String rel = str_make(h->chars + h->rel[from], h->rel_len[from]);
        u32 cut = rel.len;
        while (cut && !sh_is_sep(rel.data[cut - 1])) --cut;
        u32 len = sh_normalize(str_make(rel.data, cut), name, buffer, sizeof(buffer));
        u32 found = len ? strmap_get(map, str_make(buffer, len)) : INVALID_INDEX;
        if (found != INVALID_INDEX && h->dir[found] == h->dir[from]) return found;
    }
    u32 len = sh_normalize(str_make("", 0), name, buffer, sizeof(buffer));
    return len ? strmap_get(map, str_make(buffer, len)) : INVALID_INDEX;
}

u32 system_headers_at_path(const SystemHeaders* h, String path) {
    for (u32 d = 0; d < h->dir_count; ++d) {
        String dir = h->dirs[d];
        if (path.len <= dir.len + 1 || !sh_is_sep(path.data[dir.len]) || !path_eq(str_make(path.data, dir.len), dir)) {
            continue;
        }
        String rel = str_make(path.data + dir.len + 1, path.len - dir.len - 1);
        u32 found = strmap_get((StrMap*)&h->map, rel);
        if (found != INVALID_INDEX && h->dir[found] == d) return found;
    }
    return INVALID_INDEX;
}

u32 system_headers_path(const SystemHeaders* h, u32 index, char* out, u32 capacity) {
    if (index >= h->count) return 0;
    String dir = h->dirs[h->dir[index]];
    u32 rel = h->rel_len[index];
    u32 len = dir.len + 1 + rel;
    if (len >= capacity) return 0;
    memcpy(out, dir.data, dir.len);
    out[dir.len] = PATH_SEP;
    memcpy(out + dir.len + 1, h->chars + h->rel[index], rel);
    out[len] = 0;
    return len;
}
