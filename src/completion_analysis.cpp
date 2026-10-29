// completion_analysis.cpp - Analysis: what the document says up to the caret (completion_analyze).
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// Analysis

#define CPL_STMT_TOKENS 512
#define CPL_MAX_DEPTH 64
#define CPL_MAX_OPEN 64

enum CplScopeKind : u8 {
    SC_FILE = 0,
    SC_NAMESPACE,
    SC_CLASS,
    SC_ENUM,
    SC_FUNCTION,
    SC_BLOCK,     // code inside a function
    SC_INIT,      // a braced initializer outside functions
    SC_PROPERTY,  // a C# property's accessors
};

struct CplScope {
    u8  kind;
    u8  expression;    // opened inside a statement (lambda, initializer): restores it when closed
    u32 decl_mark;     // decls declared before it
    u32 stmt_base;     // where its statements start in the token buffer
    u32 open_base;
    u32 class_start, class_len;  // CLASS: its name; FUNCTION: the class of `Class::name`
    u32 function_start, function_len;
    u32 base_count;
    u32 base_start[COMPLETION_MAX_BASES];
    u32 base_len[COMPLETION_MAX_BASES];
};

struct CplOpen {
    u32 tok;       // index of the '(' or '[' token
    u32 commas;
    char c;
};

struct CplAnalyzer {
    CplLex lx;
    CompletionContext* out;
    CplScope scopes[CPL_MAX_DEPTH];
    u32 depth;            // scopes in use (scopes[0] is the file)
    u32 overflow;         // braces beyond CPL_MAX_DEPTH
    CplTok stmt[CPL_STMT_TOKENS];
    u32 n;
    b32 stmt_full;
    CplOpen open[CPL_MAX_OPEN];
    u32 open_n;
    u32 open_lost;        // parentheses beyond CPL_MAX_OPEN
};

static CplScope* cpl_top(CplAnalyzer* an) {
    return &an->scopes[an->depth - 1];
}

static b32 cpl_code_scope(u8 kind) {
    return kind == SC_FUNCTION || kind == SC_BLOCK;
}

static void cpl_stmt_reset(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    an->n = top->stmt_base;
    an->open_n = top->open_base;
    an->open_lost = 0;
    an->stmt_full = 0;
}

// Finds the token matching the bracket at `i` (forward) within [i, end).
static u32 cpl_match_forward(const CplTok* t, u32 i, u32 end, char open, char close) {
    u32 depth = 0;
    for (u32 k = i; k < end; ++k) {
        if (cpl_punct(&t[k], open)) ++depth;
        else if (cpl_punct(&t[k], close) && --depth == 0) return k;
    }
    return INVALID_INDEX;
}

static u32 cpl_match_backward(const CplTok* t, u32 i, u32 begin, char open, char close) {
    u32 depth = 0;
    for (u32 k = i + 1; k-- > begin;) {
        if (cpl_punct(&t[k], close)) ++depth;
        else if (cpl_punct(&t[k], open) && --depth == 0) return k;
        if (k == begin) break;
    }
    return INVALID_INDEX;
}

static void cpl_add_decl(CplAnalyzer* an, const CompletionDecl* d) {
    CompletionContext* out = an->out;
    if (out->decl_count >= COMPLETION_MAX_DECLS) {
        out->decls_truncated = 1;
        return;
    }
    out->decls[out->decl_count++] = *d;
}

// Parses one declaration (a statement segment or a parameter) in tokens
// [s, e). `previous` holds the type of the segment before a comma, for
// `int a, b;`. Returns 1 and fills *d when it declares a name.
static b32 cpl_parse_one(const CplLex* lx, const CplTok* t, u32 s, u32 e, b32 parameters,
                         const CompletionDecl* previous, CompletionDecl* d) {
    const char* text = lx->text;
    memset(d, 0, sizeof(*d));
    u32 i = s;
    b32 continued = previous && previous->name_len;
    if (!continued) {
        u32 first = s;
        for (u32 tries = 0; tries < 3; ++tries) {
            // Attributes, annotation macros and qualifiers.
            for (;;) {
                if (i < e && cpl_punct(&t[i], '[')) {
                    u32 close = cpl_match_forward(t, i, e, '[', ']');
                    if (close == INVALID_INDEX) return 0;
                    i = close + 1;
                    continue;
                }
                if (i + 1 < e && t[i].type == CT_IDENT && cpl_punct(&t[i + 1], '(') && i == s) {
                    // UPROPERTY(...) int x;  alignas(16) float v[4];
                    u32 close = cpl_match_forward(t, i + 1, e, '(', ')');
                    if (close == INVALID_INDEX || close + 1 >= e || t[close + 1].type != CT_IDENT) return 0;
                    i = close + 1;
                    s = first = i;
                    continue;
                }
                if (i < e && cpl_tok_in(&t[i], &k_qualifiers_set)) {
                    if (cpl_tok_is(lx, &t[i], "__declspec") && i + 1 < e && cpl_punct(&t[i + 1], '(')) {
                        u32 close = cpl_match_forward(t, i + 1, e, '(', ')');
                        if (close == INVALID_INDEX) return 0;
                        i = close + 1;
                        continue;
                    }
                    ++i;
                    continue;
                }
                if (i < e && cpl_tok_is(lx, &t[i], "template") && i + 1 < e && cpl_punct(&t[i + 1], '<')) {
                    u32 close = cpl_match_forward(t, i + 1, e, '<', '>');
                    if (close == INVALID_INDEX) return 0;
                    i = close + 1;
                    continue;
                }
                break;
            }
            if (i < e && t[i].type == CT_PUNCT && t[i].c == CPL_SCOPE) ++i; // ::Type
            if (i >= e || t[i].type != CT_IDENT) return 0;
            if (cpl_tok_in(&t[i], &k_not_types_set) &&
                !cpl_tok_is(lx, &t[i], "void")) {
                return 0;
            }
            d->decl_start = t[first].start;
            u32 type = i++;
            // Qualified names, template arguments and multi-word builtin types.
            for (;;) {
                if (i + 1 < e && t[i].type == CT_PUNCT && t[i].c == CPL_SCOPE && t[i + 1].type == CT_IDENT) {
                    type = i + 1;
                    i += 2;
                    continue;
                }
                if (i < e && cpl_punct(&t[i], '<')) {
                    u32 close = cpl_match_forward(t, i, e, '<', '>');
                    if (close == INVALID_INDEX) return 0;
                    // The first argument's name (the last identifier before ',' or '>').
                    u32 depth = 0;
                    for (u32 k = i + 1; k < close; ++k) {
                        if (cpl_punct(&t[k], '<') || cpl_punct(&t[k], '(')) ++depth;
                        else if (cpl_punct(&t[k], '>') || cpl_punct(&t[k], ')')) --depth;
                        else if (depth == 0 && cpl_punct(&t[k], ',')) break;
                        else if (depth == 0 && t[k].type == CT_IDENT &&
                                 !cpl_tok_in(&t[k], &k_qualifiers_set) &&
                                 !cpl_tok_in(&t[k], &k_declarator_words_set)) {
                            d->arg_start = t[k].start;
                            d->arg_len = t[k].len;
                        }
                    }
                    i = close + 1;
                    continue;
                }
                if (i < e && cpl_tok_in(&t[type], &k_builtin_types_set) &&
                    cpl_tok_in(&t[i], &k_builtin_types_set)) {
                    type = i++;
                    continue;
                }
                break;
            }
            if (cpl_is_auto(text, &t[type])) {
                d->type_start = d->type_len = 0;
            } else {
                d->type_start = t[type].start;
                d->type_len = t[type].len;
            }
            // Declarators.
            while (i < e && (cpl_punct(&t[i], '*') || cpl_punct(&t[i], '&') || cpl_punct(&t[i], '^') ||
                             cpl_punct(&t[i], '?') ||
                             cpl_tok_in(&t[i], &k_declarator_words_set))) {
                ++i;
            }
            while (i + 1 < e && cpl_punct(&t[i], '[') && cpl_punct(&t[i + 1], ']')) i += 2; // C# int[]
            if (i < e && t[i].type == CT_IDENT && !cpl_tok_keyword(&t[i], lx->lang)) break;
            // `MACRO Type name`: try again after the first word.
            i = first = s + tries + 1;
            if (i >= e) return 0;
            memset(d, 0, sizeof(*d));
        }
    } else {
        d->type_start = previous->type_start;
        d->type_len = previous->type_len;
        d->arg_start = previous->arg_start;
        d->arg_len = previous->arg_len;
        d->decl_start = previous->decl_start;
        while (i < e && (cpl_punct(&t[i], '*') || cpl_punct(&t[i], '&') || cpl_punct(&t[i], '^') ||
                         cpl_tok_in(&t[i], &k_declarator_words_set))) {
            ++i;
        }
    }
    if (i >= e || t[i].type != CT_IDENT || cpl_tok_keyword(&t[i], lx->lang)) return 0;
    u32 name = i++;
    if (i < e) {
        const CplTok* after = &t[i];
        b32 ok = cpl_punct(after, '=') || cpl_punct(after, ';') || cpl_punct(after, ',') || cpl_punct(after, '[') ||
                 cpl_punct(after, '(') || cpl_punct(after, '{') || cpl_punct(after, ':') || cpl_punct(after, ')') ||
                 cpl_tok_is(lx, after, "in");
        if (!ok) return 0;
        if (cpl_punct(after, '(')) {
            d->kind = SYMBOL_FUNCTION; // the caller decides what a name with parentheses is
        }
        if (cpl_punct(after, '=') && !(i + 1 < e && cpl_punct(&t[i + 1], '>'))) {
            if (i + 1 < e) {
                d->init_start = t[i + 1].start;
                d->init_len = t[e - 1].start + t[e - 1].len - d->init_start;
            }
        } else if ((cpl_punct(after, ':') && parameters) || cpl_tok_is(lx, after, "in")) {
            if (i + 1 < e) {
                d->init_start = t[i + 1].start;
                d->init_len = t[e - 1].start + t[e - 1].len - d->init_start;
                d->range_for = 1;
            }
        }
    }
    d->name_start = t[name].start;
    d->name_len = t[name].len;
    d->line = t[name].line;
    if (!d->decl_start) d->decl_start = t[s < e ? s : name].start;
    return 1;
}

// The end of the declaration segment starting at `s`: the next comma or
// semicolon outside brackets and template arguments, or `e`.
static u32 cpl_segment_end(const CplTok* t, u32 s, u32 e) {
    u32 nest = 0;
    u32 angle = 0;
    for (u32 k = s; k < e; ++k) {
        const CplTok* x = &t[k];
        if (cpl_punct(x, '(') || cpl_punct(x, '[') || cpl_punct(x, '{')) ++nest;
        else if ((cpl_punct(x, ')') || cpl_punct(x, ']') || cpl_punct(x, '}')) && nest) --nest;
        else if (cpl_punct(x, '<') && k > s && t[k - 1].type == CT_IDENT) ++angle;
        else if (cpl_punct(x, '>') && angle) --angle;
        else if (nest == 0 && angle == 0 && (cpl_punct(x, ',') || cpl_punct(x, ';'))) return k;
    }
    return e;
}

enum CplDeclMode {
    CPL_DECL_STATEMENT = 0,   // `int a = 1, *b;`
    CPL_DECL_PARAMETERS,      // `(int a, Foo& b)`, `for (int i = 0; ...)`, `catch (E& e)`
    CPL_DECL_CONDITION,       // `if (Foo* f = get())`: only names with initializers
};

// Adds the declarations of tokens [s, e).
static void cpl_parse_declarations(CplAnalyzer* an, u32 s, u32 e, u32 mode, u8 kind, u16 depth) {
    const CplTok* t = an->stmt;
    b32 parameters = mode != CPL_DECL_STATEMENT;
    CompletionDecl previous;
    memset(&previous, 0, sizeof(previous));
    for (u32 seg = s; seg < e;) {
        u32 k = cpl_segment_end(t, seg, e);
        if (k > seg) {
            CompletionDecl d;
            if (cpl_parse_one(&an->lx, t, seg, k, parameters, parameters ? 0 : &previous, &d) &&
                (mode != CPL_DECL_CONDITION || (d.init_len && !d.range_for))) {
                if (d.kind == SYMBOL_FUNCTION) {
                    // In code `Foo f(1);` constructs a variable; elsewhere it declares a function.
                    d.kind = cpl_code_scope(cpl_top(an)->kind) || parameters ? kind : (u8)SYMBOL_FUNCTION;
                } else {
                    d.kind = kind;
                }
                d.depth = depth;
                cpl_add_decl(an, &d);
                previous = d;
            } else if (!parameters) {
                if (seg == s) return; // not a declaration statement
                memset(&previous, 0, sizeof(previous));
            }
        }
        if (k < e && cpl_punct(&t[k], ';')) memset(&previous, 0, sizeof(previous));
        seg = k + 1;
    }
}

// How a control statement's group declares: `if (Foo* f = get())` only
// with an initializer, `for (int i = 0; ...)`, `catch (E& e)` always.
static u32 cpl_group_mode(const CplLex* lx, const CplTok* t, u32 open, u32 s) {
    if (open > s && (cpl_tok_is(lx, &t[open - 1], "if") || cpl_tok_is(lx, &t[open - 1], "while") ||
                     cpl_tok_is(lx, &t[open - 1], "switch"))) {
        return CPL_DECL_CONDITION;
    }
    return CPL_DECL_PARAMETERS;
}

// Declarations at file or namespace scope have depth 0 (globals of the file).
static u16 cpl_decl_depth(CplAnalyzer* an) {
    u8 kind = cpl_top(an)->kind;
    return (u16)(kind == SC_FILE || kind == SC_NAMESPACE ? 0u : an->depth);
}

// The class head `class-key [macros] Name [<...>] [final] [: bases]` in
// tokens [s, e): returns the name token and records the bases.
static u32 cpl_class_head(CplAnalyzer* an, u32 s, u32 e, CplScope* scope) {
    const CplTok* t = an->stmt;
    u32 key = INVALID_INDEX;
    for (u32 k = s; k < e; ++k) {
        if (cpl_tok_is(&an->lx, &t[k], "class") || cpl_tok_is(&an->lx, &t[k], "struct") ||
            cpl_tok_is(&an->lx, &t[k], "union") || cpl_tok_is(&an->lx, &t[k], "enum") ||
            cpl_tok_is(&an->lx, &t[k], "__interface") ||
            (an->lx.lang == SOURCE_CSHARP &&
             (cpl_tok_is(&an->lx, &t[k], "interface") || cpl_tok_is(&an->lx, &t[k], "record")))) {
            key = k;
            break;
        }
        if (cpl_punct(&t[k], '(') || cpl_punct(&t[k], '=')) return INVALID_INDEX;
    }
    if (key == INVALID_INDEX) return INVALID_INDEX;
    u32 j = key + 1;
    if (j < e && (cpl_tok_is(&an->lx, &t[j], "class") || cpl_tok_is(&an->lx, &t[j], "struct"))) ++j;
    u32 name = INVALID_INDEX;
    while (j < e) {
        if (t[j].type == CT_IDENT) {
            if (cpl_tok_is(&an->lx, &t[j], "final") || cpl_tok_is(&an->lx, &t[j], "sealed") ||
                cpl_tok_is(&an->lx, &t[j], "where")) {
                ++j;
                continue;
            }
            name = j++;
        } else if (cpl_punct(&t[j], '[')) {
            u32 close = cpl_match_forward(t, j, e, '[', ']');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (cpl_punct(&t[j], '(')) {
            if (name != INVALID_INDEX && an->lx.lang != SOURCE_CSHARP) return INVALID_INDEX; // struct Foo f() {
            u32 close = cpl_match_forward(t, j, e, '(', ')');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (cpl_punct(&t[j], '<')) {
            u32 close = cpl_match_forward(t, j, e, '<', '>');
            j = close == INVALID_INDEX ? e : close + 1;
        } else if (t[j].type == CT_PUNCT && t[j].c == CPL_SCOPE) {
            ++j;
        } else {
            break;
        }
    }
    if (name == INVALID_INDEX) return INVALID_INDEX;
    if (j < e && cpl_punct(&t[j], ':')) {
        // Bases: the last name of each, before its template arguments.
        u32 last = INVALID_INDEX;
        u32 angle = 0;
        for (u32 k = j + 1; k <= e; ++k) {
            b32 split = k == e || (angle == 0 && cpl_punct(&t[k], ','));
            if (k < e && cpl_punct(&t[k], '<')) ++angle;
            else if (k < e && cpl_punct(&t[k], '>') && angle) --angle;
            else if (k < e && angle == 0 && t[k].type == CT_IDENT && !cpl_tok_is(&an->lx, &t[k], "public") &&
                     !cpl_tok_is(&an->lx, &t[k], "protected") && !cpl_tok_is(&an->lx, &t[k], "private") &&
                     !cpl_tok_is(&an->lx, &t[k], "virtual") && !cpl_tok_is(&an->lx, &t[k], "where")) {
                last = k;
            }
            if (k < e && cpl_tok_is(&an->lx, &t[k], "where")) split = 1;
            if (split) {
                if (last != INVALID_INDEX && scope->base_count < COMPLETION_MAX_BASES) {
                    scope->base_start[scope->base_count] = t[last].start;
                    scope->base_len[scope->base_count] = t[last].len;
                    ++scope->base_count;
                }
                last = INVALID_INDEX;
                if (k < e && cpl_tok_is(&an->lx, &t[k], "where")) break;
            }
        }
    }
    return name;
}

static constexpr const char* const k_not_function_names[] = {
    "if", "for", "foreach", "while", "switch", "catch", "return", "sizeof", "alignof", "alignas", "decltype",
    "noexcept", "throw", "static_assert", "requires", "__declspec", "__attribute__", "__attribute", "typeof",
    "nameof", "using", "lock", "fixed", "checked", "unchecked", "new", "delete", "typeid", "co_await",
};
CPL_SET(k_not_function_names);

// The paren group of a function head in [s, e): its '(' or INVALID_INDEX.
static u32 cpl_function_group(CplAnalyzer* an, u32 s, u32 e) {
    const CplTok* t = an->stmt;
    for (u32 k = s; k < e; ++k) {
        if (cpl_punct(&t[k], '[')) {
            u32 close = cpl_match_forward(t, k, e, '[', ']');
            if (close == INVALID_INDEX) return INVALID_INDEX;
            k = close;
            continue;
        }
        if (!cpl_punct(&t[k], '(')) continue;
        u32 close = cpl_match_forward(t, k, e, '(', ')');
        if (close == INVALID_INDEX) return INVALID_INDEX;
        b32 name = k > s && (t[k - 1].type == CT_IDENT || cpl_punct(&t[k - 1], '>'));
        b32 annotation = k == s + 1 && close + 1 < e && t[close + 1].type == CT_IDENT;
        if (name && !annotation && !cpl_tok_in(&t[k - 1], &k_not_function_names_set)) {
            return k;
        }
        k = close;
    }
    return INVALID_INDEX;
}

static void cpl_push(CplAnalyzer* an, u8 kind, b32 expression) {
    if (an->depth >= CPL_MAX_DEPTH) {
        ++an->overflow;
        return;
    }
    CplScope* outer = cpl_top(an);
    CplScope* scope = &an->scopes[an->depth++];
    memset(scope, 0, sizeof(*scope));
    scope->kind = kind;
    scope->expression = (u8)expression;
    scope->decl_mark = an->out->decl_count;
    scope->stmt_base = expression ? an->n : outer->stmt_base;
    scope->open_base = expression ? an->open_n : outer->open_base;
    // Inner functions and blocks keep the class they belong to.
    if (kind != SC_CLASS && kind != SC_NAMESPACE) {
        scope->class_start = outer->class_start;
        scope->class_len = outer->class_len;
        scope->base_count = outer->base_count;
        memcpy(scope->base_start, outer->base_start, sizeof(scope->base_start));
        memcpy(scope->base_len, outer->base_len, sizeof(scope->base_len));
        scope->function_start = outer->function_start;
        scope->function_len = outer->function_len;
    }
}

// A '{': decides what it opens from the statement before it.
static void cpl_open_brace(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    const CplTok* t = an->stmt;
    u32 s = top->stmt_base;
    u32 e = an->n;
    u16 depth = (u16)an->depth;
    u16 decl_depth = cpl_decl_depth(an);
    b32 has_equals = 0;
    for (u32 k = s; k < e; ++k) {
        if (cpl_punct(&t[k], '=')) has_equals = 1;
    }
    b32 nested = an->open_n > top->open_base;
    b32 returning = e > s && cpl_tok_is(&an->lx, &t[s], "return");
    if (nested || has_equals || returning) {
        // A lambda body or an initializer inside an expression.
        b32 code = cpl_code_scope(top->kind) || (e > s && cpl_punct(&t[e - 1], ')'));
        cpl_push(an, code ? SC_BLOCK : SC_INIT, 1);
        if (code && e > s && cpl_punct(&t[e - 1], ')')) {
            u32 open = cpl_match_backward(t, e - 1, s, '(', ')');
            if (open != INVALID_INDEX) {
                cpl_parse_declarations(an, open + 1, e - 1, CPL_DECL_PARAMETERS, COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
            }
        }
        return;
    }
    // Namespaces and extern "C".
    u32 first = s;
    if (first + 1 < e && cpl_tok_is(&an->lx, &t[first], "inline") && cpl_tok_is(&an->lx, &t[first + 1], "namespace")) ++first;
    if ((first < e && cpl_tok_is(&an->lx, &t[first], "namespace")) ||
        (first + 1 < e && cpl_tok_is(&an->lx, &t[first], "extern") && t[first + 1].type == CT_STRING)) {
        cpl_stmt_reset(an);
        cpl_push(an, SC_NAMESPACE, 0);
        return;
    }
    // Classes and enums.
    CplScope head;
    memset(&head, 0, sizeof(head));
    u32 name = cpl_class_head(an, s, e, &head);
    if (name != INVALID_INDEX) {
        b32 is_enum = 0;
        for (u32 k = s; k < name; ++k) is_enum |= cpl_tok_is(&an->lx, &t[k], "enum");
        u32 name_start = t[name].start, name_len = t[name].len;
        cpl_stmt_reset(an);
        cpl_push(an, is_enum ? SC_ENUM : SC_CLASS, 0);
        CplScope* scope = cpl_top(an);
        if (!is_enum) {
            scope->class_start = name_start;
            scope->class_len = name_len;
            scope->base_count = head.base_count;
            memcpy(scope->base_start, head.base_start, sizeof(head.base_start));
            memcpy(scope->base_len, head.base_len, sizeof(head.base_len));
        }
        return;
    }
    b32 declaration_level = top->kind == SC_FILE || top->kind == SC_NAMESPACE || top->kind == SC_CLASS;
    u32 group = declaration_level ? cpl_function_group(an, s, e) : INVALID_INDEX;
    if (group != INVALID_INDEX) {
        // A function body: `Ret Class::name(params) qualifiers {` or inline in a class.
        u32 close = cpl_match_forward(t, group, e, '(', ')');
        u32 fn = group - 1;
        if (cpl_punct(&t[fn], '>')) {
            u32 open = cpl_match_backward(t, fn, s, '<', '>');
            fn = open != INVALID_INDEX && open > s ? open - 1 : fn;
        }
        u32 class_start = 0, class_len = 0;
        u32 q = fn;
        if (q > s && cpl_punct(&t[q - 1], '~')) --q;
        if (q >= s + 2 && t[q - 1].type == CT_PUNCT && t[q - 1].c == CPL_SCOPE) {
            u32 owner = q - 2;
            if (cpl_punct(&t[owner], '>')) {
                u32 open = cpl_match_backward(t, owner, s, '<', '>');
                owner = open != INVALID_INDEX && open > s ? open - 1 : owner;
            }
            if (t[owner].type == CT_IDENT) {
                class_start = t[owner].start;
                class_len = t[owner].len;
            }
        }
        u32 fn_start = t[fn].start, fn_len = t[fn].len;
        b32 member_in_body = top->kind == SC_CLASS;
        // Declare the function itself as a member of a class body.
        if (member_in_body && t[fn].type == CT_IDENT) {
            CompletionDecl d;
            if (cpl_parse_one(&an->lx, t, s, group + 1, 0, 0, &d)) {
                d.kind = SYMBOL_FUNCTION;
                d.depth = decl_depth;
                cpl_add_decl(an, &d);
            }
        }
        cpl_stmt_reset(an);
        cpl_push(an, SC_FUNCTION, 0);
        CplScope* scope = cpl_top(an);
        scope->function_start = fn_start;
        scope->function_len = fn_len;
        if (class_len) {
            scope->class_start = class_start;
            scope->class_len = class_len;
            scope->base_count = 0;
        }
        if (close != INVALID_INDEX) {
            cpl_parse_declarations(an, group + 1, close, CPL_DECL_PARAMETERS, COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
        }
        return;
    }
    if (cpl_code_scope(top->kind)) {
        // if/for/while/catch/using (...) {: the last group declares its variables.
        if (e > s && cpl_punct(&t[e - 1], ')')) {
            u32 open = cpl_match_backward(t, e - 1, s, '(', ')');
            cpl_push(an, SC_BLOCK, 0);
            if (open != INVALID_INDEX) {
                cpl_parse_declarations(an, open + 1, e - 1, cpl_group_mode(&an->lx, t, open, s),
                                       COMPLETION_KIND_PARAMETER, (u16)(depth + 1));
            }
            an->n = cpl_top(an)->stmt_base;
            an->open_n = cpl_top(an)->open_base;
            return;
        }
        // `Foo f{...}` declares f; `do {`, `else {`, `try {` open blocks.
        if (e > s + 1) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, COMPLETION_KIND_LOCAL, depth);
        cpl_stmt_reset(an);
        cpl_push(an, SC_BLOCK, 0);
        return;
    }
    if (top->kind == SC_PROPERTY) {
        // get { ... }
        cpl_stmt_reset(an);
        cpl_push(an, SC_FUNCTION, 0);
        return;
    }
    if (top->kind == SC_CLASS && an->lx.lang == SOURCE_CSHARP && e > s) {
        // A property: `public int Count { get; set; }`.
        cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, SYMBOL_PROPERTY, depth);
        cpl_stmt_reset(an);
        cpl_push(an, SC_PROPERTY, 0);
        return;
    }
    // `int x{5};` and other initializers.
    if (e > s + 1) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, SYMBOL_VARIABLE, cpl_decl_depth(an));
    cpl_stmt_reset(an);
    cpl_push(an, SC_INIT, 0);
}

// A class body closes: its members are kept for later uses of the class.
static void cpl_record_class(CplAnalyzer* an, const CplScope* scope) {
    CompletionContext* out = an->out;
    if (out->class_count >= COMPLETION_MAX_CLASSES) return;
    CompletionClass* c = &out->classes[out->class_count];
    c->name_start = scope->class_start;
    c->name_len = scope->class_len;
    c->first = out->member_count;
    c->count = 0;
    c->base_count = scope->base_count;
    memcpy(c->base_start, scope->base_start, sizeof(c->base_start));
    memcpy(c->base_len, scope->base_len, sizeof(c->base_len));
    for (u32 i = scope->decl_mark; i < out->decl_count && out->member_count < COMPLETION_MAX_MEMBERS; ++i) {
        const CompletionDecl* d = &out->decls[i];
        if (d->depth != an->depth) continue; // nested classes record themselves
        out->members[out->member_count++] = *d;
        ++c->count;
    }
    ++out->class_count;
}

static void cpl_close_brace(CplAnalyzer* an) {
    if (an->overflow) {
        --an->overflow;
        return;
    }
    if (an->depth <= 1) {
        cpl_stmt_reset(an);
        return;
    }
    CplScope* scope = cpl_top(an);
    if (scope->kind == SC_CLASS && scope->class_len) cpl_record_class(an, scope);
    an->out->decl_count = MIN(an->out->decl_count, scope->decl_mark);
    b32 expression = scope->expression;
    u32 stmt_base = scope->stmt_base;
    u32 open_base = scope->open_base;
    --an->depth;
    if (expression) {
        // Back in the statement that opened it.
        an->n = stmt_base;
        an->open_n = open_base;
    } else {
        cpl_stmt_reset(an);
    }
}

// A ';' ends a statement: what it declares stays in scope.
static void cpl_semicolon(CplAnalyzer* an) {
    CplScope* top = cpl_top(an);
    u32 s = top->stmt_base;
    u32 e = an->n;
    if (top->kind != SC_ENUM && top->kind != SC_INIT && e > s && !an->stmt_full) {
        u8 kind = cpl_code_scope(top->kind) ? (u8)COMPLETION_KIND_LOCAL
                  : top->kind == SC_PROPERTY ? (u8)SYMBOL_PROPERTY : (u8)SYMBOL_VARIABLE;
        if (top->kind != SC_PROPERTY) cpl_parse_declarations(an, s, e, CPL_DECL_STATEMENT, kind, cpl_decl_depth(an));
    }
    cpl_stmt_reset(an);
}

static void cpl_feed(CplAnalyzer* an, const CplTok* t) {
    CplScope* top = cpl_top(an);
    if (t->type == CT_PUNCT) {
        char c = t->c;
        b32 top_level = an->open_n == top->open_base && !an->open_lost;
        if (c == '{') {
            cpl_open_brace(an);
            return;
        }
        if (c == '}') {
            cpl_close_brace(an);
            return;
        }
        if (c == ';' && top_level && !(top->kind == SC_ENUM)) {
            cpl_semicolon(an);
            return;
        }
        if (c == ':' && top_level && an->n > top->stmt_base) {
            // public:  case X:  default:
            const CplTok* first = &an->stmt[top->stmt_base];
            b32 label = cpl_tok_is(&an->lx, first, "case") || cpl_tok_is(&an->lx, first, "default");
            b32 access = 1;
            for (u32 k = top->stmt_base; k < an->n; ++k) {
                if (!cpl_tok_is(&an->lx, &an->stmt[k], "public") && !cpl_tok_is(&an->lx, &an->stmt[k], "private") &&
                    !cpl_tok_is(&an->lx, &an->stmt[k], "protected") && !cpl_tok_is(&an->lx, &an->stmt[k], "slots") &&
                    !cpl_tok_is(&an->lx, &an->stmt[k], "signals")) {
                    access = 0;
                }
            }
            if (label || access) {
                cpl_stmt_reset(an);
                return;
            }
        }
        if (c == ',' && top->kind == SC_ENUM && top_level) {
            cpl_stmt_reset(an);
            return;
        }
    }
    if (an->n >= CPL_STMT_TOKENS) {
        an->stmt_full = 1;
        return;
    }
    u32 index = an->n;
    an->stmt[an->n++] = *t;
    if (t->type == CT_PUNCT) {
        if (t->c == '(' || t->c == '[') {
            if (an->open_n < CPL_MAX_OPEN) {
                an->open[an->open_n].tok = index;
                an->open[an->open_n].commas = 0;
                an->open[an->open_n].c = t->c;
                ++an->open_n;
            } else {
                ++an->open_lost;
            }
        } else if (t->c == ')' || t->c == ']') {
            if (an->open_lost) --an->open_lost;
            else if (an->open_n > top->open_base) --an->open_n;
        } else if (t->c == ',' && an->open_n > top->open_base && !an->open_lost) {
            ++an->open[an->open_n - 1].commas;
        }
    }
}

// The postfix expression ending at token `last` (inclusive), parsed
// backwards: `a.b->c(...)[i]::d`.
static void cpl_chain_backward(const CplLex* lx, const CplTok* t, u32 begin, u32 last, CompletionChain* chain) {
    memset(chain, 0, sizeof(*chain));
    u32 names[COMPLETION_MAX_CHAIN];
    u8 flags[COMPLETION_MAX_CHAIN];
    u8 seps[COMPLETION_MAX_CHAIN];
    u8 arrows[COMPLETION_MAX_CHAIN];
    u32 args[COMPLETION_MAX_CHAIN];
    u32 n = 0;
    u32 k = last;
    u8 sep = COMPLETION_ACCESS_NONE;
    u8 arrow = 0;
    for (;;) {
        if (k == INVALID_INDEX || k < begin || n >= COMPLETION_MAX_CHAIN) break;
        u8 f = 0;
        u32 arg = INVALID_INDEX;
        // Calls and subscripts after the name.
        while (k != INVALID_INDEX && k > begin && (cpl_punct(&t[k], ')') || cpl_punct(&t[k], ']'))) {
            b32 call = cpl_punct(&t[k], ')');
            u32 open = call ? cpl_match_backward(t, k, begin, '(', ')') : cpl_match_backward(t, k, begin, '[', ']');
            if (open == INVALID_INDEX || open == begin) {
                k = INVALID_INDEX;
                break;
            }
            f = (u8)(f | (call ? COMPLETION_CHAIN_CALL : COMPLETION_CHAIN_INDEX));
            k = open - 1;
        }
        if (k == INVALID_INDEX) break;
        if (cpl_punct(&t[k], '>') && ((f & COMPLETION_CHAIN_CALL) || sep == COMPLETION_ACCESS_SCOPE)) {
            // Name<T>(...)
            u32 open = cpl_match_backward(t, k, begin, '<', '>');
            if (open == INVALID_INDEX || open == begin) break;
            for (u32 q = open + 1; q < k; ++q) {
                if (t[q].type == CT_IDENT && !cpl_tok_in(&t[q], &k_qualifiers_set)) {
                    arg = q;
                }
                if (cpl_punct(&t[q], ',')) break;
            }
            k = open - 1;
        }
        if (t[k].type != CT_IDENT) break;
        names[n] = k;
        flags[n] = f;
        seps[n] = sep;
        arrows[n] = arrow;
        args[n] = arg;
        ++n;
        if (k == begin) break;
        const CplTok* p = &t[k - 1];
        if (cpl_punct(p, '.') || (p->type == CT_PUNCT && p->c == CPL_ARROW)) {
            sep = COMPLETION_ACCESS_MEMBER;
            arrow = p->c == CPL_ARROW;
            if (k - 1 == begin) break;
            k -= 2;
            // a?.b
            if (k != INVALID_INDEX && k >= begin && cpl_punct(&t[k], '?') && k > begin) --k;
        } else if (p->type == CT_PUNCT && p->c == CPL_SCOPE) {
            sep = COMPLETION_ACCESS_SCOPE;
            arrow = 0;
            if (k - 1 == begin) break;
            k -= 2;
        } else {
            if (cpl_tok_is(lx, p, "new") && n) chain->constructed = 1;
            break;
        }
    }
    // Reverse into source order. Each component's sep is what follows it.
    chain->count = n;
    for (u32 i = 0; i < n; ++i) {
        u32 src = n - 1 - i;
        const CplTok* name = &t[names[src]];
        chain->start[i] = name->start;
        chain->len[i] = name->len;
        chain->flags[i] = flags[src];
        chain->sep[i] = seps[src];
        chain->arrow[i] = arrows[src];
        chain->arg_start[i] = args[src] != INVALID_INDEX ? t[args[src]].start : 0;
        chain->arg_len[i] = args[src] != INVALID_INDEX ? t[args[src]].len : 0;
    }
}

void completion_analyze(String text, u32 caret, SourceLanguage language, CompletionContext* out) {
    memset(out, 0, sizeof(*out));
    caret = MIN(caret, text.len);
    out->caret = caret;
    out->word_start = caret;
    // Analyzer state lives on the stack (~20 KB).
    CplAnalyzer an;
    memset(&an, 0, sizeof(an));
    an.out = out;
    an.depth = 1;
    cpl_lex_init(&an.lx, text.data, 0, caret, language);
    CplTok t;
    CplTok last;
    memset(&last, 0, sizeof(last));
    for (;;) {
        cpl_next(&an.lx, &t);
        if (t.type == CT_EOF) break;
        last = t;
        cpl_feed(&an, &t);
    }
    // The identifier being typed ends at the caret.
    u32 w = caret;
    while (w > 0 && cpl_ident_char(text.data[w - 1])) --w;
    if (w < caret && cpl_digit(text.data[w])) w = caret; // a number
    if (an.lx.inside == CPL_IN_DIRECTIVE) {
        out->in_code = an.lx.directive_code;
        out->in_directive = an.lx.directive_code;
        if (!an.lx.directive_code && caret == an.lx.directive_name_start + an.lx.directive_name_len) {
            out->directive_name = 1;
            out->word_start = an.lx.directive_name_start;
            return;
        }
        out->word_start = w;
        return;
    }
    out->in_code = an.lx.inside == CPL_IN_CODE;
    if (!out->in_code) return;
    out->word_start = w;
    CplScope* top = cpl_top(&an);
    out->class_start = top->class_start;
    out->class_len = top->class_len;
    out->base_count = top->base_count;
    memcpy(out->base_start, top->base_start, sizeof(out->base_start));
    memcpy(out->base_len, top->base_len, sizeof(out->base_len));
    out->function_start = top->function_start;
    out->function_len = top->function_len;
    out->in_function = cpl_code_scope(top->kind);

    // Statement tokens before the word: a member access?
    u32 n = an.n;
    u32 begin = top->stmt_base;
    if (n > 0 && w < caret && an.stmt[n - 1].start == w) --n; // the word itself
    if (n > begin) {
        const CplTok* p = &an.stmt[n - 1];
        b32 dot = cpl_punct(p, '.') && !(n - 1 > begin && cpl_punct(&an.stmt[n - 2], '.'));
        if (dot || (p->type == CT_PUNCT && (p->c == CPL_ARROW || p->c == CPL_SCOPE))) {
            out->access = p->c == CPL_SCOPE ? COMPLETION_ACCESS_SCOPE : COMPLETION_ACCESS_MEMBER;
            out->access_pos = p->start;
            u32 end = n - 1;
            if (end > begin) {
                u32 q = end - 1;
                if (cpl_punct(&an.stmt[q], '?') && q > begin) --q; // a?.b
                cpl_chain_backward(&an.lx, an.stmt, begin, q, &out->access_chain);
                if (out->access_chain.count) {
                    u32 i = out->access_chain.count - 1;
                    out->access_chain.sep[i] = (u8)out->access;
                    out->access_chain.arrow[i] = p->c == CPL_ARROW;
                }
            }
            if (!out->access_chain.count && out->access == COMPLETION_ACCESS_SCOPE) {
                out->access = COMPLETION_ACCESS_NONE; // ::name is global
            }
        }
    }
    // `for (Foo x : xs) x.` without braces: the group declares x.
    u32 s = top->stmt_base;
    if (an.n > s + 1 && cpl_code_scope(top->kind) && an.stmt[s].type == CT_IDENT && cpl_punct(&an.stmt[s + 1], '(')) {
        u32 close = cpl_match_forward(an.stmt, s + 1, an.n, '(', ')');
        if (close != INVALID_INDEX && cpl_tok_in(&an.stmt[s], &k_control_set)) {
            cpl_parse_declarations(&an, s + 2, close, cpl_group_mode(&an.lx, an.stmt, s + 1, s),
                                   COMPLETION_KIND_PARAMETER, (u16)(an.depth + 1));
        }
    }
    // The innermost call around the caret.
    for (u32 o = an.open_n; o-- > top->open_base;) {
        const CplOpen* open = &an.open[o];
        if (open->c != '(' || open->tok <= top->stmt_base) continue;
        u32 k = open->tok - 1;
        u32 name = k;
        if (cpl_punct(&an.stmt[k], '>')) {
            u32 lt = cpl_match_backward(an.stmt, k, top->stmt_base, '<', '>');
            if (lt == INVALID_INDEX || lt == top->stmt_base) continue;
            name = lt - 1;
        }
        const CplTok* nt = &an.stmt[name];
        if (nt->type != CT_IDENT || cpl_tok_in(nt, &k_not_function_names_set)) {
            continue;
        }
        // `Type name(`: a variable constructed with arguments.
        if (name > top->stmt_base && an.stmt[name - 1].type == CT_IDENT &&
            !cpl_tok_keyword(&an.stmt[name - 1], language)) {
            --name;
            nt = &an.stmt[name];
            out->call_constructs = 1;
        }
        out->call_name_start = nt->start;
        out->call_name_len = nt->len;
        out->call_paren = an.stmt[open->tok].start;
        out->call_argument = open->commas;
        cpl_chain_backward(&an.lx, an.stmt, top->stmt_base, name, &out->call_chain);
        if (out->call_chain.constructed) out->call_constructs = 1;
        break;
    }
}

// ---------------------------------------------------------------------------
