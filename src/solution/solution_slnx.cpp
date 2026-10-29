// solution_slnx.cpp - parser for the XML based .slnx format.
#include "solution/solution.h"
#include "base/hash.h"
#include "base/platform.h"
#include "base/xml.h"

// Returns the folder index for a slnx folder path such as "/src/libs/",
// creating any missing ancestors.
static u32 slnx_folder(Solution* sol, Memory* memory, StrMap* folders, String raw_name) {
    // Build a normalized key: "/a/b/".
    u32 cap = raw_name.len + 3;
    char* key = (char*)arena_push(&memory->strings, cap, 1);
    if (!key) return INVALID_INDEX;
    u32 len = 0;
    key[len++] = '/';
    String rest = raw_name;
    String comp;
    while (str_next_token(&rest, '/', &comp)) {
        comp = str_trim(comp);
        if (comp.len == 0) continue;
        memcpy(key + len, comp.data, comp.len);
        len += comp.len;
        key[len++] = '/';
    }
    key[len] = 0;
    if (len == 1) return INVALID_INDEX; // "/" is the solution root

    u32 parent = INVALID_INDEX;
    u32 comp_start = 1;
    for (u32 i = 1; i < len; ++i) {
        if (key[i] != '/') continue;
        String prefix = str_make(key, i + 1);
        u32 folder = strmap_get(folders, prefix);
        if (folder == INVALID_INDEX) {
            folder = solution_add_folder(sol, str_make(key + comp_start, i - comp_start), parent);
            if (folder == INVALID_INDEX) return parent;
            sol->folders[folder].key = prefix;
            strmap_insert(folders, prefix, folder);
        }
        parent = folder;
        comp_start = i + 1;
    }
    return parent;
}

// "Debug|*" -> Debug and "" (every platform); a missing or "*" side is "".
static void slnx_solution_pattern(String pattern, String* configuration, String* platform) {
    u32 bar = str_find_char(pattern, '|', 0);
    *configuration = str_trim(bar == INVALID_INDEX ? pattern : str_prefix(pattern, bar));
    *platform = bar == INVALID_INDEX ? str_make("", 0) : str_trim(str_skip(pattern, bar + 1));
    if (*configuration == STR("*")) *configuration = str_make("", 0);
    if (*platform == STR("*")) *platform = str_make("", 0);
}

// Reads the configuration rules among the children of the <Project> element
// whose OPEN token was just returned, up to and including its CLOSE token:
//   <BuildType Solution="Development Editor|*" Project="Development_Editor" />
//   <Platform Solution="*|Win64" Project="x64" />
//   <Build Solution="Debug|*" Project="false" />
static void slnx_project_rules(Solution* sol, Memory* memory, XmlParser* parser, const XmlToken* open, u32 project) {
    if (open->self_closing) return;
    XmlToken token;
    while (xml_next(parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == open->depth) return;
        if (token.kind != XML_TOKEN_OPEN || token.depth != open->depth + 1) continue;
        String name = xml_local_name(token.name);
        u32 kind = name == STR("BuildType") ? 0 : name == STR("Platform") ? 1 : name == STR("Build") ? 2 : 3;
        String value;
        if (kind < 3 && project != INVALID_INDEX && xml_attr(token.attrs, STR("Project"), &value)) {
            value = str_trim(xml_decode(&memory->strings, value));
            String pattern = str_make("", 0);
            if (xml_attr(token.attrs, STR("Solution"), &pattern)) pattern = xml_decode(&memory->strings, pattern);
            String configuration, platform;
            slnx_solution_pattern(pattern, &configuration, &platform);
            SolutionConfigRule* rule = solution_add_config_rule(sol, project, configuration, platform);
            if (rule && kind == 0) rule->configuration = value;
            else if (rule && kind == 1) rule->platform = value;
            else if (rule) rule->build = str_eq_nocase(value, STR("false")) ? 0 : 1;
        }
        if (!token.self_closing) xml_skip_element(parser, &token);
    }
}

void solution_parse_slnx(Solution* sol, Memory* memory, String text) {
    sol->format = SOLUTION_FORMAT_SLNX;
    StrMap folders;
    // A folder element is at least ~20 bytes of XML, which bounds the count.
    u32 max_folders = MIN(sol->capacity.folders, text.len / 8 + 16);
    if (!strmap_init(&folders, &memory->scratch, max_folders)) {
        solution_add_diagnostic(sol, memory, STR("Out of scratch memory while parsing "), sol->path, STR(""));
        return;
    }

    String build_types[64];
    String platforms[64];
    u32 build_type_count = 0;
    u32 platform_count = 0;

    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    b32 root_ok = 0;
    b32 in_configurations = 0;
    u32 current_folder = INVALID_INDEX;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 2) {
                in_configurations = 0;
                current_folder = INVALID_INDEX;
            }
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        String name = xml_local_name(token.name);
        String value;

        if (token.depth == 1) {
            root_ok = name == STR("Solution");
            if (!root_ok) {
                solution_add_diagnostic(sol, memory, STR("Unexpected root element in .slnx: "), name, STR(""));
                return;
            }
            continue;
        }
        if (token.depth == 2) {
            if (name == STR("Configurations")) {
                in_configurations = 1;
            } else if (name == STR("Folder")) {
                if (xml_attr(token.attrs, STR("Name"), &value)) {
                    current_folder = slnx_folder(sol, memory, &folders, xml_decode(&memory->strings, value));
                }
            } else if (name != STR("Project") && name != STR("File")) {
                xml_skip_element(&parser, &token);
                continue;
            }
        }

        b32 container_child = token.depth == 3 && (in_configurations || current_folder != INVALID_INDEX);
        if (token.depth != 2 && !container_child) continue;

        if (in_configurations && token.depth == 3) {
            if (!xml_attr(token.attrs, STR("Name"), &value)) continue;
            value = xml_decode(&memory->strings, value);
            if (name == STR("BuildType") && build_type_count < ARRAY_COUNT(build_types)) build_types[build_type_count++] = value;
            else if (name == STR("Platform") && platform_count < ARRAY_COUNT(platforms)) platforms[platform_count++] = value;
            continue;
        }

        u32 parent = token.depth == 3 ? current_folder : INVALID_INDEX;
        if (name == STR("Project")) {
            if (!xml_attr(token.attrs, STR("Path"), &value)) continue;
            String path = xml_decode(&memory->strings, value);
            String display = str_make("", 0);
            String type = str_make("", 0);
            String id = str_make("", 0);
            if (xml_attr(token.attrs, STR("DisplayName"), &value)) display = xml_decode(&memory->strings, value);
            if (xml_attr(token.attrs, STR("Type"), &value)) type = xml_decode(&memory->strings, value);
            if (xml_attr(token.attrs, STR("Id"), &value)) id = xml_decode(&memory->strings, value);
            u32 project = solution_add_project(sol, memory, display.len ? display : path_stem(path), path, type, id, parent);
            slnx_project_rules(sol, memory, &parser, &token, project);
        } else if (name == STR("File")) {
            if (parent != INVALID_INDEX && xml_attr(token.attrs, STR("Path"), &value)) {
                solution_add_file(sol, memory, xml_decode(&memory->strings, value), parent);
            }
        }
    }
    if (parser.error) {
        solution_add_diagnostic(sol, memory, STR("Malformed XML in "), sol->path, STR("; showing what could be read."));
    } else if (!root_ok) {
        solution_add_diagnostic(sol, memory, STR("No <Solution> element found in "), sol->path, STR(""));
    }

    // Solution configurations are the cross product of build types and platforms.
    if (build_type_count == 0) {
        build_types[build_type_count++] = STR("Debug");
        build_types[build_type_count++] = STR("Release");
    }
    if (platform_count == 0) platforms[platform_count++] = STR("Any CPU");
    for (u32 b = 0; b < build_type_count; ++b) {
        for (u32 p = 0; p < platform_count; ++p) solution_add_config(sol, build_types[b], platforms[p]);
    }
}
