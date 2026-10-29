// completion_signatures.cpp - Declarations and parameter info.
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// Declarations

// Copies tokens [from, to) of `text` with single spaces where there was
// space or a comment between them.
static u32 cpl_copy_tokens(String text, u32 from, u32 to, SourceLanguage lang, char* out, u32 capacity) {
    if (!capacity) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, from, MIN(to, text.len), lang);
    lx.line_start = 0;
    CplTok t;
    u32 n = 0;
    u32 prev_end = INVALID_INDEX;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        b32 space = prev_end != INVALID_INDEX && t.start > prev_end;
        u32 need = t.len + (space ? 1 : 0);
        if (n + need >= capacity) {
            u32 room = capacity - 1 - n;
            if (space && room) {
                out[n++] = ' ';
                --room;
            }
            u32 part = MIN(room, t.len);
            memcpy(out + n, text.data + t.start, part);
            n += part;
            break;
        }
        if (space) out[n++] = ' ';
        memcpy(out + n, text.data + t.start, t.len);
        n += t.len;
        prev_end = t.start + t.len;
    }
    out[n] = 0;
    return n;
}

// The end of the declaration that names `pos`: ';', '{' or (enumerators)
// ',' or '}' at depth 0; for functions, after the parameter list.
static u32 cpl_declaration_end(String text, u32 pos, SourceLanguage lang, b32 function_only) {
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos, MIN(text.len, pos + 2048), lang);
    lx.line_start = 0;
    CplTok t;
    u32 depth = 0;
    u32 end = pos;
    b32 params_done = 0;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        if (depth == 0 && (cpl_punct(&t, ';') || cpl_punct(&t, '{') || cpl_punct(&t, '}') ||
                           (cpl_punct(&t, ',') && !params_done) || (cpl_punct(&t, '=') && params_done) ||
                           (cpl_punct(&t, ':') && params_done))) {
            break;
        }
        if (cpl_punct(&t, '(') || cpl_punct(&t, '[')) ++depth;
        else if ((cpl_punct(&t, ')') || cpl_punct(&t, ']')) && depth) {
            --depth;
            if (depth == 0 && cpl_punct(&t, ')')) params_done = 1;
        }
        end = t.start + t.len;
        if (function_only && params_done && depth == 0) {
            // Keep qualifiers like const and noexcept after the parameters.
            CplLex peek = lx;
            CplTok q;
            cpl_next(&peek, &q);
            if (!(q.type == CT_IDENT && (cpl_word(text.data, q.start, q.len, "const") ||
                                        cpl_word(text.data, q.start, q.len, "noexcept") ||
                                        cpl_word(text.data, q.start, q.len, "override") ||
                                        cpl_word(text.data, q.start, q.len, "final")))) {
                break;
            }
        }
    }
    return end;
}

static u32 cpl_symbol_declaration(SearchIndex* x, const CompletionSource* source, u32 symbol, b32 function_only,
                                  char* out, u32 capacity, u32* name_offset) {
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, source, symbol, &text, &pos)) return 0;
    u32 start;
    u32 end;
    if (x->symbol_kind[symbol] == SYMBOL_MACRO) {
        // #define NAME(params) body: up to the line's end.
        start = pos;
        while (start > 0 && text.data[start - 1] != '\n') --start;
        const char* nl = (const char*)memchr(text.data + pos, '\n', text.len - pos);
        end = nl ? (u32)(nl - text.data) : text.len;
        u32 n = MIN(end - start, capacity - 1);
        u32 k = 0;
        b32 space = 0;
        for (u32 i = 0; i < n; ++i) {
            char c = text.data[start + i];
            if (char_is_space(c)) {
                space = k > 0;
                continue;
            }
            if (space && k + 1 < capacity - 1) out[k++] = ' ';
            space = 0;
            if (start + i == pos && name_offset) *name_offset = k;
            out[k++] = c;
        }
        out[k] = 0;
        return k;
    }
    start = cpl_statement_start(text, pos);
    // Skip comments and access labels before the declaration.
    CplLex lx;
    cpl_lex_init(&lx, text.data, start, pos + 1, source->language);
    CplTok t;
    for (;;) {
        cpl_next(&lx, &t);
        if (t.type == CT_EOF) break;
        start = t.start;
        if (t.type == CT_IDENT && (cpl_word(text.data, t.start, t.len, "public") ||
                                   cpl_word(text.data, t.start, t.len, "private") ||
                                   cpl_word(text.data, t.start, t.len, "protected"))) {
            CplLex peek = lx;
            CplTok colon;
            cpl_next(&peek, &colon);
            if (cpl_punct(&colon, ':')) {
                lx = peek;
                start = pos;
                continue;
            }
        }
        break;
    }
    end = cpl_declaration_end(text, pos, source->language, function_only);
    u32 n = cpl_copy_tokens(text, start, end, source->language, out, capacity);
    if (name_offset) {
        char before[COMPLETION_SIGNATURE_CAP];
        *name_offset = cpl_copy_tokens(text, start, pos, source->language, before, sizeof(before));
        if (*name_offset && *name_offset < n && out[*name_offset] == ' ') ++*name_offset;
    }
    return n;
}

u32 completion_declaration(CompletionSession* s, const CompletionItem* item, const CompletionSource* source,
                           char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    u32 at = item->decl & ~COMPLETION_DECL_MEMBER;
    b32 member = item->decl != INVALID_INDEX && (item->decl & COMPLETION_DECL_MEMBER);
    if (item->decl != INVALID_INDEX && source->text && at < (member ? s->context.member_count : s->context.decl_count)) {
        const CompletionDecl* d = member ? &s->context.members[at] : &s->context.decls[at];
        if (d->name_start + d->name_len > source->length || !cpl_name_is(source->text + d->name_start, d->name_len,
                                                                         item->name, item->name_len)) {
            return 0;
        }
        String text = str_make(source->text, source->length);
        b32 function = d->kind == SYMBOL_FUNCTION;
        u32 end = function ? cpl_declaration_end(text, d->name_start, source->language, 1) : d->name_start + d->name_len;
        return cpl_copy_tokens(text, d->decl_start, end, source->language, out, capacity);
    }
    if (item->kind == COMPLETION_KIND_KEYWORD || item->kind == COMPLETION_KIND_WORD) return 0;
    SearchIndex* x = s->index;
    u32 sym = item->symbol;
    if (!x || sym == INVALID_INDEX || !search_symbol_alive(x, sym) ||
        !cpl_symbol_is(x, sym, item->name, item->name_len)) {
        return 0;
    }
    return cpl_symbol_declaration(x, source, sym, x->symbol_kind[sym] == SYMBOL_FUNCTION, out, capacity, 0);
}

// ---------------------------------------------------------------------------
// Parameter info

// Finds parameter `argument` in a signature: the range inside the first
// parenthesis after the name.
static void cpl_signature_param(CompletionSignature* sig, u32 name_offset) {
    sig->param_start = sig->param_end = 0;
    const char* t = sig->text;
    u32 n = sig->length;
    u32 p = name_offset;
    while (p < n && t[p] != '(') ++p;
    if (p >= n) return;
    u32 depth = 0;
    u32 index = 0;
    u32 start = p + 1;
    for (u32 i = p; i < n; ++i) {
        char c = t[i];
        if (c == '(' || c == '<' || c == '[' || c == '{') {
            ++depth;
            continue;
        }
        if (c == ')' || c == '>' || c == ']' || c == '}') {
            if (--depth == 0) {
                if (index == sig->argument || (index < sig->argument && i > start && i - start >= 3 &&
                                               memcmp(t + i - 3, "...", 3) == 0)) {
                    while (start < i && t[start] == ' ') ++start;
                    sig->param_start = start;
                    sig->param_end = i;
                }
                return;
            }
            continue;
        }
        if (c == ',' && depth == 1) {
            if (index == sig->argument) {
                while (start < i && t[start] == ' ') ++start;
                sig->param_start = start;
                sig->param_end = i;
                return;
            }
            ++index;
            start = i + 1;
        }
    }
}

static void cpl_signature_text(SearchIndex* x, const CompletionSource* source, CompletionSignature* sig) {
    sig->length = 0;
    sig->param_start = sig->param_end = 0;
    if (!sig->overloads) return;
    u32 sym = sig->symbols[sig->overload % sig->overloads];
    // Symbols found before the index changed may name something else now.
    if (atomic_load_u32(&x->version) != sig->index_version || !search_symbol_alive(x, sym)) return;
    u32 name_offset = 0;
    sig->length = cpl_symbol_declaration(x, source, sym, 1, sig->text, sizeof(sig->text), &name_offset);
    cpl_signature_param(sig, name_offset);
}

static void cpl_add_overload(CompletionSignature* sig, u32 sym) {
    for (u32 i = 0; i < sig->overloads; ++i) {
        if (sig->symbols[i] == sym) return;
    }
    if (sig->overloads < COMPLETION_MAX_OVERLOADS) sig->symbols[sig->overloads++] = sym;
}

// Every function named `name` declared in the body of type symbol `t`
// (and its bases).
static void cpl_member_overloads(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len,
                                 CompletionSignature* sig, u32 depth) {
    if (depth > 4 || ++r->steps > CPL_MAX_STEPS) return;
    SearchIndex* x = r->x;
    u32 t = cpl_find_type(r, type, type_len, 0);
    if (t == INVALID_INDEX) return;
    u32 first, count;
    if (cpl_file_range(x, x->symbol_file[t], &first, &count)) {
        for (u32 s = t + 1; s < first + count; ++s) {
            if (x->symbol_parent[s] == t && x->symbol_kind[s] == SYMBOL_FUNCTION && cpl_symbol_is(x, s, name, len)) {
                cpl_add_overload(sig, s);
            }
        }
    }
    if (sig->overloads) return;
    CplType bases[COMPLETION_MAX_BASES];
    u32 n = cpl_bases(r, t, bases, COMPLETION_MAX_BASES);
    for (u32 i = 0; i < n && !sig->overloads; ++i) {
        cpl_member_overloads(r, bases[i].name, bases[i].len, name, len, sig, depth + 1);
    }
}

b32 completion_signature(SearchIndex* index, const CompletionSource* source, CompletionContext* ctx,
                         CompletionSignature* out) {
    memset(out, 0, sizeof(*out));
    SearchIndex* x = index && index->initialized ? index : 0;
    if (!x || source->language == SOURCE_NONE) return 0;
    completion_analyze(str_make(source->text, source->length), source->caret, source->language, ctx);
    if (!ctx->in_code || !ctx->call_name_len || !ctx->call_chain.count) return 0;
    CplResolver r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.src = source;
    r.ctx = ctx;
    const char* name = source->text + ctx->call_name_start;
    u32 len = ctx->call_name_len;
    const CompletionChain* chain = &ctx->call_chain;
    String text = str_make(source->text, source->length);
    out->call_paren = ctx->call_paren;
    out->argument = ctx->call_argument;
    out->index_version = atomic_load_u32(&x->version);
    if (ctx->call_constructs) {
        // new Type(...), Type name(...): its constructors.
        u32 t = cpl_find_type(&r, name, len, 0);
        if (t != INVALID_INDEX && cpl_class_kind(x->symbol_kind[t])) {
            String tn = cpl_symbol_name(x, t);
            r.steps = 0;
            cpl_member_overloads(&r, tn.data, tn.len, tn.data, tn.len, out, 0);
        }
    } else if (chain->count > 1) {
        // obj.method( / Type::method(
        CompletionChain head = *chain;
        --head.count;
        CplType type;
        memset(&type, 0, sizeof(type));
        if (cpl_resolve_chain(&r, text, &head, 1, &type, 0)) {
            r.steps = 0;
            cpl_member_overloads(&r, type.name, type.len, name, len, out, 0);
        }
    } else {
        if (ctx->class_len) cpl_member_overloads(&r, source->text + ctx->class_start, ctx->class_len, name, len, out, 0);
        if (!out->overloads) {
            // Type(...) and new Type(...): its constructors.
            r.steps = 0;
            u32 t = cpl_find_type(&r, name, len, 0);
            if (t != INVALID_INDEX && cpl_class_kind(x->symbol_kind[t])) {
                String tn = cpl_symbol_name(x, t);
                cpl_member_overloads(&r, tn.data, tn.len, tn.data, tn.len, out, 0);
            }
        }
        if (!out->overloads) {
            u32 s = search_declared_name(x, name, len);
            if (s != INVALID_INDEX && (x->symbol_kind[s] == SYMBOL_FUNCTION || x->symbol_kind[s] == SYMBOL_MACRO)) {
                cpl_add_overload(out, s);
                // Overloads declared next to it.
                u32 first, count;
                if (x->symbol_kind[s] == SYMBOL_FUNCTION && cpl_file_range(x, x->symbol_file[s], &first, &count)) {
                    for (u32 k = first; k < first + count; ++k) {
                        if (x->symbol_kind[k] == SYMBOL_FUNCTION && x->symbol_parent[k] == x->symbol_parent[s] &&
                            cpl_symbol_is(x, k, name, len)) {
                            cpl_add_overload(out, k);
                        }
                    }
                }
            }
        }
    }
    if (!out->overloads) return 0;
    // The first overload with enough parameters for the arguments so far.
    out->overload = 0;
    for (u32 i = 0; i < out->overloads; ++i) {
        out->overload = i;
        cpl_signature_text(x, source, out);
        if (out->param_end > out->param_start) break;
    }
    if (!out->length) {
        out->overload = 0;
        cpl_signature_text(x, source, out);
    }
    return out->length > 0;
}

void completion_signature_select(SearchIndex* index, const CompletionSource* source, CompletionSignature* sig,
                                 s32 delta) {
    if (!sig->overloads || !index) return;
    s32 n = (s32)sig->overloads;
    sig->overload = (u32)((((s32)sig->overload + delta) % n + n) % n);
    cpl_signature_text(index, source, sig);
}

const char* completion_kind_name(u32 kind) {
    switch (kind) {
    case COMPLETION_KIND_LOCAL: return "local";
    case COMPLETION_KIND_PARAMETER: return "parameter";
    case COMPLETION_KIND_KEYWORD: return "keyword";
    case COMPLETION_KIND_WORD: return "word";
    default: return kind < SYMBOL_KIND_COUNT ? symbol_kind_name(kind) : "";
    }
}

// ---------------------------------------------------------------------------
