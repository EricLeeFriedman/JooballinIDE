// completion_index.cpp - The symbol index: resolving names, types and members through search.h.
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// The index

static inline String cpl_symbol_name(SearchIndex* x, u32 s) {
    return str_make(x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
}

static b32 cpl_type_kind(u32 kind) {
    return kind == SYMBOL_CLASS || kind == SYMBOL_STRUCT || kind == SYMBOL_UNION || kind == SYMBOL_INTERFACE ||
           kind == SYMBOL_ENUM;
}

static b32 cpl_class_kind(u32 kind) {
    return kind == SYMBOL_CLASS || kind == SYMBOL_STRUCT || kind == SYMBOL_UNION || kind == SYMBOL_INTERFACE;
}

static u32 cpl_parent(SearchIndex* x, u32 s, u32 count) {
    u32 p = x->symbol_parent[s];
    return p < count ? p : INVALID_INDEX;
}

// The live symbols of a file: [*first, *first + *count).
static b32 cpl_file_range(SearchIndex* x, u32 file, u32* first, u32* count) {
    if (!x || file >= x->file_count) return 0;
    u64 range = atomic_load_u64(&x->file_symbols[file]);
    u32 published = atomic_load_u32(&x->symbol_count);
    *first = (u32)(range >> 32);
    *count = (u32)range;
    if (*first > published) return 0;
    *count = MIN(*count, published - *first);
    return 1;
}

struct CplResolver {
    CompletionSession* s;
    SearchIndex*       x;
    const CompletionSource* src;
    const CompletionContext* ctx;
    u32 steps;           // work done, bounded so a resolution never runs long
};

#define CPL_MAX_STEPS 64

struct CplType {
    char name[COMPLETION_NAME_CAP];
    u32  len;
    char arg[COMPLETION_NAME_CAP];
    u32  arg_len;
};

static void cpl_type_set(CplType* t, const char* name, u32 len, const char* arg, u32 arg_len) {
    t->len = MIN(len, (u32)COMPLETION_NAME_CAP - 1);
    memcpy(t->name, name, t->len);
    t->arg_len = arg ? MIN(arg_len, (u32)COMPLETION_NAME_CAP - 1) : 0;
    if (t->arg_len) memcpy(t->arg, arg, t->arg_len);
}

static b32 cpl_name_is_raw(const char* a, u32 alen, const char* b, u32 blen) {
    return alen == blen && memcmp(a, b, alen) == 0;
}

static u32 cpl_locate(String text, u32 line, const char* name, u32 len);

u64 completion_files_memory_required(void) {
    return COMPLETION_FILE_SLOTS * (COMPLETION_FILE_BYTES + 64) + KB(64) + 64;
}

b32 completion_files_init(CompletionFiles* files, Arena* arena) {
    memset(files, 0, sizeof(*files));
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        void* block = arena_push(arena, COMPLETION_FILE_BYTES, 64);
        if (!block) return 0;
        arena_init(&files->slot_arena[i], block, COMPLETION_FILE_BYTES, "completion file");
        files->slot_file[i] = INVALID_INDEX;
    }
    void* scratch = arena_push(arena, KB(64), 64);
    if (!scratch) return 0;
    arena_init(&files->scratch, scratch, KB(64), "completion scratch");
    return 1;
}

// The text of an indexed file from disk (kept while the index version
// stays). Files that do not fit read as empty.
static String cpl_read_file(CompletionFiles* f, SearchIndex* x, u32 file) {
    if (!x || file >= x->file_count) return str_make("", 0);
    u32 version = atomic_load_u32(&x->version);
    u32 slot = INVALID_INDEX;
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        if (f->slot_file[i] == file && f->slot_version[i] == version) {
            f->slot_used[i] = ++f->clock;
            return f->slot_text[i];
        }
        // A pinned text is still being read: it stays.
        if (!f->slot_pins[i] && (slot == INVALID_INDEX || f->slot_used[i] < f->slot_used[slot])) slot = i;
    }
    if (slot == INVALID_INDEX) return str_make("", 0);
    arena_reset(&f->slot_arena[slot]);
    f->slot_file[slot] = file;
    f->slot_version[slot] = version;
    f->slot_used[slot] = ++f->clock;
    f->slot_text[slot] = str_make("", 0);
    ArenaMark mark = arena_mark(&f->scratch);
    String text;
    if (platform_read_file(&f->slot_arena[slot], &f->scratch, search_file_path(x, file), &text)) {
        u32 start = text.len >= 3 && (u8)text.data[0] == 0xEF && (u8)text.data[1] == 0xBB && (u8)text.data[2] == 0xBF ? 3 : 0;
        f->slot_text[slot] = str_make(text.data + start, text.len - start);
    }
    arena_restore(mark);
    return f->slot_text[slot];
}

// Keeps (delta 1) or releases (delta -1) the file slot holding `text` while
// it is read across other reads. Texts that are not slots (the document) are
// left alone.
static void cpl_pin(CompletionFiles* f, String text, s32 delta) {
    if (!f || !text.data) return;
    for (u32 i = 0; i < COMPLETION_FILE_SLOTS; ++i) {
        const char* base = (const char*)f->slot_arena[i].base;
        if (base && text.data >= base && text.data < base + f->slot_arena[i].capacity) {
            f->slot_pins[i] = (u32)((s32)f->slot_pins[i] + delta);
            return;
        }
    }
}

// Where an index symbol is declared: its file's text and the name's offset.
// The document stands for its own file; when it no longer has the
// declaration there, the file the index read is asked for.
static b32 cpl_symbol_text(SearchIndex* x, const CompletionSource* src, u32 symbol, String* text, u32* pos) {
    String name = str_make(x->name_chars + x->symbol_name[symbol], x->symbol_name_len[symbol]);
    u32 file = x->symbol_file[symbol];
    u32 line = x->symbol_line[symbol];
    if (file == src->file && src->text) {
        *text = str_make(src->text, src->length);
        *pos = cpl_locate(*text, line, name.data, name.len);
        if (*pos != INVALID_INDEX) return 1;
    }
    if (!src->files || file == INVALID_INDEX) return 0;
    *text = cpl_read_file(src->files, x, file);
    *pos = cpl_locate(*text, line, name.data, name.len);
    return *pos != INVALID_INDEX;
}

static u32 cpl_line_start(String text, u32 line) {
    u32 at = 0;
    for (u32 l = 1; l < line; ++l) {
        const char* nl = (const char*)memchr(text.data + at, '\n', text.len - at);
        if (!nl) return text.len;
        at = (u32)(nl - text.data) + 1;
    }
    return at;
}

static u32 cpl_find_word(String text, u32 from, u32 to, const char* name, u32 len) {
    for (u32 p = from; p + len <= to; ++p) {
        if (text.data[p] != name[0] || memcmp(text.data + p, name, len) != 0) continue;
        if (p > 0 && cpl_ident_char(text.data[p - 1])) continue;
        if (p + len < text.len && cpl_ident_char(text.data[p + len])) continue;
        return p;
    }
    return INVALID_INDEX;
}

// Whether the name at `p` reads like the subject of a declaration (after
// a type, `struct`, `#define`, `Type::` or `~`, also on the line before)
// rather than a use (after '.', '(', '=', ',', ';', '{' ...).
static b32 cpl_declaration_like(String text, u32 p) {
    // First on its line: the return type may end the line before.
    u32 q = p;
    while (q > 0 && char_is_space(text.data[q - 1])) --q;
    if (q == 0) return 1;
    char c = text.data[q - 1];
    if (c == ':') return q >= 2 && text.data[q - 2] == ':'; // Type::name, not `case x:` or `? a : b`
    return cpl_ident_char(c) || c == '*' || c == '&' || c == '>' || c == '~' || c == ']' || c == '^';
}

// Where `name` is declared on (or near) `line` of `text`: on the line
// itself (preferring an occurrence that looks like a declaration), else on
// a line around it that declares it (the file changed since it was indexed).
static u32 cpl_locate(String text, u32 line, const char* name, u32 len) {
    if (!text.len || !len) return INVALID_INDEX;
    if (line == 0) line = 1;
    u32 exact = cpl_line_start(text, line);
    u32 fallback = INVALID_INDEX;
    for (u32 attempt = 0; attempt < 49; ++attempt) {
        if (attempt == 1 && fallback != INVALID_INDEX) return fallback;
        s32 delta = attempt == 0 ? 0 : (attempt & 1) ? (s32)((attempt + 1) / 2) : -(s32)(attempt / 2);
        s64 l = (s64)line + delta;
        if (l < 1) continue;
        u32 start = delta == 0 ? exact : cpl_line_start(text, (u32)l);
        if (start >= text.len) continue;
        const char* nl = (const char*)memchr(text.data + start, '\n', text.len - start);
        u32 end = nl ? (u32)(nl - text.data) : text.len;
        for (u32 from = start;;) {
            u32 p = cpl_find_word(text, from, end, name, len);
            if (p == INVALID_INDEX) break;
            if (cpl_declaration_like(text, p)) return p;
            if (delta == 0 && fallback == INVALID_INDEX) fallback = p;
            from = p + len;
        }
    }
    return fallback;
}

// The start of the statement that holds `pos` (after the previous ';', '{'
// or '}' within a bounded distance).
static u32 cpl_statement_start(String text, u32 pos) {
    u32 limit = pos > 2048 ? pos - 2048 : 0;
    u32 p = pos;
    while (p > limit) {
        char c = text.data[p - 1];
        if (c == ';' || c == '{' || c == '}') break;
        if (c == '\n' && p < text.len && text.data[p] == '#') break;
        --p;
    }
    // A preprocessor line before the declaration is not part of it.
    for (;;) {
        u32 q = p;
        while (q < pos && char_is_space(text.data[q])) ++q;
        if (q < pos && text.data[q] == '#') {
            const char* nl = (const char*)memchr(text.data + q, '\n', pos - q);
            if (!nl) break;
            p = (u32)(nl - text.data) + 1;
            continue;
        }
        break;
    }
    return p;
}

#define CPL_DECL_TOKENS 256

// Parses the declaration that names `pos` (an identifier of `len` bytes) in
// an indexed file's text: `int a, *b;`, `virtual Foo* get() const;`,
// `UPROPERTY() TArray<FItem> Items;`, `typedef Foo Bar;`.
static b32 cpl_decl_at(String text, u32 pos, u32 len, SourceLanguage lang, CompletionDecl* out) {
    u32 start = cpl_statement_start(text, pos);
    CplLex lx;
    cpl_lex_init(&lx, text.data, start, MIN(text.len, pos + len + 4096), lang);
    CplTok t[CPL_DECL_TOKENS];
    u32 n = 0;
    u32 target = INVALID_INDEX;
    u32 depth = 0;
    CplTok tok;
    for (;;) {
        cpl_next(&lx, &tok);
        if (tok.type == CT_EOF) break;
        if (target != INVALID_INDEX && depth == 0 && (cpl_punct(&tok, ';') || cpl_punct(&tok, '{'))) break;
        if (cpl_punct(&tok, '(') || cpl_punct(&tok, '[')) ++depth;
        else if ((cpl_punct(&tok, ')') || cpl_punct(&tok, ']')) && depth) --depth;
        if (n == CPL_DECL_TOKENS) {
            if (target != INVALID_INDEX) break;
            memmove(t, t + 1, sizeof(t[0]) * (CPL_DECL_TOKENS - 1));
            --n;
        }
        if (tok.start == pos) target = n;
        t[n++] = tok;
        if (tok.start > pos && depth == 0 && target == INVALID_INDEX) break;
    }
    if (target == INVALID_INDEX) return 0;
    // Access labels and `typedef` before the declaration.
    u32 s = 0;
    for (;;) {
        if (s + 1 < target && (cpl_tok_is(&lx, &t[s], "public") || cpl_tok_is(&lx, &t[s], "private") ||
                               cpl_tok_is(&lx, &t[s], "protected")) && cpl_punct(&t[s + 1], ':')) {
            s += 2;
            continue;
        }
        if (s < target && cpl_tok_is(&lx, &t[s], "typedef")) {
            ++s;
            continue;
        }
        break;
    }
    CompletionDecl previous;
    memset(&previous, 0, sizeof(previous));
    for (u32 seg = s; seg < n;) {
        u32 k = cpl_segment_end(t, seg, n);
        CompletionDecl d;
        memset(&d, 0, sizeof(d));
        b32 ok = k > seg && cpl_parse_one(&lx, t, seg, k, 0, &previous, &d);
        if (ok && d.name_start == pos) {
            *out = d;
            return 1;
        }
        if (seg <= target && target < k) return 0;
        if (ok) previous = d;
        else memset(&previous, 0, sizeof(previous));
        seg = k + 1;
    }
    return 0;
}

// The type of the declaration that names `pos`. For auto/var, *init
// receives its initializer and out->len is 0.
static b32 cpl_type_before(String text, u32 pos, u32 len, SourceLanguage lang, CplType* out, u32* init_start,
                           u32* init_len) {
    *init_start = *init_len = 0;
    out->len = out->arg_len = 0;
    CompletionDecl d;
    if (!cpl_decl_at(text, pos, len, lang, &d)) return 0;
    if (d.type_len) {
        if (cpl_word(text.data, d.type_start, d.type_len, "void")) return 0;
        cpl_type_set(out, text.data + d.type_start, d.type_len, text.data + d.arg_start, d.arg_len);
        return 1;
    }
    if (!d.init_len) return 0;
    *init_start = d.init_start;
    *init_len = d.init_len;
    return 1;
}

static u32 cpl_find_type(CplResolver* r, const char* name, u32 len, u32 depth);
static b32 cpl_resolve_text(CplResolver* r, String text, u32 start, u32 len, b32 document, CplType* out, u32 depth);
static b32 cpl_type_of_symbol(CplResolver* r, u32 symbol, CplType* out, u32 depth);

// The target of a typedef or using alias symbol, or 0.
static b32 cpl_alias_target(CplResolver* r, u32 symbol, CplType* out) {
    SearchIndex* x = r->x;
    String name = cpl_symbol_name(x, symbol);
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, symbol, &text, &pos)) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos + name.len, MIN(text.len, pos + name.len + 512), r->src->language);
    lx.line_start = 0;
    CplTok t;
    cpl_next(&lx, &t);
    if (cpl_punct(&t, '=')) {
        // using Name = ns::Target<Arg>;  the last top-level name and its first argument.
        out->len = out->arg_len = 0;
        u32 angle = 0;
        for (;;) {
            cpl_next(&lx, &t);
            if (t.type == CT_EOF || cpl_punct(&t, ';')) break;
            if (cpl_punct(&t, '<')) {
                ++angle;
            } else if (cpl_punct(&t, '>')) {
                if (angle) --angle;
            } else if (t.type == CT_IDENT && !cpl_in(text.data, t.start, t.len, &k_qualifiers_set)) {
                if (angle == 0) cpl_type_set(out, text.data + t.start, t.len, 0, 0);
                else if (angle == 1 && !out->arg_len) {
                    out->arg_len = MIN(t.len, (u32)COMPLETION_NAME_CAP - 1);
                    memcpy(out->arg, text.data + t.start, out->arg_len);
                }
            }
        }
        return out->len > 0;
    }
    // typedef Target Name;
    u32 init_start, init_len;
    return cpl_type_before(text, pos, name.len, r->src->language, out, &init_start, &init_len) && out->len &&
           !cpl_name_is_raw(out->name, out->len, name.data, name.len);
}

static b32 cpl_symbol_is(SearchIndex* x, u32 s, const char* name, u32 len) {
    return x->symbol_name_len[s] == len && memcmp(x->name_chars + x->symbol_name[s], name, len) == 0;
}

// A type (or namespace) symbol named `name`: the document's file first,
// then the index's declared names. Aliases are followed.
static u32 cpl_find_type(CplResolver* r, const char* name, u32 len, u32 depth) {
    SearchIndex* x = r->x;
    if (!x || !len || depth > 4 || ++r->steps > CPL_MAX_STEPS) return INVALID_INDEX;
    u32 found = INVALID_INDEX;
    u32 first, count;
    if (cpl_file_range(x, r->src->file, &first, &count)) {
        for (u32 s = first; s < first + count; ++s) {
            u32 kind = x->symbol_kind[s];
            if ((cpl_type_kind(kind) || kind == SYMBOL_TYPEDEF) && cpl_symbol_is(x, s, name, len)) {
                found = s;
                if (cpl_type_kind(kind)) break;
            }
        }
    }
    if (found == INVALID_INDEX) {
        u32 s = search_declared_name(x, name, len);
        if (s != INVALID_INDEX) {
            u32 kind = x->symbol_kind[s];
            if (cpl_type_kind(kind) || kind == SYMBOL_TYPEDEF || kind == SYMBOL_NAMESPACE) found = s;
        }
    }
    if (found != INVALID_INDEX && x->symbol_kind[found] == SYMBOL_TYPEDEF) {
        CplType target;
        memset(&target, 0, sizeof(target));
        if (cpl_alias_target(r, found, &target)) {
            u32 t = cpl_find_type(r, target.name, target.len, depth + 1);
            if (t != INVALID_INDEX) return t;
        }
    }
    return found;
}

// A member named `name` of the type symbol (declared in its body), or
// INVALID_INDEX. Functions are preferred for calls.
static u32 cpl_direct_member(SearchIndex* x, u32 type, const char* name, u32 len, b32 call) {
    u32 first, count;
    if (!cpl_file_range(x, x->symbol_file[type], &first, &count)) return INVALID_INDEX;
    u32 found = INVALID_INDEX;
    for (u32 s = type + 1; s < first + count; ++s) {
        if (x->symbol_parent[s] != type || !cpl_symbol_is(x, s, name, len)) continue;
        u32 kind = x->symbol_kind[s];
        b32 function = kind == SYMBOL_FUNCTION;
        if (found == INVALID_INDEX || (call && function && x->symbol_kind[found] != SYMBOL_FUNCTION) ||
            (!call && !function && x->symbol_kind[found] == SYMBOL_FUNCTION)) {
            found = s;
        }
    }
    return found;
}

// The bases of a class symbol, read from its declaration.
static u32 cpl_bases(CplResolver* r, u32 type, CplType* out, u32 capacity) {
    SearchIndex* x = r->x;
    if (!cpl_class_kind(x->symbol_kind[type])) return 0;
    String name = cpl_symbol_name(x, type);
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, type, &text, &pos)) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, pos + name.len, MIN(text.len, pos + name.len + 2048), r->src->language);
    CplTok t;
    cpl_next(&lx, &t);
    if (cpl_punct(&t, '<')) {
        u32 depth = 1;
        while (depth) {
            cpl_next(&lx, &t);
            if (t.type == CT_EOF) return 0;
            if (cpl_punct(&t, '<')) ++depth;
            else if (cpl_punct(&t, '>')) --depth;
        }
        cpl_next(&lx, &t);
    }
    while (t.type == CT_IDENT && (cpl_word(text.data, t.start, t.len, "final") || cpl_word(text.data, t.start, t.len, "sealed"))) {
        cpl_next(&lx, &t);
    }
    if (!cpl_punct(&t, ':')) return 0;
    u32 n = 0;
    u32 angle = 0;
    u32 last_start = 0, last_len = 0;
    for (;;) {
        cpl_next(&lx, &t);
        b32 end = t.type == CT_EOF || cpl_punct(&t, '{') || cpl_punct(&t, ';') ||
                  (t.type == CT_IDENT && cpl_word(text.data, t.start, t.len, "where"));
        if (end || (angle == 0 && cpl_punct(&t, ','))) {
            if (last_len && n < capacity) {
                cpl_type_set(&out[n], text.data + last_start, last_len, 0, 0);
                ++n;
            }
            last_len = 0;
            if (end) break;
            continue;
        }
        if (cpl_punct(&t, '<')) ++angle;
        else if (cpl_punct(&t, '>') && angle) --angle;
        else if (angle == 0 && t.type == CT_IDENT && !cpl_word(text.data, t.start, t.len, "public") &&
                 !cpl_word(text.data, t.start, t.len, "protected") && !cpl_word(text.data, t.start, t.len, "private") &&
                 !cpl_word(text.data, t.start, t.len, "virtual")) {
            last_start = t.start;
            last_len = t.len;
        }
    }
    return n;
}

// A member of a type (or one of its bases) by name.
static u32 cpl_member(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len, b32 call, u32 depth) {
    if (depth > 4 || ++r->steps > CPL_MAX_STEPS) return INVALID_INDEX;
    u32 t = cpl_find_type(r, type, type_len, 0);
    if (t == INVALID_INDEX) return INVALID_INDEX;
    u32 m = cpl_direct_member(r->x, t, name, len, call);
    if (m != INVALID_INDEX) return m;
    CplType bases[COMPLETION_MAX_BASES];
    u32 n = cpl_bases(r, t, bases, COMPLETION_MAX_BASES);
    for (u32 i = 0; i < n; ++i) {
        m = cpl_member(r, bases[i].name, bases[i].len, name, len, call, depth + 1);
        if (m != INVALID_INDEX) return m;
    }
    return INVALID_INDEX;
}

static b32 cpl_type_of_symbol(CplResolver* r, u32 symbol, CplType* out, u32 depth) {
    SearchIndex* x = r->x;
    if (depth > 6 || ++r->steps > CPL_MAX_STEPS) return 0;
    u32 kind = x->symbol_kind[symbol];
    String name = cpl_symbol_name(x, symbol);
    if (cpl_type_kind(kind) || kind == SYMBOL_NAMESPACE || kind == SYMBOL_TYPEDEF) {
        cpl_type_set(out, name.data, name.len, 0, 0);
        return 1;
    }
    if (kind == SYMBOL_ENUMERATOR) {
        u32 p = cpl_parent(x, symbol, atomic_load_u32(&x->symbol_count));
        if (p == INVALID_INDEX) return 0;
        String parent = cpl_symbol_name(x, p);
        cpl_type_set(out, parent.data, parent.len, 0, 0);
        return 1;
    }
    if (kind != SYMBOL_VARIABLE && kind != SYMBOL_PROPERTY && kind != SYMBOL_FUNCTION) return 0;
    String text;
    u32 pos;
    if (!cpl_symbol_text(x, r->src, symbol, &text, &pos)) return 0;
    u32 init_start, init_len;
    if (!cpl_type_before(text, pos, name.len, r->src->language, out, &init_start, &init_len)) return 0;
    if (out->len) return 1;
    if (!init_len) return 0;
    // Resolving reads other files: this one stays while its chain is read.
    cpl_pin(r->src->files, text, 1);
    b32 resolved = cpl_resolve_text(r, text, init_start, init_len, 0, out, depth + 1);
    cpl_pin(r->src->files, text, -1);
    return resolved;
}

static b32 cpl_name_is(const char* a, u32 alen, const char* b, u32 blen) {
    return alen == blen && memcmp(a, b, alen) == 0;
}

static const CompletionDecl* cpl_find_decl(const CompletionContext* ctx, const char* text, const char* name, u32 len) {
    for (u32 i = ctx->decl_count; i-- > 0;) {
        const CompletionDecl* d = &ctx->decls[i];
        if (cpl_name_is(text + d->name_start, d->name_len, name, len)) return d;
    }
    return 0;
}

static b32 cpl_resolve_chain(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth);

// Whether the document declares a class body named `name` before the caret.
static b32 cpl_doc_class(const CompletionContext* ctx, const char* text, const char* name, u32 len) {
    for (u32 i = 0; i < ctx->class_count; ++i) {
        if (cpl_name_is(text + ctx->classes[i].name_start, ctx->classes[i].name_len, name, len)) return 1;
    }
    return 0;
}

// A member `name` of a class body the document declares (or of its bases).
static const CompletionDecl* cpl_doc_member(const CompletionContext* ctx, const char* text, const char* type,
                                            u32 type_len, const char* name, u32 len, u32 depth) {
    if (depth > 4) return 0;
    for (u32 i = 0; i < ctx->class_count; ++i) {
        const CompletionClass* c = &ctx->classes[i];
        if (!cpl_name_is(text + c->name_start, c->name_len, type, type_len)) continue;
        for (u32 m = c->first; m < c->first + c->count; ++m) {
            const CompletionDecl* d = &ctx->members[m];
            if (cpl_name_is(text + d->name_start, d->name_len, name, len)) return d;
        }
        for (u32 b = 0; b < c->base_count; ++b) {
            const CompletionDecl* d = cpl_doc_member(ctx, text, text + c->base_start[b], c->base_len[b], name, len,
                                                     depth + 1);
            if (d) return d;
        }
    }
    return 0;
}

static b32 cpl_type_of_decl(CplResolver* r, const CompletionDecl* d, CplType* out, u32 depth);

// The type of member `name` of `type`: the document's class bodies first,
// then the index.
static b32 cpl_member_type(CplResolver* r, const char* type, u32 type_len, const char* name, u32 len, b32 call,
                           CplType* out, u32 depth) {
    const CompletionDecl* d = cpl_doc_member(r->ctx, r->src->text, type, type_len, name, len, 0);
    if (d) return cpl_type_of_decl(r, d, out, depth + 1);
    if (!r->x) return 0;
    u32 m = cpl_member(r, type, type_len, name, len, call, 0);
    return m != INVALID_INDEX && cpl_type_of_symbol(r, m, out, depth + 1);
}

static b32 cpl_type_of_decl(CplResolver* r, const CompletionDecl* d, CplType* out, u32 depth) {
    const char* text = r->src->text;
    if (depth > 6 || ++r->steps > CPL_MAX_STEPS) return 0;
    if (d->type_len) {
        cpl_type_set(out, text + d->type_start, d->type_len, text + d->arg_start, d->arg_len);
        return 1;
    }
    if (!d->init_len) return 0;
    CplType range;
    memset(&range, 0, sizeof(range));
    if (!cpl_resolve_text(r, str_make(text, r->src->length), d->init_start, d->init_len, 1, &range, depth + 1)) return 0;
    if (d->range_for) {
        // The element of a container (its template argument) or of an array.
        if (range.arg_len) cpl_type_set(out, range.arg, range.arg_len, 0, 0);
        else cpl_type_set(out, range.name, range.len, 0, 0);
        return 1;
    }
    *out = range;
    return 1;
}

static b32 cpl_smart_pointer(const CplType* t) {
    if (!t->arg_len) return 0;
    for (u32 i = 0; i + 3 <= t->len; ++i) {
        char a = char_lower(t->name[i]), b = char_lower(t->name[i + 1]), c = char_lower(t->name[i + 2]);
        if ((a == 'p' && b == 't' && c == 'r') || (a == 'r' && b == 'e' && c == 'f')) return 1;
    }
    return 0;
}

// The type of a component that starts a chain.
static b32 cpl_resolve_first(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth) {
    const char* name = text.data + chain->start[0];
    u32 len = chain->len[0];
    b32 call = (chain->flags[0] & COMPLETION_CHAIN_CALL) != 0;
    const CompletionContext* ctx = r->ctx;
    const char* doc = r->src->text;
    if (chain->constructed) {
        cpl_type_set(out, name, len, 0, 0);
        return 1;
    }
    if (document && (cpl_word(name, 0, len, "this") || cpl_word(name, 0, len, "base"))) {
        if (!ctx->class_len) return 0;
        if (cpl_word(name, 0, len, "base")) {
            if (ctx->base_count) {
                cpl_type_set(out, doc + ctx->base_start[0], ctx->base_len[0], 0, 0);
                return 1;
            }
            u32 t = cpl_find_type(r, doc + ctx->class_start, ctx->class_len, 0);
            CplType bases[COMPLETION_MAX_BASES];
            if (t == INVALID_INDEX || !cpl_bases(r, t, bases, COMPLETION_MAX_BASES)) return 0;
            *out = bases[0];
            return 1;
        }
        cpl_type_set(out, doc + ctx->class_start, ctx->class_len, 0, 0);
        return 1;
    }
    if (document) {
        const CompletionDecl* d = cpl_find_decl(ctx, doc, name, len);
        if (d) return cpl_type_of_decl(r, d, out, depth + 1);
    }
    if (document && ctx->class_len &&
        cpl_member_type(r, doc + ctx->class_start, ctx->class_len, name, len, call, out, depth)) {
        return 1;
    }
    if ((!call || chain->sep[0] == COMPLETION_ACCESS_SCOPE || chain->constructed) && cpl_doc_class(ctx, doc, name, len)) {
        cpl_type_set(out, name, len, 0, 0);
        return 1;
    }
    if (!r->x) return 0;
    if (!call || chain->sep[0] == COMPLETION_ACCESS_SCOPE) {
        u32 t = cpl_find_type(r, name, len, 0);
        if (t != INVALID_INDEX) {
            String n = cpl_symbol_name(r->x, t);
            cpl_type_set(out, n.data, n.len, 0, 0);
            return 1;
        }
    }
    // Variables of the document's own file, then any declared name.
    u32 first, count;
    if (cpl_file_range(r->x, r->src->file, &first, &count)) {
        for (u32 s = first; s < first + count; ++s) {
            u32 kind = r->x->symbol_kind[s];
            if ((kind == SYMBOL_VARIABLE || kind == SYMBOL_FUNCTION || kind == SYMBOL_PROPERTY) &&
                cpl_symbol_is(r->x, s, name, len) && cpl_parent(r->x, s, atomic_load_u32(&r->x->symbol_count)) == INVALID_INDEX) {
                if (cpl_type_of_symbol(r, s, out, depth + 1)) return 1;
            }
        }
    }
    // Any declared name: a function's return type, a variable's type, Type(...).
    u32 s = search_declared_name(r->x, name, len);
    if (s != INVALID_INDEX && cpl_type_of_symbol(r, s, out, depth + 1)) return 1;
    // Cast<T>(x), make_unique<T>(), static_cast<T*>(p): a T.
    if (call && chain->arg_len[0]) {
        cpl_type_set(out, text.data + chain->arg_start[0], chain->arg_len[0], 0, 0);
        return 1;
    }
    return 0;
}

static b32 cpl_resolve_chain(CplResolver* r, String text, const CompletionChain* chain, b32 document, CplType* out,
                             u32 depth) {
    if (!chain->count || depth > 8) return 0;
    CplType type;
    memset(&type, 0, sizeof(type));
    if (!cpl_resolve_first(r, text, chain, document, &type, depth)) return 0;
    for (u32 i = 0;; ++i) {
        if (chain->flags[i] & COMPLETION_CHAIN_INDEX) {
            if (type.arg_len) cpl_type_set(&type, type.arg, type.arg_len, 0, 0);
            else type.arg_len = 0;
        }
        if (chain->arrow[i] && cpl_smart_pointer(&type)) cpl_type_set(&type, type.arg, type.arg_len, 0, 0);
        if (i + 1 >= chain->count) break;
        const char* name = text.data + chain->start[i + 1];
        u32 len = chain->len[i + 1];
        b32 call = (chain->flags[i + 1] & COMPLETION_CHAIN_CALL) != 0;
        CplType next;
        memset(&next, 0, sizeof(next));
        b32 found = cpl_member_type(r, type.name, type.len, name, len, call, &next, depth);
        if (!found && chain->sep[i] == COMPLETION_ACCESS_SCOPE) {
            // Namespace::Type
            u32 t = r->x ? cpl_find_type(r, name, len, 0) : INVALID_INDEX;
            if (t != INVALID_INDEX) {
                String n = cpl_symbol_name(r->x, t);
                cpl_type_set(&next, n.data, n.len, 0, 0);
                found = 1;
            } else if (cpl_doc_class(r->ctx, r->src->text, name, len)) {
                cpl_type_set(&next, name, len, 0, 0);
                found = 1;
            }
        }
        if (!found && call && chain->arg_len[i + 1]) {
            // ...->Get<T>(): a T.
            cpl_type_set(&next, text.data + chain->arg_start[i + 1], chain->arg_len[i + 1], 0, 0);
            found = 1;
        }
        if (!found) return 0;
        type = next;
    }
    *out = type;
    return 1;
}

// Resolves an expression like an initializer: `new Foo(...)`, `make()`,
// `a.b->c`, `static_cast<T*>(p)`.
static b32 cpl_resolve_text(CplResolver* r, String text, u32 start, u32 len, b32 document, CplType* out, u32 depth) {
    if (depth > 8 || ++r->steps > CPL_MAX_STEPS) return 0;
    CplLex lx;
    cpl_lex_init(&lx, text.data, start, MIN(start + len, text.len), r->src->language);
    CplTok t[CPL_DECL_TOKENS];
    u32 n = 0;
    CplTok tok;
    while (n < CPL_DECL_TOKENS) {
        cpl_next(&lx, &tok);
        if (tok.type == CT_EOF) break;
        t[n++] = tok;
    }
    if (!n) return 0;
    u32 i = 0;
    b32 constructed = 0;
    if (cpl_tok_is(&lx, &t[0], "new")) {
        constructed = 1;
        ++i;
    }
    while (i < n && cpl_punct(&t[i], '*')) ++i;   // *it
    if (i >= n) return 0;                          // `new;`, `*;`: no expression
    // The primary expression: up to where the postfix chain ends.
    u32 end = i;
    u32 depth_p = 0;
    for (u32 k = i; k < n; ++k) {
        const CplTok* x = &t[k];
        if (cpl_punct(x, '(') || cpl_punct(x, '[') || cpl_punct(x, '<')) {
            char open = x->c;
            char close = open == '(' ? ')' : open == '[' ? ']' : '>';
            u32 m = cpl_match_forward(t, k, n, open, close);
            if (m == INVALID_INDEX) break;
            k = m;
            end = k;
            (void)depth_p;
            continue;
        }
        if (x->type == CT_IDENT || cpl_punct(x, '.') || (x->type == CT_PUNCT && (x->c == CPL_ARROW || x->c == CPL_SCOPE))) {
            end = k;
            continue;
        }
        break;
    }
    CompletionChain chain;
    cpl_chain_backward(&lx, t, i, end, &chain);
    if (!chain.count) return 0;
    if (constructed) chain.constructed = chain.count == 1;
    if (constructed && chain.count > 1) {
        // new ns::Foo(...)
        cpl_type_set(out, text.data + chain.start[chain.count - 1], chain.len[chain.count - 1], 0, 0);
        return 1;
    }
    // static_cast<T>(x), dynamic_cast<T>(x): a T.
    if (chain.count == 1 && chain.arg_len[0] &&
        (cpl_word(text.data, chain.start[0], chain.len[0], "static_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "dynamic_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "reinterpret_cast") ||
         cpl_word(text.data, chain.start[0], chain.len[0], "const_cast"))) {
        cpl_type_set(out, text.data + chain.arg_start[0], chain.arg_len[0], 0, 0);
        return 1;
    }
    return cpl_resolve_chain(r, text, &chain, document, out, depth + 1);
}

// ---------------------------------------------------------------------------
