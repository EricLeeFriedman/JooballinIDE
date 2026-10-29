// build_eval.cpp - NMake projects: the static MSBuild property evaluation
// that finds a Makefile project's command lines, and the scripts they run
// from (see build.h).
#include "ide/build.h"
#include "base/text.h"
#include "base/xml.h"

// ---------------------------------------------------------------------------
// Values.

static b32 eval_is_name_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static b32 eval_is_name_char(char c) {
    return eval_is_name_start(c) || (c >= '0' && c <= '9') || c == '-';
}

static b32 eval_is_name(String s) {
    if (s.len == 0 || !eval_is_name_start(s.data[0])) return 0;
    for (u32 i = 1; i < s.len; ++i) {
        if (!eval_is_name_char(s.data[i])) return 0;
    }
    return 1;
}

static b32 eval_is_escaped(char c) {
    return c == '%' || c == '$' || c == '@' || c == ';' || c == '\'';
}

// MSBuild keeps values escaped: %XX for characters that would expand or
// separate. Text that is not from a project file (paths, the environment)
// is escaped before it becomes a value.
static String eval_escape(Arena* arena, String text) {
    u32 extra = 0;
    for (u32 i = 0; i < text.len; ++i) extra += eval_is_escaped(text.data[i]) ? 2 : 0;
    if (extra == 0) return str_copy(arena, text);
    char* out = (char*)arena_push(arena, (u64)text.len + extra + 1, 1);
    if (!out) return str_make("", 0);
    static const char hex[] = "0123456789ABCDEF";
    u32 len = 0;
    for (u32 i = 0; i < text.len; ++i) {
        char c = text.data[i];
        if (eval_is_escaped(c)) {
            out[len++] = '%';
            out[len++] = hex[(u8)c >> 4];
            out[len++] = hex[(u8)c & 15];
        } else {
            out[len++] = c;
        }
    }
    out[len] = 0;
    return str_make(out, len);
}

static u32 eval_hex(char c) {
    if (c >= '0' && c <= '9') return (u32)(c - '0');
    if (c >= 'a' && c <= 'f') return (u32)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (u32)(c - 'A' + 10);
    return 16;
}

static String eval_unescape(Arena* arena, String s) {
    if (str_find_char(s, '%', 0) == INVALID_INDEX) return s;
    char* out = (char*)arena_push(arena, (u64)s.len + 1, 1);
    if (!out) return str_make("", 0);
    u32 len = 0;
    for (u32 i = 0; i < s.len; ++i) {
        u32 high = i + 2 < s.len ? eval_hex(s.data[i + 1]) : 16;
        u32 low = i + 2 < s.len ? eval_hex(s.data[i + 2]) : 16;
        if (s.data[i] == '%' && high < 16 && low < 16) {
            out[len++] = (char)((high << 4) | low);
            i += 2;
        } else {
            out[len++] = s.data[i];
        }
    }
    out[len] = 0;
    return str_make(out, len);
}

// The length of the reference starting at text[at] ("$(" or "@("), with
// nested parentheses and quoted text; 0 when it never closes.
static u32 eval_reference_length(String text, u32 at) {
    u32 depth = 0;
    char quote = 0;
    for (u32 i = at + 1; i < text.len; ++i) {
        char c = text.data[i];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"' || c == '`') {
            quote = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')' && --depth == 0) {
            return i + 1 - at;
        }
    }
    return 0;
}

// The first $(...) or @(...) an expanded value still holds.
static String eval_first_reference(String value) {
    for (u32 i = 0; i + 1 < value.len; ++i) {
        if ((value.data[i] == '$' || value.data[i] == '@') && value.data[i + 1] == '(') {
            u32 n = eval_reference_length(value, i);
            return str_make(value.data + i, n ? n : value.len - i);
        }
    }
    return str_make("", 0);
}

// ---------------------------------------------------------------------------
// Properties.

static BuildProperty* eval_find(BuildEvaluation* e, String name) {
    for (u32 i = 0; i < e->count; ++i) {
        if (str_eq_nocase(e->properties[i].name, name)) return &e->properties[i];
    }
    return 0;
}

// `name` and `value` must outlive the evaluation (they live in its arena or
// are literals). Global and reserved properties change only when `force`.
static void eval_set(BuildEvaluation* e, String name, String value, b32 fixed, b32 force) {
    BuildProperty* p = eval_find(e, name);
    if (p) {
        if (!p->fixed || force) p->value = value;
        return;
    }
    if (e->count == BUILD_EVAL_PROPERTIES) {
        e->truncated = 1;
        return;
    }
    p = &e->properties[e->count++];
    p->name = name;
    p->value = value;
    p->fixed = fixed;
}

static void eval_set_text(BuildEvaluation* e, const char* name, String text, b32 fixed) {
    eval_set(e, str_cstr(name), eval_escape(e->arena, text), fixed, 1);
}

// A defined property, else an environment variable (which MSBuild makes a
// property).
static b32 eval_lookup(BuildEvaluation* e, String name, String* value) {
    BuildProperty* p = eval_find(e, name);
    if (p) {
        *value = p->value;
        return 1;
    }
    char cname[128];
    if (name.len >= sizeof(cname)) return 0;
    memcpy(cname, name.data, name.len);
    cname[name.len] = 0;
    String text;
    if (!platform_environment(e->arena, e->scratch, cname, &text)) return 0;
    *value = eval_escape(e->arena, text);
    eval_set(e, str_copy(e->arena, name), *value, 0, 0);
    return 1;
}

// Expands $(Name) references. An undefined name is "" in conditions, as in
// MSBuild; elsewhere it stays as written, like property functions always
// do, so that a value needing what only MSBuild knows is seen to be
// incomplete. *complete (may be null) is cleared when something stayed.
static String eval_expand(BuildEvaluation* e, String text, b32 condition, b32* complete) {
    if (str_find(text, STR("$("), 0) == INVALID_INDEX) return text;
    char* out = 0;
    u32 len = 0;
    for (u32 pass = 0; pass < 2; ++pass) {
        len = 0;
        u32 i = 0;
        while (i < text.len) {
            u32 at = str_find(text, STR("$("), i);
            u32 n = at == INVALID_INDEX ? 0 : eval_reference_length(text, at);
            if (n == 0) at = text.len;
            if (out) memcpy(out + len, text.data + i, at - i);
            len += at - i;
            if (n == 0) break;
            String name = str_trim(str_make(text.data + at + 2, n - 3));
            String value = str_make("", 0);
            b32 simple = eval_is_name(name);
            if (!(simple && eval_lookup(e, name, &value)) && !(simple && condition)) {
                value = str_make(text.data + at, n);
                if (complete) *complete = 0;
            }
            if (out) memcpy(out + len, value.data, value.len);
            len += value.len;
            i = at + n;
        }
        if (pass == 0) {
            out = (char*)arena_push(e->arena, (u64)len + 1, 1);
            if (!out) {
                e->truncated = 1;
                return str_make("", 0);
            }
        }
    }
    out[len] = 0;
    return str_make(out, len);
}

// ---------------------------------------------------------------------------
// Conditions: what project files write. ==, != and (for numbers and
// versions) <, >, <=, >= between quoted or bare operands; Exists(),
// HasTrailingSlash(); !, and, or, parentheses. Anything else is false.

struct EvalCondition {
    BuildEvaluation* e;
    String text;
    String dir;     // relative paths in Exists()
    u32    at;
    u32    depth;
    b32    error;
};

static void cond_space(EvalCondition* c) {
    while (c->at < c->text.len && char_is_space(c->text.data[c->at])) ++c->at;
}

static b32 cond_peek(EvalCondition* c, const char* token) {
    cond_space(c);
    String t = str_cstr(token);
    return c->at + t.len <= c->text.len && memcmp(c->text.data + c->at, t.data, t.len) == 0;
}

static b32 cond_keyword(EvalCondition* c, const char* word) {
    cond_space(c);
    String w = str_cstr(word);
    if (c->at + w.len > c->text.len || !str_eq_nocase(str_make(c->text.data + c->at, w.len), w)) return 0;
    if (c->at + w.len < c->text.len && eval_is_name_char(c->text.data[c->at + w.len])) return 0;
    c->at += w.len;
    return 1;
}

// A quoted string, a property reference or a bare word, expanded and
// unescaped.
static String cond_operand(EvalCondition* c) {
    cond_space(c);
    String text = c->text;
    u32 start = c->at, end = c->at;
    if (start < text.len && text.data[start] == '\'') {
        u32 close = str_find_char(text, '\'', start + 1);
        if (close == INVALID_INDEX) {
            c->error = 1;
            return str_make("", 0);
        }
        ++start;
        end = close;
        c->at = close + 1;
    } else if (start + 1 < text.len && text.data[start] == '$' && text.data[start + 1] == '(') {
        u32 n = eval_reference_length(text, start);
        if (n == 0) {
            c->error = 1;
            return str_make("", 0);
        }
        end = start + n;
        c->at = end;
    } else {
        while (end < text.len && !char_is_space(text.data[end]) && !str_contains_char(STR("=!<>()'"), text.data[end])) {
            ++end;
        }
        if (end == start) {
            c->error = 1;
            return str_make("", 0);
        }
        c->at = end;
    }
    b32 complete = 1;
    String value = eval_expand(c->e, str_make(text.data + start, end - start), 1, &complete);
    if (!complete) c->error = 1;
    return str_trim(eval_unescape(c->e->arena, value));
}

// "17.0", "10.0.19041.0", "3": up to eight numeric parts.
static b32 cond_version(String s, u64* parts, u32* count) {
    *count = 0;
    if (s.len == 0) return 0;
    u32 i = 0;
    while (i < s.len) {
        if (*count == 8 || s.data[i] < '0' || s.data[i] > '9') return 0;
        u64 value = 0;
        while (i < s.len && s.data[i] >= '0' && s.data[i] <= '9') value = value * 10 + (u64)(s.data[i++] - '0');
        parts[(*count)++] = value;
        if (i < s.len && (s.data[i] != '.' || i + 1 == s.len)) return 0;
        if (i < s.len) ++i;
    }
    return 1;
}

static b32 cond_or(EvalCondition* c);

static b32 cond_primary(EvalCondition* c) {
    cond_space(c);
    if (cond_peek(c, "(")) {
        ++c->at;
        b32 value = cond_or(c);
        if (!cond_peek(c, ")")) c->error = 1;
        else ++c->at;
        return value;
    }
    // Functions: a name followed by '('.
    u32 name_end = c->at;
    while (name_end < c->text.len && eval_is_name_char(c->text.data[name_end])) ++name_end;
    String name = str_make(c->text.data + c->at, name_end - c->at);
    u32 after = name_end;
    while (after < c->text.len && char_is_space(c->text.data[after])) ++after;
    if (name.len && after < c->text.len && c->text.data[after] == '(') {
        c->at = after + 1;
        String arg = cond_operand(c);
        if (!cond_peek(c, ")")) c->error = 1;
        else ++c->at;
        if (str_eq_nocase(name, STR("Exists"))) {
            if (arg.len == 0) return 0;
            String path = path_join_normalize(c->e->arena, c->dir, arg, PATH_SEP);
            return platform_file_exists(c->e->scratch, path) || platform_directory_exists(c->e->scratch, path);
        }
        if (str_eq_nocase(name, STR("HasTrailingSlash"))) return arg.len && char_is_sep(arg.data[arg.len - 1]);
        c->error = 1;
        return 0;
    }
    String a = cond_operand(c);
    static const char* const ops[] = { "==", "!=", "<=", ">=", "<", ">" };
    u32 op = ARRAY_COUNT(ops);
    for (u32 i = 0; i < ARRAY_COUNT(ops) && op == ARRAY_COUNT(ops); ++i) {
        if (cond_peek(c, ops[i])) op = i;
    }
    if (op == ARRAY_COUNT(ops)) {
        if (str_eq_nocase(a, STR("true")) || str_eq_nocase(a, STR("on")) || str_eq_nocase(a, STR("yes"))) return 1;
        if (!str_eq_nocase(a, STR("false")) && !str_eq_nocase(a, STR("off")) && !str_eq_nocase(a, STR("no"))) c->error = 1;
        return 0;
    }
    c->at += str_cstr(ops[op]).len;
    String b = cond_operand(c);
    if (op == 0) return str_eq_nocase(a, b);
    if (op == 1) return !str_eq_nocase(a, b);
    u64 x[8], y[8];
    u32 xn, yn;
    if (!cond_version(a, x, &xn) || !cond_version(b, y, &yn)) {
        c->error = 1;
        return 0;
    }
    s32 order = 0;
    for (u32 i = 0; i < MAX(xn, yn) && order == 0; ++i) {
        u64 p = i < xn ? x[i] : 0, q = i < yn ? y[i] : 0;
        order = p < q ? -1 : p > q ? 1 : 0;
    }
    if (op == 2) return order <= 0;
    if (op == 3) return order >= 0;
    if (op == 4) return order < 0;
    return order > 0;
}

static b32 cond_unary(EvalCondition* c) {
    if (cond_peek(c, "!") && !cond_peek(c, "!=")) {
        ++c->at;
        if (++c->depth > 32) {
            c->error = 1;
            return 0;
        }
        b32 value = !cond_unary(c);
        --c->depth;
        return value;
    }
    return cond_primary(c);
}

static b32 cond_and(EvalCondition* c) {
    b32 value = cond_unary(c);
    while (!c->error && cond_keyword(c, "and")) value = cond_unary(c) && value;
    return value;
}

static b32 cond_or(EvalCondition* c) {
    if (++c->depth > 32) {
        c->error = 1;
        return 0;
    }
    b32 value = cond_and(c);
    while (!c->error && cond_keyword(c, "or")) value = cond_and(c) || value;
    --c->depth;
    return value;
}

// The element's Condition attribute; true without one.
static b32 eval_condition(BuildEvaluation* e, const XmlToken* token, String dir) {
    String raw;
    if (!xml_attr(token->attrs, STR("Condition"), &raw)) return 1;
    EvalCondition c;
    memset(&c, 0, sizeof(c));
    c.e = e;
    c.text = str_trim(xml_decode(e->arena, raw));
    c.dir = dir;
    if (c.text.len == 0) return 1;
    b32 value = cond_or(&c);
    cond_space(&c);
    return value && !c.error && c.at == c.text.len;
}

// ---------------------------------------------------------------------------
// Files.

enum EvalScope {
    EVAL_SCOPE_SKIP = 0,
    EVAL_SCOPE_PROJECT,
    EVAL_SCOPE_PROPERTIES,
    EVAL_SCOPE_IMPORTS,
    EVAL_SCOPE_CHOOSE,
    EVAL_SCOPE_WHEN,      // When or Otherwise
};

#define EVAL_MAX_DEPTH 64

// The text of the property element whose OPEN token was just returned, up
// to and including its CLOSE token.
static String eval_element_text(BuildEvaluation* e, XmlParser* parser, const XmlToken* open) {
    String result = str_make("", 0);
    if (open->self_closing) {
        xml_skip_element(parser, open);
        return result;
    }
    b32 found = 0;
    XmlToken token;
    while (xml_next(parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == open->depth) break;
        if (token.kind == XML_TOKEN_TEXT && token.depth == open->depth && !found) {
            result = token.is_cdata ? token.text : xml_decode(e->arena, token.text);
            found = 1;
        }
    }
    return str_trim(result);
}

static b32 eval_file(BuildEvaluation* e, String path, u32 imports);

static void eval_import(BuildEvaluation* e, const XmlToken* token, String dir, u32 imports) {
    String raw;
    if (imports >= BUILD_EVAL_IMPORTS || xml_attr(token->attrs, STR("Sdk"), &raw) ||
        !xml_attr(token->attrs, STR("Project"), &raw)) {
        return;
    }
    b32 complete = 1;
    String project = eval_expand(e, xml_decode(e->arena, raw), 0, &complete);
    project = str_trim(eval_unescape(e->arena, project));
    if (!complete || project.len == 0 || str_contains_char(project, '*') || str_contains_char(project, '?') ||
        str_contains_char(project, ';')) {
        return;
    }
    String path = path_join_normalize(e->arena, dir, project, PATH_SEP);
    if (platform_file_exists(e->scratch, path)) eval_file(e, path, imports + 1);
}

static b32 eval_file(BuildEvaluation* e, String path, u32 imports) {
    String raw;
    ArenaMark mark = arena_mark(e->scratch);
    b32 read = platform_read_file(e->arena, e->scratch, path, &raw);
    arena_restore(mark);
    if (!read) return 0;
    String text = text_decode_to_utf8(e->arena, raw);
    ++e->files;

    // MSBuildThisFile* describe the file being read.
    static const char* const this_file[] = {
        "MSBuildThisFileFullPath", "MSBuildThisFileDirectory", "MSBuildThisFile", "MSBuildThisFileName",
        "MSBuildThisFileExtension",
    };
    String saved[ARRAY_COUNT(this_file)];
    for (u32 i = 0; i < ARRAY_COUNT(this_file); ++i) {
        BuildProperty* p = eval_find(e, str_cstr(this_file[i]));
        saved[i] = p ? p->value : str_make("", 0);
    }
    String dir = path_directory(path);
    eval_set_text(e, this_file[0], path, 1);
    eval_set_text(e, this_file[1], str_concat(e->arena, dir, STR(PATH_SEP_STR)), 1);
    eval_set_text(e, this_file[2], path_file_name(path), 1);
    eval_set_text(e, this_file[3], path_stem(path), 1);
    eval_set_text(e, this_file[4], path_extension(path), 1);

    u8 scope[EVAL_MAX_DEPTH];
    u8 active[EVAL_MAX_DEPTH];
    u8 chosen[EVAL_MAX_DEPTH];
    memset(scope, 0, sizeof(scope));
    memset(active, 0, sizeof(active));
    memset(chosen, 0, sizeof(chosen));
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    b32 root = 0;
    while (!e->truncated && xml_next(&parser, &token)) {
        if (token.kind != XML_TOKEN_OPEN) continue;
        u32 d = token.depth;
        String name = xml_local_name(token.name);
        if (d == 1) {
            if (name != STR("Project")) break;
            root = 1;
            scope[1] = (u8)EVAL_SCOPE_PROJECT;
            active[1] = 1;
            continue;
        }
        if (!root || d >= EVAL_MAX_DEPTH) {
            xml_skip_element(&parser, &token);
            continue;
        }
        u32 parent = scope[d - 1];
        b32 on = active[d - 1];
        scope[d] = (u8)EVAL_SCOPE_SKIP;
        active[d] = 0;
        if (parent == EVAL_SCOPE_PROPERTIES) {
            String value = eval_element_text(e, &parser, &token);
            if (on && eval_condition(e, &token, dir)) eval_set(e, name, eval_expand(e, value, 0, 0), 0, 0);
            continue;
        }
        b32 container = parent == EVAL_SCOPE_PROJECT || parent == EVAL_SCOPE_WHEN;
        if (container && name == STR("PropertyGroup")) {
            scope[d] = (u8)EVAL_SCOPE_PROPERTIES;
            active[d] = (u8)(on && eval_condition(e, &token, dir));
            continue;
        }
        if (container && name == STR("Choose")) {
            scope[d] = (u8)EVAL_SCOPE_CHOOSE;
            active[d] = (u8)on;
            chosen[d] = 0;
            continue;
        }
        if (parent == EVAL_SCOPE_CHOOSE && (name == STR("When") || name == STR("Otherwise"))) {
            // The first When that holds, else Otherwise.
            b32 take = on && !chosen[d - 1] && (name == STR("Otherwise") || eval_condition(e, &token, dir));
            if (take) chosen[d - 1] = 1;
            scope[d] = (u8)EVAL_SCOPE_WHEN;
            active[d] = (u8)take;
            continue;
        }
        if (parent == EVAL_SCOPE_PROJECT && name == STR("ImportGroup")) {
            scope[d] = (u8)EVAL_SCOPE_IMPORTS;
            active[d] = (u8)(on && eval_condition(e, &token, dir));
            continue;
        }
        if ((parent == EVAL_SCOPE_PROJECT || parent == EVAL_SCOPE_IMPORTS) && name == STR("Import") && on &&
            eval_condition(e, &token, dir)) {
            eval_import(e, &token, dir, imports);
        }
        // Items, targets and the rest do not define properties.
        xml_skip_element(&parser, &token);
    }
    for (u32 i = 0; i < ARRAY_COUNT(this_file); ++i) eval_set(e, str_cstr(this_file[i]), saved[i], 1, 1);
    return root && !parser.error;
}

b32 build_evaluate(BuildEvaluation* e, Arena* arena, Arena* scratch, const BuildRequest* request) {
    memset(e, 0, sizeof(*e));
    e->arena = arena;
    e->scratch = scratch;
    e->properties = ARENA_PUSH_ARRAY(arena, BuildProperty, BUILD_EVAL_PROPERTIES);
    if (!e->properties) return 0;
    String project = str_cstr(request->project_path);
    String solution = str_cstr(request->solution_path);
    String project_dir = path_directory(project);
    // What Visual Studio passes; directories end with a separator.
    eval_set_text(e, "Configuration", str_cstr(request->configuration), 1);
    eval_set_text(e, "Platform", str_cstr(request->platform), 1);
    eval_set_text(e, "SolutionDir", str_concat(arena, path_directory(solution), STR(PATH_SEP_STR)), 1);
    eval_set_text(e, "SolutionPath", solution, 1);
    eval_set_text(e, "SolutionName", path_stem(solution), 1);
    eval_set_text(e, "SolutionFileName", path_file_name(solution), 1);
    eval_set_text(e, "SolutionExt", path_extension(solution), 1);
    // MSBuild's reserved properties.
    eval_set_text(e, "MSBuildProjectFullPath", project, 1);
    eval_set_text(e, "MSBuildProjectDirectory", project_dir, 1);
    eval_set_text(e, "MSBuildProjectFile", path_file_name(project), 1);
    eval_set_text(e, "MSBuildProjectName", path_stem(project), 1);
    eval_set_text(e, "MSBuildProjectExtension", path_extension(project), 1);
    // What Microsoft.Cpp.Default.props defines; the project may change them.
    eval_set_text(e, "ProjectDir", str_concat(arena, project_dir, STR(PATH_SEP_STR)), 0);
    eval_set_text(e, "ProjectPath", project, 0);
    eval_set_text(e, "ProjectName", path_stem(project), 0);
    eval_set_text(e, "ProjectFileName", path_file_name(project), 0);
    eval_set_text(e, "ProjectExt", path_extension(project), 0);
    if (e->truncated || !eval_file(e, project, 0)) return 0;
    // Visual Studio's per-user settings (the debugger's) are imported last.
    String user = str_concat(arena, project, STR(".user"));
    if (platform_file_exists(scratch, user)) eval_file(e, user, 0);
    return !e->truncated;
}

String build_evaluation_value(BuildEvaluation* e, String name, String* unresolved) {
    if (unresolved) *unresolved = str_make("", 0);
    BuildProperty* p = eval_find(e, name);
    if (!p) return str_make("", 0);
    if (unresolved) *unresolved = eval_first_reference(p->value);
    return eval_unescape(e->arena, p->value);
}

// ---------------------------------------------------------------------------
// Command lines.

void build_nmake_commands(BuildEvaluation* e, u32 action, BuildNmake* out) {
    memset(out, 0, sizeof(*out));
    out->makefile = str_eq_nocase(build_evaluation_value(e, STR("ConfigurationType"), 0), STR("Makefile"));
    if (!out->makefile) return;
    static const char* const names[] = { "NMakeBuildCommandLine", "NMakeReBuildCommandLine", "NMakeCleanCommandLine" };
    u32 list[2];
    if (action == BUILD_ACTION_REBUILD) {
        if (build_evaluation_value(e, str_cstr(names[1]), 0).len) {
            list[out->count++] = 1;
        } else {
            list[out->count++] = 2;
            list[out->count++] = 0;
        }
    } else {
        list[out->count++] = action == BUILD_ACTION_CLEAN ? 2 : 0;
    }
    for (u32 i = 0; i < out->count; ++i) {
        String reference;
        out->names[i] = str_cstr(names[list[i]]);
        out->commands[i] = build_evaluation_value(e, out->names[i], &reference);
        if (reference.len && out->unresolved.len == 0) {
            out->unresolved = reference;
            out->unresolved_in = out->names[i];
        }
    }
}

b32 build_evaluation_run_properties(BuildEvaluation* e, BuildRunProperties* out, String* unresolved) {
    *unresolved = str_make("", 0);
    for (u32 i = 0; i < BUILD_PROP_COUNT; ++i) {
        String reference;
        out->values[i] = build_evaluation_value(e, build_run_property_name(i), &reference);
        b32 target = i == BUILD_PROP_LOCAL_DEBUGGER_COMMAND && str_eq_nocase(out->values[i], STR("$(TargetPath)"));
        if (reference.len && !target && unresolved->len == 0) *unresolved = reference;
    }
    return unresolved->len == 0;
}

String build_script_text(Arena* arena, String command) {
#if defined(_WIN32)
    // UTF-8 for the commands and for what they print, one per line.
    String prefix = STR("chcp 65001>nul\r\n");
    String suffix = STR("\r\n");
#else
    String prefix = str_make("", 0);
    String suffix = STR("\n");
#endif
    u32 lines = 0;
    for (u32 i = 0; i < command.len; ++i) lines += command.data[i] == '\n';
    char* out = (char*)arena_push(arena, (u64)prefix.len + command.len + lines + suffix.len + 1, 1);
    if (!out) return str_make("", 0);
    memcpy(out, prefix.data, prefix.len);
    u32 len = prefix.len;
    for (u32 i = 0; i < command.len; ++i) {
        char c = command.data[i];
        if (c == '\r') continue;
#if defined(_WIN32)
        if (c == '\n') out[len++] = '\r';
#endif
        out[len++] = c;
    }
    memcpy(out + len, suffix.data, suffix.len);
    len += suffix.len;
    out[len] = 0;
    return str_make(out, len);
}

b32 build_script_command(String script, char* line, u32* length, u32 capacity) {
    u32 start = *length;
#if defined(_WIN32)
    // With /S, cmd removes the outer quotes and keeps the path's own, so
    // paths with spaces and parentheses work.
    String prefix = STR("cmd.exe /Q /D /S /C \"\"");
    b32 ok = start + 1 + prefix.len + script.len + 2 < capacity;
    if (ok) {
        if (start) line[(*length)++] = ' ';
        memcpy(line + *length, prefix.data, prefix.len);
        *length += prefix.len;
        memcpy(line + *length, script.data, script.len);
        *length += script.len;
        line[(*length)++] = '"';
        line[(*length)++] = '"';
        line[*length] = 0;
    }
#else
    b32 ok = platform_append_argument(line, length, capacity, STR("/bin/sh")) &&
             platform_append_argument(line, length, capacity, script);
#endif
    if (!ok) {
        *length = start;
        if (capacity) line[start] = 0;
    }
    return ok;
}
