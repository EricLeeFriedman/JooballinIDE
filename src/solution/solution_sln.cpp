// solution_sln.cpp - parser for the classic text based .sln format.
#include "solution/solution.h"
#include "base/hash.h"

#define SOLUTION_FOLDER_TYPE_GUID "{2150E333-8FDC-42A3-9474-1A3956D46DE8}"
#define FOLDER_BIT 0x80000000u

// Extracts up to `max` double quoted strings from `line`.
static u32 sln_quoted_strings(String line, String* out, u32 max) {
    u32 count = 0;
    u32 i = 0;
    while (count < max) {
        u32 open = str_find_char(line, '"', i);
        if (open == INVALID_INDEX) break;
        u32 close = str_find_char(line, '"', open + 1);
        if (close == INVALID_INDEX) break;
        out[count++] = str_make(line.data + open + 1, close - open - 1);
        i = close + 1;
    }
    return count;
}

// Splits "key = value" into trimmed parts.
static b32 sln_key_value(String line, String* key, String* value) {
    u32 eq = str_find_char(line, '=', 0);
    if (eq == INVALID_INDEX) return 0;
    *key = str_trim(str_prefix(line, eq));
    *value = str_trim(str_skip(line, eq + 1));
    return 1;
}

// Returns 1 if making `parent` the parent of folder `child` would create a cycle.
static b32 sln_folder_cycle(Solution* sol, u32 child, u32 parent) {
    u32 at = parent;
    for (u32 steps = 0; at != INVALID_INDEX && steps <= sol->folder_count; ++steps) {
        if (at == child) return 1;
        at = sol->folders[at].parent_folder;
    }
    return at != INVALID_INDEX;
}

enum SlnSection {
    SLN_SECTION_NONE = 0,
    SLN_SECTION_SOLUTION_ITEMS,
    SLN_SECTION_CONFIGURATIONS,
    SLN_SECTION_PROJECT_CONFIGURATIONS,
    SLN_SECTION_NESTED,
    SLN_SECTION_OTHER,
};

// Splits "Name|Platform" (either side trimmed; no bar: all of it is the name).
static void sln_config_pair(String text, String* configuration, String* platform) {
    u32 bar = str_find_char(text, '|', 0);
    *configuration = str_trim(bar == INVALID_INDEX ? text : str_prefix(text, bar));
    *platform = bar == INVALID_INDEX ? str_make("", 0) : str_trim(str_skip(text, bar + 1));
}

// One line of GlobalSection(ProjectConfigurationPlatforms):
//   {GUID}.Development Editor|Win64.ActiveCfg = Development_Editor|x64
//   {GUID}.Development Editor|Win64.Build.0 = Development_Editor|x64
// Configuration names may contain dots, so the suffix is matched from the end.
static void sln_project_config_line(Solution* sol, Memory* memory, StrMap* guids, b32* guids_ready, String key,
                                    String value) {
    static const char* const suffixes[] = { ".ActiveCfg", ".Build.0" };
    u32 which = INVALID_INDEX;
    for (u32 i = 0; i < ARRAY_COUNT(suffixes); ++i) {
        if (str_ends_with_nocase(key, str_cstr(suffixes[i]))) which = i;
    }
    u32 close = str_find_char(key, '}', 0);
    if (which == INVALID_INDEX || close == INVALID_INDEX || close + 1 >= key.len || key.data[close + 1] != '.') return;
    if (!*guids_ready) {
        // Projects come before the Global section: map their GUIDs once.
        if (!strmap_init(guids, &memory->scratch, sol->project_count + 1)) return;
        for (u32 i = 0; i < sol->project_count; ++i) strmap_insert(guids, sol->projects[i].guid, i);
        *guids_ready = 1;
    }
    u32 project = strmap_get(guids, str_prefix(key, close + 1));
    if (project == INVALID_INDEX) return;
    String middle = str_make(key.data + close + 2, key.len - (close + 2) - str_cstr(suffixes[which]).len);
    String solution_configuration, solution_platform;
    sln_config_pair(middle, &solution_configuration, &solution_platform);
    // Build.0 normally follows the ActiveCfg line of the same configuration.
    SolutionConfigRule* rule = 0;
    if (sol->config_rule_count) {
        SolutionConfigRule* last = &sol->config_rules[sol->config_rule_count - 1];
        if (last->project == project && str_eq_nocase(last->solution_configuration, solution_configuration) &&
            str_eq_nocase(last->solution_platform, solution_platform)) {
            rule = last;
        }
    }
    if (!rule) rule = solution_add_config_rule(sol, project, solution_configuration, solution_platform);
    if (!rule) return;
    if (which == 0) {
        sln_config_pair(value, &rule->configuration, &rule->platform);
        if (rule->build < 0) rule->build = 0;
    } else {
        rule->build = 1;
    }
}

void solution_parse_sln(Solution* sol, Memory* memory, String text) {
    sol->format = SOLUTION_FORMAT_SLN;
    // Nesting pairs are resolved after all projects/folders are known.
    u32 nested_cap = 0;
    String rest = text;
    String line;
    b32 in_nested = 0;
    while (str_next_token(&rest, '\n', &line)) {
        line = str_trim(line);
        if (str_starts_with(line, STR("GlobalSection("))) {
            in_nested = str_starts_with(line, STR("GlobalSection(NestedProjects)"));
        } else if (line == STR("EndGlobalSection")) {
            in_nested = 0;
        } else if (in_nested) {
            ++nested_cap;
        }
    }
    String* nested = ARENA_PUSH_ARRAY_NOZERO(&memory->scratch, String, (u64)nested_cap * 2);
    u32 nested_count = 0;

    b32 header_seen = 0;
    b32 in_project = 0;
    u32 current_folder = INVALID_INDEX; // folder declared by the current Project(...) block
    SlnSection section = SLN_SECTION_NONE;
    StrMap config_guids;
    b32 config_guids_ready = 0;

    rest = text;
    while (str_next_token(&rest, '\n', &line)) {
        line = str_trim(line);
        if (line.len == 0 || line.data[0] == '#') continue;

        if (str_starts_with(line, STR("Microsoft Visual Studio Solution File"))) {
            header_seen = 1;
            continue;
        }
        if (str_starts_with(line, STR("Project("))) {
            String q[4];
            u32 count = sln_quoted_strings(line, q, 4);
            in_project = 1;
            current_folder = INVALID_INDEX;
            section = SLN_SECTION_NONE;
            if (count < 4) {
                solution_add_diagnostic(sol, memory, STR("Malformed project line in solution: "), line, STR(""));
                continue;
            }
            if (str_eq_nocase(q[0], STR(SOLUTION_FOLDER_TYPE_GUID))) {
                current_folder = solution_add_folder(sol, q[1], INVALID_INDEX);
                if (current_folder != INVALID_INDEX) sol->folders[current_folder].guid = q[3];
            } else {
                solution_add_project(sol, memory, q[1], q[2], q[0], q[3], INVALID_INDEX);
            }
            continue;
        }
        if (line == STR("EndProject")) {
            in_project = 0;
            current_folder = INVALID_INDEX;
            section = SLN_SECTION_NONE;
            continue;
        }
        if (str_starts_with(line, STR("ProjectSection("))) {
            section = str_starts_with(line, STR("ProjectSection(SolutionItems)")) ? SLN_SECTION_SOLUTION_ITEMS : SLN_SECTION_OTHER;
            continue;
        }
        if (line == STR("EndProjectSection") || line == STR("EndGlobalSection")) {
            section = SLN_SECTION_NONE;
            continue;
        }
        if (str_starts_with(line, STR("GlobalSection("))) {
            if (str_starts_with(line, STR("GlobalSection(SolutionConfigurationPlatforms)"))) section = SLN_SECTION_CONFIGURATIONS;
            else if (str_starts_with(line, STR("GlobalSection(ProjectConfigurationPlatforms)"))) {
                section = SLN_SECTION_PROJECT_CONFIGURATIONS;
            } else if (str_starts_with(line, STR("GlobalSection(NestedProjects)"))) section = SLN_SECTION_NESTED;
            else section = SLN_SECTION_OTHER;
            continue;
        }
        if (line == STR("Global") || line == STR("EndGlobal")) {
            section = SLN_SECTION_NONE;
            continue;
        }

        String key, value;
        switch (section) {
        case SLN_SECTION_SOLUTION_ITEMS:
            if (in_project && current_folder != INVALID_INDEX && sln_key_value(line, &key, &value) && key.len) {
                solution_add_file(sol, memory, key, current_folder);
            }
            break;
        case SLN_SECTION_CONFIGURATIONS:
            if (sln_key_value(line, &key, &value) && key.len) {
                String configuration, platform;
                sln_config_pair(key, &configuration, &platform);
                solution_add_config(sol, configuration, platform);
            }
            break;
        case SLN_SECTION_PROJECT_CONFIGURATIONS:
            if (sln_key_value(line, &key, &value)) sln_project_config_line(sol, memory, &config_guids, &config_guids_ready, key, value);
            break;
        case SLN_SECTION_NESTED:
            if (nested && sln_key_value(line, &key, &value) && nested_count < nested_cap) {
                nested[nested_count * 2 + 0] = key;
                nested[nested_count * 2 + 1] = value;
                ++nested_count;
            }
            break;
        default:
            break;
        }
    }

    if (!header_seen) {
        solution_add_diagnostic(sol, memory, STR("Solution file header not found; "), STR("the file may not be a .sln file."), STR(""));
    }

    // Resolve nesting through a GUID map.
    StrMap guids;
    if (nested_count == 0 || !strmap_init(&guids, &memory->scratch, sol->folder_count + sol->project_count + 1)) return;
    for (u32 i = 0; i < sol->folder_count; ++i) strmap_insert(&guids, sol->folders[i].guid, i | FOLDER_BIT);
    for (u32 i = 0; i < sol->project_count; ++i) strmap_insert(&guids, sol->projects[i].guid, i);
    for (u32 n = 0; n < nested_count; ++n) {
        u32 child = strmap_get(&guids, nested[n * 2 + 0]);
        u32 parent = strmap_get(&guids, nested[n * 2 + 1]);
        if (child == INVALID_INDEX || parent == INVALID_INDEX || !(parent & FOLDER_BIT)) {
            solution_add_diagnostic(sol, memory, STR("Ignoring invalid nested project entry: "), nested[n * 2 + 0], STR(""));
            continue;
        }
        parent &= ~FOLDER_BIT;
        if (child & FOLDER_BIT) {
            child &= ~FOLDER_BIT;
            if (sln_folder_cycle(sol, child, parent)) {
                solution_add_diagnostic(sol, memory, STR("Ignoring cyclic solution folder nesting for: "), sol->folders[child].name, STR(""));
                continue;
            }
            sol->folders[child].parent_folder = parent;
        } else {
            sol->projects[child].parent_folder = parent;
        }
    }
}
