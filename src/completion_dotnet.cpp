// completion_dotnet.cpp - The reference assemblies' types and members in C# completion (dotnet.h).
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// The reference assemblies' types and members (C#).

static void cpl_add_import(CompletionSession* s, const char* name, u32 len, b32 is_static) {
    if (!len || s->import_count >= COMPLETION_MAX_IMPORTS || len > COMPLETION_IMPORT_BYTES - s->import_used) return;
    for (u32 i = 0; i < s->import_count; ++i) {
        if (s->import_len[i] == len && s->import_static[i] == (u8)is_static &&
            memcmp(s->import_chars + s->import_start[i], name, len) == 0) {
            return;
        }
    }
    u32 i = s->import_count++;
    memcpy(s->import_chars + s->import_used, name, len);
    s->import_start[i] = s->import_used;
    s->import_len[i] = (u16)len;
    s->import_static[i] = (u8)is_static;
    s->import_used += len;
}

static String cpl_import(const CompletionSession* s, u32 i) {
    return str_make(s->import_chars + s->import_start[i], s->import_len[i]);
}

// The namespaces the document imports before the caret: its using
// directives and the namespaces it declares (with their parents), read up
// to its first type declaration, where they end.
static void cpl_read_imports(CompletionSession* s) {
    s->import_count = 0;
    s->import_used = 0;
    for (u32 i = 0; i < DOTNET_IMPLICIT_USINGS; ++i) {
        cpl_add_import(s, dotnet_implicit_usings[i], (u32)strlen(dotnet_implicit_usings[i]), 0);
    }
    const CompletionSource* src = &s->source;
    CplLex lx;
    cpl_lex_init(&lx, src->text, 0, src->caret, src->language);
    CplTok t;
    b32 starts = 1;   // a directive can start here
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (t.type != CT_IDENT) {
            starts = cpl_punct(&t, ';') || cpl_punct(&t, '{') || cpl_punct(&t, '}') || cpl_punct(&t, ']');
            continue;
        }
        if (cpl_tok_is(&lx, &t, "class") || cpl_tok_is(&lx, &t, "struct") || cpl_tok_is(&lx, &t, "interface") ||
            cpl_tok_is(&lx, &t, "enum") || cpl_tok_is(&lx, &t, "record") || cpl_tok_is(&lx, &t, "delegate")) {
            break;
        }
        b32 is_namespace = cpl_tok_is(&lx, &t, "namespace");
        if (!starts || (!is_namespace && !cpl_tok_is(&lx, &t, "using"))) {
            starts = cpl_tok_is(&lx, &t, "global");
            continue;
        }
        // `using A.B;`, `using static A.B.T;`, `namespace A.B` (not an
        // alias, `using (...)` or `using var`).
        b32 is_static = 0;
        cpl_next(&lx, &t);
        if (!is_namespace && t.type == CT_IDENT && cpl_tok_is(&lx, &t, "static")) {
            is_static = 1;
            cpl_next(&lx, &t);
        }
        char name[COMPLETION_NAME_CAP];
        u32 len = 0;
        while (t.type == CT_IDENT && len + t.len + 1 < sizeof(name)) {
            if (len) name[len++] = '.';
            memcpy(name + len, src->text + t.start, t.len);
            len += t.len;
            if (is_namespace) cpl_add_import(s, name, len, 0);
            cpl_next(&lx, &t);
            if (!cpl_punct(&t, '.')) break;
            cpl_next(&lx, &t);
        }
        if (!is_namespace && len && cpl_punct(&t, ';')) cpl_add_import(s, name, len, is_static);
        if (t.type == CT_EOF) break;
        starts = cpl_punct(&t, ';') || cpl_punct(&t, '{');
    }
}

// The assembly type that `name` ("List", or "System.Collections.Generic.List")
// names in the document, or INVALID_INDEX.
static u32 cpl_dotnet_type(const CompletionSession* s, const char* name, u32 len) {
    const DotnetTypes* types = s->source.types;
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!types || !ns || !types->type_count || !len) return INVALID_INDEX;
    String n = str_make(name, len);
    u32 dot = len;
    while (dot > 0 && name[dot - 1] != '.') --dot;
    if (dot) return dotnet_types_find(types, dotnet_namespaces_find(ns, str_prefix(n, dot - 1)), str_skip(n, dot));
    for (u32 i = 0; i < s->import_count; ++i) {
        if (s->import_static[i]) continue;
        u32 found = dotnet_types_find(types, dotnet_namespaces_find(ns, cpl_import(s, i)), n);
        if (found != INVALID_INDEX) return found;
    }
    return INVALID_INDEX;
}

// The base of assembly type `type`, when the assemblies have it.
static u32 cpl_dotnet_base(const CompletionSession* s, u32 type) {
    const DotnetTypes* types = s->source.types;
    u32 name = types->type_base_name[type], space = types->type_base_namespace[type];
    if (name == INVALID_INDEX || space == INVALID_INDEX) return INVALID_INDEX;
    u32 found = dotnet_namespaces_find(s->source.namespaces, dotnet_name(types, space));
    return dotnet_types_find(types, found, dotnet_name(types, name));
}

static void cpl_add_dotnet_type(CompletionSession* s, u32 type) {
    const DotnetTypes* types = s->source.types;
    u32 n = types->type_name[type];
    u32 len = types->name_len[n];
    if (s->prefix_len && (len < s->prefix_len || (s->prefix_mask & ~types->name_mask[n]))) return;
    const char* name = types->chars + types->name_start[n];
    s32 score = cpl_score(s, name, len);
    if (score < 0 || cpl_hopeless(s, score)) return;
    String space = dotnet_namespace(s->source.namespaces, types->type_namespace[type]);
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = types->type_kind[type];
    c.symbol = c.file = c.decl = INVALID_INDEX;
    c.line = 0;
    c.detail = space.data;
    c.detail_len = space.len;
    cpl_insert(s, &c);
}

// The types of the imported namespaces, or with `only` of that namespace.
static void cpl_add_dotnet_types(CompletionSession* s, u32 only) {
    const DotnetTypes* types = s->source.types;
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!types || !ns || !types->type_count) return;
    u64 wanted[DOTNET_MAX_NAMESPACES / 64];
    memset(wanted, 0, sizeof(wanted));
    b32 any = 0;
    for (u32 i = 0; i < s->import_count + 1; ++i) {
        u32 space = i < s->import_count ? (only == INVALID_INDEX && !s->import_static[i]
                                               ? dotnet_namespaces_find(ns, cpl_import(s, i))
                                               : INVALID_INDEX)
                                        : only;
        if (space >= DOTNET_MAX_NAMESPACES) continue;
        wanted[space >> 6] |= 1ull << (space & 63);
        any = 1;
    }
    if (!any) return;
    for (u32 i = 0; i < types->type_count; ++i) {
        u32 space = types->type_namespace[i];
        if (space < ns->count && (wanted[space >> 6] & (1ull << (space & 63)))) cpl_add_dotnet_type(s, i);
    }
}

// The members of assembly type `type` that `want` (CompletionDotnetMembers) asks for.
static void cpl_add_dotnet_type_members(CompletionSession* s, u32 type, u32 want, s32 bonus) {
    const DotnetTypes* types = s->source.types;
    String owner = dotnet_name(types, types->type_name[type]);
    u32 first = types->type_first[type];
    u32 end = first + types->type_member_count[type];
    for (u32 m = first; m < end && m < types->member_count; ++m) {
        b32 is_static = (types->member_flags[m] & DOTNET_MEMBER_STATIC) != 0;
        if (!(want & (is_static ? COMPLETION_DOTNET_STATIC : COMPLETION_DOTNET_INSTANCE))) continue;
        u32 n = types->member_name[m];
        u32 len = types->name_len[n];
        if (s->prefix_len && (len < s->prefix_len || (s->prefix_mask & ~types->name_mask[n]))) continue;
        const char* name = types->chars + types->name_start[n];
        s32 score = cpl_score(s, name, len);
        if (score < 0 || cpl_hopeless(s, score + bonus)) continue;
        CplCandidate c;
        c.name = name;
        c.len = len;
        c.score = score + bonus;
        c.kind = types->member_kind[m];
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = 0;
        c.detail = owner.data;
        c.detail_len = owner.len;
        cpl_insert(s, &c);
    }
}

// The members of the listed scopes that are assembly types, and of their
// bases; and unqualified, the static members of `using static` types.
static void cpl_add_dotnet_members(CompletionSession* s) {
    if (!s->source.types || !s->source.types->type_count) return;
    b32 unqualified = s->access == COMPLETION_ACCESS_NONE;
    for (u32 i = 0; s->dotnet_members && i < s->scope_count; ++i) {
        if (s->scope_symbol[i] != INVALID_INDEX) continue;   // the solution's own type
        u32 type = cpl_dotnet_type(s, s->scope[i], s->scope_len[i]);
        for (u32 depth = 0; type != INVALID_INDEX && depth < 16; ++depth) {
            cpl_add_dotnet_type_members(s, type, s->dotnet_members, unqualified ? CPL_BONUS_BASE_MEMBER : 0);
            type = cpl_dotnet_base(s, type);
        }
    }
    for (u32 i = 0; unqualified && i < s->import_count; ++i) {
        if (!s->import_static[i]) continue;
        String name = cpl_import(s, i);
        u32 type = cpl_dotnet_type(s, name.data, name.len);
        if (type != INVALID_INDEX) cpl_add_dotnet_type_members(s, type, COMPLETION_DOTNET_STATIC, 0);
    }
}

// The top-level namespaces of the assemblies (`Sys` completes `System`).
static void cpl_add_root_namespaces(CompletionSession* s) {
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!ns || !s->prefix_len) return;
    for (u32 i = 0; i < ns->count; ++i) {
        if (ns->parent_len[i] != 0) continue;
        String name = dotnet_namespace(ns, i);
        cpl_add_namespace_item(s, name.data, name.len);
    }
}

// Whether the document declares a local, parameter or member `name` in scope.
static b32 cpl_doc_value(const CompletionSession* s, const char* name, u32 len) {
    const CompletionContext* ctx = &s->context;
    for (u32 i = 0; i < ctx->decl_count; ++i) {
        const CompletionDecl* d = &ctx->decls[i];
        if (cpl_name_is_raw(s->source.text + d->name_start, d->name_len, name, len)) return 1;
    }
    return 0;
}

// After '.' in C# when the index does not know the expression: `Ns.` lists
// a namespace, `Type.` an assembly type's static members, and `value.`
// (whose declared type is an assembly type) its instance members.
static void cpl_dotnet_access(CompletionSession* s) {
    const CompletionChain* chain = &s->context.access_chain;
    const char* text = s->source.text;
    const DotnetNamespaces* ns = s->source.namespaces;
    char name[COMPLETION_NAME_CAP];
    u32 len = 0;
    b32 dotted = chain->count > 0 && !chain->constructed && ns &&
                 !cpl_doc_value(s, text + chain->start[0], chain->len[0]);
    for (u32 i = 0; dotted && i < chain->count; ++i) {
        dotted = !chain->flags[i] && !chain->arg_len[i] && !chain->arrow[i] &&
                 (i + 1 == chain->count || chain->sep[i] == COMPLETION_ACCESS_MEMBER) &&
                 len + chain->len[i] + 1 < sizeof(name);
        if (!dotted) break;
        if (len) name[len++] = '.';
        memcpy(name + len, text + chain->start[i], chain->len[i]);
        len += chain->len[i];
    }
    if (dotted && dotnet_namespaces_find(ns, str_make(name, len)) != INVALID_INDEX) {
        memcpy(s->qualifier, name, len);
        s->qualifier[len] = 0;
        s->qualifier_len = len;
        s->using_namespace = 1;
        s->namespace_access = 1;
        s->scope_count = 0;
        s->resolved = 1;
        return;
    }
    if (dotted && cpl_dotnet_type(s, name, len) != INVALID_INDEX) {
        s->scope_count = 0;
        cpl_add_scope(s, name, len, INVALID_INDEX);
        s->dotnet_members = COMPLETION_DOTNET_STATIC;
        s->resolved = 1;
        return;
    }
    if (s->scope_count && cpl_dotnet_type(s, s->scope[0], s->scope_len[0]) != INVALID_INDEX) {
        s->dotnet_members = COMPLETION_DOTNET_INSTANCE;
        s->resolved = 1;
    }
}

// Considers index symbol `sym` (published and live).
static void cpl_consider(CompletionSession* s, u32 sym, u32 published) {
    if (s->using_namespace) {
        cpl_consider_namespace(s, sym, published);
        return;
    }
    SearchIndex* x = s->index;
    u32 len = x->symbol_name_len[sym];
    if (len == 0 || len >= COMPLETION_NAME_CAP) return;
    if (s->prefix_len && (s->prefix_mask & ~x->symbol_mask[sym])) return;
    const char* name = x->name_chars + x->symbol_name[sym];
    s32 score = cpl_score(s, name, len);
    if (score < 0) return;
    // Only the most each could reach: rejected before any lookups.
    if (cpl_hopeless(s, score + CPL_BONUS_MEMBER + CPL_BONUS_FILE)) return;
    if (!cpl_plain_name(name, len) || !search_symbol_alive(x, sym)) return;
    u32 kind = x->symbol_kind[sym];
    u32 parent = cpl_parent(x, sym, published);
    u32 pkind = parent != INVALID_INDEX ? (u32)x->symbol_kind[parent] : (u32)SYMBOL_KIND_COUNT;
    String pname = parent != INVALID_INDEX ? cpl_symbol_name(x, parent) : str_make("", 0);
    s32 scope = parent != INVALID_INDEX ? cpl_scope_of(s, pname.data, pname.len) : -1;
    if (s->access != COMPLETION_ACCESS_NONE) {
        if (s->resolved) {
            if (scope < 0) return;
            if (s->access == COMPLETION_ACCESS_MEMBER) {
                // Members of a value: not its constructors.
                if (kind == SYMBOL_FUNCTION && cpl_name_is(name, len, pname.data, pname.len)) return;
            }
        } else if (!cpl_type_kind(pkind) && pkind != SYMBOL_NAMESPACE) {
            return;
        }
    } else if (scope < 0 && parent != INVALID_INDEX && cpl_class_kind(pkind) && !cpl_type_kind(kind)) {
        return; // a member of another class needs qualifying
    } else if (kind == SYMBOL_FUNCTION && scope >= 0 && cpl_name_is(name, len, pname.data, pname.len)) {
        return; // a constructor
    }
    s32 bonus = 0;
    if (s->access == COMPLETION_ACCESS_NONE) {
        if (scope == 0) bonus += CPL_BONUS_MEMBER;
        else if (scope > 0) bonus += CPL_BONUS_BASE_MEMBER;
        if (x->symbol_file[sym] == s->source.file) bonus += CPL_BONUS_FILE;
        if (kind == SYMBOL_MACRO) bonus += s->context.in_directive ? CPL_BONUS_LOCAL : -20;
    }
    score += bonus;
    if (cpl_hopeless(s, score)) return;
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = (u8)kind;
    c.symbol = sym;
    c.file = x->symbol_file[sym];
    c.line = x->symbol_line[sym];
    c.decl = INVALID_INDEX;
    if (parent != INVALID_INDEX) {
        c.detail = pname.data;
        c.detail_len = pname.len;
    } else {
        String file = search_file_name(x, c.file);
        c.detail = file.data;
        c.detail_len = file.len;
    }
    cpl_insert(s, &c);
}

static void cpl_add_decl_items(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = ctx->decl_count; i-- > 0;) {
        const CompletionDecl* d = &ctx->decls[i];
        const char* name = text + d->name_start;
        if (d->name_start + d->name_len == ctx->caret && d->name_start == ctx->word_start) continue; // being typed
        if (cpl_quick_reject(s, name, d->name_len)) continue;
        s32 score = cpl_score(s, name, d->name_len);
        if (score < 0) continue;
        b32 local = d->kind == COMPLETION_KIND_LOCAL || d->kind == COMPLETION_KIND_PARAMETER;
        b32 member = d->kind == SYMBOL_VARIABLE || d->kind == SYMBOL_FUNCTION || d->kind == SYMBOL_PROPERTY;
        // Declarations at file or namespace scope are globals of this file.
        b32 global = member && d->depth == 0;
        score += local ? CPL_BONUS_LOCAL : global ? CPL_BONUS_FILE : CPL_BONUS_MEMBER;
        CplCandidate c;
        c.name = name;
        c.len = d->name_len;
        c.score = score;
        c.kind = d->kind;
        c.symbol = INVALID_INDEX;
        c.file = INVALID_INDEX;
        c.line = d->line;
        c.decl = (u32)i;
        if (d->type_len) {
            c.detail = text + d->type_start;
            c.detail_len = d->type_len;
        } else {
            String k = cpl_kind_detail(d->kind);
            c.detail = k.data;
            c.detail_len = k.len;
        }
        cpl_insert(s, &c);
    }
}

// Members of the listed scopes that the index declares in their bodies.
static void cpl_add_scope_members(CompletionSession* s) {
    SearchIndex* x = s->index;
    if (!x) return;
    u32 published = atomic_load_u32(&x->symbol_count);
    for (u32 i = 0; i < s->scope_count; ++i) {
        u32 t = s->scope_symbol[i];
        if (t == INVALID_INDEX || t >= published || !search_symbol_alive(x, t)) continue;
        u32 first, count;
        if (!cpl_file_range(x, x->symbol_file[t], &first, &count)) continue;
        for (u32 m = t + 1; m < first + count; ++m) {
            if (x->symbol_parent[m] == t) cpl_consider(s, m, published);
        }
    }
}

static void cpl_add_keywords(CompletionSession* s, const char* const* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        u32 len = (u32)strlen(words[i]);
        if (cpl_quick_reject(s, words[i], len)) continue;
        s32 score = cpl_score(s, words[i], len);
        if (score < 0) continue;
        CplCandidate c;
        c.name = words[i];
        c.len = len;
        c.score = score + CPL_BONUS_KEYWORD;
        c.kind = COMPLETION_KIND_KEYWORD;
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = 0;
        String detail = cpl_kind_detail(COMPLETION_KIND_KEYWORD);
        c.detail = detail.data;
        c.detail_len = detail.len;
        cpl_insert(s, &c);
    }
}

#define CPL_WORD_WINDOW (128u * 1024u)

// Identifiers of the document near the caret.
static void cpl_add_words(CompletionSession* s) {
    const CompletionSource* src = &s->source;
    if (!s->prefix_len) return;
    u32 from = src->caret > CPL_WORD_WINDOW ? src->caret - CPL_WORD_WINDOW : 0;
    u32 to = MIN(src->length, src->caret + CPL_WORD_WINDOW);
    // Start on a line.
    while (from > 0 && src->text[from - 1] != '\n') --from;
    CplLex lx;
    cpl_lex_init(&lx, src->text, from, to, src->language);
    CplTok t;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (t.type != CT_IDENT || t.start == s->context.word_start) continue;
        const char* name = src->text + t.start;
        if (cpl_quick_reject(s, name, t.len)) continue;
        if (src->language != SOURCE_NONE && cpl_tok_keyword(&t, src->language)) continue;
        s32 score = cpl_score(s, name, t.len);
        if (score < 0 || cpl_hopeless(s, score + CPL_BONUS_WORD)) continue;
        CplCandidate c;
        c.name = name;
        c.len = t.len;
        c.score = score + CPL_BONUS_WORD;
        c.kind = COMPLETION_KIND_WORD;
        c.symbol = c.file = c.decl = INVALID_INDEX;
        c.line = t.line;
        c.detail = 0;
        c.detail_len = 0;
        cpl_insert(s, &c);
    }
}

// Members of class bodies the document declares, for the listed scopes.
static void cpl_add_doc_scope_members(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = 0; i < s->scope_count; ++i) {
        for (u32 k = 0; k < ctx->class_count; ++k) {
            const CompletionClass* c = &ctx->classes[k];
            if (!cpl_name_is(text + c->name_start, c->name_len, s->scope[i], s->scope_len[i])) continue;
            for (u32 m = c->first; m < c->first + c->count; ++m) {
                const CompletionDecl* d = &ctx->members[m];
                const char* name = text + d->name_start;
                if (cpl_quick_reject(s, name, d->name_len)) continue;
                if (d->kind == SYMBOL_FUNCTION && cpl_name_is(name, d->name_len, s->scope[i], s->scope_len[i])) {
                    continue; // a constructor
                }
                s32 score = cpl_score(s, name, d->name_len);
                if (score < 0) continue;
                if (s->access == COMPLETION_ACCESS_NONE) score += i == 0 ? CPL_BONUS_MEMBER : CPL_BONUS_BASE_MEMBER;
                CplCandidate cand;
                cand.name = name;
                cand.len = d->name_len;
                cand.score = score;
                cand.kind = d->kind;
                cand.symbol = cand.file = INVALID_INDEX;
                cand.line = d->line;
                cand.decl = COMPLETION_DECL_MEMBER | m;
                cand.detail = s->scope[i];
                cand.detail_len = s->scope_len[i];
                cpl_insert(s, &cand);
            }
        }
    }
}

// Members the document declares in the open body of the class being
// accessed (`this->` in an inline member function).
static void cpl_add_own_class_members(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    const char* text = s->source.text;
    for (u32 i = 0; i < ctx->decl_count; ++i) {
        const CompletionDecl* d = &ctx->decls[i];
        b32 member = d->kind == SYMBOL_VARIABLE || d->kind == SYMBOL_FUNCTION || d->kind == SYMBOL_PROPERTY;
        if (!member || d->depth == 0) continue;
        const char* name = text + d->name_start;
        if (cpl_quick_reject(s, name, d->name_len)) continue;
        s32 score = cpl_score(s, name, d->name_len);
        if (score < 0) continue;
        CplCandidate c;
        c.name = name;
        c.len = d->name_len;
        c.score = score;
        c.kind = d->kind;
        c.symbol = c.file = INVALID_INDEX;
        c.line = d->line;
        c.decl = i;
        c.detail = text + ctx->class_start;
        c.detail_len = ctx->class_len;
        cpl_insert(s, &c);
    }
}

// The reference assemblies' items of a C# list outside using directives.
static void cpl_add_dotnet_items(CompletionSession* s) {
    if (s->context.directive_name || s->context.in_directive) return;
    if (s->access != COMPLETION_ACCESS_NONE) {
        cpl_add_dotnet_members(s);
        return;
    }
    cpl_add_dotnet_types(s, INVALID_INDEX);
    cpl_add_dotnet_members(s);
    cpl_add_root_namespaces(s);
}

// Fills the items for the analysis and scopes the session has.
static void cpl_gather(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    SourceLanguage language = s->source.language;
    if (ctx->directive_name) {
        s->scan_done = 1;
        cpl_add_keywords(s, k_directives, ARRAY_COUNT(k_directives));
        return;
    }
    if (language == SOURCE_NONE) {
        s->scan_done = 1;
        cpl_add_words(s);
        return;
    }
    if (s->using_namespace) {
        // The index adds the solution's own namespaces as it is scanned.
        static const char* const k_using_keywords[] = { "static" };
        cpl_add_namespaces(s);
        if (s->using_keywords) cpl_add_keywords(s, k_using_keywords, ARRAY_COUNT(k_using_keywords));
        // `Ns.` and `using static Ns.`: its types too.
        if (s->namespace_access && s->source.namespaces) {
            u32 space = dotnet_namespaces_find(s->source.namespaces, str_make(s->qualifier, s->qualifier_len));
            if (space != INVALID_INDEX) cpl_add_dotnet_types(s, space);
        }
        return;
    }
    if (s->access != COMPLETION_ACCESS_NONE) {
        if (s->own_class) cpl_add_own_class_members(s);
        cpl_add_doc_scope_members(s);
        if (language == SOURCE_CSHARP) cpl_add_dotnet_items(s);
        if (s->resolved) cpl_add_scope_members(s);
        else cpl_add_words(s);
        return;
    }
    if (!ctx->in_directive) cpl_add_decl_items(s);
    cpl_add_doc_scope_members(s);
    cpl_add_scope_members(s);
    if (!ctx->in_directive) {
        if (language == SOURCE_CSHARP) cpl_add_keywords(s, k_csharp_keywords, ARRAY_COUNT(k_csharp_keywords));
        else cpl_add_keywords(s, k_cpp_keywords, ARRAY_COUNT(k_cpp_keywords));
    }
    if (language == SOURCE_CSHARP) cpl_add_dotnet_items(s);
    cpl_add_words(s);
}

// Empties the items and restarts the index scan.
static void cpl_reset(CompletionSession* s) {
    s->count = 0;
    s->worst = 0;
    s->sorted = 1;
    s->scan_next = 0;
    s->scan_done = s->index == 0;
    s->scan_version = s->index ? atomic_load_u32(&s->index->version) : 0;
    ++s->version;
}

// The word being typed becomes the prefix. Returns 0 when it is too long.
static b32 cpl_set_prefix(CompletionSession* s) {
    const CompletionContext* ctx = &s->context;
    u32 len = ctx->caret - ctx->word_start;
    s->prefix_len = 0;
    s->prefix[0] = s->lower[0] = 0;
    s->prefix_mask = 0;
    if (len >= COMPLETION_NAME_CAP) return 0;
    memcpy(s->prefix, s->source.text + ctx->word_start, len);
    s->prefix[len] = 0;
    for (u32 i = 0; i < len; ++i) s->lower[i] = char_lower(s->prefix[i]);
    s->lower[len] = 0;
    s->prefix_len = len;
    s->prefix_mask = cpl_mask(s->prefix, len);
    return 1;
}

b32 completion_begin(CompletionSession* s, SearchIndex* index, const CompletionSource* source) {
    s->index = index && index->initialized ? index : 0;
    s->source = *source;
    s->source.caret = MIN(source->caret, source->length);
    source = &s->source;
    s->scope_count = 0;
    s->resolved = 0;
    s->own_class = 0;
    s->active = 0;
    s->using_namespace = 0;
    s->using_keywords = 0;
    s->qualifier_len = 0;
    s->qualifier[0] = 0;
    s->import_count = 0;
    s->import_used = 0;
    s->namespace_access = 0;
    s->dotnet_members = 0;
    cpl_reset(s);
    CompletionContext* ctx = &s->context;
    completion_analyze(str_make(source->text, source->length), source->caret, source->language, ctx);
    s->access = ctx->access;
    if ((!ctx->in_code && !ctx->directive_name) || !cpl_set_prefix(s)) {
        s->scan_done = 1;
        return 0;
    }
    s->active = 1;
    if (source->language == SOURCE_CSHARP && !ctx->directive_name && !ctx->in_function &&
        (ctx->access == COMPLETION_ACCESS_NONE || ctx->access == COMPLETION_ACCESS_MEMBER) &&
        cpl_using_directive(s, source->text, ctx->word_start)) {
        // `using System.`: namespaces, not the members of a type. Like a
        // member access whose type is known, '.' opens the list.
        s->using_namespace = 1;
        s->resolved = s->access == COMPLETION_ACCESS_MEMBER;
    }
    if (!ctx->directive_name && source->language != SOURCE_NONE && !s->using_namespace) {
        CplResolver r;
        memset(&r, 0, sizeof(r));
        r.s = s;
        r.x = s->index;
        r.src = &s->source;
        r.ctx = ctx;
        const char* text = source->text;
        if (s->access != COMPLETION_ACCESS_NONE) {
            // The members of the type before '.', '->' or '::' (and of its bases).
            CplType type;
            memset(&type, 0, sizeof(type));
            if (cpl_resolve_chain(&r, str_make(text, source->length), &ctx->access_chain, 1, &type, 0)) {
                r.steps = 0;
                cpl_add_type_scopes(&r, type.name, type.len);
                s->own_class = ctx->class_len && s->scope_count &&
                               cpl_name_is(s->scope[0], s->scope_len[0], text + ctx->class_start, ctx->class_len);
                if (s->own_class) {
                    for (u32 b = 0; b < ctx->base_count; ++b) {
                        r.steps = 0;
                        cpl_add_type_scopes(&r, text + ctx->base_start[b], ctx->base_len[b]);
                    }
                }
                s->resolved = s->scope_count > 0 &&
                              (s->scope_symbol[0] != INVALID_INDEX || s->own_class ||
                               cpl_doc_class(ctx, text, s->scope[0], s->scope_len[0]));
            }
            if (source->language == SOURCE_CSHARP && s->access == COMPLETION_ACCESS_MEMBER) {
                // The reference assemblies: a solution type's assembly bases,
                // or what the index does not know at all.
                cpl_read_imports(s);
                if (s->resolved) s->dotnet_members = COMPLETION_DOTNET_INSTANCE;
                else cpl_dotnet_access(s);
            }
        } else if (ctx->class_len) {
            // In a member function: its class's members (and its bases') first.
            cpl_add_type_scopes(&r, text + ctx->class_start, ctx->class_len);
            for (u32 b = 0; b < ctx->base_count; ++b) {
                r.steps = 0;
                cpl_add_type_scopes(&r, text + ctx->base_start[b], ctx->base_len[b]);
            }
        }
        if (source->language == SOURCE_CSHARP && s->access == COMPLETION_ACCESS_NONE) {
            cpl_read_imports(s);
            s->dotnet_members = COMPLETION_DOTNET_STATIC | COMPLETION_DOTNET_INSTANCE;
        }
    }
    cpl_gather(s);
    cpl_sort(s);
    return 1;
}

b32 completion_refine(CompletionSession* s, SearchIndex* index, const CompletionSource* source) {
    CompletionContext* ctx = &s->context;
    SearchIndex* x = index && index->initialized ? index : 0;
    b32 same = s->active && x == s->index && !ctx->directive_name && source->caret >= ctx->word_start &&
               source->caret <= source->length && source->caret - ctx->word_start < COMPLETION_NAME_CAP;
    for (u32 i = ctx->word_start; same && i < source->caret; ++i) same = cpl_ident_char(source->text[i]);
    if (same && source->caret > ctx->word_start && cpl_digit(source->text[ctx->word_start])) same = 0;
    if (!same) return completion_begin(s, index, source);
    // The text before the word is what was analyzed: only the word changed.
    s->source = *source;
    ctx->caret = source->caret;
    cpl_reset(s);
    cpl_set_prefix(s);
    cpl_gather(s);
    cpl_sort(s);
    return 1;
}

b32 completion_step(CompletionSession* s, u32 budget) {
    SearchIndex* x = s->index;
    if (s->scan_done || !x || !s->active) return 1;
    u32 version = atomic_load_u32(&x->version);
    if (version != s->scan_version) {
        // Symbols were retired or the solution changed: scan again. Items
        // keep their copies, but their symbol numbers may be stale.
        s->scan_version = version;
        s->scan_next = 0;
        for (u32 i = 0; i < s->count; ++i) s->items[i].symbol = INVALID_INDEX;
    }
    b32 complete = atomic_load_u32(&x->state) == SEARCH_STATE_READY;
    u32 published = atomic_load_u32(&x->symbol_count);
    if (s->scan_next > published) s->scan_next = 0;
    u32 end = published - s->scan_next > budget ? s->scan_next + budget : published;
    for (u32 sym = s->scan_next; sym < end; ++sym) cpl_consider(s, sym, published);
    s->scan_next = end;
    if (end >= published && complete && atomic_load_u32(&x->version) == s->scan_version) s->scan_done = 1;
    cpl_sort(s);
    return s->scan_done;
}

// ---------------------------------------------------------------------------
