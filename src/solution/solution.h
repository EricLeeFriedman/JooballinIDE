// solution.h - the data-oriented solution model.
//
// A loaded solution is a set of flat arrays. Records refer to each other by
// u32 index (INVALID_INDEX for "none"); per-project data (items, references,
// targets, ...) is stored contiguously and addressed by first/count ranges.
// All arrays are carved from the model arena with fixed capacities, so
// loading never reallocates and can never grow without bound.
//
// A folder opens like a solution (Visual Studio's Open Folder). It is named
// by its path with a trailing separator ("C:\src\Game\"), so everything
// the IDE keeps by path (recent list, open tabs, the toolbar's choices, the
// index cache in <folder>\.jooballin) tells it from a solution. Its model has
// one project of kind PROJECT_KIND_FOLDER whose items are the folder's files
// and directories; when the folder holds a CMakeLists.txt, every target the
// CMake files declare is a PROJECT_KIND_CMAKE project the toolbar builds,
// with CMake's configurations (solution_cmake.cpp).
#pragma once

#include "base/memory.h"

enum SolutionFormat {
    SOLUTION_FORMAT_UNKNOWN = 0,
    SOLUTION_FORMAT_SLN,
    SOLUTION_FORMAT_SLNX,
    SOLUTION_FORMAT_FOLDER,  // an opened folder (with or without CMake)
};

enum ProjectKind {
    PROJECT_KIND_UNKNOWN = 0,
    PROJECT_KIND_CPP,        // .vcxproj
    PROJECT_KIND_CSHARP,     // .csproj
    PROJECT_KIND_VB,         // .vbproj
    PROJECT_KIND_FSHARP,     // .fsproj
    PROJECT_KIND_SHARED,     // .vcxitems / .shproj / .projitems
    PROJECT_KIND_OTHER_MSBUILD,
    PROJECT_KIND_WEBSITE,    // folder / URL based project, not an MSBuild file
    PROJECT_KIND_FOLDER,     // the opened folder: its items are the files on disk
    PROJECT_KIND_CMAKE,      // a CMake target (add_executable, add_library, ...)
};

enum ProjectFlags {
    PROJECT_FLAG_LOADED     = 1 << 0, // project file was read and parsed
    PROJECT_FLAG_SDK_STYLE  = 1 << 1, // <Project Sdk="..."> (implicit file globs)
    PROJECT_FLAG_HAS_FILTERS = 1 << 2, // a .filters file defined the virtual folders
    PROJECT_FLAG_PROGRAM    = 1 << 3, // a CMake target that builds a program (add_executable)
};

enum ItemFlags {
    ITEM_FLAG_FOLDER   = 1 << 0, // an (possibly empty) folder rather than a file
    ITEM_FLAG_REMOVED  = 1 << 1, // removed by a Remove="" item or disabled default items
    ITEM_FLAG_IMPLICIT = 1 << 2, // added by SDK default globs
};

enum ReferenceKind {
    REFERENCE_PROJECT = 0,
    REFERENCE_PACKAGE,
    REFERENCE_ASSEMBLY,
    REFERENCE_COM,
    REFERENCE_FRAMEWORK,
    REFERENCE_KIND_COUNT,
};

struct SolutionFolder {
    String name;
    String guid;  // .sln only
    String key;   // .slnx full path "/a/b/"
    u32    parent_folder;
};

struct SolutionFile {   // "Solution Items" attached to solution folders
    String path;        // as written in the solution
    String abs_path;
    u32    parent_folder;
};

struct SolutionConfig {
    String configuration; // "Debug"
    String platform;      // "x64"
};

// How a solution configuration maps to a project's own configuration, and
// whether the project builds in it. A rule applies to one project and to the
// solution configurations matching its pattern; it changes only what it
// names. A .sln file has one rule per project and solution configuration
// (ActiveCfg / Build.0 lines); a .slnx file has rules only where a project
// differs from the defaults (<BuildType>, <Platform>, <Build> children).
struct SolutionConfigRule {
    String solution_configuration; // "" (or "*") matches every solution build type
    String solution_platform;      // "" (or "*") matches every solution platform
    String configuration;          // project build type, "" leaves it unchanged
    String platform;               // project platform, "" leaves it unchanged
    u32    project;
    s32    build;                  // 1: builds, 0: does not, -1: unchanged
};

struct Project {
    String      name;
    String      path;      // as written in the solution
    String      abs_path;
    String      dir;       // absolute directory of the project file
    String      guid;
    String      type_guid;
    String      load_error;
    ProjectKind kind;
    u32         flags;
    u32         parent_folder;
    u32         first_item,      item_count;
    u32         first_reference, reference_count;
    u32         first_target,    target_count;
    u32         first_config,    config_count;
    u32         first_property,  property_count;
};

struct ProjectItem {
    String item_type;    // "ClCompile", "Compile", "None", "Folder", ...
    String include;      // as written (after escaping), relative to the project
    String abs_path;
    String virtual_dir;  // folder shown in the explorer ("" = project root),
                         // either a filter ("Source Files\\Core") or a directory
    u32    flags;
};

struct ProjectReference {
    String        name;
    String        detail;   // package version, project path, hint path ...
    ReferenceKind kind;
};

struct ProjectTarget {
    String name;
    String depends_on; // DependsOnTargets / BeforeTargets / AfterTargets summary
};

struct ProjectConfig {
    String configuration;
    String platform;
};

struct ProjectProperty {
    String name;
    String value;
};

struct SolutionCapacity {
    u32 folders;
    u32 files;
    u32 configs;
    u32 projects;
    u32 items;
    u32 references;
    u32 targets;
    u32 project_configs;
    u32 properties;
    u32 diagnostics;
    u32 config_rules;
};

// Load diagnostics. Ticks are platform_ticks units; times stored relative to
// the start of solution_load. Kept in the model so tools can report them.
struct ProjectLoadStats {
    u64 start_ticks;     // job start, relative to the load start
    u64 end_ticks;
    u64 read_ticks;      // reading + decoding the project file
    u64 parse_ticks;     // XML parse, excluding directory scans
    u64 scan_ticks;      // wildcard / SDK directory scans (wall time)
    u64 filters_ticks;   // reading + applying the .filters file
    u64 bytes_read;      // project + filters file bytes
    u32 files_read;
    u32 scans;           // directory walks started
    u32 dirs;            // directories listed by those walks
    u32 entries;         // directory entries seen
    u32 worker;          // worker that ran the project job
};

struct LoadWorkerStats {
    u64 busy_ticks;
    u32 fine_jobs;
    u32 coarse_jobs;
    u32 inline_jobs;
};

enum LoadPhase {
    LOAD_PHASE_INIT = 0,       // model arrays
    LOAD_PHASE_READ_SOLUTION,  // read + decode the .sln/.slnx
    LOAD_PHASE_PARSE_SOLUTION,
    LOAD_PHASE_PROJECTS,       // parallel project jobs
    LOAD_PHASE_MERGE,          // staged outputs -> model arrays
    LOAD_PHASE_COUNT,
};

struct LoadStats {
    u64               phase_ticks[LOAD_PHASE_COUNT];
    u64               total_ticks;
    u32               worker_count;
    ProjectLoadStats* projects;      // project_count entries (model arena)
    LoadWorkerStats   workers[64];
    u64               files_read;
    u64               bytes_read;
    u64               dirs_scanned;
    u64               entries_scanned;
    u64               scratch_peak;  // global scratch used at the end of the parallel phase
};

struct Solution {
    SolutionFormat format;
    String path;       // absolute path to the .sln/.slnx
    String dir;        // its directory
    String name;       // file name without extension

    SolutionFolder*   folders;         u32 folder_count;
    SolutionFile*     files;           u32 file_count;
    SolutionConfig*   configs;         u32 config_count;
    Project*          projects;        u32 project_count;
    ProjectItem*      items;           u32 item_count;
    ProjectReference* references;      u32 reference_count;
    ProjectTarget*    targets;         u32 target_count;
    ProjectConfig*    project_configs; u32 project_config_count;
    ProjectProperty*  properties;      u32 property_count;
    String*           diagnostics;     u32 diagnostic_count;
    SolutionConfigRule* config_rules;  u32 config_rule_count;

    u32 cmake_target_count;   // PROJECT_KIND_CMAKE projects (an opened folder's CMake targets)

    SolutionCapacity capacity;
    b32 truncated;   // some capacity was exhausted; the model is partial
    f64 load_ms;
    LoadStats stats;
};

SolutionCapacity solution_default_capacity(void);

// Whether `path` names a folder (ends with a separator) rather than a
// solution file.
b32 solution_path_is_folder(String path);

// Loads a .sln or .slnx and every project it references. Uses (and expects
// freshly reset) files/strings/model/scratch arenas. Returns 0 only when the
// solution file itself cannot be read; project problems become diagnostics
// and "unavailable" projects.
//
// Projects are loaded in parallel on the job system (jobs.h) when it was
// started; otherwise everything runs on the calling thread. The result is the
// same either way: every project job writes into its own staged output and
// the outputs are appended to the model in solution order afterwards.
//
// A path that ends with a separator, or names a directory, opens the folder
// (SOLUTION_FORMAT_FOLDER): Solution::path is then the folder's absolute path
// with a trailing separator, `dir` the folder and `name` its name. Every file
// and directory below it is an item of its one folder project, except hidden
// entries (names starting with '.': .git, .vs, .jooballin) and CMake build
// trees (directories holding a CMakeCache.txt), which are not listed. A
// CMakeLists.txt in the folder adds its targets (solution_parse_cmake).
b32 solution_load(Memory* memory, String path, SolutionCapacity capacity, Solution* out);

// Lower level entry points (used by solution_load and by tests).
b32  solution_init(Solution* sol, Arena* model, SolutionCapacity capacity);
void solution_parse_sln(Solution* sol, Memory* memory, String text);
void solution_parse_slnx(Solution* sol, Memory* memory, String text);
// Reads <dir>/CMakeLists.txt and the CMakeLists.txt of every directory it
// adds (add_subdirectory), and adds a PROJECT_KIND_CMAKE project for each
// target they declare: add_executable (PROJECT_FLAG_PROGRAM), add_library
// (not INTERFACE, IMPORTED or ALIAS ones) and add_custom_target. A project's
// name and `path` are the target's name, `abs_path` the CMakeLists.txt that
// declares it. Variables set with set() and project() are expanded; a name
// that refers to one that is not known is skipped, and function and macro
// bodies are not run. Conditions are ignored, so a target declared in
// several branches is added once. With a CMakeLists.txt the solution gets
// CMake's configurations (Debug, Release, RelWithDebInfo, MinSizeRel) on
// x64. Returns 0 when <dir>/CMakeLists.txt cannot be read.
b32  solution_parse_cmake(Solution* sol, Memory* memory, String dir);
// Parses project XML that has already been read and appends its items,
// references, ... to the model (single threaded; used by tests).
void project_parse(Solution* sol, Memory* memory, u32 project_index, String text);

// ---------------------------------------------------------------------------
// Loader internals shared by solution.cpp and project.cpp.

// Everything one project produces, staged in worker memory until the merge.
struct ProjectOutput {
    ProjectItem*      items;       u32 item_count;       u32 item_capacity;
    ProjectReference* references;  u32 reference_count;  u32 reference_capacity;
    ProjectTarget*    targets;     u32 target_count;     u32 target_capacity;
    ProjectConfig*    configs;     u32 config_count;     u32 config_capacity;
    ProjectProperty*  properties;  u32 property_count;   u32 property_capacity;
    String*           diagnostics; u32 diagnostic_count; u32 diagnostic_capacity;
    b32               truncated;
};

// Per-worker memory. With several workers all four arenas are chunked and
// draw from the shared Memory arenas, so workers never contend except when
// taking a new chunk. A lone worker uses the shared files/strings directly.
struct LoadWorker {
    Arena* files;    // file contents          (memory->files)
    Arena* strings;  // persistent strings     (memory->strings)
    Arena* scratch;  // temporaries, restored  (chunks of memory->scratch)
    Arena* stage;    // outputs + directory snapshots until the merge (chunks of memory->scratch)
    Arena  own[4];
};

struct LoadContext {
    Solution*      sol;
    Memory*        memory;
    LoadWorker*    workers;
    u32            worker_count;
    ProjectOutput* outputs;     // one per project
    u64            start_ticks;
};

// Creates per-worker arenas in `memory->scratch` (caller marks/restores it).
b32  load_context_init(LoadContext* ctx, Solution* sol, Memory* memory, u32 worker_count);
// Reads and parses one project into ctx->outputs[project_index]. Thread safe
// for distinct projects; `worker` selects the per-worker memory.
void project_load_staged(LoadContext* ctx, u32 project_index, u32 worker);
void project_parse_staged(LoadContext* ctx, u32 project_index, u32 worker, String text);
// Lists the folder of a PROJECT_KIND_FOLDER project into its staged output
// (see solution_load for what is left out).
void project_scan_folder_staged(LoadContext* ctx, u32 project_index, u32 worker);
// Appends a staged output to the model (single threaded, in project order).
void project_merge(Solution* sol, u32 project_index, ProjectOutput* output);

// Helpers shared by the parsers.
ProjectKind project_kind_from_path(String path);
// MSBuild style wildcard match: '*', '?' and "**" (any directories);
// case-insensitive, '/' and '\\' are equivalent.
b32 glob_match(String pattern, String text);
void solution_add_diagnostic(Solution* sol, Memory* memory, String a, String b, String c);
u32  solution_add_folder(Solution* sol, String name, u32 parent);
u32  solution_add_project(Solution* sol, Memory* memory, String name, String path, String type_guid, String guid, u32 parent);
u32  solution_add_file(Solution* sol, Memory* memory, String path, u32 parent);
void solution_add_config(Solution* sol, String configuration, String platform);
// Appends a rule (null when the capacity is exhausted; the model is marked
// truncated). The rule starts unchanged: build -1, empty project values.
SolutionConfigRule* solution_add_config_rule(Solution* sol, u32 project, String solution_configuration,
                                             String solution_platform);
