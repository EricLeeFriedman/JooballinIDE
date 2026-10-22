#include "build.h"
#include "platform.h"
#include <stdio.h>
#if defined(_WIN32)
#include <windows.h>
#endif

static u32 failures;
#define CHECK(value) do { if (!(value)) { ++failures; printf("%s:%d: %s\n", __FILE__, __LINE__, #value); } } while (0)

static void targets_test(void) {
    u8 storage[4096];
    Arena model;
    arena_init(&model, storage, sizeof(storage), "build targets test");
    Project projects[5] = {};
    projects[0].kind = PROJECT_KIND_CPP;
    projects[0].flags = PROJECT_FLAG_LOADED;
    projects[0].config_count = 2;
    projects[0].property_count = 1;
    projects[1].kind = PROJECT_KIND_CSHARP;
    projects[1].flags = PROJECT_FLAG_LOADED;
    projects[1].first_property = 1;
    projects[1].property_count = 1;
    projects[2].kind = PROJECT_KIND_SHARED;
    projects[2].flags = PROJECT_FLAG_LOADED;
    projects[3].kind = PROJECT_KIND_CPP; // unavailable projects are not buildable
    projects[4].kind = PROJECT_KIND_UNKNOWN;
    projects[4].flags = PROJECT_FLAG_LOADED;
    ProjectConfig configs[] = { { STR("Debug"), STR("x64") }, { STR("Release"), STR("x64") } };
    SolutionConfig solution_configs[] = { { STR("Debug"), STR("Any CPU") } };
    ProjectProperty properties[] = {
        { STR("ConfigurationType"), STR("Application") },
        { STR("OutputType"), STR("Library") },
    };
    Solution sol = {};
    sol.projects = projects;
    sol.project_count = ARRAY_COUNT(projects);
    sol.project_configs = configs;
    sol.project_config_count = ARRAY_COUNT(configs);
    sol.configs = solution_configs;
    sol.config_count = ARRAY_COUNT(solution_configs);
    sol.properties = properties;
    sol.property_count = ARRAY_COUNT(properties);
    BuildTargets targets = {};
    CHECK(build_targets_collect(&sol, &model, &targets, 16));
    CHECK(targets.count == 3 && !targets.truncated);
    CHECK(targets.targets[0].project == 0 && targets.targets[0].runnable);
    CHECK(targets.targets[1].configuration == STR("Release"));
    CHECK(targets.targets[2].project == 1 && !targets.targets[2].runnable);
    CHECK(targets.targets[2].platform == STR("Any CPU"));
    arena_reset(&model);
    CHECK(build_targets_collect(&sol, &model, &targets, 1));
    CHECK(targets.count == 1 && targets.truncated);
    arena_reset(&model);
    CHECK(build_targets_collect(&sol, &model, &targets, 0));
    CHECK(!targets.count && targets.truncated);
    arena_init(&model, storage, 1, "exhausted");
    CHECK(!build_targets_collect(&sol, &model, &targets, 16));
    CHECK(!targets.count && targets.truncated);
    CHECK(!build_targets_collect(0, &model, &targets, 1));
    CHECK(!build_targets_collect(&sol, &model, 0, 1));
}

static void command_test(void) {
    CHECK(build_command_value_safe(STR("C:\\Projects\\Space project\\a.csproj")));
    CHECK(build_command_value_safe(STR("Any CPU")));
    CHECK(build_command_value_safe(STR("C:\\Projects\\caf\xc3\xa9\\app.vcxproj")));
    const char* rejected[] = { "", "x&whoami", "x|whoami", "%PATH%", "!PATH!", "x^y", "x<y", "x>y",
        "x\"y", "x\ny", "x\ry", "Debug;TargetPath=other.exe", "Debug,TargetPath=other.exe" };
    for (u32 i = 0; i < ARRAY_COUNT(rejected); ++i)
        CHECK(!build_command_value_safe(str_cstr(rejected[i])));
    const char embedded_zero[] = { 'x', 0, 'y' };
    CHECK(!build_command_value_safe(str_make(embedded_zero, sizeof(embedded_zero))));
}

#if defined(_WIN32)
static int fixture(int argc, char** argv) {
    b32 query = 0, fail = 0, library = 0, long_log = 0, native = 0, malformed = 0, makefile = 0, restore = 0;
    for (int i = 1; i < argc; ++i) {
        if (strstr(argv[i], "-getProperty:")) query = 1;
        if (strstr(argv[i], "Configuration=Fail")) fail = 1;
        if (strstr(argv[i], "Configuration=Library")) library = 1;
        if (strstr(argv[i], "Configuration=LongLog")) long_log = 1;
        if (strstr(argv[i], "Configuration=Native")) native = 1;
        if (strstr(argv[i], "Configuration=Malformed")) malformed = 1;
        if (strstr(argv[i], "Configuration=Makefile")) makefile = 1;
        if (strcmp(argv[i], "-restore") == 0) restore = 1;
        if (strstr(argv[i], "Platform=Any CPU")) return 42;
    }
    if (argc > 1 && !query && !restore) return 43;
    if (fail) { printf("Intentional build failure\n"); return 37; }
    if (query) {
        if (malformed) { printf("{\"Properties\":{\"TargetPath\":\"C:\\\\bad\\u\"}}\n"); return 0; }
        wchar_t wide[2048];
        char path[4096];
        DWORD length = GetModuleFileNameW(0, wide, ARRAY_COUNT(wide));
        if (!length || length >= ARRAY_COUNT(wide) ||
            !WideCharToMultiByte(CP_UTF8, 0, wide, -1, path, sizeof(path), 0, 0)) return 2;
        printf("{\"Properties\":{\"%s\":\"", makefile ? "NMakeOutput" : "TargetPath");
        for (u32 i = 0; path[i]; ++i) {
            if (path[i] == '\\' || path[i] == '"') putchar('\\');
            putchar(path[i]);
        }
        printf("\",\"OutputType\":\"%s\",\"ConfigurationType\":\"%s\",\"%s\":\"\"}}\n",
            library ? "Library" : "Exe", makefile ? "Makefile" : native ? "Application" : "",
            makefile ? "TargetPath" : "NMakeOutput");
    } else if (long_log) {
        for (u32 i = 0; i < 10000; ++i) printf("Bounded build log line %u\n", i);
    } else printf("BUILD_FIXTURE_OK\n");
    return 0;
}

static void wait_executor(BuildExecutor* executor, b32 expected, const char* text) {
    static char output[65536];
    memset(output, 0, sizeof(output));
    b32 busy = 1, success = 0;
    u64 start = platform_ticks();
    while (busy && platform_ticks_to_ms(platform_ticks() - start) < 10000) {
        build_executor_poll(executor, output, sizeof(output), &busy, &success);
        platform_sleep_ms(5);
    }
    CHECK(!busy && success == expected);
    CHECK(strstr(output, text) != 0);
    if (busy || success != expected || !strstr(output, text)) printf("Executor output: [%s]\n", output);
}
#endif

static void executor_test(void) {
    CHECK(!build_executor_init(0));
#if defined(_WIN32)
    wchar_t self[2048], directory[2048], tool[2048], old_path[16384], new_path[18432];
    DWORD length = GetModuleFileNameW(0, self, ARRAY_COUNT(self));
    CHECK(length && length < ARRAY_COUNT(self));
    if (!length || length >= ARRAY_COUNT(self)) return;
    memcpy(directory, self, ((u64)length + 1) * sizeof(wchar_t));
    wchar_t* slash = wcsrchr(directory, L'\\');
    CHECK(slash != 0);
    if (!slash) return;
    *slash = 0;
    CHECK(wcslen(directory) + 64 < ARRAY_COUNT(directory));
    // Wine's detached console reports code page zero; native Windows is the
    // authoritative UTF-8 redirected-input test.
    b32 wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != 0;
    wcscat(directory, wine ? L"\\build executor fixture" : L"\\build executor fixture \u00e9");
    CHECK(CreateDirectoryW(directory, 0) || GetLastError() == ERROR_ALREADY_EXISTS);
    swprintf(tool, ARRAY_COUNT(tool), L"%ls\\MSBuild.exe", directory);
    CHECK(CopyFileW(self, tool, FALSE));
    DWORD old_length = GetEnvironmentVariableW(L"PATH", old_path, ARRAY_COUNT(old_path));
    CHECK(old_length && old_length < ARRAY_COUNT(old_path));
    if (!old_length || old_length >= ARRAY_COUNT(old_path)) return;
    swprintf(new_path, ARRAY_COUNT(new_path), L"%ls;%ls", directory, old_path);
    CHECK(SetEnvironmentVariableW(L"PATH", new_path));
    void* memory = platform_alloc_block(MB(1));
    CHECK(memory != 0);
    if (!memory) return;
    Arena arena;
    arena_init(&arena, memory, MB(1), "executor test");
    BuildExecutor* executor = build_executor_init(&arena);
    CHECK(executor != 0);
    if (executor) {
        u64 used = arena.used;
        b32 busy = 0, success = 0;
        char output[128];
        for (u32 i = 0; i < 100; ++i) {
            CHECK(!build_executor_submit(executor, 0, 0, 0));
            build_executor_poll(executor, output, sizeof(output), &busy, &success);
            CHECK(!busy && arena.used == used);
        }
        char dir_utf8[4096];
        CHECK(WideCharToMultiByte(CP_UTF8, 0, directory, -1, dir_utf8, sizeof(dir_utf8), 0, 0) > 0);
        char project_path[4096];
        snprintf(project_path, sizeof(project_path), "%s\\fixture.csproj", dir_utf8);
        Project p = {};
        p.kind = PROJECT_KIND_CSHARP;
        p.flags = PROJECT_FLAG_LOADED;
        p.abs_path = str_cstr(project_path);
        p.dir = str_cstr(dir_utf8);
        Solution sol = {};
        sol.projects = &p;
        sol.project_count = 1;
        BuildTarget target = { 0, STR("Debug"), STR("Any CPU"), 1 };
        wait_executor(executor, 0, "");
        PlatformMemoryCounters before, after;
        platform_memory_counters(&before);
        CHECK(build_executor_submit(executor, &sol, &target, 0));
        // The worker owns a snapshot, so changing/unloading the model is safe.
        p.abs_path = STR("UNLOADED");
        wait_executor(executor, 1, "Build succeeded");
        p.abs_path = str_cstr(project_path);
        CHECK(arena.used == used);
        target.configuration = STR("Fail");
        CHECK(build_executor_submit(executor, &sol, &target, 0));
        wait_executor(executor, 0, ":37");
        target.configuration = STR("Debug");
        CHECK(build_executor_submit(executor, &sol, &target, 1));
        wait_executor(executor, 1, "Program exited successfully");
        target.configuration = STR("Library");
        CHECK(build_executor_submit(executor, &sol, &target, 1));
        wait_executor(executor, 0, "not a supported executable");
        target.configuration = STR("Malformed");
        CHECK(build_executor_submit(executor, &sol, &target, 1));
        wait_executor(executor, 0, "invalid evaluated output properties");
        p.kind = PROJECT_KIND_CPP;
        target.platform = STR("x64");
        target.configuration = STR("Native");
        CHECK(build_executor_submit(executor, &sol, &target, 1));
        wait_executor(executor, 1, "Program exited successfully");
        target.configuration = STR("Makefile");
        CHECK(build_executor_submit(executor, &sol, &target, 1));
        wait_executor(executor, 1, "Program exited successfully");
        p.kind = PROJECT_KIND_CSHARP;
        target.configuration = STR("LongLog");
        CHECK(build_executor_submit(executor, &sol, &target, 0));
        wait_executor(executor, 1, "Build succeeded");
        target.configuration = STR("Debug&whoami");
        CHECK(!build_executor_submit(executor, &sol, &target, 0));
        char oversized[300];
        memset(oversized, 'a', sizeof(oversized));
        target.configuration = str_make(oversized, sizeof(oversized));
        CHECK(!build_executor_submit(executor, &sol, &target, 0));
        CHECK(arena.used == used);
        platform_memory_counters(&after);
        if (!wine) {
            CHECK(after.heap_bytes == before.heap_bytes);
            CHECK(after.private_bytes == before.private_bytes);
        }
        build_executor_shutdown(executor);
        build_executor_shutdown(executor);
    }
    platform_free_block(memory, MB(1));
    CHECK(SetEnvironmentVariableW(L"PATH", old_path));
    CHECK(DeleteFileW(tool));
    CHECK(RemoveDirectoryW(directory));
#endif
}

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc && str_eq_nocase(path_file_name(str_cstr(argv[0])), STR("MSBuild.exe"))) return fixture(argc, argv);
#else
    (void)argc;
    (void)argv;
#endif
    targets_test();
    command_test();
    executor_test();
    printf("Build tests: %u failures\n", failures);
    return failures ? 1 : 0;
}
