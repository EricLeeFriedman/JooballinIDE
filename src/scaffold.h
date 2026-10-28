// scaffold.h - new solutions and projects: File > New > Blank Solution and
// Add > New Project.
//
// Like Visual Studio, a blank solution named N is created as
// <location>\N\N.slnx (or .sln) and an empty project as
// <location>\N\N.vcxproj (with its .vcxproj.filters) or <location>\N\N.csproj;
// adding a project also adds it to the solution file, with a configuration
// mapping for every solution configuration (.sln) or the platforms C++ needs
// (.slnx). Nothing that exists is ever overwritten.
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

// Adds a project to the text of a solution (decoded, without a byte order
// mark). `relative_path` is the project file relative to the solution's
// directory. The result keeps the text's line endings and everything in it;
// returns 0 (and why in *error) when the text is not a solution this can
// edit or `arena` is full.
b32 scaffold_add_to_sln(Arena* arena, String text, String name, String relative_path, u32 kind, ScaffoldGuid guid,
                        String* out, const char** error);
b32 scaffold_add_to_slnx(Arena* arena, String text, String relative_path, u32 kind, ScaffoldGuid guid, String* out,
                         const char** error);

// Creates what `kind` names on disk. A solution is created at
// `solution_path` (with its directory); a project at `project_path` (with
// its directory) and added to the solution at `solution_path`, whose file is
// rewritten through a temporary file. Refuses to overwrite anything. All
// memory comes from `arena` and `scratch` (restored). On failure returns 0
// and writes a sentence into `error`; files it created are deleted again.
b32 scaffold_create(Arena* arena, Arena* scratch, u32 kind, String solution_path, String project_path, u64 seed,
                    char* error, u32 error_capacity);
