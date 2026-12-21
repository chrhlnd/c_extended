#include "ce.h"
#include <stdarg.h>

typedef struct {
    const Token *toks;
    size_t count;
    size_t pos;
    const char *filename;
    int *err_count;

    /* Known user-defined type names (structs, choices, typedefs, extern types, enums) */
    char **type_names;
    size_t type_count;
    size_t type_cap;

    /* Imported module paths to prevent duplicate/circular imports */
    char **imported_files;
    size_t imported_count;
    size_t imported_cap;
} Parser;

/* =========================================================================
 * Helpers
 * ========================================================================= */
static const Token *peek(Parser *p) {
    if (p->pos >= p->count) return &p->toks[p->count - 1];
    return &p->toks[p->pos];
}

static const Token *peek_n(Parser *p, size_t offset) {
    if (p->pos + offset >= p->count) return &p->toks[p->count - 1];
    return &p->toks[p->pos + offset];
}

static const Token *advance(Parser *p) {
    const Token *t = peek(p);
    if (p->pos < p->count - 1) p->pos++;
    return t;
}

static bool check(Parser *p, TokenKind k) {
    return peek(p)->kind == k;
}

static bool match(Parser *p, TokenKind k) {
    if (check(p, k)) {
        advance(p);
        return true;
    }
    return false;
}

static void parse_error(Parser *p, const Token *t, const char *fmt, ...) {
    fprintf(stderr, "%s:%d:%d: parse error: ", p->filename, t->line, t->col);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, " (got '%s')\n", t->text);
    (*p->err_count)++;
}

static bool expect(Parser *p, TokenKind k, const char *what) {
    if (check(p, k)) {
        advance(p);
        return true;
    }
    parse_error(p, peek(p), "expected %s", what);
    return false;
}

/* Issue #23: error recovery must always make forward progress. When a
 * production fails without consuming the current token (e.g. a keyword in
 * type-name position), the enclosing recovery loop — which only stops at
 * ';', '}' or EOF — would spin forever, re-printing the same errors and
 * burning CPU indefinitely. Skip the offending token and resync to the
 * next statement boundary. The underlying production already reported its
 * own diagnostic, so this stays silent. */
static void recover_and_skip(Parser *p) {
    advance(p);
    while (!check(p, TOK_SEMI) && !check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        advance(p);
    }
    if (check(p, TOK_SEMI)) advance(p);
}

static void register_type(Parser *p, const char *name) {
    for (size_t i = 0; i < p->type_count; i++) {
        if (strcmp(p->type_names[i], name) == 0) return;
    }
    DA_PUSH(p->type_names, p->type_count, p->type_cap, ce_strdup(name));
}

static bool is_builtin_type_ident(const char *s) {
    static const char *builtins[] = {
        "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "bool", "_Bool",
        "wchar_t", "va_list",
        "size_t", "ssize_t", "ptrdiff_t", "intptr_t", "uintptr_t",
        "int8_t", "int16_t", "int32_t", "int64_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t",
        NULL
    };
    for (int i = 0; builtins[i]; i++) {
        if (strcmp(s, builtins[i]) == 0) return true;
    }
    return false;
}

static bool is_call_conv_ident(const char *s) {
    static const char *ccs[] = {
        "WINAPI", "CALLBACK", "APIENTRY", "NTAPI",
        "__stdcall", "__cdecl", "__fastcall", "__vectorcall", "__thiscall",
        NULL
    };
    for (int i = 0; ccs[i]; i++) {
        if (strcmp(s, ccs[i]) == 0) return true;
    }
    return false;
}

static bool is_inline_ident(const char *s) {
    return strcmp(s, "inline") == 0 || strcmp(s, "__inline") == 0 || strcmp(s, "__inline__") == 0;
}

static bool is_attr_start(Parser *p) {
    const Token *t = peek(p);
    if (t->kind != TOK_IDENT) return false;
    if (strcmp(t->text, "__attribute__") == 0 || strcmp(t->text, "__attribute") == 0 ||
        strcmp(t->text, "__declspec") == 0) {
        return true;
    }
    return is_call_conv_ident(t->text);
}

static char *join_attrs(const char *a, const char *b) {
    if (!a || !a[0]) return b ? ce_strdup(b) : NULL;
    if (!b || !b[0]) return ce_strdup(a);
    size_t la = strlen(a), lb = strlen(b);
    char *out = (char *)ce_alloc(la + 1 + lb + 1);
    memcpy(out, a, la);
    out[la] = ' ';
    memcpy(out + la + 1, b, lb + 1);
    return out;
}

static char *parse_attr_text(Parser *p) {
    if (!is_attr_start(p)) return NULL;
    char buf[1024] = {0};
    while (is_attr_start(p)) {
        const Token *kw = advance(p);
        if (buf[0]) strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
        strncat(buf, kw->text, sizeof(buf) - strlen(buf) - 1);
        if ((strcmp(kw->text, "__attribute__") == 0 || strcmp(kw->text, "__attribute") == 0 ||
             strcmp(kw->text, "__declspec") == 0) && check(p, TOK_LPAREN)) {
            int depth = 0;
            TokenKind prev_kind = TOK_LPAREN;
            do {
                const Token *tk = advance(p);
                if (tk->kind == TOK_LPAREN) depth++;
                else if (tk->kind == TOK_RPAREN) depth--;
                bool need_space = false;
                if (prev_kind == TOK_COMMA) {
                    need_space = true;
                } else if (prev_kind != TOK_LPAREN && tk->kind != TOK_LPAREN &&
                           tk->kind != TOK_RPAREN && tk->kind != TOK_COMMA) {
                    need_space = true;
                }
                if (need_space) strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
                strncat(buf, tk->text, sizeof(buf) - strlen(buf) - 1);
                prev_kind = tk->kind;
            } while (depth > 0 && !check(p, TOK_EOF));
        }
    }
    return buf[0] ? ce_strdup(buf) : NULL;
}

static char *parse_asm_text(Parser *p) {
    const Token *kw = advance(p); /* __asm__ / __asm / asm */
    char buf[2048] = {0};
    strncat(buf, kw->text, sizeof(buf) - strlen(buf) - 1);
    while (check(p, TOK_KW_VOLATILE) || check(p, TOK_KW_GOTO) ||
           (check(p, TOK_IDENT) && is_inline_ident(peek(p)->text))) {
        const Token *q = advance(p);
        strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
        strncat(buf, q->text, sizeof(buf) - strlen(buf) - 1);
    }
    if (!check(p, TOK_LPAREN)) {
        parse_error(p, peek(p), "'(' after inline assembly keyword");
        return ce_strdup(buf);
    }
    strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
    int depth = 0;
    do {
        const Token *tk = advance(p);
        if (tk->kind == TOK_LPAREN) depth++;
        else if (tk->kind == TOK_RPAREN) depth--;
        if (depth > 0 || tk->kind == TOK_RPAREN) {
            if (tk->kind == TOK_COLONCOLON) {
                strncat(buf, ": :", sizeof(buf) - strlen(buf) - 1);
            } else {
                strncat(buf, tk->text, sizeof(buf) - strlen(buf) - 1);
            }
            if (depth > 0) strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
        }
    } while (depth > 0 && !check(p, TOK_EOF));
    expect(p, TOK_SEMI, "';' after inline assembly");
    return ce_strdup(buf);
}

static bool is_known_type(Parser *p, const char *s) {
    if (is_builtin_type_ident(s)) return true;
    for (size_t i = 0; i < p->type_count; i++) {
        if (strcmp(p->type_names[i], s) == 0) return true;
    }
    return false;
}

static bool is_fn_result_type(Parser *p) {
    return peek(p)->kind == TOK_IDENT &&
           peek_n(p, 1)->kind == TOK_DOT &&
           peek_n(p, 2)->kind == TOK_IDENT &&
           strcmp(peek_n(p, 2)->text, "Result") == 0;
}

static bool starts_type(Parser *p) {
    const Token *t = peek(p);
    if (t->kind == TOK_KW_CONST || t->kind == TOK_KW_VOLATILE ||
        t->kind == TOK_KW_VOID || t->kind == TOK_KW_STRUCT) {
        return true;
    }
    /* Slice type: []T */
    if (t->kind == TOK_LBRACKET && peek_n(p, 1)->kind == TOK_RBRACKET) {
        return true;
    }
    /* fn_name.Result (not followed by ::, which would be fn_name.Result::Variant expr) */
    if (is_fn_result_type(p) && peek_n(p, 3)->kind != TOK_COLONCOLON) {
        return true;
    }
    if (t->kind == TOK_IDENT && is_known_type(p, t->text)) {
        /* Make sure it's not Choice::Variant expression */
        if (peek_n(p, 1)->kind == TOK_COLONCOLON) return false;
        return true;
    }
    return false;
}

static TypeRef *new_typeref(void) {
    return (TypeRef *)ce_alloc(sizeof(TypeRef));
}

TypeRef *typeref_clone(const TypeRef *t) {
    if (!t) return NULL;
    TypeRef *c = new_typeref();
    c->base_name = t->base_name ? ce_strdup(t->base_name) : NULL;
    c->is_const = t->is_const;
    c->is_volatile = t->is_volatile;
    c->is_struct_kw = t->is_struct_kw;
    c->is_slice = t->is_slice;
    c->is_list = t->is_list;
    c->is_linear_list = t->is_linear_list;
    c->elem_ptr_depth = t->elem_ptr_depth;
    c->pointer_depth = t->pointer_depth;
    c->is_array = t->is_array;
    c->array_size_expr = t->array_size_expr ? ce_strdup(t->array_size_expr) : NULL;
    c->is_fn_ptr = t->is_fn_ptr;
    c->fn_ptr_call_conv = t->fn_ptr_call_conv ? ce_strdup(t->fn_ptr_call_conv) : NULL;
    c->fn_ptr_params = t->fn_ptr_params ? ce_strdup(t->fn_ptr_params) : NULL;
    c->has_state_args = t->has_state_args;
    c->state_wildcard = t->state_wildcard;
    for (size_t i = 0; i < t->state_count; i++) {
        DA_PUSH(c->state_names, c->state_count, c->state_cap, ce_strdup(t->state_names[i]));
    }
    return c;
}

static Expr *new_expr(ExprKind kind, const Token *t) {
    Expr *e = (Expr *)ce_alloc(sizeof(Expr));
    e->kind = kind;
    e->line = t->line;
    e->col = t->col;
    return e;
}

static Stmt *new_stmt(StmtKind kind, const Token *t) {
    Stmt *s = (Stmt *)ce_alloc(sizeof(Stmt));
    s->kind = kind;
    s->line = t->line;
    s->col = t->col;
    return s;
}

static Decl *new_decl(Parser *p, DeclKind kind, const Token *t) {
    Decl *d = (Decl *)ce_alloc(sizeof(Decl));
    d->kind = kind;
    d->line = t->line;
    d->col = t->col;
    d->origin_file = p ? p->filename : NULL;
    return d;
}

/* Forward declarations */
static Expr *parse_expr(Parser *p);
static Expr *parse_assign_expr(Parser *p);
static Expr *parse_unary(Parser *p);
static Stmt *parse_stmt(Parser *p);
static Stmt *parse_block(Parser *p);

/* =========================================================================
 * Type Parsing
 * ========================================================================= */
static TypeRef *parse_type(Parser *p) {
    TypeRef *tr = new_typeref();

    while (check(p, TOK_KW_CONST) || check(p, TOK_KW_VOLATILE)) {
        if (match(p, TOK_KW_CONST)) tr->is_const = true;
        if (match(p, TOK_KW_VOLATILE)) tr->is_volatile = true;
    }

    bool has_paren_elem = false;
    if (check(p, TOK_LBRACKET) && peek_n(p, 1)->kind == TOK_RBRACKET) {
        advance(p); /* [ */
        advance(p); /* ] */
        tr->is_slice = true;
        if (match(p, TOK_LPAREN)) has_paren_elem = true;
        while (check(p, TOK_KW_CONST) || check(p, TOK_KW_VOLATILE)) {
            if (match(p, TOK_KW_CONST)) tr->is_const = true;
            if (match(p, TOK_KW_VOLATILE)) tr->is_volatile = true;
        }
    } else if (check(p, TOK_LBRACKET) && peek_n(p, 1)->kind == TOK_DOTDOT && peek_n(p, 2)->kind == TOK_RBRACKET) {
        advance(p); /* [ */
        advance(p); /* .. */
        advance(p); /* ] */
        tr->is_list = true;
        if (match(p, TOK_LPAREN)) has_paren_elem = true;
        while (check(p, TOK_KW_CONST) || check(p, TOK_KW_VOLATILE)) {
            if (match(p, TOK_KW_CONST)) tr->is_const = true;
            if (match(p, TOK_KW_VOLATILE)) tr->is_volatile = true;
        }
    }

    if (match(p, TOK_KW_VOID)) {
        tr->base_name = ce_strdup("void");
    } else if (match(p, TOK_KW_STRUCT)) {
        tr->is_struct_kw = true;
        const Token *nm = peek(p);
        if (!expect(p, TOK_IDENT, "struct name")) {
            tr->base_name = ce_strdup("int");
            return tr;
        }
        tr->base_name = ce_strdup(nm->text);
    } else if (is_fn_result_type(p)) {
        const Token *fn = advance(p);
        advance(p); /* '.' */
        advance(p); /* 'Result' */
        char buf[256];
        snprintf(buf, sizeof(buf), "%s_Result", fn->text);
        tr->base_name = ce_strdup(buf);
    } else if (check(p, TOK_IDENT)) {
        /* Handle multi-word C primitive types like "unsigned long long" */
        char buf[128] = {0};
        const Token *first = advance(p);
        strncpy(buf, first->text, sizeof(buf) - 1);
        if (strcmp(first->text, "unsigned") == 0 || strcmp(first->text, "signed") == 0 ||
            strcmp(first->text, "long") == 0 || strcmp(first->text, "short") == 0) {
            while (check(p, TOK_IDENT) &&
                   (strcmp(peek(p)->text, "int") == 0 || strcmp(peek(p)->text, "long") == 0 ||
                    strcmp(peek(p)->text, "short") == 0 || strcmp(peek(p)->text, "char") == 0 ||
                    strcmp(peek(p)->text, "double") == 0)) {
                const Token *next = advance(p);
                strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
                strncat(buf, next->text, sizeof(buf) - strlen(buf) - 1);
            }
        }
        tr->base_name = ce_strdup(buf);
    } else {
        parse_error(p, peek(p), "type name");
        tr->base_name = ce_strdup("int");
        return tr;
    }

    /* Optional typestate arguments: Type<StateA | StateB> or Type<_> */
    if (match(p, TOK_LT)) {
        tr->has_state_args = true;
        if (check(p, TOK_IDENT) && strcmp(peek(p)->text, "_") == 0) {
            advance(p);
            tr->state_wildcard = true;
        } else {
            do {
                if (match(p, TOK_QUESTION)) {
                    const Token *st = peek(p);
                    if (expect(p, TOK_IDENT, "state variable name after '?'")) {
                        char vbuf[128];
                        snprintf(vbuf, sizeof(vbuf), "?%s", st->text);
                        DA_PUSH(tr->state_names, tr->state_count, tr->state_cap, ce_strdup(vbuf));
                    }
                } else {
                    const Token *st = peek(p);
                    if (expect(p, TOK_IDENT, "state name")) {
                        DA_PUSH(tr->state_names, tr->state_count, tr->state_cap, ce_strdup(st->text));
                    }
                }
            } while (match(p, TOK_PIPE));
        }
        expect(p, TOK_GT, "'>' after typestate arguments");
    }

    if (has_paren_elem) {
        while (match(p, TOK_STAR)) {
            tr->elem_ptr_depth++;
        }
        expect(p, TOK_RPAREN, "')' after element type");
    }

    /* Optional trailing const/volatile or pointer stars */
    while (check(p, TOK_STAR) || check(p, TOK_KW_CONST) || check(p, TOK_KW_VOLATILE)) {
        if (match(p, TOK_STAR)) {
            tr->pointer_depth++;
        } else if (match(p, TOK_KW_CONST)) {
            tr->is_const = true;
        } else if (match(p, TOK_KW_VOLATILE)) {
            tr->is_volatile = true;
        }
    }

    return tr;
}

static bool parse_optional_fn_ptr(Parser *p, TypeRef *tr, char **out_name) {
    /* Matches: (*name)(params...) or (WINAPI *name)(params...) */
    if (!check(p, TOK_LPAREN)) return false;
    bool has_cc = (peek_n(p, 1)->kind == TOK_IDENT && is_call_conv_ident(peek_n(p, 1)->text) &&
                   peek_n(p, 2)->kind == TOK_STAR);
    if (!has_cc && peek_n(p, 1)->kind != TOK_STAR) return false;
    advance(p); /* ( */
    if (has_cc) {
        tr->fn_ptr_call_conv = ce_strdup(advance(p)->text);
    }
    advance(p); /* * */
    if (check(p, TOK_IDENT)) {
        *out_name = ce_strdup(advance(p)->text);
    }
    expect(p, TOK_RPAREN, "')' in function pointer declarator");
    expect(p, TOK_LPAREN, "'(' for function pointer parameters");
    char buf[256] = {0};
    int depth = 1;
    while (depth > 0 && !check(p, TOK_EOF)) {
        const Token *tk = advance(p);
        if (tk->kind == TOK_LPAREN) depth++;
        else if (tk->kind == TOK_RPAREN) {
            depth--;
            if (depth == 0) break;
        }
        if (buf[0] && tk->kind != TOK_COMMA && tk->kind != TOK_RPAREN && tk->kind != TOK_STAR) {
            strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
        }
        strncat(buf, tk->text, sizeof(buf) - strlen(buf) - 1);
    }
    tr->is_fn_ptr = true;
    tr->fn_ptr_params = ce_strdup(buf);
    return true;
}

static void parse_optional_array_suffix(Parser *p, TypeRef *tr) {
    char buf[256] = {0};
    int dim = 0;
    while (match(p, TOK_LBRACKET)) {
        tr->is_array = true;
        if (dim > 0) strncat(buf, "][", sizeof(buf) - strlen(buf) - 1);
        bool first_tok = true;
        while (!check(p, TOK_RBRACKET) && !check(p, TOK_EOF)) {
            const Token *t = advance(p);
            if (!first_tok) strncat(buf, " ", sizeof(buf) - strlen(buf) - 1);
            strncat(buf, t->text, sizeof(buf) - strlen(buf) - 1);
            first_tok = false;
        }
        expect(p, TOK_RBRACKET, "']'");
        dim++;
    }
    if (tr->is_array && buf[0]) tr->array_size_expr = ce_strdup(buf);
}

/* =========================================================================
 * Expressions
 * ========================================================================= */
static void parse_field_inits(Parser *p, FieldInit **inits, size_t *count, size_t *cap) {
    expect(p, TOK_LBRACE, "'{'");
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        FieldInit fi = {0};
        if (match(p, TOK_DOT)) {
            const Token *fn = peek(p);
            if (expect(p, TOK_IDENT, "field name")) {
                fi.field_name = ce_strdup(fn->text);
            }
            expect(p, TOK_ASSIGN, "'='");
        }
        fi.value = parse_assign_expr(p);
        DA_PUSH(*inits, *count, *cap, fi);
        if (!match(p, TOK_COMMA)) break;
    }
    expect(p, TOK_RBRACE, "'}'");
}

static Expr *parse_primary(Parser *p) {
    const Token *t = peek(p);

    if (match(p, TOK_DOT)) {
        const Token *ft = peek(p);
        expect(p, TOK_IDENT, "field name after '.'");
        Expr *obj = new_expr(EXPR_IDENT, t);
        obj->u.lit = ce_strdup("__ce_with");
        Expr *m = new_expr(EXPR_MEMBER, t);
        m->u.member.obj = obj;
        m->u.member.member = ce_strdup(ft->text);
        m->u.member.is_arrow = false;
        return m;
    }

    if (match(p, TOK_INT_LIT)) {
        Expr *e = new_expr(EXPR_INT, t);
        e->u.lit = ce_strdup(t->text);
        return e;
    }
    if (match(p, TOK_FLOAT_LIT)) {
        Expr *e = new_expr(EXPR_FLOAT, t);
        e->u.lit = ce_strdup(t->text);
        return e;
    }
    if (match(p, TOK_STR_LIT)) {
        Expr *e = new_expr(EXPR_STR, t);
        if (check(p, TOK_STR_LIT)) {
            char *acc = ce_strdup(t->text);
            while (check(p, TOK_STR_LIT)) {
                acc = join_attrs(acc, advance(p)->text);
            }
            e->u.lit = acc;
        } else {
            e->u.lit = ce_strdup(t->text);
        }
        return e;
    }
    if (match(p, TOK_CHAR_LIT)) {
        Expr *e = new_expr(EXPR_CHAR, t);
        e->u.lit = ce_strdup(t->text);
        return e;
    }

    /* va_arg(ap, Type) */
    if (check(p, TOK_IDENT) && strcmp(t->text, "va_arg") == 0 && peek_n(p, 1)->kind == TOK_LPAREN) {
        advance(p); /* va_arg */
        advance(p); /* ( */
        Expr *e = new_expr(EXPR_VA_ARG, t);
        e->u.va_arg_e.ap = parse_assign_expr(p);
        expect(p, TOK_COMMA, "',' in va_arg");
        e->u.va_arg_e.type = parse_type(p);
        expect(p, TOK_RPAREN, "')' after va_arg");
        return e;
    }

    /* transition(expr, Type<State>) */
    if (match(p, TOK_KW_TRANSITION)) {
        Expr *e = new_expr(EXPR_TRANSITION, t);
        expect(p, TOK_LPAREN, "'(' after transition");
        e->u.transition.target = parse_assign_expr(p);
        expect(p, TOK_COMMA, "',' in transition");
        e->u.transition.new_type = parse_type(p);
        expect(p, TOK_RPAREN, "')' after transition");
        return e;
    }

    /* sizeof(...) */
    if (match(p, TOK_KW_SIZEOF)) {
        Expr *e = new_expr(EXPR_SIZEOF, t);
        expect(p, TOK_LPAREN, "'(' after sizeof");
        if (starts_type(p)) {
            e->u.sizeof_e.is_type = true;
            e->u.sizeof_e.type = parse_type(p);
        } else {
            e->u.sizeof_e.is_type = false;
            e->u.sizeof_e.operand = parse_expr(p);
        }
        expect(p, TOK_RPAREN, "')' after sizeof");
        return e;
    }

    /* Bare initializer list { .a = 1, ... } */
    if (check(p, TOK_LBRACE)) {
        Expr *e = new_expr(EXPR_STRUCT_LIT, t);
        parse_field_inits(p, &e->u.struct_lit.inits, &e->u.struct_lit.init_count, &e->u.struct_lit.init_cap);
        return e;
    }

    /* Parenthesized expr, cast (Type)expr, or compound literal (Type){ ... } */
    if (match(p, TOK_LPAREN)) {
        if (starts_type(p)) {
            TypeRef *ty = parse_type(p);
            expect(p, TOK_RPAREN, "')' after type");
            if (check(p, TOK_LBRACE)) {
                Expr *e = new_expr(EXPR_STRUCT_LIT, t);
                e->u.struct_lit.type = ty;
                parse_field_inits(p, &e->u.struct_lit.inits, &e->u.struct_lit.init_count, &e->u.struct_lit.init_cap);
                return e;
            }
            Expr *e = new_expr(EXPR_CAST, t);
            e->u.cast.type = ty;
            /* Parse unary operand */
            e->u.cast.operand = parse_unary(p);
            return e;
        }
        Expr *inner = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        return inner;
    }

    /* Choice literal: fn.Result::Variant { ... }, Choice::Variant { ... },
     * Struct literal: Type<State> { ... },
     * Unqualified variant literal inside a choice-returning fn: Variant { ... },
     * or plain identifier */
    if (is_fn_result_type(p) && peek_n(p, 3)->kind == TOK_COLONCOLON) {
        const Token *fn = advance(p);
        advance(p); /* '.' */
        advance(p); /* 'Result' */
        advance(p); /* '::' */
        const Token *v = peek(p);
        expect(p, TOK_IDENT, "variant name after '::'");
        Expr *e = new_expr(EXPR_CHOICE_LIT, t);
        char buf[256];
        snprintf(buf, sizeof(buf), "%s_Result", fn->text);
        e->u.choice_lit.choice_name = ce_strdup(buf);
        e->u.choice_lit.variant_name = ce_strdup(v->text);
        if (check(p, TOK_LBRACE)) {
            parse_field_inits(p, &e->u.choice_lit.inits, &e->u.choice_lit.init_count, &e->u.choice_lit.init_cap);
        }
        return e;
    }

    if (check(p, TOK_IDENT) && is_known_type(p, t->text) &&
        (peek_n(p, 1)->kind == TOK_LT || peek_n(p, 1)->kind == TOK_LBRACE)) {
        TypeRef *ty = parse_type(p);
        Expr *e = new_expr(EXPR_STRUCT_LIT, t);
        e->u.struct_lit.type = ty;
        parse_field_inits(p, &e->u.struct_lit.inits, &e->u.struct_lit.init_count, &e->u.struct_lit.init_cap);
        return e;
    }

    if (match(p, TOK_IDENT)) {
        if (match(p, TOK_COLONCOLON)) {
            const Token *v = peek(p);
            expect(p, TOK_IDENT, "variant name after '::'");
            Expr *e = new_expr(EXPR_CHOICE_LIT, t);
            e->u.choice_lit.choice_name = ce_strdup(t->text);
            e->u.choice_lit.variant_name = ce_strdup(v->text);
            if (check(p, TOK_LBRACE)) {
                parse_field_inits(p, &e->u.choice_lit.inits, &e->u.choice_lit.init_count, &e->u.choice_lit.init_cap);
            }
            return e;
        }
        /* Unqualified variant literal: Ok { .sock = s } or FatalError { errno } */
        if (check(p, TOK_LBRACE)) {
            Expr *e = new_expr(EXPR_CHOICE_LIT, t);
            e->u.choice_lit.choice_name = NULL; /* resolved against cur_func return choice */
            e->u.choice_lit.variant_name = ce_strdup(t->text);
            parse_field_inits(p, &e->u.choice_lit.inits, &e->u.choice_lit.init_count, &e->u.choice_lit.init_cap);
            return e;
        }
        Expr *e = new_expr(EXPR_IDENT, t);
        e->u.lit = ce_strdup(t->text);
        return e;
    }

    parse_error(p, t, "expression");
    advance(p);
    Expr *err_e = new_expr(EXPR_INT, t);
    err_e->u.lit = ce_strdup("0");
    return err_e;
}

static Expr *parse_postfix(Parser *p) {
    Expr *e = parse_primary(p);
    for (;;) {
        const Token *t = peek(p);
        if (match(p, TOK_LPAREN)) {
            Expr *c = new_expr(EXPR_CALL, t);
            c->u.call.callee = e;
            if (!check(p, TOK_RPAREN)) {
                do {
                    Expr *arg = parse_assign_expr(p);
                    DA_PUSH(c->u.call.args, c->u.call.arg_count, c->u.call.arg_cap, arg);
                } while (match(p, TOK_COMMA));
            }
            expect(p, TOK_RPAREN, "')' after call arguments");
            e = c;
        } else if (match(p, TOK_DOT) || match(p, TOK_ARROW)) {
            bool is_arrow = (t->kind == TOK_ARROW);
            const Token *m = peek(p);
            expect(p, TOK_IDENT, "member name");
            Expr *mem = new_expr(EXPR_MEMBER, t);
            mem->u.member.obj = e;
            mem->u.member.member = ce_strdup(m->text);
            mem->u.member.is_arrow = is_arrow;
            e = mem;
        } else if (match(p, TOK_LBRACKET)) {
            /* Slice operation: a[..], a[..end], a[start..], a[start..end], or index a[i] */
            if (match(p, TOK_DOTDOT)) {
                Expr *sl = new_expr(EXPR_SLICE_OP, t);
                sl->u.slice_op.obj = e;
                sl->u.slice_op.start = NULL;
                if (!check(p, TOK_RBRACKET)) {
                    sl->u.slice_op.end = parse_expr(p);
                }
                expect(p, TOK_RBRACKET, "']'");
                e = sl;
            } else {
                Expr *first = parse_expr(p);
                if (match(p, TOK_DOTDOT)) {
                    Expr *sl = new_expr(EXPR_SLICE_OP, t);
                    sl->u.slice_op.obj = e;
                    sl->u.slice_op.start = first;
                    if (!check(p, TOK_RBRACKET)) {
                        sl->u.slice_op.end = parse_expr(p);
                    }
                    expect(p, TOK_RBRACKET, "']'");
                    e = sl;
                } else {
                    Expr *idx = new_expr(EXPR_INDEX, t);
                    idx->u.index.obj = e;
                    idx->u.index.index = first;
                    expect(p, TOK_RBRACKET, "']'");
                    e = idx;
                }
            }
        } else if (match(p, TOK_PLUSPLUS) || match(p, TOK_MINUSMINUS)) {
            Expr *u = new_expr(EXPR_UNARY, t);
            u->u.unary.op = t->kind;
            u->u.unary.is_postfix = true;
            u->u.unary.operand = e;
            e = u;
        } else {
            break;
        }
    }
    return e;
}

static Expr *parse_unary(Parser *p) {
    const Token *t = peek(p);
    if (t->kind == TOK_MINUS || t->kind == TOK_PLUS || t->kind == TOK_NOT ||
        t->kind == TOK_TILDE || t->kind == TOK_AMP || t->kind == TOK_STAR ||
        t->kind == TOK_PLUSPLUS || t->kind == TOK_MINUSMINUS) {
        advance(p);
        Expr *u = new_expr(EXPR_UNARY, t);
        u->u.unary.op = t->kind;
        u->u.unary.is_postfix = false;
        if (t->kind == TOK_AMP && match(p, TOK_KW_COMPACT)) {
            u->u.unary.is_compact_addr = true;
        }
        u->u.unary.operand = parse_unary(p);
        return u;
    }
    return parse_postfix(p);
}

static int bin_prec(TokenKind k) {
    switch (k) {
        case TOK_OR:      return 1;
        case TOK_AND:     return 2;
        case TOK_PIPE:    return 3;
        case TOK_CARET:   return 4;
        case TOK_AMP:     return 5;
        case TOK_EQ:
        case TOK_NEQ:     return 6;
        case TOK_LT:
        case TOK_GT:
        case TOK_LE:
        case TOK_GE:      return 7;
        case TOK_SHL:
        case TOK_SHR:     return 8;
        case TOK_PLUS:
        case TOK_MINUS:   return 9;
        case TOK_STAR:
        case TOK_SLASH:
        case TOK_PERCENT: return 10;
        default:          return 0;
    }
}

static Expr *parse_binary(Parser *p, int min_prec) {
    Expr *lhs = parse_unary(p);
    for (;;) {
        const Token *op = peek(p);
        int prec = bin_prec(op->kind);
        if (prec == 0 || prec < min_prec) break;
        advance(p);
        Expr *rhs = parse_binary(p, prec + 1);
        Expr *b = new_expr(EXPR_BINARY, op);
        b->u.binary.op = op->kind;
        b->u.binary.lhs = lhs;
        b->u.binary.rhs = rhs;
        lhs = b;
    }
    return lhs;
}

static Expr *parse_ternary(Parser *p) {
    Expr *cond = parse_binary(p, 1);
    if (match(p, TOK_QUESTION)) {
        Expr *e = new_expr(EXPR_TERNARY, peek(p));
        e->u.ternary.cond = cond;
        e->u.ternary.then_e = parse_expr(p);
        expect(p, TOK_COLON, "':' in ternary");
        e->u.ternary.else_e = parse_ternary(p);
        return e;
    }
    return cond;
}

static char *parse_optional_borrow_owner(Parser *p) {
    if (!match(p, TOK_KW_BORROW)) return NULL;
    expect(p, TOK_LPAREN, "'(' after borrow");
    const Token *own = peek(p);
    char *owner_name = NULL;
    if (expect(p, TOK_IDENT, "owner variable name in borrow(owner)")) {
        owner_name = ce_strdup(own->text);
    }
    expect(p, TOK_RPAREN, "')' after borrow owner");
    return owner_name;
}

static Expr *parse_assign_expr(Parser *p) {
    Expr *lhs = parse_ternary(p);
    const Token *op = peek(p);
    if (op->kind == TOK_ASSIGN || op->kind == TOK_PLUS_EQ || op->kind == TOK_MINUS_EQ ||
        op->kind == TOK_STAR_EQ || op->kind == TOK_SLASH_EQ || op->kind == TOK_PERCENT_EQ ||
        op->kind == TOK_PIPE_EQ || op->kind == TOK_AMP_EQ || op->kind == TOK_CARET_EQ ||
        op->kind == TOK_SHL_EQ || op->kind == TOK_SHR_EQ) {
        advance(p);
        char *borrow_owner = (op->kind == TOK_ASSIGN) ? parse_optional_borrow_owner(p) : NULL;
        Expr *rhs = parse_assign_expr(p);
        Expr *a = new_expr(EXPR_ASSIGN, op);
        a->u.assign.op = op->kind;
        a->u.assign.lhs = lhs;
        a->u.assign.rhs = rhs;
        a->u.assign.borrow_owner = borrow_owner;
        return a;
    }
    return lhs;
}

static Expr *parse_expr(Parser *p) {
    return parse_assign_expr(p);
}

/* =========================================================================
 * Statements
 * ========================================================================= */
static Stmt *parse_var_decl(Parser *p, bool consume_semi) {
    const Token *start = peek(p);
    char *prefix_attrs = parse_attr_text(p);
    bool is_linear_decl = match(p, TOK_KW_LINEAR);
    if (!prefix_attrs) prefix_attrs = parse_attr_text(p);
    TypeRef *base_ty = parse_type(p);

    TypeRef *ty = typeref_clone(base_ty);
    char *vname = NULL;
    if (!parse_optional_fn_ptr(p, ty, &vname)) {
        const Token *nm = peek(p);
        expect(p, TOK_IDENT, "variable name");
        vname = ce_strdup(nm->text);
        parse_optional_array_suffix(p, ty);
    }
    char *suffix_attrs = parse_attr_text(p);

    Stmt *first = new_stmt(STMT_VAR_DECL, start);
    first->u.var_decl.type = ty;
    first->u.var_decl.name = vname;
    first->u.var_decl.is_linear_decl = is_linear_decl;
    if (is_linear_decl && base_ty->is_list) base_ty->is_linear_list = true;
    first->u.var_decl.prefix_attrs = prefix_attrs;
    first->u.var_decl.suffix_attrs = suffix_attrs;
    if (match(p, TOK_ASSIGN)) {
        first->u.var_decl.borrow_owner = parse_optional_borrow_owner(p);
        first->u.var_decl.init = parse_expr(p);
    }

    /* Support multi-variable declarations: int a = 1, b = 2, *c = NULL; */
    if (check(p, TOK_COMMA)) {
        Stmt *multi = new_stmt(STMT_MULTI_DECL, start);
        DA_PUSH(multi->u.multi_decl.decls, multi->u.multi_decl.count, multi->u.multi_decl.cap, first);
        while (match(p, TOK_COMMA)) {
            TypeRef *nty = typeref_clone(base_ty);
            nty->pointer_depth = 0;
            while (match(p, TOK_STAR)) nty->pointer_depth++;
            const Token *nm2 = peek(p);
            expect(p, TOK_IDENT, "variable name");
            parse_optional_array_suffix(p, nty);
            Stmt *d2 = new_stmt(STMT_VAR_DECL, nm2);
            d2->u.var_decl.type = nty;
            d2->u.var_decl.name = ce_strdup(nm2->text);
            d2->u.var_decl.is_linear_decl = is_linear_decl;
            if (is_linear_decl && d2->u.var_decl.type->is_list) d2->u.var_decl.type->is_linear_list = true;
            if (match(p, TOK_ASSIGN)) {
                d2->u.var_decl.borrow_owner = parse_optional_borrow_owner(p);
                d2->u.var_decl.init = parse_expr(p);
            }
            DA_PUSH(multi->u.multi_decl.decls, multi->u.multi_decl.count, multi->u.multi_decl.cap, d2);
        }
        if (consume_semi) {
            expect(p, TOK_SEMI, "';' after variable declaration");
        }
        return multi;
    }

    if (consume_semi) {
        expect(p, TOK_SEMI, "';' after variable declaration");
    }
    return first;
}

/* Lookahead for state-switch case: Type<State [| State...]> [bind_name] : */
static bool is_state_case_start(Parser *p) {
    if (peek_n(p, 0)->kind != TOK_IDENT || peek_n(p, 1)->kind != TOK_LT) return false;
    size_t k = 2;
    if (peek_n(p, k)->kind != TOK_IDENT) return false;
    k++;
    while (peek_n(p, k)->kind == TOK_PIPE) {
        k++;
        if (peek_n(p, k)->kind != TOK_IDENT) return false;
        k++;
    }
    if (peek_n(p, k)->kind != TOK_GT) return false;
    k++;
    if (peek_n(p, k)->kind == TOK_IDENT) k++;
    return peek_n(p, k)->kind == TOK_COLON;
}

static void parse_switch_cases(Parser *p, SwitchCase **out_cases, size_t *out_count, size_t *out_cap) {
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        const Token *ct = peek(p);
        SwitchCase sc = {0};
        sc.line = ct->line;
        sc.col = ct->col;

        if (match(p, TOK_KW_DEFAULT)) {
            sc.is_default = true;
            expect(p, TOK_COLON, "':' after default");
        } else if (match(p, TOK_KW_CASE)) {
            /* Detect state case: case Type<State> [bind_name]:
             * or choice case:
             *   case Choice::Variant(a, b):
             *   case Choice::Variant:
             *   case Variant(a, b):
             *   case Variant:  (resolved later by checker if scrutinee is a choice)
             */
            if (is_state_case_start(p)) {
                sc.is_state_case = true;
                sc.state_type = parse_type(p);
                if (check(p, TOK_IDENT)) {
                    sc.state_bind_name = ce_strdup(advance(p)->text);
                }
                expect(p, TOK_COLON, "':' after state case");
            } else if (is_fn_result_type(p) && peek_n(p, 3)->kind == TOK_COLONCOLON) {
                sc.is_choice_case = true;
                const Token *fn = advance(p);
                advance(p); /* . */
                advance(p); /* Result */
                advance(p); /* :: */
                char buf[256];
                snprintf(buf, sizeof(buf), "%s_Result", fn->text);
                sc.choice_name = ce_strdup(buf);
                const Token *v = peek(p);
                if (expect(p, TOK_IDENT, "variant name")) {
                    sc.variant_name = ce_strdup(v->text);
                }
                if (match(p, TOK_LPAREN)) {
                    if (!check(p, TOK_RPAREN)) {
                        do {
                            bool is_ref = match(p, TOK_AMP);
                            const Token *b = peek(p);
                            if (expect(p, TOK_IDENT, "binding name")) {
                                size_t ref_cnt = sc.binding_count;
                                size_t ref_cap = sc.binding_cap;
                                DA_PUSH(sc.bindings, sc.binding_count, sc.binding_cap, ce_strdup(b->text));
                                DA_PUSH(sc.binding_ref_kind, ref_cnt, ref_cap, is_ref ? 1 : 0);
                            }
                        } while (match(p, TOK_COMMA));
                    }
                    expect(p, TOK_RPAREN, "')' after variant bindings");
                }
                expect(p, TOK_COLON, "':' after case");
            } else if (check(p, TOK_IDENT) && peek_n(p, 1)->kind == TOK_COLONCOLON) {
                sc.is_choice_case = true;
                sc.choice_name = ce_strdup(advance(p)->text);
                advance(p); /* :: */
                const Token *v = peek(p);
                if (expect(p, TOK_IDENT, "variant name")) {
                    sc.variant_name = ce_strdup(v->text);
                }
                if (match(p, TOK_LPAREN)) {
                    if (!check(p, TOK_RPAREN)) {
                        do {
                            bool is_ref = match(p, TOK_AMP);
                            const Token *b = peek(p);
                            if (expect(p, TOK_IDENT, "binding name")) {
                                size_t ref_cnt = sc.binding_count;
                                size_t ref_cap = sc.binding_cap;
                                DA_PUSH(sc.bindings, sc.binding_count, sc.binding_cap, ce_strdup(b->text));
                                DA_PUSH(sc.binding_ref_kind, ref_cnt, ref_cap, is_ref ? 1 : 0);
                            }
                        } while (match(p, TOK_COMMA));
                    }
                    expect(p, TOK_RPAREN, "')' after variant bindings");
                }
                expect(p, TOK_COLON, "':' after case");
            } else if (check(p, TOK_IDENT) && peek_n(p, 1)->kind == TOK_LPAREN) {
                sc.is_choice_case = true;
                sc.variant_name = ce_strdup(advance(p)->text);
                advance(p); /* ( */
                if (!check(p, TOK_RPAREN)) {
                    do {
                        bool is_ref = match(p, TOK_AMP);
                        const Token *b = peek(p);
                        if (expect(p, TOK_IDENT, "binding name")) {
                            size_t ref_cnt = sc.binding_count;
                            size_t ref_cap = sc.binding_cap;
                            DA_PUSH(sc.bindings, sc.binding_count, sc.binding_cap, ce_strdup(b->text));
                            DA_PUSH(sc.binding_ref_kind, ref_cnt, ref_cap, is_ref ? 1 : 0);
                        }
                    } while (match(p, TOK_COMMA));
                }
                expect(p, TOK_RPAREN, "')' after variant bindings");
                expect(p, TOK_COLON, "':' after case");
            } else {
                sc.case_expr = parse_expr(p);
                expect(p, TOK_COLON, "':' after case expression");
            }
        } else {
            parse_error(p, ct, "'case' or 'default'");
            advance(p);
            continue;
        }

        while (!check(p, TOK_KW_CASE) && !check(p, TOK_KW_DEFAULT) &&
               !check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
            size_t before = p->pos;
            Stmt *st = parse_stmt(p);
            if (p->pos == before) recover_and_skip(p);
            DA_PUSH(sc.stmts, sc.stmt_count, sc.stmt_cap, st);
        }

        DA_PUSH(*out_cases, *out_count, *out_cap, sc);
    }
}

static Stmt *parse_switch(Parser *p) {
    const Token *start = advance(p); /* 'switch' */
    Stmt *s = new_stmt(STMT_SWITCH, start);
    expect(p, TOK_LPAREN, "'(' after switch");
    s->u.switch_s.scrutinee = parse_expr(p);
    expect(p, TOK_RPAREN, "')' after switch expression");
    expect(p, TOK_LBRACE, "'{' after switch");
    parse_switch_cases(p, &s->u.switch_s.cases, &s->u.switch_s.case_count, &s->u.switch_s.case_cap);
    expect(p, TOK_RBRACE, "'}' after switch");
    return s;
}

/* Lookahead for flat choice destructuring: [Choice::]Variant(a, b) = expr else { ... } */
static bool is_choice_bind_start(Parser *p) {
    size_t k = 0;
    if (peek_n(p, k)->kind != TOK_IDENT) return false;
    k++;
    if (peek_n(p, k)->kind == TOK_COLONCOLON) {
        k++;
        if (peek_n(p, k)->kind != TOK_IDENT) return false;
        k++;
    }
    if (peek_n(p, k)->kind != TOK_LPAREN) return false;
    k++;
    if (peek_n(p, k)->kind != TOK_RPAREN) {
        for (;;) {
            if (peek_n(p, k)->kind == TOK_AMP) k++;
            if (peek_n(p, k)->kind != TOK_IDENT) return false;
            k++;
            if (peek_n(p, k)->kind == TOK_COMMA) {
                k++;
            } else {
                break;
            }
        }
    }
    if (peek_n(p, k)->kind != TOK_RPAREN) return false;
    k++;
    return peek_n(p, k)->kind == TOK_ASSIGN;
}

static Stmt *parse_choice_bind(Parser *p) {
    const Token *t = peek(p);
    Stmt *s = new_stmt(STMT_CHOICE_BIND, t);
    s->u.choice_bind.bind_case.line = t->line;
    s->u.choice_bind.bind_case.col = t->col;
    s->u.choice_bind.bind_case.is_choice_case = true;

    const Token *first = advance(p);
    if (match(p, TOK_COLONCOLON)) {
        s->u.choice_bind.bind_case.choice_name = ce_strdup(first->text);
        const Token *v = peek(p);
        if (expect(p, TOK_IDENT, "variant name")) {
            s->u.choice_bind.bind_case.variant_name = ce_strdup(v->text);
        }
    } else {
        s->u.choice_bind.bind_case.variant_name = ce_strdup(first->text);
    }

    expect(p, TOK_LPAREN, "'(' after variant name");
    if (!check(p, TOK_RPAREN)) {
        do {
            bool is_ref = match(p, TOK_AMP);
            const Token *b = peek(p);
            if (expect(p, TOK_IDENT, "binding name")) {
                size_t ref_cnt = s->u.choice_bind.bind_case.binding_count;
                size_t ref_cap = s->u.choice_bind.bind_case.binding_cap;
                DA_PUSH(s->u.choice_bind.bind_case.bindings,
                        s->u.choice_bind.bind_case.binding_count,
                        s->u.choice_bind.bind_case.binding_cap,
                        ce_strdup(b->text));
                DA_PUSH(s->u.choice_bind.bind_case.binding_ref_kind, ref_cnt, ref_cap, is_ref ? 1 : 0);
            }
        } while (match(p, TOK_COMMA));
    }
    expect(p, TOK_RPAREN, "')' after variant bindings");
    expect(p, TOK_ASSIGN, "'=' after variant destructuring");
    s->u.choice_bind.borrow_owner = parse_optional_borrow_owner(p);
    s->u.choice_bind.rhs = parse_expr(p);
    if (match(p, TOK_KW_ELSE)) {
        expect(p, TOK_LBRACE, "'{' after 'else'");
        parse_switch_cases(p, &s->u.choice_bind.cases, &s->u.choice_bind.case_count, &s->u.choice_bind.case_cap);
        expect(p, TOK_RBRACE, "'}' after else cases");
        match(p, TOK_SEMI);
    } else {
        expect(p, TOK_SEMI, "';' or 'else' after choice destructuring");
    }
    return s;
}

static Stmt *parse_stmt(Parser *p) {
    const Token *t = peek(p);

    if (check(p, TOK_LBRACE)) {
        return parse_block(p);
    }
    if (match(p, TOK_SEMI)) {
        return new_stmt(STMT_EMPTY, t);
    }
    if (match(p, TOK_KW_IF)) {
        Stmt *s = new_stmt(STMT_IF, t);
        expect(p, TOK_LPAREN, "'(' after if");
        s->u.if_s.cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')' after if condition");
        s->u.if_s.then_s = parse_stmt(p);
        if (match(p, TOK_KW_ELSE)) {
            s->u.if_s.else_s = parse_stmt(p);
        }
        return s;
    }
    if (match(p, TOK_KW_WHILE)) {
        Stmt *s = new_stmt(STMT_WHILE, t);
        expect(p, TOK_LPAREN, "'(' after while");
        s->u.while_s.cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')' after while condition");
        s->u.while_s.body = parse_stmt(p);
        return s;
    }
    if (match(p, TOK_KW_DO)) {
        Stmt *s = new_stmt(STMT_DO_WHILE, t);
        s->u.while_s.body = parse_stmt(p);
        expect(p, TOK_KW_WHILE, "'while' after do body");
        expect(p, TOK_LPAREN, "'(' after while");
        s->u.while_s.cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')' after do-while condition");
        expect(p, TOK_SEMI, "';' after do-while");
        return s;
    }
    if (match(p, TOK_KW_FOR)) {
        Stmt *s = new_stmt(STMT_FOR, t);
        expect(p, TOK_LPAREN, "'(' after for");
        if (!match(p, TOK_SEMI)) {
            if (check(p, TOK_KW_LINEAR) || starts_type(p)) {
                s->u.for_s.init = parse_var_decl(p, true);
            } else {
                Stmt *es = new_stmt(STMT_EXPR, peek(p));
                es->u.expr_s.expr = parse_expr(p);
                expect(p, TOK_SEMI, "';' after for-init");
                s->u.for_s.init = es;
            }
        }
        if (!check(p, TOK_SEMI)) {
            s->u.for_s.cond = parse_expr(p);
        }
        expect(p, TOK_SEMI, "';' after for-condition");
        if (!check(p, TOK_RPAREN)) {
            s->u.for_s.post = parse_expr(p);
        }
        expect(p, TOK_RPAREN, "')' after for");
        s->u.for_s.body = parse_stmt(p);
        return s;
    }
    if (check(p, TOK_KW_SWITCH)) {
        return parse_switch(p);
    }
    if (match(p, TOK_KW_RETURN)) {
        Stmt *s = new_stmt(STMT_RETURN, t);
        if (!check(p, TOK_SEMI)) {
            s->u.ret_s.expr = parse_expr(p);
        }
        if (s->u.ret_s.expr && check(p, TOK_LBRACE)) {
            s->u.ret_s.with_alias = ce_strdup("__ce_with");
            s->u.ret_s.with_body = parse_block(p);
            match(p, TOK_SEMI);
            return s;
        }
        expect(p, TOK_SEMI, "';' after return");
        return s;
    }
    if (match(p, TOK_KW_BREAK)) {
        expect(p, TOK_SEMI, "';' after break");
        return new_stmt(STMT_BREAK, t);
    }
    if (match(p, TOK_KW_CONTINUE)) {
        expect(p, TOK_SEMI, "';' after continue");
        return new_stmt(STMT_CONTINUE, t);
    }
    if (match(p, TOK_KW_GOTO)) {
        Stmt *s = new_stmt(STMT_GOTO, t);
        const Token *lbl = peek(p);
        if (expect(p, TOK_IDENT, "label name")) {
            s->u.goto_s.label = ce_strdup(lbl->text);
        }
        expect(p, TOK_SEMI, "';' after goto");
        return s;
    }
    if (match(p, TOK_KW_DEFER)) {
        if (match(p, TOK_KW_RETURN)) {
            Stmt *s = new_stmt(STMT_RETURN, t);
            s->u.ret_s.defer_first = true;
            if (!check(p, TOK_SEMI)) {
                s->u.ret_s.expr = parse_expr(p);
            }
            expect(p, TOK_SEMI, "';' after defer return");
            return s;
        }
        Stmt *s = new_stmt(STMT_DEFER, t);
        if (match(p, TOK_LPAREN)) {
            const Token *nm = peek(p);
            if (expect(p, TOK_IDENT, "defer name")) {
                s->u.defer_s.name = ce_strdup(nm->text);
            }
            expect(p, TOK_RPAREN, "')' after defer name");
        }
        s->u.defer_s.body = parse_stmt(p);
        return s;
    }
    if (match(p, TOK_KW_CANCEL)) {
        Stmt *s = new_stmt(STMT_CANCEL, t);
        expect(p, TOK_LPAREN, "'(' after cancel");
        const Token *nm = peek(p);
        if (expect(p, TOK_IDENT, "defer name")) {
            s->u.cancel_s.name = ce_strdup(nm->text);
        }
        expect(p, TOK_RPAREN, "')' after cancel");
        expect(p, TOK_SEMI, "';' after cancel");
        return s;
    }
    if (match(p, TOK_KW_FORGET)) {
        Stmt *s = new_stmt(STMT_FORGET, t);
        expect(p, TOK_LPAREN, "'(' after forget");
        s->u.forget_s.target = parse_expr(p);
        expect(p, TOK_RPAREN, "')' after forget");
        expect(p, TOK_SEMI, "';' after forget");
        return s;
    }
    if (check(p, TOK_KW_ASM)) {
        Stmt *s = new_stmt(STMT_ASM, t);
        s->u.asm_s.code = parse_asm_text(p);
        return s;
    }
    if (match(p, TOK_KW_BORROW)) {
        parse_error(p, t, "'borrow(owner)' goes after '=': write 'Type name = borrow(owner) expr;'");
        if (match(p, TOK_LPAREN)) {
            if (!check(p, TOK_RPAREN)) advance(p);
            match(p, TOK_RPAREN);
        }
        if (starts_type(p)) return parse_var_decl(p, true);
        Stmt *s = new_stmt(STMT_EMPTY, t);
        return s;
    }

    /* Label: ident ':' stmt */
    if (check(p, TOK_IDENT) && peek_n(p, 1)->kind == TOK_COLON) {
        const Token *lbl = advance(p);
        advance(p); /* ':' */
        Stmt *s = new_stmt(STMT_LABEL, lbl);
        s->u.label_s.label = ce_strdup(lbl->text);
        if (!check(p, TOK_RBRACE)) {
            s->u.label_s.stmt = parse_stmt(p);
        }
        return s;
    }

    /* Flat choice destructuring: Variant(x, y) = expr else { case ... }; */
    if (is_choice_bind_start(p)) {
        return parse_choice_bind(p);
    }

    /* Local variable declaration */
    if (check(p, TOK_KW_LINEAR) || starts_type(p) || is_attr_start(p)) {
        return parse_var_decl(p, true);
    }

    /* Expression statement */
    Stmt *s = new_stmt(STMT_EXPR, t);
    s->u.expr_s.expr = parse_expr(p);
    expect(p, TOK_SEMI, "';' after expression");
    return s;
}

static Stmt *parse_block(Parser *p) {
    const Token *start = peek(p);
    expect(p, TOK_LBRACE, "'{'");
    Stmt *b = new_stmt(STMT_BLOCK, start);
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        size_t before = p->pos;
        Stmt *st = parse_stmt(p);
        if (p->pos == before) recover_and_skip(p);
        DA_PUSH(b->u.block.stmts, b->u.block.count, b->u.block.cap, st);
    }
    expect(p, TOK_RBRACE, "'}'");
    return b;
}

/* =========================================================================
 * Top-Level Declarations
 * ========================================================================= */
static void parse_state_list(Parser *p, char ***states, size_t *count, size_t *cap) {
    if (match(p, TOK_LT)) {
        do {
            const Token *st = peek(p);
            if (expect(p, TOK_IDENT, "state name")) {
                DA_PUSH(*states, *count, *cap, ce_strdup(st->text));
            }
        } while (match(p, TOK_COMMA));
        expect(p, TOK_GT, "'>' after state list");
    }
}

static Decl *parse_struct_decl(Parser *p, bool is_linear, bool is_typedef, const Token *start) {
    expect(p, TOK_KW_STRUCT, "'struct'");
    Decl *d = new_decl(p, DECL_STRUCT, start);
    d->u.struct_d.is_linear = is_linear;
    d->u.struct_d.is_typedef = is_typedef;
    d->u.struct_d.pre_attrs = parse_attr_text(p);

    if (check(p, TOK_IDENT)) {
        d->u.struct_d.name = ce_strdup(advance(p)->text);
        register_type(p, d->u.struct_d.name);
    }

    parse_state_list(p, &d->u.struct_d.states, &d->u.struct_d.state_count, &d->u.struct_d.state_cap);

    expect(p, TOK_LBRACE, "'{' in struct");
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        size_t before = p->pos;
        FieldDecl fd = {0};
        fd.line = peek(p)->line;
        char *fpre = parse_attr_text(p);
        if (match(p, TOK_KW_LINEAR)) {
            fd.is_linear_decl = true;
        }
        fd.type = parse_type(p);
        if (fd.is_linear_decl && fd.type && fd.type->is_list) fd.type->is_linear_list = true;
        if (!parse_optional_fn_ptr(p, fd.type, &fd.name)) {
            const Token *fn = peek(p);
            if (expect(p, TOK_IDENT, "field name")) {
                fd.name = ce_strdup(fn->text);
            }
            parse_optional_array_suffix(p, fd.type);
        }
        char *fpost = parse_attr_text(p);
        fd.attrs = join_attrs(fpre, fpost);
        expect(p, TOK_SEMI, "';' after struct field");
        DA_PUSH(d->u.struct_d.fields, d->u.struct_d.field_count, d->u.struct_d.field_cap, fd);
        if (p->pos == before) recover_and_skip(p);
    }
    expect(p, TOK_RBRACE, "'}' after struct");

    char *post1 = parse_attr_text(p);
    if (is_typedef && check(p, TOK_IDENT)) {
        const Token *alias = advance(p);
        if (!d->u.struct_d.name) {
            d->u.struct_d.name = ce_strdup(alias->text);
        }
        register_type(p, alias->text);
    }
    char *post2 = parse_attr_text(p);
    d->u.struct_d.post_attrs = join_attrs(post1, post2);
    expect(p, TOK_SEMI, "';' after struct declaration");
    return d;
}

static void parse_choice_variants(Parser *p, Decl *d) {
    expect(p, TOK_LBRACE, "'{' in choice");
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        size_t before = p->pos;
        VariantDecl vd = {0};
        const Token *vn = peek(p);
        vd.line = vn->line;
        if (expect(p, TOK_IDENT, "variant name")) {
            vd.name = ce_strdup(vn->text);
        }
        if (match(p, TOK_LBRACE)) {
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
                size_t fbefore = p->pos;
                FieldDecl fd = {0};
                fd.line = peek(p)->line;
                if (match(p, TOK_KW_BORROW)) {
                    fd.is_borrow = true;
                }
                fd.type = parse_type(p);
                const Token *fn = peek(p);
                if (expect(p, TOK_IDENT, "variant field name")) {
                    fd.name = ce_strdup(fn->text);
                }
                parse_optional_array_suffix(p, fd.type);
                expect(p, TOK_SEMI, "';' after variant field");
                DA_PUSH(vd.fields, vd.field_count, vd.field_cap, fd);
                if (p->pos == fbefore) recover_and_skip(p);
            }
            expect(p, TOK_RBRACE, "'}' after variant fields");
        }
        match(p, TOK_SEMI); /* optional ';' after variant */
        DA_PUSH(d->u.choice_d.variants, d->u.choice_d.variant_count, d->u.choice_d.variant_cap, vd);
        if (p->pos == before) recover_and_skip(p);
    }
    expect(p, TOK_RBRACE, "'}' after choice");
}

static Decl *parse_func_tail(Parser *p, const Token *start, bool is_extern, bool is_static,
                             bool returns_linear, char *borrow_ret_param, TypeRef *ret_ty, const char *name) {
    Decl *d = new_decl(p, DECL_FUNC, start);
    d->u.func_d.is_extern = is_extern;
    d->u.func_d.is_static = is_static;
    d->u.func_d.returns_linear = returns_linear;
    if (returns_linear && ret_ty && ret_ty->is_list) ret_ty->is_linear_list = true;
    d->u.func_d.borrow_ret_param = borrow_ret_param;
    d->u.func_d.borrow_param_idx = -1;
    d->u.func_d.ret_type = ret_ty;
    d->u.func_d.name = ce_strdup(name);

    /* Parameter list */
    if (!check(p, TOK_RPAREN)) {
        if (check(p, TOK_KW_VOID) && peek_n(p, 1)->kind == TOK_RPAREN) {
            advance(p); /* (void) */
        } else {
            do {
                if (match(p, TOK_ELLIPSIS)) {
                    d->u.func_d.is_variadic = true;
                    break;
                }
                ParamDecl pd = {0};
                pd.line = peek(p)->line;
                char *ppre = parse_attr_text(p);
                while (check(p, TOK_KW_BORROW) || check(p, TOK_KW_RESTRICT) || check(p, TOK_KW_LINEAR)) {
                    if (match(p, TOK_KW_BORROW)) {
                        if (match(p, TOK_LPAREN)) {
                            const Token *ow = peek(p);
                            if (expect(p, TOK_IDENT, "owner parameter name in borrow(...)")) {
                                pd.borrow_owner = ce_strdup(ow->text);
                            }
                            expect(p, TOK_RPAREN, "')' after borrow owner");
                        } else {
                            pd.is_borrow = true;
                        }
                    } else if (match(p, TOK_KW_RESTRICT)) {
                        pd.is_restrict = true;
                    } else if (match(p, TOK_KW_LINEAR)) {
                        pd.is_linear_decl = true;
                    }
                }
                pd.type = parse_type(p);
                if (pd.is_linear_decl && pd.type && pd.type->is_list) pd.type->is_linear_list = true;
                if (!parse_optional_fn_ptr(p, pd.type, &pd.name)) {
                    if (check(p, TOK_IDENT) && !is_attr_start(p)) {
                        pd.name = ce_strdup(advance(p)->text);
                    }
                    parse_optional_array_suffix(p, pd.type);
                }
                char *ppost = parse_attr_text(p);
                pd.attrs = join_attrs(ppre, ppost);
                DA_PUSH(d->u.func_d.params, d->u.func_d.param_count, d->u.func_d.param_cap, pd);
            } while (match(p, TOK_COMMA));
        }
    }
    expect(p, TOK_RPAREN, "')' after parameter list");
    d->u.func_d.suffix_attrs = parse_attr_text(p);

    if (check(p, TOK_LBRACE)) {
        d->u.func_d.body = parse_block(p);
    } else {
        expect(p, TOK_SEMI, "';' or function body");
    }
    return d;
}

static void parse_choice_or_fn_result(Parser *p, Program *prog, bool is_linear, bool is_compact,
                                      bool is_extern, bool is_static, char *borrow_ret_param, const Token *start) {
    expect(p, TOK_KW_CHOICE, "'choice'");

    /* Inline function-scoped result:
     *   [extern|static] [borrow(param)] [compact] [linear] choice { ... } fn_name(params...) { ... }
     */
    if (check(p, TOK_LBRACE)) {
        Decl *cd = new_decl(p, DECL_CHOICE, start);
        cd->u.choice_d.is_linear = is_linear;
        cd->u.choice_d.is_compact = is_compact;
        parse_choice_variants(p, cd);

        const Token *fn_tok = peek(p);
        if (!expect(p, TOK_IDENT, "function name after inline choice")) {
            return;
        }
        char cname[256];
        snprintf(cname, sizeof(cname), "%s_Result", fn_tok->text);
        cd->u.choice_d.name = ce_strdup(cname);
        register_type(p, cd->u.choice_d.name);
        DA_PUSH(prog->decls, prog->count, prog->cap, cd);

        TypeRef *ret_ty = new_typeref();
        ret_ty->base_name = ce_strdup(cname);

        expect(p, TOK_LPAREN, "'(' after function name");
        Decl *fd = parse_func_tail(p, fn_tok, is_extern, is_static, is_linear, borrow_ret_param, ret_ty, fn_tok->text);
        DA_PUSH(prog->decls, prog->count, prog->cap, fd);
        return;
    }

    /* Standalone named choice: [compact] [linear] choice Name { ... }; */
    Decl *d = new_decl(p, DECL_CHOICE, start);
    d->u.choice_d.is_linear = is_linear;
    d->u.choice_d.is_compact = is_compact;
    const Token *nm = peek(p);
    if (expect(p, TOK_IDENT, "choice name")) {
        d->u.choice_d.name = ce_strdup(nm->text);
        register_type(p, d->u.choice_d.name);
    }
    parse_choice_variants(p, d);
    expect(p, TOK_SEMI, "';' after choice declaration");
    DA_PUSH(prog->decls, prog->count, prog->cap, d);
}

static Decl *parse_enum_decl(Parser *p, bool is_typedef, const Token *start) {
    expect(p, TOK_KW_ENUM, "'enum'");
    Decl *d = new_decl(p, DECL_ENUM, start);
    if (check(p, TOK_IDENT)) {
        d->u.enum_d.name = ce_strdup(advance(p)->text);
        register_type(p, d->u.enum_d.name);
    }
    expect(p, TOK_LBRACE, "'{' in enum");
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
        const Token *it = peek(p);
        if (expect(p, TOK_IDENT, "enum item")) {
            Expr *val = NULL;
            if (match(p, TOK_ASSIGN)) {
                val = parse_assign_expr(p);
            }
            size_t old_cap = d->u.enum_d.cap;
            DA_PUSH(d->u.enum_d.items, d->u.enum_d.count, d->u.enum_d.cap, ce_strdup(it->text));
            /* Keep values array in sync */
            if (d->u.enum_d.cap != old_cap) {
                d->u.enum_d.values = (Expr **)realloc(d->u.enum_d.values, d->u.enum_d.cap * sizeof(Expr *));
            }
            d->u.enum_d.values[d->u.enum_d.count - 1] = val;
        }
        if (!match(p, TOK_COMMA)) break;
    }
    expect(p, TOK_RBRACE, "'}' after enum");
    if (is_typedef && check(p, TOK_IDENT)) {
        const Token *alias = advance(p);
        if (!d->u.enum_d.name) d->u.enum_d.name = ce_strdup(alias->text);
        register_type(p, alias->text);
    }
    expect(p, TOK_SEMI, "';' after enum");
    return d;
}

static void normalize_path(char *path) {
    for (char *p = path; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    const char *segs[64];
    size_t seg_lens[64];
    int nseg = 0;
    bool is_abs = (path[0] == '/');
    char drive[3] = {0, 0, 0};
    const char *cur = path;
    if (cur[0] && cur[1] == ':') {
        drive[0] = cur[0];
        drive[1] = ':';
        cur += 2;
        if (*cur == '/') { is_abs = true; cur++; }
    } else if (is_abs) {
        cur++;
    }
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        const char *start = cur;
        while (*cur && *cur != '/') cur++;
        size_t len = (size_t)(cur - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (nseg > 0 && !(seg_lens[nseg - 1] == 2 && segs[nseg - 1][0] == '.' && segs[nseg - 1][1] == '.')) {
                nseg--;
                continue;
            }
            if (is_abs) continue;
        }
        if (nseg < 64) {
            segs[nseg] = start;
            seg_lens[nseg] = len;
            nseg++;
        }
    }
    char tmp[512];
    size_t pos = 0;
    if (drive[0]) { tmp[pos++] = drive[0]; tmp[pos++] = drive[1]; }
    if (is_abs) tmp[pos++] = '/';
    for (int i = 0; i < nseg; i++) {
        if (i > 0 && pos + 1 < sizeof(tmp)) tmp[pos++] = '/';
        size_t copy = seg_lens[i];
        if (pos + copy >= sizeof(tmp)) copy = sizeof(tmp) - pos - 1;
        memcpy(tmp + pos, segs[i], copy);
        pos += copy;
    }
    tmp[pos] = '\0';
    memcpy(path, tmp, pos + 1);
}

static void resolve_relative_path(const char *base_file, const char *rel, char *out, size_t outsz) {
    /* If rel is absolute (starts with / or X:), use as-is */
    if (rel[0] == '/' || rel[0] == '\\' || (rel[0] && rel[1] == ':')) {
        snprintf(out, outsz, "%s", rel);
        normalize_path(out);
        return;
    }
    const char *slash1 = strrchr(base_file, '/');
    const char *slash2 = strrchr(base_file, '\\');
    const char *slash = slash1 > slash2 ? slash1 : slash2;
    if (!slash) {
        snprintf(out, outsz, "%s", rel);
        normalize_path(out);
        return;
    }
    size_t dirlen = (size_t)(slash - base_file + 1);
    if (dirlen >= outsz) dirlen = outsz - 1;
    memcpy(out, base_file, dirlen);
    out[dirlen] = '\0';
    strncat(out, rel, outsz - strlen(out) - 1);
    normalize_path(out);
}

static bool already_imported(Parser *p, const char *path) {
    for (size_t i = 0; i < p->imported_count; i++) {
        if (strcmp(p->imported_files[i], path) == 0) return true;
    }
    return false;
}

/* Ancestor import chain: `import` is a visibility directive, so re-importing
 * a module already in the chain (a cycle) means "do nothing and move on" —
 * this guard exists purely to stop infinite parsing (issue #21). Each
 * recursive ce_parse() call gets a fresh Parser, so per-parser state cannot
 * see ancestors; track the chain process-wide instead. Push/pop are
 * stack-disciplined, so a linked list is the stack: no depth cap, no path
 * length cap. Nodes and paths are bump-allocated (ce_alloc/ce_strdup) and
 * never freed individually — pop only rewinds the head; the arena is
 * reclaimed wholesale at teardown.
 *
 * The chain is seeded with the compile root in ce_parse itself, so a module
 * that imports back into the root is recognized as a cycle too (issue #22):
 * without the root in the chain, the back-import re-parsed the root as a
 * second instance and pulled its own decls back with is_imported = true,
 * breaking encapsulation checks on the root's linear structs. */
typedef struct ImportLink {
    struct ImportLink *prev;
    const char *path;
} ImportLink;

static ImportLink *import_chain_head = NULL;

static void import_chain_push(const char *path) {
    ImportLink *link = (ImportLink *)ce_alloc(sizeof(ImportLink));
    link->path = ce_strdup(path);
    link->prev = import_chain_head;
    import_chain_head = link;
}

static void import_chain_pop(void) {
    import_chain_head = import_chain_head->prev;
}

static bool import_in_chain(const char *path) {
    for (ImportLink *l = import_chain_head; l; l = l->prev) {
        if (strcmp(l->path, path) == 0) return true;
    }
    return false;
}

static void handle_import(Parser *p, Program *prog, const Token *start) {
    const Token *ptok = peek(p);
    if (!expect(p, TOK_STR_LIT, "string path after 'import'")) return;
    expect(p, TOK_SEMI, "';' after import");

    /* Strip surrounding quotes from string literal */
    size_t slen = strlen(ptok->text);
    char *rel = (slen >= 2) ? ce_strndup(ptok->text + 1, slen - 2) : ce_strdup("");

    /* Emit DECL_IMPORT so codegen writes #include "<stem>.h" */
    Decl *imp = new_decl(p, DECL_IMPORT, start);
    imp->u.import_path = rel;
    DA_PUSH(prog->decls, prog->count, prog->cap, imp);

    char full_path[512];
    resolve_relative_path(p->filename, rel, full_path, sizeof(full_path));

    /* `import` is a visibility directive: if the module is already in the
     * ancestor chain (a cycle), it is already being parsed and its public
     * decls will be pulled in when it finishes — do nothing and move on
     * (issue #21; the C side handles cycles via #pragma once headers and
     * the cycle-safe build graph) */
    if (import_in_chain(full_path)) return;

    if (already_imported(p, full_path)) return;
    DA_PUSH(p->imported_files, p->imported_count, p->imported_cap, ce_strdup(full_path));

    char *src = ce_read_file(full_path);
    if (!src) {
        fprintf(stderr, "%s:%d:%d: error: cannot open imported module '%s' (resolved '%s')\n",
                p->filename, ptok->line, ptok->col, rel, full_path);
        (*p->err_count)++;
        return;
    }

    TokenList itoks = ce_lex(src, full_path, p->err_count);
    import_chain_push(full_path);
    Program *iprog = ce_parse(&itoks, ce_strdup(full_path), p->err_count);
    import_chain_pop();
    free(src);

    /* Record transitive imports first, then this module */
    for (size_t i = 0; i < iprog->imported_count; i++) {
        bool seen = false;
        for (size_t j = 0; j < prog->imported_count; j++) {
            if (strcmp(prog->imported_paths[j], iprog->imported_paths[i]) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            DA_PUSH(prog->imported_paths, prog->imported_count, prog->imported_cap,
                    ce_strdup(iprog->imported_paths[i]));
        }
    }
    {
        bool seen = false;
        for (size_t j = 0; j < prog->imported_count; j++) {
            if (strcmp(prog->imported_paths[j], full_path) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            DA_PUSH(prog->imported_paths, prog->imported_count, prog->imported_cap, ce_strdup(full_path));
        }
    }

    /* Pull public declarations from imported module into current program & type table */
    for (size_t i = 0; i < iprog->count; i++) {
        Decl *d = iprog->decls[i];
        if (d->kind == DECL_PREPROC || d->kind == DECL_IMPORT) continue;
        if (d->kind == DECL_FUNC && d->u.func_d.is_static) continue;
        if (d->kind == DECL_GLOBAL_VAR && d->u.var_d.is_static) continue;

        d->is_imported = true;
        if (d->kind == DECL_FUNC) {
            d->u.func_d.body = NULL; /* only import signature */
        }
        if (d->kind == DECL_STRUCT && d->u.struct_d.name) register_type(p, d->u.struct_d.name);
        else if (d->kind == DECL_CHOICE && d->u.choice_d.name) register_type(p, d->u.choice_d.name);
        else if (d->kind == DECL_EXTERN_TYPE && d->u.extern_type.name) register_type(p, d->u.extern_type.name);
        else if (d->kind == DECL_TYPEDEF && d->u.typedef_d.alias) register_type(p, d->u.typedef_d.alias);
        else if (d->kind == DECL_ENUM && d->u.enum_d.name) register_type(p, d->u.enum_d.name);

        DA_PUSH(prog->decls, prog->count, prog->cap, d);
    }
}

static void parse_decl(Parser *p, Program *prog) {
    const Token *t = peek(p);

    if (match(p, TOK_PREPROC)) {
        Decl *d = new_decl(p, DECL_PREPROC, t);
        d->u.preproc = ce_strdup(t->text);
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    if (match(p, TOK_KW_IMPORT)) {
        handle_import(p, prog, t);
        return;
    }

    if (check(p, TOK_KW_ASM)) {
        Decl *d = new_decl(p, DECL_ASM, t);
        d->u.asm_code = parse_asm_text(p);
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    /* typedef struct / typedef enum / typedef T Alias; */
    if (match(p, TOK_KW_TYPEDEF)) {
        if (check(p, TOK_KW_STRUCT) &&
            (peek_n(p, 1)->kind == TOK_LBRACE || peek_n(p, 2)->kind == TOK_LBRACE || peek_n(p, 2)->kind == TOK_LT ||
             (peek_n(p, 1)->kind == TOK_IDENT &&
              (strcmp(peek_n(p, 1)->text, "__attribute__") == 0 || strcmp(peek_n(p, 1)->text, "__attribute") == 0 ||
               strcmp(peek_n(p, 1)->text, "__declspec") == 0)))) {
            Decl *d = parse_struct_decl(p, false, true, t);
            DA_PUSH(prog->decls, prog->count, prog->cap, d);
            return;
        }
        if (check(p, TOK_KW_ENUM) &&
            (peek_n(p, 1)->kind == TOK_LBRACE || peek_n(p, 2)->kind == TOK_LBRACE)) {
            Decl *d = parse_enum_decl(p, true, t);
            DA_PUSH(prog->decls, prog->count, prog->cap, d);
            return;
        }
        Decl *d = new_decl(p, DECL_TYPEDEF, t);
        d->u.typedef_d.target = parse_type(p);
        if (parse_optional_fn_ptr(p, d->u.typedef_d.target, &d->u.typedef_d.alias)) {
            if (d->u.typedef_d.alias) register_type(p, d->u.typedef_d.alias);
        } else {
            const Token *al = peek(p);
            if (expect(p, TOK_IDENT, "typedef alias")) {
                d->u.typedef_d.alias = ce_strdup(al->text);
                register_type(p, al->text);
            }
        }
        expect(p, TOK_SEMI, "';' after typedef");
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    /* Leading GCC/MSVC attributes before decl */
    char *prefix_attrs = parse_attr_text(p);

    /* compact / linear struct / choice (in either modifier order) */
    bool returns_linear = false;

    if (check(p, TOK_KW_LINEAR) || check(p, TOK_KW_COMPACT)) {
        bool is_linear = false;
        bool is_compact = false;
        while (check(p, TOK_KW_LINEAR) || check(p, TOK_KW_COMPACT)) {
            if (match(p, TOK_KW_LINEAR)) is_linear = true;
            if (match(p, TOK_KW_COMPACT)) is_compact = true;
        }
        if (check(p, TOK_KW_STRUCT)) {
            Decl *d = parse_struct_decl(p, is_linear, false, t);
            d->u.struct_d.is_compact = is_compact;
            d->u.struct_d.pre_attrs = join_attrs(prefix_attrs, d->u.struct_d.pre_attrs);
            DA_PUSH(prog->decls, prog->count, prog->cap, d);
            return;
        }
        if (check(p, TOK_KW_CHOICE)) {
            parse_choice_or_fn_result(p, prog, is_linear, is_compact, false, false, NULL, t);
            return;
        }
        if (is_linear && !is_compact) {
            returns_linear = true;
        } else {
            parse_error(p, peek(p), "'struct' or 'choice' after 'compact'");
            return;
        }
    }

    if (!returns_linear && check(p, TOK_KW_STRUCT) &&
        (peek_n(p, 2)->kind == TOK_LBRACE || peek_n(p, 2)->kind == TOK_LT || peek_n(p, 1)->kind == TOK_LBRACE ||
         (peek_n(p, 1)->kind == TOK_IDENT &&
          (strcmp(peek_n(p, 1)->text, "__attribute__") == 0 || strcmp(peek_n(p, 1)->text, "__attribute") == 0 ||
           strcmp(peek_n(p, 1)->text, "__declspec") == 0)))) {
        Decl *d = parse_struct_decl(p, false, false, t);
        d->u.struct_d.pre_attrs = join_attrs(prefix_attrs, d->u.struct_d.pre_attrs);
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    if (!returns_linear && check(p, TOK_KW_CHOICE)) {
        parse_choice_or_fn_result(p, prog, false, false, false, false, NULL, t);
        return;
    }

    if (!returns_linear && check(p, TOK_KW_ENUM) && (peek_n(p, 1)->kind == TOK_LBRACE || peek_n(p, 2)->kind == TOK_LBRACE)) {
        Decl *d = parse_enum_decl(p, false, t);
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    /* Storage qualifiers */
    bool is_extern = false;
    bool is_static = false;
    bool is_inline = false;
    bool is_boundary = false;
    char *borrow_ret_param = NULL;

    if (!returns_linear && match(p, TOK_KW_BOUNDARY)) {
        is_boundary = true;
        prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
        if (match(p, TOK_KW_LINEAR)) returns_linear = true;
    }

    if (match(p, TOK_KW_EXTERN)) {
        is_extern = true;
        prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
        if (check(p, TOK_IDENT) && is_inline_ident(peek(p)->text)) {
            advance(p);
            is_inline = true;
            prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
        }
        bool ext_linear = false;
        bool ext_compact = false;
        while (check(p, TOK_KW_LINEAR) || check(p, TOK_KW_COMPACT)) {
            if (match(p, TOK_KW_LINEAR)) ext_linear = true;
            if (match(p, TOK_KW_COMPACT)) ext_compact = true;
        }
        /* extern [linear] type Foo[<States>]; (contextual 'type' keyword) */
        if (check(p, TOK_IDENT) && strcmp(peek(p)->text, "type") == 0) {
            advance(p);
            Decl *d = new_decl(p, DECL_EXTERN_TYPE, t);
            d->u.extern_type.is_linear = ext_linear;
            const Token *nm = peek(p);
            if (expect(p, TOK_IDENT, "extern type name")) {
                d->u.extern_type.name = ce_strdup(nm->text);
                register_type(p, d->u.extern_type.name);
            }
            parse_state_list(p, &d->u.extern_type.states, &d->u.extern_type.state_count, &d->u.extern_type.state_cap);
            expect(p, TOK_SEMI, "';' after extern type");
            DA_PUSH(prog->decls, prog->count, prog->cap, d);
            return;
        }
        if (check(p, TOK_KW_CHOICE)) {
            parse_choice_or_fn_result(p, prog, ext_linear, ext_compact, true, false, NULL, t);
            return;
        }
        returns_linear = ext_linear;
    } else if (match(p, TOK_KW_STATIC)) {
        is_static = true;
        prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
        if (check(p, TOK_IDENT) && is_inline_ident(peek(p)->text)) {
            advance(p);
            is_inline = true;
            prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
        }
        if (match(p, TOK_KW_BOUNDARY)) is_boundary = true;
        bool st_linear = false;
        bool st_compact = false;
        while (check(p, TOK_KW_LINEAR) || check(p, TOK_KW_COMPACT)) {
            if (match(p, TOK_KW_LINEAR)) st_linear = true;
            if (match(p, TOK_KW_COMPACT)) st_compact = true;
        }
        if (check(p, TOK_KW_CHOICE)) {
            parse_choice_or_fn_result(p, prog, st_linear, st_compact, false, true, NULL, t);
            return;
        }
        returns_linear = st_linear;
    } else if (check(p, TOK_IDENT) && is_inline_ident(peek(p)->text)) {
        advance(p);
        is_inline = true;
        prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));
    }

    prefix_attrs = join_attrs(prefix_attrs, parse_attr_text(p));

    if (match(p, TOK_KW_BORROW)) {
        expect(p, TOK_LPAREN, "'(' after borrow in return annotation");
        const Token *bp = peek(p);
        if (expect(p, TOK_IDENT, "parameter name in borrow(param)")) {
            borrow_ret_param = ce_strdup(bp->text);
        }
        expect(p, TOK_RPAREN, "')' after borrow parameter name");
        bool br_linear = false;
        bool br_compact = false;
        while (check(p, TOK_KW_LINEAR) || check(p, TOK_KW_COMPACT)) {
            if (match(p, TOK_KW_LINEAR)) br_linear = true;
            if (match(p, TOK_KW_COMPACT)) br_compact = true;
        }
        if (check(p, TOK_KW_CHOICE)) {
            parse_choice_or_fn_result(p, prog, br_linear, br_compact, is_extern, is_static, borrow_ret_param, t);
            return;
        }
        if (br_linear) returns_linear = true;
    }

    /* Function or global variable */
    TypeRef *ty = parse_type(p);
    char *call_conv = parse_attr_text(p);
    const Token *nm = peek(p);
    if (!expect(p, TOK_IDENT, "declaration name")) {
        while (!check(p, TOK_SEMI) && !check(p, TOK_RBRACE) && !check(p, TOK_EOF)) advance(p);
        match(p, TOK_SEMI);
        return;
    }

    if (match(p, TOK_LPAREN)) {
        Decl *d = parse_func_tail(p, t, is_extern, is_static, returns_linear, borrow_ret_param, ty, nm->text);
        d->u.func_d.is_boundary = is_boundary;
        d->u.func_d.is_inline = is_inline;
        d->u.func_d.prefix_attrs = prefix_attrs;
        d->u.func_d.call_conv = call_conv;
        DA_PUSH(prog->decls, prog->count, prog->cap, d);
        return;
    }

    if (borrow_ret_param) {
        parse_error(p, t, "'borrow(param)' annotation is only valid on function declarations");
    }

    /* Global variable */
    parse_optional_array_suffix(p, ty);
    char *suffix_attrs = parse_attr_text(p);
    Decl *d = new_decl(p, DECL_GLOBAL_VAR, t);
    d->u.var_d.is_extern = is_extern;
    d->u.var_d.is_static = is_static;
    d->u.var_d.prefix_attrs = join_attrs(prefix_attrs, call_conv);
    d->u.var_d.suffix_attrs = suffix_attrs;
    d->u.var_d.type = ty;
    d->u.var_d.name = ce_strdup(nm->text);
    if (match(p, TOK_ASSIGN)) {
        d->u.var_d.init = parse_expr(p);
    }
    expect(p, TOK_SEMI, "';' after global variable");
    DA_PUSH(prog->decls, prog->count, prog->cap, d);
}

Program *ce_parse(const TokenList *tokens, const char *filename, int *err_count) {
    Parser p = {0};
    p.toks = tokens->items;
    p.count = tokens->count;
    p.pos = 0;
    p.filename = filename;
    p.err_count = err_count;
    register_type(&p, "Allocator");

    Program *prog = (Program *)ce_alloc(sizeof(Program));
    prog->filename = filename;

    /* Seed the ancestor chain with this file when parsing starts from the
     * top (chain empty): a module that imports back into the root is then
     * recognized as a cycle and skipped, instead of re-parsing the root as
     * a second instance and pulling its own decls back with is_imported
     * (issue #22). Recursive import parses always run with a non-empty
     * chain, so they never seed. The seed path is normalized (slashes,
     * no . / .. segments) so it matches the resolved paths that
     * handle_import compares against. */
    bool seeded = (import_chain_head == NULL);
    if (seeded) {
        char norm[512];
        snprintf(norm, sizeof(norm), "%s", filename);
        normalize_path(norm);
        import_chain_push(norm);
    }

    while (!check(&p, TOK_EOF)) {
        /* Belt-and-braces (issue #23): every declaration production must
         * consume at least one token or report an error and skip ahead.
         * If one ever returns without progress, resync instead of spinning. */
        size_t before = p.pos;
        parse_decl(&p, prog);
        if (p.pos == before) recover_and_skip(&p);
    }

    if (seeded) import_chain_pop();

    return prog;
}
