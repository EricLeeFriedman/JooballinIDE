// git.cpp - the Git repository that holds the open solution, and GitHub sign-in.
#include "ide/git.h"
#include "ide/git_publish.h"
#include "ide/update.h"
#include "ide/workspace.h"
#include "base/hash.h"

#include <stdio.h>
#include <stdlib.h>

static void git_set(char* dest, u32* dest_len, u32 capacity, String text) {
    u32 n = MIN(text.len, capacity - 1);
    memcpy(dest, text.data, n);
    dest[n] = 0;
    *dest_len = n;
}

static b32 git_is_hex(String s) {
    if (s.len != 40 && s.len != 64) return 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

// `base` + separator + `rel` ('/' in `rel` becomes the platform's).
static String git_path(Arena* arena, String base, String rel) {
    u64 len = (u64)base.len + 1 + rel.len;
    if (len >= GIT_PATH_CAPACITY) return str_make("", 0);
    char* out = (char*)arena_push(arena, len + 1, 1);
    if (!out) return str_make("", 0);
    memcpy(out, base.data, base.len);
    u32 at = base.len;
    if (at && !char_is_sep(out[at - 1])) out[at++] = PATH_SEP;
    for (u32 i = 0; i < rel.len; ++i) out[at++] = char_is_sep(rel.data[i]) ? PATH_SEP : rel.data[i];
    out[at] = 0;
    return str_make(out, at);
}

// ---------------------------------------------------------------------------
// Finding the repository.

// The git directory a .git entry in `dir` stands for, built in `arena`.
static String git_dir_of(Arena* arena, Arena* scratch, String dir) {
    String dot_git = git_path(arena, dir, STR(".git"));
    if (!dot_git.len) return dot_git;
    if (platform_directory_exists(scratch, dot_git)) return dot_git;
    if (!platform_file_exists(scratch, dot_git)) return str_make("", 0);
    // A linked worktree or a submodule: "gitdir: <path>", relative to `dir`.
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    if (!platform_file_info(scratch, dot_git, &info) || info.size > GIT_PATH_CAPACITY) return str_make("", 0);
    String text = str_make("", 0);
    if (!platform_read_file(arena, scratch, dot_git, &text)) return str_make("", 0);
    String line = str_make("", 0);
    str_next_token(&text, '\n', &line);
    line = str_trim(line);
    if (!str_starts_with(line, STR("gitdir:"))) return str_make("", 0);
    String target = str_trim(str_skip(line, 7));
    if (!target.len) return str_make("", 0);
    String joined = path_join_normalize(arena, dir, target, PATH_SEP);
    return joined.len < GIT_PATH_CAPACITY ? joined : str_make("", 0);
}

b32 git_find_repository(Arena* scratch, String start, GitRepository* out) {
    memset(out, 0, sizeof(*out));
    if (!start.len || start.len >= GIT_PATH_CAPACITY || !path_is_absolute(start)) return 0;
    String dir = start;
    while (dir.len > 1 && char_is_sep(dir.data[dir.len - 1]) && !(dir.len == 3 && dir.data[1] == ':')) --dir.len;
    for (u32 depth = 0; depth < 256 && dir.len; ++depth) {
        ArenaMark mark = arena_mark(scratch);
        String git_dir = git_dir_of(scratch, scratch, dir);
        String head = git_dir.len ? git_path(scratch, git_dir, STR("HEAD")) : git_dir;
        if (head.len && platform_file_exists(scratch, head)) {
            git_set(out->work_tree, &out->work_tree_len, sizeof(out->work_tree), dir);
            git_set(out->git_dir, &out->git_dir_len, sizeof(out->git_dir), git_dir);
            // A linked worktree keeps its refs and config in the main repository.
            String common = git_dir;
            String common_file = git_path(scratch, git_dir, STR("commondir"));
            String text = str_make("", 0);
            PlatformFileInfo info;
            memset(&info, 0, sizeof(info));
            if (common_file.len && platform_file_info(scratch, common_file, &info) && info.size < GIT_PATH_CAPACITY &&
                platform_read_file(scratch, scratch, common_file, &text)) {
                String line = str_make("", 0);
                str_next_token(&text, '\n', &line);
                line = str_trim(line);
                String joined = line.len ? path_join_normalize(scratch, git_dir, line, PATH_SEP) : line;
                if (joined.len && joined.len < GIT_PATH_CAPACITY) common = joined;
            }
            git_set(out->common_dir, &out->common_dir_len, sizeof(out->common_dir), common);
            arena_restore(mark);
            return 1;
        }
        arena_restore(mark);
        // The root ("C:\\", "/") is its own parent.
        String parent = path_directory(dir);
        if (parent.len >= dir.len) break;
        dir = parent;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// HEAD and config.

void git_parse_head(String text, GitState* out) {
    out->head_len = 0;
    out->head[0] = 0;
    out->head_commit_len = 0;
    out->head_commit[0] = 0;
    out->detached = 0;
    String line = str_make("", 0);
    str_next_token(&text, '\n', &line);
    line = str_trim(line);
    if (str_starts_with(line, STR("ref:"))) {
        String ref = str_trim(str_skip(line, 4));
        if (str_starts_with(ref, STR("refs/heads/"))) ref = str_skip(ref, 11);
        if (git_branch_name_usable(ref)) git_set(out->head, &out->head_len, sizeof(out->head), ref);
    } else if (git_is_hex(line)) {
        out->detached = 1;
        git_set(out->head_commit, &out->head_commit_len, sizeof(out->head_commit), line);
        git_set(out->head, &out->head_len, sizeof(out->head), str_prefix(line, 7));
    }
}

#define GIT_CONFIG_REMOTES 64

// A config value: the rest of the line, quotes removed, a comment dropped.
// Escapes are kept as written (names and urls rarely have them).
static String git_config_value(String text) {
    text = str_trim(text);
    b32 quoted = 0;
    u32 end = 0;
    for (u32 i = 0; i < text.len; ++i) {
        char c = text.data[i];
        if (c == '"') quoted = !quoted;
        else if (!quoted && (c == ';' || c == '#')) break;
        end = i + 1;
    }
    String value = str_trim(str_prefix(text, end));
    if (value.len >= 2 && value.data[0] == '"' && value.data[value.len - 1] == '"') {
        value = str_make(value.data + 1, value.len - 2);
    }
    return value;
}

void git_parse_config(String text, GitState* out) {
    String remotes[GIT_CONFIG_REMOTES];
    String urls[GIT_CONFIG_REMOTES];
    u32 remote_count = 0;
    String upstream_remote = str_make("", 0), upstream_merge = str_make("", 0);
    String head = str_make(out->head, out->detached ? 0 : out->head_len);
    String section = str_make("", 0), subsection = str_make("", 0);
    u32 remote = INVALID_INDEX;
    String line;
    while (str_next_token(&text, '\n', &line)) {
        line = str_trim(line);
        if (!line.len || line.data[0] == '#' || line.data[0] == ';') continue;
        if (line.data[0] == '[') {
            u32 close = str_find_last_char(line, ']');
            String inner = close != INVALID_INDEX ? str_make(line.data + 1, close - 1) : str_skip(line, 1);
            u32 quote = str_find_char(inner, '"', 0);
            subsection = str_make("", 0);
            if (quote != INVALID_INDEX) {
                section = str_trim(str_prefix(inner, quote));
                String rest = str_skip(inner, quote + 1);
                u32 end = str_find_last_char(rest, '"');
                subsection = end != INVALID_INDEX ? str_prefix(rest, end) : rest;
            } else {
                // The old [section.subsection] form.
                u32 dot = str_find_char(inner, '.', 0);
                section = str_trim(dot != INVALID_INDEX ? str_prefix(inner, dot) : inner);
                if (dot != INVALID_INDEX) subsection = str_trim(str_skip(inner, dot + 1));
            }
            remote = INVALID_INDEX;
            if (str_eq_nocase(section, STR("remote")) && subsection.len) {
                for (u32 i = 0; i < remote_count && remote == INVALID_INDEX; ++i) {
                    if (remotes[i] == subsection) remote = i;
                }
                if (remote == INVALID_INDEX && remote_count < GIT_CONFIG_REMOTES) {
                    remote = remote_count++;
                    remotes[remote] = subsection;
                    urls[remote] = str_make("", 0);
                }
            }
            continue;
        }
        u32 eq = str_find_char(line, '=', 0);
        String key = str_trim(eq != INVALID_INDEX ? str_prefix(line, eq) : line);
        String value = eq != INVALID_INDEX ? git_config_value(str_skip(line, eq + 1)) : str_make("", 0);
        if (remote != INVALID_INDEX && str_eq_nocase(key, STR("url")) && !urls[remote].len) {
            urls[remote] = value;
        } else if (str_eq_nocase(section, STR("branch")) && head.len && subsection == head) {
            if (str_eq_nocase(key, STR("remote"))) upstream_remote = value;
            else if (str_eq_nocase(key, STR("merge"))) upstream_merge = value;
        }
    }
    if (str_starts_with(upstream_merge, STR("refs/heads/"))) upstream_merge = str_skip(upstream_merge, 11);
    out->upstream_remote_len = out->upstream_branch_len = out->push_remote_len = out->remote_url_len = 0;
    out->upstream_remote[0] = out->upstream_branch[0] = out->push_remote[0] = out->remote_url[0] = 0;
    if (upstream_remote.len && upstream_merge.len && git_branch_name_usable(upstream_merge) &&
        (upstream_remote == STR(".") || git_branch_name_usable(upstream_remote))) {
        git_set(out->upstream_remote, &out->upstream_remote_len, sizeof(out->upstream_remote), upstream_remote);
        git_set(out->upstream_branch, &out->upstream_branch_len, sizeof(out->upstream_branch), upstream_merge);
    }
    u32 push = INVALID_INDEX;
    for (u32 i = 0; i < remote_count; ++i) {
        if (!git_branch_name_usable(remotes[i])) continue;
        if (push == INVALID_INDEX || remotes[i] == STR("origin")) push = i;
        if (remotes[i] == STR("origin")) break;
    }
    if (push != INVALID_INDEX) git_set(out->push_remote, &out->push_remote_len, sizeof(out->push_remote), remotes[push]);
    String url = push != INVALID_INDEX ? urls[push] : str_make("", 0);
    for (u32 i = 0; i < remote_count && out->upstream_remote_len; ++i) {
        if (remotes[i] == str_make(out->upstream_remote, out->upstream_remote_len)) url = urls[i];
    }
    git_set(out->remote_url, &out->remote_url_len, sizeof(out->remote_url), url);
    out->github = git_url_is_github(url);
}

b32 git_url_is_github(String url) {
    url = str_trim(url);
    String host;
    u32 scheme = str_find(url, STR("://"), 0);
    if (scheme != INVALID_INDEX) {
        String rest = str_skip(url, scheme + 3);
        u32 slash = str_find_char(rest, '/', 0);
        String authority = slash != INVALID_INDEX ? str_prefix(rest, slash) : rest;
        u32 at = str_find_last_char(authority, '@');
        if (at != INVALID_INDEX) authority = str_skip(authority, at + 1);
        u32 colon = str_find_char(authority, ':', 0);
        host = colon != INVALID_INDEX ? str_prefix(authority, colon) : authority;
    } else {
        // scp-like: [user@]host:path
        u32 colon = str_find_char(url, ':', 0);
        if (colon == INVALID_INDEX || colon < 2) return 0;
        String authority = str_prefix(url, colon);
        if (str_contains_char(authority, '/') || str_contains_char(authority, '\\')) return 0;
        u32 at = str_find_last_char(authority, '@');
        host = at != INVALID_INDEX ? str_skip(authority, at + 1) : authority;
    }
    return str_eq_nocase(host, STR("github.com")) || str_eq_nocase(host, STR("www.github.com")) ||
           str_eq_nocase(host, STR("ssh.github.com"));
}

// ---------------------------------------------------------------------------
// Refs.

struct GitRef {
    String name;     // "refs/heads/main", "refs/remotes/origin/main"
    String oid;
    u32    order;    // 0: loose (wins), 1: packed
};

struct GitRefList {
    GitRef* refs;
    u32     count;
    u32     dropped;
};

static void git_add_ref(Arena* arena, GitRefList* list, String name, String oid, u32 order) {
    if (!git_is_hex(oid)) return;
    if (!str_starts_with(name, STR("refs/heads/")) && !str_starts_with(name, STR("refs/remotes/"))) return;
    if (list->count >= GIT_MAX_REFS) {
        ++list->dropped;
        return;
    }
    String name_copy = str_copy(arena, name);
    String oid_copy = str_copy(arena, oid);
    if (name_copy.len != name.len || oid_copy.len != oid.len) {
        ++list->dropped;
        return;
    }
    GitRef* ref = &list->refs[list->count++];
    ref->name = name_copy;
    ref->oid = oid_copy;
    ref->order = order;
}

static void git_packed_line(Arena* arena, GitRefList* list, String line) {
    line = str_trim(line);
    if (!line.len || line.data[0] == '#' || line.data[0] == '^') return;
    u32 space = str_find_char(line, ' ', 0);
    if (space == INVALID_INDEX) return;
    git_add_ref(arena, list, str_trim(str_skip(line, space + 1)), str_prefix(line, space), 1);
}

#define GIT_PACKED_CHUNK KB(64)

// packed-refs, a chunk at a time: a repository with a million tags reads in
// constant memory (only branches are kept).
static void git_read_packed(Arena* arena, Arena* scratch, String common, GitRefList* list) {
    // The buffer stays in `arena` (the refs follow it) until the caller
    // restores it.
    char* buffer = (char*)arena_push(arena, GIT_PACKED_CHUNK, 16);
    ArenaMark mark = arena_mark(scratch);
    String path = git_path(scratch, common, STR("packed-refs"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    if (!path.len || !buffer || !platform_file_open_read(scratch, path, &file, &info)) {
        arena_restore(mark);
        return;
    }
    u64 remaining = info.size;
    u32 held = 0;      // bytes of an unfinished line at the start of the buffer
    b32 skipping = 0;  // inside a line longer than the buffer
    while (remaining) {
        u32 want = (u32)MIN(remaining, (u64)(GIT_PACKED_CHUNK - held));
        if (!platform_file_read(&file, buffer + held, want)) break;
        remaining -= want;
        u32 end = held + want;
        u32 start = 0;
        for (u32 i = 0; i < end; ++i) {
            if (buffer[i] != '\n') continue;
            if (!skipping) git_packed_line(arena, list, str_make(buffer + start, i - start));
            skipping = 0;
            start = i + 1;
        }
        held = end - start;
        if (held == GIT_PACKED_CHUNK) {
            skipping = 1;
            held = 0;
        } else if (held) {
            memmove(buffer, buffer + start, held);
        }
    }
    if (held && !skipping && !remaining) git_packed_line(arena, list, str_make(buffer, held));
    platform_file_close(&file);
    arena_restore(mark);
}

#define GIT_LOOSE_DIRS 4096
#define GIT_LOOSE_ENTRIES 16384

struct GitListing {
    Arena*  arena;
    String  dir;          // relative, "refs/heads/feature"
    String* names;        // relative entries found
    u8*     is_dir;
    u32     count;
    u32     dropped;
};

static void git_list_visit(void* user, String name, b32 is_directory) {
    GitListing* l = (GitListing*)user;
    if (!name.len || name.data[0] == '.') return;
    if (l->count >= GIT_LOOSE_ENTRIES) {
        ++l->dropped;
        return;
    }
    String rel = str_concat3(l->arena, l->dir, STR("/"), name);
    if (!rel.len) {
        ++l->dropped;
        return;
    }
    l->names[l->count] = rel;
    l->is_dir[l->count] = (u8)(is_directory != 0);
    ++l->count;
}

// The loose refs under refs/heads and refs/remotes, one file each.
static void git_read_loose(Arena* arena, Arena* scratch, String common, GitRefList* list) {
    String* dirs = ARENA_PUSH_ARRAY(arena, String, GIT_LOOSE_DIRS);
    GitListing listing;
    memset(&listing, 0, sizeof(listing));
    listing.arena = arena;
    listing.names = ARENA_PUSH_ARRAY(arena, String, GIT_LOOSE_ENTRIES);
    listing.is_dir = ARENA_PUSH_ARRAY(arena, u8, GIT_LOOSE_ENTRIES);
    if (!dirs || !listing.names || !listing.is_dir) {
        ++list->dropped;
        return;
    }
    u32 dir_count = 0, next = 0;
    dirs[dir_count++] = STR("refs/heads");
    dirs[dir_count++] = STR("refs/remotes");
    while (next < dir_count) {
        listing.dir = dirs[next++];
        listing.count = 0;
        ArenaMark mark = arena_mark(scratch);
        String path = git_path(scratch, common, listing.dir);
        if (path.len) platform_list_directory(scratch, path, git_list_visit, &listing);
        arena_restore(mark);
        for (u32 i = 0; i < listing.count; ++i) {
            String rel = listing.names[i];
            if (listing.is_dir[i]) {
                if (dir_count < GIT_LOOSE_DIRS) dirs[dir_count++] = rel;
                else ++list->dropped;
                continue;
            }
            ArenaMark file_mark = arena_mark(scratch);
            String file = git_path(scratch, common, rel);
            PlatformFileInfo info;
            memset(&info, 0, sizeof(info));
            String text = str_make("", 0);
            // A ref file holds one object name; anything larger is not one.
            if (file.len && platform_file_info(scratch, file, &info) && info.size <= 256 &&
                platform_read_file(scratch, scratch, file, &text)) {
                String line = str_make("", 0);
                str_next_token(&text, '\n', &line);
                git_add_ref(arena, list, rel, str_trim(line), 0);
            }
            arena_restore(file_mark);
        }
    }
    list->dropped += listing.dropped;
}

static b32 git_ref_remote(const GitRef* r) {
    return str_starts_with(r->name, STR("refs/remotes/"));
}

static int git_ref_compare(const void* a, const void* b) {
    const GitRef* x = (const GitRef*)a;
    const GitRef* y = (const GitRef*)b;
    b32 xr = git_ref_remote(x), yr = git_ref_remote(y);
    if (xr != yr) return xr ? 1 : -1;
    s32 c = str_cmp_nocase(x->name, y->name);
    if (c) return c;
    u32 n = MIN(x->name.len, y->name.len);
    int raw = n ? memcmp(x->name.data, y->name.data, n) : 0;
    if (raw) return raw;
    if (x->name.len != y->name.len) return x->name.len < y->name.len ? -1 : 1;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    return 0;
}

b32 git_read_state(Arena* arena, Arena* scratch, const GitRepository* repo, GitState* out) {
    if (out != 0 && &out->repo != repo) out->repo = *repo;
    out->found = 0;
    out->upstream_commit_len = 0;
    out->upstream_commit[0] = 0;
    out->branch_count = 0;
    out->names_used = 0;
    out->dropped = 0;
    out->status_known = 0;
    out->ahead = out->behind = out->changes = 0;
    String git_dir = str_make(out->repo.git_dir, out->repo.git_dir_len);
    String common = str_make(out->repo.common_dir, out->repo.common_dir_len);
    if (!git_dir.len || !common.len) return 0;

    ArenaMark arena_start = arena_mark(arena);
    ArenaMark scratch_start = arena_mark(scratch);
    String head_path = git_path(scratch, git_dir, STR("HEAD"));
    String text = str_make("", 0);
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    b32 ok = head_path.len && platform_file_info(scratch, head_path, &info) && info.size <= GIT_PATH_CAPACITY &&
             platform_read_file(scratch, scratch, head_path, &text);
    if (!ok) {
        arena_restore(scratch_start);
        return 0;
    }
    out->found = 1;
    git_parse_head(text, out);
    arena_restore(scratch_start);

    String config_path = git_path(scratch, common, STR("config"));
    // A config larger than this is not one Git wrote; the branches still show.
    if (config_path.len && platform_file_info(scratch, config_path, &info) && info.size <= MB(1) &&
        platform_read_file(scratch, scratch, config_path, &text)) {
        git_parse_config(text, out);
    } else {
        git_parse_config(str_make("", 0), out);
    }
    arena_restore(scratch_start);

    GitRefList list;
    memset(&list, 0, sizeof(list));
    list.refs = ARENA_PUSH_ARRAY_NOZERO(arena, GitRef, GIT_MAX_REFS);
    if (!list.refs) {
        ++out->dropped;
        arena_restore(arena_start);
        return 1;
    }
    git_read_packed(arena, scratch, common, &list);
    git_read_loose(arena, scratch, common, &list);
    qsort(list.refs, list.count, sizeof(GitRef), git_ref_compare);

    String head = str_make(out->head, out->head_len);
    // "<remote>/<branch>" of the upstream, as remote branches are named.
    char upstream_name[2 * GIT_NAME_CAPACITY + 2];
    int upstream_len = out->upstream_remote_len ? snprintf(upstream_name, sizeof(upstream_name), "%s/%s",
                                                           out->upstream_remote, out->upstream_branch)
                                                : 0;
    String upstream = str_make(upstream_name, (u32)MAX(upstream_len, 0));
    String last = str_make("", 0);
    out->dropped += list.dropped;
    for (u32 i = 0; i < list.count; ++i) {
        GitRef* r = &list.refs[i];
        if (r->name == last) continue;   // a packed ref a loose one replaced
        last = r->name;
        b32 remote = git_ref_remote(r);
        String name = str_skip(r->name, remote ? 13 : 11);
        if (remote && (str_find_char(name, '/', 0) == INVALID_INDEX || str_ends_with_nocase(name, STR("/HEAD")))) {
            continue;
        }
        if (!git_branch_name_usable(name)) continue;
        b32 current = !remote && !out->detached && name == head;
        if (current) git_set(out->head_commit, &out->head_commit_len, sizeof(out->head_commit), r->oid);
        if (remote && upstream.len > 1 && name == upstream) {
            git_set(out->upstream_commit, &out->upstream_commit_len, sizeof(out->upstream_commit), r->oid);
        }
        if (out->branch_count >= GIT_MAX_BRANCHES || out->names_used + name.len > sizeof(out->names)) {
            ++out->dropped;
            continue;
        }
        u32 b = out->branch_count++;
        out->branch_start[b] = out->names_used;
        out->branch_len[b] = (u16)name.len;
        out->branch_flags[b] = (u8)((remote ? GIT_BRANCH_REMOTE : 0) | (current ? GIT_BRANCH_CURRENT : 0));
        memcpy(out->names + out->names_used, name.data, name.len);
        out->names_used += name.len;
    }
    arena_restore(arena_start);
    arena_restore(scratch_start);
    return 1;
}

// ---------------------------------------------------------------------------
// Git's output.

void git_status_begin(GitState* out) {
    out->status_known = 1;
    out->ahead = out->behind = out->changes = 0;
}

static u32 git_parse_count(String s) {
    u32 value = 0;
    for (u32 i = 0; i < s.len && s.data[i] >= '0' && s.data[i] <= '9'; ++i) {
        value = value > 100000000u ? value : value * 10 + (u32)(s.data[i] - '0');
    }
    return value;
}

void git_status_line(String line, GitState* out) {
    line = str_trim(line);
    if (!line.len) return;
    if (line.data[0] == '#') {
        if (!str_starts_with(line, STR("# branch.ab "))) return;
        String rest = str_skip(line, 12);
        String token;
        while (str_next_token(&rest, ' ', &token)) {
            if (token.len > 1 && token.data[0] == '+') out->ahead = git_parse_count(str_skip(token, 1));
            if (token.len > 1 && token.data[0] == '-') out->behind = git_parse_count(str_skip(token, 1));
        }
        return;
    }
    if (out->changes < 0xFFFFFFFFu) ++out->changes;
}

static b32 git_account_usable(String name) {
    if (name.len == 0 || name.len > 39) return 0;
    for (u32 i = 0; i < name.len; ++i) {
        char c = name.data[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return 0;
    }
    return name.data[0] != '-';
}

static void git_account_line(String line, char (*accounts)[GIT_NAME_CAPACITY], u32* count, u32 capacity) {
    line = str_trim(line);
    if (!git_account_usable(line) || *count >= capacity) return;
    for (u32 i = 0; i < *count; ++i) {
        if (str_cstr(accounts[i]) == line) return;
    }
    memcpy(accounts[*count], line.data, line.len);
    accounts[*count][line.len] = 0;
    ++*count;
}

u32 git_parse_accounts(String output, char (*accounts)[GIT_NAME_CAPACITY], u32 capacity) {
    u32 count = 0;
    String line;
    while (str_next_token(&output, '\n', &line)) git_account_line(line, accounts, &count, capacity);
    return count;
}

b32 git_branch_name_usable(String name) {
    if (name.len == 0 || name.len >= GIT_NAME_CAPACITY) return 0;
    if (name.data[0] == '-' || name.data[0] == '/' || name.data[name.len - 1] == '/' || name.data[name.len - 1] == '.') {
        return 0;
    }
    if (name == STR("@") || name == STR("HEAD")) return 0;
    for (u32 i = 0; i < name.len; ++i) {
        u8 c = (u8)name.data[i];
        if (c < 0x20 || c == 0x7F || c == ' ' || c == '~' || c == '^' || c == ':' || c == '?' || c == '*' ||
            c == '[' || c == '\\' || c == '"') {
            return 0;
        }
        if (c == '.' && i + 1 < name.len && name.data[i + 1] == '.') return 0;
        if (c == '@' && i + 1 < name.len && name.data[i + 1] == '{') return 0;
        if (c == '/' && i + 1 < name.len && name.data[i + 1] == '/') return 0;
        // No component starts with '.' or ends with ".lock".
        if ((i == 0 || name.data[i - 1] == '/') && c == '.') return 0;
        if (c == '/' || i + 1 == name.len) {
            u32 end = c == '/' ? i : i + 1;
            if (end >= 5 && memcmp(name.data + end - 5, ".lock", 5) == 0) return 0;
        }
    }
    return 1;
}

static u32 git_find_branch_flags(const GitState* s, String name, u32 mask, u32 flags) {
    for (u32 i = 0; i < s->branch_count; ++i) {
        if ((s->branch_flags[i] & mask) == flags && git_branch_name(s, i) == name) return i;
    }
    return INVALID_INDEX;
}

u32 git_find_branch(const GitState* s, String name) {
    return git_find_branch_flags(s, name, 0, 0);
}

// ---------------------------------------------------------------------------
// Compare with Remote.

// Packs a file's path; 0 when it does not fit.
static b32 git_diff_pack(GitDiffList* d, String path, u32* start) {
    if (!path.len || path.len > 0xFFFF || d->paths_used + path.len > sizeof(d->paths)) return 0;
    memcpy(d->paths + d->paths_used, path.data, path.len);
    *start = d->paths_used;
    d->paths_used += path.len;
    return 1;
}

static b32 git_diff_set_path(GitDiffList* d, u32 file, String path) {
    // Git ends a "---"/"+++" path that has a space with a tab.
    if (path.len && path.data[path.len - 1] == '\t') --path.len;
    if (path.len >= 2 && path.data[0] == '"' && path.data[path.len - 1] == '"') path = str_make(path.data + 1, path.len - 2);
    if (str_starts_with(path, STR("a/")) || str_starts_with(path, STR("b/"))) path = str_skip(path, 2);
    u32 start = 0;
    if (!git_diff_pack(d, path, &start)) return 0;
    d->path_start[file] = start;
    d->path_len[file] = (u16)path.len;
    return 1;
}

static void git_diff_close(GitDiffList* d, u32 file, u32 end) {
    if (file == INVALID_INDEX) return;
    d->text_len[file] = end - d->text_start[file];
    d->total_adds += d->adds[file];
    d->total_dels += d->dels[file];
}

void git_diff_parse(String text, b32 truncated, GitDiffList* out) {
    out->file_count = 0;
    out->dropped = 0;
    out->truncated = truncated;
    out->total_adds = out->total_dels = 0;
    out->paths_used = 0;
    u32 file = INVALID_INDEX;
    b32 in_hunk = 0;
    u32 i = 0;
    while (i < text.len) {
        u32 end = i;
        while (end < text.len && text.data[end] != '\n') ++end;
        String line = str_make(text.data + i, end - i);
        if (line.len && line.data[line.len - 1] == '\r') --line.len;
        if (str_starts_with(line, STR("diff --git "))) {
            git_diff_close(out, file, i);
            file = INVALID_INDEX;
            in_hunk = 0;
            // "diff --git a/<path> b/<path>": the new path follows the last " b/".
            String rest = str_skip(line, 11);
            u32 b = str_find(rest, STR(" b/"), 0);
            u32 quoted = str_find(rest, STR(" \"b/"), 0);
            for (u32 next = b; next != INVALID_INDEX; next = str_find(rest, STR(" b/"), next + 1)) b = next;
            String path = quoted != INVALID_INDEX ? str_skip(rest, quoted + 1) : b != INVALID_INDEX ? str_skip(rest, b + 1) : rest;
            if (out->file_count < GIT_DIFF_MAX_FILES) {
                u32 f = out->file_count;
                out->text_start[f] = i;
                out->text_len[f] = 0;
                out->adds[f] = out->dels[f] = 0;
                out->flags[f] = 0;
                out->orig_start[f] = 0;
                out->orig_len[f] = 0;
                if (git_diff_set_path(out, f, path)) {
                    file = f;
                    ++out->file_count;
                }
            }
            if (file == INVALID_INDEX) ++out->dropped;
        } else if (file != INVALID_INDEX) {
            if (str_starts_with(line, STR("@@"))) {
                in_hunk = 1;
            } else if (in_hunk) {
                if (line.len && line.data[0] == '+' && out->adds[file] < 0xFFFFFFFFu) ++out->adds[file];
                if (line.len && line.data[0] == '-' && out->dels[file] < 0xFFFFFFFFu) ++out->dels[file];
            } else if (str_starts_with(line, STR("new file mode"))) {
                out->flags[file] |= GIT_DIFF_ADDED;
            } else if (str_starts_with(line, STR("deleted file mode"))) {
                out->flags[file] |= GIT_DIFF_DELETED;
            } else if (str_starts_with(line, STR("rename to "))) {
                out->flags[file] |= GIT_DIFF_RENAMED;
                git_diff_set_path(out, file, str_skip(line, 10));
            } else if (str_starts_with(line, STR("Binary files "))) {
                out->flags[file] |= GIT_DIFF_BINARY;
            } else if (str_starts_with(line, STR("+++ ")) && str_skip(line, 4) != STR("/dev/null")) {
                // Exact, where the header can be ambiguous (a path with " b/" in it).
                git_diff_set_path(out, file, str_skip(line, 4));
            }
        }
        i = end < text.len ? end + 1 : end;
    }
    git_diff_close(out, file, text.len);
    if (truncated && file != INVALID_INDEX) out->flags[file] |= GIT_DIFF_CUT;
}

// ---------------------------------------------------------------------------
// Git Changes.

// One entry of `git status --porcelain=v1 -z` output: "XY <path>\0", and a
// rename's or copy's old path in a second field.
struct GitStatusEntry {
    char   x;      // the index's status
    char   y;      // the working tree's
    String path;
    String orig;
};

// The next entry from *at; 0 at the end. An entry without its terminating
// NUL (output cut short) and garbage are skipped.
static b32 git_status_next(String text, u32* at, GitStatusEntry* e) {
    while (*at < text.len) {
        u32 start = *at;
        u32 end = start;
        while (end < text.len && text.data[end] != 0) ++end;
        if (end == text.len) {
            *at = end;
            return 0;
        }
        *at = end + 1;
        String field = str_make(text.data + start, end - start);
        if (field.len < 4 || field.data[2] != ' ') continue;
        e->x = field.data[0];
        e->y = field.data[1];
        e->path = str_skip(field, 3);
        e->orig = str_make("", 0);
        if (e->x == 'R' || e->x == 'C' || e->y == 'R' || e->y == 'C') {
            u32 orig_end = *at;
            while (orig_end < text.len && text.data[orig_end] != 0) ++orig_end;
            if (orig_end == text.len) {
                *at = orig_end;
                return 0;
            }
            e->orig = str_make(text.data + *at, orig_end - *at);
            *at = orig_end + 1;
        }
        if (e->x == '!') continue;   // ignored files are not asked for
        return 1;
    }
    return 0;
}

static u16 git_status_flags(const GitStatusEntry* e) {
    char x = e->x, y = e->y;
    if (x == '?') return GIT_DIFF_UNTRACKED | GIT_DIFF_UNSTAGED | GIT_DIFF_ADDED;
    if (x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D')) {
        return GIT_DIFF_CONFLICT | GIT_DIFF_UNSTAGED;
    }
    u16 flags = 0;
    if (x != ' ') flags |= GIT_DIFF_STAGED;
    if (y != ' ') flags |= GIT_DIFF_UNSTAGED;
    if (x == 'A') flags |= GIT_DIFF_ADDED;
    if (x == 'D' || y == 'D') flags |= GIT_DIFF_DELETED;
    if (x == 'R' || y == 'R') flags |= GIT_DIFF_RENAMED;
    return flags;
}

void git_status_untracked(String status, void (*visit)(void* user, String path), void* user) {
    u32 at = 0;
    GitStatusEntry e;
    while (git_status_next(status, &at, &e)) {
        if (e.x == '?') visit(user, e.path);
    }
}

void git_changes_make(Arena* arena, String status, b32 status_truncated, String diff, b32 diff_truncated,
                      GitDiffList* out) {
    git_diff_parse(diff, diff_truncated, out);
    out->truncated = out->truncated || status_truncated;
    u32 listed = out->file_count;
    ArenaMark mark = arena_mark(arena);
    StrMap map;
    b32 mapped = strmap_init(&map, arena, listed + 1);
    for (u32 i = 0; mapped && i < listed; ++i) strmap_insert(&map, git_diff_path(out, i), i);
    u32 at = 0;
    GitStatusEntry e;
    while (git_status_next(status, &at, &e)) {
        // The table ignores case; a path is the same file only when it matches exactly.
        // A miss is the answer; only a case-mismatched hit (or no table) scans.
        u32 file = mapped ? strmap_get(&map, e.path) : INVALID_INDEX;
        b32 scan = !mapped;
        if (file != INVALID_INDEX && git_diff_path(out, file) != e.path) {
            file = INVALID_INDEX;
            scan = 1;
        }
        for (u32 i = 0; scan && file == INVALID_INDEX && i < listed; ++i) {
            if (git_diff_path(out, i) == e.path) file = i;
        }
        u16 flags = git_status_flags(&e);
        if (file == INVALID_INDEX) {
            // Not in the diff: listed after its files, with no text.
            u32 f = out->file_count;
            if (f >= GIT_DIFF_MAX_FILES || e.path.len > 0xFFFF || !git_diff_pack(out, e.path, &out->path_start[f])) {
                ++out->dropped;
                continue;
            }
            out->path_len[f] = (u16)e.path.len;
            out->text_start[f] = 0;
            out->text_len[f] = 0;
            out->adds[f] = out->dels[f] = 0;
            out->flags[f] = 0;
            out->orig_start[f] = 0;
            out->orig_len[f] = 0;
            ++out->file_count;
            file = f;
        }
        out->flags[file] = (u16)((out->flags[file] & (GIT_DIFF_BINARY | GIT_DIFF_CUT)) | flags);
        if (e.orig.len && e.orig.len <= 0xFFFF && git_diff_pack(out, e.orig, &out->orig_start[file])) {
            out->orig_len[file] = (u16)e.orig.len;
        }
    }
    arena_restore(mark);
}

// Appends `text` at *at when it fits (git_untracked_diff measured first).
static void git_put(char* out, u32* at, String text) {
    memcpy(out + *at, text.data, text.len);
    *at += text.len;
}

u32 git_untracked_diff(String path, String text, b32 readable, char* out, u32 capacity) {
    if (!path.len) return 0;
    if (!readable) text = str_make("", 0);
    u32 lines = 0;
    for (u32 i = 0; i < text.len; ++i) lines += text.data[i] == '\n';
    b32 newline_at_end = !text.len || text.data[text.len - 1] == '\n';
    if (!newline_at_end) ++lines;
    char hunk[48];
    int hunk_len = lines == 1 ? snprintf(hunk, sizeof(hunk), "@@ -0,0 +1 @@\n")
                              : snprintf(hunk, sizeof(hunk), "@@ -0,0 +1,%u @@\n", lines);
    if (hunk_len <= 0) return 0;
    static const String no_newline = STR("\n\\ No newline at end of file\n");
    // "diff --git a/<path> b/<path>\nnew file mode 100644\n", then the
    // binary line, or "--- /dev/null\n+++ b/<path>\n" and the hunk.
    u64 need = 13 + 3 + 22 + 2 * (u64)path.len;
    if (!readable) need += 29 + (u64)path.len + 8;
    else need += 20 + (u64)path.len + 1;
    if (readable && lines) need += (u64)hunk_len + lines + text.len + (newline_at_end ? 0 : no_newline.len);
    if (need > capacity) return 0;
    u32 at = 0;
    git_put(out, &at, STR("diff --git a/"));
    git_put(out, &at, path);
    git_put(out, &at, STR(" b/"));
    git_put(out, &at, path);
    git_put(out, &at, STR("\nnew file mode 100644\n"));
    if (!readable) {
        git_put(out, &at, STR("Binary files /dev/null and b/"));
        git_put(out, &at, path);
        git_put(out, &at, STR(" differ\n"));
        return at;
    }
    git_put(out, &at, STR("--- /dev/null\n+++ b/"));
    git_put(out, &at, path);
    git_put(out, &at, STR("\n"));
    if (!lines) return at;
    git_put(out, &at, str_make(hunk, (u32)hunk_len));
    u32 i = 0;
    while (i < text.len) {
        u32 end = i;
        while (end < text.len && text.data[end] != '\n') ++end;
        out[at++] = '+';
        git_put(out, &at, str_make(text.data + i, end - i));
        if (end < text.len) out[at++] = '\n';
        i = end + 1;
    }
    if (!newline_at_end) git_put(out, &at, no_newline);
    return at;
}

// Writes "<kind> <path>" after `at`, a line break before it when not first.
static b32 git_change_line(char* out, u32* at, u32 capacity, char kind, String path) {
    u32 need = (*at ? 1u : 0u) + 2 + path.len;
    if (!path.len || (u64)*at + need >= capacity) return 0;
    if (*at) out[(*at)++] = '\n';
    out[(*at)++] = kind;
    out[(*at)++] = ' ';
    memcpy(out + *at, path.data, path.len);
    *at += path.len;
    return 1;
}

u32 git_change_arg(const GitDiffList* d, u32 i, char* out, u32 capacity) {
    if (i >= d->file_count || !capacity) return 0;
    char kind = (d->flags[i] & GIT_DIFF_UNTRACKED) ? 'U' : 'T';
    u32 at = 0;
    if (!git_change_line(out, &at, capacity, kind, git_diff_path(d, i))) return 0;
    if (d->orig_len[i] && !git_change_line(out, &at, capacity, kind, git_diff_orig_path(d, i))) return 0;
    out[at] = 0;
    return at;
}

b32 git_changes_any_staged(const GitDiffList* d) {
    for (u32 i = 0; i < d->file_count; ++i) {
        if (d->flags[i] & GIT_DIFF_STAGED) return 1;
    }
    return 0;
}

#define GIT_CHANGE_MAX_PATHS 4

// Splits a git_change_arg argument into its tracked and untracked paths.
// Returns 0 when it is not one: empty lines, an unknown kind, a path with
// control characters, or more than GIT_CHANGE_MAX_PATHS paths.
static b32 git_change_paths(String arg, String* tracked, u32* tracked_count, String* untracked, u32* untracked_count) {
    *tracked_count = *untracked_count = 0;
    u32 i = 0;
    while (i < arg.len) {
        u32 end = i;
        while (end < arg.len && arg.data[end] != '\n') ++end;
        String line = str_make(arg.data + i, end - i);
        i = end + 1;
        if (line.len < 3 || line.data[1] != ' ' || (line.data[0] != 'T' && line.data[0] != 'U')) return 0;
        String path = str_skip(line, 2);
        for (u32 k = 0; k < path.len; ++k) {
            u8 c = (u8)path.data[k];
            if (c < 0x20 || c == 0x7f) return 0;
        }
        if (*tracked_count + *untracked_count >= GIT_CHANGE_MAX_PATHS) return 0;
        if (line.data[0] == 'T') tracked[(*tracked_count)++] = path;
        else untracked[(*untracked_count)++] = path;
    }
    return 1;
}

u32 git_diff_base(const GitState* s) {
    if (!s->found) return INVALID_INDEX;
    char name[2 * GIT_NAME_CAPACITY + 2];
    int n;
    if (s->upstream_remote_len && s->upstream_branch_len && str_make(s->upstream_remote, s->upstream_remote_len) != STR(".")) {
        n = snprintf(name, sizeof(name), "%s/%s", s->upstream_remote, s->upstream_branch);
        u32 b = n > 0 ? git_find_branch_flags(s, str_make(name, (u32)n), GIT_BRANCH_REMOTE, GIT_BRANCH_REMOTE) : INVALID_INDEX;
        if (b != INVALID_INDEX) return b;
    }
    if (!s->detached && s->head_len && s->push_remote_len) {
        n = snprintf(name, sizeof(name), "%s/%s", s->push_remote, s->head);
        u32 b = n > 0 ? git_find_branch_flags(s, str_make(name, (u32)n), GIT_BRANCH_REMOTE, GIT_BRANCH_REMOTE) : INVALID_INDEX;
        if (b != INVALID_INDEX) return b;
    }
    return INVALID_INDEX;
}

// ---------------------------------------------------------------------------
// Commands.

const char* git_op_progress(u32 op) {
    switch (op) {
    case GIT_OP_REFRESH:
    case GIT_OP_STATUS: return "Reading the repository";
    case GIT_OP_FETCH: return "Fetching";
    case GIT_OP_PULL: return "Pulling";
    case GIT_OP_PUSH: return "Pushing";
    case GIT_OP_SYNC: return "Syncing";
    case GIT_OP_SWITCH: return "Switching branches";
    case GIT_OP_SIGN_IN: return "Signing in to GitHub";
    case GIT_OP_SIGN_OUT: return "Signing out of GitHub";
    case GIT_OP_DIFF: return "Comparing with the remote branch";
    case GIT_OP_CLONE: return "Cloning";
    case GIT_OP_CHANGES: return "Listing the changes";
    case GIT_OP_STAGE: return "Staging";
    case GIT_OP_UNSTAGE: return "Unstaging";
    case GIT_OP_UNDO: return "Undoing changes";
    case GIT_OP_COMMIT:
    case GIT_OP_COMMIT_ALL: return "Committing";
    case GIT_OP_PUBLISH: return "Creating the GitHub repository";
    default: return "";
    }
}

// For a remote branch "<remote>/<name>": <name>.
static String git_local_name(String remote_branch) {
    u32 slash = str_find_char(remote_branch, '/', 0);
    return slash != INVALID_INDEX ? str_skip(remote_branch, slash + 1) : remote_branch;
}

const char* git_op_check(u32 op, const GitState* s, String arg) {
    if (op == GIT_OP_NONE || op >= GIT_OP_COUNT) return "Unknown Git command.";
    if (op == GIT_OP_SIGN_IN) return 0;
    if (op == GIT_OP_SIGN_OUT) return git_account_usable(arg) ? 0 : "There is no GitHub account to sign out of.";
    if (op == GIT_OP_REFRESH || op == GIT_OP_STATUS) return 0;
    if (op == GIT_OP_CLONE) {
        char url[GIT_URL_CAPACITY];
        return git_clone_url(arg, url, sizeof(url)) ? 0 : "That is not the URL of a repository.";
    }
    if (op == GIT_OP_PUBLISH) {
        // Without a repository one is made; one that has commits pushes its branch.
        GitPublish p;
        if (!git_publish_parse(arg, &p)) return "The repository's name or description cannot be sent to GitHub.";
        if (!s->found) return 0;
        if (str_make(s->push_remote, s->push_remote_len) == STR("origin")) {
            return "The repository already has a remote named origin: Git > Push publishes the branch to it.";
        }
        if (s->detached) return "No branch is checked out (HEAD is detached).";
        return 0;
    }
    if (!s->found) return "The solution is not in a Git repository.";
    b32 upstream = s->upstream_remote_len && s->upstream_branch_len;
    switch (op) {
    case GIT_OP_FETCH:
        return s->push_remote_len || upstream ? 0 : "The repository has no remote to fetch from.";
    case GIT_OP_PULL:
        if (s->detached || !s->head_len) return "No branch is checked out (HEAD is detached).";
        return upstream ? 0 : "The current branch has no upstream branch to pull from yet; push it first.";
    case GIT_OP_PUSH:
    case GIT_OP_SYNC:
        if (s->detached || !s->head_len) return "No branch is checked out (HEAD is detached).";
        return upstream || s->push_remote_len ? 0 : "The repository has no remote to push to.";
    case GIT_OP_DIFF:
        return git_diff_base(s) != INVALID_INDEX ? 0
                                                 : "The current branch has no remote branch to compare with yet: push "
                                                   "it, or fetch.";
    case GIT_OP_CHANGES: return 0;
    case GIT_OP_STAGE:
    case GIT_OP_UNSTAGE:
    case GIT_OP_UNDO: {
        String tracked[GIT_CHANGE_MAX_PATHS], untracked[GIT_CHANGE_MAX_PATHS];
        u32 tracked_count = 0, untracked_count = 0;
        if (op == GIT_OP_UNDO && !arg.len) return "Choose the file whose changes to undo.";
        if (!git_change_paths(arg, tracked, &tracked_count, untracked, &untracked_count)) {
            return "That file cannot be passed to Git.";
        }
        if (op == GIT_OP_UNDO && tracked_count && !s->head_commit_len) {
            return "The branch has no commit yet, so there is nothing to undo the changes to.";
        }
        return 0;
    }
    case GIT_OP_COMMIT:
    case GIT_OP_COMMIT_ALL:
        if (!str_trim(arg).len) return "Enter a commit message.";
        if (arg.len >= GIT_COMMIT_MESSAGE_CAPACITY) return "The commit message is too long.";
        for (u32 i = 0; i < arg.len; ++i) {
            if (arg.data[i] == 0) return "The commit message cannot be passed to Git.";
        }
        return 0;
    case GIT_OP_SWITCH: {
        u32 b = git_branch_name_usable(arg) ? git_find_branch(s, arg) : INVALID_INDEX;
        if (b == INVALID_INDEX) return "That branch is not in the repository any more.";
        b32 remote = (s->branch_flags[b] & GIT_BRANCH_REMOTE) != 0;
        String local = remote ? git_local_name(arg) : arg;
        if (!git_branch_name_usable(local)) return "That branch cannot be checked out.";
        if (!s->detached && local == str_make(s->head, s->head_len)) return "That branch is already checked out.";
        return 0;
    }
    default: return 0;
    }
}

u32 git_op_arguments(u32 op, u32 step, const GitState* s, String arg, String* args, u32 capacity) {
    if (capacity < GIT_MAX_ARGUMENTS || git_op_check(op, s, arg)) return 0;
    b32 upstream = s->upstream_remote_len && s->upstream_branch_len;
    u32 n = 0;
    // Sync is a pull (when there is an upstream) and a push.
    if (op == GIT_OP_SYNC) {
        if (upstream && step == 0) op = GIT_OP_PULL;
        else if (step == (upstream ? 1u : 0u)) op = GIT_OP_PUSH;
        else return 0;
        step = 0;
    }
    // Git Changes' ops, some in steps.
    String tracked[GIT_CHANGE_MAX_PATHS], untracked[GIT_CHANGE_MAX_PATHS];
    u32 tracked_count = 0, untracked_count = 0;
    switch (op) {
    case GIT_OP_CHANGES:
        if (step == 0) {
            args[n++] = STR("--no-optional-locks");
            args[n++] = STR("-c");
            args[n++] = STR("core.quotepath=false");
            args[n++] = STR("status");
            args[n++] = STR("--porcelain=v1");
            args[n++] = STR("-z");
            args[n++] = STR("--untracked-files=all");
        } else if (step == 1 && s->head_commit_len) {
            args[n++] = STR("-c");
            args[n++] = STR("core.quotepath=false");
            args[n++] = STR("-c");
            args[n++] = STR("core.safecrlf=false");
            args[n++] = STR("diff");
            args[n++] = STR("--no-color");
            args[n++] = STR("--no-ext-diff");
            args[n++] = STR("--no-textconv");
            args[n++] = STR("-M");
            args[n++] = STR("HEAD");
            args[n++] = STR("--");
        }
        return n;
    case GIT_OP_STAGE:
    case GIT_OP_UNSTAGE:
    case GIT_OP_UNDO: {
        git_change_paths(arg, tracked, &tracked_count, untracked, &untracked_count);
        args[n++] = STR("--literal-pathspecs");
        if (op == GIT_OP_STAGE || op == GIT_OP_UNSTAGE) {
            if (step != 0) return 0;
            if (op == GIT_OP_STAGE) {
                args[n++] = STR("add");
                args[n++] = STR("--all");
            } else {
                args[n++] = STR("reset");
                args[n++] = STR("-q");
            }
            args[n++] = STR("--");
            for (u32 i = 0; i < tracked_count; ++i) args[n++] = tracked[i];
            for (u32 i = 0; i < untracked_count; ++i) args[n++] = untracked[i];
            return n;
        }
        // Undo: the tracked files go back to HEAD, then the untracked ones go.
        b32 restore = tracked_count && step == 0;
        b32 clean = untracked_count && step == (tracked_count ? 1u : 0u);
        if (restore) {
            args[n++] = STR("restore");
            args[n++] = STR("--source=HEAD");
            args[n++] = STR("--staged");
            args[n++] = STR("--worktree");
            args[n++] = STR("--");
            for (u32 i = 0; i < tracked_count; ++i) args[n++] = tracked[i];
        } else if (clean) {
            args[n++] = STR("clean");
            args[n++] = STR("-f");
            args[n++] = STR("-q");
            args[n++] = STR("--");
            for (u32 i = 0; i < untracked_count; ++i) args[n++] = untracked[i];
        } else {
            return 0;
        }
        return n;
    }
    case GIT_OP_COMMIT:
    case GIT_OP_COMMIT_ALL:
        if (op == GIT_OP_COMMIT_ALL && step == 0) {
            args[n++] = STR("add");
            args[n++] = STR("--all");
            return n;
        }
        if (step != (op == GIT_OP_COMMIT_ALL ? 1u : 0u)) return 0;
        args[n++] = STR("commit");
        args[n++] = STR("-m");
        args[n++] = arg;
        return n;
    default: break;
    }
    if (step != 0) return 0;
    switch (op) {
    case GIT_OP_FETCH:
        args[n++] = STR("fetch");
        args[n++] = STR("--all");
        args[n++] = STR("--prune");
        break;
    case GIT_OP_PULL:
        args[n++] = STR("pull");
        args[n++] = STR("--no-edit");
        break;
    case GIT_OP_PUSH:
        args[n++] = STR("push");
        if (!upstream) {
            args[n++] = STR("--set-upstream");
            args[n++] = str_make(s->push_remote, s->push_remote_len);
            args[n++] = str_make(s->head, s->head_len);
        }
        break;
    case GIT_OP_SWITCH: {
        u32 b = git_find_branch(s, arg);
        args[n++] = STR("switch");
        if (s->branch_flags[b] & GIT_BRANCH_REMOTE) {
            String local = git_local_name(arg);
            if (git_find_branch_flags(s, local, GIT_BRANCH_REMOTE, 0) != INVALID_INDEX) {
                args[n++] = local;
            } else {
                args[n++] = STR("--track");
                args[n++] = arg;
            }
        } else {
            args[n++] = arg;
        }
        break;
    }
    case GIT_OP_SIGN_IN:
        args[n++] = STR("credential-manager");
        args[n++] = STR("github");
        args[n++] = STR("login");
        break;
    case GIT_OP_DIFF:
        // No external diff programs or text conversions a repository could
        // name; paths as they are (not octal escapes).
        args[n++] = STR("-c");
        args[n++] = STR("core.quotepath=false");
        args[n++] = STR("-c");
        args[n++] = STR("core.safecrlf=false");   // no line ending warnings mixed into the text
        args[n++] = STR("diff");
        args[n++] = STR("--no-color");
        args[n++] = STR("--no-ext-diff");
        args[n++] = STR("--no-textconv");
        args[n++] = STR("-M");
        args[n++] = git_branch_name(s, git_diff_base(s));
        args[n++] = STR("--");
        break;
    case GIT_OP_SIGN_OUT:
        args[n++] = STR("credential-manager");
        args[n++] = STR("github");
        args[n++] = STR("logout");
        args[n++] = arg;
        break;
    default: break;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Clone Repository.

// A character a URL can have here: no spaces, control characters or quotes.
static b32 git_url_char(char c) {
    u8 u = (u8)c;
    return u > 0x20 && u != 0x7f && c != '"';
}

// owner/name on github.com: letters, digits, '-', '_' and '.' (not "." or "..").
static b32 git_github_part(String s) {
    if (!s.len || s == STR(".") || s == STR("..")) return 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        b32 ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                 c == '.';
        if (!ok) return 0;
    }
    return 1;
}

u32 git_clone_url(String text, char* out, u32 capacity) {
    text = str_trim(text);
    if (!text.len || text.data[0] == '-' || !capacity) return 0;
    for (u32 i = 0; i < text.len; ++i) {
        if (!git_url_char(text.data[i])) return 0;
    }
    static const String schemes[] = { STR("https://"), STR("http://"), STR("ssh://"), STR("git://"), STR("file://") };
    String prefix = str_make("", 0);
    b32 usable = 0;
    for (u32 i = 0; i < ARRAY_COUNT(schemes) && !usable; ++i) {
        usable = text.len > schemes[i].len && str_starts_with_nocase(text, schemes[i]);
    }
    u32 colon = str_find_char(text, ':', 0);
    if (!usable && colon != INVALID_INDEX) {
        // scp-like: user@host:path (a colon before any slash, after a user).
        u32 at = str_find_char(text, '@', 0);
        u32 slash = str_find_char(text, '/', 0);
        usable = at != INVALID_INDEX && at > 0 && at + 1 < colon && colon + 1 < text.len &&
                 (slash == INVALID_INDEX || slash > colon);
    } else if (!usable) {
        u32 slash = str_find_char(text, '/', 0);
        if (str_starts_with_nocase(text, STR("github.com/")) && text.len > 11) {
            prefix = STR("https://");
            usable = 1;
        } else if (slash != INVALID_INDEX && str_find_char(text, '/', slash + 1) == INVALID_INDEX &&
                   git_github_part(str_prefix(text, slash)) && git_github_part(str_skip(text, slash + 1))) {
            prefix = STR("https://github.com/");
            usable = 1;
        }
    }
    if (!usable || (u64)prefix.len + text.len >= capacity) return 0;
    memcpy(out, prefix.data, prefix.len);
    memcpy(out + prefix.len, text.data, text.len);
    out[prefix.len + text.len] = 0;
    return prefix.len + text.len;
}

String git_clone_folder_name(String url) {
    String s = str_trim(url);
    while (s.len && char_is_sep(s.data[s.len - 1])) --s.len;
    if (str_ends_with_nocase(s, STR(".git"))) s.len -= 4;
    while (s.len && char_is_sep(s.data[s.len - 1])) --s.len;
    u32 start = 0;
    for (u32 i = 0; i < s.len; ++i) {
        if (char_is_sep(s.data[i]) || s.data[i] == ':') start = i + 1;
    }
    String name = str_skip(s, start);
    if (!name.len || name == STR(".") || name == STR("..")) return str_make("", 0);
    // What Windows does not allow in a folder's name.
    for (u32 i = 0; i < name.len; ++i) {
        u8 c = (u8)name.data[i];
        if (c < 0x20 || c == 0x7f || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
            return str_make("", 0);
        }
    }
    char last = name.data[name.len - 1];
    if (last == '.' || last == ' ') return str_make("", 0);
    return name;
}

const char* git_clone_check(String url, String target) {
    char normalized[GIT_URL_CAPACITY];
    if (!str_trim(url).len) return "Enter the URL of the repository to clone.";
    if (!git_clone_url(url, normalized, sizeof(normalized))) {
        return "That is not the URL of a repository: enter one like https://github.com/owner/name, or owner/name.";
    }
    if (!target.len) return "Enter the folder to clone into.";
    if (target.len >= GIT_PATH_CAPACITY) return "The folder's path is too long.";
    if (!path_is_absolute(target)) return "The folder must be a full path, such as C:\\src\\Game.";
    for (u32 i = 0; i < target.len; ++i) {
        u8 c = (u8)target.data[i];
        if (c < 0x20 || c == 0x7f || c == '"') return "The folder's path has characters a folder cannot have.";
    }
    return 0;
}

u32 git_clone_arguments(String url, String target, String* args, u32 capacity) {
    if (capacity < GIT_MAX_ARGUMENTS || git_clone_check(url, target)) return 0;
    u32 n = 0;
    args[n++] = STR("clone");
    args[n++] = STR("--progress");             // Git's progress, though its output is not a terminal
    args[n++] = STR("--recurse-submodules");   // like Visual Studio's clone
    args[n++] = STR("--");                     // what follows is never an option
    args[n++] = str_trim(url);
    args[n++] = target;
    return n;
}

u32 git_status_arguments(String* args, u32 capacity) {
    if (capacity < GIT_MAX_ARGUMENTS) return 0;
    u32 n = 0;
    args[n++] = STR("--no-optional-locks");
    args[n++] = STR("status");
    args[n++] = STR("--porcelain=v2");
    args[n++] = STR("--branch");
    args[n++] = STR("--untracked-files=no");
    return n;
}

u32 git_accounts_arguments(String* args, u32 capacity) {
    if (capacity < GIT_MAX_ARGUMENTS) return 0;
    u32 n = 0;
    args[n++] = STR("credential-manager");
    args[n++] = STR("github");
    args[n++] = STR("list");
    return n;
}

// ---------------------------------------------------------------------------
// The worker.

enum GitCapture {
    GIT_CAPTURE_SHOW = 0,   // shown in the Output panel
    GIT_CAPTURE_STATUS,     // git status
    GIT_CAPTURE_ACCOUNTS,   // the GitHub accounts
    GIT_CAPTURE_DIFF,       // Compare with Remote's diff text
    GIT_CAPTURE_CLONE,      // Clone: whole lines shown, progress lines kept for the status bar
    GIT_CAPTURE_CHANGES,    // Git Changes' git status, then its diff text
    GIT_CAPTURE_CHANGES_DIFF,
    GIT_CAPTURE_CREDENTIAL, // git credential fill: kept in `secret`, never shown or kept as a line
    GIT_CAPTURE_RESPONSE,   // curl's answer: kept in status_text, never shown
};

static void git_lock(GitWorker* w) {
    while (atomic_cas_u32(&w->lock, 0, 1) != 0) cpu_relax();
}

static void git_unlock(GitWorker* w) {
    atomic_store_u32(&w->lock, 0);
}

static void git_process_lock(GitWorker* w) {
    while (atomic_cas_u32(&w->process_lock, 0, 1) != 0) cpu_relax();
}

static void git_process_unlock(GitWorker* w) {
    atomic_store_u32(&w->process_lock, 0);
}

// Whether the request that runs was cancelled (request numbers wrap).
static b32 git_cancelled(GitWorker* w) {
    return (s32)(atomic_load_u32(&w->cancelled) - w->request) >= 0;
}

static void git_notify(GitWorker* w) {
    if (w->notify) w->notify(w->user);
}

// Appends to the output the UI drains (what does not fit is counted).
static void git_show(GitWorker* w, String text) {
    if (!text.len) return;
    git_lock(w);
    u32 room = (u32)sizeof(w->output) - w->output_len;
    u32 n = MIN(room, text.len);
    memcpy(w->output + w->output_len, text.data, n);
    w->output_len += n;
    w->output_dropped += text.len - n;
    git_unlock(w);
}

static void git_output_line(GitWorker* w, String line) {
    String trimmed = str_trim(line);
    if (trimmed.len) git_set(w->out_last, &w->out_last_len, sizeof(w->out_last), trimmed);
    if (w->capture == GIT_CAPTURE_STATUS) git_status_line(line, &w->state);
    else if (w->capture == GIT_CAPTURE_ACCOUNTS) {
        git_account_line(line, w->accounts, &w->account_count, GIT_MAX_ACCOUNTS);
    }
}

static void git_set_progress(GitWorker* w, String line) {
    line = str_trim(line);
    git_lock(w);
    u32 n = MIN(line.len, (u32)sizeof(w->progress) - 1);
    memcpy(w->progress, line.data, n);
    w->progress[n] = 0;
    git_unlock(w);
}

// Clone's output, a line at a time: one ended by a carriage return is
// progress Git rewrites in place, kept for the status bar; the others are
// shown. A line ended by "\r\n" is shown when its "\n" comes.
static void git_clone_line(GitWorker* w, String line, char end) {
    if (end == '\r') {
        git_set_progress(w, line);
        return;
    }
    if (!line.len && w->out_cr) {
        char kept[GIT_PROGRESS_CAPACITY];
        git_lock(w);
        u32 n = (u32)strlen(w->progress);
        memcpy(kept, w->progress, n);
        git_unlock(w);
        git_show(w, str_make(kept, n));
    } else {
        git_show(w, line);
    }
    git_show(w, STR("\n"));
}

static void git_output(GitWorker* w, const char* data, u32 size) {
    if (w->capture == GIT_CAPTURE_SHOW) git_show(w, str_make(data, size));
    if (w->capture == GIT_CAPTURE_DIFF || w->capture == GIT_CAPTURE_CHANGES_DIFF) {
        GitDiffSlot* slot = &w->diffs[w->capture == GIT_CAPTURE_DIFF ? GIT_DIFF_REMOTE : GIT_DIFF_CHANGES];
        u32 n = MIN(size, (u32)GIT_DIFF_CAPACITY - slot->text_len);
        memcpy(slot->text + slot->text_len, data, n);
        slot->text_len += n;
        if (n < size) slot->truncated = 1;
    }
    if (w->capture == GIT_CAPTURE_CHANGES || w->capture == GIT_CAPTURE_RESPONSE) {
        u32 n = MIN(size, (u32)GIT_STATUS_CAPACITY - w->status_len);
        memcpy(w->status_text + w->status_len, data, n);
        w->status_len += n;
        if (n < size) w->status_truncated = 1;
    }
    if (w->capture == GIT_CAPTURE_CREDENTIAL) {
        u32 n = MIN(size, (u32)sizeof(w->secret) - w->secret_len);
        memcpy(w->secret + w->secret_len, data, n);
        w->secret_len += n;
        return;
    }
    if (w->capture == GIT_CAPTURE_RESPONSE) return;
    for (u32 i = 0; i < size; ++i) {
        char c = data[i];
        if (c == '\n' || c == '\r') {
            String line = str_make(w->out_line, w->out_line_len);
            if (w->capture == GIT_CAPTURE_CLONE) git_clone_line(w, line, c);
            git_output_line(w, line);
            w->out_line_len = 0;
            w->out_cr = c == '\r';
        } else {
            w->out_cr = 0;
            if (w->out_line_len < sizeof(w->out_line)) w->out_line[w->out_line_len++] = c;
        }
    }
}

// Runs the command line `program` followed by `args` in `dir`, writing
// `input` to its standard input (none when empty). Returns 0 when it could
// not be started; otherwise *exit_code is its exit code (nonzero when it was
// cancelled).
static b32 git_run_command(GitWorker* w, String program, const String* args, u32 count, String dir, u32 capture,
                           String input, s32* exit_code) {
    *exit_code = 1;
    u32 length = 0;
    w->line[0] = 0;
    b32 fits = program.len < sizeof(w->line);
    if (fits) {
        memcpy(w->line, program.data, program.len);
        length = program.len;
        w->line[length] = 0;
    }
    for (u32 i = 0; fits && i < count; ++i) fits = platform_append_argument(w->line, &length, sizeof(w->line), args[i]);
    if (!fits) return 0;
    w->capture = capture;
    w->out_line_len = 0;
    w->out_last_len = 0;
    w->out_cr = 0;
    b32 shown_live = capture == GIT_CAPTURE_SHOW || capture == GIT_CAPTURE_CLONE;
    if (capture == GIT_CAPTURE_CLONE) git_set_progress(w, STR(""));
    if (shown_live) {
        char shown[GIT_COMMAND_CAPACITY];
        u32 n = 0;
        const char* prefix = "> git";
        memcpy(shown, prefix, 5);
        n = 5;
        for (u32 i = 0; i < count && n + 2 + args[i].len < sizeof(shown); ++i) {
            shown[n++] = ' ';
            memcpy(shown + n, args[i].data, args[i].len);
            n += args[i].len;
        }
        shown[n++] = '\n';
        git_show(w, str_make(shown, n));
        git_notify(w);
    }
    if (git_cancelled(w)) return 1;
    // No lock while the process starts (that can take a while): Cancel
    // sees it once it is published, and a Cancel that came meanwhile ends
    // it right after.
    ArenaMark mark = arena_mark(&w->scratch);
    u32 flags = PLATFORM_PROCESS_CAPTURE | (input.len ? (u32)PLATFORM_PROCESS_INPUT : 0u);
    b32 started = platform_process_start(&w->process, &w->scratch, str_make(w->line, length), dir, flags);
    arena_restore(mark);
    if (!started) return 0;
    git_process_lock(w);
    atomic_store_u32(&w->process_live, 1);
    if (git_cancelled(w)) platform_process_kill(&w->process);
    git_process_unlock(w);
    if (input.len) {
        // Small (a credential request, curl's configuration): the pipe takes
        // it whole, so the program's output is read after.
        platform_process_write(&w->process, input.data, input.len);
        platform_process_close_input(&w->process);
    }
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        u32 got = platform_process_read(&w->process, buffer, sizeof(buffer), 50, &finished);
        if (got) {
            git_output(w, buffer, got);
            if (shown_live) git_notify(w);
        }
        if (finished) break;
        if (atomic_load_u32(&w->quit)) platform_process_kill(&w->process);
    }
    memset(buffer, 0, sizeof(buffer));   // it may have held a credential
    if (w->out_line_len) {
        String line = str_make(w->out_line, w->out_line_len);
        if (capture == GIT_CAPTURE_CLONE) git_clone_line(w, line, '\n');
        git_output_line(w, line);
        w->out_line_len = 0;
    }
    if (capture == GIT_CAPTURE_CLONE) git_set_progress(w, STR(""));
    s32 code = 1;
    platform_process_wait(&w->process, 0xFFFFFFFFu, &code);
    git_process_lock(w);
    atomic_store_u32(&w->process_live, 0);
    platform_process_close(&w->process);
    git_process_unlock(w);
    *exit_code = git_cancelled(w) ? (code ? code : 1) : code;
    return 1;
}

static b32 git_run(GitWorker* w, const String* args, u32 count, String dir, u32 capture, s32* exit_code) {
    return git_run_command(w, str_make(w->git, w->git_len), args, count, dir, capture, str_make("", 0), exit_code);
}

// Reads the repository holding w->folder into w->state (and git status
// when `status`).
static void git_refresh(GitWorker* w, String folder, b32 status) {
    GitState* s = &w->state;
    // What git status said last, kept while HEAD and the upstream stay put.
    char key[GIT_PATH_CAPACITY + 2 * GIT_OID_CAPACITY + 4];
    int key_len = s->found && s->status_known ? snprintf(key, sizeof(key), "%s|%s|%s", s->repo.git_dir,
                                                         s->head_commit, s->upstream_commit)
                                              : -1;
    u32 ahead = s->ahead, behind = s->behind, changes = s->changes;
    b32 found = folder.len && git_find_repository(&w->scratch, folder, &s->repo);
    if (found) found = git_read_state(&w->arena, &w->scratch, &s->repo, s);
    if (!found) {
        memset(s, 0, sizeof(*s));
        return;
    }
    if (!status) {
        char now[sizeof(key)];
        int now_len = snprintf(now, sizeof(now), "%s|%s|%s", s->repo.git_dir, s->head_commit, s->upstream_commit);
        if (key_len > 0 && now_len == key_len && memcmp(now, key, (size_t)key_len) == 0) {
            s->status_known = 1;
            s->ahead = ahead;
            s->behind = behind;
            s->changes = changes;
        }
        return;
    }
    String args[GIT_MAX_ARGUMENTS];
    u32 count = git_status_arguments(args, ARRAY_COUNT(args));
    git_status_begin(s);
    s32 code = 1;
    b32 ran = git_run(w, args, count, str_make(s->repo.work_tree, s->repo.work_tree_len), GIT_CAPTURE_STATUS, &code);
    if (!ran || code != 0) {
        s->status_known = 0;
        s->ahead = s->behind = s->changes = 0;
    }
}

static void git_read_accounts(GitWorker* w, String dir, GitReport* report) {
    // A cancelled op asks again next time rather than forget who is signed in.
    if (git_cancelled(w)) return;
    String args[GIT_MAX_ARGUMENTS];
    u32 count = git_accounts_arguments(args, ARRAY_COUNT(args));
    w->account_count = 0;
    s32 code = 1;
    b32 ran = git_run(w, args, count, dir, GIT_CAPTURE_ACCOUNTS, &code);
    report->accounts_known = ran && code == 0;
    report->account_count = report->accounts_known ? w->account_count : 0;
    memcpy(report->accounts, w->accounts, sizeof(report->accounts));
    w->accounts_tried = 1;
}

static void git_report_message(GitReport* report, const char* first, String detail) {
    snprintf(report->message, sizeof(report->message), "%s%.*s", first, (int)MIN(detail.len, 800u), detail.data);
}

// Git Changes: an untracked file's text joins the diff as all added.
struct GitUntrackedVisit {
    GitWorker* w;
    String     work_tree;
    b32        full;     // the text is full: the files after get no text
};

static void git_add_untracked(void* user, String path) {
    GitUntrackedVisit* v = (GitUntrackedVisit*)user;
    GitWorker* w = v->w;
    GitDiffSlot* slot = &w->diffs[GIT_DIFF_CHANGES];
    if (v->full || git_cancelled(w) || atomic_load_u32(&w->quit)) return;
    ArenaMark mark = arena_mark(&w->arena);
    String text = str_make("", 0);
    const char* error = 0;
    String file = git_path(&w->arena, v->work_tree, path);
    b32 readable = file.len && workspace_read_text(&w->arena, &w->scratch, file, GIT_UNTRACKED_MAX_BYTES, &text, &error);
    u32 n = git_untracked_diff(path, text, readable, slot->text + slot->text_len, GIT_DIFF_CAPACITY - slot->text_len);
    arena_restore(mark);
    if (!n) v->full = 1;
    slot->text_len += n;
}

// Lists the changes into the Git Changes slot. Returns a GitResult.
static u32 git_collect_changes(GitWorker* w, String work_tree) {
    GitDiffSlot* slot = &w->diffs[GIT_DIFF_CHANGES];
    git_lock(w);
    atomic_store_u32(&slot->version, 0);   // the UI stops reading the last list
    git_unlock(w);
    slot->text_len = 0;
    slot->truncated = 0;
    w->status_len = 0;
    w->status_truncated = 0;
    for (u32 step = 0;; ++step) {
        String args[GIT_MAX_ARGUMENTS];
        u32 count = git_op_arguments(GIT_OP_CHANGES, step, &w->state, STR(""), args, ARRAY_COUNT(args));
        if (!count) break;
        s32 exit_code = 1;
        u32 capture = step == 0 ? (u32)GIT_CAPTURE_CHANGES : (u32)GIT_CAPTURE_CHANGES_DIFF;
        if (!git_run(w, args, count, work_tree, capture, &exit_code)) return GIT_RESULT_NO_GIT;
        if (git_cancelled(w)) return GIT_RESULT_CANCELLED;
        if (exit_code != 0) return GIT_RESULT_FAILED;
    }
    String status = str_make(w->status_text, w->status_len);
    GitUntrackedVisit visit;
    visit.w = w;
    visit.work_tree = work_tree;
    visit.full = 0;
    git_status_untracked(status, git_add_untracked, &visit);
    if (git_cancelled(w)) return GIT_RESULT_CANCELLED;
    // A cut Git diff marks its last file; untracked files that did not fit
    // are marked after.
    GitDiffList* d = &slot->list;
    git_changes_make(&w->arena, status, w->status_truncated, str_make(slot->text, slot->text_len), slot->truncated, d);
    if (visit.full) {
        d->truncated = 1;
        for (u32 i = 0; i < d->file_count; ++i) {
            if ((d->flags[i] & GIT_DIFF_UNTRACKED) && !d->text_len[i]) {
                d->flags[i] |= GIT_DIFF_CUT;
            }
        }
    }
    git_lock(w);
    if (!++slot->made) ++slot->made;
    atomic_store_u32(&slot->version, slot->made);
    git_unlock(w);
    return GIT_RESULT_OK;
}

// Whether `op` is one of Git Changes' commands (which list the changes again after).
static b32 git_changes_command(u32 op) {
    return op == GIT_OP_STAGE || op == GIT_OP_UNSTAGE || op == GIT_OP_UNDO || op == GIT_OP_COMMIT ||
           op == GIT_OP_COMMIT_ALL;
}

// Runs one of Create Git Repository's Git steps (shown in the Output panel)
// in `dir`. Returns a GitResult.
static u32 git_step(GitWorker* w, const String* args, u32 count, String dir) {
    s32 exit_code = 1;
    b32 ran = git_run(w, args, count, dir, GIT_CAPTURE_SHOW, &exit_code);
    if (!ran) return GIT_RESULT_NO_GIT;
    if (git_cancelled(w)) return GIT_RESULT_CANCELLED;
    return exit_code == 0 ? (u32)GIT_RESULT_OK : (u32)GIT_RESULT_FAILED;
}

// Writes `text` to `name` in `work_tree` unless a file is there already.
// Returns 0 when it cannot be written.
static b32 git_write_missing(GitWorker* w, String work_tree, String name, String text) {
    ArenaMark mark = arena_mark(&w->arena);
    String path = git_path(&w->arena, work_tree, name);
    b32 ok = path.len != 0;
    if (ok && !platform_file_exists(&w->scratch, path)) {
        PlatformFile file;
        memset(&file, 0, sizeof(file));
        ok = platform_file_create(&w->scratch, path, &file);
        if (ok) {
            ok = platform_file_write(&file, text.data, text.len);
            platform_file_close(&file);
        }
    }
    arena_restore(mark);
    return ok;
}

// Create Git Repository (git_publish.h), on the repository in w->state (read
// for `folder`; none yet is fine). Returns a GitResult; the report's message
// says how it went (a failure of Git's is left for the caller, which quotes
// Git's last line). `web` gets the new repository's page.
static u32 git_publish(GitWorker* w, String folder, String arg, GitReport* report, char* web, u32 web_capacity) {
    web[0] = 0;
    GitPublish p;
    if (!git_publish_parse(arg, &p)) return GIT_RESULT_REFUSED;   // git_op_check said so already
    if (!folder.len) {
        git_report_message(report, "Open a solution first: its folder becomes the repository.", STR(""));
        return GIT_RESULT_REFUSED;
    }
    GitState* s = &w->state;
    s32 exit_code = 1;
    u32 code = GIT_RESULT_OK;
    // 1. The repository.
    if (!s->found) {
        String args[] = { STR("-c"), STR("init.defaultBranch=" GIT_PUBLISH_BRANCH), STR("init") };
        code = git_step(w, args, ARRAY_COUNT(args), folder);
        if (code != GIT_RESULT_OK) return code;
        git_refresh(w, folder, 0);
        if (!s->found) {
            git_report_message(report, "Git did not make a repository in ", folder);
            return GIT_RESULT_REFUSED;
        }
    }
    String work_tree = str_make(s->repo.work_tree, s->repo.work_tree_len);
    // 2. The first commit, with Visual Studio's .gitignore and .gitattributes.
    if (!s->head_commit_len) {
        if (!git_write_missing(w, work_tree, STR(".gitignore"), git_publish_gitignore()) ||
            !git_write_missing(w, work_tree, STR(".gitattributes"), git_publish_gitattributes())) {
            git_report_message(report, "The .gitignore file could not be written in ", work_tree);
            return GIT_RESULT_REFUSED;
        }
        String add[] = { STR("add"), STR("--all") };
        code = git_step(w, add, ARRAY_COUNT(add), work_tree);
        if (code != GIT_RESULT_OK) return code;
        String commit[] = { STR("commit"), STR("-m"), STR(GIT_PUBLISH_COMMIT_MESSAGE) };
        code = git_step(w, commit, ARRAY_COUNT(commit), work_tree);
        if (code != GIT_RESULT_OK) return code;
        git_refresh(w, folder, 0);
    }
    String branch = str_make(s->head, s->head_len);
    if (!s->found || s->detached || !s->head_commit_len || !git_branch_name_usable(branch)) {
        git_report_message(report, "The repository has no branch with a commit to push.", STR(""));
        return GIT_RESULT_REFUSED;
    }
    char branch_text[GIT_NAME_CAPACITY];
    memcpy(branch_text, branch.data, branch.len);
    branch = str_make(branch_text, branch.len);

    // 3. GitHub makes the repository, with Git Credential Manager's token.
    char shown[GIT_PUBLISH_NAME_CAPACITY + 128];
    int shown_len = snprintf(shown, sizeof(shown), "> Creating the %s GitHub repository %.*s\n",
                             p.is_private ? "private" : "public", (int)p.name_len, p.name);
    git_show(w, str_make(shown, (u32)MIN(MAX(shown_len, 0), (int)sizeof(shown) - 1)));
    git_notify(w);
    char input[256];
    u32 input_len = git_publish_credential_input(str_make(p.account, p.account_len), input, sizeof(input));
    String fill[] = { STR("credential"), STR("fill") };
    w->secret_len = 0;
    b32 ran = input_len && git_run_command(w, str_make(w->git, w->git_len), fill, ARRAY_COUNT(fill), work_tree,
                                           GIT_CAPTURE_CREDENTIAL, str_make(input, input_len), &exit_code);
    char token[GIT_PUBLISH_TOKEN_CAPACITY];
    u32 token_len = ran && exit_code == 0 && !git_cancelled(w)
                        ? git_publish_credential_token(str_make(w->secret, w->secret_len), token, sizeof(token))
                        : 0u;
    memset(w->secret, 0, sizeof(w->secret));
    w->secret_len = 0;
    if (!ran && input_len) return GIT_RESULT_NO_GIT;
    if (git_cancelled(w)) return GIT_RESULT_CANCELLED;
    if (!token_len) {
        git_report_message(report, "Git Credential Manager gave no GitHub sign-in: sign in to GitHub (Git menu) and "
                                   "try again.", STR(""));
        return GIT_RESULT_REFUSED;
    }
    char json[GIT_PUBLISH_NAME_CAPACITY + 2 * GIT_PUBLISH_DESCRIPTION_CAPACITY + 96];
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = STR("https://api.github.com/user/repos");
    r.token = str_make(token, token_len);
    r.json = str_make(json, git_publish_json(&p, json, sizeof(json)));
    r.github_api = 1;
    r.max_seconds = 120;
    u32 config_len = 0;
    b32 configured = r.json.len && update_curl_config(&r, w->config, sizeof(w->config), &config_len);
    memset(token, 0, sizeof(token));
    if (!configured) {
        memset(w->config, 0, sizeof(w->config));
        git_report_message(report, "The request to GitHub could not be made.", STR(""));
        return GIT_RESULT_REFUSED;
    }
    // -q first: the user's .curlrc is not read.
    String curl_args[] = { STR("-q"), STR("-K"), STR("-") };
    w->status_len = 0;
    w->status_truncated = 0;
    ran = git_run_command(w, str_make(w->curl, w->curl_len), curl_args, ARRAY_COUNT(curl_args), str_make("", 0),
                          GIT_CAPTURE_RESPONSE, str_make(w->config, config_len), &exit_code);
    memset(w->config, 0, sizeof(w->config));
    if (git_cancelled(w)) return GIT_RESULT_CANCELLED;
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    b32 answered = ran && exit_code == 0 && !w->status_truncated &&
                   update_parse_http(str_make(w->status_text, w->status_len), &http);
    char url[GIT_URL_CAPACITY];
    char message[GIT_MESSAGE_CAPACITY];
    b32 made = git_publish_response(&w->arena, answered ? http.status : 0u, answered ? http.body : str_make("", 0), url,
                                    sizeof(url), web, web_capacity, message, sizeof(message));
    w->status_len = 0;
    if (!made) {
        git_report_message(report, message, STR(""));
        return GIT_RESULT_REFUSED;
    }
    git_show(w, STR("Created "));
    git_show(w, str_cstr(web[0] ? web : url));
    git_show(w, STR("\n"));

    // 4. origin, and the branch pushed to it.
    String remote[] = { STR("remote"), STR("add"), STR("origin"), str_cstr(url) };
    code = git_step(w, remote, ARRAY_COUNT(remote), work_tree);
    if (code == GIT_RESULT_OK) {
        String push[] = { STR("push"), STR("--set-upstream"), STR("origin"), branch };
        code = git_step(w, push, ARRAY_COUNT(push), work_tree);
    }
    if (code == GIT_RESULT_OK) {
        snprintf(report->message, sizeof(report->message), "Created %.500s and pushed %.*s.", web[0] ? web : url,
                 (int)MIN(branch.len, 200u), branch.data);
    }
    return code;
}

static void git_run_op(GitWorker* w, u32 op, String folder, String arg, String target) {
    GitReport report;
    git_lock(w);
    report = w->report;
    git_unlock(w);
    // What HEAD was before, to notice when it moves.
    char before_dir[GIT_PATH_CAPACITY];
    char before_head[GIT_NAME_CAPACITY + GIT_OID_CAPACITY + 2];
    int before_dir_len = 0, before_head_len = 0;
    if (w->state_valid && w->state.found) {
        before_dir_len = snprintf(before_dir, sizeof(before_dir), "%s", w->state.repo.git_dir);
        before_head_len = snprintf(before_head, sizeof(before_head), "%s %s", w->state.head, w->state.head_commit);
    }

    git_refresh(w, folder, 0);
    GitState* s = &w->state;
    String work_tree = s->found ? str_make(s->repo.work_tree, s->repo.work_tree_len) : str_make("", 0);
    u32 code = GIT_RESULT_OK;
    report.message[0] = 0;
    if (op != GIT_OP_REFRESH && op != GIT_OP_STATUS) {
        const char* refused = git_op_check(op, s, arg);
        b32 clone = op == GIT_OP_CLONE;
        if (clone && !refused) refused = git_clone_check(arg, target);
        // Clone runs in no repository: its folder is a full path.
        char url[GIT_URL_CAPACITY];
        url[0] = 0;
        u32 url_len = clone && !refused ? git_clone_url(arg, url, sizeof(url)) : 0;
        if (git_cancelled(w)) {
            code = GIT_RESULT_CANCELLED;   // cancelled while it waited
        } else if (refused) {
            code = GIT_RESULT_REFUSED;
            git_report_message(&report, refused, STR(""));
        }
        // The UI stops reading the last diff while this one is made.
        GitDiffSlot* remote = &w->diffs[GIT_DIFF_REMOTE];
        if (op == GIT_OP_DIFF && code == GIT_RESULT_OK) {
            git_lock(w);
            atomic_store_u32(&remote->version, 0);
            git_unlock(w);
            remote->text_len = 0;
            remote->truncated = 0;
        }
        if (op == GIT_OP_CHANGES && code == GIT_RESULT_OK) code = git_collect_changes(w, work_tree);
        // Create Git Repository runs its own steps (and keeps its own message,
        // except for Git's failures, which are said below).
        char published[GIT_URL_CAPACITY];
        published[0] = 0;
        b32 publish = op == GIT_OP_PUBLISH;
        if (publish && code == GIT_RESULT_OK) code = git_publish(w, folder, arg, &report, published, sizeof(published));
        u32 capture = op == GIT_OP_DIFF ? (u32)GIT_CAPTURE_DIFF : clone ? (u32)GIT_CAPTURE_CLONE : (u32)GIT_CAPTURE_SHOW;
        for (u32 step = 0; code == GIT_RESULT_OK && op != GIT_OP_CHANGES && !publish; ++step) {
            String args[GIT_MAX_ARGUMENTS];
            u32 count = !clone ? git_op_arguments(op, step, s, arg, args, ARRAY_COUNT(args))
                        : step == 0 ? git_clone_arguments(str_make(url, url_len), target, args, ARRAY_COUNT(args))
                                    : 0u;
            if (!count) break;
            s32 exit_code = 1;
            if (!git_run(w, args, count, clone ? str_make("", 0) : work_tree, capture, &exit_code)) {
                code = GIT_RESULT_NO_GIT;
            } else if (git_cancelled(w)) {
                code = GIT_RESULT_CANCELLED;
            } else if (exit_code != 0) {
                code = GIT_RESULT_FAILED;
            }
        }
        // The last line Git wrote says why it failed.
        String last = str_make(w->out_last, w->out_last_len);
        char failed[sizeof(w->out_last)];
        memcpy(failed, last.data, last.len);
        last = str_make(failed, last.len);
        // Git Changes' commands list the changes again, whatever came of them.
        if (git_changes_command(op) && code != GIT_RESULT_NO_GIT && code != GIT_RESULT_CANCELLED &&
            code != GIT_RESULT_REFUSED) {
            git_refresh(w, folder, 0);
            if (s->found) git_collect_changes(w, work_tree);
        }
        b32 account_op = op == GIT_OP_SIGN_IN || op == GIT_OP_SIGN_OUT;
        if (code == GIT_RESULT_NO_GIT) {
            git_report_message(&report, "Git was not found. Install Git for Windows, or set JOOBALLIN_GIT to the "
                                        "command that runs Git.", STR(""));
        } else if (code == GIT_RESULT_CANCELLED && clone) {
            git_report_message(&report, "Cancelled. Part of the repository may be left in ", target);
        } else if (code == GIT_RESULT_CANCELLED) {
            git_report_message(&report, "Cancelled.", STR(""));
        } else if (code == GIT_RESULT_FAILED && publish && published[0]) {
            // GitHub made the repository; adding it or pushing to it failed.
            String why = last.len ? last : STR("see the Output panel.");
            snprintf(report.message, sizeof(report.message), "Created %.500s, but Git failed: %.*s", published,
                     (int)MIN(why.len, 400u), why.data);
        } else if (code == GIT_RESULT_FAILED) {
            const char* first = account_op ? "Signing in to GitHub needs Git Credential Manager, which comes with "
                                             "Git for Windows: "
                                           : "Git failed: ";
            git_report_message(&report, first, last.len ? last : STR("see the Output panel."));
        } else if (code == GIT_RESULT_OK) {
            switch (op) {
            case GIT_OP_FETCH: git_report_message(&report, "Fetched.", STR("")); break;
            case GIT_OP_PULL: git_report_message(&report, "Pulled.", STR("")); break;
            case GIT_OP_PUSH: git_report_message(&report, "Pushed.", STR("")); break;
            case GIT_OP_SYNC: git_report_message(&report, "Synced.", STR("")); break;
            case GIT_OP_SWITCH: git_report_message(&report, "Switched to ", arg); break;
            case GIT_OP_SIGN_IN: git_report_message(&report, "Signed in to GitHub.", STR("")); break;
            case GIT_OP_SIGN_OUT: git_report_message(&report, "Signed out of GitHub as ", arg); break;
            case GIT_OP_CLONE: {
                snprintf(report.message, sizeof(report.message), "Cloned %.*s into %.*s.", (int)MIN(url_len, 400u), url,
                         (int)MIN(target.len, 500u), target.data);
                u32 cloned_len = 0;
                git_set(report.cloned, &cloned_len, sizeof(report.cloned), target);
                if (!++report.clones) ++report.clones;
                break;
            }
            case GIT_OP_DIFF: {
                GitDiffList* d = &remote->list;
                String base = git_branch_name(s, git_diff_base(s));
                git_set(d->base, &d->base_len, sizeof(d->base), base);
                git_diff_parse(str_make(remote->text, remote->text_len), remote->truncated, d);
                snprintf(report.message, sizeof(report.message), "%u file%s differ%s from %.*s.", d->file_count,
                         d->file_count == 1 ? "" : "s", d->file_count == 1 ? "s" : "", (int)base.len, base.data);
                git_lock(w);
                if (!++remote->made) ++remote->made;
                atomic_store_u32(&remote->version, remote->made);
                git_unlock(w);
                break;
            }
            case GIT_OP_CHANGES: {
                u32 files = w->diffs[GIT_DIFF_CHANGES].list.file_count;
                snprintf(report.message, sizeof(report.message), "%u changed file%s.", files, files == 1 ? "" : "s");
                break;
            }
            case GIT_OP_STAGE: git_report_message(&report, "Staged.", STR("")); break;
            case GIT_OP_UNSTAGE: git_report_message(&report, "Unstaged.", STR("")); break;
            case GIT_OP_UNDO: git_report_message(&report, "Undid the changes.", STR("")); break;
            case GIT_OP_COMMIT:
            case GIT_OP_COMMIT_ALL: git_report_message(&report, "Committed.", STR("")); break;
            default: break;
            }
        }
        if (publish && published[0]) {
            u32 published_len = 0;
            git_set(report.published, &published_len, sizeof(report.published), str_cstr(published));
            if (!++report.publishes) ++report.publishes;
        }
        if (account_op) w->accounts_tried = 0;
    }
    if (!atomic_load_u32(&w->quit)) {
        // A refresh read the files above already; listing the changes keeps
        // what git status said (it runs Git enough), with the new count.
        if (op == GIT_OP_CHANGES) {
            if (code == GIT_RESULT_OK && s->status_known) {
                const GitDiffList* d = &w->diffs[GIT_DIFF_CHANGES].list;
                u32 tracked = 0;
                for (u32 i = 0; i < d->file_count; ++i) tracked += (d->flags[i] & GIT_DIFF_UNTRACKED) ? 0u : 1u;
                s->changes = tracked;
            }
        } else if (op != GIT_OP_REFRESH) {
            git_refresh(w, folder, 1);
        }
        if (!w->accounts_tried) git_read_accounts(w, work_tree, &report);
    }
    w->state_valid = 1;
    if (before_dir_len > 0 && s->found && strcmp(before_dir, s->repo.git_dir) == 0) {
        char after[GIT_NAME_CAPACITY + GIT_OID_CAPACITY + 2];
        int after_len = snprintf(after, sizeof(after), "%s %s", s->head, s->head_commit);
        if (after_len != before_head_len || memcmp(after, before_head, (size_t)MAX(after_len, 0)) != 0) {
            ++report.tree_changes;
        }
    }
    // Undo changes files without moving HEAD: the open documents are read again.
    if (op == GIT_OP_UNDO && code == GIT_RESULT_OK) ++report.tree_changes;
    report.op = op;
    report.code = code;
    git_lock(w);
    memcpy(&w->result, s, sizeof(w->result));
    w->report = report;
    ++w->version;
    git_unlock(w);
}

static void git_serve_read(GitWorker* w) {
    git_lock(w);
    u32 request = w->read_posted;
    b32 fresh = request != w->read_taken;
    w->read_taken = request;
    u32 length = w->read_request_len;
    memcpy(w->folder, w->read_request, length);
    git_unlock(w);
    if (!fresh) return;
    ArenaMark mark = arena_mark(&w->arena);
    String text = str_make("", 0);
    const char* error = 0;
    b32 ok = workspace_read_text(&w->arena, &w->scratch, str_make(w->folder, length), GIT_READ_MAX_BYTES, &text, &error);
    if (!ok || text.len > GIT_READ_MAX_BYTES) {
        ok = 0;
        text.len = 0;
    }
    git_lock(w);
    // A newer request waits: this answer is not wanted.
    if (w->read_posted == request) {
        memcpy(w->read_text, text.data, text.len);
        w->read_len = text.len;
        w->read_ok = ok;
        w->read_answered = request;
    }
    git_unlock(w);
    arena_restore(mark);
    git_notify(w);
}

static void git_thread(void* data) {
    GitWorker* w = (GitWorker*)data;
    for (;;) {
        platform_semaphore_wait(&w->wake);
        if (atomic_load_u32(&w->quit)) break;
        git_serve_read(w);
        git_lock(w);
        u32 request = w->posted;
        b32 fresh = request != w->taken;
        u32 op = w->request_op;
        u32 folder_len = w->request_folder_len;
        u32 arg_len = w->request_arg_len;
        u32 target_len = w->request_target_len;
        memcpy(w->folder, w->request_folder, folder_len);
        memcpy(w->arg, w->request_arg, arg_len);
        memcpy(w->target, w->request_target, target_len);
        // running_op first: git_worker_busy reads taken, then running_op.
        if (fresh) atomic_store_u32(&w->running_op, op);
        atomic_store_u32(&w->taken, request);
        w->request = request;
        git_unlock(w);
        if (!fresh) continue;
        git_notify(w);
        git_run_op(w, op, str_make(w->folder, folder_len), str_make(w->arg, arg_len), str_make(w->target, target_len));
        atomic_store_u32(&w->running_op, GIT_OP_NONE);
        git_notify(w);
    }
}

u64 git_worker_memory_required(void) {
    return (u64)GIT_WORKER_MEMORY;
}

b32 git_worker_init(GitWorker* w, Arena* arena, String git, String curl, void (*notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    w->notify = notify;
    w->user = user;
    if (!git.len) git = STR("git");
    if (!curl.len) curl = STR("curl");
    if (git.len >= sizeof(w->git) || curl.len >= sizeof(w->curl)) return 0;
    memcpy(w->git, git.data, git.len);
    w->git_len = git.len;
    memcpy(w->curl, curl.data, curl.len);
    w->curl_len = curl.len;
    void* block = arena_push(arena, GIT_ARENA_SIZE, 64);
    w->read_text = (char*)arena_push(arena, GIT_READ_MAX_BYTES, 64);
    for (u32 i = 0; i < GIT_DIFF_SLOTS; ++i) {
        w->diffs[i].text = (char*)arena_push(arena, GIT_DIFF_CAPACITY, 64);
        if (!w->diffs[i].text) return 0;
    }
    w->status_text = (char*)arena_push(arena, GIT_STATUS_CAPACITY, 64);
    if (!block || !w->read_text || !w->status_text) return 0;
    arena_init(&w->arena, block, GIT_ARENA_SIZE, "git");
    arena_init(&w->scratch, w->scratch_block, sizeof(w->scratch_block), "git scratch");
    if (!platform_semaphore_init(&w->wake)) return 0;
    if (!platform_thread_start(&w->thread, git_thread, w)) {
        platform_semaphore_destroy(&w->wake);
        return 0;
    }
    w->started = 1;
    return 1;
}

void git_worker_shutdown(GitWorker* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    git_worker_cancel(w);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->started = 0;
}

static b32 git_worker_post_request(GitWorker* w, u32 op, String folder, String arg, String target) {
    if (!w->started || op == GIT_OP_NONE || op >= GIT_OP_COUNT) return 0;
    if (folder.len >= sizeof(w->request_folder) || arg.len >= sizeof(w->request_arg) ||
        target.len >= sizeof(w->request_target)) {
        return 0;
    }
    git_lock(w);
    // A refresh does not replace a command the user chose for the same folder
    // (which reads the repository when it is done anyway), and listing the
    // changes replaces only a refresh (or a listing).
    b32 waiting = atomic_load_u32(&w->posted) != atomic_load_u32(&w->taken);
    u32 waiting_op = w->request_op;
    b32 keep = waiting && str_make(w->request_folder, w->request_folder_len) == folder &&
               ((op == GIT_OP_REFRESH && waiting_op != GIT_OP_REFRESH) ||
                (op == GIT_OP_CHANGES && waiting_op != GIT_OP_REFRESH && waiting_op != GIT_OP_CHANGES));
    if (!keep) {
        w->request_op = op;
        memcpy(w->request_folder, folder.data, folder.len);
        w->request_folder_len = folder.len;
        memcpy(w->request_arg, arg.data, arg.len);
        w->request_arg_len = arg.len;
        memcpy(w->request_target, target.data, target.len);
        w->request_target_len = target.len;
        u32 posted = atomic_load_u32(&w->posted) + 1;
        atomic_store_u32(&w->posted, posted ? posted : 1);   // 0 means "none taken yet"
    }
    git_unlock(w);
    if (!keep) platform_semaphore_signal(&w->wake, 1);
    return 1;
}

b32 git_worker_post(GitWorker* w, u32 op, String folder, String arg) {
    if (op == GIT_OP_CLONE) return 0;
    return git_worker_post_request(w, op, folder, arg, str_make("", 0));
}

b32 git_worker_post_clone(GitWorker* w, String folder, String url, String target) {
    return git_worker_post_request(w, GIT_OP_CLONE, folder, url, target);
}

u32 git_worker_take_progress(GitWorker* w, char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    if (!w->started) return 0;
    git_lock(w);
    u32 n = MIN((u32)strlen(w->progress), capacity - 1);
    memcpy(out, w->progress, n);
    out[n] = 0;
    git_unlock(w);
    return n;
}

void git_worker_cancel(GitWorker* w) {
    if (!w->started) return;
    atomic_store_u32(&w->cancelled, atomic_load_u32(&w->posted));
    git_process_lock(w);
    if (atomic_load_u32(&w->process_live)) platform_process_kill(&w->process);
    git_process_unlock(w);
}

b32 git_worker_busy(GitWorker* w) {
    if (!w->started) return 0;
    u32 posted = atomic_load_u32(&w->posted);
    u32 taken = atomic_load_u32(&w->taken);
    return posted != taken || atomic_load_u32(&w->running_op) != GIT_OP_NONE;
}

b32 git_worker_take(GitWorker* w, u32* version, GitState* state, GitReport* report) {
    if (!w->started) return 0;
    git_lock(w);
    b32 changed = w->version != *version;
    if (changed) {
        memcpy(state, &w->result, sizeof(*state));
        *report = w->report;
        *version = w->version;
    }
    git_unlock(w);
    return changed;
}

u32 git_worker_take_output(GitWorker* w, char* out, u32 capacity, u32* dropped) {
    *dropped = 0;
    if (!w->started) return 0;
    git_lock(w);
    u32 n = MIN(capacity, w->output_len);
    memcpy(out, w->output, n);
    memmove(w->output, w->output + n, w->output_len - n);
    w->output_len -= n;
    *dropped = w->output_dropped;
    w->output_dropped = 0;
    git_unlock(w);
    return n;
}

u32 git_worker_post_read(GitWorker* w, String path) {
    if (!w->started || !path.len || path.len >= sizeof(w->read_request)) return 0;
    git_lock(w);
    memcpy(w->read_request, path.data, path.len);
    w->read_request_len = path.len;
    if (!++w->read_posted) ++w->read_posted;
    u32 request = w->read_posted;
    git_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return request;
}

b32 git_worker_take_read(GitWorker* w, u32 request, void (*take)(void* user, String text, b32 ok), void* user) {
    if (!w->started || !request) return 0;
    git_lock(w);
    b32 answered = w->read_answered == request;
    if (answered) {
        take(user, str_make(w->read_text, w->read_len), w->read_ok);
        w->read_answered = 0;
    }
    git_unlock(w);
    return answered;
}

b32 git_worker_take_diff(GitWorker* w, u32 slot, u32* version, GitDiffList* out) {
    if (!w->started || slot >= GIT_DIFF_SLOTS) return 0;
    git_lock(w);
    GitDiffSlot* from = &w->diffs[slot];
    u32 now = atomic_load_u32(&from->version);
    b32 changed = now != 0 && now != *version;
    if (changed) {
        // Only what is in use: the header, the used rows and the used paths.
        GitDiffList* d = &from->list;
        memcpy(out->base, d->base, sizeof(out->base));
        out->base_len = d->base_len;
        out->file_count = d->file_count;
        out->dropped = d->dropped;
        out->truncated = d->truncated;
        out->total_adds = d->total_adds;
        out->total_dels = d->total_dels;
        u32 n = d->file_count;
        memcpy(out->path_start, d->path_start, n * sizeof(d->path_start[0]));
        memcpy(out->path_len, d->path_len, n * sizeof(d->path_len[0]));
        memcpy(out->text_start, d->text_start, n * sizeof(d->text_start[0]));
        memcpy(out->text_len, d->text_len, n * sizeof(d->text_len[0]));
        memcpy(out->adds, d->adds, n * sizeof(d->adds[0]));
        memcpy(out->dels, d->dels, n * sizeof(d->dels[0]));
        memcpy(out->flags, d->flags, n * sizeof(d->flags[0]));
        memcpy(out->orig_start, d->orig_start, n * sizeof(d->orig_start[0]));
        memcpy(out->orig_len, d->orig_len, n * sizeof(d->orig_len[0]));
        memcpy(out->paths, d->paths, d->paths_used);
        out->paths_used = d->paths_used;
        *version = now;
    }
    git_unlock(w);
    return changed;
}

b32 git_worker_diff_text(GitWorker* w, u32 slot, u32 version, u32 file, void (*take)(void* user, String text),
                         void* user) {
    if (!w->started || !version || slot >= GIT_DIFF_SLOTS) return 0;
    git_lock(w);
    GitDiffSlot* from = &w->diffs[slot];
    const GitDiffList* d = &from->list;
    b32 ok = atomic_load_u32(&from->version) == version && file < d->file_count &&
             (u64)d->text_start[file] + d->text_len[file] <= from->text_len;
    if (ok) take(user, str_make(from->text + d->text_start[file], d->text_len[file]));
    git_unlock(w);
    return ok;
}
