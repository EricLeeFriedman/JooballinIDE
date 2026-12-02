// build.h - building and running the solution's projects (the toolbar's
// configuration, platform and startup project, Start, Build, Rebuild and
// Clean).
//
// The solution configuration chosen in the toolbar maps to each project's
// own configuration the way Visual Studio maps it: by the solution's rules
// (solution.h), and for a .slnx by its defaults where it says nothing.
// Building runs MSBuild on the startup project with that configuration and
// with the Solution* properties Visual Studio passes, so projects that use
// $(SolutionDir) build as they do there. Starting asks MSBuild for the
// project's debugger settings (LocalDebuggerCommand, RunCommand,
// StartProgram, ...; the .user file is evaluated too) and starts the program
// they name, like Visual Studio's Start Without Debugging; Start Debugging
// starts it under raddbg instead (debugger.h).
//
// The targets of an opened folder's CMake files build with CMake instead,
// like Visual Studio's Open Folder: the IDE configures each configuration
// in a build tree of its own when it needs to, builds the target with
// `cmake --build` and finds the program it starts in the replies of CMake's
// file API.
//
// NMake projects (ConfigurationType Makefile, as Unreal Engine generates)
// do not need MSBuild: the IDE evaluates their properties itself and runs
// the NMake command line of the action, as Visual Studio's makefile targets
// do (build_eval.cpp).
//
// A BuildRunner owns one thread created at init; requests run on it one at a
// time. Its output goes to a fixed ring buffer the UI drains.
#pragma once

#include "solution/solution.h"
#include "base/platform.h"

// ---------------------------------------------------------------------------
// Configurations and the startup project.

struct BuildProjectConfig {
    String configuration;  // the project's build type ("Development_Editor")
    String platform;       // the project's platform, as MSBuild takes it ("x64", "AnyCPU")
    b32    build;          // the solution configuration builds the project
    b32    known;          // the project declares this configuration (or declares none)
};

// Projects MSBuild can build (loaded .vcxproj, .csproj, ...; not shared
// item projects or web sites).
b32  build_project_buildable(const Solution* sol, u32 project);
// The project configuration solution configuration `config` (an index into
// sol->configs) selects for `project`.
void build_project_config(const Solution* sol, u32 project, u32 config, BuildProjectConfig* out);
// The configuration whose names match (case-insensitively), or INVALID_INDEX.
u32  build_find_config(const Solution* sol, String configuration, String platform);
// Choosing a configuration name in the toolbar keeps the platform of
// `current` when that pair exists (and the other way round for a platform).
u32  build_pick_configuration(const Solution* sol, u32 current, String configuration);
u32  build_pick_platform(const Solution* sol, u32 current, String platform);
// Distinct configuration names / platforms, as indexes into sol->configs of
// their first occurrence, in solution order. Return the count.
u32  build_configuration_names(const Solution* sol, u32* out, u32 capacity);
u32  build_platform_names(const Solution* sol, u32* out, u32 capacity);
// Buildable projects sorted by name. Returns the count.
u32  build_projects(const Solution* sol, u32* out, u32 capacity);

struct BuildSelection {
    u32 project;   // INVALID_INDEX when nothing can be built
    u32 config;    // INVALID_INDEX when the solution has no configurations
};

// Without saved choices: the project named like the solution (Unreal Engine
// and many generators name the game or app that way), else the first
// buildable one; "Development Editor" (Unreal Engine's everyday
// configuration) or "Debug", on x64/Win64 when there is a choice.
void build_selection_default(const Solution* sol, BuildSelection* out);
// The choices are kept in .jooballin/<solution file name>.build next to the
// solution. Loading starts from the defaults and keeps what still exists.
String build_settings_path(Arena* arena, const Solution* sol);
void build_selection_load(const Solution* sol, Arena* scratch, BuildSelection* out);
b32  build_selection_save(const Solution* sol, Arena* scratch, const BuildSelection* selection);

// ---------------------------------------------------------------------------
// MSBuild.

enum BuildAction {
    BUILD_ACTION_BUILD = 0,
    BUILD_ACTION_REBUILD,
    BUILD_ACTION_CLEAN,
    BUILD_ACTION_RUN,       // build, then start the program
    BUILD_ACTION_DEBUG,     // build, then start the program under the debugger
};

#define BUILD_NAME_CAPACITY 256
#define BUILD_PATH_CAPACITY 4096

// Everything a build needs, copied out of the solution so the solution can
// be reloaded while it runs.
struct BuildRequest {
    u32  action;
    u32  kind;                                  // ProjectKind
    b32  restore;                               // NuGet restore first (SDK-style or PackageReference projects)
    char project_name[BUILD_NAME_CAPACITY];
    char project_path[BUILD_PATH_CAPACITY];
    char solution_path[BUILD_PATH_CAPACITY];
    char configuration[BUILD_NAME_CAPACITY];    // the project's
    char platform[BUILD_NAME_CAPACITY];
    char solution_configuration[BUILD_NAME_CAPACITY];
    char solution_platform[BUILD_NAME_CAPACITY];
    char debugger[BUILD_PATH_CAPACITY];         // BUILD_ACTION_DEBUG: the debugger's command line prefix
    // CMake targets (kind PROJECT_KIND_CMAKE): project_name is the target.
    char source_dir[BUILD_PATH_CAPACITY];       // the opened folder (the top CMakeLists.txt's)
    char build_dir[BUILD_PATH_CAPACITY];        // the configuration's build tree (build_cmake_build_dir)
};

// Returns 0 when the project cannot be built or a name does not fit.
b32 build_request_init(BuildRequest* request, const Solution* sol, u32 project, u32 config, u32 action);

// Appends the MSBuild arguments of a request (after the MSBuild command):
// the project, its configuration, the Solution* properties and the target
// (Build, Rebuild or Clean), or with `query` the -getProperty switches that
// ask for what to run. Like Visual Studio, projects that need a NuGet
// restore (SDK-style projects, whose build reads obj/project.assets.json,
// and projects with PackageReference items) get -restore; other projects do
// not pay for it. Returns 0 when they do not fit.
b32 build_msbuild_arguments(const BuildRequest* request, b32 query, char* line, u32* length, u32 capacity);

enum BuildRunProperty {
    BUILD_PROP_LOCAL_DEBUGGER_COMMAND = 0,
    BUILD_PROP_LOCAL_DEBUGGER_ARGUMENTS,
    BUILD_PROP_LOCAL_DEBUGGER_DIRECTORY,
    BUILD_PROP_NMAKE_OUTPUT,
    BUILD_PROP_TARGET_PATH,
    BUILD_PROP_CONFIGURATION_TYPE,
    BUILD_PROP_RUN_COMMAND,
    BUILD_PROP_RUN_ARGUMENTS,
    BUILD_PROP_RUN_DIRECTORY,
    BUILD_PROP_START_ACTION,
    BUILD_PROP_START_PROGRAM,
    BUILD_PROP_START_ARGUMENTS,
    BUILD_PROP_START_DIRECTORY,
    BUILD_PROP_OUTPUT_TYPE,
    BUILD_PROP_PROJECT_DIR,
    BUILD_PROP_COUNT,
};

struct BuildRunProperties {
    String values[BUILD_PROP_COUNT];   // "" when MSBuild did not report one
};

// MSBuild property names, by BuildRunProperty.
String build_run_property_name(u32 property);
// Reads the JSON MSBuild prints for -getProperty:
//   { "Properties": { "TargetPath": "C:\\out\\Game.exe", ... } }
// Strings are decoded into `arena`. Returns 0 when no Properties object is
// found.
b32 build_parse_properties(Arena* arena, String output, BuildRunProperties* out);

struct BuildLaunch {
    String program;       // absolute path, or a bare command name ("dotnet")
    String arguments;     // as written (passed through unchanged)
    String working_dir;
};

// Chooses what Start runs, like Visual Studio: C++ projects use
// LocalDebuggerCommand (default: the NMake output or the target), its
// arguments and working directory (default: the project directory); .NET
// projects use StartProgram when StartAction is Program, then RunCommand,
// then the target. Relative paths are relative to the project directory.
// Returns 0 with a message in *error when the project does not build a
// program.
b32 build_choose_launch(Arena* arena, const BuildRequest* request, const BuildRunProperties* properties,
                        BuildLaunch* out, String* error);

// Whether the first bytes of an executable describe a console (CUI)
// program, which gets a console window that stays open after it ends.
b32 build_is_console_program(String header);

// Counts MSBuild's canonical error and warning lines
// ("file(12,5): error C2065: ...", "MSBUILD : error MSB1009: ...").
void build_count_line(String line, u32* errors, u32* warnings);

// ---------------------------------------------------------------------------
// Diagnostics: the errors and warnings of a build, for the Error List.
//
// A line of build output is a diagnostic when it is in MSBuild's canonical
// format, which the C++ (cl, link, rc) and C# (csc) compilers and MSBuild
// itself print:
//   C:\src\a.cpp(12,5): error C2065: 'x': undeclared identifier [C:\src\a.vcxproj]
//   C:\src\Program.cs(10,17): warning CS0168: The variable 'e' is declared but never used [C:\src\App.csproj]
//   LINK : fatal error LNK1104: cannot open file 'a.exe'
//   cl : Command line warning D9002 : ignoring unknown option '/foo'
// or in the format of Clang and GCC (CMake builds), "a.cpp:12:5: error: ...",
// or is CMake's own "CMake Error at CMakeLists.txt:3 (add_executable):".
// Leading spaces and MSBuild's node prefix ("3>") are skipped. Notes are not
// diagnostics.

enum BuildSeverity {
    BUILD_SEVERITY_ERROR = 0,
    BUILD_SEVERITY_WARNING,
};

// One parsed line. The strings are slices of the line.
struct BuildDiagnosticLine {
    u32    severity;   // BuildSeverity
    String file;       // as written (may be relative); the tool ("LINK") when there is no location
    u32    line;       // 1-based; 0 when the diagnostic has no location
    u32    column;     // 1-based; 0 when not given
    String code;       // "C2065", "CS1002", "" when none
    String message;
    String project;    // the project MSBuild names at the end ("C:\src\a.vcxproj"), "" when none
};

// Returns 0 when the line is not an error or a warning.
b32 build_parse_diagnostic(String line, BuildDiagnosticLine* out);

#define BUILD_DIAGNOSTICS_CAPACITY 8192
#define BUILD_DIAGNOSTICS_SLOTS (BUILD_DIAGNOSTICS_CAPACITY * 2)   // power of two
#define BUILD_DIAGNOSTICS_TEXT MB(1)

// A kept diagnostic. Its strings are ranges of BuildDiagnostics::text.
struct BuildDiagnostic {
    u32 severity;
    u32 line;
    u32 column;
    u32 file, file_length;         // absolute when the diagnostic has a location
    u32 code, code_length;
    u32 message, message_length;
    u32 project, project_length;
};

// The diagnostics of one build in the order they were printed, each once
// (a header's warning that every source file repeats is kept once, as in
// Visual Studio). One thread adds them while another reads: an entry below
// `count` never changes until the table is cleared. When the table is full,
// further diagnostics are counted in `dropped` instead.
struct BuildDiagnostics {
    BuildDiagnostic* items;   // BUILD_DIAGNOSTICS_CAPACITY
    u32*             slots;   // BUILD_DIAGNOSTICS_SLOTS: 1 + item index, 0 for empty
    char*            text;    // BUILD_DIAGNOSTICS_TEXT
    u32              text_used;
    volatile u32     count;
    volatile u32     dropped;
};

u64    build_diagnostics_memory_required(void);
b32    build_diagnostics_init(BuildDiagnostics* d, Arena* arena);
// Only while nothing reads the table.
void   build_diagnostics_clear(BuildDiagnostics* d);
// Adds a parsed line. A relative file is taken relative to `base_dir` (the
// folder the build ran in); `scratch` holds the joined path while it is
// copied. Returns 1 when the diagnostic was added, 0 when it was already
// there or did not fit.
b32    build_diagnostics_add(BuildDiagnostics* d, Arena* scratch, const BuildDiagnosticLine* line, String base_dir);
inline u32 build_diagnostics_count(BuildDiagnostics* d) { return atomic_load_u32(&d->count); }
inline String build_diagnostic_file(const BuildDiagnostics* d, const BuildDiagnostic* g) {
    return str_make(d->text + g->file, g->file_length);
}
inline String build_diagnostic_code(const BuildDiagnostics* d, const BuildDiagnostic* g) {
    return str_make(d->text + g->code, g->code_length);
}
inline String build_diagnostic_message(const BuildDiagnostics* d, const BuildDiagnostic* g) {
    return str_make(d->text + g->message, g->message_length);
}
inline String build_diagnostic_project(const BuildDiagnostics* d, const BuildDiagnostic* g) {
    return str_make(d->text + g->project, g->project_length);
}
// The diagnostic printed on a line of output, resolved like
// build_diagnostics_add (the Output panel's double click). The strings are
// in `arena`. Returns 0 when the line is not a diagnostic with a location.
b32    build_diagnostic_location(Arena* arena, String line, String base_dir, String* file, u32* line_number,
                                 u32* column);

// ---------------------------------------------------------------------------
// CMake.

// The build tree of a configuration: <folder>/out/build/jooballin-<platform>-<configuration>
// ("out\build\jooballin-x64-Debug"), next to the ones Visual Studio's Open
// Folder makes (out\build\x64-Debug, configured for Ninja in a developer
// prompt, which the IDE does not have) without sharing them.
String build_cmake_build_dir(Arena* arena, String folder, String configuration, String platform);

enum BuildCmakeStep {
    BUILD_CMAKE_CONFIGURE = 0,   // cmake -S <folder> -B <build tree> -DCMAKE_BUILD_TYPE=<configuration> [-A <platform>]
    BUILD_CMAKE_BUILD,           // cmake --build <build tree> --config <configuration> ...
};

// Appends the arguments of a step (after the CMake command). Configuring
// names the platform (-A, for Visual Studio's generators) only with
// `platform` (a new build tree whose generator is CMake's default). Build
// builds the target, Rebuild cleans it first (--clean-first) and Clean runs
// the clean target. Returns 0 when they do not fit.
b32 build_cmake_arguments(const BuildRequest* request, u32 step, b32 platform, char* line, u32* length, u32 capacity);

// The file API query that has CMake describe its build tree (the code
// model) whenever it configures: <build tree>/.cmake/api/v1/query/codemodel-v2.
String build_cmake_query_path(Arena* arena, String build_dir);

// The program `target` builds in `configuration`, from the newest reply of
// the file API in `build_dir` (absolute, in `arena`; `scratch` holds the
// listing). Returns 0 with a sentence in *error when there is no reply,
// CMake does not know the target or it does not build a program.
b32 build_cmake_program(Arena* arena, Arena* scratch, String build_dir, String configuration, String target,
                        String* program, String* error);

// The CMake that comes with the Visual Studio whose MSBuild is at
// `msbuild` (<install>\MSBuild\Current\Bin[\amd64]\MSBuild.exe):
// <install>\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe.
// "" when `msbuild` is not in a Visual Studio install.
String build_cmake_bundled(Arena* arena, String msbuild);

// ---------------------------------------------------------------------------
// NMake projects.
//
// The project's properties are evaluated the way MSBuild evaluates them, in
// document order: the project file and the files it imports that exist,
// then its .user file; PropertyGroup, Choose and Import conditions for the
// request's configuration; the Solution* properties Visual Studio passes,
// the MSBuildProject* and MSBuildThisFile* properties, ProjectDir,
// ProjectName, ... and environment variables. What only MSBuild knows (the
// SDK's own .props, property functions, item lists) stays as written, so a
// value that refers to it is known to be incomplete.

struct BuildProperty {
    String name;
    String value;   // expanded, escaped (%XX) as MSBuild keeps values
    b32    fixed;   // global and reserved properties cannot be changed
};

#define BUILD_EVAL_PROPERTIES 4096
#define BUILD_EVAL_IMPORTS 16      // nested imports followed
#define BUILD_EVAL_CAPACITY MB(32) // the runner's arena: project files and values

struct BuildEvaluation {
    Arena*         arena;     // file contents, values
    Arena*         scratch;   // path conversions
    BuildProperty* properties;
    u32            count;
    u32            files;     // files read
    b32            truncated; // a property or value did not fit
};

// Evaluates the request's project for its configuration. Returns 0 when the
// project file cannot be read, is not an MSBuild project or does not fit.
b32    build_evaluate(BuildEvaluation* e, Arena* arena, Arena* scratch, const BuildRequest* request);
// A property's value, unescaped ("" when it is not defined). *unresolved
// (may be null) is set to the first reference the value still holds
// ("$(VCTargetsPath)", "$([MSBuild]::...)", "@(Items)"), "" when none.
String build_evaluation_value(BuildEvaluation* e, String name, String* unresolved);

struct BuildNmake {
    b32    makefile;      // ConfigurationType is Makefile
    u32    count;         // command lines the action runs, in order
    String names[2];      // their properties ("NMakeBuildCommandLine")
    String commands[2];   // unescaped; "" when the property is not set
    String unresolved;    // the first reference only MSBuild can evaluate, "" when none
    String unresolved_in; // the property that holds it
};

// The command lines of an action: NMakeBuildCommandLine (Build, Start),
// NMakeReBuildCommandLine (or, without one, Clean then Build) and
// NMakeCleanCommandLine.
void build_nmake_commands(BuildEvaluation* e, u32 action, BuildNmake* out);
// The properties Start chooses from (build_choose_launch). Returns 0 with
// *unresolved set when one refers to what only MSBuild can evaluate (a
// debugger command of $(TargetPath) is the NMake output and is fine).
b32    build_evaluation_run_properties(BuildEvaluation* e, BuildRunProperties* out, String* unresolved);
// The script a command line runs from, as MSBuild's Exec task runs it: a
// UTF-8 batch file on Windows (one command per line), a shell script
// elsewhere.
String build_script_text(Arena* arena, String command);
// The command line that runs a script: cmd.exe /Q /D /S /C ""script""
// (Windows) or /bin/sh 'script'. Returns 0 when it does not fit.
b32    build_script_command(String script, char* line, u32* length, u32 capacity);

// ---------------------------------------------------------------------------
// Finding MSBuild.

// Visual Studio's MSBuild in its default install folders under `roots`
// (Program Files, Program Files (x86)):
// <root>\Microsoft Visual Studio\<version>\<edition>\MSBuild\Current\Bin\MSBuild.exe,
// where the version folder is the year up to Visual Studio 2022 ("2022")
// and the major version from Visual Studio 2026 on ("18"). The newest version
// wins, then Enterprise, Professional, Community, Build Tools and any other
// edition (Insiders, Preview). The path is copied into `arena`; returns 0
// when there is none.
b32    build_find_msbuild_in(Arena* arena, Arena* scratch, const String* roots, u32 root_count, String* out);
// The toolchain file keeps the MSBuild found ("msbuild=<path>" lines, "#"
// comments). The MSBuild path it names, "" when none.
String build_toolchain_msbuild(String text);
String build_toolchain_text(Arena* arena, String msbuild);

// ---------------------------------------------------------------------------
// The runner.

enum BuildPhase {
    BUILD_PHASE_IDLE = 0,
    BUILD_PHASE_PREPARING,  // reading the project
    BUILD_PHASE_LOCATING,   // finding MSBuild
    BUILD_PHASE_BUILDING,
    BUILD_PHASE_QUERYING,   // asking MSBuild what to run
    BUILD_PHASE_DONE,
};

enum BuildResult {
    BUILD_RESULT_NONE = 0,
    BUILD_RESULT_SUCCEEDED,   // built (and, for Start, started the program)
    BUILD_RESULT_FAILED,      // MSBuild (or the NMake command line) reported failure
    BUILD_RESULT_CANCELLED,
    BUILD_RESULT_ERROR,       // MSBuild was not found, or a program could not start
};

#define BUILD_RING_CAPACITY MB(1)
#define BUILD_QUERY_CAPACITY KB(256)
#define BUILD_SCRATCH_CAPACITY MB(1)
#define BUILD_COMMAND_CAPACITY KB(48)
#define BUILD_MESSAGE_CAPACITY 1024

typedef void (*BuildNotifyFn)(void* user);

struct BuildRunner {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      cancel;
    volatile u32      phase;       // BuildPhase
    volatile u32      result;      // BuildResult, valid in BUILD_PHASE_DONE
    volatile u32      errors;
    volatile u32      warnings;
    volatile u32      generation;  // counts requests
    f64               elapsed_ms;  // valid in BUILD_PHASE_DONE
    BuildRequest      request;
    BuildNotifyFn     notify;      // called on the runner thread when the phase changes
    void*             user;

    // MSBuild: the override command line prefix (JOOBALLIN_MSBUILD) or the
    // quoted path found once.
    char  msbuild[BUILD_PATH_CAPACITY];
    b32   msbuild_found;
    char  msbuild_path[BUILD_PATH_CAPACITY];   // the MSBuild found ("" for the override)
    // CMake: the override command line prefix (build_runner_set_cmake), or
    // the quoted path found once (Visual Studio's, else "cmake" on PATH).
    char  cmake[BUILD_PATH_CAPACITY];
    b32   cmake_found;
    // Where the MSBuild found is kept ("" for nowhere): later starts use it
    // while it exists, and editing it chooses another one.
    char  toolchain_file[BUILD_PATH_CAPACITY];

    // The build's process; killed by build_runner_cancel from the UI thread.
    PlatformProcess   process;
    volatile u32      process_lock;
    volatile u32      process_live;

    // The program Start ran last (the UI's after BUILD_PHASE_DONE).
    PlatformProcess   program;
    volatile u32      debugging;   // `program` is the debugger running the program
    char  program_name[BUILD_NAME_CAPACITY];
    char  message[BUILD_MESSAGE_CAPACITY];   // the result in a sentence, valid in BUILD_PHASE_DONE

    // Output: a single producer, single consumer ring.
    char*        ring;
    volatile u64 ring_head;    // bytes written
    volatile u64 ring_tail;    // bytes read
    char*        query;        // -getProperty output
    char*        command;      // command line being built
    // The project's evaluation (NMake projects), valid during a request.
    Arena           project;
    BuildEvaluation evaluation;
    b32             nmake;     // the request runs NMake command lines
    char         line[4096];   // partial output line, for counting errors
    u32          line_length;
    // The build's errors and warnings (the UI reads them while it runs).
    BuildDiagnostics diagnostics;
    Arena        scratch;
    b32          started;
};

u64  build_runner_memory_required(void);
// Carves the buffers from `arena` and starts the thread. `msbuild_override`
// (may be empty) is a command line prefix used instead of finding MSBuild
// (the JOOBALLIN_MSBUILD environment variable; tests use a stand-in).
// Without one the thread looks for MSBuild at once (BUILD_PHASE_LOCATING,
// then BUILD_PHASE_IDLE): first the one `toolchain_file` (may be empty)
// names, then with vswhere, then in Visual Studio's default folders. What it
// finds is written to `toolchain_file`; when nothing is found, each build
// looks again.
b32  build_runner_init(BuildRunner* r, Arena* arena, String msbuild_override, String toolchain_file,
                       BuildNotifyFn notify, void* user);
void build_runner_shutdown(BuildRunner* r);
// Uses `command` (a command line prefix; the JOOBALLIN_CMAKE environment
// variable) for CMake instead of finding it. Call it right after init.
void build_runner_set_cmake(BuildRunner* r, String command);
// Starts a request; returns 0 while another runs.
b32  build_runner_start(BuildRunner* r, const BuildRequest* request);
inline b32 build_runner_busy(BuildRunner* r) {
    u32 phase = atomic_load_u32(&r->phase);
    return phase != BUILD_PHASE_IDLE && phase != BUILD_PHASE_DONE;
}
// Ends the build (and every process it started). The request finishes as
// cancelled.
void build_runner_cancel(BuildRunner* r);
// The folder a request's tools run in, which relative paths in their
// output are relative to: the project's (the opened folder for CMake).
String build_request_directory(const BuildRequest* request);
// Moves output written so far into `out`; returns the bytes copied.
u32  build_runner_read(BuildRunner* r, char* out, u32 capacity);
// The program Start ran: whether it still runs, and stopping it.
b32  build_runner_program_running(BuildRunner* r);
void build_runner_stop_program(BuildRunner* r);
// Whether the program Start Debugging ran (the debugger) still runs.
b32  build_runner_debugger_running(BuildRunner* r);
