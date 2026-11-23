// dotnet.h - the .NET namespaces C# completion offers after `using`.
//
// Visual Studio completes `using System.` with the namespaces of the
// assemblies a project compiles against. Here those are, for the C#
// projects of the solution together:
//   * the reference assemblies of their target frameworks: the targeting
//     packs in the .NET SDK's packs folder (Microsoft.NETCore.App.Ref for
//     netcoreapp and net5.0 and later, NETStandard.Library.Ref for
//     netstandard2.1, the netstandard.library package for netstandard2.0)
//     or the Reference Assemblies folder (.NET Framework), and the packs of
//     the shared frameworks they reference (FrameworkReference;
//     Microsoft.AspNetCore.App for the Web SDK, Microsoft.WindowsDesktop.App
//     for WPF and Windows Forms);
//   * the NuGet packages they reference, from the global packages folder
//     once a restore put them there: the package's ref\<framework> folder,
//     else its lib\<framework> folder, for the nearest framework it has;
//     and the packages those depend on, as their .nuspec files list them
//     for the nearest framework, all the way down (Microsoft.Extensions.AI's
//     IChatClient comes with OllamaSharp that way). A package depended on
//     more than once is read once, at the highest version asked for (else
//     the newest one there);
//   * the assembly files they reference (Reference with a HintPath).
//
// Besides namespaces, an assembly's public types and their public members
// are read (DotnetTypes), with the type each member's signature names, so
// completion can offer them and follow an expression through them.
//
// dotnet_solution_spec writes what the project files say (no disk work, so
// the loader can do it with the solution in hand); dotnet_resolve turns that
// into assembly files by listing a few folders (and reading the packages'
// .nuspec files); dotnet_read_assembly reads
// the namespaces of one assembly straight from its ECMA-335 metadata: its
// TypeDef table (public types) and ExportedType table (forwarded types).
// The namespaces of a solution are the union of those, with every parent of
// a namespace ("System" for "System.IO") in it too.
//
// Every input is hostile: reads are bounds checked and a damaged file adds
// nothing. Nothing allocates: capacities are fixed, and what does not fit
// is dropped (`truncated` says so).
#pragma once

#include "base/arena.h"

struct Solution;

#define DOTNET_MAX_NAMESPACES 4096
#define DOTNET_NAMESPACE_BYTES KB(128)
#define DOTNET_MAX_ASSEMBLIES 2048
#define DOTNET_SPEC_CAPACITY KB(64)
// Assemblies with more metadata are not read. Packages run to several MB
// (Anthropic's has 6) and the Windows SDK projection and the Android and iOS
// reference assemblies to 15 to 18 MB.
#define DOTNET_METADATA_BYTES MB(32)

// A set of namespaces, in the order they were added.
struct DotnetNamespaces {
    char* chars;       // names, back to back
    u32*  start;       // into chars
    u16*  len;
    u16*  parent_len;  // the length of the parent's name ("System" in "System.IO"), 0 for none
    u32*  slots;       // hash table: index + 1, 0 when free
    u32   slot_mask;
    u32   count;
    u32   chars_used;
    b32   truncated;   // a namespace did not fit
};

u64  dotnet_namespaces_memory_required(void);
b32  dotnet_namespaces_init(DotnetNamespaces* ns, Arena* arena);
void dotnet_namespaces_clear(DotnetNamespaces* ns);
// Adds `name` ("System.Collections.Generic") and its parents. Names that
// are not dotted identifiers are ignored. Returns 0 when one did not fit.
b32  dotnet_namespaces_add(DotnetNamespaces* ns, String name);
b32  dotnet_namespaces_has(const DotnetNamespaces* ns, String name);
// The index of `name`, or INVALID_INDEX.
u32  dotnet_namespaces_find(const DotnetNamespaces* ns, String name);
inline String dotnet_namespace(const DotnetNamespaces* ns, u32 i) {
    return str_make(ns->chars + ns->start[i], ns->len[i]);
}

// The public top-level types of the assemblies and their public members
// (what completion lists after `using Ns;`, `Ns.`, `Type.` and `value.`),
// with the type of each member as its signature names it: a field's or
// property's type, a method's return type and the type of its last `out`
// parameter (`TryGetValue(key, out T value)`), so the type of an expression
// is followed through assembly members (`client.Messages.Create(...)`).
// Overloads are one member: the first one's types are kept.
#define DOTNET_MAX_TYPES 65536
#define DOTNET_MAX_MEMBERS (1u << 19)
#define DOTNET_MAX_NAMES (1u << 17)     // distinct names (types, members, base namespaces)
#define DOTNET_NAME_BYTES MB(2)
// Distinct types that signatures name (DotnetRef). A signature whose type
// does not fit has none, and `truncated` says so.
#define DOTNET_MAX_REFS (1u << 16)

enum DotnetMemberFlags {
    DOTNET_MEMBER_STATIC = 1,   // static (or const / an enum's value)
};

// A type as a signature names it. Refs are interned: the same type is the
// same ref. A generic instance's arguments are a list: `ref_arg` is the
// first, and each argument's `ref_next` the one after it.
enum DotnetRefKind {
    DOTNET_REF_TYPE = 0,   // ref_namespace.ref_name, with type arguments
    DOTNET_REF_ARRAY,      // an array of ref_arg
    DOTNET_REF_VAR,        // the declaring type's generic parameter number ref_name
    DOTNET_REF_MVAR,       // the method's generic parameter number ref_name
};

struct DotnetTypes {
    // Distinct names, back to back, with search_char_mask of each.
    char* chars;
    u32*  name_start;
    u8*   name_len;      // names are at most 255 bytes
    u32*  name_mask;
    u32*  name_slots;    // hash table: name + 1, 0 when free
    u32   name_count;
    u32   chars_used;
    // Types, by namespace and name ("List" for List`1).
    u32*  type_name;
    u16*  type_namespace;      // DotnetNamespaces index
    u8*   type_kind;           // SymbolKind: class, struct, interface or enum
    u32*  type_base_name;      // the base type's name, INVALID_INDEX for none
    u32*  type_base_namespace; // ... and its namespace's name
    u32*  type_first;          // its members
    u32*  type_member_count;
    u16*  type_assembly;       // the `assembly` it was read with
    u32*  type_row;            // its TypeDef row there (dotnet_type_source)
    u32*  type_slots;          // hash table by (namespace, name): type + 1
    u32   type_count;
    u32   assembly;            // recorded with the types read next (the reader's numbering)
    // Members, each name once per type (overloads are one item).
    u32*  member_name;
    u8*   member_kind;         // SymbolKind: function, variable, property or enumerator
    u8*   member_flags;        // DotnetMemberFlags
    u32*  member_type;         // DotnetRef: its type, a method's return type (INVALID_INDEX: none, void)
    u32*  member_out;          // DotnetRef: a method's last out parameter's type, or INVALID_INDEX
    u32   member_count;
    // The types signatures name (DotnetRefKind).
    u8*   ref_kind;
    u32*  ref_name;            // TYPE: a name ("List" for List`1); VAR, MVAR: the parameter's number
    u32*  ref_namespace;       // TYPE: its namespace's name, INVALID_INDEX for none (a nested type)
    u32*  ref_arg;             // TYPE: its first type argument; ARRAY: the element; else INVALID_INDEX
    u32*  ref_next;            // the next type argument of the type this one is an argument of
    u32*  ref_slots;           // hash table: ref + 1
    u32   ref_count;
    u32   ref_capacity;        // DOTNET_MAX_REFS (lower only to test a full table)
    b32   truncated;           // a type, member or ref did not fit
};

u64  dotnet_types_memory_required(void);
b32  dotnet_types_init(DotnetTypes* t, Arena* arena);
void dotnet_types_clear(DotnetTypes* t);
inline String dotnet_name(const DotnetTypes* t, u32 name) {
    return str_make(t->chars + t->name_start[name], t->name_len[name]);
}
// The type `name` of namespace `ns` (a DotnetNamespaces index), or INVALID_INDEX.
u32  dotnet_types_find(const DotnetTypes* t, u32 ns, String name);

// The type ref `ref` (DOTNET_REF_TYPE) names, or INVALID_INDEX when the
// assemblies do not have it.
u32  dotnet_ref_type(const DotnetTypes* t, const DotnetNamespaces* ns, u32 ref);
// Type argument `n` (0-based) of `ref`, or INVALID_INDEX.
u32  dotnet_ref_argument(const DotnetTypes* t, u32 ref, u32 n);
// Writes `ref` as C# spells it: short names, keywords for the built-in
// types (`string`, `int`), `T?` for Nullable<T>, `T[]`, `List<int>`.
// Generic parameter n is written as `subst[n]` (a ref) when n < subst_count
// and that is not INVALID_INDEX, else as "T", "T1", ... (or "TMethod").
// Returns the length written (zero terminated); 0 when it does not fit.
u32  dotnet_ref_spell(const DotnetTypes* t, u32 ref, const u32* subst, u32 subst_count, char* out, u32 capacity);

// The usings Microsoft.NET.Sdk adds to a project with ImplicitUsings.
#define DOTNET_IMPLICIT_USINGS 7
extern const char* const dotnet_implicit_usings[DOTNET_IMPLICIT_USINGS];

// What C# highlighting colors (symbol_colors_apply_dotnet): the public
// types of the assemblies by namespace and name, and the values of their
// enums. The thread that owns a DotnetNamespaces and DotnetTypes builds it
// from them whole; after that it is only read, so it can be handed to
// another thread (the completion worker hands it to the editor).
//
// Namespaces are kept a part each ("IO" under "System"), so a dotted name
// in a document is looked up one identifier at a time. Every type and
// namespace of the sources fits; enum values beyond DOTNET_COLOR_VALUES, or
// names beyond DOTNET_COLOR_BYTES, are dropped and `truncated` says so.
#define DOTNET_COLOR_VALUES 65536
#define DOTNET_COLOR_BYTES MB(1)
#define DOTNET_COLOR_ROOT 0xFFFFu   // the parent of a top-level namespace
// dotnet_colors_build's scratch: a u32 per DotnetTypes name.
#define DOTNET_COLOR_SCRATCH ((u64)DOTNET_MAX_NAMES * sizeof(u32))

struct DotnetColors {
    char* chars;              // name parts and names, back to back (a type name once)
    u32   chars_used;
    // Namespaces, in DotnetNamespaces order (the same indices).
    u32*  ns_start;
    u16*  ns_len;
    u16*  ns_parent;          // DOTNET_COLOR_ROOT for a top-level namespace
    u32*  ns_slots;           // hash table by (parent, part): index + 1
    u32   ns_count;
    // Types ("List" for List`1).
    u32*  type_start;
    u8*   type_len;
    u8*   type_kind;          // SymbolKind: class, struct, interface or enum
    u16*  type_namespace;
    u32*  type_slots;         // hash table by name: index + 1 (names repeat across namespaces)
    u32   type_count;
    // Enum values.
    u32*  value_start;
    u8*   value_len;
    u32*  value_type;
    u32*  value_slots;        // hash table by (type, name): index + 1
    u32   value_count;
    b32   truncated;          // a value or name did not fit
};

u64  dotnet_colors_memory_required(void);
b32  dotnet_colors_init(DotnetColors* c, Arena* arena);
// Replaces what `c` holds with the namespaces of `ns` and the types of
// `types`. `scratch` is DOTNET_COLOR_SCRATCH bytes.
void dotnet_colors_build(DotnetColors* c, const DotnetNamespaces* ns, const DotnetTypes* types, u32* scratch);
// The namespace `part` ("IO") under `parent` (DOTNET_COLOR_ROOT, or a
// namespace), or INVALID_INDEX.
u32  dotnet_colors_namespace(const DotnetColors* c, u32 parent, String part);
// The full namespace `name` ("System.IO"), or INVALID_INDEX.
u32  dotnet_colors_namespace_named(const DotnetColors* c, String name);
// The type `name` of a namespace whose bit is set in `visible` (a bit per
// namespace; the first such type when several are), or INVALID_INDEX.
u32  dotnet_colors_type(const DotnetColors* c, String name, const u64* visible);
// The type `name` of namespace `ns`, or INVALID_INDEX.
u32  dotnet_colors_type_in(const DotnetColors* c, u32 ns, String name);
// Whether enum `type` has the value `name`.
b32  dotnet_colors_value(const DotnetColors* c, u32 type, String name);

// Adds the namespaces of the public and forwarded types of the assembly in
// `image` (the bytes of a .dll), and with `types` its public types and
// their members. Returns 0 when it is not a .NET assembly this can read.
b32  dotnet_read_assembly(String image, DotnetNamespaces* out, DotnetTypes* types);

// The same in pieces, so only the metadata of a large file is read: the
// CLI header's offset from the file's first bytes (`head`: its headers,
// DOTNET_HEAD_BYTES or all of a smaller file), the metadata's offset and
// size from the CLI header's DOTNET_CLI_BYTES, then the metadata itself.
// Offsets are checked against `file_size`.
#define DOTNET_HEAD_BYTES KB(4)
#define DOTNET_CLI_BYTES 72
b32  dotnet_assembly_cli(String head, u64 file_size, u32* offset);
b32  dotnet_assembly_metadata(String head, String cli, u64 file_size, u32* offset, u32* size);
b32  dotnet_read_metadata(String metadata, DotnetNamespaces* out, DotnetTypes* types);

// Go To Definition on an assembly type: its public surface as C# source,
// the way Visual Studio shows metadata ("List [from metadata]"): which
// assembly it is, the usings its signatures need, then the type in its
// namespace with its public and protected fields, constructors,
// properties, events, methods, operators and nested types, as
// declarations without bodies. Signatures are decoded from the #Blob heap
// (generic parameters, constraints, ref/out/in/params/this, constants and
// default values); custom attributes other than those are not shown.
//
// The type is TypeDef `row` while that is still the public type `ns`.`name`
// ("List" for List`1), else the first public type of that name (the
// assembly was rebuilt since it was read). Every input is hostile: a
// damaged signature shows as far as it reads, every read is bounds checked.
// Full is not fatal: members that do not fit in `capacity` bytes are left
// out, the text says how many, and `truncated` is set.
#define DOTNET_SOURCE_BYTES KB(512)

struct DotnetSource {
    char* text;        // the caller's, `capacity` bytes
    u32   capacity;
    u32   length;
    u32   line;        // 1-based line of `member`'s declaration (the first of
    u32   column;      // that name), else the type's; byte column of the name
    b32   truncated;
};

// `scratch` lends `out->capacity` bytes (and a little more) while writing.
b32  dotnet_type_source(String metadata, String assembly_path, u32 row, String ns, String name, String member,
                        Arena* scratch, DotnetSource* out);

// What the solution's C# projects compile against, one line each (no
// duplicates), in solution order:
//   F <target framework>     "net10.0", "net48", "netstandard2.0"
//   R <shared framework>     "Microsoft.AspNetCore.App"
//   P <package id> <version> the version may be missing ("*", a range ...)
//   A <assembly file>        absolute
// Returns the length written into `out` (zero terminated); lines that do not
// fit are left out and *truncated is set.
u32  dotnet_solution_spec(const Solution* sol, Arena* scratch, char* out, u32 capacity, b32* truncated);

// Where the files are: the .NET SDK (its packs folder), the NuGet global
// packages folder and the .NET Framework reference assemblies
// (...\Reference Assemblies\Microsoft\Framework\.NETFramework).
struct DotnetRoots {
    String sdk;
    String packages;
    String framework;
};

// The roots the .NET tools use: DOTNET_ROOT, else %ProgramFiles%\dotnet
// (/usr/share/dotnet or /usr/lib/dotnet elsewhere); NUGET_PACKAGES, else
// %USERPROFILE%\.nuget\packages ($HOME/.nuget/packages); and
// %ProgramFiles(x86)%\Reference Assemblies\Microsoft\Framework\.NETFramework.
// Copied into `arena`; a root that cannot be known is "".
void dotnet_default_roots(Arena* arena, Arena* scratch, DotnetRoots* out);

struct DotnetAssemblies {
    String* paths;     // absolute, copied into the arena given to dotnet_resolve
    u32     count;
    u32     capacity;
    u64     hash;      // of the paths, in order, and of the size and write time of the
                       // files the spec names itself ("A"): a rebuilt reference hashes anew
    b32     truncated;
};

// The assembly files a spec names, found under `roots` (folders that do not
// exist add nothing). A spec's "S <folder>", "N <folder>" and "X <folder>"
// lines replace the SDK, packages and framework roots. Reads directory
// listings and the packages' .nuspec files (their first 64 KB).
// Packages beyond 512 are left out and `truncated` says so.
// `scratch` lends about 192 KB while it runs.
void dotnet_resolve(Arena* arena, Arena* scratch, String spec, const DotnetRoots* roots, DotnetAssemblies* out);

// Orders NuGet versions ("10.0.2" > "9.0.11" > "9.0.11-rc.1"). Numeric parts
// compare as numbers, a missing part is 0, and a pre-release sorts before
// its release.
s32  dotnet_version_compare(String a, String b);
