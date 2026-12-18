// scaffold.h - new solutions, projects, files and references: File > New >
// Blank Solution, Add > New Project, Add > New Item, Add > Reference and a
// reference's Remove.
//
// Like Visual Studio, a blank solution named N is created as
// <location>\N\N.slnx (or .sln) and an empty project as
// <location>\N\N.vcxproj (with its .vcxproj.filters) or <location>\N\N.csproj;
// adding a project also adds it to the solution file, with a configuration
// mapping for every solution configuration (.sln) or the platforms C++ needs
// (.slnx). A C++ project is an Empty Project (an application) or, with
// SCAFFOLD_STATIC_LIBRARY, a Static Library (ConfigurationType
// StaticLibrary: building it makes a .lib), or, with SCAFFOLD_WINDOWS_APP, a
// Windows Desktop Application (linker SubSystem Windows, _WINDOWS, and a
// <name>.cpp whose wWinMain registers a window class, creates a window and
// runs its message loop; user32 and gdi32 come with the libraries MSBuild
// links by default). A C++ application's linker subsystem can be switched
// between Console and Windows later (SCAFFOLD_SUBSYSTEM, Visual Studio's
// Linker > System > SubSystem property). A C# project is a console
// application, like Visual Studio's Console App, and can get its Program.cs
// (a top-level statement that prints Hello, World!). It also gets a
// NuGet.Config without package sources in its folder (unless the folder has
// one), so building it never downloads packages; adding a package reference
// turns nuget.org on in that file, when it is still the one written here.
// A new item is an empty file added to a C++ project (and to the filter for
// its kind in the .filters) or to a C# project (SDK-style projects include
// .cs files by themselves). A reference is a NuGet package
// (PackageReference) or an assembly file (Reference with a HintPath) added
// to a C# project, or another C++ project of the solution (ProjectReference
// with the referenced project's GUID, as Visual Studio's Add Reference
// writes it: MSBuild then builds that project first and links its .lib)
// added to a C++ project; removing one deletes its item (and the
// <ItemGroup> it leaves empty). Unlike Visual Studio, a C++ project
// reference also adds the referenced project's folder to the project's
// include directories (an unconditional <ItemDefinitionGroup> setting
// AdditionalIncludeDirectories to that folder, relative to the project,
// and the inherited ones), so its headers can be included by name; removing
// the reference removes that group again unless another reference still
// needs the folder. Nothing that exists is ever overwritten.
//
// The text generators and the solution edits are pure functions of their
// inputs (tests compare their output); scaffold_create does the disk work and
// runs on the workspace's loader thread, never on the UI thread.
#pragma once

#include "base/arena.h"

enum ScaffoldKind {
    SCAFFOLD_NONE = 0,
    SCAFFOLD_SOLUTION,         // a blank solution
    SCAFFOLD_CPP_PROJECT,      // an empty C++ project (.vcxproj)
    SCAFFOLD_CSHARP_PROJECT,   // an SDK-style C# console application (.csproj)
    SCAFFOLD_ITEM,             // an empty file added to a project
    SCAFFOLD_PACKAGE_REFERENCE,  // a NuGet package added to a C# project
    SCAFFOLD_ASSEMBLY_REFERENCE, // an assembly file (.dll) added to a C# project
    SCAFFOLD_REMOVE_REFERENCE,   // a reference removed from a C# or C++ project
    SCAFFOLD_PROJECT_REFERENCE,  // a C++ project of the solution added to a C++ project
    SCAFFOLD_RENAME,             // a file or project renamed on disk and in the files that list it
    SCAFFOLD_DELETE,             // a file removed from the files that list it (and deleted), or a project removed
    SCAFFOLD_SUBSYSTEM,          // a C++ project's linker subsystem set (Console, or Windows with SCAFFOLD_WINDOWS_APP)
    SCAFFOLD_KIND_COUNT,
};

enum ScaffoldFlags {
    SCAFFOLD_PROGRAM = 1,         // a new C# project gets its Program.cs
    SCAFFOLD_STATIC_LIBRARY = 2,  // a new C++ project is a static library (.lib)
    SCAFFOLD_WINDOWS_APP = 4,     // a new C++ project is a Windows (GUI) application; SCAFFOLD_SUBSYSTEM: Windows
};

// The file SCAFFOLD_PROGRAM writes next to the project.
#define SCAFFOLD_PROGRAM_FILE "Program.cs"
// The version a package reference gets when none is typed: NuGet's newest
// stable version.
#define SCAFFOLD_PACKAGE_LATEST "*"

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
// A .vcxproj is a console application, a static library with
// SCAFFOLD_STATIC_LIBRARY in `flags`, or a Windows application with
// SCAFFOLD_WINDOWS_APP (the first wins when both are given). It lists no
// files.
String scaffold_vcxproj_text(Arena* arena, String name, ScaffoldGuid project_guid, u32 flags);
String scaffold_filters_text(Arena* arena);
String scaffold_csproj_text(Arena* arena);
// Program.cs: Console.WriteLine("Hello, World!"); as a top-level statement.
String scaffold_program_text(Arena* arena);
// The <name>.cpp of a new Windows application: wWinMain registers a window
// class, creates a window titled `name` that paints "Hello, World!", and
// runs the message loop until the window closes. Starts with a UTF-8 byte
// order mark, so MSVC reads a name that is not ASCII as UTF-8.
String scaffold_winmain_text(Arena* arena, String name);
// The NuGet.Config of a new C# project: without package sources, or (once a
// package is added) with nuget.org alone.
String scaffold_nuget_config_text(Arena* arena);
String scaffold_nuget_online_text(Arena* arena);
// Whether a NuGet.Config's text is the one scaffold_nuget_config_text
// writes (ignoring a byte order mark and carriage returns).
b32    scaffold_is_offline_nuget_config(String text);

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

// References. `kind` is SCAFFOLD_PACKAGE_REFERENCE,
// SCAFFOLD_ASSEMBLY_REFERENCE or SCAFFOLD_PROJECT_REFERENCE.
//
// Why `id` cannot name a NuGet package (letters, digits, '.', '_' and '-',
// at most 100 bytes, not starting or ending with '.' or '-'), or null.
const char* scaffold_check_package(String id);
// Why `version` is not a NuGet version, floating version ("1.*", "*") or
// range ("[1.0,2.0)"), or null. Empty is fine: SCAFFOLD_PACKAGE_LATEST.
const char* scaffold_check_package_version(String version);
// Why `path` cannot name an assembly file to reference (an absolute path to
// a .dll), or null.
const char* scaffold_check_assembly(String path);
// Adds <PackageReference Include="name" Version="value" />,
// <Reference Include="name"><HintPath>value</HintPath></Reference> or
// <ProjectReference Include="name"><Project>value</Project></ProjectReference>
// (without <Project> when `value` is empty) the way scaffold_add_item adds
// an item. Returns 0 (and why in *error) like it.
b32 scaffold_add_reference(Arena* arena, String text, u32 kind, String name, String value, String* out,
                           const char** error);
// Whether a project's text has a reference of `kind` to `name` (ignoring
// case; a Reference's Include is compared up to its first comma, a
// ProjectReference's as a path).
b32 scaffold_has_reference(Arena* arena, String text, u32 kind, String name);
// The <ProjectGuid> of a project's text in Visual Studio's ProjectReference
// form, "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" (lower case, built in
// `arena`), or empty when the text has none that is a GUID.
String scaffold_project_guid(Arena* arena, String text);
// The folder a ProjectReference Include (as written, relative to the
// project) adds to the include directories: its directory, or "." for a
// project next to this one. Built in `arena`.
String scaffold_include_directory(Arena* arena, String project_reference);
// Whether an <ItemDefinitionGroup>'s <ClCompile> in a project's text lists
// `dir` in its AdditionalIncludeDirectories (ignoring case, the separator
// and a trailing one).
b32 scaffold_lists_include_directory(Arena* arena, String text, String dir);
// Adds an unconditional
// <ItemDefinitionGroup><ClCompile><AdditionalIncludeDirectories>dir;
// %(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>... to a
// project's text where scaffold_add_item puts an <ItemGroup> (after the
// configurations' item definitions, so it adds to theirs). A text that
// lists `dir` already is returned as it is. Returns 0 (and why in *error)
// like scaffold_add_item.
b32 scaffold_add_include_directory(Arena* arena, String text, String dir, String* out, const char** error);
// Removes the group scaffold_add_include_directory writes for `dir`, with
// its lines; a text without it (never written, or edited since) is
// returned as it is. Returns 0 (and why in *error) when the text is not a
// project this can edit or `arena` is full.
b32 scaffold_remove_include_directory(Arena* arena, String text, String dir, String* out, const char** error);
// Removes the first <item_type Include="name"> item ("PackageReference",
// "Reference" or "ProjectReference") from an <ItemGroup> of a project's
// text: a package by its id, an assembly by its name (the Include up to its
// first comma), a project by its path or else its file name, all ignoring
// case. The lines it took go with it, and so does its <ItemGroup> when
// nothing else is left in it; everything else is kept as it was. Returns 0
// (and why in *error) when the text is not a project this can edit, does
// not list the reference (it may come from an imported file), lists it in
// one item with others ("A;B"), or `arena` is full.
b32 scaffold_remove_reference(Arena* arena, String text, String item_type, String name, String* out,
                              const char** error);

// Renaming. Why `name` cannot be a file's new name (a sentence for the
// user), or null when it can: empty, longer than SCAFFOLD_FILE_NAME_MAX
// bytes, a path separator or a character Windows refuses (: * ? " < > | and
// control characters), a leading space, a trailing space or period, "." or
// "..", or a reserved device name (CON, NUL, COM1, ...).
#define SCAFFOLD_FILE_NAME_MAX 255
const char* scaffold_check_file_name(String name);
// Renames every item of a project's (or .filters file's) text that names
// the file at the absolute path `old_path`, resolved against `project_dir`:
// the Include, Update and Remove attributes of any element below
// <Project>, each entry of a list ("a.cpp;b.cpp") on its own, compared
// ignoring case and the separator. An entry keeps the folder it was written
// with and gets `new_name` (escaped for MSBuild and XML) as its file name.
// Entries with wildcards or properties other than the project directory
// ($(ProjectDir), $(MSBuildProjectDirectory), $(MSBuildThisFileDirectory))
// are left alone. Writes the text to *out (the text itself when nothing
// names the file) and how many entries changed to *count. Returns 0 (and why
// in *error) when the text is not a project this can edit or `arena` is full.
b32 scaffold_rename_item(Arena* arena, String text, String project_dir, String old_path, String new_name,
                         String* out, u32* count, const char** error);
// Renames the file at the absolute path `old_path` in a solution's text
// (decoded, without a byte order mark; .slnx when `slnx`): a project's path
// (a .sln Project line, a .slnx <Project Path>, and <BuildDependency
// Project>) or a solution item's (a .sln SolutionItems line, a .slnx <File
// Path>), resolved against `solution_dir`. Each keeps the folder it was
// written with and gets `new_name` as its file name; a .sln project's name
// becomes `project_name` unless it is empty. Everything else is kept as it
// was. Writes *out and *count like scaffold_rename_item; returns 0 (and why
// in *error) when the text is not a solution this can edit or `arena` is
// full.
b32 scaffold_rename_in_solution(Arena* arena, String text, b32 slnx, String solution_dir, String old_path,
                                String new_name, String project_name, String* out, u32* count, const char** error);
// The absolute paths of the MSBuild project files (names ending in "proj")
// a solution's text lists, at most `capacity` of them, built in `arena`.
// Returns how many.
u32 scaffold_solution_projects(Arena* arena, String text, b32 slnx, String solution_dir, String* out, u32 capacity);

// Deleting (the Solution Explorer's Delete, Del). Removes every item of a
// project's (or .filters file's) text that names the file at `path`
// (matched like scaffold_rename_item): an item element in an <ItemGroup>
// whose Include, Update or Remove names it goes with its lines (and its
// <ItemGroup> when nothing else is left in it); in a list ("a.cpp;b.cpp")
// only its entry goes. Writes *out (the text itself when nothing names the
// file) and how many entries went to *count. Returns 0 (and why in *error)
// when the text is not a project this can edit or `arena` is full.
b32 scaffold_remove_item(Arena* arena, String text, String project_dir, String path, String* out, u32* count,
                         const char** error);
// Removes the file at `path` from a solution's text (.slnx when `slnx`): a
// solution item's line (.sln SolutionItems) or <File> element, or a
// project: its Project ... EndProject lines and every line of the Global
// sections that names its GUID (.sln), or its <Project> element and the
// <BuildDependency> elements on it (.slnx). Writes *out and *count like
// scaffold_remove_item; returns 0 (and why in *error) when the text is not a
// solution this can edit or `arena` is full.
b32 scaffold_remove_from_solution(Arena* arena, String text, b32 slnx, String solution_dir, String path, String* out,
                                  u32* count, const char** error);

enum ScaffoldDeleteMode {
    SCAFFOLD_DELETE_REMOVE = 0,  // only from the files that list it
    SCAFFOLD_DELETE_FILE = 1,    // ... and the file goes to the Recycle Bin
};

// The linker subsystem (Visual Studio's Linker > System > SubSystem,
// link.exe's /SUBSYSTEM) of a C++ project's text, set to Windows when
// `windows`, else Console: the text of every <SubSystem> of a <Link> in an
// <ItemDefinitionGroup> changes, and so does the _CONSOLE or _WINDOWS entry
// of every <PreprocessorDefinitions> of a <ClCompile> there (the macro
// Visual Studio's templates define for each). A project whose item
// definitions set no subsystem gets an unconditional
// <ItemDefinitionGroup><Link><SubSystem> where scaffold_add_include_directory
// puts its group. Everything else is kept as it was. Writes the text to
// *out (the text itself when nothing changes) and how many places changed
// to *count. Returns 0 (and why in *error) when the text is not a project
// this can edit, its configurations build no application (only
// ConfigurationType Application links a program), or `arena` is full.
b32 scaffold_set_subsystem(Arena* arena, String text, b32 windows, String* out, u32* count, const char** error);

// Creates what `kind` names on disk. A solution is created at
// `solution_path` (with its directory); a project at `project_path` (with
// its directory, with SCAFFOLD_PROGRAM in `flags` a C# project's Program.cs,
// with SCAFFOLD_STATIC_LIBRARY a C++ project that builds a .lib, and with
// SCAFFOLD_WINDOWS_APP a Windows application with its <name>.cpp, listed in
// the project and in its .filters under Source Files) and
// added to the solution at `solution_path`, whose file is rewritten through
// a temporary file. Refuses to overwrite anything. All
// memory comes from `arena` and `scratch` (restored). On failure returns 0
// and writes a sentence into `error`; files it created are deleted again.
b32 scaffold_create(Arena* arena, Arena* scratch, u32 kind, String solution_path, String project_path, u32 flags,
                    u64 seed, char* error, u32 error_capacity);
// Creates the empty file `item_path` and adds it to the project at
// `project_path` (a .vcxproj and its .filters, or a .csproj), whose files
// are rewritten through temporary files. Refuses a file that exists or that
// the project lists, and leaves the project as it was on failure. Memory and errors as
// scaffold_create.
b32 scaffold_create_item(Arena* arena, Arena* scratch, String project_path, String item_path, char* error,
                         u32 error_capacity);
// Adds a reference of `kind` to the project at `project_path`. To a C#
// project: the package `name` at `version` (SCAFFOLD_PACKAGE_LATEST when
// empty), or the assembly file at the absolute path `name` (its HintPath
// relative to the project). To a C++ project: the C++ project at the
// absolute path `name` (another .vcxproj, written relative to the project,
// with the GUID that project's file declares; `version` is not used),
// refused when that project already builds on this one through the
// ProjectReference items of the project files (a cycle, as Visual Studio
// refuses it) or when that cannot be checked; its folder is added to the
// include directories (scaffold_add_include_directory). The project is
// rewritten through a temporary file; a package
// also turns nuget.org on in the project folder's NuGet.Config when it is
// the one scaffold_create wrote. Refuses a reference the project has.
// Memory and errors as scaffold_create.
b32 scaffold_create_reference(Arena* arena, Arena* scratch, String project_path, u32 kind, String name,
                              String version, char* error, u32 error_capacity);
// Renames the file at `old_path` to `new_path` (in the same folder) on disk
// and in the files that list it. `project_path` is the project the file is
// an item of, or `old_path` itself to rename that project (a .vcxproj or
// .csproj: its .filters and .user files go with it, the solution file at
// `solution_path` gets the new path and name, and every project the
// solution lists that references it gets the new path), or empty for a
// file no project lists (a solution item, or a file of an opened folder).
// The solution file is edited for a solution item and a project, unless
// `solution_path` is an opened folder (ends with a separator). Every text is
// edited before anything is written, and a failure puts back what was
// renamed or written (best effort). Refuses a new name that another file or
// folder has (a change of case alone is fine). Memory and errors as
// scaffold_create.
b32 scaffold_rename(Arena* arena, Arena* scratch, String solution_path, String project_path, String old_path,
                    String new_path, char* error, u32 error_capacity);
// Removes the file at `path` from the files that list it, like
// scaffold_rename names them (`project_path`: the project it is an item of,
// `path` itself for a project, or empty), and with SCAFFOLD_DELETE_FILE
// deletes it: `recycle` is the command line prefix of a program that moves
// the file named after it to the Recycle Bin (this exe's --recycle helper
// mode) and exits with 0; when it is empty the file is deleted for good. A
// project is only removed from the solution file: its files stay. The
// texts are edited and written before the file goes, and put back (best
// effort) when it cannot go. Removing a file nothing lists is refused.
// Memory and errors as scaffold_create.
b32 scaffold_delete(Arena* arena, Arena* scratch, String solution_path, String project_path, String path, u32 mode,
                    String recycle, char* error, u32 error_capacity);
// Sets the linker subsystem of the C++ project at `project_path`
// (scaffold_set_subsystem: Windows when `windows`), which is rewritten
// through a temporary file unless nothing changes. Memory and errors as
// scaffold_create.
b32 scaffold_set_project_subsystem(Arena* arena, Arena* scratch, String project_path, b32 windows, char* error,
                                   u32 error_capacity);
// Removes the reference `name` of `item_type` (scaffold_remove_reference)
// from the project at `project_path`, which is rewritten through a temporary
// file. A C++ project reference takes its include directory with it
// (scaffold_remove_include_directory) unless another project reference is
// in the same folder. Memory and errors as scaffold_create.
b32 scaffold_delete_reference(Arena* arena, Arena* scratch, String project_path, String item_type, String name,
                              char* error, u32 error_capacity);
