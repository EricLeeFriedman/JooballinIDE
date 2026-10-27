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
//   * completion_step scans the index for symbols in budgeted slices, so a
//     solution with millions of symbols never blocks a frame; items improve
//     while it runs and while the index grows.
//
// Items copy what they show, so they stay valid when the index changes.
// Declaration text (a symbol's declaration line, a function's parameters)
// comes from the file the index names, read through a caller callback (an
// open document's unsaved text, or the file on disk). Nothing allocates.
#pragma once

#include "search.h"

#define COMPLETION_MAX_ITEMS 256
#define COMPLETION_NAME_CAP 128    // longer names are not offered
#define COMPLETION_DETAIL_CAP 64
#define COMPLETION_MAX_DECLS 1024  // document declarations in scope at the caret
#define COMPLETION_MAX_SCOPES 16   // a type and its bases
#define COMPLETION_MAX_BASES 8
#define COMPLETION_SIGNATURE_CAP 512
#define COMPLETION_MAX_OVERLOADS 16
#define COMPLETION_MAX_CLASSES 256   // class bodies of the document before the caret
#define COMPLETION_MAX_MEMBERS 2048  // ... and their members
#define COMPLETION_DECL_MEMBER 0x80000000u // CompletionItem::decl names CompletionContext::members[decl & ~this]

// What an item is. Index symbols use their SymbolKind.
enum CompletionKind {
    COMPLETION_KIND_LOCAL = SYMBOL_KIND_COUNT,
    COMPLETION_KIND_PARAMETER,
    COMPLETION_KIND_KEYWORD,
    COMPLETION_KIND_WORD,       // another identifier of the document
    COMPLETION_KIND_COUNT,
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
    u32 init_start, init_len;   // the initializer (auto/var) or the range of a range-based for
    u32 decl_start;             // the start of the declaration (its first token)
    u32 line;
    u16 depth;                  // brace depth of the scope that declares it
    u8  kind;                   // COMPLETION_KIND_LOCAL / _PARAMETER, SYMBOL_VARIABLE or SYMBOL_FUNCTION (members)
    u8  range_for;              // `for (Type x : range)`: x is an element of init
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
};

// Text of an indexed file (UTF-8), or an empty string. The text must stay
// valid until the next call.
typedef String (*CompletionTextFn)(void* user, u32 file);

// The document completion works in.
struct CompletionSource {
    const char*      text;
    u32              length;
    u32              caret;
    SourceLanguage   language;   // SOURCE_NONE offers the document's words only
    u32              file;       // the document's index file, or INVALID_INDEX
    CompletionTextFn file_text;  // may be null
    void*            user;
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
    u32  symbols[COMPLETION_MAX_OVERLOADS];
    u32  call_paren;             // the call's '(' in the document
    u32  argument;
};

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
// the function it calls. Returns 0 when there is none or it is unknown.
b32  completion_signature(SearchIndex* index, const CompletionSource* source, CompletionContext* scratch,
                          CompletionSignature* out);
// Shows another overload (wrapping) and finds its current parameter again.
void completion_signature_select(SearchIndex* index, const CompletionSource* source, CompletionSignature* sig,
                                 s32 delta);

// Ranks a candidate for a typed prefix: -1 when it does not match. Exact
// and prefix matches (case-sensitive first) rank above matches at word
// starts ("ad" in "gpu_active_document"), initials ("gad") and substrings.
s32  completion_match(const char* prefix, const char* lower, u32 prefix_len, const char* name, u32 name_len);
const char* completion_kind_name(u32 kind);
