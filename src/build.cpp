#include "build.h"

b32 build_command_value_safe(String value) {
    if (!value.data || !value.len) return 0;
    for (u32 i = 0; i < value.len; ++i) {
        u8 c = (u8)value.data[i];
        if (c < 32 || c == 127 || c == '%' || c == '!' || c == '&' ||
            c == '|' || c == '^' || c == '<' || c == '>' || c == '"' ||
            c == ';' || c == ',') return 0;
    }
    return 1;
}

static b32 build_project_supported(const Project* project) {
    return (project->flags & PROJECT_FLAG_LOADED) &&
        (project->kind == PROJECT_KIND_CPP || project->kind == PROJECT_KIND_CSHARP ||
         project->kind == PROJECT_KIND_VB || project->kind == PROJECT_KIND_FSHARP ||
         project->kind == PROJECT_KIND_OTHER_MSBUILD);
}

b32 build_targets_collect(const Solution* sol, Arena* model, BuildTargets* out, u32 capacity) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!sol || !model) return 0;
    if (capacity) out->targets = ARENA_PUSH_ARRAY_NOZERO(model, BuildTarget, capacity);
    if (capacity && !out->targets) { out->truncated = 1; return 0; }
    for (u32 i = 0; i < sol->project_count; ++i) {
        const Project* p = sol->projects + i;
        if (!build_project_supported(p)) continue;
        b32 runnable = 0;
        if (p->first_property <= sol->property_count &&
            p->property_count <= sol->property_count - p->first_property) {
            for (u32 j = 0; j < p->property_count; ++j) {
                const ProjectProperty* prop = sol->properties + p->first_property + j;
                if ((str_eq_nocase(prop->name, STR("OutputType")) &&
                     (str_eq_nocase(prop->value, STR("Exe")) || str_eq_nocase(prop->value, STR("WinExe")))) ||
                    (str_eq_nocase(prop->name, STR("ConfigurationType")) &&
                     (str_eq_nocase(prop->value, STR("Application")) ||
                      str_eq_nocase(prop->value, STR("Makefile"))))) runnable = 1;
            }
        }
        b32 own = p->config_count != 0;
        u32 count = own ? p->config_count : sol->config_count;
        if (own && (p->first_config > sol->project_config_count ||
                    count > sol->project_config_count - p->first_config)) continue;
        for (u32 j = 0; j < count; ++j) {
            String config = own ? sol->project_configs[p->first_config + j].configuration : sol->configs[j].configuration;
            String platform = own ? sol->project_configs[p->first_config + j].platform : sol->configs[j].platform;
            if (!config.len || !platform.len) continue;
            if (out->count == capacity) { out->truncated = 1; continue; }
            BuildTarget* t = out->targets + out->count++;
            t->project = i;
            t->configuration = config;
            t->platform = platform;
            t->runnable = runnable;
        }
    }
    return 1;
}

#if !defined(_WIN32)
BuildExecutor* build_executor_init(Arena*) { return 0; }
void build_executor_shutdown(BuildExecutor*) {}
b32 build_executor_submit(BuildExecutor*, const Solution*, const BuildTarget*, b32) { return 0; }
b32 build_executor_poll(BuildExecutor*, char*, u32, b32*, b32*) { return 0; }
#endif
