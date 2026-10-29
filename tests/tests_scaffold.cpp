// tests_scaffold.cpp - tests of creating solutions, projects and items, and editing project files.
#include "tests.h"

// ---------------------------------------------------------------------------
// New solutions and projects

static void test_scaffold_names_and_paths(void) {
    // Names Visual Studio accepts, and the ones it refuses.
    CHECK(scaffold_check_name(STR("Project1")) == 0);
    CHECK(scaffold_check_name(STR("My Game.Core")) == 0);
    CHECK(scaffold_check_name(STR("Caf\xC3\xA9")) == 0);
    CHECK(scaffold_check_name(STR("COM10")) == 0);
    const char* refused[] = { "", "a/b", "a\\b", "a:b", "a&b", "a#b", "a%b", "a*b", "a?b", "a\"b", "a<b", "a|b",
                              " lead", "trail ", "trail.", ".", "..", "CON", "con.Tools", "Nul", "COM1", "lpt9",
                              "tab\there" };
    for (u32 i = 0; i < ARRAY_COUNT(refused); ++i) CHECK(scaffold_check_name(str_cstr(refused[i])) != 0);
    char long_name[SCAFFOLD_NAME_MAX + 2];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    CHECK(scaffold_check_name(str_cstr(long_name)) != 0);
    long_name[SCAFFOLD_NAME_MAX] = 0;
    CHECK(scaffold_check_name(str_cstr(long_name)) == 0);

    CHECK(scaffold_check_location(STR("C:\\Projects")) == 0);
    CHECK(scaffold_check_location(STR("/home/user/src")) == 0);
    CHECK(scaffold_check_location(STR("\\\\server\\share\\src")) == 0);
    CHECK(scaffold_check_location(STR("")) != 0);
    CHECK(scaffold_check_location(STR("relative\\dir")) != 0);
    CHECK(scaffold_check_location(STR("C:\\a|b")) != 0);
    CHECK(scaffold_check_location(STR("C:\\a:b")) != 0);
    CHECK(scaffold_check_location(STR("C:\\*")) != 0);

    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    Arena* a = &memory.scratch;
    // <location>\<name>\<name>.<extension>, trailing separators ignored.
    CHECK_STR(scaffold_path(a, STR("C:\\src\\"), STR("Game"), SCAFFOLD_SOLUTION, 1),
              "C:\\src" PATH_SEP_STR "Game" PATH_SEP_STR "Game.slnx");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Game"), SCAFFOLD_SOLUTION, 0),
              "/src" PATH_SEP_STR "Game" PATH_SEP_STR "Game.sln");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Core"), SCAFFOLD_CPP_PROJECT, 0),
              "/src" PATH_SEP_STR "Core" PATH_SEP_STR "Core.vcxproj");
    CHECK_STR(scaffold_path(a, STR("/src"), STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1),
              "/src" PATH_SEP_STR "Tools" PATH_SEP_STR "Tools.csproj");

    // Project paths as solutions write them.
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("C:\\src\\Sol\\Game\\Game.vcxproj"), '\\'),
              "Game\\Game.vcxproj");
    CHECK_STR(scaffold_relative_path(a, STR("c:\\SRC\\sol\\"), STR("C:\\src\\Sol\\Game\\Game.vcxproj"), '/'),
              "Game/Game.vcxproj");
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("C:\\src\\Other\\Lib\\Lib.csproj"), '\\'),
              "..\\Other\\Lib\\Lib.csproj");
    CHECK_STR(scaffold_relative_path(a, STR("C:\\src\\Sol"), STR("D:\\Lib\\Lib.csproj"), '\\'), "D:\\Lib\\Lib.csproj");
    CHECK_STR(scaffold_relative_path(a, STR("/home/u/Sol"), STR("/home/u/Sol/P/P.csproj"), '/'), "P/P.csproj");

    // GUIDs: version 4, the same for the same seed, formatted both ways.
    char text[39], other[39];
    scaffold_guid_format(scaffold_guid(42), 1, 1, text);
    CHECK(strlen(text) == 38 && text[0] == '{' && text[37] == '}' && text[9] == '-' && text[15] == '4');
    CHECK(strchr("89AB", text[20]) != 0);
    scaffold_guid_format(scaffold_guid(42), 0, 0, other);
    CHECK(strlen(other) == 36 && other[14] == '4');
    for (u32 i = 0; i < 36; ++i) CHECK(char_lower(text[i + 1]) == other[i]);
    scaffold_guid_format(scaffold_guid(43), 1, 1, other);
    CHECK(strcmp(text, other) != 0);
    memory_shutdown(&memory);
}

// How many times `needle` occurs in `text`.
static u32 test_count(String text, const char* needle) {
    u32 count = 0;
    for (u32 at = 0; (at = str_find(text, str_cstr(needle), at)) != INVALID_INDEX; ++at) ++count;
    return count;
}

static void test_scaffold_edits_solution_files(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    ScaffoldGuid game = scaffold_guid(1);
    ScaffoldGuid lib = scaffold_guid(2);
    char game_guid[39];
    scaffold_guid_format(game, 1, 1, game_guid);
    String out = str_make("", 0);
    const char* error = 0;

    // A blank .sln has no projects and no configurations.
    String sln = scaffold_solution_text(a, 0, scaffold_guid(3));
    CHECK(str_starts_with(sln, STR("\xEF\xBB\xBF\r\nMicrosoft Visual Studio Solution File, Format Version 12.00\r\n")));
    String blank = text_decode_to_utf8(a, sln);
    solution_parse_sln(&f.sol, &f.memory, blank);
    CHECK(f.sol.project_count == 0 && f.sol.config_count == 0 && f.sol.diagnostic_count == 0);

    // The first C++ project brings Visual Studio's configurations.
    CHECK(scaffold_add_to_sln(a, blank, STR("Game"), STR("Game\\Game.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error));
    String with_game = out;
    CHECK(test_count(with_game, "\r\n") == test_count(with_game, "\n"));   // CRLF kept
    CHECK(str_find(with_game, STR("Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"Game\", "
                                  "\"Game\\Game.vcxproj\", \""), 0) != INVALID_INDEX);
    char line[128];
    snprintf(line, sizeof(line), "\t\t%s.Debug|x86.ActiveCfg = Debug|Win32\r\n", game_guid);
    CHECK(str_find(with_game, str_cstr(line), 0) != INVALID_INDEX);
    snprintf(line, sizeof(line), "\t\t%s.Release|x64.Build.0 = Release|x64\r\n", game_guid);
    CHECK(str_find(with_game, str_cstr(line), 0) != INVALID_INDEX);
    CHECK(str_find(with_game, STR("SolutionGuid = "), 0) != INVALID_INDEX);   // the rest is kept
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, with_game);
    CHECK(f.sol.project_count == 1 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 1) {
        CHECK_STR(f.sol.projects[0].name, "Game");
        CHECK(f.sol.projects[0].kind == PROJECT_KIND_CPP);
    }
    if (f.sol.config_count == 4) {
        CHECK_STR(f.sol.configs[1].configuration, "Debug");
        CHECK_STR(f.sol.configs[1].platform, "x86");
    }
    CHECK(f.sol.config_rule_count >= 4);

    // A C# project maps the existing configurations to Any CPU.
    CHECK(scaffold_add_to_sln(a, with_game, STR("Lib"), STR("..\\Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                              &error));
    CHECK(test_count(out, "GlobalSection(SolutionConfigurationPlatforms)") == 1);
    CHECK(test_count(out, "GlobalSection(ProjectConfigurationPlatforms)") == 1);
    CHECK(test_count(out, "Any CPU") == 8);
    CHECK(str_find(out, STR("EndProject\r\nProject(\"{9A19103F-16F7-4668-BE54-9A1E7A4F7556}\") = \"Lib\""), 0) !=
          INVALID_INDEX);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 2 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 2) CHECK(f.sol.projects[1].kind == PROJECT_KIND_CSHARP);

    // The first C# project of a solution without configurations brings Any CPU.
    String bare = STR("Microsoft Visual Studio Solution File, Format Version 12.00\n");
    CHECK(scaffold_add_to_sln(a, bare, STR("Lib"), STR("Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out, &error));
    CHECK(test_count(out, "\r\n") == 0 && test_count(out, "\nGlobal\n") == 1 && test_count(out, "\nEndGlobal\n") == 1);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_sln(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 1 && f.sol.config_count == 2 && f.sol.diagnostic_count == 0);
    if (f.sol.config_count == 2) CHECK_STR(f.sol.configs[0].platform, "Any CPU");

    // Text that is not a solution, or a broken one, is refused.
    CHECK(!scaffold_add_to_sln(a, STR("<Solution />"), STR("X"), STR("X\\X.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out,
                               &error) && error && out.len == 0);
    CHECK(!scaffold_add_to_sln(a, STR("Microsoft Visual Studio Solution File\r\nGlobal\r\n"), STR("X"),
                               STR("X\\X.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error) && error);

    // A blank .slnx gets the platforms C++ needs and the project with its id.
    String slnx = scaffold_solution_text(a, 1, scaffold_guid(3));
    CHECK_STR(slnx, "<Solution />\r\n");
    CHECK(scaffold_add_to_slnx(a, slnx, STR("Game/Game.vcxproj"), SCAFFOLD_CPP_PROJECT, game, &out, &error));
    char game_id[39];
    scaffold_guid_format(game, 0, 0, game_id);
    char expected[512];
    snprintf(expected, sizeof(expected),
             "<Solution>\r\n  <Configurations>\r\n    <Platform Name=\"x64\" />\r\n    <Platform Name=\"x86\" />\r\n"
             "  </Configurations>\r\n  <Project Path=\"Game/Game.vcxproj\" Id=\"%s\" />\r\n</Solution>\r\n", game_id);
    CHECK(out == str_cstr(expected));
    String slnx_game = out;
    // A C# project after it: on its own line before the end, platforms kept once.
    CHECK(scaffold_add_to_slnx(a, slnx_game, STR("../Tools & More/Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                               &error));
    CHECK(test_count(out, "<Configurations>") == 1);
    CHECK(str_find(out, STR("\" />\r\n  <Project Path=\"../Tools &amp; More/Lib.csproj\" />\r\n</Solution>\r\n"), 0) !=
          INVALID_INDEX);
    CHECK(solution_init(&f.sol, &f.memory.model, test_capacity()));
    solution_parse_slnx(&f.sol, &f.memory, out);
    CHECK(f.sol.project_count == 2 && f.sol.config_count == 4 && f.sol.diagnostic_count == 0);
    if (f.sol.project_count == 2) {
        CHECK_STR(f.sol.projects[0].name, "Game");
        CHECK_STR(f.sol.projects[1].path, "../Tools & More/Lib.csproj");
    }

    // Existing content and line endings are kept; C# adds no platforms.
    String existing = STR("<?xml version=\"1.0\"?>\n<Solution Description=\"a > b\">\n"
                          "  <Folder Name=\"/x/\" />\n</Solution>\n<!-- end -->\n");
    CHECK(scaffold_add_to_slnx(a, existing, STR("Lib/Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out, &error));
    CHECK_STR(out, "<?xml version=\"1.0\"?>\n<Solution Description=\"a > b\">\n"
                   "  <Folder Name=\"/x/\" />\n  <Project Path=\"Lib/Lib.csproj\" />\n</Solution>\n<!-- end -->\n");
    CHECK(scaffold_add_to_slnx(a, STR("<Solution></Solution>"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                               &error));
    CHECK_STR(out, "<Solution>\n  <Project Path=\"A/A.csproj\" />\n</Solution>");
    CHECK(!scaffold_add_to_slnx(a, STR("<Solutions />"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT, lib, &out,
                                &error) && error);
    CHECK(!scaffold_add_to_slnx(a, STR("<Solution>\n  <Project Path=\"x\" />\n"), STR("A/A.csproj"),
                                SCAFFOLD_CSHARP_PROJECT, lib, &out, &error) && error);
    CHECK(!scaffold_add_to_slnx(a, STR("<Solution Name=\"unterminated"), STR("A/A.csproj"), SCAFFOLD_CSHARP_PROJECT,
                                lib, &out, &error) && error);

    // Every cut of a solution is either edited or refused; nothing is read
    // outside the text.
    for (u32 cut = 0; cut <= with_game.len; ++cut) {
        ArenaMark cut_mark = arena_mark(a);
        char* copy = (char*)arena_push(a, cut ? cut : 1, 1);
        CHECK(copy != 0);
        if (!copy) break;
        memcpy(copy, with_game.data, cut);
        b32 ok = scaffold_add_to_sln(a, str_make(copy, cut), STR("Lib"), STR("Lib\\Lib.csproj"),
                                     SCAFFOLD_CSHARP_PROJECT, lib, &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        ok = scaffold_add_to_slnx(a, str_make(copy, MIN(cut, slnx_game.len)), STR("Lib/Lib.csproj"),
                                  SCAFFOLD_CPP_PROJECT, lib, &out, &error);
        CHECK(ok ? out.len > 0 : error != 0);
        arena_restore(cut_mark);
    }
    for (u32 cut = 0; cut <= slnx_game.len; ++cut) {
        ArenaMark cut_mark = arena_mark(a);
        b32 ok = scaffold_add_to_slnx(a, str_make(slnx_game.data, cut), STR("Lib/Lib.csproj"), SCAFFOLD_CPP_PROJECT,
                                      lib, &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        arena_restore(cut_mark);
    }

    // A full arena refuses instead of writing half a file.
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_add_to_sln(&tiny, with_game, STR("Lib"), STR("Lib\\Lib.csproj"), SCAFFOLD_CSHARP_PROJECT, lib,
                               &out, &error) && out.len == 0);
    CHECK(scaffold_vcxproj_text(&tiny, STR("Game"), game).len == 0);
    memory_shutdown(&f.memory);
}

// Every way the Toolbar maps a solution configuration onto the project.
static void test_check_project_config(const Solution* sol, u32 project, const char* config, const char* expected,
                                      const char* platform) {
    u32 index = INVALID_INDEX;
    for (u32 i = 0; i < sol->config_count; ++i) {
        char name[128];
        snprintf(name, sizeof(name), "%.*s|%.*s", (int)sol->configs[i].configuration.len,
                 sol->configs[i].configuration.data, (int)sol->configs[i].platform.len, sol->configs[i].platform.data);
        if (strcmp(name, config) == 0) index = i;
    }
    CHECK(index != INVALID_INDEX);
    if (index == INVALID_INDEX) return;
    BuildProjectConfig c;
    memset(&c, 0, sizeof(c));
    build_project_config(sol, project, index, &c);
    CHECK(c.build && c.known && c.configuration == str_cstr(expected) && c.platform == str_cstr(platform));
}

static void test_scaffold_creates_solutions_and_projects(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_scaffold_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;

    // A blank solution in folders that do not exist yet.
    String location = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "New" PATH_SEP_STR "Deeper"));
    String sol_path = scaffold_path(&memory.permanent, location, STR("Game"), SCAFFOLD_SOLUTION, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(platform_file_exists(scratch, sol_path));
    // Nothing is overwritten.
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 2, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);

    // Projects next to the solution, and one in a folder of its own.
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(&memory.permanent, root, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 3, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 4, error, sizeof(error)));
    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    CHECK(platform_file_exists(scratch, core) && platform_file_exists(scratch, filters) &&
          platform_file_exists(scratch, tools));
    // The C# project restores without package sources; the C++ one gets none.
    String nuget = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR "NuGet.Config"));
    String nuget_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, nuget, &nuget_text));
    CHECK(str_find(nuget_text, STR("<packageSources>\r\n    <clear />"), 0) != INVALID_INDEX);
    CHECK(str_find(nuget_text, STR("<auditSources>\r\n    <clear />"), 0) != INVALID_INDEX);
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(core),
                                                     STR(PATH_SEP_STR "NuGet.Config"))));
    // The same project again is refused and leaves the solution alone.
    String before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &before));
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 5, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);
    String after = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &after) && before == after);
    CHECK(files->used == 0 && scratch->used == 0);

    // A NuGet.Config already in the folder is kept.
    String own_dir = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Own"));
    CHECK(platform_create_directory(scratch, own_dir, 0));
    String own_nuget = str_concat(&memory.permanent, own_dir, STR(PATH_SEP_STR "NuGet.Config"));
    PlatformFile own_file;
    memset(&own_file, 0, sizeof(own_file));
    CHECK(platform_file_create(scratch, own_nuget, &own_file));
    CHECK(platform_file_write(&own_file, "<configuration />", 17));
    platform_file_close(&own_file);
    String own = scaffold_path(&memory.permanent, root, STR("Own"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, own, 0, 10, error, sizeof(error)));
    String own_text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, own_nuget, &own_text) && own_text == STR("<configuration />"));

    // The solution loads with its projects, and the toolbar's
    // configurations build them.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 3 && sol.diagnostic_count == 0 && !sol.truncated);
    if (sol.project_count == 3) {
        CHECK_STR(sol.projects[0].name, "Core");
        CHECK_STR(sol.projects[1].name, "Tools");
        CHECK(sol.projects[0].kind == PROJECT_KIND_CPP && (sol.projects[0].flags & PROJECT_FLAG_LOADED));
        CHECK(sol.projects[1].kind == PROJECT_KIND_CSHARP && (sol.projects[1].flags & PROJECT_FLAG_LOADED));
        CHECK(sol.projects[1].flags & PROJECT_FLAG_SDK_STYLE);
        CHECK_STR(sol.projects[1].path, "../../../Tools/Tools.csproj");
        CHECK(path_eq(sol.projects[1].abs_path, tools));
        // Debug|x86 builds the C++ project's Debug|Win32; C# builds Any CPU.
        test_check_project_config(&sol, 0, "Debug|x86", "Debug", "Win32");
        test_check_project_config(&sol, 0, "Release|x64", "Release", "x64");
        test_check_project_config(&sol, 1, "Debug|x64", "Debug", "AnyCPU");
    }
    Tree tree;
    CHECK(tree_build(&tree, &sol, &memory));
    // The empty project shows Visual Studio's filters.
    b32 source_files = 0;
    for (u32 i = 0; i < tree.count; ++i) if (tree.nodes[i].label == STR("Source Files")) source_files = 1;
    CHECK(source_files);
    memory_reset_solution(&memory);

    // A .sln: the project goes in with configuration mappings.
    String classic = scaffold_path(&memory.permanent, root, STR("Classic"), SCAFFOLD_SOLUTION, 0);
    String app = scaffold_path(&memory.permanent, path_directory(classic), STR("App"), SCAFFOLD_CPP_PROJECT, 0);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, classic, STR(""), 0, 6, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, classic, app, 0, 7, error, sizeof(error)));
    CHECK(solution_load(&memory, classic, test_capacity(), &sol));
    CHECK(sol.format == SOLUTION_FORMAT_SLN && sol.project_count == 1 && sol.config_count == 4);
    CHECK(sol.diagnostic_count == 0);
    if (sol.project_count == 1) {
        CHECK_STR(sol.projects[0].path, "App\\App.vcxproj");
        CHECK(sol.projects[0].flags & PROJECT_FLAG_LOADED);
        test_check_project_config(&sol, 0, "Debug|x86", "Debug", "Win32");
    }
    memory_reset_solution(&memory);

    // A missing or broken solution is reported, and nothing is created.
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.sln"));
    String lost = scaffold_path(&memory.permanent, root, STR("Lost"), SCAFFOLD_CPP_PROJECT, 0);
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, missing, lost, 0, 8, error, sizeof(error)));
    CHECK(strstr(error, "Unable to read") != 0 && !platform_file_exists(scratch, lost));
    String broken = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Broken.sln"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    CHECK(platform_file_create(scratch, broken, &file));
    CHECK(platform_file_write(&file, "garbage", 7));
    platform_file_close(&file);
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, broken, lost, 0, 9, error, sizeof(error)));
    CHECK(strstr(error, "Unable to add the project") != 0 && !platform_file_exists(scratch, lost));
    CHECK(!platform_directory_exists(scratch, path_directory(lost)));

    // Clean up.
    String remove_files[] = { sol_path, core, filters, tools, nuget, own, own_nuget, classic, app, broken };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String app_filters = str_concat(&memory.permanent, app, STR(".filters"));
    CHECK(platform_delete_file(scratch, app_filters));
    String remove_dirs[] = { path_directory(core), path_directory(tools), own_dir, path_directory(app),
                             path_directory(classic), sol_dir, location, path_directory(location), root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

// Add New Item: the names, item types and project edits Visual Studio makes.
static void test_scaffold_item_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;

    CHECK_STR(scaffold_item_name(a, STR("Source"), STR(".cpp")), "Source.cpp");
    CHECK_STR(scaffold_item_name(a, STR("main.c"), STR(".cpp")), "main.c");
    CHECK_STR(scaffold_item_name(a, STR("My.Game"), STR(".cs")), "My.Game");

    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.cpp")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.C")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.ixx")), "ClCompile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("a.hpp")), "ClInclude") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CPP_PROJECT, STR("notes.txt")), "None") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CSHARP_PROJECT, STR("A.cs")), "Compile") == 0);
    CHECK(strcmp(scaffold_item_type(SCAFFOLD_CSHARP_PROJECT, STR("a.cpp")), "None") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("ClCompile")), "Source Files") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("ClInclude")), "Header Files") == 0);
    CHECK(strcmp(scaffold_item_filter(STR("None")), "") == 0);

    CHECK(scaffold_is_sdk_project(scaffold_csproj_text(a)));
    CHECK(scaffold_is_sdk_project(STR("<Project>\n  <Sdk Name=\"Microsoft.NET.Sdk\" />\n</Project>")));
    CHECK(scaffold_is_sdk_project(STR("<Project>\n  <Import Project=\"Sdk.props\" Sdk=\"Microsoft.NET.Sdk\" />\n</Project>")));
    CHECK(!scaffold_is_sdk_project(scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1))));
    CHECK(!scaffold_is_sdk_project(STR("<Other Sdk=\"x\" />")));
    CHECK(!scaffold_is_sdk_project(STR("")));

    // The new <ItemGroup> goes before the import of the C++ targets, with
    // the file's line endings.
    String out = str_make("", 0);
    const char* error = 0;
    String vcxproj = scaffold_vcxproj_text(a, STR("Game"), scaffold_guid(1));
    CHECK(scaffold_add_item(a, vcxproj, STR("ClCompile"), STR("Source.cpp"), STR(""), &out, &error));
    u32 group = str_find(out, STR("  <ItemGroup>\r\n    <ClCompile Include=\"Source.cpp\" />\r\n  </ItemGroup>\r\n"
                                  "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />"), 0);
    CHECK(group != INVALID_INDEX && out.len == vcxproj.len + 71);
    // A filters file gets the item under its filter, last in <Project>.
    String filters = scaffold_filters_text(a);
    CHECK(scaffold_add_item(a, filters, STR("ClInclude"), STR("inc\\A&B;$x.h"), STR("Header Files"), &out, &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <ClInclude Include=\"inc\\A&amp;B%3B%24x.h\">\r\n"
                                        "      <Filter>Header Files</Filter>\r\n    </ClInclude>\r\n  </ItemGroup>\r\n"
                                        "</Project>\r\n")));
    // A legacy C# project: before the C# targets.
    String legacy = STR("<Project ToolsVersion=\"15.0\">\n  <ItemGroup>\n    <Compile Include=\"A.cs\" />\n  </ItemGroup>\n"
                        "  <Import Project=\"$(MSBuildToolsPath)\\Microsoft.CSharp.targets\" />\n</Project>");
    CHECK(scaffold_add_item(a, legacy, STR("Compile"), STR("B.cs"), STR(""), &out, &error));
    CHECK_STR(out, "<Project ToolsVersion=\"15.0\">\n  <ItemGroup>\n    <Compile Include=\"A.cs\" />\n  </ItemGroup>\n"
                   "  <ItemGroup>\n    <Compile Include=\"B.cs\" />\n  </ItemGroup>\n"
                   "  <Import Project=\"$(MSBuildToolsPath)\\Microsoft.CSharp.targets\" />\n</Project>");
    // A closing tag sharing its line gets one of its own.
    CHECK(scaffold_add_item(a, STR("<Project><PropertyGroup /></Project>"), STR("None"), STR("x.txt"), STR(""), &out,
                            &error));
    CHECK_STR(out, "<Project><PropertyGroup />\n  <ItemGroup>\n    <None Include=\"x.txt\" />\n  </ItemGroup>\n  </Project>");

    // What is not a project is refused, never read past.
    const char* refused[] = { "", "<Solution />", "<Project", "<Project />", "<Project>\n<ItemGroup>\n</Project>",
                              "garbage" };
    for (u32 i = 0; i < ARRAY_COUNT(refused); ++i) {
        CHECK(!scaffold_add_item(a, str_cstr(refused[i]), STR("None"), STR("x.txt"), STR(""), &out, &error) && error &&
              out.len == 0);
    }
    CHECK(!scaffold_add_item(a, vcxproj, STR(""), STR("x.txt"), STR(""), &out, &error));
    // Every prefix of a project is either edited or refused.
    static char copy[16384];
    for (u32 cut = 0; cut < vcxproj.len && cut < sizeof(copy); cut += 7) {
        memcpy(copy, vcxproj.data, cut);
        b32 ok = scaffold_add_item(a, str_make(copy, cut), STR("ClCompile"), STR("a.cpp"), STR(""), &out, &error);
        CHECK(ok ? out.len > cut : error != 0);
        scaffold_is_sdk_project(str_make(copy, cut));
    }
    // A full arena refuses the edit.
    Arena tiny;
    char tiny_block[64];
    arena_init(&tiny, tiny_block, sizeof(tiny_block), "tiny");
    CHECK(!scaffold_add_item(&tiny, vcxproj, STR("ClCompile"), STR("a.cpp"), STR(""), &out, &error) && error);
    CHECK(scaffold_nuget_config_text(&tiny).len == 0);
    memory_shutdown(&f.memory);
}

static void test_scaffold_creates_items(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_item_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String tools = scaffold_path(&memory.permanent, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, 0, 2, error, sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, 0, 3, error, sizeof(error)));
    String core_dir = path_directory(core);
    String tools_dir = path_directory(tools);
    String filters = str_concat(&memory.permanent, core, STR(".filters"));
    String tools_before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &tools_before));

    // A source file next to the project, a header in a new folder, and a
    // C# file (an SDK-style project lists it by itself).
    String source = str_concat(&memory.permanent, core_dir, STR(PATH_SEP_STR "Source.cpp"));
    String inc = str_concat(&memory.permanent, core_dir, STR(PATH_SEP_STR "inc"));
    String header = str_concat(&memory.permanent, inc, STR(PATH_SEP_STR "Header.h"));
    String code = str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR "CodeFile1.cs"));
    CHECK(scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(scaffold_create_item(files, scratch, core, header, error, sizeof(error)));
    CHECK(scaffold_create_item(files, scratch, tools, code, error, sizeof(error)));
    String text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, source, &text) && text.len == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, code, &text) && text.len == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) && text == tools_before);
    // The project keeps its byte order mark.
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && str_starts_with(text, STR("\xEF\xBB\xBF<?xml")));
    CHECK(str_find(text, STR("<ClInclude Include=\"inc\\Header.h\" />"), 0) != INVALID_INDEX);

    // Nothing is overwritten, and a refused file leaves the project alone.
    String before = text;
    CHECK(!scaffold_create_item(files, scratch, core, source, error, sizeof(error)));
    CHECK(strstr(error, "already exists") != 0);
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && text == before);
    // Default names skip the files and folders the folder has.
    char name[ITEM_NAME_CAPACITY];
    CHECK(scaffold_free_item_name(scratch, core_dir, STR("Source"), STR(".cpp"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Source1.cpp") == 0);
    CHECK(scaffold_free_item_name(scratch, core_dir, STR("Header"), STR(".h"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Header.h") == 0);
    CHECK(scaffold_free_item_name(scratch, inc, STR("Header"), STR(".h"), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Header1.h") == 0);
    CHECK(scaffold_free_item_name(scratch, str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR)), STR("CodeFile"),
                                  STR(".cs"), 1, name, sizeof(name)));
    CHECK(strcmp(name, "CodeFile2.cs") == 0);
    CHECK(scaffold_free_item_name(scratch, root, STR("Game"), STR(""), 0, name, sizeof(name)));
    CHECK(strcmp(name, "Game1") == 0);   // the solution's folder
    CHECK(!scaffold_free_item_name(scratch, core_dir, STR("Source"), STR(".cpp"), 0, name, 8));
    CHECK(scratch->used == 0);

    // The finder thread answers the same, newest request only.
    ItemNameFinder finder;
    memset(&finder, 0, sizeof(finder));
    static const ItemNameTemplate cpp[] = { { STR("Source"), STR(".cpp"), 0 }, { STR("Header"), STR(".h"), 0 } };
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 2) == 0);   // not started
    CHECK(item_name_finder_init(&finder, 0, 0));
    char names[ITEM_NAME_MAX_TEMPLATES][ITEM_NAME_CAPACITY];
    u32 older = item_name_finder_post(&finder, inc, cpp, 2);
    u32 request = item_name_finder_post(&finder, core_dir, cpp, 2);
    CHECK(older && request && older != request);
    b32 answered = 0;
    for (u32 i = 0; i < 5000 && !answered; ++i) {
        answered = item_name_finder_answer(&finder, request, names, 2);
        if (!answered) platform_sleep_ms(1);
    }
    CHECK(answered && strcmp(names[0], "Source1.cpp") == 0 && strcmp(names[1], "Header.h") == 0);
    CHECK(!item_name_finder_answer(&finder, older, names, 2));
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 0) == 0);
    CHECK(item_name_finder_post(&finder, core_dir, cpp, ITEM_NAME_MAX_TEMPLATES + 1) == 0);
    item_name_finder_shutdown(&finder);
    CHECK(item_name_finder_post(&finder, core_dir, cpp, 2) == 0);

    // A file the project lists is refused even when it is missing on disk.
    CHECK(platform_delete_file(scratch, header));
    CHECK(!scaffold_create_item(files, scratch, core, header, error, sizeof(error)));
    CHECK(strstr(error, "already in the project") != 0 && !platform_file_exists(scratch, header));
    CHECK(platform_read_file(&memory.permanent, scratch, core, &text) && text == before);
    String other = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Other.txt"));
    String not_project = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Game.vcxitems"));
    CHECK(!scaffold_create_item(files, scratch, not_project, other, error, sizeof(error)));
    CHECK(strstr(error, "Only C++ and C#") != 0 && !platform_file_exists(scratch, other));
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.vcxproj"));
    CHECK(!scaffold_create_item(files, scratch, missing, other, error, sizeof(error)));
    CHECK(strstr(error, "Unable to read") != 0 && !platform_file_exists(scratch, other));
    String broken = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Broken.vcxproj"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    CHECK(platform_file_create(scratch, broken, &file));
    CHECK(platform_file_write(&file, "<Project>", 9));
    platform_file_close(&file);
    CHECK(!scaffold_create_item(files, scratch, broken, other, error, sizeof(error)));
    CHECK(strstr(error, "Unable to add the file") != 0 && !platform_file_exists(scratch, other));
    CHECK(files->used == 0 && scratch->used == 0);

    // The solution shows the files where Visual Studio would.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 2 && sol.diagnostic_count == 0);
    b32 found_source = 0, found_header = 0, found_code = 0;
    for (u32 i = 0; i < sol.item_count; ++i) {
        const ProjectItem* item = &sol.items[i];
        if (path_eq(item->abs_path, source)) {
            found_source = item->item_type == STR("ClCompile") && item->virtual_dir == STR("Source Files");
        }
        if (path_eq(item->abs_path, header)) {
            found_header = item->item_type == STR("ClInclude") && item->virtual_dir == STR("Header Files");
        }
        if (path_eq(item->abs_path, code)) found_code = item->item_type == STR("Compile");
    }
    CHECK(found_source && found_header && found_code);
    memory_reset_solution(&memory);

    String nuget = str_concat(&memory.permanent, tools_dir, STR(PATH_SEP_STR "NuGet.Config"));
    String remove_files[] = { sol_path, core, filters, tools, nuget, source, header, code, broken };
    for (u32 i = 0; i < ARRAY_COUNT(remove_files); ++i) CHECK(platform_delete_file(scratch, remove_files[i]));
    String remove_dirs[] = { inc, core_dir, tools_dir, sol_dir, root };
    for (u32 i = 0; i < ARRAY_COUNT(remove_dirs); ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%.*s", (int)remove_dirs[i].len, remove_dirs[i].data);
        test_remove_directory(path);
    }
    memory_shutdown(&memory);
}

static void test_scaffold_csharp_text(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    // New C# projects are console applications, like Visual Studio's.
    String csproj = scaffold_csproj_text(a);
    CHECK(str_find(csproj, STR("    <OutputType>Exe</OutputType>\r\n    <TargetFramework>net10.0</TargetFramework>"), 0) !=
          INVALID_INDEX);
    CHECK_STR(scaffold_program_text(a), "// See https://aka.ms/new-console-template for more information\r\n"
                                        "Console.WriteLine(\"Hello, World!\");\r\n");
    // The NuGet.Config written with a project is recognized, however its
    // line endings and byte order mark went; one with nuget.org is not.
    String offline = scaffold_nuget_config_text(a);
    CHECK(scaffold_is_offline_nuget_config(offline));
    static char lf[1024];
    u32 n = 0;
    for (u32 i = 0; i < offline.len && n + 4 < sizeof(lf); ++i) {
        if (offline.data[i] != '\r') lf[n++] = offline.data[i];
    }
    CHECK(scaffold_is_offline_nuget_config(str_make(lf, n)));
    String bom = str_concat(a, STR("\xEF\xBB\xBF"), offline);
    CHECK(scaffold_is_offline_nuget_config(bom));
    CHECK(!scaffold_is_offline_nuget_config(str_make(lf, n - 2)));
    CHECK(!scaffold_is_offline_nuget_config(STR("")));
    String online = scaffold_nuget_online_text(a);
    CHECK(!scaffold_is_offline_nuget_config(online));
    CHECK(str_find(online, STR("<clear />\r\n    <add key=\"nuget.org\" value=\"https://api.nuget.org/v3/index.json\""),
                   0) != INVALID_INDEX);

    // Package ids, versions and assembly paths.
    CHECK(!scaffold_check_package(STR("Anthropic")) && !scaffold_check_package(STR("Microsoft.Extensions.AI_1-x")));
    CHECK(scaffold_check_package(STR("")) && scaffold_check_package(STR("a b")) && scaffold_check_package(STR(".a")) &&
          scaffold_check_package(STR("a-")) && scaffold_check_package(STR("a\"b")));
    static const char* const versions[] = { "", "1.2.3", "1.2.3-beta.1", "1.*", "*", "[1.0,2.0)", "(,1.0]" };
    for (u32 i = 0; i < ARRAY_COUNT(versions); ++i) CHECK(!scaffold_check_package_version(str_cstr(versions[i])));
    static const char* const bad_versions[] = { "v1", "1.0;x", "[1.0", "1.0\"", "latest", "1.0$(X)" };
    for (u32 i = 0; i < ARRAY_COUNT(bad_versions); ++i) CHECK(scaffold_check_package_version(str_cstr(bad_versions[i])));
    CHECK(scaffold_check_package_version(str_make("1\0", 2)));
#if defined(_WIN32)
    CHECK(!scaffold_check_assembly(STR("C:\\Libraries\\Lib.dll")));
    CHECK(scaffold_check_assembly(STR("C:\\Libraries\\Lib.txt")) && scaffold_check_assembly(STR("C:\\a|b.dll")));
#endif
    CHECK(scaffold_check_assembly(STR("")) && scaffold_check_assembly(STR("Lib.dll")));

    // References go in an <ItemGroup> of their own, as Visual Studio writes them.
    String out = str_make("", 0);
    const char* error = 0;
    CHECK(scaffold_add_reference(a, csproj, SCAFFOLD_PACKAGE_REFERENCE, STR("Anthropic"), STR("1.*"), &out, &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />"
                                        "\r\n  </ItemGroup>\r\n</Project>\r\n")));
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_PACKAGE_REFERENCE, STR("anthropic")));
    CHECK(!scaffold_has_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Anthropic")));
    CHECK(scaffold_add_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib"), STR("..\\libs\\Lib.dll"), &out,
                                 &error));
    CHECK(str_ends_with_nocase(out, STR("  <ItemGroup>\r\n    <Reference Include=\"Lib\">\r\n"
                                        "      <HintPath>..\\libs\\Lib.dll</HintPath>\r\n    </Reference>\r\n"
                                        "  </ItemGroup>\r\n</Project>\r\n")));
    CHECK(scaffold_has_reference(a, out, SCAFFOLD_ASSEMBLY_REFERENCE, STR("LIB")));
    CHECK(scaffold_has_reference(a, STR("<Project><ItemGroup><Reference Include=\"Lib, Version=1.0.0.0\" />"
                                        "</ItemGroup></Project>"),
                                 SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib")));
    CHECK(!scaffold_add_reference(a, STR("<Solution />"), SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR("1"), &out,
                                  &error) && error);
    CHECK(!scaffold_add_reference(a, csproj, SCAFFOLD_ITEM, STR("A"), STR("1"), &out, &error) && error);
    memory_shutdown(&f.memory);
}

// Removing a reference takes its item (and lines) out of the project and
// leaves the rest of the text as it was.
static void test_scaffold_removes_references(void) {
    Fixture f;
    CHECK(fixture_begin(&f, test_capacity()));
    Arena* a = &f.memory.scratch;
    String out = str_make("", 0);
    const char* error = 0;
    String project = STR("<Project Sdk=\"Microsoft.NET.Sdk\">\r\n"
                         "  <ItemGroup>\r\n"
                         "    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />\r\n"
                         "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                         "  </ItemGroup>\r\n"
                         "  <ItemGroup>\r\n"
                         "    <Reference Include=\"Lib, Version=1.0.0.0, Culture=neutral\">\r\n"
                         "      <HintPath>..\\libs\\Lib.dll</HintPath>\r\n"
                         "    </Reference>\r\n"
                         "  </ItemGroup>\r\n"
                         "  <ItemGroup>\r\n"
                         "    <!-- the engine -->\r\n"
                         "    <ProjectReference Include=\"..\\Core\\Core.csproj\" />\r\n"
                         "  </ItemGroup>\r\n"
                         "</Project>\r\n");
    // A package among others: its line goes, the group stays.
    CHECK(scaffold_remove_reference(a, project, STR("PackageReference"), STR("anthropic"), &out, &error));
    CHECK(error == 0 && str_find(out, STR("Anthropic"), 0) == INVALID_INDEX);
    CHECK(str_starts_with(out, STR("<Project Sdk=\"Microsoft.NET.Sdk\">\r\n  <ItemGroup>\r\n"
                                   "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                                   "  </ItemGroup>\r\n  <ItemGroup>\r\n    <Reference")));
    CHECK(out.len == project.len - (u32)strlen("    <PackageReference Include=\"Anthropic\" Version=\"1.*\" />\r\n"));
    // The last item of a group: the group goes too. An assembly is named
    // without its version.
    String no_lib = str_make("", 0);
    CHECK(scaffold_remove_reference(a, out, STR("Reference"), STR("lib"), &no_lib, &error));
    CHECK_STR(no_lib, "<Project Sdk=\"Microsoft.NET.Sdk\">\r\n"
                      "  <ItemGroup>\r\n"
                      "    <PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />\r\n"
                      "  </ItemGroup>\r\n"
                      "  <ItemGroup>\r\n"
                      "    <!-- the engine -->\r\n"
                      "    <ProjectReference Include=\"..\\Core\\Core.csproj\" />\r\n"
                      "  </ItemGroup>\r\n"
                      "</Project>\r\n");
    // A project by its path (any separator and case), or its file name; a
    // group with a comment in it stays.
    CHECK(scaffold_remove_reference(a, no_lib, STR("ProjectReference"), STR("../core/CORE.csproj"), &out, &error));
    CHECK(str_find(out, STR("ProjectReference"), 0) == INVALID_INDEX &&
          str_find(out, STR("  <ItemGroup>\r\n    <!-- the engine -->\r\n  </ItemGroup>\r\n"), 0) != INVALID_INDEX);
    CHECK(scaffold_remove_reference(a, no_lib, STR("ProjectReference"), STR("C:\\elsewhere\\Core.csproj"), &out,
                                    &error));
    // Line feeds and items on one line are kept as they are.
    CHECK(scaffold_remove_reference(a, STR("<Project>\n<ItemGroup><PackageReference Include=\"A\" />"
                                           "<PackageReference Include=\"B\"/></ItemGroup>\n</Project>\n"),
                                    STR("PackageReference"), STR("B"), &out, &error));
    CHECK_STR(out, "<Project>\n<ItemGroup><PackageReference Include=\"A\" /></ItemGroup>\n</Project>\n");
    CHECK(scaffold_remove_reference(a, STR("<Project>\n  <ItemGroup>\n    <PackageReference Include=\"A\" />\n"
                                           "  </ItemGroup>\n</Project>\n"),
                                    STR("PackageReference"), STR("A"), &out, &error));
    CHECK_STR(out, "<Project>\n</Project>\n");
    // Refused, saying why: not listed (another kind, or imported), listed
    // with others in one item, not a project, no name.
    CHECK(!scaffold_remove_reference(a, project, STR("Reference"), STR("Anthropic"), &out, &error) && error &&
          strstr(error, "does not list"));
    CHECK(!scaffold_remove_reference(a, STR("<Project><ItemGroup><PackageReference Include=\"A;B\" /></ItemGroup>"
                                            "</Project>"),
                                     STR("PackageReference"), STR("B"), &out, &error) &&
          error && strstr(error, "together"));
    CHECK(!scaffold_remove_reference(a, STR("<Solution><ItemGroup><PackageReference Include=\"A\" /></ItemGroup>"
                                            "</Solution>"),
                                     STR("PackageReference"), STR("A"), &out, &error) && error);
    CHECK(!scaffold_remove_reference(a, project, STR("PackageReference"), STR(" "), &out, &error) && error);
    // Damaged text never reads out of bounds.
    for (u32 cut = 0; cut < project.len; cut += 7) {
        scaffold_remove_reference(a, str_prefix(project, cut), STR("PackageReference"), STR("Anthropic"), &out,
                                  &error);
    }
    memory_shutdown(&f.memory);
}

static void test_scaffold_creates_csharp_programs_and_references(void) {
    Memory memory;
    CHECK(memory_init(&memory, test_budget()));
    char dir[128];
    snprintf(dir, sizeof(dir), "jooballin_reference_test_%llu", (unsigned long long)platform_ticks());
    CHECK(test_make_directory(dir));
    String root = platform_absolute_path(&memory.permanent, &memory.scratch, str_cstr(dir));
    char error[512];
    Arena* files = &memory.files;
    Arena* scratch = &memory.scratch;
    String sol_path = scaffold_path(&memory.permanent, root, STR("Game"), SCAFFOLD_SOLUTION, 1);
    String sol_dir = path_directory(sol_path);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_SOLUTION, sol_path, STR(""), 0, 1, error, sizeof(error)));

    // A C# project with its Program.cs.
    String tools = scaffold_path(&memory.permanent, sol_dir, STR("Tools"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, tools, SCAFFOLD_PROGRAM, 2, error,
                          sizeof(error)));
    String program = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE));
    String text = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, program, &text) &&
          str_find(text, STR("Console.WriteLine(\"Hello, World!\");"), 0) != INVALID_INDEX);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<OutputType>Exe</OutputType>"), 0) != INVALID_INDEX);
    // A C++ project never gets one; without the flag a C# project does not.
    String core = scaffold_path(&memory.permanent, sol_dir, STR("Core"), SCAFFOLD_CPP_PROJECT, 1);
    String bare = scaffold_path(&memory.permanent, sol_dir, STR("Bare"), SCAFFOLD_CSHARP_PROJECT, 1);
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CPP_PROJECT, sol_path, core, SCAFFOLD_PROGRAM, 3, error,
                          sizeof(error)));
    CHECK(scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, bare, 0, 4, error, sizeof(error)));
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(core),
                                                     STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE))));
    CHECK(!platform_file_exists(scratch, str_concat(&memory.permanent, path_directory(bare),
                                                     STR(PATH_SEP_STR SCAFFOLD_PROGRAM_FILE))));
    // A Program.cs that exists is never overwritten: nothing is created.
    CHECK(test_put_file(&memory, sol_dir, "Taken/Program.cs", "// mine", 7).len);
    String taken = scaffold_path(&memory.permanent, sol_dir, STR("Taken"), SCAFFOLD_CSHARP_PROJECT, 1);
    String before = str_make("", 0);
    CHECK(platform_read_file(&memory.permanent, scratch, sol_path, &before));
    CHECK(!scaffold_create(files, scratch, SCAFFOLD_CSHARP_PROJECT, sol_path, taken, SCAFFOLD_PROGRAM, 5, error,
                           sizeof(error)) &&
          strstr(error, "already exists"));
    CHECK(!platform_file_exists(scratch, taken) && platform_read_file(&memory.permanent, scratch, sol_path, &text) &&
          text == before);
    CHECK(files->used == 0 && scratch->used == 0);

    // A package: latest when no version is typed, and the NuGet.Config
    // written with the project now has nuget.org.
    CHECK(scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("Anthropic"), STR(""), error,
                                    sizeof(error)));
    CHECK(error[0] == 0 && files->used == 0 && scratch->used == 0);
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<PackageReference Include=\"Anthropic\" Version=\"*\" />"), 0) != INVALID_INDEX);
    String nuget = str_concat(&memory.permanent, path_directory(tools), STR(PATH_SEP_STR "NuGet.Config"));
    CHECK(platform_read_file(&memory.permanent, scratch, nuget, &text) &&
          str_find(text, STR("api.nuget.org"), 0) != INVALID_INDEX);
    // The same package again (in any case) is refused and changes nothing.
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &before));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("anthropic"), STR("2.0"),
                                     error, sizeof(error)) &&
          strstr(error, "already references"));
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) && text == before);
    // Another package with a version; the user's own NuGet.Config is kept.
    String own_config = str_concat(&memory.permanent, path_directory(bare), STR(PATH_SEP_STR "NuGet.Config"));
    CHECK(platform_delete_file(scratch, own_config));
    CHECK(test_put_file(&memory, path_directory(bare), "NuGet.Config", "<configuration />", 17).len);
    CHECK(scaffold_create_reference(files, scratch, bare, SCAFFOLD_PACKAGE_REFERENCE, STR("Newtonsoft.Json"),
                                    STR(" 13.0.3 "), error, sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, bare, &text) &&
          str_find(text, STR("<PackageReference Include=\"Newtonsoft.Json\" Version=\"13.0.3\" />"), 0) !=
              INVALID_INDEX);
    CHECK(platform_read_file(&memory.permanent, scratch, own_config, &text) && text == STR("<configuration />"));
    // An assembly file: by its name, with a HintPath relative to the project.
    String lib = test_put_file(&memory, root, "libs/Lib.dll", "x", 1);
    CHECK(scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, lib, STR(""), error,
                                    sizeof(error)));
    CHECK(platform_read_file(&memory.permanent, scratch, tools, &text) &&
          str_find(text, STR("<Reference Include=\"Lib\">\r\n      <HintPath>..\\..\\libs\\Lib.dll</HintPath>"), 0) !=
              INVALID_INDEX);
    // Refused: the same assembly, one that is missing, bad input, a C++
    // project, a project that is missing.
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, lib, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "already references"));
    String missing = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Missing.dll"));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, missing, STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "does not exist"));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_ASSEMBLY_REFERENCE, STR("Lib.dll"), STR(""),
                                     error, sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("A B"), STR(""), error,
                                     sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, tools, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR("1;2"), error,
                                     sizeof(error)));
    CHECK(!scaffold_create_reference(files, scratch, core, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR(""), error,
                                     sizeof(error)) &&
          strstr(error, "Only C# projects"));
    String lost = str_concat(&memory.permanent, root, STR(PATH_SEP_STR "Lost.csproj"));
    CHECK(!scaffold_create_reference(files, scratch, lost, SCAFFOLD_PACKAGE_REFERENCE, STR("A"), STR(""), error,
                                     sizeof(error)));
    CHECK(files->used == 0 && scratch->used == 0);

    // The solution loads with the references.
    Solution sol;
    CHECK(solution_load(&memory, sol_path, test_capacity(), &sol));
    CHECK(sol.project_count == 3);
    u32 references = 0;
    for (u32 i = 0; i < sol.reference_count; ++i) {
        const ProjectReference* r = &sol.references[i];
        if ((r->kind == REFERENCE_PACKAGE && r->name == STR("Anthropic") && r->detail == STR("*")) ||
            (r->kind == REFERENCE_ASSEMBLY && r->name == STR("Lib"))) {
            ++references;
        }
    }
    CHECK(references == 2);
    test_remove_tree(&memory.scratch, root);
    memory_shutdown(&memory);
}

void run_scaffold_tests(void) {
    test_scaffold_names_and_paths();
    test_scaffold_edits_solution_files();
    test_scaffold_creates_solutions_and_projects();
    test_scaffold_item_text();
    test_scaffold_creates_items();
    test_scaffold_csharp_text();
    test_scaffold_removes_references();
    test_scaffold_creates_csharp_programs_and_references();
}
