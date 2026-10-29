// completion_items.cpp - Ranking the items of a list, and namespaces in C# using directives.
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// Items

#define CPL_BONUS_LOCAL 300
#define CPL_BONUS_MEMBER 250
#define CPL_BONUS_BASE_MEMBER 230
#define CPL_BONUS_FILE 100
#define CPL_BONUS_KEYWORD 80
#define CPL_BONUS_WORD 60

static s32 cpl_compare(const CompletionItem* a, const CompletionItem* b) {
    if (a->score != b->score) return a->score > b->score ? -1 : 1;
    s32 c = str_cmp_nocase(str_make(a->name, a->name_len), str_make(b->name, b->name_len));
    if (c) return c;
    u32 n = MIN(a->name_len, b->name_len);
    s32 d = memcmp(a->name, b->name, n);
    if (d) return d;
    return a->name_len < b->name_len ? -1 : a->name_len > b->name_len ? 1 : 0;
}

static void cpl_find_worst(CompletionSession* s) {
    u32 worst = 0;
    for (u32 i = 1; i < s->count; ++i) {
        if (cpl_compare(&s->items[i], &s->items[worst]) > 0) worst = i;
    }
    s->worst = worst;
}

struct CplCandidate {
    const char* name;
    u32 len;
    s32 score;
    u8  kind;
    u32 symbol;
    u32 file;
    u32 line;
    u32 decl;
    const char* detail;
    u32 detail_len;
};

// Adds a candidate (the best of equally named ones stays). Returns the item
// or 0.
static CompletionItem* cpl_insert(CompletionSession* s, const CplCandidate* c) {
    if (c->len == 0 || c->len >= COMPLETION_NAME_CAP) return 0;
    CompletionItem probe;
    probe.score = c->score;
    memcpy(probe.name, c->name, c->len);
    probe.name_len = c->len;
    b32 full = s->count == COMPLETION_MAX_ITEMS;
    u32 hash = cpl_hash(c->name, c->len);
    for (u32 i = 0; i < s->count; ++i) {
        CompletionItem* it = &s->items[i];
        if (it->hash != hash || it->name_len != c->len || memcmp(it->name, c->name, c->len) != 0) continue;
        // The same name: the better declaration describes it; a document
        // word only adds its score to a symbol.
        b32 better = c->score > it->score;
        b32 described = it->kind == COMPLETION_KIND_WORD && c->kind != COMPLETION_KIND_WORD;
        if (!better && !described) return it;
        if (better) {
            it->score = c->score;
            it->bonus = c->score - completion_match(s->prefix, s->lower, s->prefix_len, c->name, c->len);
        }
        if (c->kind != COMPLETION_KIND_WORD && (described || better)) {
            it->kind = c->kind;
            it->symbol = c->symbol;
            it->file = c->file;
            it->line = c->line;
            it->decl = c->decl;
            it->detail_len = MIN(c->detail_len, (u32)COMPLETION_DETAIL_CAP - 1);
            if (it->detail_len) memcpy(it->detail, c->detail, it->detail_len);
        }
        s->sorted = 0;
        ++s->version;
        if (full) cpl_find_worst(s);
        return it;
    }
    u32 slot;
    if (full) {
        if (cpl_compare(&probe, &s->items[s->worst]) >= 0) return 0;
        slot = s->worst;
    } else {
        slot = s->count++;
    }
    CompletionItem* it = &s->items[slot];
    memcpy(it->name, c->name, c->len);
    it->name[c->len] = 0;
    it->name_len = c->len;
    it->detail_len = MIN(c->detail_len, (u32)COMPLETION_DETAIL_CAP - 1);
    if (it->detail_len) memcpy(it->detail, c->detail, it->detail_len);
    it->detail[it->detail_len] = 0;
    it->score = c->score;
    it->bonus = c->score - completion_match(s->prefix, s->lower, s->prefix_len, c->name, c->len);
    it->hash = hash;
    it->symbol = c->symbol;
    it->file = c->file;
    it->line = c->line;
    it->decl = c->decl;
    it->kind = c->kind;
    s->sorted = 0;
    ++s->version;
    if (s->count == COMPLETION_MAX_ITEMS) cpl_find_worst(s);
    return it;
}

// Cheap rejection before a candidate is built: it cannot beat the worst item.
static b32 cpl_hopeless(const CompletionSession* s, s32 score) {
    return s->count == COMPLETION_MAX_ITEMS && score < s->items[s->worst].score;
}

static void cpl_sort(CompletionSession* s) {
    if (s->sorted) return;
    for (u32 i = 0; i < s->count; ++i) s->order[i] = i;
    for (u32 i = 1; i < s->count; ++i) {
        u32 v = s->order[i];
        u32 j = i;
        while (j > 0 && cpl_compare(&s->items[v], &s->items[s->order[j - 1]]) < 0) {
            s->order[j] = s->order[j - 1];
            --j;
        }
        s->order[j] = v;
    }
    s->sorted = 1;
}

const CompletionItem* completion_item(CompletionSession* s, u32 i) {
    cpl_sort(s);
    return i < s->count ? &s->items[s->order[i]] : 0;
}

static s32 cpl_score(const CompletionSession* s, const char* name, u32 len) {
    return completion_match(s->prefix, s->lower, s->prefix_len, name, len);
}

static b32 cpl_quick_reject(const CompletionSession* s, const char* name, u32 len) {
    if (!s->prefix_len) return 0;
    if (len < s->prefix_len) return 1;
    return (s->prefix_mask & ~cpl_mask(name, len)) != 0;
}

// Which listed scope a parent name is, or -1.
static s32 cpl_scope_of(const CompletionSession* s, const char* name, u32 len) {
    if (!s->scope_count) return -1;
    u32 hash = cpl_hash(name, len);
    for (u32 i = 0; i < s->scope_count; ++i) {
        if (s->scope_hash[i] == hash && cpl_name_is(s->scope[i], s->scope_len[i], name, len)) return (s32)i;
    }
    return -1;
}

static void cpl_add_scope(CompletionSession* s, const char* name, u32 len, u32 symbol) {
    if (!len || len >= COMPLETION_NAME_CAP || s->scope_count >= COMPLETION_MAX_SCOPES) return;
    if (cpl_scope_of(s, name, len) >= 0) return;
    u32 i = s->scope_count++;
    memcpy(s->scope[i], name, len);
    s->scope_len[i] = len;
    s->scope_hash[i] = cpl_hash(name, len);
    s->scope_symbol[i] = symbol;
}

// Adds a type (by the name it is declared with, through aliases), then its
// bases breadth first.
static void cpl_add_type_scopes(CplResolver* r, const char* name, u32 len) {
    CompletionSession* s = r->s;
    u32 begin = s->scope_count;
    u32 t = r->x ? cpl_find_type(r, name, len, 0) : INVALID_INDEX;
    if (t != INVALID_INDEX) {
        String real = cpl_symbol_name(r->x, t);
        cpl_add_scope(s, real.data, real.len, t);
    } else {
        cpl_add_scope(s, name, len, INVALID_INDEX);
    }
    if (s->scope_count == begin) return;
    const CompletionContext* ctx = r->ctx;
    const char* text = r->src->text;
    for (u32 i = begin; i < s->scope_count; ++i) {
        // Bases of the class bodies the document declares ...
        for (u32 k = 0; k < ctx->class_count; ++k) {
            const CompletionClass* c = &ctx->classes[k];
            if (!cpl_name_is(text + c->name_start, c->name_len, s->scope[i], s->scope_len[i])) continue;
            for (u32 b = 0; b < c->base_count; ++b) {
                cpl_add_scope(s, text + c->base_start[b], c->base_len[b], INVALID_INDEX);
            }
        }
        // ... and of the index's.
        if (!r->x) continue;
        u32 scope = s->scope_symbol[i];
        if (scope == INVALID_INDEX) scope = s->scope_symbol[i] = cpl_find_type(r, s->scope[i], s->scope_len[i], 0);
        if (scope == INVALID_INDEX) continue;
        CplType bases[COMPLETION_MAX_BASES];
        u32 n = cpl_bases(r, scope, bases, COMPLETION_MAX_BASES);
        for (u32 b = 0; b < n; ++b) cpl_add_scope(s, bases[b].name, bases[b].len, INVALID_INDEX);
    }
}

static String cpl_kind_detail(u32 kind) {
    switch (kind) {
    case COMPLETION_KIND_KEYWORD: return STR("keyword");
    case COMPLETION_KIND_PARAMETER: return STR("parameter");
    case COMPLETION_KIND_LOCAL: return STR("local");
    default: return str_make("", 0);
    }
}

// ---------------------------------------------------------------------------
// Namespaces in a C# using directive.

// Whether the word at `word_start` is the namespace of a using directive:
// `using A.B.wo`, `global using wo`, `using static A.wo`, `using X = A.wo`.
// The namespace typed before the word ("A.B") goes into s->qualifier.
static b32 cpl_using_directive(CompletionSession* s, const char* text, u32 word_start) {
    u32 p = word_start;
    u32 parts_start[COMPLETION_MAX_CHAIN], parts_len[COMPLETION_MAX_CHAIN];
    u32 parts = 0;
    for (;;) {
        while (p > 0 && (text[p - 1] == ' ' || text[p - 1] == '\t')) --p;
        if (p == 0 || text[p - 1] != '.') break;
        --p;
        while (p > 0 && (text[p - 1] == ' ' || text[p - 1] == '\t')) --p;
        u32 end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        if (p == end || !cpl_ident_start(text[p]) || parts == COMPLETION_MAX_CHAIN) return 0;
        parts_start[parts] = p;
        parts_len[parts] = end - p;
        ++parts;
    }
    // The keyword before the name (an alias's `=` comes after `using X`).
    b32 alias = 0;
    while (p > 0 && char_is_space(text[p - 1])) --p;
    if (p > 0 && text[p - 1] == '=') {
        --p;
        while (p > 0 && char_is_space(text[p - 1])) --p;
        u32 end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        if (p == end) return 0;
        while (p > 0 && char_is_space(text[p - 1])) --p;
        alias = 1;
    }
    u32 end = p;
    while (p > 0 && cpl_ident_char(text[p - 1])) --p;
    String word = str_make(text + p, end - p);
    b32 is_static = word == STR("static") && !alias;
    if (is_static) {
        while (p > 0 && char_is_space(text[p - 1])) --p;
        end = p;
        while (p > 0 && cpl_ident_char(text[p - 1])) --p;
        word = str_make(text + p, end - p);
    }
    if (word != STR("using")) return 0;
    // The directive starts a line or follows another declaration (or
    // `global`).
    u32 q = p;
    while (q > 0 && (text[q - 1] == ' ' || text[q - 1] == '\t')) --q;
    b32 starts = q == 0 || text[q - 1] == '\n' || text[q - 1] == '\r' || text[q - 1] == ';' || text[q - 1] == '{' ||
                 text[q - 1] == '}';
    if (!starts) {
        u32 global_end = q;
        while (q > 0 && cpl_ident_char(text[q - 1])) --q;
        starts = str_make(text + q, global_end - q) == STR("global");
    }
    if (!starts) return 0;
    // "A.B": the parts were found last first.
    u32 len = 0;
    for (u32 i = parts; i-- > 0;) {
        if (len + parts_len[i] + 1 >= COMPLETION_NAME_CAP) return 0;
        if (len) s->qualifier[len++] = '.';
        memcpy(s->qualifier + len, text + parts_start[i], parts_len[i]);
        len += parts_len[i];
    }
    s->qualifier[len] = 0;
    s->qualifier_len = len;
    s->using_keywords = !parts && !alias && !is_static;
    s->namespace_access = is_static;
    return 1;
}

// A namespace's next part under the qualifier.
static void cpl_add_namespace_item(CompletionSession* s, const char* name, u32 len) {
    if (cpl_quick_reject(s, name, len)) return;
    s32 score = cpl_score(s, name, len);
    if (score < 0 || cpl_hopeless(s, score)) return;
    CplCandidate c;
    c.name = name;
    c.len = len;
    c.score = score;
    c.kind = SYMBOL_NAMESPACE;
    c.symbol = c.file = c.decl = INVALID_INDEX;
    c.line = 0;
    c.detail = "namespace";
    c.detail_len = 9;
    cpl_insert(s, &c);
}

// `full` is a namespace ("System.Collections.Generic"): under the
// qualifier ("System"), its next part ("Collections") is an item.
static void cpl_add_namespace_under(CompletionSession* s, const char* full, u32 len) {
    u32 q = s->qualifier_len;
    if (q) {
        if (len <= q + 1 || full[q] != '.' || memcmp(full, s->qualifier, q) != 0) return;
        full += q + 1;
        len -= q + 1;
    }
    u32 part = 0;
    while (part < len && full[part] != '.') ++part;
    if (part) cpl_add_namespace_item(s, full, part);
}

// The reference assemblies' namespaces under the qualifier.
static void cpl_add_namespaces(CompletionSession* s) {
    const DotnetNamespaces* ns = s->source.namespaces;
    if (!ns) return;
    u32 q = s->qualifier_len;
    for (u32 i = 0; i < ns->count; ++i) {
        // Every parent is in the set too: the children of the qualifier
        // are the names whose parent it is.
        if (ns->parent_len[i] != q) continue;
        String name = dotnet_namespace(ns, i);
        if (q && memcmp(name.data, s->qualifier, q) != 0) continue;
        cpl_add_namespace_under(s, name.data, name.len);
    }
}

// An index symbol in a using directive: the namespaces the solution's C#
// files declare (`namespace A.B;`, or `namespace B` inside `namespace A`).
static void cpl_consider_namespace(CompletionSession* s, u32 sym, u32 published) {
    SearchIndex* x = s->index;
    if (x->symbol_kind[sym] != SYMBOL_NAMESPACE || !search_symbol_alive(x, sym)) return;
    if (!str_ends_with_nocase(search_file_name(x, x->symbol_file[sym]), STR(".cs"))) return;
    // The full name, from the outermost namespace in.
    u32 chain[8];
    u32 depth = 0;
    for (u32 at = sym; at != INVALID_INDEX && depth < ARRAY_COUNT(chain); at = cpl_parent(x, at, published)) {
        if (x->symbol_kind[at] != SYMBOL_NAMESPACE) return;
        chain[depth++] = at;
    }
    char full[COMPLETION_NAME_CAP];
    u32 len = 0;
    for (u32 i = depth; i-- > 0;) {
        String name = cpl_symbol_name(x, chain[i]);
        if (len && len + 1 < sizeof(full)) full[len++] = '.';
        for (u32 k = 0; k < name.len && len + 1 < sizeof(full); ++k) {
            if (!char_is_space(name.data[k])) full[len++] = name.data[k];
        }
    }
    cpl_add_namespace_under(s, full, len);
}

// ---------------------------------------------------------------------------
