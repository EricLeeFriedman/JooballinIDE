// solution_cmake.cpp - the targets of an opened folder's CMake files (see
// solution_parse_cmake in solution.h).
//
// This is not CMake: it reads the commands that declare targets and the
// variables their names are built from, which is what the toolbar needs to
// list, build and start them. CMake itself configures and builds them
// (build_cmake.cpp). Every read is bounded: files, their size and all of
// them together, the depth of add_subdirectory, the variables, the length
// of a value and all of them together, and the arguments looked at. What
// runs out leaves the rest unknown (and says so), never the arena full.
#include "solution/solution.h"
#include "base/hash.h"
#include "base/platform.h"
#include "base/text.h"

#define CMAKE_MAX_DEPTH 32          // nested add_subdirectory
#define CMAKE_MAX_FILES 4096        // CMakeLists.txt files read
#define CMAKE_MAX_FILE_BYTES MB(4)  // a larger CMakeLists.txt is not read
#define CMAKE_MAX_VARIABLES 8192
#define CMAKE_MAX_ARGS 16           // the arguments of a command looked at
#define CMAKE_MAX_EXPANSION 8       // nested ${...}
#define CMAKE_MAX_VALUE KB(64)      // a longer expansion is not known
#define CMAKE_MAX_READ MB(32)       // the CMake files read (x4), at most (and a quarter of the scratch left)
#define CMAKE_MAX_VALUES MB(8)      // the values made, at most (and an eighth of the scratch left)

struct CmakeVar {
    String name;
    String value;
    b32    unresolved;   // unset, or built from what is not known
};

struct CmakeArg {
    String value;
    b32    unresolved;
};

struct CmakeParse {
    Solution* sol;
    Memory*   memory;
    Arena*    temp;       // file contents, values (until the parse ends)
    CmakeVar* vars;
    u32       var_count;
    u32       files;
    u64       read_left;  // bytes of CMake files that may still be read
    u64       values_left;// bytes of values that may still be made
    StrMap    targets;    // target name -> project, for duplicates
    b32       full;       // a capacity ran out: the targets are partial
};

// *out = a + b + c in `temp`, when the result is no longer than
// CMAKE_MAX_VALUE and fits what is left for values. Else returns 0 with
// *out "" and *unresolved set: the value is not known (and the parse is
// marked full).
static b32 cmake_concat3(CmakeParse* cp, String a, String b, String c, String* out, b32* unresolved) {
    u64 total = (u64)a.len + b.len + c.len;
    String joined = total <= CMAKE_MAX_VALUE && total + 1 <= cp->values_left ? str_concat3(cp->temp, a, b, c)
                                                                               : str_make("", 0);
    if (joined.len != total || (total && !joined.data)) {
        *out = str_make("", 0);
        *unresolved = 1;
        cp->full = 1;
        return 0;
    }
    cp->values_left -= total + 1;
    *out = joined;
    return 1;
}

static b32 cmake_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static CmakeVar* cmake_find(CmakeParse* cp, String name) {
    for (u32 i = cp->var_count; i > 0; --i) {
        if (cp->vars[i - 1].name == name) return &cp->vars[i - 1];
    }
    return 0;
}

static void cmake_set(CmakeParse* cp, String name, String value, b32 unresolved) {
    if (name.len == 0) return;
    if (cp->var_count >= CMAKE_MAX_VARIABLES) {
        cp->full = 1;
        return;
    }
    CmakeVar* var = &cp->vars[cp->var_count++];
    var->name = name;
    var->value = value;
    var->unresolved = unresolved;
}

// Expands ${NAME} references (nested ones too). A reference to a variable
// that is not known, $ENV{} and $CACHE{} make the result unresolved.
static String cmake_expand(CmakeParse* cp, String text, b32* unresolved, u32 depth) {
    if (str_find_char(text, '$', 0) == INVALID_INDEX) return text;
    if (depth >= CMAKE_MAX_EXPANSION) {
        *unresolved = 1;
        return text;
    }
    // The expansion is built piece by piece in `temp`; most text has at most
    // a couple of references.
    String out = str_make("", 0);
    u32 at = 0, copied = 0;
    while (at < text.len) {
        u32 dollar = str_find_char(text, '$', at);
        if (dollar == INVALID_INDEX) break;
        u32 open = dollar + 1;
        while (open < text.len && cmake_ident_char(text.data[open])) ++open;   // $ENV{, $CACHE{
        if (open >= text.len || text.data[open] != '{') {
            at = dollar + 1;
            continue;
        }
        b32 plain = open == dollar + 1;
        // The matching '}', counting nested "${".
        u32 level = 1, close = open + 1;
        while (close < text.len && level) {
            if (text.data[close] == '{') ++level;
            else if (text.data[close] == '}') --level;
            if (level) ++close;
        }
        if (level) {   // no '}': CMake rejects it; keep the text
            *unresolved = 1;
            break;
        }
        String inner = str_make(text.data + open + 1, close - open - 1);
        String value = str_make("", 0);
        if (plain) {
            String name = cmake_expand(cp, inner, unresolved, depth + 1);
            CmakeVar* var = cmake_find(cp, name);
            if (var && !var->unresolved) value = var->value;
            else *unresolved = 1;
        } else {
            *unresolved = 1;
        }
        if (!cmake_concat3(cp, out, str_make(text.data + copied, dollar - copied), value, &out, unresolved)) return out;
        at = close + 1;
        copied = at;
    }
    if (copied == 0) return text;
    cmake_concat3(cp, out, str_make(text.data + copied, text.len - copied), str_make("", 0), &out, unresolved);
    return out;
}

// "[[" "[=[" ... at text[at] == '['; the number of '=' in *level.
static b32 cmake_bracket_open(String text, u32 at, u32* level) {
    u32 i = at + 1;
    while (i < text.len && text.data[i] == '=') ++i;
    if (i >= text.len || text.data[i] != '[') return 0;
    *level = i - at - 1;
    return 1;
}

// Skips a bracket argument or comment opened at text[*at] with `level`
// '='s; leaves *at after its close (or at the end).
static String cmake_bracket_skip(String text, u32* at, u32 level) {
    u32 start = *at + level + 2;
    if (start < text.len && text.data[start] == '\n') ++start;   // a first newline is not content
    for (u32 i = start; i < text.len; ++i) {
        if (text.data[i] != ']') continue;
        u32 j = i + 1, eq = 0;
        while (j < text.len && text.data[j] == '=') ++j, ++eq;
        if (eq == level && j < text.len && text.data[j] == ']') {
            *at = j + 1;
            return str_make(text.data + start, i - start);
        }
    }
    *at = text.len;
    return str_make(text.data + start, text.len - start);
}

static void cmake_skip_comment(String text, u32* at) {
    u32 level = 0;
    if (*at + 1 < text.len && text.data[*at + 1] == '[' && cmake_bracket_open(text, *at + 1, &level)) {
        ++*at;
        cmake_bracket_skip(text, at, level);
        return;
    }
    while (*at < text.len && text.data[*at] != '\n') ++*at;
}

static void cmake_push_arg(CmakeArg* args, u32* count, String value, b32 unresolved) {
    if (*count >= CMAKE_MAX_ARGS) return;
    args[*count].value = value;
    args[*count].unresolved = unresolved;
    ++*count;
}

// Decodes the escapes of a quoted or unquoted argument (\" \\ \n \t \;
// and the rest as themselves). "\;" stays, so that a list splits only at
// unescaped ';'.
static String cmake_unescape(Arena* arena, String raw) {
    if (str_find_char(raw, '\\', 0) == INVALID_INDEX) return raw;
    char* out = (char*)arena_push(arena, (u64)raw.len + 1, 1);
    if (!out) return raw;
    u32 len = 0;
    for (u32 i = 0; i < raw.len; ++i) {
        char c = raw.data[i];
        if (c == '\\' && i + 1 < raw.len) {
            char e = raw.data[++i];
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == ';') { out[len++] = '\\'; c = ';'; }
            else c = e;
        }
        out[len++] = c;
    }
    out[len] = 0;
    return str_make(out, len);
}

// Reads the arguments of the command whose '(' is at text[*at]. Unquoted
// arguments are split into list elements at ';'. Leaves *at after the ')'.
static u32 cmake_arguments(CmakeParse* cp, String text, u32* at, CmakeArg* args) {
    u32 count = 0;
    u32 depth = 1;
    u32 i = *at + 1;
    while (i < text.len && depth) {
        char c = text.data[i];
        if (char_is_space(c)) { ++i; continue; }
        if (c == '#') { cmake_skip_comment(text, &i); continue; }
        if (c == '(') { ++depth; ++i; continue; }
        if (c == ')') { --depth; ++i; continue; }
        if (c == '"') {
            u32 start = ++i;
            while (i < text.len && text.data[i] != '"') i += text.data[i] == '\\' ? 2 : 1;
            if (i > text.len) i = text.len;
            String raw = str_make(text.data + start, i - start);
            if (i < text.len) ++i;
            b32 unresolved = 0;
            String value = cmake_expand(cp, cmake_unescape(cp->temp, raw), &unresolved, 0);
            cmake_push_arg(args, &count, value, unresolved);
            continue;
        }
        u32 level = 0;
        if (c == '[' && cmake_bracket_open(text, i, &level)) {
            String raw = cmake_bracket_skip(text, &i, level);
            cmake_push_arg(args, &count, raw, 0);
            continue;
        }
        u32 start = i;
        while (i < text.len) {
            char d = text.data[i];
            if (char_is_space(d) || d == '(' || d == ')' || d == '#' || d == '"') break;
            i += d == '\\' ? 2 : 1;
        }
        if (i > text.len) i = text.len;
        b32 unresolved = 0;
        String value = cmake_expand(cp, cmake_unescape(cp->temp, str_make(text.data + start, i - start)), &unresolved, 0);
        // An unquoted list is several arguments. One that is empty because
        // of what is not known holds its place (CMake would drop it, but
        // what it stands for is not known).
        if (value.len == 0 && unresolved) cmake_push_arg(args, &count, value, 1);
        u32 from = 0;
        for (u32 k = 0; k <= value.len; ++k) {
            b32 split = k == value.len || (value.data[k] == ';' && (k == 0 || value.data[k - 1] != '\\'));
            if (!split) continue;
            if (k > from) cmake_push_arg(args, &count, str_make(value.data + from, k - from), unresolved);
            from = k + 1;
        }
    }
    *at = i;
    return count;
}

static b32 cmake_is(String a, const char* b) {
    return str_eq_nocase(a, str_cstr(b));
}

static void cmake_add_target(CmakeParse* cp, CmakeArg name, String lists, String dir, b32 program) {
    Solution* sol = cp->sol;
    if (name.unresolved || name.value.len == 0 || str_find_char(name.value, '$', 0) != INVALID_INDEX) return;
    // Declared again (another branch of an if): a program wins. The map
    // ignores case; target names do not, so a match is checked.
    u32 seen = strmap_get(&cp->targets, name.value);
    if (seen < sol->project_count && sol->projects[seen].name == name.value) {
        if (program) sol->projects[seen].flags |= PROJECT_FLAG_PROGRAM;
        return;
    }
    String copy = str_copy(&cp->memory->strings, name.value);
    if (copy.len != name.value.len) {
        cp->full = 1;
        return;
    }
    u32 index = solution_add_project(sol, cp->memory, copy, copy, STR(""), STR(""), INVALID_INDEX);
    if (index == INVALID_INDEX) {
        cp->full = 1;
        return;
    }
    Project* p = &sol->projects[index];
    p->kind = PROJECT_KIND_CMAKE;
    p->abs_path = lists;
    p->dir = dir;
    p->flags = PROJECT_FLAG_LOADED | (program ? (u32)PROJECT_FLAG_PROGRAM : 0u);
    ++sol->cmake_target_count;
    if (seen == INVALID_INDEX) strmap_insert(&cp->targets, copy, index);
}

static b32 cmake_parse_dir(CmakeParse* cp, String dir, u32 depth);

static void cmake_parse_text(CmakeParse* cp, String text, String lists, String dir, u32 depth) {
    CmakeArg args[CMAKE_MAX_ARGS];
    memset(args, 0, sizeof(args));
    u32 skipping = 0;   // nested function/macro definitions being skipped
    u32 at = 0;
    while (at < text.len) {
        char c = text.data[at];
        if (char_is_space(c)) { ++at; continue; }
        if (c == '#') { cmake_skip_comment(text, &at); continue; }
        if (!cmake_ident_char(c)) {
            while (at < text.len && text.data[at] != '\n') ++at;
            continue;
        }
        u32 start = at;
        while (at < text.len && cmake_ident_char(text.data[at])) ++at;
        String command = str_make(text.data + start, at - start);
        while (at < text.len && (text.data[at] == ' ' || text.data[at] == '\t')) ++at;
        if (at >= text.len || text.data[at] != '(') continue;
        if (skipping) {
            // Arguments are not expanded in a body that is not run.
            u32 level = 1;
            ++at;
            while (at < text.len && level) {
                char d = text.data[at];
                if (d == '"') {
                    ++at;
                    while (at < text.len && text.data[at] != '"') at += text.data[at] == '\\' ? 2 : 1;
                } else if (d == '#') {
                    cmake_skip_comment(text, &at);
                    continue;
                } else if (d == '(') {
                    ++level;
                } else if (d == ')') {
                    --level;
                }
                ++at;
            }
            if (cmake_is(command, "function") || cmake_is(command, "macro")) ++skipping;
            else if (cmake_is(command, "endfunction") || cmake_is(command, "endmacro")) --skipping;
            continue;
        }
        ArenaMark mark = arena_mark(cp->temp);
        u32 count = cmake_arguments(cp, text, &at, args);
        b32 keep = 0;   // the arguments' memory is still referred to
        if (cmake_is(command, "function") || cmake_is(command, "macro")) {
            skipping = 1;
        } else if (cmake_is(command, "set") && count >= 1 && !args[0].unresolved) {
            u32 end = count;
            b32 parent = 0;
            for (u32 i = 1; i < count; ++i) {
                if (args[i].value == STR("PARENT_SCOPE")) { end = i; parent = 1; break; }
                if (args[i].value == STR("CACHE")) { end = i; break; }
            }
            if (!parent) {
                String value = str_make("", 0);
                b32 unresolved = 0;
                for (u32 i = 1; i < end; ++i) {
                    if (i == 1) value = args[i].value;
                    else if (!cmake_concat3(cp, value, STR(";"), args[i].value, &value, &unresolved)) break;
                    unresolved |= args[i].unresolved;
                }
                // set(VAR) unsets it.
                cmake_set(cp, args[0].value, value, unresolved || end <= 1);
                keep = 1;
            }
        } else if (cmake_is(command, "unset") && count >= 1 && !args[0].unresolved) {
            cmake_set(cp, args[0].value, str_make("", 0), 1);
            keep = 1;
        } else if (cmake_is(command, "project") && count >= 1 && !args[0].unresolved) {
            cmake_set(cp, STR("PROJECT_NAME"), args[0].value, 0);
            cmake_set(cp, STR("PROJECT_SOURCE_DIR"), dir, 0);
            CmakeVar* top = cmake_find(cp, STR("CMAKE_PROJECT_NAME"));
            if (!top || top->unresolved) cmake_set(cp, STR("CMAKE_PROJECT_NAME"), args[0].value, 0);
            keep = 1;
        } else if (cmake_is(command, "add_executable") && count >= 1) {
            b32 skip = count >= 2 && (args[1].value == STR("IMPORTED") || args[1].value == STR("ALIAS")) ? 1 : 0;
            if (!skip) cmake_add_target(cp, args[0], lists, dir, 1);
        } else if (cmake_is(command, "add_library") && count >= 1) {
            b32 skip = 0;
            for (u32 i = 1; i < count && i < 3; ++i) {
                String v = args[i].value;
                if (v == STR("IMPORTED") || v == STR("ALIAS") || v == STR("INTERFACE")) skip = 1;
            }
            if (!skip) cmake_add_target(cp, args[0], lists, dir, 0);
        } else if (cmake_is(command, "add_custom_target") && count >= 1) {
            cmake_add_target(cp, args[0], lists, dir, 0);
        } else if (cmake_is(command, "add_subdirectory") && count >= 1 && !args[0].unresolved && args[0].value.len) {
            String sub = path_join_normalize(cp->temp, dir, args[0].value, PATH_SEP);
            // A directory's variables are its own: what it sets is dropped
            // when it ends (the paths of the parent's are restored too).
            u32 vars = cp->var_count;
            if (sub.len && depth + 1 < CMAKE_MAX_DEPTH) cmake_parse_dir(cp, sub, depth + 1);
            else cp->full = 1;
            cp->var_count = vars;
            keep = 1;   // `sub` is held by the targets the directory added
        }
        if (!keep) arena_restore(mark);
    }
}

// Reads <dir>/CMakeLists.txt. Returns 0 when it cannot be read.
static b32 cmake_parse_dir(CmakeParse* cp, String dir, u32 depth) {
    if (cp->files >= CMAKE_MAX_FILES) {
        cp->full = 1;
        return 0;
    }
    Memory* memory = cp->memory;
    String lists = path_join_normalize(&memory->strings, dir, STR("CMakeLists.txt"), PATH_SEP);
    String persistent_dir = path_directory(lists);
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    String raw = str_make("", 0);
    if (!lists.len || !platform_file_info(cp->temp, lists, &info)) {
        if (depth > 0) {
            solution_add_diagnostic(cp->sol, memory, STR("CMake: unable to read "), lists, STR(""));
        }
        return 0;
    }
    // The file, its decoding (UTF-16 may double it) and the unescaped
    // arguments of its commands (no longer than it).
    u64 need = info.size * 4 + 64;
    if (info.size > CMAKE_MAX_FILE_BYTES || need > cp->read_left ||
        !platform_read_file(cp->temp, cp->temp, lists, &raw)) {
        cp->full = 1;
        return 0;
    }
    cp->read_left -= need;
    ++cp->files;
    String text = text_decode_to_utf8(cp->temp, raw);
    cmake_set(cp, STR("CMAKE_CURRENT_SOURCE_DIR"), persistent_dir, 0);
    cmake_set(cp, STR("CMAKE_CURRENT_LIST_DIR"), persistent_dir, 0);
    cmake_parse_text(cp, text, lists, persistent_dir, depth);
    return 1;
}

b32 solution_parse_cmake(Solution* sol, Memory* memory, String dir) {
    ArenaMark mark = arena_mark(&memory->scratch);
    CmakeParse cp;
    memset(&cp, 0, sizeof(cp));
    cp.sol = sol;
    cp.memory = memory;
    cp.temp = &memory->scratch;
    cp.vars = ARENA_PUSH_ARRAY_NOZERO(&memory->scratch, CmakeVar, CMAKE_MAX_VARIABLES);
    b32 ok = cp.vars != 0 && strmap_init(&cp.targets, &memory->scratch, sol->capacity.projects);
    // What the parse may take of the scratch arena: never all of it.
    u64 left = arena_remaining(&memory->scratch);
    cp.read_left = MIN((u64)CMAKE_MAX_READ, left / 4);
    cp.values_left = MIN((u64)CMAKE_MAX_VALUES, left / 8);
    if (ok) {
        String root = path_join_normalize(&memory->strings, dir, STR(""), PATH_SEP);
        cmake_set(&cp, STR("CMAKE_SOURCE_DIR"), root, 0);
        ok = cmake_parse_dir(&cp, root, 0);
    }
    if (ok) {
        static const char* const configurations[] = { "Debug", "Release", "RelWithDebInfo", "MinSizeRel" };
        for (u32 i = 0; i < ARRAY_COUNT(configurations); ++i) {
            solution_add_config(sol, str_cstr(configurations[i]), STR("x64"));
        }
        if (cp.full) {
            solution_add_diagnostic(sol, memory, STR("CMake: the CMake files are too large or too deeply nested; "),
                                    STR("some targets may be missing."), STR(""));
        }
    }
    arena_restore(mark);
    return ok;
}
