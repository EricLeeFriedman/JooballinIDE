// project.cpp - MSBuild project file reader (.vcxproj, .csproj, .vbproj,
// .fsproj, .vcxitems, ...). It does not evaluate MSBuild; it statically reads
// what Solution Explorer needs: items (files and folders), references,
// targets, configurations and a few interesting properties. Conditions are
// ignored, wildcards are expanded against the file system, and SDK-style
// projects get their implicit default items.
#include "solution.h"
#include "hash.h"
#include "platform.h"
#include "text.h"
#include "xml.h"

#define MAX_WALK_DEPTH 48

struct ProjectParse {
    Solution* sol;
    Memory*   memory;
    Project*  project;
    u32       project_index;
    b32       implicit_added;
    b32       disable_default_compile;
    b32       disable_default_none;
    b32       disable_default_embedded;
    String    configurations_property;
    String    platforms_property;
    u32*      config_slots;
    u32       config_slot_count;
    b32       normalized_dir;
};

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

static u32 item_index_find(Solution* sol, String abs_path, u32 hash, u32* out_slot) {
    u32 slot = hash & sol->item_slot_mask;
    for (u32 probe = 0; probe <= sol->item_slot_mask; ++probe) {
        u32 index = sol->item_slots[slot];
        if (index == INVALID_INDEX) {
            *out_slot = slot;
            return INVALID_INDEX;
        }
        if (sol->item_slot_hashes[slot] == hash && index < sol->item_count && path_eq(sol->items[index].abs_path, abs_path)) {
            *out_slot = slot;
            return index;
        }
        slot = (slot + 1) & sol->item_slot_mask;
    }
    *out_slot = INVALID_INDEX;
    return INVALID_INDEX;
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
    if (!simple) return path_join_normalize(&pp->memory->strings, pp->project->dir, include, PATH_SEP);
    b32 separator = dir.len && !char_is_sep(dir.data[dir.len - 1]);
    u64 len = (u64)dir.len + separator + suffix.len;
    if (len >= 0xFFFFFFFFull) return str_make("", 0);
    char* out = (char*)arena_push(&pp->memory->strings, len + 1, 1);
    if (!out) return str_make("", 0);
    if (dir.len) memcpy(out, dir.data, dir.len);
    u32 at = dir.len;
    if (separator) out[at++] = PATH_SEP;
    for (u32 i = 0; i < suffix.len; ++i) out[at++] = char_is_sep(suffix.data[i]) ? PATH_SEP : suffix.data[i];
    out[at] = 0;
    return str_make(out, at);
}

static ProjectItem* add_item(ProjectParse* pp, String item_type, String include, String link, u32 flags) {
    Solution* sol = pp->sol;
    if (include.len == 0) return 0;
    String abs_path = item_absolute_path(pp, include);

    u32 slot = INVALID_INDEX;
    u32 hash = (u32)(str_hash_nocase(abs_path) >> 16);
    u32 existing = item_index_find(sol, abs_path, hash, &slot);
    if (existing != INVALID_INDEX && existing >= pp->project->first_item) {
        ProjectItem* item = &sol->items[existing];
        if (!(item->flags & ITEM_FLAG_REMOVED)) return 0; // duplicate inside this project
        // Re-included after a Remove: reuse the slot with the new definition.
        item->item_type = item_type;
        item->include = include;
        item->flags = flags;
        item->virtual_dir = (flags & ITEM_FLAG_FOLDER) ? include : directory_virtual_dir(include, link);
        return item;
    }
    if (sol->item_count >= sol->capacity.items) {
        sol->truncated = 1;
        return 0;
    }
    u32 index = sol->item_count++;
    ProjectItem* item = &sol->items[index];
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
        // Either an empty slot or one owned by an earlier project: (re)point it here.
        sol->item_slots[slot] = index;
        sol->item_slot_hashes[slot] = hash;
    }
    return item;
}

// ---------------------------------------------------------------------------
// File system walking for wildcards and SDK default items

typedef void (*WalkFileFn)(ProjectParse* pp, void* user, String rel_path);

struct WalkContext {
    ProjectParse* pp;
    WalkFileFn    on_file;
    void*         user;
    String        root;        // absolute directory being walked
    String        rel;         // relative directory from the walk root ("" at root)
    u32           depth;
    u32           max_depth;
    b32           default_excludes;
};

static void walk_directory(WalkContext* ctx);

static b32 default_item_excluded(String rel, String name, b32 is_dir) {
    if (name.len && name.data[0] == '.') return 1; // **/.*/** and dot files
    if (is_dir) {
        if (rel.len == 0 && (str_eq_nocase(name, STR("bin")) || str_eq_nocase(name, STR("obj")))) return 1;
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

static void walk_visit(void* user, String name, b32 is_dir) {
    WalkContext* ctx = (WalkContext*)user;
    ProjectParse* pp = ctx->pp;
    if (ctx->default_excludes && default_item_excluded(ctx->rel, name, is_dir)) return;
    if (pp->sol->item_count >= pp->sol->capacity.items) {
        pp->sol->truncated = 1;
        return;
    }
    if (is_dir) {
        if (ctx->depth + 1 >= ctx->max_depth) return;
        ArenaMark mark = arena_mark(&pp->memory->scratch);
        WalkContext child = *ctx;
        child.root = str_concat3(&pp->memory->scratch, ctx->root, STR(PATH_SEP_STR), name);
        child.rel = ctx->rel.len ? str_concat3(&pp->memory->scratch, ctx->rel, str_make("\\", 1), name)
                                 : str_copy(&pp->memory->scratch, name);
        child.depth = ctx->depth + 1;
        if (child.root.len && child.rel.len) walk_directory(&child);
        arena_restore(mark);
    } else {
        ArenaMark mark = arena_mark(&pp->memory->scratch);
        String rel = ctx->rel.len ? str_concat3(&pp->memory->scratch, ctx->rel, str_make("\\", 1), name) : name;
        ctx->on_file(pp, ctx->user, rel);
        arena_restore(mark);
    }
}

static void walk_directory(WalkContext* ctx) {
    platform_list_directory(&ctx->pp->memory->scratch, ctx->root, walk_visit, ctx);
}

struct GlobContext {
    String item_type;
    String base_rel;  // directory part of the include before the first wildcard (with trailing '\\' or "")
    String pattern;   // remaining pattern relative to base_rel
    u32    flags;
};

static void glob_on_file(ProjectParse* pp, void* user, String rel) {
    GlobContext* glob = (GlobContext*)user;
    if (!glob_match(glob->pattern, rel)) return;
    String include = str_concat(&pp->memory->strings, glob->base_rel, rel);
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
    glob.item_type = item_type;
    glob.base_rel = str_prefix(include, split);
    glob.pattern = str_skip(include, split);
    glob.flags = flags;

    u32 max_depth = MAX_WALK_DEPTH;
    if (str_find(glob.pattern, STR("**"), 0) == INVALID_INDEX) {
        max_depth = 1;
        for (u32 i = 0; i < glob.pattern.len; ++i) {
            if (char_is_sep(glob.pattern.data[i])) ++max_depth;
        }
    }

    WalkContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pp = pp;
    ctx.on_file = glob_on_file;
    ctx.user = &glob;
    ctx.root = path_join_normalize(&pp->memory->scratch, pp->project->dir, glob.base_rel, PATH_SEP);
    ctx.rel = str_make("", 0);
    ctx.max_depth = max_depth;
    if (ctx.root.len) walk_directory(&ctx);
}

static void implicit_on_file(ProjectParse* pp, void* user, String rel) {
    (void)user;
    String ext = path_extension(rel);
    String type = STR("None");
    b32 compile = (pp->project->kind == PROJECT_KIND_CSHARP && str_eq_nocase(ext, STR(".cs"))) ||
                  (pp->project->kind == PROJECT_KIND_VB && str_eq_nocase(ext, STR(".vb")));
    if (compile) type = STR("Compile");
    else if (str_eq_nocase(ext, STR(".resx"))) type = STR("EmbeddedResource");
    String include = str_copy(&pp->memory->strings, rel);
    add_item(pp, type, include, str_make("", 0), ITEM_FLAG_IMPLICIT);
}

// SDK-style projects implicitly include every file below the project
// directory (minus bin/, obj/ and hidden folders).
static void add_implicit_items(ProjectParse* pp) {
    if (pp->implicit_added) return;
    pp->implicit_added = 1;
    WalkContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pp = pp;
    ctx.on_file = implicit_on_file;
    ctx.root = pp->project->dir;
    ctx.rel = str_make("", 0);
    ctx.max_depth = MAX_WALK_DEPTH;
    ctx.default_excludes = 1;
    walk_directory(&ctx);
}

static void apply_remove(ProjectParse* pp, String item_type, String pattern, b32 implicit_only) {
    Solution* sol = pp->sol;
    b32 wild = has_wildcard(pattern);
    for (u32 i = pp->project->first_item; i < sol->item_count; ++i) {
        ProjectItem* item = &sol->items[i];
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
    Solution* sol = pp->sol;
    if (name.len == 0) return;
    if (sol->reference_count >= sol->capacity.references) {
        sol->truncated = 1;
        return;
    }
    ProjectReference* ref = &sol->references[sol->reference_count++];
    ref->kind = kind;
    ref->name = name;
    ref->detail = detail;
}

static void add_project_config(ProjectParse* pp, String configuration, String platform) {
    Solution* sol = pp->sol;
    if (configuration.len == 0) return;
    u32 first = pp->project->first_config;
    u32 count = sol->project_config_count - first;
    u32 slot = INVALID_INDEX;
    if (count >= 32 && (u64)(count + 1) * 2 > pp->config_slot_count) {
        u32 size = pp->config_slot_count ? pp->config_slot_count * 2 : 128;
        u32* slots = ARENA_PUSH_ARRAY_NOZERO(&pp->memory->scratch, u32, size);
        if (slots) {
            memset(slots, 0xFF, (size_t)size * sizeof(u32));
            for (u32 i = first; i < sol->project_config_count; ++i) {
                ProjectConfig* c = &sol->project_configs[i];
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
            ProjectConfig* c = &sol->project_configs[pp->config_slots[slot]];
            if (str_eq_nocase(c->configuration, configuration) && str_eq_nocase(c->platform, platform)) return;
            slot = (slot + 1) & (pp->config_slot_count - 1);
        }
    } else {
        for (u32 i = first; i < sol->project_config_count; ++i) {
            ProjectConfig* c = &sol->project_configs[i];
            if (str_eq_nocase(c->configuration, configuration) && str_eq_nocase(c->platform, platform)) return;
        }
    }
    if (sol->project_config_count >= sol->capacity.project_configs) {
        sol->truncated = 1;
        return;
    }
    ProjectConfig* config = &sol->project_configs[sol->project_config_count++];
    config->configuration = configuration;
    config->platform = platform;
    if (slot != INVALID_INDEX) pp->config_slots[slot] = sol->project_config_count - 1;
}

static void add_property(ProjectParse* pp, String name, String value) {
    Solution* sol = pp->sol;
    for (u32 i = pp->project->first_property; i < sol->property_count; ++i) {
        if (sol->properties[i].name == name) return; // first definition wins
    }
    if (sol->property_count >= sol->capacity.properties) {
        sol->truncated = 1;
        return;
    }
    ProjectProperty* prop = &sol->properties[sol->property_count++];
    prop->name = name;
    prop->value = value;
}

static b32 is_shown_property(String name) {
    static const char* const shown[] = {
        "Sdk", "TargetFramework", "TargetFrameworks", "OutputType", "ConfigurationType", "PlatformToolset",
        "RootNamespace", "AssemblyName", "ProjectGuid", "Keyword", "WindowsTargetPlatformVersion", "LangVersion",
        "Nullable", "CharacterSet", "UseOfMfc", "CLRSupport", "TargetFrameworkVersion", "ItemsProjectGuid",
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
    Arena* strings = &pp->memory->strings;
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
    String value = read_element_text(parser, open, &pp->memory->strings);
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
    if (value.len && is_shown_property(name)) add_property(pp, name, value);
}

static void mark_sdk_style(ProjectParse* pp, String sdk) {
    Project* project = pp->project;
    if (sdk.len) add_property(pp, STR("Sdk"), sdk);
    if (project->flags & PROJECT_FLAG_SDK_STYLE) return;
    project->flags |= PROJECT_FLAG_SDK_STYLE;
    add_implicit_items(pp);
}

static void add_target(ProjectParse* pp, const XmlToken* open) {
    Solution* sol = pp->sol;
    Arena* strings = &pp->memory->strings;
    String raw;
    if (!xml_attr(open->attrs, STR("Name"), &raw)) return;
    if (sol->target_count >= sol->capacity.targets) {
        sol->truncated = 1;
        return;
    }
    ProjectTarget* target = &sol->targets[sol->target_count++];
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
            if (xml_attr(token.attrs, STR("Sdk"), &raw)) mark_sdk_style(pp, msbuild_value(&pp->memory->strings, raw));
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
                config_from_condition(pp, xml_decode(&pp->memory->strings, raw));
            }
            continue;
        }
        if (name == STR("Choose") || name == STR("When") || name == STR("Otherwise")) continue;
        if (token.depth == 2 && name == STR("Target")) {
            add_target(pp, &token);
        } else if (token.depth == 2 && name == STR("Sdk")) {
            if (xml_attr(token.attrs, STR("Name"), &raw)) mark_sdk_style(pp, msbuild_value(&pp->memory->strings, raw));
        } else if (token.depth == 2 && name == STR("Import")) {
            if (xml_attr(token.attrs, STR("Sdk"), &raw)) mark_sdk_style(pp, msbuild_value(&pp->memory->strings, raw));
        }
        xml_skip_element(&parser, &token);
    }
    return root_ok && !parser.error;
}

// ---------------------------------------------------------------------------
// .filters files (Visual C++ virtual folders)

static void apply_filters(ProjectParse* pp, String text) {
    Solution* sol = pp->sol;
    Arena* scratch = &pp->memory->scratch;
    // Every entry in a .filters file takes well over 24 bytes of XML, which
    // bounds the number of entries.
    u32 max_entries = text.len / 24 + 64;
    StrMap file_to_filter;
    String* filter_values = ARENA_PUSH_ARRAY_NOZERO(scratch, String, max_entries);
    String* declared = ARENA_PUSH_ARRAY_NOZERO(scratch, String, max_entries);
    if (!filter_values || !declared || !strmap_init(&file_to_filter, scratch, max_entries)) return;
    u32 value_count = 0;
    u32 declared_count = 0;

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
        String raw;
        String include = str_make("", 0);
        if (xml_attr(token.attrs, STR("Include"), &raw)) include = strip_directory_macros(msbuild_value(&pp->memory->strings, raw));
        ItemMetadata meta;
        memset(&meta, 0, sizeof(meta));
        read_item_metadata(&parser, &token, &pp->memory->strings, &meta);
        if (include.len == 0) continue;
        if (xml_local_name(token.name) == STR("Filter")) {
            if (declared_count < max_entries) declared[declared_count++] = include;
        } else if (meta.filter.len && value_count < max_entries) {
            if (strmap_insert(&file_to_filter, include, value_count)) filter_values[value_count++] = meta.filter;
        }
    }

    pp->project->flags |= PROJECT_FLAG_HAS_FILTERS;
    for (u32 i = pp->project->first_item; i < sol->item_count; ++i) {
        ProjectItem* item = &sol->items[i];
        if (item->flags & ITEM_FLAG_FOLDER) continue;
        u32 value = strmap_get(&file_to_filter, item->include);
        item->virtual_dir = value != INVALID_INDEX ? filter_values[value] : str_make("", 0);
    }
    // Declared filters are shown even when they contain no files.
    for (u32 f = 0; f < declared_count; ++f) {
        if (sol->item_count >= sol->capacity.items) {
            sol->truncated = 1;
            break;
        }
        ProjectItem* item = &sol->items[sol->item_count++];
        item->item_type = STR("Filter");
        item->include = declared[f];
        item->abs_path = str_make("", 0);
        item->virtual_dir = declared[f];
        item->flags = ITEM_FLAG_FOLDER;
    }
}

// ---------------------------------------------------------------------------

void project_load(Solution* sol, Memory* memory, u32 project_index) {
    Project* project = &sol->projects[project_index];
    project->first_item = sol->item_count;
    project->first_reference = sol->reference_count;
    project->first_target = sol->target_count;
    project->first_config = sol->project_config_count;
    project->first_property = sol->property_count;

    if (project->kind == PROJECT_KIND_WEBSITE || project->kind == PROJECT_KIND_UNKNOWN) {
        project->load_error = STR("This project type is not supported by JooballinIDE.");
        return;
    }

    String raw;
    if (!platform_read_file(&memory->files, &memory->scratch, project->abs_path, &raw)) {
        project->load_error = str_concat(&memory->strings, STR("The project file was not found: "), project->abs_path);
        solution_add_diagnostic(sol, memory, STR("Project '"), project->name, STR("' could not be loaded (file not found)."));
        return;
    }
    project_parse(sol, memory, project_index, text_decode_to_utf8(&memory->files, raw));
}

void project_parse(Solution* sol, Memory* memory, u32 project_index, String text) {
    Project* project = &sol->projects[project_index];
    project->first_item = sol->item_count;
    project->first_reference = sol->reference_count;
    project->first_target = sol->target_count;
    project->first_config = sol->project_config_count;
    project->first_property = sol->property_count;

    ProjectParse pp;
    memset(&pp, 0, sizeof(pp));
    pp.sol = sol;
    pp.memory = memory;
    pp.project = project;
    pp.project_index = project_index;
    ArenaMark dir_mark = arena_mark(&memory->scratch);
    String normalized_dir = path_join_normalize(&memory->scratch, STR(""), project->dir, PATH_SEP);
    pp.normalized_dir = normalized_dir == project->dir;
    arena_restore(dir_mark);
    ArenaMark parse_mark = arena_mark(&memory->scratch);

    b32 ok = parse_project_xml(&pp, text);
    if (!ok) {
        project->load_error = STR("The project file could not be parsed as an MSBuild project.");
        solution_add_diagnostic(sol, memory, STR("Project '"), project->name, STR("' is not a valid MSBuild project file."));
    }
    project->flags |= PROJECT_FLAG_LOADED;

    if (pp.implicit_added) {
        for (u32 i = project->first_item; i < sol->item_count; ++i) {
            ProjectItem* item = &sol->items[i];
            if (!(item->flags & ITEM_FLAG_IMPLICIT)) continue;
            b32 disabled = (item->item_type == STR("Compile") && pp.disable_default_compile) ||
                           (item->item_type == STR("None") && pp.disable_default_none) ||
                           (item->item_type == STR("EmbeddedResource") && pp.disable_default_embedded);
            if (disabled) item->flags |= ITEM_FLAG_REMOVED;
        }
    }

    // SDK-style configurations come from properties (with defaults).
    if ((project->flags & PROJECT_FLAG_SDK_STYLE) && sol->project_config_count == project->first_config) {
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

    // Visual C++ style projects use .filters files for their virtual folders;
    // without one, files are listed flat like Visual Studio does.
    b32 cpp_like = project->kind == PROJECT_KIND_CPP || str_ends_with_nocase(project->abs_path, STR(".vcxitems"));
    String filters_path = str_concat(&memory->strings, project->abs_path, STR(".filters"));
    String filters_raw;
    if (platform_read_file(&memory->files, &memory->scratch, filters_path, &filters_raw)) {
        apply_filters(&pp, text_decode_to_utf8(&memory->files, filters_raw));
    } else if (cpp_like) {
        for (u32 i = project->first_item; i < sol->item_count; ++i) {
            if (!(sol->items[i].flags & ITEM_FLAG_FOLDER)) sol->items[i].virtual_dir = str_make("", 0);
        }
    }

    project->item_count = sol->item_count - project->first_item;
    project->reference_count = sol->reference_count - project->first_reference;
    project->target_count = sol->target_count - project->first_target;
    project->config_count = sol->project_config_count - project->first_config;
    project->property_count = sol->property_count - project->first_property;
}
