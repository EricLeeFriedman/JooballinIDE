// completion.h - IntelliSense-style code completion and parameter info.
//
// Like the symbol scanner (symbols.h) this is lexical, not a compiler: it
// reads the document around the caret and the solution's symbol index
// (search.h) and makes good guesses quickly.
//
//   * completion_analyze reads the document from its start to the caret
//     once: whether the caret is in code (not a comment, string or #include
//     line), the identifier being typed, a member access before it ('.',
//     '->', '::'), the class whose member function (inline in its body or
//     defined out of line as `Type::name`) holds the caret, and the locals,
//     parameters and members of the document that are in scope there, with
//     the names of their types.
//   * completion_begin turns that into ranked items. After a member access
//     the expression before it is resolved to a type (a local's or member's
//     declared type, a function's return type, `this`, a type or namespace
//     name, through chains like `a.b->c().`) and the items are the members
//     of that type and of its base classes. Otherwise the items are locals
//     and parameters first, then the members of the enclosing class and its
//     bases, then symbols of the document's own file, keywords, other words
//     of the document and every other symbol in scope. Within that order
//     prefix matches rank above word-start and substring matches.
//   * In a C# using directive (`using System.Col`, `global using`, `using
//     static`, `using Alias = `) the items are namespaces, as in Visual
//     Studio: the next part of every namespace under the one typed so far,
//     from the solution's reference assemblies (dotnet.h) and from the
//     namespaces its C# files declare.
//   * In C# the public types of the reference assemblies complete in the
//     namespaces the document imports, `Ns.` lists a namespace's namespaces
//     and types, and `Type.` and `value.` (a value whose declared type is
//     an assembly type) list the type's public members and its bases'.
//     An assembly member's type comes from its signature, so chains go on
//     through it (`client.Messages.Create(p).`), and so do `await` (a
//     Task<T> gives a T), `foreach (var x in e)` (an element of e) and
//     `f(out var x)` (f's out parameter). Top-level statements are code.
//   * completion_step scans the index for symbols in budgeted slices; items
//     improve while it runs and while the index grows.
//   * The completion worker (at the end of this file) runs all of this on
//     its own thread for the editor, which only posts requests and reads
//     results.
//
// Items copy what they show, so they stay valid when the index changes.
// Declaration text (a symbol's declaration line, a function's parameters)
// comes from the document itself or from the file the index names, read
// from disk (CompletionFiles). Nothing allocates.
#pragma once

#include "code/search.h"
#include "base/platform.h"
#include "code/dotnet.h"

#define COMPLETION_MAX_ITEMS 256
#define COMPLETION_NAME_CAP 128    // longer names are not offered
#define COMPLETION_DETAIL_CAP 64
#define COMPLETION_MAX_DECLS 1024  // document declarations in scope at the caret
#define COMPLETION_MAX_SCOPES 16   // a type and its bases
#define COMPLETION_MAX_BASES 8
#define COMPLETION_SIGNATURE_CAP 512
#define COMPLETION_NOTE_CAP 128    // a longer note is cut short
#define COMPLETION_MAX_OVERLOADS 16
#define COMPLETION_MAX_CLASSES 256   // class bodies of the document before the caret
#define COMPLETION_MAX_MEMBERS 2048  // ... and their members
#define COMPLETION_MAX_IMPORTS 64   // C# namespaces imported by a document
#define COMPLETION_IMPORT_BYTES 4096
#define COMPLETION_DECL_MEMBER 0x80000000u // CompletionItem::decl names CompletionContext::members[decl & ~this]

// What an item is. Index symbols use their SymbolKind.
enum CompletionKind {
    COMPLETION_KIND_LOCAL = SYMBOL_KIND_COUNT,
    COMPLETION_KIND_PARAMETER,
    COMPLETION_KIND_KEYWORD,
    COMPLETION_KIND_WORD,       // another identifier of the document
    COMPLETION_KIND_COUNT,
};

enum CompletionDotnetMembers {
    COMPLETION_DOTNET_STATIC = 1,    // `Type.`
    COMPLETION_DOTNET_INSTANCE = 2,  // `value.` (both unqualified in a class)
};

enum CompletionAccess {
    COMPLETION_ACCESS_NONE = 0,
    COMPLETION_ACCESS_MEMBER,   // after '.' or '->'
    COMPLETION_ACCESS_SCOPE,    // after '::'
};

struct CompletionItem {
    char name[COMPLETION_NAME_CAP];
    char detail[COMPLETION_DETAIL_CAP]; // the parent type, a local's type, "keyword", ...
    u32  name_len;
    u32  detail_len;
    s32  score;
    s32  bonus;    // what the context adds to the match (the score for another prefix:
                   // completion_match(prefix, name) + bonus)
    u32  hash;
    u32  symbol;   // index symbol, or INVALID_INDEX
    u32  file;     // index file declaring it, or INVALID_INDEX (the document's own declarations)
    u32  line;     // 1-based declaration line, 0 when unknown
    u32  decl;     // a document declaration (CompletionContext::decls, or members with
                   // COMPLETION_DECL_MEMBER), or INVALID_INDEX
    u8   kind;     // SymbolKind or CompletionKind
};

// A declaration the analysis found in the document. Ranges are byte ranges
// of the document text.
struct CompletionDecl {
    u32 name_start, name_len;
    u32 type_start, type_len;   // the type's name (last identifier, no template arguments); 0 for auto/var
    u32 arg_start, arg_len;     // its first template argument's name, or 0
    u32 full_start, full_len;   // the type as written, qualified name, template arguments and
                                // declarators (`List<string>`, `int[]`, `Foo?`); 0 when unknown
    u32 init_start, init_len;   // the initializer (auto/var) or the range of a range-based for
    u32 decl_start;             // the start of the declaration (its first token)
    u32 line;
    u16 depth;                  // brace depth of the scope that declares it
    u8  kind;                   // COMPLETION_KIND_LOCAL / _PARAMETER, SYMBOL_VARIABLE or SYMBOL_FUNCTION (members)
    u8  range_for;              // `for (Type x : range)`: x is an element of init
    u8  out_param;              // C# `f(out var x)`: x is f's out parameter; init is `f`
};

// A class body the document declares before the caret, and its members.
struct CompletionClass {
    u32 name_start, name_len;
    u32 first, count;           // its members in CompletionContext::members
    u32 base_count;
    u32 base_start[COMPLETION_MAX_BASES];
    u32 base_len[COMPLETION_MAX_BASES];
};

#define COMPLETION_MAX_CHAIN 8
#define COMPLETION_RESOLVE_TOKENS 4096 // CompletionContext::resolve_tokens, 24 bytes each

// A postfix expression like `a.b->c()[i]::d`: its identifiers, in order.
struct CompletionChain {
    u32 count;
    u32 start[COMPLETION_MAX_CHAIN];
    u32 len[COMPLETION_MAX_CHAIN];
    u32 arg_start[COMPLETION_MAX_CHAIN]; // an explicit template argument (`Cast<T>(x)`), 0 length when none
    u32 arg_len[COMPLETION_MAX_CHAIN];
    u8  flags[COMPLETION_MAX_CHAIN];     // CompletionChainFlags
    u8  sep[COMPLETION_MAX_CHAIN];       // what follows: CompletionAccess (MEMBER for '.' and '->')
    u8  arrow[COMPLETION_MAX_CHAIN];     // the member access is '->'
    b32 constructed;                     // `new T(...)`: the value is a T
};

enum CompletionChainFlags {
    COMPLETION_CHAIN_CALL = 1,   // name(...)
    COMPLETION_CHAIN_INDEX = 2,  // name[...]
};

struct CompletionContext {
    u32 caret;
    u32 word_start;             // the identifier being typed is [word_start, caret)
    u32 access;                 // CompletionAccess before word_start
    u32 access_pos;             // where the '.', '->' or '::' starts
    CompletionChain access_chain; // the expression before it
    b32 in_code;               // not in a comment, string, character literal or directive
    b32 directive_name;         // typing a preprocessor directive's name after '#'
    b32 in_function;            // inside a function body
    u32 class_start, class_len; // the enclosing class (member function or class body); 0 when none
    u32 base_count;             // its bases, when its body is in the document
    u32 base_start[COMPLETION_MAX_BASES];
    u32 base_len[COMPLETION_MAX_BASES];
    u32 function_start, function_len;
    // The innermost call whose argument list holds the caret (parameter info).
    u32 call_name_start, call_name_len; // 0 when none
    u32 call_paren;             // its '('
    u32 call_argument;          // 0-based argument the caret is in
    CompletionChain call_chain; // the called expression, its name last
    b32 call_constructs;        // `new Type(` or `Type name(`: the call constructs a Type
    b32 in_directive;           // in the code of #if/#elif/#ifdef/#ifndef/#define/#undef
    u32 decl_count;
    b32 decls_truncated;
    CompletionDecl decls[COMPLETION_MAX_DECLS]; // in scope at the caret, in declaration order
    // Class bodies closed before the caret: their members complete before
    // (or without) the index, for `Type::method` bodies and `value.` alike.
    u32 class_count;
    CompletionClass classes[COMPLETION_MAX_CLASSES];
    u32 member_count;
    CompletionDecl members[COMPLETION_MAX_MEMBERS];
    // C# code: the reference assemblies' types complete in the namespaces
    // the document imports (its using directives, the namespaces it
    // declares and the SDK's implicit usings), names back to back; `using
    // static` types' static members complete too. Read after the analysis
    // when they are needed.
    u32  import_count;
    u32  import_start[COMPLETION_MAX_IMPORTS];
    u16  import_len[COMPLETION_MAX_IMPORTS];
    u8   import_static[COMPLETION_MAX_IMPORTS];
    u32  import_used;
    char import_chars[COMPLETION_IMPORT_BYTES];
    // Scratch for resolving types: the tokens of the expressions being
    // read, nested (an initializer names a local whose initializer is read
    // next), so deep resolutions use this, not the worker's small stack.
    // completion_analyze does not clear it. A resolution that would need
    // more stops and finds nothing.
    u64 resolve_tokens[COMPLETION_RESOLVE_TOKENS * 3];
};

#define COMPLETION_FILE_SLOTS 4
#define COMPLETION_FILE_BYTES (MB(1) + KB(64)) // larger files are not read

// Indexed files read for declarations (a header's member types, a class's
// bases), kept until the index changes. Owned by one thread.
struct CompletionFiles {
    Arena slot_arena[COMPLETION_FILE_SLOTS];
    u32   slot_file[COMPLETION_FILE_SLOTS];     // index file, or INVALID_INDEX
    u32   slot_version[COMPLETION_FILE_SLOTS];  // SearchIndex::version when read
    u64   slot_used[COMPLETION_FILE_SLOTS];
    u32   slot_pins[COMPLETION_FILE_SLOTS];     // texts still read while others are read
    String slot_text[COMPLETION_FILE_SLOTS];
    u64   clock;
    Arena scratch;                              // path conversion
};

u64  completion_files_memory_required(void);
b32  completion_files_init(CompletionFiles* files, Arena* arena);

// The document completion works in.
struct CompletionSource {
    const char*      text;
    u32              length;
    u32              caret;
    SourceLanguage   language;   // SOURCE_NONE offers the document's words only
    u32              file;       // the document's index file, or INVALID_INDEX
    CompletionFiles* files;      // other indexed files are read through it; may be null
    const DotnetNamespaces* namespaces; // the reference assemblies' namespaces (C#); may be null
    const DotnetTypes* types;    // ... and their types and members (C#); may be null
};

struct CompletionSession {
    SearchIndex*     index;      // null without a solution
    CompletionSource source;     // text pointers are only used during completion_begin
    CompletionContext context;

    // The query.
    char prefix[COMPLETION_NAME_CAP];
    char lower[COMPLETION_NAME_CAP];
    u32  prefix_len;
    u32  prefix_mask;
    u32  access;
    b32  resolved;               // a member access whose type was found
    b32  own_class;              // ... the class whose body holds the caret (`this->`)
    b32  active;                 // there is something to complete here
    // A C# using directive: the items are the namespaces under `qualifier`
    // ("System.Collections" in `using System.Collections.Ge`, "" at the top).
    b32  using_namespace;
    b32  using_keywords;         // `static` can still come (right after `using`)
    char qualifier[COMPLETION_NAME_CAP];
    u32  qualifier_len;
    b32  namespace_access;       // `System.Collections.`: the qualifier's namespaces and types
    u32  dotnet_members;         // which members of the scopes that are assembly types:
                                 // CompletionDotnetMembers
    // Types whose members are listed (member access) or ranked first (the
    // enclosing class): [0] is the type itself, then its bases.
    u32  scope_count;
    char scope[COMPLETION_MAX_SCOPES][COMPLETION_NAME_CAP];
    u32  scope_len[COMPLETION_MAX_SCOPES];
    u32  scope_hash[COMPLETION_MAX_SCOPES];
    u32  scope_symbol[COMPLETION_MAX_SCOPES]; // their type symbols, or INVALID_INDEX

    // The index scan.
    u32  scan_next;
    u32  scan_version;           // SearchIndex::version when the scan began
    b32  scan_done;

    // Results, best first through `order`.
    u32  count;
    CompletionItem items[COMPLETION_MAX_ITEMS];
    u32  order[COMPLETION_MAX_ITEMS];
    u32  worst;                  // the item a better one replaces when full
    b32  sorted;
    u32  version;                // changes whenever the items do
};

// Parameter info: the declaration of the function called around the caret.
struct CompletionSignature {
    char text[COMPLETION_SIGNATURE_CAP];
    u32  length;
    u32  param_start, param_end; // the current parameter in `text` (equal when unknown)
    u32  overload;               // which of `overloads` is shown
    u32  overloads;
    u32  symbols[COMPLETION_MAX_OVERLOADS]; // index symbols, or where the names are in the document
    b32  document;               // declared only in the document: `symbols` are its offsets
    u32  call_paren;             // the call's '(' in the document
    u32  argument;
    u32  index_version;          // SearchIndex::version the symbols were found under
    // C#: a method of an assembly type, whose declarations are in the
    // assembly rather than in the solution: the type (+ 1; 0 when none) and
    // the method's name (the type's name for its constructors).
    u32  dotnet_type;
    u32  dotnet_name_len;
    char dotnet_name[COMPLETION_NAME_CAP];
    // The overloads read from the assembly (completion_signature_metadata):
    // `symbols` are line numbers in `metadata_lines`, the caller's
    // COMPLETION_METADATA_LINES bytes.
    b32  metadata;
    const char* metadata_lines;
};

// One line of COMPLETION_SIGNATURE_CAP bytes for each overload.
#define COMPLETION_METADATA_LINES (COMPLETION_MAX_OVERLOADS * COMPLETION_SIGNATURE_CAP)

void completion_analyze(String text, u32 caret, SourceLanguage language, CompletionContext* out);

// Starts completing at source->caret (the session is large: keep it out of
// stack frames). Items that need no index scan are there at once. Returns 1
// when the caret is somewhere completion applies.
b32  completion_begin(CompletionSession* s, SearchIndex* index, const CompletionSource* source);
// Like completion_begin after typing (or deleting) within the word being
// completed: keeps the analysis of the text before the word and filters
// again. Falls back to completion_begin when the caret left the word.
b32  completion_refine(CompletionSession* s, SearchIndex* index, const CompletionSource* source);
// Scans up to `budget` more index symbols. Returns 1 when every published
// symbol was scanned and the index is complete.
b32  completion_step(CompletionSession* s, u32 budget);
// The i-th best item (i < s->count).
const CompletionItem* completion_item(CompletionSession* s, u32 i);

// One line of declaration text for an item, whitespace collapsed (a local's
// declaration from the document, a symbol's from its file). Returns its
// length; 0 when unknown.
u32  completion_declaration(CompletionSession* s, const CompletionItem* item, const CompletionSource* source,
                            char* out, u32 capacity);

// Finds the call whose arguments hold the caret and the declarations of
// the function it calls: from the index, else (a function the index does
// not know yet, or no index) the document's own declarations of it. The
// text is the declaration as written, return type included, without
// access modifiers. Returns 0 when there is none or it is unknown.
// A macro that stands for a function (`#define CreateFile CreateFileW`, as
// the Windows headers name their A and W versions, and aliases of such
// macros) shows that function's declarations, as Visual Studio does.
// In C#, a call of an assembly type's method (`Console.WriteLine(`,
// `client.Messages.Create(`, `new HttpClient(`) is answered only in part:
// it returns 0 with `dotnet_type` and `dotnet_name` set, and
// completion_signature_metadata finishes it from the type's source.
b32  completion_signature(SearchIndex* index, const CompletionSource* source, CompletionContext* scratch,
                          CompletionSignature* out);
// Finishes a signature `dotnet_type` names from that type's source as
// dotnet_type_source writes it: every declaration of the method (its
// constructors) among the type's members, as Visual Studio shows them
// (`void WriteLine(string? value)`: no modifiers or constraints). They are
// copied into `lines` (COMPLETION_METADATA_LINES bytes), which must stay
// while the signature is shown. Returns 0 when the source has none.
b32  completion_signature_metadata(CompletionSignature* sig, String type_source, char* lines);
// Shows `count` overloads that completion_signature_metadata put in `lines`
// before, for another call of the same method.
b32  completion_signature_lines(CompletionSignature* sig, const char* lines, u32 count);
// Shows another overload (wrapping) and finds its current parameter again.
void completion_signature_select(SearchIndex* index, const CompletionSource* source, CompletionSignature* sig,
                                 s32 delta);

// ---------------------------------------------------------------------------
// Use Explicit Type: with the caret on the `var` of a C# local
// (`var x = ...;`, `for (var i = 0; ...)`, `using (var s = ...)`,
// `foreach (var x in e)`, `f(out var x)`), the type it stands for, so that
// it can be written instead, as Visual Studio's quick action does.
//
// Lexical like the rest: only a type known for certain is offered. The
// initializer is one literal (`5` int, `5L` long, `2.0` double, `"s"`
// string, ...), `new T(...)` or `new T[n]`, a cast `(T)x`, `x as T`,
// `x is T` (bool), typeof/nameof/sizeof/default(T), or one chain of names,
// member accesses and calls (`a.b.C(x)`) whose last link's declared type
// is spelled in full: a local, parameter or member of the document or a
// declaration the index finds, as completion resolves it. `await e`
// unwraps e's Task<T> or ValueTask<T>; a foreach variable is the element
// of an array, a string (char) or a known collection (List<T>,
// IEnumerable<T>, Dictionary<K, V> as KeyValuePair<K, V>, ...); an out
// variable has the type of a reference assembly method's out parameter.
// Anything else (operators, lambdas, `?.`, generic methods' T, out
// parameters of the solution's own methods) is not known.

struct CompletionExplicitType {
    u32  var_start;   // the `var` keyword the caret is on
    u32  var_len;     // 3; 0 when the caret is not on the var of a C# local
    u32  len;         // the type that replaces it, 0 when it is not known
    char text[COMPLETION_NAME_CAP];
};

// Returns 1 when the caret is on such a var and its type is known.
// `scratch` holds the analysis.
b32  completion_explicit_type(SearchIndex* index, const CompletionSource* source, CompletionContext* scratch,
                              CompletionExplicitType* out);

// ---------------------------------------------------------------------------
// Go To Definition (F12): where the identifier at the caret is declared.
//
// The code around the caret is read as completion reads it, so the name is
// looked up where it means something: a local or parameter in scope, a
// member of the type a member access resolves to (`a.b->c`, `Type::name`,
// `this.`), a member of the class whose member function holds the caret
// (and of its bases), else any declaration of that name. The document's
// own declarations come from scanning its text as it is now; other files'
// from the index. Among several, the best is, in order: a member of the
// resolved type or the enclosing class (the type first, then its bases), a
// declaration outside any class, the strongest kind (a type, a function,
// a macro, an enumerator, a variable), a function where the name is
// called, a C or C++ function's definition before its declaration (a
// member function defined out of line as `Class::name`, in the document,
// the declaring file or that file's counterpart, or a function in a source
// file rather than a header), the document's own file, then solution
// order. Standing on the first already (its name under the caret), the
// next of the same kind is chosen, so going again toggles between a
// function's declaration and its definition, as in Visual Studio.
//
// In C# the reference assemblies' types and members count too (dotnet.h):
// `Ns.Type`, a type the document imports, a `using static` type's
// members, members of an assembly type a value or `Type.` resolves to
// (through assembly members' types, imported or not: the type of
// `client.Messages` need not be in a namespace the document uses), and
// the assembly bases of the enclosing class. A solution declaration that
// is a member of the resolved scope, or outside any class, is preferred to
// them; the assemblies to a member of an unrelated class.

enum CompletionDefinitionKind {
    COMPLETION_DEFINITION_NONE = 0,
    COMPLETION_DEFINITION_DOCUMENT,   // in the document itself, at `offset`
    COMPLETION_DEFINITION_FILE,       // in index file `file`, on `line`
    COMPLETION_DEFINITION_METADATA,   // in reference assembly type `dotnet_type`
};

#define COMPLETION_MAX_DEFINITIONS 64          // declarations of one name ranked
#define COMPLETION_DEFINITION_SYMBOLS 16384    // the document's declarations scanned
#define COMPLETION_TITLE_CAP 512               // an assembly type's full name
#define COMPLETION_DEFINITION_TEXT MB(1)       // a definition's text handed to the UI at most

struct CompletionDefinition {
    u32  kind;              // CompletionDefinitionKind
    u32  offset;            // DOCUMENT: the byte offset of the declared name
    u32  file;              // FILE: the index file
    u32  line;              // FILE, METADATA: 1-based line of the declaration
    u32  column;            // FILE, METADATA: the name's byte column on it (FILE:
                            // as the file read from disk, 0 when unknown)
    u32  symbol;            // FILE: the index symbol
    u32  dotnet_type;       // METADATA: the DotnetTypes type
    b32  dotnet_member;     // METADATA: `name` is a member of it (else the type itself)
    u32  name_len;          // the identifier at the caret
    char name[COMPLETION_NAME_CAP];
    // METADATA, filled by the completion worker: the type's full name
    // ("System.Collections.Generic.List") and its namespace's length in it.
    u32  full_len;
    u32  namespace_len;
    char full_name[COMPLETION_TITLE_CAP];
    // Filled by the completion worker, valid until the next request: for
    // METADATA the type's source (dotnet_type_source); for FILE the file's
    // UTF-8 text as the worker read it (no BOM; null when it could not be
    // read, is larger than COMPLETION_DEFINITION_TEXT, or is not UTF-8
    // text), so it opens without reading the disk again.
    const char* text;
    u32  text_len;
    b32  truncated;         // members were left out of the text
};

// Finds the definition of the identifier at source->caret (or just before
// it). `symbols` lends COMPLETION_DEFINITION_SYMBOLS entries for the
// document's declarations (may be null: the index's are used). `s` is
// worked in like completion_begin. Returns 0 (kind NONE) when there is none.
b32  completion_definition(CompletionSession* s, SearchIndex* index, const CompletionSource* source,
                           ScannedSymbol* symbols, CompletionDefinition* out);

// Ranks a candidate for a typed prefix: -1 when it does not match. Exact
// and prefix matches (case-sensitive first) rank above matches at word
// starts ("ad" in "app_active_document"), initials ("aad") and substrings.
s32  completion_match(const char* prefix, const char* lower, u32 prefix_len, const char* name, u32 name_len);
const char* completion_kind_name(u32 kind);

// ---------------------------------------------------------------------------
// The completion worker: completion off the UI thread.
//
// The UI posts requests (a snapshot of the document and what it wants) and
// takes results; neither ever waits for the other. Text requests and
// results pass through triple buffers: the writer fills a buffer it owns
// and swaps it in as the newest, the reader swaps the newest out, so a
// newer request replaces one not yet taken and the newest result is always
// the one read. A request taken replaces the work in flight. Describing an
// item and choosing an overload are small requests of their own. The
// worker reads the index a slice at a time between search_read_begin and
// search_read_end, and reads the files it needs from disk itself.
//
// The .NET namespaces are the worker's too: the UI hands it what the
// solution's C# projects reference (dotnet_solution_spec) and, once a C#
// document asks for completion, the worker finds those assemblies and
// reads them one at a time between requests; a using directive's list
// improves as they come in. A new spec replaces the old one (the
// assemblies are read again only when the files it names changed).
//
// Go To Definition is a text request too. Its answer waits while the
// answer may still change: until the solution's index is complete and, in
// C#, the assemblies are read, unless it is found before; `definition_notify`
// says when it is published. A metadata answer's text is the worker's: it
// stays until the next request is posted.
//
// C# highlighting needs the assemblies' types too: the worker publishes
// what it read as DotnetColors (dotnet.h) through a triple buffer of its
// own, built whole from its namespaces and types once a spec's assemblies
// are all read (and only when they changed), and calls `notify` so the
// editor takes them and colors again. A C# document shown
// (completion_worker_want_dotnet) has the assemblies read as one asking
// for completion does.

enum CompletionRequestFlags {
    COMPLETION_REQUEST_LIST = 1,       // complete at the caret
    COMPLETION_REQUEST_SIGNATURE = 2,  // parameter info at the caret
    COMPLETION_REQUEST_INDEX = 4,      // the solution's index may be read
    COMPLETION_REQUEST_DEFINITION = 8, // Go To Definition at the caret
    COMPLETION_REQUEST_EXPLICIT_TYPE = 16, // Use Explicit Type at the caret
};

#define COMPLETION_BUFFERS 3

// A document snapshot and what to do with it.
struct CompletionRequest {
    u32   seq;
    u32   flags;          // CompletionRequestFlags
    u32   caret;
    u32   length;
    u32   language;       // SourceLanguage
    u32   file;           // the document's index file, or INVALID_INDEX
    u32   refine_base;    // only the word at the caret changed since request
                          // `refine_base` (0: unknown): filter that analysis again
    char* text;           // CompletionWorker::text_capacity bytes
};

// What the worker knows, newest first. Read only by the UI.
struct CompletionResult {
    u32  seq;             // the newest request taken
    u32  list_seq;        // the text request the list answers (0: no list)
    b32  searching;       // the list may still improve (the index is being scanned)
    b32  active;          // completion applies at that caret
    b32  resolved;        // a member access whose type was found
    u32  access;          // CompletionAccess
    u32  word_start;
    u32  caret;
    u32  prefix_len;
    char prefix[COMPLETION_NAME_CAP];
    u32  count;
    CompletionItem items[COMPLETION_MAX_ITEMS]; // best first
    u32  signature_seq;   // the text request the parameter info answers (0: none)
    CompletionSignature signature;
    u32  described;       // the describe request answered (0: none)
    u32  description_len;
    char description[COMPLETION_SIGNATURE_CAP];
    // What a using directive's list leaves out because something did not
    // fit ("Some namespaces are missing: ..."); 0 when nothing.
    u32  note_len;
    char note[COMPLETION_NOTE_CAP];
    u32  definition_seq;  // the text request Go To Definition answers (0: none yet)
    CompletionDefinition definition;
    u32  explicit_seq;    // the text request Use Explicit Type answers (0: none)
    CompletionExplicitType explicit_type;
};

struct CompletionWorker {
    SearchIndex*      index;          // may be null
    u32               text_capacity;
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      shutdown;

    // Text requests: the UI writes requests[request_back], the worker reads
    // requests[request_front]; request_middle is the newest (+ 4 when not yet taken).
    CompletionRequest requests[COMPLETION_BUFFERS];
    volatile u32      request_middle;
    u32               request_back;
    u32               request_front;
    // Small requests, under side_lock.
    volatile u32      side_lock;
    volatile u32      describe_seq;   // 0: none
    CompletionItem    describe_item;
    volatile u32      overload_seq;
    u32               overload;
    u32               next_seq;       // the UI's numbering
    volatile u32      posted;         // newest request posted
    volatile u32      answered;       // newest request answered in full (tests)

    // Results, the same way.
    CompletionResult* results;        // COMPLETION_BUFFERS
    volatile u32      result_middle;
    u32               result_back;
    u32               result_front;

    // The .NET references, under side_lock: the newest spec posted.
    char*             spec_posted;    // DOTNET_SPEC_CAPACITY
    u32               spec_posted_len;
    b32               spec_posted_truncated;
    volatile u32      spec_seq;       // 0: none posted

    // The .NET namespaces (the worker's own).
    char*             spec;           // the spec being loaded, DOTNET_SPEC_CAPACITY
    u32               spec_len;
    b32               spec_truncated; // lines of it did not fit
    u32               spec_taken;     // spec_seq of `spec`
    volatile u32      spec_done;      // spec_seq whose assemblies were all read
    volatile u32      spec_published; // ... and whose list was published after that (tests)
    volatile u32      dotnet_wanted;  // a C# document asked for completion
    DotnetRoots       dotnet_roots;   // in dotnet_paths, before paths_base
    b32               dotnet_rooted;  // dotnet_roots were found
    ArenaMark         paths_base;
    DotnetNamespaces  namespaces;
    DotnetTypes       types;
    DotnetAssemblies  assemblies;     // in dotnet_paths
    u32               assembly_next;  // the next one to read
    u32               assemblies_read;     // .NET assemblies among those read
    u32               assemblies_skipped;  // unreadable, not .NET, or too large
    u32               assemblies_too_large; // ... of those, metadata over DOTNET_METADATA_BYTES
    // Go To Definition: the document's declarations, an assembly type's
    // source and the scratch it is written with.
    ScannedSymbol*    definition_symbols; // COMPLETION_DEFINITION_SYMBOLS
    char*             definition_text;    // COMPLETION_DEFINITION_TEXT
    Arena             definition_scratch;
    // Parameter info's overloads read from an assembly (COMPLETION_METADATA_LINES):
    // `signature_cached` of method `signature_name` of type `signature_type` (+ 1).
    char*             signature_lines;
    u32               signature_cached;
    u32               signature_type;
    u32               signature_name_len;
    char              signature_name[COMPLETION_NAME_CAP];
    u32               definition_waiting; // the request whose answer waits (0: none)
    u64               definition_ticks;   // when it was last looked for
    Arena             dotnet_paths;   // the assemblies' paths
    Arena             dotnet_scratch; // directory listings, path conversion
    Arena             dotnet_file;    // the assembly being read

    // What C# highlighting colors: the worker builds colors[colors_back],
    // the UI reads colors[colors_front]; colors_middle is the newest (+ 4
    // when not yet taken).
    DotnetColors      colors[COMPLETION_BUFFERS];
    volatile u32      colors_middle;
    u32               colors_back;
    u32               colors_front;
    u32*              colors_scratch; // DOTNET_COLOR_SCRATCH
    b32               colors_stale;   // the namespaces or types changed since the last colors
    b32               colors_truncated; // the newest colors left values out
    volatile u32      colors_published; // colors published (tests)
    void            (*notify)(void* user); // new colors; may be null
    void            (*definition_notify)(void* user); // a definition answer; may be null
    void*             notify_user;
    b32               definition_answered; // the next publish carries a definition answer

    // The worker's own state.
    CompletionSession   session;
    CompletionContext   scratch;
    CompletionFiles     files;
    CompletionResult*   current;      // what it publishes next
    u32                 analyzed;     // the text request the session analyzed
    u32                 seen;         // the newest request handled
    b32                 scanning;
    b32                 reading;      // inside search_read_begin
    u64                 published_ticks;
};

u64  completion_worker_memory_required(u32 text_capacity);
// Carves every buffer from `arena` and starts the thread. `index` may be
// null. On the worker's thread, `notify` (may be null) is called when it
// published new colors, and `definition_notify` (may be null) when it
// published the answer to a Go To Definition request (once the result
// holding it can be taken), so the UI need not poll for it.
b32  completion_worker_init(CompletionWorker* w, Arena* arena, SearchIndex* index, u32 text_capacity,
                            void (*notify)(void* user), void (*definition_notify)(void* user), void* user);
// Stops and joins the thread (tests and tools; the IDE leaves it to the OS).
void completion_worker_shutdown(CompletionWorker* w);
// The request to fill; completion_worker_post sends it and returns its number.
CompletionRequest* completion_worker_request(CompletionWorker* w);
u32  completion_worker_post(CompletionWorker* w);
// Describe `item` of the newest list / show overload `overload`. Return the request number.
u32  completion_worker_describe(CompletionWorker* w, const CompletionItem* item);
u32  completion_worker_overload(CompletionWorker* w, u32 overload);
// What the solution's C# projects compile against (dotnet_solution_spec;
// "" for none), replacing what was posted before. A spec's S, N and X lines
// put the .NET SDK, the NuGet packages and the .NET Framework reference
// assemblies somewhere else than dotnet_default_roots finds them (tests).
// `truncated`: the spec left references out (they did not fit); a using
// directive's list then says its namespaces are incomplete.
void completion_worker_references(CompletionWorker* w, String spec, b32 truncated);
// The newest result when it changed since the last call (else null). It
// stays valid until the next call that returns another one.
const CompletionResult* completion_worker_take(CompletionWorker* w);
// A C# document is shown: read the .NET assemblies (once; cheap to repeat).
void completion_worker_want_dotnet(CompletionWorker* w);
// The newest colors when they changed since the last call (else null),
// the same way as completion_worker_take.
const DotnetColors* completion_worker_colors(CompletionWorker* w);
// Whether requests posted are not yet answered in full.
b32  completion_worker_busy(CompletionWorker* w);
// Blocks until everything posted is answered and the assemblies wanted are
// read (tests and tools only).
void completion_worker_wait(CompletionWorker* w);
