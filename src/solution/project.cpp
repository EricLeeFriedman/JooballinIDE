// project.cpp - MSBuild project file reader (.vcxproj, .csproj, .vbproj,
// .fsproj, .vcxitems, ...). It does not evaluate MSBuild; it statically reads
// what Solution Explorer needs: items (files and folders), references,
// targets, configurations and a few interesting properties. Conditions are
// ignored, wildcards are expanded against the file system, and SDK-style
// projects get their implicit default items.
#include "solution/solution.h"
#include "base/hash.h"
#include "base/jobs.h"
#include "base/platform.h"
#include "base/text.h"
#include "base/xml.h"

#define MAX_WALK_DEPTH 48
#define MAX_GLOB_SEGMENTS 32

// State of one project job. Everything it produces goes to `out` (in the
// worker's stage arena) or the worker's strings/files arenas; the shared
// model is only written by project_merge.
struct ProjectParse {
    Solution*         sol;
    LoadContext*      ctx;
    u32               worker;
    Arena*            files;
    Arena*            strings;
    Arena*            scratch;
    Arena*            stage;
    Project*          project;
    ProjectOutput*    out;
    ProjectLoadStats* stats;
    u32               project_index;
    // Open addressing index over out->items by absolute path, used to
    // de-duplicate files within the project.
    u32*              item_slots;
    u32*              item_slot_hashes;
    u32               item_slot_count;
    b32               implicit_added;
    b32               disable_default_compile;
    b32               disable_default_none;
    b32               disable_default_embedded;
    String            configurations_property;
    String            platforms_property;
    u32*              config_slots;
    u32               config_slot_count;
    b32               normalized_dir;
};

// Doubles a staged array. On failure the old array (and capacity) is kept.
static void* stage_grow(Arena* stage, void* data, u32 count, u32* capacity, u64 size, u64 align, u32 minimum) {
    u64 cap = *capacity ? (u64)*capacity * 2 : minimum;
    if (cap > 0x7FFFFFFFull) return data;
    void* fresh = arena_push(stage, cap * size, align);
    if (!fresh) return data;
    if (count) memcpy(fresh, data, (size_t)(count * size));
    *capacity = (u32)cap;
    return fresh;
}

// Appends one element to a staged array of pp->out, evaluating to a pointer
// to it or null when the stage arena is exhausted.
#define STAGE_PUSH(pp, array, count, capacity, Type, minimum)                                                    \
    (((pp)->out->count < (pp)->out->capacity ||                                                                   \
      ((pp)->out->array = (Type*)stage_grow((pp)->stage, (pp)->out->array, (pp)->out->count, &(pp)->out->capacity, \
                                            sizeof(Type), alignof(Type), (minimum)),                              \
       (pp)->out->count < (pp)->out->capacity))                                                                   \
         ? &(pp)->out->array[(pp)->out->count++]                                                                  \
         : (Type*)0)

static void project_diagnostic(ProjectParse* pp, String a, String b, String c) {
    if (pp->out->diagnostic_count >= pp->sol->capacity.diagnostics) {
        pp->out->truncated = 1;
        return;
    }
    String* slot = STAGE_PUSH(pp, diagnostics, diagnostic_count, diagnostic_capacity, String, 4);
    if (!slot) { pp->out->truncated = 1; return; }
    *slot = str_concat3(pp->strings, a, b, c);
}

struct ItemMetadata {
    String link;
    String filter;
    String version;
    String name;
    String configuration;
    String platform;
    String hint_path;
};

// ---------------------------------------------------------------------------
// Small helpers

static b32 is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static u32 hex_value(char c) {
    if (c >= '0' && c <= '9') return (u32)(c - '0');
    if (c >= 'a' && c <= 'f') return (u32)(c - 'a' + 10);
    return (u32)(c - 'A' + 10);
}

// Decodes XML entities and MSBuild %XX escapes.
static String msbuild_value(Arena* arena, String raw) {
    String s = xml_decode(arena, raw);
    u32 pct = str_find_char(s, '%', 0);
    if (pct == INVALID_INDEX) return str_trim(s);
    char* out = (char*)arena_push(arena, (u64)s.len + 1, 1);
    if (!out) return str_trim(s);
    u32 len = 0;
    for (u32 i = 0; i < s.len; ++i) {
        if (s.data[i] == '%' && i + 2 < s.len && is_hex(s.data[i + 1]) && is_hex(s.data[i + 2])) {
            out[len++] = (char)((hex_value(s.data[i + 1]) << 4) | hex_value(s.data[i + 2]));
            i += 2;
        } else {
            out[len++] = s.data[i];
        }
    }
    out[len] = 0;
    return str_trim(str_make(out, len));
}

// Removes well known "this directory" property prefixes that are common in
// shared item projects: $(MSBuildThisFileDirectory)foo.cpp -> foo.cpp
static String strip_directory_macros(String include) {
    static const char* const macros[] = {
        "$(MSBuildThisFileDirectory)", "$(MSBuildProjectDirectory)", "$(ProjectDir)",
    };
    for (u32 i = 0; i < ARRAY_COUNT(macros); ++i) {
        String macro = str_cstr(macros[i]);
        if (str_starts_with_nocase(include, macro)) {
            include = str_skip(include, macro.len);
            while (include.len && char_is_sep(include.data[0])) include = str_skip(include, 1);
            return include;
        }
    }
    return include;
}

static b32 has_wildcard(String s) {
    return str_contains_char(s, '*') || str_contains_char(s, '?');
}

// Case-insensitive glob match where '\\' == '/', '*' and '?' do not cross
// separators, and "**" matches any number of directories.
static b32 glob_match_at(String p, u32 pi, String t, u32 ti, u32 depth) {
    if (depth > 64) return 0;
    while (pi < p.len) {
        char c = p.data[pi];
        if (c == '*') {
            if (pi + 1 < p.len && p.data[pi + 1] == '*') {
                u32 rest = pi + 2;
                b32 dir_glob = rest < p.len && char_is_sep(p.data[rest]);
                if (dir_glob) ++rest;
                for (u32 k = ti; k <= t.len; ++k) {
                    if (dir_glob && k != ti && !char_is_sep(t.data[k - 1])) continue;
                    if (glob_match_at(p, rest, t, k, depth + 1)) return 1;
                }
                return 0;
            }
            for (u32 k = ti; k <= t.len; ++k) {
                if (k > ti && char_is_sep(t.data[k - 1])) break;
                if (glob_match_at(p, pi + 1, t, k, depth + 1)) return 1;
            }
            return 0;
        }
        if (ti >= t.len) return 0;
        char tc = t.data[ti];
        if (c == '?') {
            if (char_is_sep(tc)) return 0;
        } else if (char_is_sep(c)) {
            if (!char_is_sep(tc)) return 0;
        } else if (char_lower(c) != char_lower(tc)) {
            return 0;
        }
        ++pi;
        ++ti;
    }
    return ti == t.len;
}

b32 glob_match(String pattern, String text) {
    if (pattern.len > 2048) return 0;
    return glob_match_at(pattern, 0, text, 0, 0);
}

// ---------------------------------------------------------------------------
// Item storage

static u32 item_index_find(ProjectParse* pp, String abs_path, u32 hash, u32* out_slot) {
    u32 mask = pp->item_slot_count - 1;
    u32 slot = hash & mask;
    for (u32 probe = 0; probe <= mask; ++probe) {
        u32 index = pp->item_slots[slot];
        if (index == INVALID_INDEX) {
            *out_slot = slot;
            return INVALID_INDEX;
        }
        if (pp->item_slot_hashes[slot] == hash && path_eq(pp->out->items[index].abs_path, abs_path)) {
            *out_slot = slot;
            return index;
        }
        slot = (slot + 1) & mask;
    }
    *out_slot = INVALID_INDEX;
    return INVALID_INDEX;
}

// Keeps the item index at most half full, rehashing into a table twice the
// size when needed. Returns 0 when the stage arena is exhausted.
static b32 item_index_reserve(ProjectParse* pp) {
    if ((u64)(pp->out->item_count + 1) * 2 <= pp->item_slot_count) return 1;
    u64 count = pp->item_slot_count ? (u64)pp->item_slot_count * 2 : 256;
    if (count > 0x80000000ull) return 0;
    u32* slots = ARENA_PUSH_ARRAY_NOZERO(pp->stage, u32, count);
    u32* hashes = ARENA_PUSH_ARRAY_NOZERO(pp->stage, u32, count);
    if (!slots || !hashes) return 0;
    memset(slots, 0xFF, (size_t)(count * sizeof(u32)));
    u32 mask = (u32)count - 1;
    for (u32 i = 0; i < pp->item_slot_count; ++i) {
        if (pp->item_slots[i] == INVALID_INDEX) continue;
        u32 at = pp->item_slot_hashes[i] & mask;
        while (slots[at] != INVALID_INDEX) at = (at + 1) & mask;
        slots[at] = pp->item_slots[i];
        hashes[at] = pp->item_slot_hashes[i];
    }
    pp->item_slots = slots;
    pp->item_slot_hashes = hashes;
    pp->item_slot_count = (u32)count;
    return 1;
}

// Computes the folder a file appears in when the project shows the real
// directory structure (C#/VB/F#/other). Files outside the project directory
// appear at the root like they do in Visual Studio.
static String directory_virtual_dir(String include, String link) {
    String shown = link.len ? link : include;
    if (path_is_absolute(shown) || str_starts_with(shown, STR("..")) || str_contains_char(shown, '$')) return str_make("", 0);
    return path_directory(shown);
}

static String item_absolute_path(ProjectParse* pp, String include) {
    if (str_contains_char(include, '$')) return include;
    String dir = pp->project->dir;
    String suffix = include;
    // Project directories are already normalized. Avoid normalizing the same
    // absolute prefix again for every ordinary relative file name.
    b32 simple = pp->normalized_dir && include == str_trim(include) && !path_is_absolute(include) &&
                 !(dir.len == 2 && dir.data[1] == ':');
    u32 root_len = 0;
    if (dir.len >= 3 && dir.data[1] == ':' && char_is_sep(dir.data[2])) root_len = 3;
    else if (dir.len && char_is_sep(dir.data[0]) && (dir.len == 1 || !char_is_sep(dir.data[1]))) root_len = 1;
    while (simple && suffix.len >= 3 && suffix.data[0] == '.' && suffix.data[1] == '.' &&
           char_is_sep(suffix.data[2])) {
        // UNC and drive-relative roots retain the general normalizer's rules.
        if (!root_len) { simple = 0; break; }
        if (dir.len > root_len) dir = path_directory(dir);
        suffix = str_skip(suffix, 3);
    }
    if (!suffix.len) simple = 0;
    for (u32 i = 0; simple && i < suffix.len;) {
        u32 start = i;
        while (i < suffix.len && !char_is_sep(suffix.data[i])) ++i;
        u32 len = i - start;
        if (!len || (len <= 2 && suffix.data[start] == '.' &&
                     (len == 1 || suffix.data[start + 1] == '.'))) simple = 0;
        if (i < suffix.len) {
            ++i;
            if (i == suffix.len) simple = 0;
        }
    }
    if (!simple) return path_join_normalize(pp->strings, pp->project->dir, include, PATH_SEP);
    b32 separator = dir.len && !char_is_sep(dir.data[dir.len - 1]);
    u64 len = (u64)dir.len + separator + suffix.len;
    if (len >= 0xFFFFFFFFull) return str_make("", 0);
    char* out = (char*)arena_push(pp->strings, len + 1, 1);
    if (!out) return str_make("", 0);
    if (dir.len) memcpy(out, dir.data, dir.len);
    u32 at = dir.len;
    if (separator) out[at++] = PATH_SEP;
    for (u32 i = 0; i < suffix.len; ++i) out[at++] = char_is_sep(suffix.data[i]) ? PATH_SEP : suffix.data[i];
    out[at] = 0;
    return str_make(out, at);
}

static ProjectItem* add_item(ProjectParse* pp, String item_type, String include, String link, u32 flags) {
    ProjectOutput* out = pp->out;
    if (include.len == 0) return 0;
    if (!item_index_reserve(pp)) {
        out->truncated = 1;
        return 0;
    }
    String abs_path = item_absolute_path(pp, include);

    u32 slot = INVALID_INDEX;
    u32 hash = (u32)(str_hash_nocase(abs_path) >> 16);
    u32 existing = item_index_find(pp, abs_path, hash, &slot);
    if (existing != INVALID_INDEX) {
        ProjectItem* item = &out->items[existing];
        if (!(item->flags & ITEM_FLAG_REMOVED)) return 0; // duplicate inside this project
        // Re-included after a Remove: reuse the slot with the new definition.
        item->item_type = item_type;
        item->include = include;
        item->flags = flags;
        item->virtual_dir = (flags & ITEM_FLAG_FOLDER) ? include : directory_virtual_dir(include, link);
        return item;
    }
    if (out->item_count >= pp->sol->capacity.items) {
        out->truncated = 1;
        return 0;
    }
    ProjectItem* item = STAGE_PUSH(pp, items, item_count, item_capacity, ProjectItem, 64);
    if (!item) {
        out->truncated = 1;
        return 0;
    }
    item->item_type = item_type;
    item->include = include;
    item->abs_path = abs_path;
    item->flags = flags;
    if (flags & ITEM_FLAG_FOLDER) {
        String dir = include;
        while (dir.len && char_is_sep(dir.data[dir.len - 1])) --dir.len;
        item->virtual_dir = dir;
    } else {
        item->virtual_dir = directory_virtual_dir(include, link);
    }
    if (slot != INVALID_INDEX) {
        pp->item_slots[slot] = out->item_count - 1;
        pp->item_slot_hashes[slot] = hash;
    }
    return item;
}

// ---------------------------------------------------------------------------
// File system walking for wildcards and SDK default items
//
// A walk first takes a snapshot of the directory tree: every directory is
// listed by its own FINE job, so a deep tree is listed by all workers at
// once. The snapshot keeps the listing order, and the project then visits it
// depth first exactly like a recursive walk would.

struct ScanRequest;
struct ScanDir;

struct ScanEntry {
    String   name;
    ScanDir* child;   // listed sub directory; null for files and skipped dirs
    b32      is_dir;
};

struct ScanDir {
    String       abs;
    ScanEntry*   entries;
    u32          count;
    u32          depth;   // 0 = walk root
    ScanRequest* request;
    b32          hidden;  // a folder view leaves it out (a CMake build tree)
};

struct ScanRequest {
    LoadContext* ctx;
    JobCounter   counter;
    u32          max_depth;
    b32          default_excludes;
    b32          folder_view;   // an opened folder: hidden entries and CMake build trees are left out
    // Glob pattern split at separators. Directories that cannot lead to a
    // match are not listed (unless a "**" segment came before them).
    b32          prune;
    String       segments[MAX_GLOB_SEGMENTS];
    u32          segment_count;
    u32          first_globstar;
    volatile u32 dirs;
    volatile u32 entries;
};

struct ScanCollect {
    ScanDir*   dir;
    Arena*     stage;
    ScanEntry* entries;
    u32        count;
    u32        capacity;
    b32        in_stage;
};

static b32 default_item_excluded(b32 at_root, String name, b32 is_dir) {
    if (name.len && name.data[0] == '.') return 1; // **/.*/** and dot files
    if (is_dir) {
        if (at_root && (str_eq_nocase(name, STR("bin")) || str_eq_nocase(name, STR("obj")))) return 1;
        if (str_eq_nocase(name, STR("node_modules"))) return 1;
        return 0;
    }
    String ext = path_extension(name);
    if (str_eq_nocase(ext, STR(".user")) || str_eq_nocase(ext, STR(".sln")) || str_eq_nocase(ext, STR(".slnx")) ||
        str_eq_nocase(ext, STR(".vssscc"))) {
        return 1;
    }
    if (ext.len > 5 && str_ends_with_nocase(ext, STR("proj"))) return 1; // **/*.*proj
    return 0;
}

static void scan_visit(void* user, String name, b32 is_dir) {
    ScanCollect* c = (ScanCollect*)user;
    ScanRequest* req = c->dir->request;
    if (req->default_excludes && default_item_excluded(c->dir->depth == 0, name, is_dir)) return;
    if (req->folder_view && name.len && name.data[0] == '.') return;
    if (c->count == c->capacity) {
        // Rare: more entries than the temporary buffer holds.
        u32 capacity = c->capacity;
        ScanEntry* grown = (ScanEntry*)stage_grow(c->stage, c->entries, c->count, &capacity, sizeof(ScanEntry),
                                                  alignof(ScanEntry), 1024);
        if (capacity == c->capacity) return;
        c->entries = grown;
        c->capacity = capacity;
        c->in_stage = 1;
    }
    String copy = str_copy(c->stage, name);
    if (copy.len != name.len) return;
    ScanEntry* entry = &c->entries[c->count++];
    entry->name = copy;
    entry->child = 0;
    entry->is_dir = is_dir;
}

static b32 scan_may_match(ScanRequest* req, u32 segment, String name) {
    if (!req->prune || req->first_globstar <= segment) return 1;
    if (segment + 1 >= req->segment_count) return 0; // the last segment names files
    return glob_match(req->segments[segment], name);
}

static void scan_dir_job(void* data, u32 worker) {
    ScanDir* dir = (ScanDir*)data;
    ScanRequest* req = dir->request;
    LoadWorker* w = &req->ctx->workers[worker];
    ArenaMark mark = arena_mark(w->scratch);
    ScanCollect c;
    memset(&c, 0, sizeof(c));
    c.dir = dir;
    c.stage = w->stage;
    c.capacity = 1024;
    c.entries = ARENA_PUSH_ARRAY_NOZERO(w->scratch, ScanEntry, c.capacity);
    if (!c.entries) c.capacity = 0;
    platform_list_directory(w->scratch, dir->abs, scan_visit, &c);
    ScanEntry* entries = c.entries;
    if (!c.in_stage && c.count) {
        entries = ARENA_PUSH_ARRAY_NOZERO(w->stage, ScanEntry, c.count);
        if (entries) memcpy(entries, c.entries, (size_t)c.count * sizeof(ScanEntry));
        else c.count = 0;
    }
    arena_restore(mark);
    dir->entries = entries;
    dir->count = c.count;
    atomic_add_u32(&req->dirs, 1);
    atomic_add_u32(&req->entries, c.count);

    if (req->folder_view && dir->depth > 0) {
        // A CMake build tree (out\build\x64-Debug) is generated, not source.
        for (u32 i = 0; i < dir->count; ++i) {
            if (!dir->entries[i].is_dir && str_eq_nocase(dir->entries[i].name, STR("CMakeCache.txt"))) {
                dir->hidden = 1;
                dir->count = 0;
                return;
            }
        }
    }
    if (dir->depth + 1 >= req->max_depth) return;
    for (u32 i = 0; i < dir->count; ++i) {
        ScanEntry* entry = &dir->entries[i];
        if (!entry->is_dir || !scan_may_match(req, dir->depth, entry->name)) continue;
        ScanDir* child = ARENA_PUSH_STRUCT(w->stage, ScanDir);
        if (!child) break;
        child->abs = str_concat3(w->stage, dir->abs, STR(PATH_SEP_STR), entry->name);
        if (!child->abs.len) break;
        child->depth = dir->depth + 1;
        child->request = req;
        entry->child = child;
        jobs_submit(JOB_FINE, scan_dir_job, child, &req->counter, worker);
    }
}

// Lists `root` and everything below it (subject to the request's limits)
// using all workers; returns when the snapshot is complete.
static ScanDir* scan_tree(ProjectParse* pp, ScanRequest* req, String root) {
    u64 start = platform_ticks();
    req->ctx = pp->ctx;
    req->counter.pending = 0;
    req->dirs = 0;
    req->entries = 0;
    ScanDir* dir = ARENA_PUSH_STRUCT(pp->stage, ScanDir);
    if (dir) {
        dir->abs = root;
        dir->request = req;
        scan_dir_job(dir, pp->worker);
        jobs_wait(&req->counter, pp->worker, 1);
    }
    pp->stats->scans += 1;
    pp->stats->dirs += req->dirs;
    pp->stats->entries += req->entries;
    pp->stats->scan_ticks += platform_ticks() - start;
    return dir;
}

typedef void (*WalkFileFn)(ProjectParse* pp, void* user, String rel_path, String name);

// Visits the files of a snapshot in the order a recursive walk would, with
// paths relative to the root separated by '\\'.
static void walk_snapshot(ProjectParse* pp, ScanDir* root, WalkFileFn on_file, void* user) {
    struct Frame {
        ScanDir* dir;
        u32      next;
        u32      rel_len;
    };
    Frame stack[MAX_WALK_DEPTH + 1];
    char rel[4096];
    u32 top = 0;
    stack[0].dir = root;
    stack[0].next = 0;
    stack[0].rel_len = 0;
    for (;;) {
        Frame* frame = &stack[top];
        if (frame->next >= frame->dir->count) {
            if (top == 0) return;
            --top;
            continue;
        }
        if (pp->out->item_count >= pp->sol->capacity.items) {
            pp->out->truncated = 1;
            return;
        }
        ScanEntry* entry = &frame->dir->entries[frame->next++];
        u32 len = frame->rel_len;
        if ((u64)len + 1 + entry->name.len > sizeof(rel)) continue;
        if (len) rel[len++] = '\\';
        memcpy(rel + len, entry->name.data, entry->name.len);
        len += entry->name.len;
        if (entry->is_dir) {
            if (!entry->child || top + 1 >= ARRAY_COUNT(stack)) continue;
            ++top;
            stack[top].dir = entry->child;
            stack[top].next = 0;
            stack[top].rel_len = len;
        } else {
            on_file(pp, user, str_make(rel, len), entry->name);
        }
    }
}

struct GlobContext {
    String item_type;
    String base_rel;   // directory part of the include before the first wildcard (with trailing '\\' or "")
    String pattern;    // remaining pattern relative to base_rel
    String name_pattern; // last pattern segment when it cannot span directories
    u32    flags;
};

static void glob_on_file(ProjectParse* pp, void* user, String rel, String name) {
    GlobContext* glob = (GlobContext*)user;
    // Reject on the file name alone first; most files fail here.
    if (glob->name_pattern.len && !glob_match(glob->name_pattern, name)) return;
    if (!glob_match(glob->pattern, rel)) return;
    String include = str_concat(pp->strings, glob->base_rel, rel);
    add_item(pp, glob->item_type, include, str_make("", 0), glob->flags);
}

static void expand_wildcard(ProjectParse* pp, String item_type, String include, u32 flags) {
    // Split at the last separator before the first wildcard.
    u32 first_wild = 0;
    while (first_wild < include.len && include.data[first_wild] != '*' && include.data[first_wild] != '?') ++first_wild;
    u32 split = 0;
    for (u32 i = 0; i < first_wild; ++i) {
        if (char_is_sep(include.data[i])) split = i + 1;
    }
    GlobContext glob;
    memset(&glob, 0, sizeof(glob));
    glob.item_type = item_type;
    glob.base_rel = str_prefix(include, split);
    glob.pattern = str_skip(include, split);
    glob.flags = flags;

    ScanRequest req;
    memset(&req, 0, sizeof(req));
    req.max_depth = MAX_WALK_DEPTH;
    req.first_globstar = INVALID_INDEX;
    req.prune = 1;
    String rest = glob.pattern;
    while (rest.len) {
        u32 end = 0;
        while (end < rest.len && !char_is_sep(rest.data[end])) ++end;
        String segment = str_prefix(rest, end);
        if (req.segment_count == MAX_GLOB_SEGMENTS) {
            req.prune = 0;
            break;
        }
        if (str_find(segment, STR("**"), 0) != INVALID_INDEX && req.first_globstar == INVALID_INDEX) {
            req.first_globstar = req.segment_count;
        }
        req.segments[req.segment_count++] = segment;
        rest = str_skip(rest, end < rest.len ? end + 1 : end);
    }
    if (req.segment_count == 0) return;
    if (req.first_globstar == INVALID_INDEX) req.max_depth = req.segment_count;
    String last = req.segments[req.segment_count - 1];
    if (str_find(last, STR("**"), 0) == INVALID_INDEX) glob.name_pattern = last;

    String root = path_join_normalize(pp->scratch, pp->project->dir, glob.base_rel, PATH_SEP);
    if (!root.len) return;
    ScanDir* snapshot = scan_tree(pp, &req, root);
    if (snapshot) walk_snapshot(pp, snapshot, glob_on_file, &glob);
}

static void implicit_on_file(ProjectParse* pp, void* user, String rel, String name) {
    (void)user;
    String ext = path_extension(name);
    String type = STR("None");
    b32 compile = (pp->project->kind == PROJECT_KIND_CSHARP && str_eq_nocase(ext, STR(".cs"))) ||
                  (pp->project->kind == PROJECT_KIND_VB && str_eq_nocase(ext, STR(".vb")));
    if (compile) type = STR("Compile");
    else if (str_eq_nocase(ext, STR(".resx"))) type = STR("EmbeddedResource");
    String include = str_copy(pp->strings, rel);
    add_item(pp, type, include, str_make("", 0), ITEM_FLAG_IMPLICIT);
}

// SDK-style projects implicitly include every file below the project
// directory (minus bin/, obj/ and hidden folders).
static void add_implicit_items(ProjectParse* pp) {
    if (pp->implicit_added) return;
    pp->implicit_added = 1;
    ScanRequest req;
    memset(&req, 0, sizeof(req));
    req.max_depth = MAX_WALK_DEPTH;
    req.default_excludes = 1;
    ScanDir* snapshot = scan_tree(pp, &req, pp->project->dir);
    if (snapshot) walk_snapshot(pp, snapshot, implicit_on_file, 0);
}

static void apply_remove(ProjectParse* pp, String item_type, String pattern, b32 implicit_only) {
    ProjectOutput* out = pp->out;
    b32 wild = has_wildcard(pattern);
    for (u32 i = 0; i < out->item_count; ++i) {
        ProjectItem* item = &out->items[i];
        if (item->flags & (ITEM_FLAG_REMOVED | ITEM_FLAG_FOLDER)) continue;
        if (implicit_only && !(item->flags & ITEM_FLAG_IMPLICIT)) continue;
        if (item_type.len && item->item_type != item_type) continue;
        b32 match = wild ? glob_match(pattern, item->include) : path_eq(pattern, item->include);
        if (match) item->flags |= ITEM_FLAG_REMOVED;
    }
}

// ---------------------------------------------------------------------------
// Model helpers

static void add_reference(ProjectParse* pp, ReferenceKind kind, String name, String detail) {
    if (name.len == 0) return;
    ProjectReference* ref = 0;
    if (pp->out->reference_count < pp->sol->capacity.references) {
        ref = STAGE_PUSH(pp, references, reference_count, reference_capacity, ProjectReference, 16);
    }
    if (!ref) {
        pp->out->truncated = 1;
        return;
    }
    ref->kind = kind;
    ref->name = name;
    ref->detail = detail;
}

static void add_project_config(ProjectParse* pp, String configuration, String platform) {
    ProjectOutput* out = pp->out;
    if (configuration.len == 0) return;
    u32 count = out->config_count;
    u32 slot = INVALID_INDEX;
    if (count >= 32 && (u64)(count + 1) * 2 > pp->config_slot_count) {
        u32 size = pp->config_slot_count ? pp->config_slot_count * 2 : 128;
        u32* slots = ARENA_PUSH_ARRAY_NOZERO(pp->scratch, u32, size);
        if (slots) {
            memset(slots, 0xFF, (size_t)size * sizeof(u32));
            for (u32 i = 0; i < out->config_count; ++i) {
                ProjectConfig* c = &out->configs[i];
                u64 hash = str_hash_nocase(c->configuration) ^ (str_hash_nocase(c->platform) * 0x9E3779B97F4A7C15ull);
                u32 at = (u32)hash & (size - 1);
                while (slots[at] != INVALID_INDEX) at = (at + 1) & (size - 1);
                slots[at] = i;
            }
            pp->config_slots = slots;
            pp->config_slot_count = size;
        }
    }
    if (pp->config_slot_count && (u64)(count + 1) * 2 <= pp->config_slot_count) {
        u64 hash = str_hash_nocase(configuration) ^ (str_hash_nocase(platform) * 0x9E3779B97F4A7C15ull);
        slot = (u32)hash & (pp->config_slot_count - 1);
        while (pp->config_slots[slot] != INVALID_INDEX) {
            ProjectConfig* c = &out->configs[pp->config_slots[slot]];
            if (str_eq_nocase(c->configuration, configuration) && str_eq_nocase(c->platform, platform)) return;
            slot = (slot + 1) & (pp->config_slot_count - 1);
        }
    } else {
        for (u32 i = 0; i < out->config_count; ++i) {
            ProjectConfig* c = &out->configs[i];
            if (str_eq_nocase(c->configuration, configuration) && str_eq_nocase(c->platform, platform)) return;
        }
    }
    ProjectConfig* config = 0;
    if (out->config_count < pp->sol->capacity.project_configs) {
        config = STAGE_PUSH(pp, configs, config_count, config_capacity, ProjectConfig, 16);
    }
    if (!config) {
        out->truncated = 1;
        return;
    }
    config->configuration = configuration;
    config->platform = platform;
    if (slot != INVALID_INDEX) pp->config_slots[slot] = out->config_count - 1;
}

static void add_property(ProjectParse* pp, String name, String value) {
    ProjectOutput* out = pp->out;
    for (u32 i = 0; i < out->property_count; ++i) {
        if (out->properties[i].name == name) return; // first definition wins
    }
    ProjectProperty* prop = 0;
    if (out->property_count < pp->sol->capacity.properties) {
        prop = STAGE_PUSH(pp, properties, property_count, property_capacity, ProjectProperty, 8);
    }
    if (!prop) {
        out->truncated = 1;
        return;
    }
    prop->name = name;
    prop->value = value;
}

static b32 is_shown_property(String name) {
    static const char* const shown[] = {
        "Sdk", "TargetFramework", "TargetFrameworks", "OutputType", "ConfigurationType", "PlatformToolset",
        "RootNamespace", "AssemblyName", "ProjectGuid", "Keyword", "WindowsTargetPlatformVersion", "LangVersion",
        "Nullable", "CharacterSet", "UseOfMfc", "CLRSupport", "TargetFrameworkVersion", "ItemsProjectGuid",
        "UseWPF", "UseWindowsForms",
    };
    for (u32 i = 0; i < ARRAY_COUNT(shown); ++i) {
        if (name == str_cstr(shown[i])) return 1;
    }
    return 0;
}

static b32 is_false(String value) {
    return str_eq_nocase(str_trim(value), STR("false"));
}

// Item types that do not represent files shown in the explorer.
static b32 is_non_file_item(String type) {
    static const char* const types[] = {
        "ProjectConfiguration", "PackageVersion", "Using", "InternalsVisibleTo", "ProjectCapability",
        "SupportedPlatform", "BuildMacro", "Analyzer", "DotNetCliToolReference", "BootstrapperPackage",
        "Service", "AssemblyAttribute", "CompilerVisibleProperty", "CompilerVisibleItemMetadata",
        "TrimmerRootAssembly", "RuntimeHostConfigurationOption", "ProjectTools", "WCFMetadata",
        "PackageReference", "ProjectReference", "Reference", "COMReference", "FrameworkReference",
        "GlobalPackageReference", "SharedProjectReference",
    };
    for (u32 i = 0; i < ARRAY_COUNT(types); ++i) {
        if (type == str_cstr(types[i])) return 1;
    }
    return 0;
}

// Reads child metadata elements (<Link>, <Filter>, ...) of the item whose
// OPEN token was just returned, up to and including its CLOSE token.
static void read_item_metadata(XmlParser* parser, const XmlToken* open, Arena* arena, ItemMetadata* meta) {
    String* field = 0;
    XmlToken token;
    while (xml_next(parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == open->depth) return;
            field = 0;
        } else if (token.kind == XML_TOKEN_OPEN) {
            field = 0;
            if (token.depth != open->depth + 1) continue;
            String name = xml_local_name(token.name);
            if (name == STR("Link")) field = &meta->link;
            else if (name == STR("Filter")) field = &meta->filter;
            else if (name == STR("Version")) field = &meta->version;
            else if (name == STR("Name")) field = &meta->name;
            else if (name == STR("Configuration")) field = &meta->configuration;
            else if (name == STR("Platform")) field = &meta->platform;
            else if (name == STR("HintPath")) field = &meta->hint_path;
            if (!field) xml_skip_element(parser, &token);
        } else if (token.kind == XML_TOKEN_TEXT && field && token.depth == open->depth + 1) {
            *field = token.is_cdata ? str_trim(token.text) : msbuild_value(arena, token.text);
            field = 0;
        }
    }
}

// Reads the text content of the element whose OPEN token was just returned.
static String read_element_text(XmlParser* parser, const XmlToken* open, Arena* arena) {
    String result = str_make("", 0);
    if (open->self_closing) {
        xml_skip_element(parser, open);
        return result;
    }
    XmlToken token;
    while (xml_next(parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == open->depth) break;
        if (token.kind == XML_TOKEN_TEXT && token.depth == open->depth && result.len == 0) {
            result = token.is_cdata ? str_trim(token.text) : msbuild_value(arena, token.text);
        }
    }
    return result;
}

// "'$(Configuration)|$(Platform)'=='Debug|x64'" -> Debug, x64
static void config_from_condition(ProjectParse* pp, String condition) {
    if (str_find(condition, STR("$(Configuration)"), 0) == INVALID_INDEX) return;
    u32 eq = str_find(condition, STR("=="), 0);
    if (eq == INVALID_INDEX) return;
    String rhs = str_trim(str_skip(condition, eq + 2));
    if (rhs.len < 2 || rhs.data[0] != '\'') return;
    u32 close = str_find_char(rhs, '\'', 1);
    if (close == INVALID_INDEX) return;
    String value = str_trim(str_make(rhs.data + 1, close - 1));
    if (value.len == 0 || str_contains_char(value, '$')) return;
    u32 bar = str_find_char(value, '|', 0);
    String configuration = bar == INVALID_INDEX ? value : str_trim(str_prefix(value, bar));
    String platform = bar == INVALID_INDEX ? str_make("", 0) : str_trim(str_skip(value, bar + 1));
    add_project_config(pp, configuration, platform);
}

static void handle_item(ProjectParse* pp, XmlParser* parser, const XmlToken* open) {
    Arena* strings = pp->strings;
    String type = xml_local_name(open->name);
    ItemMetadata meta;
    memset(&meta, 0, sizeof(meta));
    String include = str_make("", 0);
    String remove = str_make("", 0);
    String attrs = open->attrs;
    String name, raw, values[5] = {};
    u32 seen = 0;
    while (xml_next_attr(&attrs, &name, &raw)) {
        u32 field = INVALID_INDEX;
        if (name == STR("Include")) field = 0;
        else if (name == STR("Remove")) field = 1;
        else if (name == STR("Link")) field = 2;
        else if (name == STR("Version")) field = 3;
        else if (name == STR("VersionOverride")) field = 4;
        if (field == INVALID_INDEX || (seen & (1u << field))) continue;
        seen |= 1u << field;
        values[field] = raw;
    }
    b32 has_include = (seen & 1) != 0;
    b32 has_remove = (seen & 2) != 0;
    if (has_include) include = msbuild_value(strings, values[0]);
    if (has_remove) remove = msbuild_value(strings, values[1]);
    if (seen & 4) meta.link = msbuild_value(strings, values[2]);
    if (seen & 8) meta.version = msbuild_value(strings, values[3]);
    if ((seen & 16) && meta.version.len == 0) meta.version = msbuild_value(strings, values[4]);
    read_item_metadata(parser, open, strings, &meta);

    if (has_remove) {
        String list = remove;
        String piece;
        while (str_next_token(&list, ';', &piece)) {
            piece = strip_directory_macros(str_trim(piece));
            if (piece.len) apply_remove(pp, type, piece, 0);
        }
    }
    if (!has_include) return; // Update="..." items only change metadata

    String list = include;
    String piece;
    while (str_next_token(&list, ';', &piece)) {
        piece = str_trim(piece);
        if (piece.len == 0) continue;
        if (type == STR("ProjectReference")) {
            String project_name = meta.name.len ? meta.name : path_stem(piece);
            add_reference(pp, REFERENCE_PROJECT, project_name, piece);
        } else if (type == STR("PackageReference") || type == STR("GlobalPackageReference")) {
            add_reference(pp, REFERENCE_PACKAGE, piece, meta.version);
        } else if (type == STR("Reference")) {
            u32 comma = str_find_char(piece, ',', 0);
            String assembly_name = comma == INVALID_INDEX ? piece : str_trim(str_prefix(piece, comma));
            add_reference(pp, REFERENCE_ASSEMBLY, assembly_name, meta.hint_path);
        } else if (type == STR("COMReference")) {
            add_reference(pp, REFERENCE_COM, piece, str_make("", 0));
        } else if (type == STR("FrameworkReference")) {
            add_reference(pp, REFERENCE_FRAMEWORK, piece, str_make("", 0));
        } else if (type == STR("ProjectConfiguration")) {
            u32 bar = str_find_char(piece, '|', 0);
            String configuration = meta.configuration.len ? meta.configuration
                                 : (bar == INVALID_INDEX ? piece : str_prefix(piece, bar));
            String platform = meta.platform.len ? meta.platform
                            : (bar == INVALID_INDEX ? str_make("", 0) : str_skip(piece, bar + 1));
            add_project_config(pp, configuration, platform);
        } else if (is_non_file_item(type)) {
            continue;
        } else {
            piece = strip_directory_macros(piece);
            if (piece.len == 0) continue;
            u32 flags = type == STR("Folder") ? ITEM_FLAG_FOLDER : 0;
            if (has_wildcard(piece) && !str_contains_char(piece, '$')) {
                expand_wildcard(pp, type, piece, flags);
            } else {
                add_item(pp, type, piece, meta.link, flags);
            }
        }
    }
}

static void handle_property(ProjectParse* pp, XmlParser* parser, const XmlToken* open) {
    String name = xml_local_name(open->name);
    b32 shown = is_shown_property(name);
    if (!shown && name != STR("EnableDefaultItems") && name != STR("EnableDefaultCompileItems") &&
        name != STR("EnableDefaultNoneItems") && name != STR("EnableDefaultEmbeddedResourceItems") &&
        name != STR("Configurations") && name != STR("Platforms")) {
        xml_skip_element(parser, open);
        return;
    }
    String value = read_element_text(parser, open, pp->strings);
    if (name == STR("EnableDefaultItems")) {
        if (is_false(value)) {
            pp->disable_default_compile = pp->disable_default_none = pp->disable_default_embedded = 1;
        }
    } else if (name == STR("EnableDefaultCompileItems")) {
        if (is_false(value)) pp->disable_default_compile = 1;
    } else if (name == STR("EnableDefaultNoneItems")) {
        if (is_false(value)) pp->disable_default_none = 1;
    } else if (name == STR("EnableDefaultEmbeddedResourceItems")) {
        if (is_false(value)) pp->disable_default_embedded = 1;
    } else if (name == STR("Configurations")) {
        if (!pp->configurations_property.len) pp->configurations_property = value;
    } else if (name == STR("Platforms")) {
        if (!pp->platforms_property.len) pp->platforms_property = value;
    }
    if (value.len && shown) add_property(pp, name, value);
}

static void mark_sdk_style(ProjectParse* pp, String sdk) {
    Project* project = pp->project;
    if (sdk.len) add_property(pp, STR("Sdk"), sdk);
    if (project->flags & PROJECT_FLAG_SDK_STYLE) return;
    project->flags |= PROJECT_FLAG_SDK_STYLE;
    add_implicit_items(pp);
}

static void add_target(ProjectParse* pp, const XmlToken* open) {
    Arena* strings = pp->strings;
    String raw;
    if (!xml_attr(open->attrs, STR("Name"), &raw)) return;
    ProjectTarget* target = 0;
    if (pp->out->target_count < pp->sol->capacity.targets) {
        target = STAGE_PUSH(pp, targets, target_count, target_capacity, ProjectTarget, 16);
    }
    if (!target) {
        pp->out->truncated = 1;
        return;
    }
    target->name = msbuild_value(strings, raw);
    target->depends_on = str_make("", 0);
    static const char* const relations[] = { "DependsOnTargets", "BeforeTargets", "AfterTargets" };
    static const char* const labels[] = { "depends on ", "before ", "after " };
    for (u32 i = 0; i < ARRAY_COUNT(relations); ++i) {
        if (!xml_attr(open->attrs, str_cstr(relations[i]), &raw)) continue;
        String value = msbuild_value(strings, raw);
        if (value.len == 0) continue;
        String part = str_concat(strings, str_cstr(labels[i]), value);
        target->depends_on = target->depends_on.len ? str_concat3(strings, target->depends_on, STR(", "), part) : part;
    }
}

enum GroupKind {
    GROUP_NONE = 0,
    GROUP_PROPERTIES,
    GROUP_ITEMS,
};

static b32 parse_project_xml(ProjectParse* pp, String text) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    GroupKind group = GROUP_NONE;
    u32 group_depth = 0;
    b32 root_ok = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (group != GROUP_NONE && token.depth == group_depth) group = GROUP_NONE;
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        String name = xml_local_name(token.name);
        String raw;

        if (token.depth == 1) {
            if (name != STR("Project")) return 0;
            root_ok = 1;
            if (xml_attr(token.attrs, STR("Sdk"), &raw)) mark_sdk_style(pp, msbuild_value(pp->strings, raw));
            continue;
        }
        if (group != GROUP_NONE && token.depth == group_depth + 1) {
            if (group == GROUP_ITEMS) handle_item(pp, &parser, &token);
            else handle_property(pp, &parser, &token);
            continue;
        }
        if (name == STR("PropertyGroup") || name == STR("ItemGroup")) {
            group = name == STR("ItemGroup") ? GROUP_ITEMS : GROUP_PROPERTIES;
            group_depth = token.depth;
            if (group == GROUP_PROPERTIES && xml_attr(token.attrs, STR("Condition"), &raw)) {
                config_from_condition(pp, xml_decode(pp->strings, raw));
            }
            continue;
        }
        if (name == STR("Choose") || name == STR("When") || name == STR("Otherwise")) continue;
        if (token.depth == 2 && name == STR("Target")) {
            add_target(pp, &token);
        } else if (token.depth == 2 && name == STR("Sdk")) {
            if (xml_attr(token.attrs, STR("Name"), &raw)) mark_sdk_style(pp, msbuild_value(pp->strings, raw));
        } else if (token.depth == 2 && name == STR("Import")) {
            if (xml_attr(token.attrs, STR("Sdk"), &raw)) mark_sdk_style(pp, msbuild_value(pp->strings, raw));
        }
        xml_skip_element(&parser, &token);
    }
    return root_ok && !parser.error;
}

// ---------------------------------------------------------------------------
// .filters files (Visual C++ virtual folders)
//
// A .filters file is read and parsed by a job on another worker while the
// project itself is parsed, then applied once both are done. Everything the
// job keeps lives in that worker's stage/strings/files arenas, which outlive
// the load phase.

struct FilterPair {
    String include;
    String filter;
};

struct FiltersJob {
    LoadContext* ctx;
    String path;
    FilterPair* pairs;
    u32 pair_count, pair_capacity;
    String* declared;
    u32 declared_count, declared_capacity;
    StrMap map; // include -> index into pairs, first one wins
    b32 mapped;
    b32 found;
    u32 bytes_read;
    u64 ticks;
};

static void filters_collect_job(void* data, u32 worker) {
    FiltersJob* job = (FiltersJob*)data;
    u64 start = platform_ticks();
    LoadWorker* w = &job->ctx->workers[worker];
    String raw;
    ArenaMark mark = arena_mark(w->scratch);
    job->found = platform_read_file(w->files, w->scratch, job->path, &raw);
    arena_restore(mark);
    if (!job->found) {
        job->ticks = platform_ticks() - start;
        return;
    }
    job->bytes_read = raw.len;
    String text = text_decode_to_utf8(w->files, raw);

    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    b32 in_items = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 2) in_items = 0;
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 2) {
            in_items = xml_local_name(token.name) == STR("ItemGroup");
            if (!in_items) xml_skip_element(&parser, &token);
            continue;
        }
        if (!in_items || token.depth != 3) continue;
        String raw_include;
        String include = str_make("", 0);
        if (xml_attr(token.attrs, STR("Include"), &raw_include)) {
            include = strip_directory_macros(msbuild_value(w->strings, raw_include));
        }
        ItemMetadata meta;
        memset(&meta, 0, sizeof(meta));
        read_item_metadata(&parser, &token, w->strings, &meta);
        if (include.len == 0) continue;
        if (xml_local_name(token.name) == STR("Filter")) {
            if (job->declared_count == job->declared_capacity) {
                job->declared = (String*)stage_grow(w->stage, job->declared, job->declared_count,
                                                    &job->declared_capacity, sizeof(String), alignof(String), 64);
                if (job->declared_count == job->declared_capacity) continue;
            }
            job->declared[job->declared_count++] = include;
        } else if (meta.filter.len) {
            if (job->pair_count == job->pair_capacity) {
                job->pairs = (FilterPair*)stage_grow(w->stage, job->pairs, job->pair_count, &job->pair_capacity,
                                                     sizeof(FilterPair), alignof(FilterPair), 256);
                if (job->pair_count == job->pair_capacity) continue;
            }
            job->pairs[job->pair_count].include = include;
            job->pairs[job->pair_count].filter = meta.filter;
            ++job->pair_count;
        }
    }
    job->mapped = strmap_init(&job->map, w->stage, job->pair_count + 1);
    if (job->mapped) {
        for (u32 i = 0; i < job->pair_count; ++i) strmap_insert(&job->map, job->pairs[i].include, i);
    }
    job->ticks = platform_ticks() - start;
}

static void apply_filters(ProjectParse* pp, FiltersJob* job) {
    ProjectOutput* out = pp->out;
    if (!job->mapped) return;

    pp->project->flags |= PROJECT_FLAG_HAS_FILTERS;
    for (u32 i = 0; i < out->item_count; ++i) {
        ProjectItem* item = &out->items[i];
        if (item->flags & ITEM_FLAG_FOLDER) continue;
        u32 value = strmap_get(&job->map, item->include);
        item->virtual_dir = value != INVALID_INDEX ? job->pairs[value].filter : str_make("", 0);
    }
    // Declared filters are shown even when they contain no files.
    for (u32 f = 0; f < job->declared_count; ++f) {
        ProjectItem* item = 0;
        if (out->item_count < pp->sol->capacity.items) {
            item = STAGE_PUSH(pp, items, item_count, item_capacity, ProjectItem, 64);
        }
        if (!item) {
            out->truncated = 1;
            break;
        }
        item->item_type = STR("Filter");
        item->include = job->declared[f];
        item->abs_path = str_make("", 0);
        item->virtual_dir = job->declared[f];
        item->flags = ITEM_FLAG_FOLDER;
    }
}

// ---------------------------------------------------------------------------
// Entry points

static ProjectLoadStats* project_stats(LoadContext* ctx, u32 project_index, ProjectLoadStats* fallback) {
    return ctx->sol->stats.projects ? &ctx->sol->stats.projects[project_index] : fallback;
}

void project_load_staged(LoadContext* ctx, u32 project_index, u32 worker) {
    Solution* sol = ctx->sol;
    Project* project = &sol->projects[project_index];
    LoadWorker* w = &ctx->workers[worker];
    ProjectLoadStats fallback;
    memset(&fallback, 0, sizeof(fallback));
    ProjectLoadStats* stats = project_stats(ctx, project_index, &fallback);
    u64 start = platform_ticks();
    stats->start_ticks = start - ctx->start_ticks;
    stats->worker = worker;

    if (project->kind == PROJECT_KIND_FOLDER) {
        project_scan_folder_staged(ctx, project_index, worker);
        return;
    }
    if (project->kind == PROJECT_KIND_CMAKE) {
        // Read with the CMake files (solution_parse_cmake): nothing to load.
        stats->end_ticks = platform_ticks() - ctx->start_ticks;
        return;
    }
    if (project->kind == PROJECT_KIND_WEBSITE || project->kind == PROJECT_KIND_UNKNOWN) {
        project->load_error = STR("This project type is not supported by JooballinIDE.");
        stats->end_ticks = platform_ticks() - ctx->start_ticks;
        return;
    }

    String raw;
    ArenaMark mark = arena_mark(w->scratch);
    b32 read = platform_read_file(w->files, w->scratch, project->abs_path, &raw);
    arena_restore(mark);
    if (!read) {
        project->load_error = str_concat(w->strings, STR("The project file was not found: "), project->abs_path);
        ProjectParse pp;
        memset(&pp, 0, sizeof(pp));
        pp.sol = sol;
        pp.out = &ctx->outputs[project_index];
        pp.stage = w->stage;
        pp.strings = w->strings;
        project_diagnostic(&pp, STR("Project '"), project->name, STR("' could not be loaded (file not found)."));
        stats->end_ticks = platform_ticks() - ctx->start_ticks;
        return;
    }
    String text = text_decode_to_utf8(w->files, raw);
    stats->files_read += 1;
    stats->bytes_read += raw.len;
    stats->read_ticks += platform_ticks() - start;
    project_parse_staged(ctx, project_index, worker, text);
    stats->end_ticks = platform_ticks() - ctx->start_ticks;
}

void project_parse_staged(LoadContext* ctx, u32 project_index, u32 worker, String text) {
    Solution* sol = ctx->sol;
    Project* project = &sol->projects[project_index];
    LoadWorker* w = &ctx->workers[worker];
    ProjectLoadStats fallback;
    memset(&fallback, 0, sizeof(fallback));

    ProjectParse pp;
    memset(&pp, 0, sizeof(pp));
    pp.sol = sol;
    pp.ctx = ctx;
    pp.worker = worker;
    pp.files = w->files;
    pp.strings = w->strings;
    pp.scratch = w->scratch;
    pp.stage = w->stage;
    pp.project = project;
    pp.out = &ctx->outputs[project_index];
    pp.stats = project_stats(ctx, project_index, &fallback);
    pp.project_index = project_index;
    ProjectOutput* out = pp.out;

    u64 parse_start = platform_ticks();
    u64 scan_before = pp.stats->scan_ticks;

    // Read and parse the .filters file on another worker meanwhile.
    FiltersJob* filters = ARENA_PUSH_STRUCT(pp.stage, FiltersJob);
    JobCounter filters_counter = {};
    if (filters) {
        filters->ctx = ctx;
        filters->path = str_concat(pp.stage, project->abs_path, STR(".filters"));
        jobs_submit(JOB_FINE, filters_collect_job, filters, &filters_counter, worker);
    }

    ArenaMark dir_mark = arena_mark(pp.scratch);
    String normalized_dir = path_join_normalize(pp.scratch, STR(""), project->dir, PATH_SEP);
    pp.normalized_dir = normalized_dir == project->dir;
    arena_restore(dir_mark);
    ArenaMark parse_mark = arena_mark(pp.scratch);

    b32 ok = parse_project_xml(&pp, text);
    if (!ok) {
        project->load_error = STR("The project file could not be parsed as an MSBuild project.");
        project_diagnostic(&pp, STR("Project '"), project->name, STR("' is not a valid MSBuild project file."));
    }
    project->flags |= PROJECT_FLAG_LOADED;

    if (pp.implicit_added) {
        for (u32 i = 0; i < out->item_count; ++i) {
            ProjectItem* item = &out->items[i];
            if (!(item->flags & ITEM_FLAG_IMPLICIT)) continue;
            b32 disabled = (item->item_type == STR("Compile") && pp.disable_default_compile) ||
                           (item->item_type == STR("None") && pp.disable_default_none) ||
                           (item->item_type == STR("EmbeddedResource") && pp.disable_default_embedded);
            if (disabled) item->flags |= ITEM_FLAG_REMOVED;
        }
    }

    // SDK-style configurations come from properties (with defaults).
    if ((project->flags & PROJECT_FLAG_SDK_STYLE) && out->config_count == 0) {
        String configs = pp.configurations_property.len ? pp.configurations_property : STR("Debug;Release");
        String platforms = pp.platforms_property.len ? pp.platforms_property : STR("AnyCPU");
        String config;
        while (str_next_token(&configs, ';', &config)) {
            config = str_trim(config);
            if (config.len == 0) continue;
            String rest = platforms;
            String platform;
            while (str_next_token(&rest, ';', &platform)) {
                platform = str_trim(platform);
                if (platform.len) add_project_config(&pp, config, platform);
            }
        }
    }
    arena_restore(parse_mark);
    u64 filters_start = platform_ticks();
    pp.stats->parse_ticks += (filters_start - parse_start) - (pp.stats->scan_ticks - scan_before);

    // Visual C++ style projects use .filters files for their virtual folders;
    // without one, files are listed flat like Visual Studio does.
    jobs_wait(&filters_counter, worker, 1);
    b32 cpp_like = project->kind == PROJECT_KIND_CPP || str_ends_with_nocase(project->abs_path, STR(".vcxitems"));
    ArenaMark filters_mark = arena_mark(pp.scratch);
    if (filters && filters->found) {
        pp.stats->files_read += 1;
        pp.stats->bytes_read += filters->bytes_read;
        apply_filters(&pp, filters);
    } else if (cpp_like) {
        for (u32 i = 0; i < out->item_count; ++i) {
            if (!(out->items[i].flags & ITEM_FLAG_FOLDER)) out->items[i].virtual_dir = str_make("", 0);
        }
    }
    arena_restore(filters_mark);
    // Filter time is the parallel job's own time plus applying it here.
    pp.stats->filters_ticks += platform_ticks() - filters_start + (filters ? filters->ticks : 0);
}

// ---------------------------------------------------------------------------
// An opened folder: every file and directory below it, in listing order (the
// tree sorts them).

static String folder_item_type(String name) {
    String ext = path_extension(name);
    static const char* const sources[] = { ".c", ".cc", ".cpp", ".cxx", ".c++", ".ixx", ".cppm" };
    static const char* const headers[] = { ".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp", ".tpp" };
    for (u32 i = 0; i < ARRAY_COUNT(sources); ++i) {
        if (str_eq_nocase(ext, str_cstr(sources[i]))) return STR("ClCompile");
    }
    for (u32 i = 0; i < ARRAY_COUNT(headers); ++i) {
        if (str_eq_nocase(ext, str_cstr(headers[i]))) return STR("ClInclude");
    }
    return STR("None");
}

// Appends one entry of the folder (`rel` separated by '\\').
static void folder_add_item(ProjectParse* pp, String rel, b32 is_dir) {
    ProjectOutput* out = pp->out;
    if (out->item_count >= pp->sol->capacity.items) {
        out->truncated = 1;
        return;
    }
    String include = str_copy(pp->strings, rel);
    String dir = pp->project->dir;
    b32 separator = dir.len && !char_is_sep(dir.data[dir.len - 1]);
    u64 len = (u64)dir.len + separator + rel.len;
    char* abs = len < 0xFFFFFFFFull ? (char*)arena_push(pp->strings, len + 1, 1) : 0;
    ProjectItem* item = include.len == rel.len && abs ? STAGE_PUSH(pp, items, item_count, item_capacity, ProjectItem, 256) : 0;
    if (!item) {
        out->truncated = 1;
        return;
    }
    memcpy(abs, dir.data, dir.len);
    u32 at = dir.len;
    if (separator) abs[at++] = PATH_SEP;
    for (u32 i = 0; i < rel.len; ++i) abs[at++] = char_is_sep(rel.data[i]) ? PATH_SEP : rel.data[i];
    abs[at] = 0;
    item->item_type = is_dir ? STR("Folder") : folder_item_type(include);
    item->include = include;
    item->abs_path = str_make(abs, at);
    item->flags = is_dir ? (u32)ITEM_FLAG_FOLDER : 0u;
    item->virtual_dir = is_dir ? include : path_directory(include);
}

void project_scan_folder_staged(LoadContext* ctx, u32 project_index, u32 worker) {
    Solution* sol = ctx->sol;
    Project* project = &sol->projects[project_index];
    LoadWorker* w = &ctx->workers[worker];
    ProjectLoadStats fallback;
    memset(&fallback, 0, sizeof(fallback));
    ProjectParse pp;
    memset(&pp, 0, sizeof(pp));
    pp.sol = sol;
    pp.ctx = ctx;
    pp.worker = worker;
    pp.files = w->files;
    pp.strings = w->strings;
    pp.scratch = w->scratch;
    pp.stage = w->stage;
    pp.project = project;
    pp.out = &ctx->outputs[project_index];
    pp.stats = project_stats(ctx, project_index, &fallback);
    pp.project_index = project_index;
    u64 start = platform_ticks();
    pp.stats->start_ticks = start - ctx->start_ticks;
    pp.stats->worker = worker;
    project->flags |= PROJECT_FLAG_LOADED;

    ScanRequest req;
    memset(&req, 0, sizeof(req));
    req.max_depth = MAX_WALK_DEPTH;
    req.folder_view = 1;
    ScanDir* root = scan_tree(&pp, &req, project->dir);
    if (!root) {
        pp.out->truncated = 1;
    } else {
        // Depth first, like walk_snapshot, with the directories too.
        struct Frame {
            ScanDir* dir;
            u32      next;
            u32      rel_len;
        };
        Frame stack[MAX_WALK_DEPTH + 1];
        char rel[4096];
        u32 top = 0;
        stack[0].dir = root;
        stack[0].next = 0;
        stack[0].rel_len = 0;
        for (;;) {
            Frame* frame = &stack[top];
            if (frame->next >= frame->dir->count) {
                if (top == 0) break;
                --top;
                continue;
            }
            if (pp.out->truncated) break;
            ScanEntry* entry = &frame->dir->entries[frame->next++];
            if (entry->is_dir && entry->child && entry->child->hidden) continue;
            u32 len = frame->rel_len;
            if ((u64)len + 1 + entry->name.len > sizeof(rel)) continue;
            if (len) rel[len++] = '\\';
            memcpy(rel + len, entry->name.data, entry->name.len);
            len += entry->name.len;
            folder_add_item(&pp, str_make(rel, len), entry->is_dir);
            if (entry->is_dir && entry->child && top + 1 < ARRAY_COUNT(stack)) {
                ++top;
                stack[top].dir = entry->child;
                stack[top].next = 0;
                stack[top].rel_len = len;
            }
        }
    }
    if (pp.out->truncated) {
        project_diagnostic(&pp, STR("The folder has more files than fit; "), STR("the explorer shows a partial view."),
                           STR(""));
    }
    pp.stats->end_ticks = platform_ticks() - ctx->start_ticks;
}

static u32 merge_copy(Solution* sol, void* dst, u32* dst_count, u32 capacity, const void* src, u32 count, u64 size) {
    u32 room = capacity > *dst_count ? capacity - *dst_count : 0;
    if (count > room) {
        sol->truncated = 1;
        count = room;
    }
    if (count) memcpy((u8*)dst + (u64)*dst_count * size, src, (size_t)(count * size));
    *dst_count += count;
    return count;
}

void project_merge(Solution* sol, u32 project_index, ProjectOutput* o) {
    Project* p = &sol->projects[project_index];
    p->first_item = sol->item_count;
    p->item_count = merge_copy(sol, sol->items, &sol->item_count, sol->capacity.items, o->items, o->item_count,
                               sizeof(ProjectItem));
    p->first_reference = sol->reference_count;
    p->reference_count = merge_copy(sol, sol->references, &sol->reference_count, sol->capacity.references,
                                    o->references, o->reference_count, sizeof(ProjectReference));
    p->first_target = sol->target_count;
    p->target_count = merge_copy(sol, sol->targets, &sol->target_count, sol->capacity.targets, o->targets,
                                 o->target_count, sizeof(ProjectTarget));
    p->first_config = sol->project_config_count;
    p->config_count = merge_copy(sol, sol->project_configs, &sol->project_config_count, sol->capacity.project_configs,
                                 o->configs, o->config_count, sizeof(ProjectConfig));
    p->first_property = sol->property_count;
    p->property_count = merge_copy(sol, sol->properties, &sol->property_count, sol->capacity.properties, o->properties,
                                   o->property_count, sizeof(ProjectProperty));
    merge_copy(sol, sol->diagnostics, &sol->diagnostic_count, sol->capacity.diagnostics, o->diagnostics,
               o->diagnostic_count, sizeof(String));
    if (o->truncated) sol->truncated = 1;
}

void project_parse(Solution* sol, Memory* memory, u32 project_index, String text) {
    ArenaMark mark = arena_mark(&memory->scratch);
    LoadContext ctx;
    if (load_context_init(&ctx, sol, memory, jobs_worker_count())) {
        project_parse_staged(&ctx, project_index, 0, text);
        project_merge(sol, project_index, &ctx.outputs[project_index]);
    } else {
        sol->truncated = 1;
    }
    arena_restore(mark);
}
