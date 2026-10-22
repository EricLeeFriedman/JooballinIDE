// solution.h - the data-oriented solution model.
//
// A loaded solution is a set of flat arrays. Records refer to each other by
// u32 index (INVALID_INDEX for "none"); per-project data (items, references,
// targets, ...) is stored contiguously and addressed by first/count ranges.
// All arrays are carved from the model arena with fixed capacities, so
// loading never reallocates and can never grow without bound.
#pragma once

#include "memory.h"

enum SolutionFormat {
    SOLUTION_FORMAT_UNKNOWN = 0,
    SOLUTION_FORMAT_SLN,
    SOLUTION_FORMAT_SLNX,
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
};

enum ProjectFlags {
    PROJECT_FLAG_LOADED     = 1 << 0, // project file was read and parsed
    PROJECT_FLAG_SDK_STYLE  = 1 << 1, // <Project Sdk="..."> (implicit file globs)
    PROJECT_FLAG_HAS_FILTERS = 1 << 2, // a .filters file defined the virtual folders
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

    // Open addressing index over items by absolute path, used to de-duplicate
    // files within a project. Slots hold item indices (INVALID_INDEX = empty).
    u32* item_slots;
    u32* item_slot_hashes;
    u32  item_slot_mask;

    SolutionCapacity capacity;
    b32 truncated;   // some capacity was exhausted; the model is partial
    f64 load_ms;
};

SolutionCapacity solution_default_capacity(void);

// Loads a .sln or .slnx and every project it references. Uses (and expects
// freshly reset) files/strings/model/scratch arenas. Returns 0 only when the
// solution file itself cannot be read; project problems become diagnostics
// and "unavailable" projects.
b32 solution_load(Memory* memory, String path, SolutionCapacity capacity, Solution* out);

// Lower level entry points (used by solution_load and by tests).
b32  solution_init(Solution* sol, Arena* model, SolutionCapacity capacity);
void solution_parse_sln(Solution* sol, Memory* memory, String text);
void solution_parse_slnx(Solution* sol, Memory* memory, String text);
void project_load(Solution* sol, Memory* memory, u32 project_index);
// Parses project XML that has already been read (project_load calls this).
void project_parse(Solution* sol, Memory* memory, u32 project_index, String text);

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
