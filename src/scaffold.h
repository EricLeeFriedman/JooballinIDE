// scaffold.h - new solutions, projects and files: File > New > Blank
// Solution, Add > New Project and Add > New Item.
//
// Like Visual Studio, a blank solution named N is created as
// <location>\N\N.slnx (or .sln) and an empty project as
// <location>\N\N.vcxproj (with its .vcxproj.filters) or <location>\N\N.csproj;
// adding a project also adds it to the solution file, with a configuration
// mapping for every solution configuration (.sln) or the platforms C++ needs
// (.slnx). A C# project also gets a NuGet.Config without package sources in
// its folder (unless the folder has one), so building it never downloads
// packages. A new item is an empty file added to a C++ project (and to the
// filter for its kind in the .filters) or to a C# project (SDK-style
// projects include .cs files by themselves). Nothing that exists is ever
// overwritten.
//
// The text generators and the solution edits are pure functions of their
// inputs (tests compare their output); scaffold_create does the disk work and
// runs on the workspace's loader thread, never on the UI thread.
#pragma once

#include "arena.h"

enum ScaffoldKind {
    SCAFFOLD_NONE = 0,
    SCAFFOLD_SOLUTION,         // a blank solution
    SCAFFOLD_CPP_PROJECT,      // an empty C++ project (.vcxproj)
    SCAFFOLD_CSHARP_PROJECT,   // an empty SDK-style C# class library (.csproj)
    SCAFFOLD_ITEM,             // an empty file added to a project
    SCAFFOLD_KIND_COUNT,
};

// Longest solution or project name accepted (UTF-8 bytes).
#define SCAFFOLD_NAME_MAX 100

// Why `name` cannot name a solution or project (a sentence for the user), or
// null when it can: empty, too long, characters Visual Studio refuses
// (/ ? : & \ * " < > | # % and control characters), a leading space, a
// trailing space or period, or a reserved device name (CON, NUL, COM1, ...).
const char* scaffold_check_name(String name);
// Why `location` cannot hold new files (it must be an absolute directory
// path without wildcard or reserved characters), or null when it can.
const char* scaffold_check_location(String location);

// <location><sep><name><sep><name><extension>, built in `arena` with the
// platform's separator. The extension is .slnx or .sln for a solution,
// .vcxproj or .csproj for a project. Empty when the arena is full.
String scaffold_path(Arena* arena, String location, String name, u32 kind, b32 slnx);

// A random (version 4) GUID made from `seed`: equal seeds give equal GUIDs.
struct ScaffoldGuid {
    u8 bytes[16];
};
ScaffoldGuid scaffold_guid(u64 seed);
// "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" (.sln) or, with `upper` 0 and
// `braces` 0, "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" (.slnx). `out` holds 39 bytes.
void scaffold_guid_format(ScaffoldGuid guid, b32 upper, b32 braces, char* out);

// `to` relative to the directory `from_dir`, with `sep` between components
// ("..\Other\Other.vcxproj"). Components compare ASCII case-insensitively;
// paths on different roots (drives) give `to` itself. Built in `arena`.
String scaffold_relative_path(Arena* arena, String from_dir, String to, char sep);

// Every function that builds text appends it to `arena`, which must be a
// plain (not chunked) arena.
//
// File contents, built in `arena` (empty when it is full). Text uses CRLF
// line endings like Visual Studio's templates.
String scaffold_solution_text(Arena* arena, b32 slnx, ScaffoldGuid solution_guid);
String scaffold_vcxproj_text(Arena* arena, String name, ScaffoldGuid project_guid);
String scaffold_filters_text(Arena* arena);
String scaffold_csproj_text(Arena* arena);
String scaffold_nuget_config_text(Arena* arena);

// Adds a project to the text of a solution (decoded, without a byte order
// mark). `relative_path` is the project file relative to the solution's
// directory. The result keeps the text's line endings and everything in it;
// returns 0 (and why in *error) when the text is not a solution this can
// edit or `arena` is full.
b32 scaffold_add_to_sln(Arena* arena, String text, String name, String relative_path, u32 kind, ScaffoldGuid guid,
                        String* out, const char** error);
b32 scaffold_add_to_slnx(Arena* arena, String text, String relative_path, u32 kind, ScaffoldGuid guid, String* out,
                         const char** error);

// New items. `project_kind` is SCAFFOLD_CPP_PROJECT or SCAFFOLD_CSHARP_PROJECT.
//
// The file name for the name typed in Add New Item: `name` when it has an
// extension, else `name` + `extension` (built in `arena`; empty when full).
String scaffold_item_name(Arena* arena, String name, String extension);
// Add New Item's default name in `folder`, as Visual Studio picks it: the
// first of <stem><extension>, <stem>1<extension>, <stem>2<extension>, ...
// (from <stem>1 when `numbered`) that no file or folder there has. Written
// into `out` (zero terminated); 0 when it does not fit or names up to 999
// are all taken. Reads the disk: call it off the UI thread.
b32 scaffold_free_item_name(Arena* scratch, String folder, String stem, String extension, b32 numbered, char* out,
                            u32 capacity);
// The MSBuild item type Visual Studio gives a file of this name: ClCompile,
// ClInclude or None in a C++ project, Compile or None in a C# project.
const char* scaffold_item_type(u32 project_kind, String file_name);
// The filter Visual Studio's empty project puts an item type under
// ("Source Files", "Header Files"), or "".
const char* scaffold_item_filter(String item_type);
// Whether a project's text is SDK-style (<Project Sdk="...">, <Sdk> or an
// <Import Sdk="...">).
b32 scaffold_is_sdk_project(String text);
// Adds <item_type Include="include"> (with a <Filter> child unless `filter`
// is empty) to the text of a project or .filters file, in a new <ItemGroup>
// before the import of Microsoft.Cpp.targets or Microsoft.CSharp.targets,
// else last in <Project>. `include` is escaped for MSBuild and XML. Returns
// 0 (and why in *error) when the text is not a project this can edit or
// `arena` is full.
b32 scaffold_add_item(Arena* arena, String text, String item_type, String include, String filter, String* out,
                      const char** error);

// Creates what `kind` names on disk. A solution is created at
// `solution_path` (with its directory); a project at `project_path` (with
// its directory) and added to the solution at `solution_path`, whose file is
// rewritten through a temporary file. Refuses to overwrite anything. All
// memory comes from `arena` and `scratch` (restored). On failure returns 0
// and writes a sentence into `error`; files it created are deleted again.
b32 scaffold_create(Arena* arena, Arena* scratch, u32 kind, String solution_path, String project_path, u64 seed,
                    char* error, u32 error_capacity);
// Creates the empty file `item_path` and adds it to the project at
// `project_path` (a .vcxproj and its .filters, or a .csproj), whose files
// are rewritten through temporary files. Refuses a file that exists or that
// the project lists, and leaves the project as it was on failure. Memory and errors as
// scaffold_create.
b32 scaffold_create_item(Arena* arena, Arena* scratch, String project_path, String item_path, char* error,
                         u32 error_capacity);
