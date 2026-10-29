// tests_build.cpp - tests of build configurations, MSBuild and NMake command lines and the build runner.
#include "tests.h"

// ---------------------------------------------------------------------------
// Building and running

// Gives `project` the configurations a loaded project file would declare.
static void build_test_declare(Solution* sol, u32 project, const char* const* configs, u32 count) {
    Project* p = &sol->projects[project];
    p->flags |= PROJECT_FLAG_LOADED;
    p->first_config = sol->project_config_count;
    p->config_count = count;
    for (u32 i = 0; i < count; ++i) {
        String text = str_cstr(configs[i]);
        u32 bar = str_find_char(text, '|', 0);
        ProjectConfig* c = &sol->project_configs[sol->project_config_count++];
        c->configuration = str_prefix(text, bar);
        c->platform = str_skip(text, bar + 1);
    }
}

static void check_project_config(Solution* sol, u32 project, const char* config, const char* expected, b32 build) {
    String text = str_cstr(config);
    u32 bar = str_find_char(text, '|', 0);
    u32 index = build_find_config(sol, str_prefix(text, bar), str_skip(text, bar + 1));
    CHECK(index != INVALID_INDEX);
    BuildProjectConfig pc;
    build_project_config(sol, project, index, &pc);
    char actual[256];
    snprintf(actual, sizeof(actual), "%.*s|%.*s", (int)pc.configuration.len, pc.configuration.data, (int)pc.platform.len,
             pc.platform.data);
    if (strcmp(actual, expected) != 0 || pc.build != build) {
        ++g_failures;
        printf("%s: project config is %s (build %d), expected %s (build %d)\n", config, actual, pc.build, expected, build);
    }
    ++g_checks;
}

// An Unreal Engine game solution as UnrealBuildTool writes it: solution
// configurations with spaces map to project configurations with
// underscores and to x64; the engine project is never built on its own.
static void test_build_configurations_sln_unreal(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    String text = STR(
        "Microsoft Visual Studio Solution File, Format Version 12.00\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Engine\", \"Engine\", \"{E0}\"\r\n"
        "EndProject\r\n"
        "Project(\"{2150E333-8FDC-42A3-9474-1A3956D46DE8}\") = \"Games\", \"Games\", \"{G0}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"UE5\", \"Intermediate\\ProjectFiles\\UE5.vcxproj\", \"{A1}\"\r\n"
        "EndProject\r\n"
        "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Test\", \"Intermediate\\ProjectFiles\\Test.vcxproj\", \"{B2}\"\r\n"
        "EndProject\r\n"
        "Project(\"{FAE04EC0-301F-11D3-BF4B-00C04F79EFBC}\") = \"Tool\", \"Programs\\Tool\\Tool.csproj\", \"{C3}\"\r\n"
        "EndProject\r\n"
        "Global\r\n"
        "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\r\n"
        "\t\tDebugGame Editor|Win64 = DebugGame Editor|Win64\r\n"
        "\t\tDevelopment Editor|Win64 = Development Editor|Win64\r\n"
        "\t\tDevelopment|Win64 = Development|Win64\r\n"
        "\t\tDebug.Static|x64 = Debug.Static|x64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\r\n"
        "\t\t{A1}.DebugGame Editor|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{A1}.Development Editor|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{A1}.Development|Win64.ActiveCfg = BuiltWithUnrealBuildTool|Win64\r\n"
        "\t\t{b2}.DebugGame Editor|Win64.ActiveCfg = DebugGame_Editor|x64\r\n"   // GUIDs are case-insensitive
        "\t\t{B2}.DebugGame Editor|Win64.Build.0 = DebugGame_Editor|x64\r\n"
        "\t\t{B2}.Development Editor|Win64.ActiveCfg = Development_Editor|x64\r\n"
        "\t\t{B2}.Development Editor|Win64.Build.0 = Development_Editor|x64\r\n"
        "\t\t{B2}.Development|Win64.ActiveCfg = Development|x64\r\n"
        "\t\t{B2}.Development|Win64.Build.0 = Development|x64\r\n"
        "\t\t{B2}.Debug.Static|x64.ActiveCfg = Debug Static|x64\r\n"           // dots and spaces in names
        "\t\t{B2}.Debug.Static|x64.Build.0 = Debug Static|x64\r\n"
        "\t\t{C3}.Development Editor|Win64.ActiveCfg = Development|Any CPU\r\n"
        "\t\t{C3}.Development Editor|Win64.Build.0 = Development|Any CPU\r\n"
        "\t\t{UNKNOWN}.Development|Win64.ActiveCfg = Development|x64\r\n"
        "\tEndGlobalSection\r\n"
        "\tGlobalSection(NestedProjects) = preSolution\r\n"
        "\t\t{A1} = {E0}\r\n"
        "\t\t{B2} = {G0}\r\n"
        "\tEndGlobalSection\r\n"
        "EndGlobal\r\n");
    solution_parse_sln(&f.sol, &f.memory, text);
    Solution* sol = &f.sol;
    CHECK(sol->format == SOLUTION_FORMAT_SLN && sol->config_count == 4 && !sol->truncated);
    // ActiveCfg and Build.0 of one configuration make one rule.
    CHECK(sol->config_rule_count == 8);
    u32 engine = find_project(sol, "UE5");
    u32 game = find_project(sol, "Test");
    u32 tool = find_project(sol, "Tool");
    CHECK(engine != INVALID_INDEX && game != INVALID_INDEX && tool != INVALID_INDEX);
    if (engine == INVALID_INDEX || game == INVALID_INDEX || tool == INVALID_INDEX) {
        memory_shutdown(&f.memory);
        return;
    }
    check_project_config(sol, game, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, game, "DebugGame Editor|Win64", "DebugGame_Editor|x64", 1);
    check_project_config(sol, game, "Debug.Static|x64", "Debug Static|x64", 1);
    check_project_config(sol, engine, "Development Editor|Win64", "BuiltWithUnrealBuildTool|Win64", 0);
    // MSBuild calls the solution platform "Any CPU" AnyCPU in projects.
    check_project_config(sol, tool, "Development Editor|Win64", "Development|AnyCPU", 1);
    // No mapping at all: not built, names as in the solution.
    check_project_config(sol, tool, "Development|Win64", "Development|Win64", 0);

    // The toolbar: names and platforms once each, in solution order.
    u32 names[8], platforms[8];
    CHECK(build_configuration_names(sol, names, 8) == 4 && build_platform_names(sol, platforms, 8) == 2);
    CHECK_STR(sol->configs[names[0]].configuration, "DebugGame Editor");
    CHECK_STR(sol->configs[platforms[1]].platform, "x64");
    // Choosing a name keeps the platform when the pair exists; otherwise the
    // first pair with the name is chosen.
    u32 development = build_find_config(sol, STR("Development"), STR("Win64"));
    CHECK(build_pick_configuration(sol, development, STR("development editor")) ==
          build_find_config(sol, STR("Development Editor"), STR("Win64")));
    CHECK(build_pick_configuration(sol, development, STR("Debug.Static")) == build_find_config(sol, STR("Debug.Static"), STR("x64")));
    CHECK(build_pick_platform(sol, development, STR("x64")) == build_find_config(sol, STR("Debug.Static"), STR("x64")));
    CHECK(build_pick_configuration(sol, development, STR("Missing")) == development);

    // Defaults: nothing is loaded, so nothing can be built.
    BuildSelection selection;
    build_selection_default(sol, &selection);
    CHECK(selection.project == INVALID_INDEX);
    CHECK(selection.config == build_find_config(sol, STR("Development Editor"), STR("Win64")));
    sol->projects[engine].flags |= PROJECT_FLAG_LOADED;
    sol->projects[game].flags |= PROJECT_FLAG_LOADED;
    sol->projects[tool].flags |= PROJECT_FLAG_LOADED;
    // The project named like the solution ("Test.sln") is the startup project.
    build_selection_default(sol, &selection);
    CHECK(selection.project == game);
    u32 sorted[8];
    CHECK(build_projects(sol, sorted, 8) == 3 && sorted[0] == game && sorted[1] == tool && sorted[2] == engine);
    memory_shutdown(&f.memory);
}

// A .slnx names only what differs from "same names, every project builds";
// the rest is matched against the configurations projects declare.
static void test_build_configurations_slnx(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    f.sol.path = STR("/base/Other.slnx");
    f.sol.name = STR("Other");
    String text = STR(
        "<Solution>\n"
        "  <Configurations>\n"
        "    <BuildType Name=\"Debug\" />\n"
        "    <BuildType Name=\"Development Editor\" />\n"
        "    <Platform Name=\"Win64\" />\n"
        "    <Platform Name=\"Any CPU\" />\n"
        "  </Configurations>\n"
        "  <Folder Name=\"/Engine/\">\n"
        "    <Project Path=\"Engine/UE5.vcxproj\">\n"
        "      <BuildType Project=\"BuiltWithUnrealBuildTool\" />\n"
        "      <Build Project=\"false\" />\n"
        "    </Project>\n"
        "  </Folder>\n"
        "  <Project Path=\"Game/Game.vcxproj\">\n"
        "    <BuildType Solution=\"Development Editor|*\" Project=\"Development_Editor\" />\n"
        "    <Platform Solution=\"*|Win64\" Project=\"x64\" />\n"
        "    <Build Solution=\"Debug|Any CPU\" Project=\"false\" />\n"
        "  </Project>\n"
        "  <Project Path=\"Plain/Plain.vcxproj\" />\n"
        "  <Project Path=\"App/App.csproj\" />\n"
        "</Solution>\n");
    solution_parse_slnx(&f.sol, &f.memory, text);
    Solution* sol = &f.sol;
    CHECK(sol->format == SOLUTION_FORMAT_SLNX && sol->project_count == 4 && sol->config_count == 4);
    CHECK(sol->config_rule_count == 5 && sol->diagnostic_count == 0);
    u32 engine = find_project(sol, "UE5"), game = find_project(sol, "Game");
    u32 plain = find_project(sol, "Plain"), app = find_project(sol, "App");
    CHECK(engine != INVALID_INDEX && game != INVALID_INDEX && plain != INVALID_INDEX && app != INVALID_INDEX);
    if (engine == INVALID_INDEX || game == INVALID_INDEX || plain == INVALID_INDEX || app == INVALID_INDEX) {
        memory_shutdown(&f.memory);
        return;
    }
    static const char* const native[] = { "Debug|x64", "Development_Editor|x64", "Debug|Win32" };
    static const char* const managed[] = { "Debug|AnyCPU", "Development|AnyCPU" };
    build_test_declare(sol, game, native, 2);
    build_test_declare(sol, plain, native, 3);
    build_test_declare(sol, app, managed, 2);
    check_project_config(sol, engine, "Debug|Win64", "BuiltWithUnrealBuildTool|Win64", 0);
    check_project_config(sol, game, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, game, "Debug|Win64", "Debug|x64", 1);
    // The C++ project has no Any CPU: its platform with the configuration is used.
    check_project_config(sol, game, "Debug|Any CPU", "Debug|x64", 0);
    // Defaults: Win64 is x64, a space is an underscore, Any CPU is AnyCPU.
    check_project_config(sol, plain, "Debug|Win64", "Debug|x64", 1);
    check_project_config(sol, plain, "Development Editor|Win64", "Development_Editor|x64", 1);
    check_project_config(sol, app, "Debug|Any CPU", "Debug|AnyCPU", 1);
    // A configuration the project only has on another platform.
    check_project_config(sol, app, "Debug|Win64", "Debug|AnyCPU", 1);
    BuildProjectConfig pc;
    build_project_config(sol, app, build_find_config(sol, STR("Development Editor"), STR("Win64")), &pc);
    CHECK(!pc.known);
    // No project is named like the solution: the first buildable one starts.
    BuildSelection selection;
    build_selection_default(sol, &selection);
    CHECK(selection.project == game && selection.config == build_find_config(sol, STR("Development Editor"), STR("Win64")));
    memory_shutdown(&f.memory);
}

static void test_build_selection_persists(void) {
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin build test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    snprintf(path, sizeof(path), "%s/Two.sln", dir);
    FILE* file = fopen(path, "wb");
    CHECK(file != 0);
    if (!file) return;
    fputs("Microsoft Visual Studio Solution File, Format Version 12.00\n"
          "Project(\"{T}\") = \"Alpha\", \"Alpha.vcxproj\", \"{A}\"\nEndProject\n"
          "Project(\"{T}\") = \"Beta\", \"Beta.vcxproj\", \"{B}\"\nEndProject\n"
          "Global\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
          "Debug|x64 = Debug|x64\nRelease|x64 = Release|x64\nEndGlobalSection\nEndGlobal\n", file);
    CHECK(fclose(file) == 0);
    for (u32 i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/%s.vcxproj", dir, i ? "Beta" : "Alpha");
        file = fopen(path, "wb");
        CHECK(file != 0);
        if (!file) return;
        fputs("<Project><ItemGroup><ProjectConfiguration Include=\"Debug|x64\" />"
              "<ProjectConfiguration Include=\"Release|x64\" /></ItemGroup></Project>", file);
        CHECK(fclose(file) == 0);
    }
    snprintf(path, sizeof(path), "%s/Two.sln", dir);
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    Solution sol;
    CHECK(solution_load(&memory, solution_path, test_capacity(), &sol));
    BuildSelection selection;
    build_selection_load(&sol, &memory.scratch, &selection);
    CHECK(selection.project == 0 && selection.config == 0);   // Alpha, Debug|x64
    selection.project = 1;
    selection.config = 1;
    CHECK(build_selection_save(&sol, &memory.scratch, &selection));
    BuildSelection loaded;
    build_selection_load(&sol, &memory.scratch, &loaded);
    CHECK(loaded.project == 1 && loaded.config == 1);
    // Choices that no longer exist fall back to the defaults.
    String settings = build_settings_path(&memory.permanent, &sol);
    CHECK(str_ends_with_nocase(settings, STR(".jooballin" PATH_SEP_STR "Two.sln.build")));
    PlatformFile out;
    CHECK(platform_file_create(&memory.scratch, settings, &out));
    String stale = STR("project=Gone.vcxproj\nconfiguration=Release\nplatform=ARM64\n");
    CHECK(platform_file_write(&out, stale.data, stale.len));
    platform_file_close(&out);
    build_selection_load(&sol, &memory.scratch, &loaded);
    CHECK(loaded.project == 0 && loaded.config == 0);
    CHECK(platform_delete_file(&memory.scratch, settings));
    memory_shutdown(&memory);
    const char* generated[] = { "Two.sln", "Alpha.vcxproj", "Beta.vcxproj" };
    for (u32 i = 0; i < ARRAY_COUNT(generated); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, generated[i]);
        CHECK(remove(path) == 0);
    }
    snprintf(path, sizeof(path), "%s/.jooballin", dir);
    test_remove_directory(path);
    test_remove_directory(dir);
}

static void test_build_command_lines(void) {
    // Quoting as the platform's programs split their command lines.
    char line[256];
    u32 length = 0;
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("plain")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("two words")));
#if defined(_WIN32)
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("C:\\a b\\")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("say \"hi\"")));
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("")));
    CHECK(strcmp(line, "plain \"two words\" \"C:\\a b\\\\\" \"say \\\"hi\\\"\" \"\"") == 0);
#else
    CHECK(platform_append_argument(line, &length, sizeof(line), STR("it's")));
    CHECK(strcmp(line, "'plain' 'two words' 'it'\\''s'") == 0);
#endif
    u32 before = length;
    char small[8];
    u32 small_length = 0;
    CHECK(!platform_append_argument(small, &small_length, sizeof(small), STR("much too long")) && small_length == 0);
    CHECK(length == before);

    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
#if defined(_WIN32)
    f.sol.path = STR("C:\\My Games\\Test.sln");
    f.sol.dir = STR("C:\\My Games");
#endif
    solution_parse_sln(&f.sol, &f.memory, STR(
        "Microsoft Visual Studio Solution File, Format Version 12.00\n"
        "Project(\"{T}\") = \"Test\", \"Game\\Test.vcxproj\", \"{A}\"\nEndProject\n"
        "Project(\"{T}\") = \"Items\", \"Shared\\Items.vcxitems\", \"{B}\"\nEndProject\n"
        "Global\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
        "Development Editor|Win64 = Development Editor|Win64\nEndGlobalSection\n"
        "GlobalSection(ProjectConfigurationPlatforms) = postSolution\n"
        "{A}.Development Editor|Win64.ActiveCfg = Development_Editor;100%|x64\n"
        "EndGlobalSection\nEndGlobal\n"));
    f.sol.projects[0].flags |= PROJECT_FLAG_LOADED;
    f.sol.projects[1].flags |= PROJECT_FLAG_LOADED;
    BuildRequest request;
    CHECK(!build_request_init(&request, &f.sol, 1, 0, BUILD_ACTION_BUILD));   // shared items do not build
    CHECK(build_request_init(&request, &f.sol, 0, 0, BUILD_ACTION_REBUILD));
    CHECK(strcmp(request.configuration, "Development_Editor;100%") == 0 && strcmp(request.platform, "x64") == 0);
    CHECK(strcmp(request.solution_configuration, "Development Editor") == 0);
    static char command[8192];
    length = 0;
    CHECK(build_msbuild_arguments(&request, 0, command, &length, sizeof(command)));
    String args = str_make(command, length);
#if defined(_WIN32)
    CHECK(str_starts_with(args, STR("\"C:\\My Games\\Game\\Test.vcxproj\" -nologo -nodeReuse:false")));
    CHECK(str_find(args, STR(" -t:Rebuild "), 0) != INVALID_INDEX);
    // Separators and expansions are escaped; the directory ends with a separator.
    CHECK(str_find(args, STR(" -p:Configuration=Development_Editor%3B100%25 "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" \"-p:SolutionDir=C:\\My Games\\\\\" "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" -p:SolutionExt=.sln"), 0) != INVALID_INDEX);
#else
    CHECK(str_starts_with(args, STR("'/base/Game/Test.vcxproj' '-nologo' '-nodeReuse:false'")));
    CHECK(str_find(args, STR(" '-t:Rebuild' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:Configuration=Development_Editor%3B100%25' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:SolutionDir=/base/' "), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR(" '-p:SolutionName=Test' "), 0) != INVALID_INDEX);
#endif
    CHECK(str_find(args, STR("getProperty"), 0) == INVALID_INDEX);
    length = 0;
    CHECK(build_msbuild_arguments(&request, 1, command, &length, sizeof(command)));
    args = str_make(command, length);
    CHECK(str_find(args, STR("-getProperty:LocalDebuggerCommand"), 0) != INVALID_INDEX);
    CHECK(str_find(args, STR("-t:"), 0) == INVALID_INDEX);
    // Too small a buffer leaves the line as it was.
    length = 0;
    CHECK(!build_msbuild_arguments(&request, 0, command, &length, 64) && length == 0);
    memory_shutdown(&f.memory);

    u32 errors = 0, warnings = 0;
    build_count_line(STR("C:\\src\\a.cpp(12,5): error C2065: 'x': undeclared identifier [C:\\a.vcxproj]"), &errors, &warnings);
    build_count_line(STR("LINK : fatal error LNK1104: cannot open file 'a.exe'"), &errors, &warnings);
    build_count_line(STR("a.cpp(3): warning C4100: 'y': unreferenced parameter"), &errors, &warnings);
    build_count_line(STR("MSBUILD : error MSB1009: Project file does not exist."), &errors, &warnings);
    build_count_line(STR("  errors.cpp"), &errors, &warnings);
    CHECK(errors == 3 && warnings == 1);
}

// Like Visual Studio, projects that need a NuGet restore get one before
// they build (an SDK-style project without obj/project.assets.json fails
// with NETSDK1004); other projects do not pay for it.
static u32 test_find_project(const Solution* sol, const char* name) {
    for (u32 i = 0; i < sol->project_count; ++i) {
        if (sol->projects[i].name == str_cstr(name)) return i;
    }
    return INVALID_INDEX;
}

static b32 test_build_restores(const Solution* sol, u32 project, u32 action, b32 query) {
    BuildRequest request;
    if (!build_request_init(&request, sol, project, 0, action)) return 0;
    static char command[8192];
    u32 length = 0;
    if (!build_msbuild_arguments(&request, query, command, &length, sizeof(command))) return 0;
    return str_find(str_make(command, length), STR("-restore"), 0) != INVALID_INDEX;
}

static void test_build_restores_nuget_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Solution sol;
    CHECK(solution_load(&memory, data_path(&memory.permanent, "Sample/Sample.sln"), test_capacity(), &sol));
    u32 app = test_find_project(&sol, "App");         // SDK-style
    u32 legacy = test_find_project(&sol, "Legacy");   // .NET Framework style, no packages
    u32 engine = test_find_project(&sol, "Engine");   // C++
    CHECK(app != INVALID_INDEX && legacy != INVALID_INDEX && engine != INVALID_INDEX && sol.config_count > 0);
    if (app != INVALID_INDEX && legacy != INVALID_INDEX && engine != INVALID_INDEX) {
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_BUILD, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_REBUILD, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_CLEAN, 0));
        CHECK(test_build_restores(&sol, app, BUILD_ACTION_RUN, 0));
        // Asking for the run properties only evaluates the project.
        CHECK(!test_build_restores(&sol, app, BUILD_ACTION_RUN, 1));
        CHECK(!test_build_restores(&sol, legacy, BUILD_ACTION_BUILD, 0));
        CHECK(!test_build_restores(&sol, engine, BUILD_ACTION_BUILD, 0));
    }
    memory_reset_solution(&memory);

    // A project that is not SDK-style restores when it has PackageReference items.
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_restore_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    CHECK(write_test_file(dir, "Old.sln",
                          "Microsoft Visual Studio Solution File, Format Version 12.00\n"
                          "Project(\"{FAE04EC0-301F-11D3-BF4B-00C04F79EFBC}\") = \"Old\", \"Old.csproj\", \"{A}\"\n"
                          "EndProject\nGlobal\nGlobalSection(SolutionConfigurationPlatforms) = preSolution\n"
                          "Debug|Any CPU = Debug|Any CPU\nEndGlobalSection\nEndGlobal\n"));
    CHECK(write_test_file(dir, "Old.csproj",
                          "<Project ToolsVersion=\"15.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
                          "  <ItemGroup>\n    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\n"
                          "  </ItemGroup>\n</Project>\n"));
    char path[256];
    snprintf(path, sizeof(path), "%s/Old.sln", dir);
    String sln = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    CHECK(solution_load(&memory, sln, test_capacity(), &sol));
    u32 old = test_find_project(&sol, "Old");
    CHECK(old != INVALID_INDEX && !(sol.projects[old].flags & PROJECT_FLAG_SDK_STYLE));
    if (old != INVALID_INDEX) CHECK(test_build_restores(&sol, old, BUILD_ACTION_BUILD, 0));
    remove_test_file(dir, "Old.sln");
    remove_test_file(dir, "Old.csproj");
    test_remove_directory(dir);
    memory_shutdown(&memory);
}

static void test_build_choose_launch(void) {
    Arena arena;
    static u8 buffer[KB(64)];
    arena_init(&arena, buffer, sizeof(buffer), "launch");
    BuildRequest request;
    memset(&request, 0, sizeof(request));
    request.kind = PROJECT_KIND_CPP;
    strcpy(request.project_name, "Game");
#if defined(_WIN32)
    strcpy(request.project_path, "C:\\Work\\Game\\Intermediate\\Game.vcxproj");
    const char* json =
        "{\n  \"Properties\": {\n"
        "    \"LocalDebuggerCommand\": \"$(TargetPath)\",\n"
        "    \"LocalDebuggerCommandArguments\": \"\\\"C:\\\\Work\\\\Game\\\\Game.uproject\\\" -skipcompile\",\n"
        "    \"NMakeOutput\": \"..\\\\Binaries\\\\Win64\\\\GameEditor.exe\",\n"
        "    \"TargetPath\": \"C:\\\\Work\\\\Game\\\\Intermediate\\\\Game.exe\",\n"
        "    \"ConfigurationType\": \"Makefile\",\n"
        "    \"ProjectDir\": \"C:\\\\Work\\\\Game\\\\Intermediate\\\\\",\n"
        "    \"Unrelated\": \"\\u00e9\\ud83d\\ude00\",\n"
        "    \"Count\": 3\n"
        "  }\n}\n";
    const char* program = "C:\\Work\\Game\\Binaries\\Win64\\GameEditor.exe";
    const char* dir = "C:\\Work\\Game\\Intermediate";
#else
    strcpy(request.project_path, "/work/Game/Intermediate/Game.vcxproj");
    const char* json =
        "MSBUILD : warning MSB4011: noise before the JSON\n"
        "{\n  \"Properties\": {\n"
        "    \"LocalDebuggerCommand\": \"$(TargetPath)\",\n"
        "    \"LocalDebuggerCommandArguments\": \"\\\"/work/Game/Game.uproject\\\" -skipcompile\",\n"
        "    \"NMakeOutput\": \"../Binaries/Win64/GameEditor.exe\",\n"
        "    \"TargetPath\": \"/work/Game/Intermediate/Game.exe\",\n"
        "    \"ConfigurationType\": \"Makefile\",\n"
        "    \"ProjectDir\": \"/work/Game/Intermediate/\",\n"
        "    \"Unrelated\": \"\\u00e9\\ud83d\\ude00\",\n"
        "    \"Count\": 3\n"
        "  }\n}\n";
    const char* program = "/work/Game/Binaries/Win64/GameEditor.exe";
    const char* dir = "/work/Game/Intermediate";
#endif
    BuildRunProperties p;
    CHECK(build_parse_properties(&arena, str_cstr(json), &p));
    CHECK(p.values[BUILD_PROP_CONFIGURATION_TYPE] == STR("Makefile"));
    CHECK(p.values[BUILD_PROP_RUN_COMMAND].len == 0);
    BuildLaunch launch;
    String error;
    // An unexpanded command falls back to the NMake output (relative to the
    // project directory); the working directory defaults to the project's.
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == str_cstr(program));
    CHECK(str_ends_with_nocase(launch.arguments, STR("Game.uproject\" -skipcompile")));
    CHECK(launch.working_dir == str_cstr(dir));
    // An explicit command and directory win.
#if defined(_WIN32)
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("C:\\Engine\\UnrealEditor.exe");
    p.values[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY] = STR("C:\\Engine\\");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("C:\\Engine\\UnrealEditor.exe") && launch.working_dir == STR("C:\\Engine"));
#else
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("/engine/UnrealEditor.exe");
    p.values[BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY] = STR("/engine/");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("/engine/UnrealEditor.exe") && launch.working_dir == STR("/engine"));
#endif
    // Libraries are not programs.
    p.values[BUILD_PROP_LOCAL_DEBUGGER_COMMAND] = STR("");
    p.values[BUILD_PROP_NMAKE_OUTPUT] = STR("");
    p.values[BUILD_PROP_CONFIGURATION_TYPE] = STR("StaticLibrary");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("static library"), 0) != INVALID_INDEX);
    p.values[BUILD_PROP_CONFIGURATION_TYPE] = STR("Application");
    p.values[BUILD_PROP_TARGET_PATH] = STR("out/Game.lib");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("Game.lib"), 0) != INVALID_INDEX);

    // .NET: StartProgram (StartAction Program), then RunCommand, then the target.
    request.kind = PROJECT_KIND_CSHARP;
    memset(&p, 0, sizeof(p));
    p.values[BUILD_PROP_RUN_COMMAND] = STR("dotnet");
    p.values[BUILD_PROP_RUN_ARGUMENTS] = STR("exec \"bin/App.dll\"");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error));
    CHECK(launch.program == STR("dotnet") && launch.arguments == STR("exec \"bin/App.dll\""));
    p.values[BUILD_PROP_START_ACTION] = STR("Program");
    p.values[BUILD_PROP_START_PROGRAM] = STR("tools/host.exe");
    CHECK(build_choose_launch(&arena, &request, &p, &launch, &error) && str_ends_with_nocase(launch.program, STR("host.exe")));
    CHECK(path_is_absolute(launch.program) && path_is_absolute(launch.working_dir));
    memset(&p, 0, sizeof(p));
    p.values[BUILD_PROP_OUTPUT_TYPE] = STR("Library");
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && str_find(error, STR("class library"), 0) != INVALID_INDEX);
    memset(&p, 0, sizeof(p));
    CHECK(!build_choose_launch(&arena, &request, &p, &launch, &error) && error.len);
    // Not the JSON MSBuild prints for -getProperty.
    CHECK(!build_parse_properties(&arena, STR("MSBUILD : error MSB1001: Unknown switch."), &p));
    CHECK(!build_parse_properties(&arena, STR("{\"Properties\": {\"TargetPath\": \"unterminated"), &p));

    // Console programs are told apart by the PE header's subsystem.
    static u8 pe[512];
    memset(pe, 0, sizeof(pe));
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3C] = 0x80;
    memcpy(pe + 0x80, "PE\0\0", 4);
    pe[0x80 + 4 + 20 + 68] = 3;
    CHECK(build_is_console_program(str_make((const char*)pe, sizeof(pe))));
    pe[0x80 + 4 + 20 + 68] = 2;   // Windows GUI
    CHECK(!build_is_console_program(str_make((const char*)pe, sizeof(pe))));
    CHECK(!build_is_console_program(str_make((const char*)pe, 0x90)));
    CHECK(!build_is_console_program(STR("#!/bin/sh\n")));
}

static void fake_json_string(FILE* out, const char* text) {
    fputc('"', out);
    for (const char* c = text; *c; ++c) {
        if (*c == '"' || *c == '\\') fputc('\\', out);
        fputc(*c, out);
    }
    fputc('"', out);
}

int fake_msbuild(int argc, char** argv) {
    const char* configuration = "";
    b32 query = 0;
    for (int i = 2; i < argc; ++i) {
        if (strncmp(argv[i], "-p:Configuration=", 17) == 0) configuration = argv[i] + 17;
        if (strncmp(argv[i], "-getProperty:", 13) == 0) query = 1;
    }
    if (query) {
        // What to start: this executable again, writing the marker file.
        char arguments[1024];
        snprintf(arguments, sizeof(arguments), "--fake-program \"%s.ran\"", argv[2]);
        printf("{\n  \"Properties\": {\n    \"LocalDebuggerCommand\": ");
        fake_json_string(stdout, argv[0]);
        printf(",\n    \"LocalDebuggerCommandArguments\": ");
        fake_json_string(stdout, arguments);
        printf(",\n    \"TargetPath\": \"\"\n  }\n}\n");
        return 0;
    }
    for (int i = 2; i < argc; ++i) printf("arg: %s\n", argv[i]);
    fflush(stdout);
    if (strcmp(configuration, "Slow") == 0) {
        for (u32 i = 0; i < 600; ++i) platform_sleep_ms(100);
        return 0;
    }
    if (strcmp(configuration, "Broken") == 0) {
        printf("C:\\src\\a.cpp(3): error C2065: 'y': undeclared identifier\r\n");
        fprintf(stderr, "a.cpp(9): warning C4100: unreferenced parameter\n");
        return 1;
    }
    printf("  Test.vcxproj -> built\r\n");
    return 0;
}

// An NMake command line: "--fake-nmake ACTION CONFIGURATION".
int fake_nmake(int argc, char** argv) {
    if (argc < 4) return 2;
    printf("nmake: %s %s\n", argv[2], argv[3]);
    if (strcmp(argv[3], "Broken") == 0) {
        // An error fails the build even when the exit code says success.
        printf("Game.cpp(3): error C2065: 'y': undeclared identifier\n");
        return 0;
    }
    return strcmp(argv[3], "Exit") == 0 ? 3 : 0;
}

int fake_program(int argc, char** argv) {
    if (argc < 3) return 2;
    FILE* file = fopen(argv[2], "wb");
    if (!file) return 3;
    fputs("ran", file);
    fclose(file);
    return 0;
}

struct RunnerOutput {
    char text[KB(64)];
    u32  length;
};

// Waits (draining the output) until the runner finishes.
static b32 runner_wait(BuildRunner* r, RunnerOutput* out) {
    for (u32 i = 0; i < 3000; ++i) {
        b32 busy = build_runner_busy(r);
        u32 room = (u32)sizeof(out->text) - 1 - out->length;
        out->length += build_runner_read(r, out->text + out->length, room);
        out->text[out->length] = 0;
        if (!busy) {
            out->length += build_runner_read(r, out->text + out->length, (u32)sizeof(out->text) - 1 - out->length);
            out->text[out->length] = 0;
            return 1;
        }
        platform_sleep_ms(10);
    }
    return 0;
}

static volatile u32 g_runner_notifications;

static void runner_notified(void* user) {
    (void)user;
    atomic_add_u32(&g_runner_notifications, 1);
}

static void test_build_runner(void) {
    if (g_self.len == 0) return;
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin runner test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    snprintf(path, sizeof(path), "%s/Test.vcxproj", dir);
    String project_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Test.sln", dir);
    String solution_path = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));

    static BuildRunner runner;
    static u8 block[MB(36)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    CHECK(build_runner_memory_required() <= sizeof(block));
    char override_command[1024];
    u32 length = 0;
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), g_self));
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), STR("--fake-msbuild")));
    if (!build_runner_init(&runner, &arena, str_make(override_command, length), STR(""), runner_notified, 0)) {
        CHECK(!"runner init");
        memory_shutdown(&memory);
        return;
    }
    static BuildRequest request;
    memset(&request, 0, sizeof(request));
    request.action = BUILD_ACTION_BUILD;
    request.kind = PROJECT_KIND_CPP;
    strcpy(request.project_name, "Test");
    memcpy(request.project_path, project_path.data, project_path.len);
    memcpy(request.solution_path, solution_path.data, solution_path.len);
    strcpy(request.configuration, "Debug Editor");
    strcpy(request.platform, "x64");

    static RunnerOutput out;
    // A build: MSBuild gets the arguments intact (spaces and all).
    out.length = 0;
    u32 notified = atomic_load_u32(&g_runner_notifications);
    CHECK(build_runner_start(&runner, &request));
    CHECK(!build_runner_start(&runner, &request));   // one at a time
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.errors == 0);
    CHECK(atomic_load_u32(&g_runner_notifications) > notified);
    String text = str_make(out.text, out.length);
    CHECK(str_starts_with(text, STR("------ Build started: Project: Test, Configuration: Debug Editor x64 ------")));
    CHECK(str_find(text, STR("arg: -p:Configuration=Debug Editor"), 0) != INVALID_INDEX);
    CHECK(str_find(text, project_path, 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("Test.vcxproj -> built"), 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("========== Build succeeded"), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build succeeded")));

    // A failed build counts errors and warnings from both streams.
    strcpy(request.configuration, "Broken");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 1 && runner.warnings == 1);
    CHECK(str_find(str_make(out.text, out.length), STR("error C2065"), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build failed: 1 error, 1 warning")));

    // Cancelling ends MSBuild (and what it started) at once.
    strcpy(request.configuration, "Slow");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    for (u32 i = 0; i < 500 && str_find(str_make(out.text, out.length), STR("arg: -p:Configuration=Slow"), 0) == INVALID_INDEX; ++i) {
        out.length += build_runner_read(&runner, out.text + out.length, (u32)sizeof(out.text) - 1 - out.length);
        platform_sleep_ms(10);
    }
    CHECK(build_runner_busy(&runner));
    u64 cancel_start = platform_ticks();
    build_runner_cancel(&runner);
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_CANCELLED);
    CHECK(platform_ticks_to_ms(platform_ticks() - cancel_start) < 5000.0);

    // Start: build, ask MSBuild what to run and run it.
    request.action = BUILD_ACTION_RUN;
    strcpy(request.configuration, "Debug");
    char marker[BUILD_PATH_CAPACITY + 8];
    snprintf(marker, sizeof(marker), "%s.ran", request.project_path);
    platform_delete_file(&memory.scratch, str_cstr(marker));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("Starting "), 0) != INVALID_INDEX);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Started ")));
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    // The program (a console program waits for a key on Windows) stops on request.
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_program_running(&runner));
    CHECK(!build_runner_debugger_running(&runner));   // Start runs the program itself
    platform_delete_file(&memory.scratch, str_cstr(marker));

    // Start Debugging: the debugger runs the program (see fake_raddbg).
    request.action = BUILD_ACTION_DEBUG;
    length = 0;
    CHECK(platform_append_argument(request.debugger, &length, sizeof(request.debugger), g_self));
    CHECK(platform_append_argument(request.debugger, &length, sizeof(request.debugger), STR("--fake-raddbg")));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("--fake-raddbg"), 0) != INVALID_INDEX);
    CHECK(str_find(str_make(out.text, out.length), STR("--auto_run"), 0) != INVALID_INDEX);
    CHECK(str_find(str_cstr(runner.message), STR(" in raddbg"), 0) != INVALID_INDEX);
    ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    CHECK(build_runner_debugger_running(&runner));
    // Stop ends the debugger and the program with it.
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_debugger_running(&runner));
    platform_delete_file(&memory.scratch, str_cstr(marker));

    build_runner_shutdown(&runner);
    memory_shutdown(&memory);
    test_remove_directory(dir);
}

// A missing MSBuild is an error the user can act on, not a hang.
static void test_build_runner_without_msbuild(void) {
    static BuildRunner runner;
    static u8 block[MB(36)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    if (!build_runner_init(&runner, &arena, STR(""), STR(""), 0, 0)) {
        CHECK(!"runner init");
        return;
    }
    static BuildRequest request;
    memset(&request, 0, sizeof(request));
    strcpy(request.project_name, "Test");
    strcpy(request.project_path, "Test.vcxproj");
    strcpy(request.solution_path, "Test.sln");
    static RunnerOutput out;
    out.length = 0;
    // MSBuild is looked for at start-up first.
    CHECK(runner_wait(&runner, &out) && runner.phase == BUILD_PHASE_IDLE);
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
#if !defined(_WIN32)
    CHECK(runner.result == BUILD_RESULT_ERROR && str_find(str_cstr(runner.message), STR("MSBuild was not found"), 0) == 0);
#else
    // A Windows test machine normally has Visual Studio, so only the outcome is checked.
    CHECK(runner.result != BUILD_RESULT_NONE);
#endif
    build_runner_shutdown(&runner);
}

static void test_set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// One arena may hold both the value and the conversion: the value stays.
static void test_platform_environment_one_arena(void) {
    test_set_environment("JOOBALLIN_TEST_VALUE", "C:\\Program Files (x86)");
    static u8 block[KB(4)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "environment");
    String first = str_make("", 0), second = str_make("", 0);
    CHECK(platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &first));
    CHECK(platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &second));
    String joined = str_concat(&arena, first, STR("\\vswhere.exe"));
    CHECK(first == STR("C:\\Program Files (x86)") && second == first);
    CHECK(joined == STR("C:\\Program Files (x86)\\vswhere.exe"));
    test_set_environment("JOOBALLIN_TEST_VALUE", 0);
    CHECK(!platform_environment(&arena, &arena, "JOOBALLIN_TEST_VALUE", &first));
}

// A fake Program Files folder with Visual Studio installs in it.
struct TestInstalls {
    char dirs[64][512];   // made, in order
    u32  dir_count;
};

static void test_installs_directory(TestInstalls* t, const char* path) {
    if (test_make_directory(path) && t->dir_count < ARRAY_COUNT(t->dirs)) {
        snprintf(t->dirs[t->dir_count++], sizeof(t->dirs[0]), "%s", path);
    }
}

// Makes <root>/Microsoft Visual Studio/<version>/<edition>, with
// MSBuild/Current/Bin/MSBuild.exe in it when `msbuild` is set. `out` gets
// the absolute path of MSBuild.exe as the search reports it.
static void test_install(TestInstalls* t, String abs_root, const char* root, const char* version,
                         const char* edition, b32 msbuild, char* out, u32 capacity) {
    static const char* const parts[] = { "Microsoft Visual Studio", 0, 0, "MSBuild", "Current", "Bin" };
    char path[512];
    snprintf(path, sizeof(path), "%s", root);
    test_installs_directory(t, path);
    u32 count = msbuild ? ARRAY_COUNT(parts) : 3;
    for (u32 i = 0; i < count; ++i) {
        const char* part = i == 1 ? version : i == 2 ? edition : parts[i];
        size_t used = strlen(path);
        snprintf(path + used, sizeof(path) - used, "/%s", part);
        test_installs_directory(t, path);
    }
    if (!msbuild) return;
    size_t used = strlen(path);
    snprintf(path + used, sizeof(path) - used, "/MSBuild.exe");
    CHECK(test_write_file(path, "x"));
    if (out) {
        snprintf(out, capacity, "%.*s" PATH_SEP_STR "Microsoft Visual Studio" PATH_SEP_STR "%s" PATH_SEP_STR "%s"
                 PATH_SEP_STR "MSBuild" PATH_SEP_STR "Current" PATH_SEP_STR "Bin" PATH_SEP_STR "MSBuild.exe",
                 (int)abs_root.len, abs_root.data, version, edition);
    }
}

static void test_installs_remove(TestInstalls* t) {
    for (u32 i = t->dir_count; i > 0; --i) {
        char file[600];
        snprintf(file, sizeof(file), "%s/MSBuild.exe", t->dirs[i - 1]);
        remove(file);
        test_remove_directory(t->dirs[i - 1]);
    }
    t->dir_count = 0;
}

// Visual Studio's default folders: Visual Studio 2026 ("18") is newer than
// 2022, and a full edition wins over Build Tools and previews.
static void test_find_msbuild_folders(void) {
    static TestInstalls t;
    t.dir_count = 0;
    char dir[160], programs[200], x86[200];
    snprintf(dir, sizeof(dir), "jooballin msbuild test %llu", (unsigned long long)platform_ticks());
    snprintf(programs, sizeof(programs), "%s/Program Files", dir);
    snprintf(x86, sizeof(x86), "%s/Program Files (x86)", dir);
    test_installs_directory(&t, dir);
    static u8 block[KB(64)], scratch_block[KB(256)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "find");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    test_installs_directory(&t, programs);
    test_installs_directory(&t, x86);
    String roots[2] = { platform_absolute_path(&arena, &scratch, str_cstr(programs)),
                        platform_absolute_path(&arena, &scratch, str_cstr(x86)) };
    String found = str_make("", 0);
    CHECK(!build_find_msbuild_in(&arena, &scratch, roots, 2, &found));

    static char vs2022[600], community[600], insiders[600], build_tools[600];
    test_install(&t, roots[0], programs, "2022", "Enterprise", 1, vs2022, sizeof(vs2022));
    test_install(&t, roots[0], programs, "18", "Insiders", 1, insiders, sizeof(insiders));
    test_install(&t, roots[0], programs, "18", "Professional", 0, 0, 0);   // without MSBuild
    test_install(&t, roots[0], programs, "18", "Community", 1, community, sizeof(community));
    test_install(&t, roots[1], x86, "18", "BuildTools", 1, build_tools, sizeof(build_tools));
    test_install(&t, roots[0], programs, "Installer", "resources", 0, 0, 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(community));
    CHECK(remove(community) == 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(build_tools));
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 1, &found) && found == str_cstr(insiders));
    CHECK(remove(insiders) == 0 && remove(build_tools) == 0);
    CHECK(build_find_msbuild_in(&arena, &scratch, roots, 2, &found) && found == str_cstr(vs2022));

    CHECK(build_toolchain_msbuild(build_toolchain_text(&arena, str_cstr(vs2022))) == str_cstr(vs2022));
    CHECK(build_toolchain_msbuild(STR("# msbuild=a\r\n\r\n MSBuild = C:\\VS\\MSBuild.exe \r\n")) ==
          STR("C:\\VS\\MSBuild.exe"));
    CHECK(build_toolchain_msbuild(STR("other=1\n")).len == 0);
    test_installs_remove(&t);
}

static b32 test_runner_located(BuildRunner* r) {
    static RunnerOutput out;
    out.length = 0;
    return runner_wait(r, &out) && atomic_load_u32(&r->phase) == BUILD_PHASE_IDLE;
}

static String test_quoted(Arena* arena, const char* path) {
    char line[1024];
    u32 length = 0;
    if (!platform_append_argument(line, &length, sizeof(line), str_cstr(path))) return str_make("", 0);
    return str_copy(arena, str_make(line, length));
}

// MSBuild is looked for at start-up and kept in the toolchain file; later
// starts use the one kept while it exists.
static void test_build_runner_finds_msbuild(void) {
    static TestInstalls t;
    t.dir_count = 0;
    char dir[160], programs[200], x86[200], toolchain[220];
    snprintf(dir, sizeof(dir), "jooballin toolchain test %llu", (unsigned long long)platform_ticks());
    snprintf(programs, sizeof(programs), "%s/Program Files", dir);
    snprintf(x86, sizeof(x86), "%s/Program Files (x86)", dir);
    snprintf(toolchain, sizeof(toolchain), "%s/toolchain.ini", dir);
    test_installs_directory(&t, dir);
    test_installs_directory(&t, programs);
    test_installs_directory(&t, x86);
    static u8 block[KB(64)], scratch_block[KB(64)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "toolchain");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String abs_programs = platform_absolute_path(&arena, &scratch, str_cstr(programs));
    String abs_x86 = platform_absolute_path(&arena, &scratch, str_cstr(x86));
    String toolchain_path = platform_absolute_path(&arena, &scratch, str_cstr(toolchain));

    // Visual Studio is found where the environment says Program Files is.
    static char saved_programs[1024], saved_x86[1024];
    const char* value = getenv("ProgramFiles");
    b32 had_programs = value != 0;
    snprintf(saved_programs, sizeof(saved_programs), "%s", value ? value : "");
    value = getenv("ProgramFiles(x86)");
    b32 had_x86 = value != 0;
    snprintf(saved_x86, sizeof(saved_x86), "%s", value ? value : "");
    char text[600];
    snprintf(text, sizeof(text), "%.*s", (int)abs_programs.len, abs_programs.data);
    test_set_environment("ProgramFiles", text);
    snprintf(text, sizeof(text), "%.*s", (int)abs_x86.len, abs_x86.data);
    test_set_environment("ProgramFiles(x86)", text);

    static BuildRunner runner;
    static u8 runner_block[MB(36)];
    Arena runner_arena;
    static char vs2022[600], vs2026[600];
    test_install(&t, abs_programs, programs, "2022", "Community", 1, vs2022, sizeof(vs2022));
    test_install(&t, abs_programs, programs, "18", "Community", 1, vs2026, sizeof(vs2026));

    // Found at start-up, newest first, and kept.
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, vs2026));
        String kept = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, toolchain_path, &kept));
        CHECK(build_toolchain_msbuild(kept) == str_cstr(vs2026));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    // The one kept (here chosen by hand) is used while it exists.
    String chosen = build_toolchain_text(&arena, str_cstr(vs2022));
    snprintf(text, sizeof(text), "%.*s", (int)chosen.len, chosen.data);
    CHECK(test_write_file(toolchain, text));
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, vs2022));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    // Gone, it is looked for again; with nothing installed, every build
    // looks again, so an install made meanwhile is used.
    CHECK(remove(vs2022) == 0 && remove(vs2026) == 0);
    arena_init(&runner_arena, runner_block, sizeof(runner_block), "runner");
    if (build_runner_init(&runner, &runner_arena, STR(""), toolchain_path, 0, 0)) {
        CHECK(test_runner_located(&runner));
        CHECK(!runner.msbuild_found);
        static char build_tools[600];
        test_install(&t, abs_x86, x86, "18", "BuildTools", 1, build_tools, sizeof(build_tools));
        static BuildRequest request;
        memset(&request, 0, sizeof(request));
        strcpy(request.project_name, "Test");
        strcpy(request.project_path, "Test.vcxproj");
        strcpy(request.solution_path, "Test.sln");
        CHECK(build_runner_start(&runner, &request));
        static RunnerOutput out;
        out.length = 0;
        CHECK(runner_wait(&runner, &out) && runner.phase == BUILD_PHASE_DONE);
        CHECK(str_cstr(runner.msbuild) == test_quoted(&arena, build_tools));
        String kept = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, toolchain_path, &kept));
        CHECK(build_toolchain_msbuild(kept) == str_cstr(build_tools));
        build_runner_shutdown(&runner);
    } else {
        CHECK(!"runner init");
    }

    test_set_environment("ProgramFiles", had_programs ? saved_programs : 0);
    test_set_environment("ProgramFiles(x86)", had_x86 ? saved_x86 : 0);
    remove(toolchain);
    test_installs_remove(&t);
}

static b32 test_write_text(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (!file) return 0;
    b32 ok = fputs(text, file) >= 0;
    return fclose(file) == 0 && ok;
}

static void test_nmake_request(BuildRequest* request, String project, String solution, const char* configuration) {
    memset(request, 0, sizeof(*request));
    request->action = BUILD_ACTION_BUILD;
    request->kind = PROJECT_KIND_CPP;
    strcpy(request->project_name, "Game");
    memcpy(request->project_path, project.data, project.len);
    memcpy(request->solution_path, solution.data, solution.len);
    strcpy(request->configuration, configuration);
    strcpy(request->platform, "x64");
}

// Unreal Engine's projects are Makefile projects: what Build runs is the
// NMake command line of the configuration, found without MSBuild.
static void test_build_nmake_evaluation(void) {
    char dir[160], path[512];
    snprintf(dir, sizeof(dir), "jooballin nmake test %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    snprintf(path, sizeof(path), "%s/Engine", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles", dir);
    CHECK(test_make_directory(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj", dir);
    CHECK(test_write_text(path,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<Project DefaultTargets=\"Build\" ToolsVersion=\"17.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
        "  <ItemGroup Label=\"ProjectConfigurations\">\n"
        "    <ProjectConfiguration Include=\"Development_Editor|x64\"><Configuration>Development_Editor</Configuration>"
        "<Platform>x64</Platform></ProjectConfiguration>\n"
        "  </ItemGroup>\n"
        "  <PropertyGroup Label=\"Globals\">\n"
        "    <Configuration>Ignored</Configuration>\n"
        "    <Flags>-a</Flags>\n"
        "    <Flags>$(Flags) -b</Flags>\n"
        "  </PropertyGroup>\n"
        "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.Default.props\" />\n"
        "  <PropertyGroup Condition=\"'$(Configuration)'=='Development_Editor' or '$(Configuration)'=='Unknown'\" "
        "Label=\"Configuration\">\n"
        "    <ConfigurationType>Makefile</ConfigurationType>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\" Label=\"Configuration\">\n"
        "    <ConfigurationType>Application</ConfigurationType>\n"
        "  </PropertyGroup>\n"
        "  <ImportGroup Label=\"PropertySheets\">\n"
        "    <Import Project=\"..\\..\\Engine\\Build.props\" Condition=\"Exists('..\\..\\Engine\\Build.props') and "
        "!Exists('Missing.props') And Exists('$(MSBuildThisFileDirectory)..')\" />\n"
        "    <Import Project=\"Missing.props\" />\n"
        "  </ImportGroup>\n"
        "  <Choose>\n"
        "    <When Condition=\"'$(Platform)'=='Win32'\"><PropertyGroup><Arch>x86</Arch></PropertyGroup></When>\n"
        "    <When Condition=\" '$(Platform)' == 'X64' \"><PropertyGroup><Arch>x64</Arch></PropertyGroup></When>\n"
        "    <When Condition=\"true\"><PropertyGroup><Arch>second</Arch></PropertyGroup></When>\n"
        "    <Otherwise><PropertyGroup><Arch>other</Arch></PropertyGroup></Otherwise>\n"
        "  </Choose>\n"
        "  <PropertyGroup Condition=\"'$(Undefined)'=='' and ('$(Tools)' &gt;= '17.0' or false)\"><Recent>yes</Recent>"
        "</PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Tools)' &lt; '17.2'\"><Recent>no</Recent></PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Development_Editor|x64'\">\n"
        "    <IncludePath />\n"
        "    <OutDir>$(ProjectDir)..\\..\\Binaries\\</OutDir>\n"
        "    <NMakeBuildCommandLine>$(BuildBatchScript) GameEditor Win64 Development "
        "-Project=&quot;$(SolutionDir)Game.uproject&quot; -architecture=$(Arch) $(Flags)</NMakeBuildCommandLine>\n"
        "    <NMakeCleanCommandLine>$(CleanBatchScript) GameEditor%3B100%25</NMakeCleanCommandLine>\n"
        "    <NMakeOutput>$(OutDir)GameEditor.exe</NMakeOutput>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\">\n"
        "    <NMakeBuildCommandLine>wrong</NMakeBuildCommandLine>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup Condition=\"'$(Configuration)'=='Unknown'\">\n"
        "    <NMakeBuildCommandLine>$(JooballinNotDefined)\\Build.bat</NMakeBuildCommandLine>\n"
        "  </PropertyGroup>\n"
        "  <PropertyGroup>\n"
        "    <Unknown>$(JooballinNotDefined)\\x</Unknown>\n"
        "    <Function>$([System.IO.Path]::Combine('a', 'b'))</Function>\n"
        "    <FromEnvironment>$(PATH)</FromEnvironment>\n"
        "    <Unsupported Condition=\"$(Tools.StartsWith('17'))\">yes</Unsupported>\n"
        "    <Multiline>\n      first\n      second\n    </Multiline>\n"
        "  </PropertyGroup>\n"
        "  <ItemGroup><ClCompile Include=\"..\\..\\Source\\Game.cpp\" /></ItemGroup>\n"
        "  <Target Name=\"Build\"><PropertyGroup><NMakeBuildCommandLine>target</NMakeBuildCommandLine></PropertyGroup>"
        "</Target>\n"
        "</Project>\n"));
    snprintf(path, sizeof(path), "%s/Engine/Build.props", dir);
    CHECK(test_write_text(path,
        "<Project>\n  <PropertyGroup>\n    <Tools>17.10</Tools>\n"
        "    <BuildBatchScript>&quot;$(MSBuildThisFileDirectory)Build Scripts\\Build.bat&quot;</BuildBatchScript>\n"
        "    <CleanBatchScript>Clean.bat</CleanBatchScript>\n  </PropertyGroup>\n</Project>\n"));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj.user", dir);
    CHECK(test_write_text(path,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<Project ToolsVersion=\"Current\">\n"
        "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='Development_Editor|x64'\">\n"
        "    <LocalDebuggerCommand>$(TargetPath)</LocalDebuggerCommand>\n"
        "    <LocalDebuggerCommandArguments>&quot;$(SolutionDir)Game.uproject&quot; -skipcompile"
        "</LocalDebuggerCommandArguments>\n"
        "  </PropertyGroup>\n</Project>\n"));

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* arena = &memory.files;
    snprintf(path, sizeof(path), "%s", dir);
    String base = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Intermediate/ProjectFiles/Game.vcxproj", dir);
    String project = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Game.sln", dir);
    String solution = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    static BuildRequest request;
    test_nmake_request(&request, project, solution, "Development_Editor");

    static BuildEvaluation e;
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    CHECK(e.files == 3 && !e.truncated);   // the project, the import that exists and the .user file
    String unresolved;
    CHECK(build_evaluation_value(&e, STR("ConfigurationType"), &unresolved) == STR("Makefile") && unresolved.len == 0);
    // Global properties win; values build on earlier ones; the first When that holds is taken.
    CHECK(build_evaluation_value(&e, STR("configuration"), 0) == STR("Development_Editor"));
    CHECK(build_evaluation_value(&e, STR("Flags"), 0) == STR("-a -b"));
    CHECK(build_evaluation_value(&e, STR("Arch"), 0) == STR("x64"));
    CHECK(build_evaluation_value(&e, STR("Recent"), 0) == STR("yes"));   // versions compare by part
    CHECK(build_evaluation_value(&e, STR("IncludePath"), &unresolved).len == 0 && unresolved.len == 0);
    CHECK(build_evaluation_value(&e, STR("Multiline"), 0) == STR("first\n      second"));
    CHECK(build_evaluation_value(&e, STR("FromEnvironment"), &unresolved).len > 0 && unresolved.len == 0);
    // What only MSBuild knows stays, and is reported.
    CHECK(build_evaluation_value(&e, STR("Unknown"), &unresolved) == STR("$(JooballinNotDefined)\\x"));
    CHECK(unresolved == STR("$(JooballinNotDefined)"));
    build_evaluation_value(&e, STR("Function"), &unresolved);
    CHECK(unresolved == STR("$([System.IO.Path]::Combine('a', 'b'))"));
    CHECK(build_evaluation_value(&e, STR("Unsupported"), 0).len == 0);   // a condition not understood is false
    CHECK(build_evaluation_value(&e, STR("Missing"), &unresolved).len == 0 && unresolved.len == 0);

    char expected[2048];
    snprintf(expected, sizeof(expected),
             "\"%.*s" PATH_SEP_STR "Engine" PATH_SEP_STR "Build Scripts\\Build.bat\" GameEditor Win64 Development "
             "-Project=\"%.*s" PATH_SEP_STR "Game.uproject\" -architecture=x64 -a -b",
             (int)base.len, base.data, (int)base.len, base.data);
    BuildNmake nmake;
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(nmake.makefile && nmake.count == 1 && nmake.names[0] == STR("NMakeBuildCommandLine"));
    CHECK(nmake.commands[0] == str_cstr(expected) && nmake.unresolved.len == 0);
    if (nmake.commands[0] != str_cstr(expected)) printf("%.*s\n", (int)nmake.commands[0].len, nmake.commands[0].data);
    build_nmake_commands(&e, BUILD_ACTION_RUN, &nmake);
    CHECK(nmake.count == 1 && nmake.commands[0] == str_cstr(expected));
    build_nmake_commands(&e, BUILD_ACTION_CLEAN, &nmake);
    CHECK(nmake.count == 1 && nmake.commands[0] == STR("Clean.bat GameEditor;100%"));
    // Without its own command line, Rebuild is Clean then Build.
    build_nmake_commands(&e, BUILD_ACTION_REBUILD, &nmake);
    CHECK(nmake.count == 2 && nmake.names[0] == STR("NMakeCleanCommandLine") && nmake.names[1] == STR("NMakeBuildCommandLine"));

    // Start: the NMake output with the .user file's arguments, from the project directory.
    BuildRunProperties properties;
    CHECK(build_evaluation_run_properties(&e, &properties, &unresolved) && unresolved.len == 0);
    BuildLaunch launch;
    String error;
    CHECK(build_choose_launch(arena, &request, &properties, &launch, &error));
    snprintf(expected, sizeof(expected), "%.*s" PATH_SEP_STR "Binaries" PATH_SEP_STR "GameEditor.exe", (int)base.len, base.data);
    CHECK(launch.program == str_cstr(expected));
    snprintf(expected, sizeof(expected), "\"%.*s" PATH_SEP_STR "Game.uproject\" -skipcompile", (int)base.len, base.data);
    CHECK(launch.arguments == str_cstr(expected));
    CHECK(launch.working_dir == path_directory(project));

    // Another configuration of the same project is not a Makefile project.
    arena_reset(arena);
    test_nmake_request(&request, project, solution, "Debug");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(!nmake.makefile && nmake.count == 0);
    // A command line referring to what only MSBuild knows is reported.
    arena_reset(arena);
    test_nmake_request(&request, project, solution, "Unknown");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));
    build_nmake_commands(&e, BUILD_ACTION_BUILD, &nmake);
    CHECK(nmake.makefile && nmake.unresolved == STR("$(JooballinNotDefined)"));
    CHECK(nmake.unresolved_in == STR("NMakeBuildCommandLine"));
    // A missing or broken project file cannot be evaluated.
    arena_reset(arena);
    snprintf(path, sizeof(path), "%s/Engine/Build.props", dir);
    String props = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    test_nmake_request(&request, props, solution, "Debug");
    CHECK(build_evaluate(&e, arena, &memory.scratch, &request));   // any MSBuild file is a project
    test_nmake_request(&request, solution, solution, "Debug");
    CHECK(!build_evaluate(&e, arena, &memory.scratch, &request));

    memory_shutdown(&memory);
    const char* files[] = { "Intermediate/ProjectFiles/Game.vcxproj", "Intermediate/ProjectFiles/Game.vcxproj.user",
                            "Engine/Build.props" };
    for (u32 i = 0; i < ARRAY_COUNT(files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        CHECK(remove(path) == 0);
    }
    const char* dirs[] = { "Intermediate/ProjectFiles", "Intermediate", "Engine", "" };
    for (u32 i = 0; i < ARRAY_COUNT(dirs); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, dirs[i]);
        test_remove_directory(path);
    }
}

static void test_build_nmake_scripts(void) {
    static u8 block[KB(16)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "scripts");
    char line[256];
    u32 length = 0;
#if defined(_WIN32)
    CHECK(build_script_text(&arena, STR("first\nsecond\r\nthird")) == STR("chcp 65001>nul\r\nfirst\r\nsecond\r\nthird\r\n"));
    CHECK(build_script_command(STR("C:\\Program Files (x86)\\a b\\s.cmd"), line, &length, sizeof(line)));
    CHECK(strcmp(line, "cmd.exe /Q /D /S /C \"\"C:\\Program Files (x86)\\a b\\s.cmd\"\"") == 0);
#else
    CHECK(build_script_text(&arena, STR("first\nsecond\r\nthird")) == STR("first\nsecond\nthird\n"));
    CHECK(build_script_command(STR("/a b/s.sh"), line, &length, sizeof(line)));
    CHECK(strcmp(line, "'/bin/sh' '/a b/s.sh'") == 0);
#endif
    // Too small a buffer leaves the line as it was.
    u32 before = length;
    CHECK(!build_script_command(STR("/a b/s.sh"), line, &length, 12) && length == before);
}

static void test_count_entry(void* user, String name, b32 is_directory) {
    (void)name;
    (void)is_directory;
    ++*(u32*)user;
}

// Building and starting an NMake project runs its command lines, not MSBuild.
static void test_build_runner_nmake(void) {
    if (g_self.len == 0) return;
    char dir[160], path[256];
    snprintf(dir, sizeof(dir), "jooballin nmake runner %llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    String project = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    snprintf(path, sizeof(path), "%s/Game.sln", dir);
    String solution = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    static char xml[8192];
    snprintf(xml, sizeof(xml),
             "<Project>\n  <PropertyGroup>\n    <ConfigurationType>Makefile</ConfigurationType>\n"
             "    <Self>%.*s</Self>\n"
             "    <NMakeBuildCommandLine>&quot;$(Self)&quot; --fake-nmake build $(Configuration)</NMakeBuildCommandLine>\n"
             "    <NMakeCleanCommandLine>&quot;$(Self)&quot; --fake-nmake clean $(Configuration)</NMakeCleanCommandLine>\n"
             "    <NMakeOutput>$(Self)</NMakeOutput>\n"
             "    <LocalDebuggerCommandArguments>--fake-program &quot;$(MSBuildProjectFullPath).ran&quot;"
             "</LocalDebuggerCommandArguments>\n  </PropertyGroup>\n"
             "  <PropertyGroup Condition=\"'$(Configuration)'=='NoClean'\"><NMakeCleanCommandLine /></PropertyGroup>\n"
             "  <PropertyGroup Condition=\"'$(Configuration)'=='Unknown'\">\n"
             "    <NMakeBuildCommandLine>$(JooballinNotDefined)</NMakeBuildCommandLine>\n  </PropertyGroup>\n"
             "</Project>\n",
             (int)g_self.len, g_self.data);
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    CHECK(test_write_text(path, xml));

    static BuildRunner runner;
    static u8 block[MB(36)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "runner");
    // On Windows a stand-in MSBuild shows whether MSBuild ran; elsewhere there is none.
    char override_command[1024];
    u32 length = 0;
#if defined(_WIN32)
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), g_self));
    CHECK(platform_append_argument(override_command, &length, sizeof(override_command), STR("--fake-msbuild")));
#endif
    if (!build_runner_init(&runner, &arena, str_make(override_command, length), STR(""), 0, 0)) {
        CHECK(!"runner init");
        memory_shutdown(&memory);
        return;
    }
    static BuildRequest request;
    static RunnerOutput out;
    test_nmake_request(&request, project, solution, "Debug");
    out.length = 0;
    CHECK(runner_wait(&runner, &out));   // looking for MSBuild at start-up
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    String text = str_make(out.text, out.length);
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.errors == 0);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(text, STR("--fake-nmake build Debug\n"), 0) != INVALID_INDEX);   // the command line is shown
    CHECK(str_find(text, STR("nmake: build Debug"), 0) != INVALID_INDEX);
    CHECK(str_find(text, STR("arg: "), 0) == INVALID_INDEX);   // MSBuild did not run
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build succeeded")));

    // Rebuild without its own command line: Clean, then Build.
    request.action = BUILD_ACTION_REBUILD;
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    text = str_make(out.text, out.length);
    u32 clean = str_find(text, STR("nmake: clean Debug"), 0);
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && clean != INVALID_INDEX);
    CHECK(str_find(text, STR("nmake: build Debug"), 0) != INVALID_INDEX && str_find(text, STR("nmake: build Debug"), 0) > clean);
    // An action without a command line is skipped with a warning.
    request.action = BUILD_ACTION_CLEAN;
    strcpy(request.configuration, "NoClean");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && runner.warnings == 1);
    CHECK(str_find(str_make(out.text, out.length), STR("NMakeCleanCommandLine is not set for NoClean|x64"), 0) != INVALID_INDEX);
    // Errors fail the build even with a zero exit code; so does an exit code.
    request.action = BUILD_ACTION_BUILD;
    strcpy(request.configuration, "Broken");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 1);
    strcpy(request.configuration, "Exit");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_FAILED && runner.errors == 0);
    CHECK(str_starts_with(str_cstr(runner.message), STR("Build failed: 0 errors")));

    // Start runs the NMake output with the debugger arguments.
    request.action = BUILD_ACTION_RUN;
    strcpy(request.configuration, "Debug");
    char marker[BUILD_PATH_CAPACITY + 8];
    snprintf(marker, sizeof(marker), "%s.ran", request.project_path);
    platform_delete_file(&memory.scratch, str_cstr(marker));
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED);
    if (runner.result != BUILD_RESULT_SUCCEEDED) printf("%s\n", out.text);
    CHECK(str_find(str_make(out.text, out.length), STR("arg: "), 0) == INVALID_INDEX);
    b32 ran = 0;
    for (u32 i = 0; i < 1000 && !ran; ++i) {
        ran = platform_file_exists(&memory.scratch, str_cstr(marker));
        if (!ran) platform_sleep_ms(10);
    }
    CHECK(ran);
    build_runner_stop_program(&runner);
    for (u32 i = 0; i < 500 && build_runner_program_running(&runner); ++i) platform_sleep_ms(10);
    CHECK(!build_runner_program_running(&runner));
    platform_delete_file(&memory.scratch, str_cstr(marker));

    // A command line that refers to what only MSBuild knows is built with MSBuild.
    request.action = BUILD_ACTION_BUILD;
    strcpy(request.configuration, "Unknown");
    out.length = 0;
    CHECK(build_runner_start(&runner, &request));
    CHECK(runner_wait(&runner, &out));
    text = str_make(out.text, out.length);
    CHECK(str_find(text, STR("NMakeBuildCommandLine refers to $(JooballinNotDefined), which only MSBuild can evaluate"), 0) !=
          INVALID_INDEX);
#if defined(_WIN32)
    CHECK(runner.result == BUILD_RESULT_SUCCEEDED && str_find(text, STR("arg: -t:Build"), 0) != INVALID_INDEX);
#else
    CHECK(runner.result == BUILD_RESULT_ERROR && str_find(str_cstr(runner.message), STR("MSBuild was not found"), 0) == 0);
#endif

    build_runner_shutdown(&runner);
    // The scripts are gone.
    snprintf(path, sizeof(path), "%s/.jooballin", dir);
    String scripts = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(path));
    u32 entries = 0;
    CHECK(platform_list_directory(&memory.scratch, scripts, test_count_entry, &entries) && entries == 0);
    memory_shutdown(&memory);
    test_remove_directory(path);
    snprintf(path, sizeof(path), "%s/Game.vcxproj", dir);
    CHECK(remove(path) == 0);
    test_remove_directory(dir);
}

void run_build_tests(void) {
    test_build_configurations_sln_unreal();
    test_build_configurations_slnx();
    test_build_selection_persists();
    test_build_command_lines();
    test_build_restores_nuget_projects();
    test_build_choose_launch();
    test_build_runner();
    test_build_runner_without_msbuild();
    test_platform_environment_one_arena();
    test_find_msbuild_folders();
    test_build_runner_finds_msbuild();
    test_build_nmake_evaluation();
    test_build_nmake_scripts();
    test_build_runner_nmake();
}
