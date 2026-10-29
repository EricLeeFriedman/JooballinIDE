// symbol_colors.h - colors identifiers the solution declares.
//
// Lexical highlighting (syntax.h) cannot tell a user type from a variable.
// The search index knows every declared type, function, macro and
// enumerator, and its index threads keep a table of those names as they
// publish symbols (search_declared_name), so the editor colors every
// identifier the solution declares. Nothing is built on the UI thread; a
// change of SearchIndex::names_version tells it to color again.
//
// C# documents also color the types of the reference assemblies, and the
// values of their enums, the way Visual Studio does: `Console`, `List`,
// `AnthropicClient`, `ConsoleColor.Red`. The completion worker reads the
// assemblies and hands the editor a finished DotnetColors (dotnet.h); this
// only looks names up in it. A type colors where the document can see it,
// as C# name lookup would find it (lexically, not with a compiler):
//   * unqualified, when its namespace is imported: by a using directive
//     (`using X;`, `global using X;`, not `using static` or an alias), by
//     the SDK's implicit usings, or by a namespace the document declares
//     (and its parents);
//   * qualified by its namespace (`System.Text.StringBuilder`, `global::`);
//   * at `new T(` and in an attribute (`[Obsolete]` is ObsoleteAttribute),
//     where the lexer colored it as a call.
// After a '.' only what follows a namespace or an enum type colors, so a
// member named like a type (`x.Console`) stays as it is. A local or member
// named exactly like a visible type colors as the type. Nested types and
// generic type parameters are not known.
#pragma once

#include "code/search.h"
#include "code/dotnet.h"

// Recolors identifiers of UTF-8 `text` that are still SYNTAX_TEXT in `kinds`
// and name an indexed type, function, macro or enumerator.
void symbol_colors_apply(SearchIndex* index, const char* text, u32 length, u8* kinds);

// Recolors identifiers of a C# document (UTF-8 `text`, classified into
// `kinds`) that are still SYNTAX_TEXT, or a call where a type is (see
// above), and name a type or enum value of `colors`.
void symbol_colors_apply_dotnet(const DotnetColors* colors, const char* text, u32 length, u8* kinds);
