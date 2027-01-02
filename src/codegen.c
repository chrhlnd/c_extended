#include "ce.h"

typedef struct {
    const char *name;
    const Stmt *stmt;
    int scope_depth;
} CgDefer;

typedef struct {
    int scope_depth;
    bool is_switch;
} CgCtrl;

typedef struct {
    FILE *out;
    const Program *prog;
    const char *filename;
    int indent;
    int temp_id;

    const TypeRef *cur_ret_type;
    int scope_depth;

    CgDefer *defers;
    size_t defer_count;
    size_t defer_cap;
    uint64_t defer_active_mask;

    CgCtrl *ctrls;
    size_t ctrl_count;
    size_t ctrl_cap;

    /* Track forward-typedef'd struct names to avoid C99 duplicate typedef errors */
    const char **fwd_typedefs;
    size_t fwd_count;
    size_t fwd_cap;

    const char *with_alias_name;
    const char *with_alias_expr;
} Codegen;

static void emit_indent(Codegen *cg) {
    for (int i = 0; i < cg->indent; i++) {
        fputs("    ", cg->out);
    }
}

static void emit_line_directive(Codegen *cg, int line) {
    if (line <= 0) return;
    fprintf(cg->out, "#line %d \"", line);
    for (const char *p = cg->filename; *p; p++) {
        if (*p == '\\') fputs("\\\\", cg->out);
        else if (*p == '"') fputs("\\\"", cg->out);
        else fputc(*p, cg->out);
    }
    fputs("\"\n", cg->out);
}

void ce_slice_mangle(const TypeRef *tr, char *buf, size_t bufsz) {
    char clean[128];
    size_t k = 0;
    for (const char *p = tr->base_name; *p && k + 1 < sizeof(clean); p++) {
        clean[k++] = (*p == ' ') ? '_' : *p;
    }
    clean[k] = '\0';
    for (int i = 0; i < tr->elem_ptr_depth && k + 4 < sizeof(clean); i++) {
        memcpy(clean + k, "_ptr", 4);
        k += 4;
    }
    clean[k] = '\0';
    snprintf(buf, bufsz, "ce_slice_%s%s%s",
             tr->is_const ? "const_" : "",
             tr->is_volatile ? "volatile_" : "",
             clean);
}

void ce_list_mangle(const TypeRef *tr, char *buf, size_t bufsz) {
    char clean[128];
    size_t k = 0;
    for (const char *p = tr->base_name; *p && k + 1 < sizeof(clean); p++) {
        clean[k++] = (*p == ' ') ? '_' : *p;
    }
    clean[k] = '\0';
    for (int i = 0; i < tr->elem_ptr_depth && k + 4 < sizeof(clean); i++) {
        memcpy(clean + k, "_ptr", 4);
        k += 4;
    }
    clean[k] = '\0';
    snprintf(buf, bufsz, "ce_list_%s%s%s",
             tr->is_const ? "const_" : "",
             tr->is_volatile ? "volatile_" : "",
             clean);
}

static bool typeref_is_union_state(const TypeRef *tr) {
    if (!tr || !tr->has_state_args || tr->state_wildcard) return false;
    return tr->state_count > 1;
}

static void emit_type(Codegen *cg, const TypeRef *tr) {
    if (tr->is_slice) {
        char mbuf[128];
        ce_slice_mangle(tr, mbuf, sizeof(mbuf));
        fputs(mbuf, cg->out);
        if (tr->pointer_depth > 0) {
            fputc(' ', cg->out);
            for (int i = 0; i < tr->pointer_depth; i++) fputc('*', cg->out);
        }
        return;
    }
    if (tr->is_list) {
        char mbuf[128];
        ce_list_mangle(tr, mbuf, sizeof(mbuf));
        fputs(mbuf, cg->out);
        if (tr->pointer_depth > 0) {
            fputc(' ', cg->out);
            for (int i = 0; i < tr->pointer_depth; i++) fputc('*', cg->out);
        }
        return;
    }
    if (tr->is_const) fputs("const ", cg->out);
    if (tr->is_volatile) fputs("volatile ", cg->out);
    if (tr->is_struct_kw) fputs("struct ", cg->out);
    if (typeref_is_union_state(tr)) {
        fprintf(cg->out, "CeState_%s", tr->base_name);
    } else if (strcmp(tr->base_name, "Allocator") == 0) {
        fputs("CeAllocator", cg->out);
    } else {
        fputs(tr->base_name, cg->out);
    }
    if (tr->pointer_depth > 0) {
        fputc(' ', cg->out);
        for (int i = 0; i < tr->pointer_depth; i++) fputc('*', cg->out);
    }
}

static void emit_type_and_name(Codegen *cg, const TypeRef *tr, const char *name) {
    if (tr->is_fn_ptr) {
        emit_type(cg, tr);
        if (tr->fn_ptr_call_conv && tr->fn_ptr_call_conv[0]) {
            fprintf(cg->out, " (%s *%s)(%s)", tr->fn_ptr_call_conv, name ? name : "",
                    tr->fn_ptr_params ? tr->fn_ptr_params : "");
        } else {
            fprintf(cg->out, " (*%s)(%s)", name ? name : "", tr->fn_ptr_params ? tr->fn_ptr_params : "");
        }
        return;
    }
    emit_type(cg, tr);
    if (name && name[0]) {
        if (tr->pointer_depth == 0) fputc(' ', cg->out);
        fputs(name, cg->out);
    }
    if (tr->is_array) {
        fputc('[', cg->out);
        if (tr->array_size_expr) fputs(tr->array_size_expr, cg->out);
        fputc(']', cg->out);
    }
}

static const char *tok_op_str(TokenKind k) {
    switch (k) {
        case TOK_ASSIGN:     return "=";
        case TOK_PLUS_EQ:    return "+=";
        case TOK_MINUS_EQ:   return "-=";
        case TOK_STAR_EQ:    return "*=";
        case TOK_SLASH_EQ:   return "/=";
        case TOK_PERCENT_EQ: return "%=";
        case TOK_PIPE_EQ:    return "|=";
        case TOK_AMP_EQ:     return "&=";
        case TOK_CARET_EQ:   return "^=";
        case TOK_SHL_EQ:     return "<<=";
        case TOK_SHR_EQ:     return ">>=";
        case TOK_PLUS:       return "+";
        case TOK_MINUS:      return "-";
        case TOK_STAR:       return "*";
        case TOK_SLASH:      return "/";
        case TOK_PERCENT:    return "%";
        case TOK_PLUSPLUS:   return "++";
        case TOK_MINUSMINUS: return "--";
        case TOK_EQ:         return "==";
        case TOK_NEQ:        return "!=";
        case TOK_LT:         return "<";
        case TOK_GT:         return ">";
        case TOK_LE:         return "<=";
        case TOK_GE:         return ">=";
        case TOK_AND:        return "&&";
        case TOK_OR:         return "||";
        case TOK_NOT:        return "!";
        case TOK_AMP:        return "&";
        case TOK_PIPE:       return "|";
        case TOK_CARET:      return "^";
        case TOK_TILDE:      return "~";
        case TOK_SHL:        return "<<";
        case TOK_SHR:        return ">>";
        default:             return "?";
    }
}

static void emit_expr(Codegen *cg, const Expr *e);

static void emit_alloc_arg(Codegen *cg, const Expr *e, uint8_t kind) {
    if (kind == 0) {
        emit_expr(cg, e);
        return;
    }
    fputs("((CeAllocator){ .ce_i_ctx = (", cg->out);
    emit_expr(cg, e);
    if (kind == 1) {
        fputs(").ce_i_ctx, .ce_i_grow = (", cg->out);
        emit_expr(cg, e);
        fputs(").ce_i_grow, .ce_i_free = (", cg->out);
        emit_expr(cg, e);
        fputs(").ce_i_free })", cg->out);
    } else if (kind == 2) {
        fputs(").ce_i_ctx, .ce_i_grow = (", cg->out);
        emit_expr(cg, e);
        fputs(").ce_i_grow, .ce_i_free = NULL })", cg->out);
    } else {
        fputs(").ce_i_ctx, .ce_i_grow = NULL, .ce_i_free = (", cg->out);
        emit_expr(cg, e);
        fputs(").ce_i_free })", cg->out);
    }
}
static void emit_stmt(Codegen *cg, const Stmt *s);

static void emit_field_inits(Codegen *cg, const FieldInit *inits, size_t count) {
    fputs("{ ", cg->out);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) fputs(", ", cg->out);
        if (inits[i].field_name) {
            fprintf(cg->out, ".%s = ", inits[i].field_name);
        }
        emit_expr(cg, inits[i].value);
    }
    fputs(" }", cg->out);
}

static void emit_expr_raw(Codegen *cg, const Expr *e);

static void emit_expr(Codegen *cg, const Expr *e) {
    if (!e) return;
    if (e->wrap_state_type) {
        fprintf(cg->out, "((CeState_%s){ .tag = %d, .val = ", e->wrap_state_type, e->wrap_state_tag);
        emit_expr_raw(cg, e);
        fputs(" })", cg->out);
        return;
    }
    if (e->unwrap_state_val) {
        fputc('(', cg->out);
        emit_expr_raw(cg, e);
        fputs(".val)", cg->out);
        return;
    }
    emit_expr_raw(cg, e);
}

static void emit_expr_raw(Codegen *cg, const Expr *e) {
    if (!e) return;
    switch (e->kind) {
        case EXPR_INT:
        case EXPR_FLOAT:
        case EXPR_STR:
        case EXPR_CHAR:
        case EXPR_IDENT:
            if (cg->with_alias_name && strcmp(e->u.lit, cg->with_alias_name) == 0) {
                fprintf(cg->out, "(%s)", cg->with_alias_expr);
            } else {
                fputs(e->u.lit, cg->out);
            }
            break;

        case EXPR_UNARY:
            if (e->u.unary.is_postfix) {
                if (e->u.unary.operand->kind == EXPR_UNARY) {
                    fputc('(', cg->out);
                    emit_expr(cg, e->u.unary.operand);
                    fputc(')', cg->out);
                } else {
                    emit_expr(cg, e->u.unary.operand);
                }
                fputs(tok_op_str(e->u.unary.op), cg->out);
            } else {
                fputs(tok_op_str(e->u.unary.op), cg->out);
                emit_expr(cg, e->u.unary.operand);
            }
            break;

        case EXPR_BINARY:
            fputc('(', cg->out);
            emit_expr(cg, e->u.binary.lhs);
            fprintf(cg->out, " %s ", tok_op_str(e->u.binary.op));
            emit_expr(cg, e->u.binary.rhs);
            fputc(')', cg->out);
            break;

        case EXPR_ASSIGN:
            emit_expr(cg, e->u.assign.lhs);
            fprintf(cg->out, " %s ", tok_op_str(e->u.assign.op));
            emit_expr(cg, e->u.assign.rhs);
            break;

        case EXPR_CALL:
            if (e->u.call.callee->kind == EXPR_IDENT && strcmp(e->u.call.callee->u.lit, "clone") == 0 &&
                e->u.call.arg_count == 1) {
                fputc('(', cg->out);
                emit_expr(cg, e->u.call.args[0]);
                fputc(')', cg->out);
                break;
            }
            if (e->u.call.callee->kind == EXPR_IDENT && e->u.call.resolved_slice_type) {
                const char *fn = e->u.call.callee->u.lit;
                if (strcmp(fn, "span_str") == 0 && e->u.call.arg_count == 1) {
                    fprintf(cg->out, "((%s){ .ptr = ", e->u.call.resolved_slice_type);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs(", .len = sizeof(", cg->out);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs(") - 1 })", cg->out);
                    break;
                }
                if (strcmp(fn, "span_array") == 0 && e->u.call.arg_count == 1) {
                    fprintf(cg->out, "((%s){ .ptr = (", e->u.call.resolved_slice_type);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs("), .len = sizeof(", cg->out);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs(") / sizeof((", cg->out);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs(")[0]) })", cg->out);
                    break;
                }
                if (strcmp(fn, "span_from") == 0 && e->u.call.arg_count == 2) {
                    fprintf(cg->out, "((%s){ .ptr = (", e->u.call.resolved_slice_type);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs("), .len = (size_t)(", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputs(") })", cg->out);
                    break;
                }
                if (strcmp(fn, "list_new") == 0 && (e->u.call.arg_count == 0 || e->u.call.arg_count == 1) && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "((%s){ NULL, 0, 0 })", e->u.call.resolved_slice_type);
                    break;
                }
                if (strcmp(fn, "list_push") == 0 && e->u.call.arg_count == 3 && e->u.call.resolved_slice_type) {
                    bool is_ptr_push = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                    fprintf(cg->out, "%s_%s(", e->u.call.resolved_slice_type, is_ptr_push ? "push_ptr" : "push");
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[2]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_copy") == 0 && e->u.call.arg_count == 2 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_copy(", e->u.call.resolved_slice_type);
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_release") == 0 && e->u.call.arg_count == 2 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_release(", e->u.call.resolved_slice_type);
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_pop") == 0 && e->u.call.arg_count == 1 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_pop(", e->u.call.resolved_slice_type);
                    emit_expr(cg, e->u.call.args[0]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_take") == 0 && e->u.call.arg_count == 2 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_take(", e->u.call.resolved_slice_type);
                    emit_expr(cg, e->u.call.args[0]);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_release_with") == 0 && e->u.call.arg_count == 3 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_release_with(", e->u.call.resolved_slice_type);
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[2]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_move") == 0 && e->u.call.arg_count == 3 && e->u.call.resolved_slice_type) {
                    fprintf(cg->out, "%s_move(", e->u.call.resolved_slice_type);
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_alloc_arg(cg, e->u.call.args[1], e->u.call.alloc_arg1_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[2]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_reserve") == 0 && e->u.call.arg_count == 3 && e->u.call.resolved_slice_type) {
                    bool is_ptr_reserve = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                    fprintf(cg->out, "%s_%s(", e->u.call.resolved_slice_type, is_ptr_reserve ? "reserve_ptr" : "reserve");
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[2]);
                    fputc(')', cg->out);
                    break;
                }
                if (strcmp(fn, "list_try_compact") == 0 && e->u.call.arg_count == 2 && e->u.call.resolved_slice_type) {
                    bool is_ptr_compact = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                    fprintf(cg->out, "%s_%s(", e->u.call.resolved_slice_type, is_ptr_compact ? "try_compact_ptr" : "try_compact");
                    emit_alloc_arg(cg, e->u.call.args[0], e->u.call.alloc_arg0_kind);
                    fputs(", ", cg->out);
                    emit_expr(cg, e->u.call.args[1]);
                    fputc(')', cg->out);
                    break;
                }
            }
            /* Parenthesize deref/unary callees: (*fp)(args), not *fp(args) */
            if (e->u.call.callee->kind == EXPR_UNARY) {
                fputc('(', cg->out);
                emit_expr(cg, e->u.call.callee);
                fputc(')', cg->out);
            } else {
                emit_expr(cg, e->u.call.callee);
            }
            fputc('(', cg->out);
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                if (i > 0) fputs(", ", cg->out);
                emit_expr(cg, e->u.call.args[i]);
            }
            fputc(')', cg->out);
            break;

        case EXPR_MEMBER:
            emit_expr(cg, e->u.member.obj);
            fputs(e->u.member.is_arrow ? "->" : ".", cg->out);
            fputs(e->u.member.member, cg->out);
            break;

        case EXPR_INDEX:
            if (e->u.index.is_slice_index) {
                fputs("((", cg->out);
                emit_expr(cg, e->u.index.obj);
                fputs(").ptr[(CE_BOUNDS_CHECK((size_t)(", cg->out);
                emit_expr(cg, e->u.index.index);
                fputs("), (", cg->out);
                emit_expr(cg, e->u.index.obj);
                fputs(").len), (size_t)(", cg->out);
                emit_expr(cg, e->u.index.index);
                fputs("))])", cg->out);
            } else {
                emit_expr(cg, e->u.index.obj);
                fputc('[', cg->out);
                emit_expr(cg, e->u.index.index);
                fputc(']', cg->out);
            }
            break;

        case EXPR_SLICE_OP:
            fprintf(cg->out, "((%s){ .ptr = (", e->u.slice_op.resolved_slice_type);
            emit_expr(cg, e->u.slice_op.obj);
            fputs(").ptr + (size_t)(", cg->out);
            if (e->u.slice_op.start) emit_expr(cg, e->u.slice_op.start);
            else fputc('0', cg->out);
            fputs("), .len = (CE_SLICE_CHECK((size_t)(", cg->out);
            if (e->u.slice_op.start) emit_expr(cg, e->u.slice_op.start);
            else fputc('0', cg->out);
            fputs("), (size_t)(", cg->out);
            if (e->u.slice_op.end) emit_expr(cg, e->u.slice_op.end);
            else {
                fputc('(', cg->out);
                emit_expr(cg, e->u.slice_op.obj);
                fputs(").len", cg->out);
            }
            fputs("), (", cg->out);
            emit_expr(cg, e->u.slice_op.obj);
            fputs(").len), (size_t)(", cg->out);
            if (e->u.slice_op.end) emit_expr(cg, e->u.slice_op.end);
            else {
                fputc('(', cg->out);
                emit_expr(cg, e->u.slice_op.obj);
                fputs(").len", cg->out);
            }
            fputs(") - (size_t)(", cg->out);
            if (e->u.slice_op.start) emit_expr(cg, e->u.slice_op.start);
            else fputc('0', cg->out);
            fputs(")) })", cg->out);
            break;

        case EXPR_CAST:
            fputc('(', cg->out);
            emit_type(cg, e->u.cast.type);
            fputc(')', cg->out);
            emit_expr(cg, e->u.cast.operand);
            break;

        case EXPR_SIZEOF:
            fputs("sizeof(", cg->out);
            if (e->u.sizeof_e.is_type) emit_type(cg, e->u.sizeof_e.type);
            else emit_expr(cg, e->u.sizeof_e.operand);
            fputc(')', cg->out);
            break;

        case EXPR_VA_ARG:
            fputs("va_arg(", cg->out);
            emit_expr(cg, e->u.va_arg_e.ap);
            fputs(", ", cg->out);
            emit_type(cg, e->u.va_arg_e.type);
            fputc(')', cg->out);
            break;

        case EXPR_STRUCT_LIT:
            if (e->u.struct_lit.type) {
                fputc('(', cg->out);
                emit_type(cg, e->u.struct_lit.type);
                fputc(')', cg->out);
            }
            emit_field_inits(cg, e->u.struct_lit.inits, e->u.struct_lit.init_count);
            break;

        case EXPR_CHOICE_LIT:
            fprintf(cg->out, "((%s){ .tag = %s_%s",
                    e->u.choice_lit.choice_name,
                    e->u.choice_lit.choice_name,
                    e->u.choice_lit.variant_name);
            if (e->u.choice_lit.init_count > 0) {
                fprintf(cg->out, ", .as.%s = ", e->u.choice_lit.variant_name);
                emit_field_inits(cg, e->u.choice_lit.inits, e->u.choice_lit.init_count);
            }
            fputs(" })", cg->out);
            break;

        case EXPR_TRANSITION:
            /* Zero runtime cost: typestate exists only at compile time */
            emit_expr(cg, e->u.transition.target);
            break;

        case EXPR_TERNARY:
            fputc('(', cg->out);
            emit_expr(cg, e->u.ternary.cond);
            fputs(" ? ", cg->out);
            emit_expr(cg, e->u.ternary.then_e);
            fputs(" : ", cg->out);
            emit_expr(cg, e->u.ternary.else_e);
            fputc(')', cg->out);
            break;
    }
}

static bool stmt_terminates(const Stmt *s, bool allow_break) {
    if (!s) return false;
    switch (s->kind) {
        case STMT_RETURN:
        case STMT_CONTINUE:
        case STMT_GOTO:
            return true;
        case STMT_BREAK:
            return allow_break;
        case STMT_BLOCK:
            for (size_t i = 0; i < s->u.block.count; i++) {
                if (stmt_terminates(s->u.block.stmts[i], allow_break)) return true;
            }
            return false;
        case STMT_IF:
            return s->u.if_s.else_s != NULL &&
                   stmt_terminates(s->u.if_s.then_s, allow_break) &&
                   stmt_terminates(s->u.if_s.else_s, allow_break);
        case STMT_SWITCH:
            if (!s->u.switch_s.is_choice_switch || s->u.switch_s.case_count == 0) return false;
            for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                const SwitchCase *sc = &s->u.switch_s.cases[i];
                bool ct = false;
                for (size_t j = 0; j < sc->stmt_count; j++) {
                    if (stmt_terminates(sc->stmts[j], false)) { ct = true; break; }
                }
                if (!ct) return false;
            }
            return true;
        default:
            return false;
    }
}

static void cg_emit_defers(Codegen *cg, int min_depth) {
    size_t saved = cg->defer_count;
    for (int i = (int)saved - 1; i >= 0; i--) {
        if (cg->defers[i].scope_depth < min_depth) break;
        if (i < 64 && (cg->defer_active_mask & (1ULL << i)) == 0) continue;
        emit_stmt(cg, cg->defers[i].stmt);
    }
}

static bool cg_has_defers(const Codegen *cg, int min_depth) {
    for (int i = (int)cg->defer_count - 1; i >= 0; i--) {
        if (cg->defers[i].scope_depth < min_depth) break;
        if (i < 64 && (cg->defer_active_mask & (1ULL << i)) == 0) continue;
        return true;
    }
    return false;
}

static void emit_stmt(Codegen *cg, const Stmt *s) {
    if (!s) return;
    switch (s->kind) {
        case STMT_EMPTY:
            emit_indent(cg);
            fputs(";\n", cg->out);
            break;

        case STMT_BLOCK: {
            emit_indent(cg);
            fputs("{\n", cg->out);
            cg->indent++;
            cg->scope_depth++;
            bool terminated = false;
            for (size_t i = 0; i < s->u.block.count; i++) {
                emit_stmt(cg, s->u.block.stmts[i]);
                if (stmt_terminates(s->u.block.stmts[i], true)) terminated = true;
            }
            if (!terminated) {
                cg_emit_defers(cg, cg->scope_depth);
            }
            while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                cg->defer_count--;
            }
            cg->scope_depth--;
            cg->indent--;
            emit_indent(cg);
            fputs("}\n", cg->out);
            break;
        }

        case STMT_MULTI_DECL:
            for (size_t i = 0; i < s->u.multi_decl.count; i++) {
                emit_stmt(cg, s->u.multi_decl.decls[i]);
            }
            break;

        case STMT_VAR_DECL:
            emit_indent(cg);
            if (s->u.var_decl.prefix_attrs) {
                fprintf(cg->out, "%s ", s->u.var_decl.prefix_attrs);
            }
            emit_type_and_name(cg, s->u.var_decl.type, s->u.var_decl.name);
            if (s->u.var_decl.suffix_attrs) {
                fprintf(cg->out, " %s", s->u.var_decl.suffix_attrs);
            }
            if (s->u.var_decl.init) {
                fputs(" = ", cg->out);
                emit_expr(cg, s->u.var_decl.init);
            }
            fputs(";\n", cg->out);
            break;

        case STMT_EXPR:
            emit_indent(cg);
            emit_expr(cg, s->u.expr_s.expr);
            fputs(";\n", cg->out);
            break;

        case STMT_DEFER: {
            CgDefer d = { s->u.defer_s.name, s->u.defer_s.body, cg->scope_depth };
            size_t idx = cg->defer_count;
            DA_PUSH(cg->defers, cg->defer_count, cg->defer_cap, d);
            if (idx < 64) cg->defer_active_mask |= (1ULL << idx);
            break;
        }

        case STMT_CANCEL: {
            for (int i = (int)cg->defer_count - 1; i >= 0; i--) {
                if (cg->defers[i].name && strcmp(cg->defers[i].name, s->u.cancel_s.name) == 0) {
                    if (i < 64) cg->defer_active_mask &= ~(1ULL << i);
                    break;
                }
            }
            break;
        }

        case STMT_FORGET:
            emit_indent(cg);
            fputs("(void)(", cg->out);
            emit_expr(cg, s->u.forget_s.target);
            fputs(");\n", cg->out);
            break;

        case STMT_ASM:
            emit_indent(cg);
            fprintf(cg->out, "%s;\n", s->u.asm_s.code);
            break;

        case STMT_IF: {
            emit_indent(cg);
            fputs("if (", cg->out);
            emit_expr(cg, s->u.if_s.cond);
            fputs(")\n", cg->out);
            uint64_t saved_mask = cg->defer_active_mask;
            emit_stmt(cg, s->u.if_s.then_s);
            uint64_t then_mask = cg->defer_active_mask;
            if (s->u.if_s.else_s) {
                cg->defer_active_mask = saved_mask;
                emit_indent(cg);
                fputs("else\n", cg->out);
                emit_stmt(cg, s->u.if_s.else_s);
                if (!stmt_terminates(s->u.if_s.then_s, true)) {
                    cg->defer_active_mask = then_mask;
                }
            } else {
                cg->defer_active_mask = saved_mask;
            }
            break;
        }

        case STMT_WHILE: {
            emit_indent(cg);
            fputs("while (", cg->out);
            emit_expr(cg, s->u.while_s.cond);
            fputs(")\n", cg->out);
            CgCtrl ctrl = { cg->scope_depth + 1, false };
            DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);
            emit_stmt(cg, s->u.while_s.body);
            cg->ctrl_count--;
            break;
        }

        case STMT_DO_WHILE: {
            emit_indent(cg);
            fputs("do\n", cg->out);
            CgCtrl ctrl = { cg->scope_depth + 1, false };
            DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);
            emit_stmt(cg, s->u.while_s.body);
            cg->ctrl_count--;
            emit_indent(cg);
            fputs("while (", cg->out);
            emit_expr(cg, s->u.while_s.cond);
            fputs(");\n", cg->out);
            break;
        }

        case STMT_FOR: {
            emit_indent(cg);
            fputs("for (", cg->out);
            if (s->u.for_s.init) {
                if (s->u.for_s.init->kind == STMT_VAR_DECL) {
                    emit_type_and_name(cg, s->u.for_s.init->u.var_decl.type, s->u.for_s.init->u.var_decl.name);
                    if (s->u.for_s.init->u.var_decl.init) {
                        fputs(" = ", cg->out);
                        emit_expr(cg, s->u.for_s.init->u.var_decl.init);
                    }
                } else if (s->u.for_s.init->kind == STMT_EXPR) {
                    emit_expr(cg, s->u.for_s.init->u.expr_s.expr);
                }
            }
            fputs("; ", cg->out);
            if (s->u.for_s.cond) emit_expr(cg, s->u.for_s.cond);
            fputs("; ", cg->out);
            if (s->u.for_s.post) emit_expr(cg, s->u.for_s.post);
            fputs(")\n", cg->out);
            CgCtrl ctrl = { cg->scope_depth + 1, false };
            DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);
            emit_stmt(cg, s->u.for_s.body);
            cg->ctrl_count--;
            break;
        }

        case STMT_CHOICE_BIND: {
            int tid = ++cg->temp_id;
            const SwitchCase *bc = &s->u.choice_bind.bind_case;
            emit_indent(cg);
            fprintf(cg->out, "%s __ce_bind_%d = ", s->u.choice_bind.resolved_choice, tid);
            emit_expr(cg, s->u.choice_bind.rhs);
            fputs(";\n", cg->out);

            if (s->u.choice_bind.case_count > 0) {
                emit_indent(cg);
                fprintf(cg->out, "if (__ce_bind_%d.tag != %s_%s) {\n",
                        tid, s->u.choice_bind.resolved_choice, bc->variant_name);
                cg->indent++;

                const SwitchCase *def_case = NULL;
                bool first_branch = true;
                for (size_t i = 0; i < s->u.choice_bind.case_count; i++) {
                    const SwitchCase *sc = &s->u.choice_bind.cases[i];
                    if (sc->is_default) {
                        def_case = sc;
                        continue;
                    }
                    emit_indent(cg);
                    fprintf(cg->out, "%sif (__ce_bind_%d.tag == %s_%s) {\n",
                            first_branch ? "" : "else ", tid, sc->resolved_choice_name, sc->variant_name);
                    first_branch = false;
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t saved_mask = cg->defer_active_mask;
                    for (size_t b = 0; b < sc->binding_count; b++) {
                        if (strcmp(sc->bindings[b], "_") == 0) continue;
                        emit_indent(cg);
                        if (sc->binding_is_reassign && sc->binding_is_reassign[b]) {
                            fprintf(cg->out, "%s = __ce_bind_%d.as.%s.%s;\n",
                                    sc->bindings[b], tid, sc->variant_name, sc->binding_field_names[b]);
                        } else {
                            int rk = sc->binding_ref_kind ? sc->binding_ref_kind[b] : 0;
                            emit_type_and_name(cg, sc->binding_types[b], sc->bindings[b]);
                            fprintf(cg->out, " = %s__ce_bind_%d.as.%s.%s;\n",
                                    (rk == 1) ? "&" : "",
                                    tid, sc->variant_name, sc->binding_field_names[b]);
                            emit_indent(cg);
                            fprintf(cg->out, "(void)%s;\n", sc->bindings[b]);
                        }
                    }
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = saved_mask;
                    cg->scope_depth--;
                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                }
                if (def_case) {
                    emit_indent(cg);
                    fputs(first_branch ? "{\n" : "else {\n", cg->out);
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t saved_mask = cg->defer_active_mask;
                    for (size_t j = 0; j < def_case->stmt_count; j++) {
                        emit_stmt(cg, def_case->stmts[j]);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = saved_mask;
                    cg->scope_depth--;
                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                } else {
                    emit_indent(cg);
                    if (first_branch) {
                        fputs("CE_UNREACHABLE();\n", cg->out);
                    } else {
                        fputs("else { CE_UNREACHABLE(); }\n", cg->out);
                    }
                }

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else if (s->u.switch_s.is_state_switch) {
                int tid = ++cg->temp_id;
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;

                emit_indent(cg);
                fprintf(cg->out, "CeState_%s __ce_st_%d = ", s->u.switch_s.resolved_state_tsym, tid);
                emit_expr(cg, s->u.switch_s.scrutinee);
                fputs(";\n", cg->out);

                emit_indent(cg);
                fprintf(cg->out, "switch (__ce_st_%d.tag) {\n", tid);
                cg->indent++;

                bool has_default = false;
                for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                    const SwitchCase *sc = &s->u.switch_s.cases[i];
                    if (sc->is_default) {
                        has_default = true;
                        emit_indent(cg);
                        fputs("default: {\n", cg->out);
                    } else {
                        for (int b = 0; b < CE_MAX_STATES; b++) {
                            if (sc->state_mask & (1ULL << b)) {
                                emit_indent(cg);
                                fprintf(cg->out, "case %d:\n", b);
                            }
                        }
                        emit_indent(cg);
                        fputs("{\n", cg->out);
                    }
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t case_saved_mask = cg->defer_active_mask;
                    CgCtrl ctrl = { cg->scope_depth, true };
                    DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);

                    if (!sc->is_default && sc->state_bind_name && sc->state_type) {
                        emit_indent(cg);
                        emit_type_and_name(cg, sc->state_type, sc->state_bind_name);
                        if (typeref_is_union_state(sc->state_type)) {
                            fprintf(cg->out, " = __ce_st_%d;\n", tid);
                        } else {
                            fprintf(cg->out, " = __ce_st_%d.val;\n", tid);
                        }
                        emit_indent(cg);
                        fprintf(cg->out, "(void)%s;\n", sc->state_bind_name);
                    }

                    bool case_term = false;
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                        if (stmt_terminates(sc->stmts[j], true)) case_term = true;
                    }
                    if (!case_term) {
                        if (sc->state_auto_rebind_end && sc->state_bind_name) {
                            emit_indent(cg);
                            emit_expr(cg, s->u.switch_s.scrutinee);
                            if (typeref_is_union_state(sc->state_type)) {
                                fprintf(cg->out, " = %s;\n", sc->state_bind_name);
                            } else {
                                int tag = 0;
                                for (int b = 0; b < CE_MAX_STATES; b++) {
                                    if (sc->state_mask & (1ULL << b)) { tag = b; break; }
                                }
                                fprintf(cg->out, " = ((CeState_%s){ .tag = %d, .val = %s });\n",
                                        s->u.switch_s.resolved_state_tsym, tag, sc->state_bind_name);
                            }
                        }
                        cg_emit_defers(cg, cg->scope_depth);
                        emit_indent(cg);
                        fputs("break;\n", cg->out);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = case_saved_mask;
                    cg->ctrl_count--;
                    cg->scope_depth--;

                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                }
                if (!has_default) {
                    emit_indent(cg);
                    fputs("default: CE_UNREACHABLE();\n", cg->out);
                }

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else {
                emit_indent(cg);
                fprintf(cg->out, "(void)__ce_bind_%d;\n", tid);
            }

            for (size_t b = 0; b < bc->binding_count; b++) {
                if (strcmp(bc->bindings[b], "_") == 0) continue;
                emit_indent(cg);
                if (bc->binding_is_reassign && bc->binding_is_reassign[b]) {
                    fprintf(cg->out, "%s = __ce_bind_%d.as.%s.%s;\n",
                            bc->bindings[b], tid, bc->variant_name, bc->binding_field_names[b]);
                } else {
                    int rk = bc->binding_ref_kind ? bc->binding_ref_kind[b] : 0;
                    emit_type_and_name(cg, bc->binding_types[b], bc->bindings[b]);
                    fprintf(cg->out, " = %s__ce_bind_%d.as.%s.%s;\n",
                            (rk == 1) ? "&" : "",
                            tid, bc->variant_name, bc->binding_field_names[b]);
                    emit_indent(cg);
                    fprintf(cg->out, "(void)%s;\n", bc->bindings[b]);
                }
            }
            break;
        }

        case STMT_SWITCH: {
            if (s->u.switch_s.is_choice_switch) {
                int tid = ++cg->temp_id;
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;

                emit_indent(cg);
                fprintf(cg->out, "%s __ce_sw_%d = ", s->u.switch_s.resolved_choice, tid);
                emit_expr(cg, s->u.switch_s.scrutinee);
                fputs(";\n", cg->out);

                emit_indent(cg);
                fprintf(cg->out, "switch (__ce_sw_%d.tag) {\n", tid);
                cg->indent++;

                bool has_default = false;
                for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                    const SwitchCase *sc = &s->u.switch_s.cases[i];
                    emit_indent(cg);
                    if (sc->is_default) {
                        has_default = true;
                        fputs("default: {\n", cg->out);
                    } else {
                        fprintf(cg->out, "case %s_%s: {\n", sc->resolved_choice_name, sc->variant_name);
                    }
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t case_saved_mask = cg->defer_active_mask;
                    CgCtrl ctrl = { cg->scope_depth, true };
                    DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);

                    for (size_t b = 0; b < sc->binding_count; b++) {
                        if (strcmp(sc->bindings[b], "_") == 0) continue;
                        int rk = sc->binding_ref_kind ? sc->binding_ref_kind[b] : 0;
                        emit_indent(cg);
                        emit_type_and_name(cg, sc->binding_types[b], sc->bindings[b]);
                        fprintf(cg->out, " = %s__ce_sw_%d.as.%s.%s;\n",
                                (rk == 1) ? "&" : "",
                                tid, sc->variant_name, sc->binding_field_names[b]);
                        emit_indent(cg);
                        fprintf(cg->out, "(void)%s;\n", sc->bindings[b]);
                    }
                    bool case_term = false;
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                        if (stmt_terminates(sc->stmts[j], true)) case_term = true;
                    }
                    if (!case_term) {
                        cg_emit_defers(cg, cg->scope_depth);
                        emit_indent(cg);
                        fputs("break;\n", cg->out);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = case_saved_mask;
                    cg->ctrl_count--;
                    cg->scope_depth--;

                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                }
                if (!has_default) {
                    emit_indent(cg);
                    fputs("default: CE_UNREACHABLE();\n", cg->out);
                }

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else if (s->u.switch_s.is_state_switch) {
                int tid = ++cg->temp_id;
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;

                emit_indent(cg);
                fprintf(cg->out, "CeState_%s __ce_st_%d = ", s->u.switch_s.resolved_state_tsym, tid);
                emit_expr(cg, s->u.switch_s.scrutinee);
                fputs(";\n", cg->out);

                emit_indent(cg);
                fprintf(cg->out, "switch (__ce_st_%d.tag) {\n", tid);
                cg->indent++;

                bool has_default = false;
                for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                    const SwitchCase *sc = &s->u.switch_s.cases[i];
                    if (sc->is_default) {
                        has_default = true;
                        emit_indent(cg);
                        fputs("default: {\n", cg->out);
                    } else {
                        for (int b = 0; b < CE_MAX_STATES; b++) {
                            if (sc->state_mask & (1ULL << b)) {
                                emit_indent(cg);
                                fprintf(cg->out, "case %d:\n", b);
                            }
                        }
                        emit_indent(cg);
                        fputs("{\n", cg->out);
                    }
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t case_saved_mask = cg->defer_active_mask;
                    CgCtrl ctrl = { cg->scope_depth, true };
                    DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);

                    if (!sc->is_default && sc->state_bind_name && sc->state_type) {
                        emit_indent(cg);
                        emit_type_and_name(cg, sc->state_type, sc->state_bind_name);
                        if (typeref_is_union_state(sc->state_type)) {
                            fprintf(cg->out, " = __ce_st_%d;\n", tid);
                        } else {
                            fprintf(cg->out, " = __ce_st_%d.val;\n", tid);
                        }
                        emit_indent(cg);
                        fprintf(cg->out, "(void)%s;\n", sc->state_bind_name);
                    }

                    bool case_term = false;
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                        if (stmt_terminates(sc->stmts[j], true)) case_term = true;
                    }
                    if (!case_term) {
                        if (sc->state_auto_rebind_end && sc->state_bind_name) {
                            emit_indent(cg);
                            emit_expr(cg, s->u.switch_s.scrutinee);
                            if (typeref_is_union_state(sc->state_type)) {
                                fprintf(cg->out, " = %s;\n", sc->state_bind_name);
                            } else {
                                int tag = 0;
                                for (int b = 0; b < CE_MAX_STATES; b++) {
                                    if (sc->state_mask & (1ULL << b)) { tag = b; break; }
                                }
                                fprintf(cg->out, " = ((CeState_%s){ .tag = %d, .val = %s });\n",
                                        s->u.switch_s.resolved_state_tsym, tag, sc->state_bind_name);
                            }
                        }
                        cg_emit_defers(cg, cg->scope_depth);
                        emit_indent(cg);
                        fputs("break;\n", cg->out);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = case_saved_mask;
                    cg->ctrl_count--;
                    cg->scope_depth--;

                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                }
                if (!has_default) {
                    emit_indent(cg);
                    fputs("default: CE_UNREACHABLE();\n", cg->out);
                }

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else {
                emit_indent(cg);
                fputs("switch (", cg->out);
                emit_expr(cg, s->u.switch_s.scrutinee);
                fputs(") {\n", cg->out);
                cg->indent++;
                for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                    const SwitchCase *sc = &s->u.switch_s.cases[i];
                    emit_indent(cg);
                    if (sc->is_default) {
                        fputs("default:\n", cg->out);
                    } else {
                        fputs("case ", cg->out);
                        emit_expr(cg, sc->case_expr);
                        fputs(":\n", cg->out);
                    }
                    cg->indent++;
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                    }
                    cg->indent--;
                }
                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            }
            break;
        }

        case STMT_RETURN:
            if (s->u.ret_s.with_alias && s->u.ret_s.expr && cg->cur_ret_type &&
                s->u.ret_s.expr->kind == EXPR_CHOICE_LIT) {
                int tid = ++cg->temp_id;
                char rname[32], aexpr[160];
                snprintf(rname, sizeof(rname), "__ce_ret_%d", tid);
                snprintf(aexpr, sizeof(aexpr), "%s.as.%s", rname, s->u.ret_s.expr->u.choice_lit.variant_name);
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;
                if (s->u.ret_s.defer_first && cg_has_defers(cg, 0)) {
                    cg_emit_defers(cg, 0);
                }
                emit_indent(cg);
                emit_type_and_name(cg, cg->cur_ret_type, rname);
                fputs(" = ", cg->out);
                emit_expr(cg, s->u.ret_s.expr);
                fputs(";\n", cg->out);
                const char *prev_name = cg->with_alias_name;
                const char *prev_expr = cg->with_alias_expr;
                cg->with_alias_name = s->u.ret_s.with_alias;
                cg->with_alias_expr = aexpr;
                if (s->u.ret_s.with_body && s->u.ret_s.with_body->kind == STMT_BLOCK) {
                    for (size_t wi = 0; wi < s->u.ret_s.with_body->u.block.count; wi++) {
                        emit_stmt(cg, s->u.ret_s.with_body->u.block.stmts[wi]);
                    }
                }
                cg->with_alias_name = prev_name;
                cg->with_alias_expr = prev_expr;
                if (!s->u.ret_s.defer_first && cg_has_defers(cg, 0)) {
                    cg_emit_defers(cg, 0);
                }
                emit_indent(cg);
                fprintf(cg->out, "return %s;\n", rname);
                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else if (cg_has_defers(cg, 0)) {
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;
                if (s->u.ret_s.defer_first) {
                    cg_emit_defers(cg, 0);
                    emit_indent(cg);
                    fputs("return", cg->out);
                    if (s->u.ret_s.expr) {
                        fputc(' ', cg->out);
                        emit_expr(cg, s->u.ret_s.expr);
                    }
                    fputs(";\n", cg->out);
                } else if (s->u.ret_s.expr && cg->cur_ret_type) {
                    int tid = ++cg->temp_id;
                    char rname[32];
                    snprintf(rname, sizeof(rname), "__ce_ret_%d", tid);
                    emit_indent(cg);
                    emit_type_and_name(cg, cg->cur_ret_type, rname);
                    fputs(" = ", cg->out);
                    emit_expr(cg, s->u.ret_s.expr);
                    fputs(";\n", cg->out);
                    cg_emit_defers(cg, 0);
                    emit_indent(cg);
                    fprintf(cg->out, "return %s;\n", rname);
                } else {
                    cg_emit_defers(cg, 0);
                    emit_indent(cg);
                    fputs("return;\n", cg->out);
                }
                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else if (s->u.switch_s.is_state_switch) {
                int tid = ++cg->temp_id;
                emit_indent(cg);
                fputs("{\n", cg->out);
                cg->indent++;

                emit_indent(cg);
                fprintf(cg->out, "CeState_%s __ce_st_%d = ", s->u.switch_s.resolved_state_tsym, tid);
                emit_expr(cg, s->u.switch_s.scrutinee);
                fputs(";\n", cg->out);

                emit_indent(cg);
                fprintf(cg->out, "switch (__ce_st_%d.tag) {\n", tid);
                cg->indent++;

                bool has_default = false;
                for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                    const SwitchCase *sc = &s->u.switch_s.cases[i];
                    if (sc->is_default) {
                        has_default = true;
                        emit_indent(cg);
                        fputs("default: {\n", cg->out);
                    } else {
                        for (int b = 0; b < CE_MAX_STATES; b++) {
                            if (sc->state_mask & (1ULL << b)) {
                                emit_indent(cg);
                                fprintf(cg->out, "case %d:\n", b);
                            }
                        }
                        emit_indent(cg);
                        fputs("{\n", cg->out);
                    }
                    cg->indent++;
                    cg->scope_depth++;
                    uint64_t case_saved_mask = cg->defer_active_mask;
                    CgCtrl ctrl = { cg->scope_depth, true };
                    DA_PUSH(cg->ctrls, cg->ctrl_count, cg->ctrl_cap, ctrl);

                    if (!sc->is_default && sc->state_bind_name && sc->state_type) {
                        emit_indent(cg);
                        emit_type_and_name(cg, sc->state_type, sc->state_bind_name);
                        if (typeref_is_union_state(sc->state_type)) {
                            fprintf(cg->out, " = __ce_st_%d;\n", tid);
                        } else {
                            fprintf(cg->out, " = __ce_st_%d.val;\n", tid);
                        }
                        emit_indent(cg);
                        fprintf(cg->out, "(void)%s;\n", sc->state_bind_name);
                    }

                    bool case_term = false;
                    for (size_t j = 0; j < sc->stmt_count; j++) {
                        emit_stmt(cg, sc->stmts[j]);
                        if (stmt_terminates(sc->stmts[j], true)) case_term = true;
                    }
                    if (!case_term) {
                        if (sc->state_auto_rebind_end && sc->state_bind_name) {
                            emit_indent(cg);
                            emit_expr(cg, s->u.switch_s.scrutinee);
                            if (typeref_is_union_state(sc->state_type)) {
                                fprintf(cg->out, " = %s;\n", sc->state_bind_name);
                            } else {
                                int tag = 0;
                                for (int b = 0; b < CE_MAX_STATES; b++) {
                                    if (sc->state_mask & (1ULL << b)) { tag = b; break; }
                                }
                                fprintf(cg->out, " = ((CeState_%s){ .tag = %d, .val = %s });\n",
                                        s->u.switch_s.resolved_state_tsym, tag, sc->state_bind_name);
                            }
                        }
                        cg_emit_defers(cg, cg->scope_depth);
                        emit_indent(cg);
                        fputs("break;\n", cg->out);
                    }
                    while (cg->defer_count > 0 && cg->defers[cg->defer_count - 1].scope_depth == cg->scope_depth) {
                        cg->defer_count--;
                    }
                    cg->defer_active_mask = case_saved_mask;
                    cg->ctrl_count--;
                    cg->scope_depth--;

                    cg->indent--;
                    emit_indent(cg);
                    fputs("}\n", cg->out);
                }
                if (!has_default) {
                    emit_indent(cg);
                    fputs("default: CE_UNREACHABLE();\n", cg->out);
                }

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);

                cg->indent--;
                emit_indent(cg);
                fputs("}\n", cg->out);
            } else {
                emit_indent(cg);
                fputs("return", cg->out);
                if (s->u.ret_s.expr) {
                    fputc(' ', cg->out);
                    emit_expr(cg, s->u.ret_s.expr);
                }
                fputs(";\n", cg->out);
            }
            break;

        case STMT_BREAK:
            if (cg->ctrl_count > 0) {
                int min_d = cg->ctrls[cg->ctrl_count - 1].scope_depth;
                cg_emit_defers(cg, min_d);
            }
            if (s->u.ctrl_s.state_auto_rebind && s->u.ctrl_s.rebind_scrutinee &&
                s->u.ctrl_s.rebind_tsym && s->u.ctrl_s.rebind_bind_name) {
                emit_indent(cg);
                emit_expr(cg, s->u.ctrl_s.rebind_scrutinee);
                if (s->u.ctrl_s.rebind_is_union) {
                    fprintf(cg->out, " = %s;\n", s->u.ctrl_s.rebind_bind_name);
                } else {
                    fprintf(cg->out, " = ((CeState_%s){ .tag = %d, .val = %s });\n",
                            s->u.ctrl_s.rebind_tsym, s->u.ctrl_s.rebind_tag, s->u.ctrl_s.rebind_bind_name);
                }
            }
            emit_indent(cg);
            fputs("break;\n", cg->out);
            break;

        case STMT_CONTINUE:
            for (int k = (int)cg->ctrl_count - 1; k >= 0; k--) {
                if (!cg->ctrls[k].is_switch) {
                    cg_emit_defers(cg, cg->ctrls[k].scope_depth);
                    break;
                }
            }
            if (s->u.ctrl_s.state_auto_rebind && s->u.ctrl_s.rebind_scrutinee &&
                s->u.ctrl_s.rebind_tsym && s->u.ctrl_s.rebind_bind_name) {
                emit_indent(cg);
                emit_expr(cg, s->u.ctrl_s.rebind_scrutinee);
                if (s->u.ctrl_s.rebind_is_union) {
                    fprintf(cg->out, " = %s;\n", s->u.ctrl_s.rebind_bind_name);
                } else {
                    fprintf(cg->out, " = ((CeState_%s){ .tag = %d, .val = %s });\n",
                            s->u.ctrl_s.rebind_tsym, s->u.ctrl_s.rebind_tag, s->u.ctrl_s.rebind_bind_name);
                }
            }
            emit_indent(cg);
            fputs("continue;\n", cg->out);
            break;

        case STMT_GOTO:
            emit_indent(cg);
            fprintf(cg->out, "goto %s;\n", s->u.goto_s.label);
            break;

        case STMT_LABEL:
            fprintf(cg->out, "%s:\n", s->u.label_s.label);
            if (s->u.label_s.stmt) {
                emit_stmt(cg, s->u.label_s.stmt);
            } else {
                emit_indent(cg);
                fputs(";\n", cg->out);
            }
            break;
    }
}

static void emit_import_include(Codegen *cg, const char *import_path) {
    /* Emit flattened basename header so relative imports match flat .ce_tmp/ / build/ dirs */
    const char *s1 = strrchr(import_path, '/');
    const char *s2 = strrchr(import_path, '\\');
    const char *base = (s1 > s2 ? s1 : s2);
    base = base ? base + 1 : import_path;
    size_t len = strlen(base);
    if (len > 3 && strcmp(base + len - 3, ".ce") == 0) {
        fprintf(cg->out, "#include \"%.*s.h\"\n", (int)(len - 3), base);
    } else {
        fprintf(cg->out, "#include \"%s.h\"\n", base);
    }
}

static int estimate_type_align(const Program *prog, const TypeRef *t, int depth) {
    if (!t || !t->base_name) return 8;
    if (t->pointer_depth > 0 || t->is_slice || t->is_list || t->fn_ptr_params) return 8;
    const char *b = t->base_name;
    if (strcmp(b, "long double") == 0) return 16;
    if (strcmp(b, "char") == 0 || strcmp(b, "signed char") == 0 || strcmp(b, "unsigned char") == 0 ||
        strcmp(b, "bool") == 0 || strcmp(b, "_Bool") == 0 ||
        strcmp(b, "int8_t") == 0 || strcmp(b, "uint8_t") == 0) return 1;
    if (strcmp(b, "short") == 0 || strcmp(b, "unsigned short") == 0 || strcmp(b, "short int") == 0 ||
        strcmp(b, "int16_t") == 0 || strcmp(b, "uint16_t") == 0) return 2;
    if (strcmp(b, "int") == 0 || strcmp(b, "unsigned") == 0 || strcmp(b, "unsigned int") == 0 ||
        strcmp(b, "signed") == 0 || strcmp(b, "signed int") == 0 || strcmp(b, "float") == 0 ||
        strcmp(b, "int32_t") == 0 || strcmp(b, "uint32_t") == 0) return 4;
    if (prog && depth < 4) {
        for (size_t i = 0; i < prog->count; i++) {
            const Decl *d = prog->decls[i];
            if (d->kind == DECL_ENUM && d->u.enum_d.name && strcmp(d->u.enum_d.name, b) == 0) {
                return 4;
            }
            if (d->kind == DECL_STRUCT && d->u.struct_d.name && strcmp(d->u.struct_d.name, b) == 0) {
                int max_a = 1;
                for (size_t f = 0; f < d->u.struct_d.field_count; f++) {
                    int fa = estimate_type_align(prog, d->u.struct_d.fields[f].type, depth + 1);
                    if (fa > max_a) max_a = fa;
                }
                return max_a;
            }
            if (d->kind == DECL_CHOICE && d->u.choice_d.name && strcmp(d->u.choice_d.name, b) == 0) {
                int max_a = 4; /* tag enum */
                for (size_t v = 0; v < d->u.choice_d.variant_count; v++) {
                    for (size_t f = 0; f < d->u.choice_d.variants[v].field_count; f++) {
                        int fa = estimate_type_align(prog, d->u.choice_d.variants[v].fields[f].type, depth + 1);
                        if (fa > max_a) max_a = fa;
                    }
                }
                return max_a;
            }
        }
    }
    return 8;
}

static void emit_fields_ordered(Codegen *cg, const FieldDecl *fields, size_t count, bool is_compact) {
    if (!is_compact || count <= 1) {
        for (size_t i = 0; i < count; i++) {
            emit_indent(cg);
            emit_type_and_name(cg, fields[i].type, fields[i].name);
            if (fields[i].attrs) fprintf(cg->out, " %s", fields[i].attrs);
            fputs(";\n", cg->out);
        }
        return;
    }
    size_t stack_ord[128];
    size_t *ord = count <= 128 ? stack_ord : (size_t *)malloc(count * sizeof(size_t));
    for (size_t i = 0; i < count; i++) ord[i] = i;
    /* Stable insertion sort by descending alignment */
    for (size_t i = 1; i < count; i++) {
        size_t key = ord[i];
        int key_a = estimate_type_align(cg->prog, fields[key].type, 0);
        size_t j = i;
        while (j > 0 && estimate_type_align(cg->prog, fields[ord[j - 1]].type, 0) < key_a) {
            ord[j] = ord[j - 1];
            j--;
        }
        ord[j] = key;
    }
    for (size_t i = 0; i < count; i++) {
        emit_indent(cg);
        emit_type_and_name(cg, fields[ord[i]].type, fields[ord[i]].name);
        if (fields[ord[i]].attrs) fprintf(cg->out, " %s", fields[ord[i]].attrs);
        fputs(";\n", cg->out);
    }
    if (ord != stack_ord) free(ord);
}

static void emit_decl(Codegen *cg, const Decl *d) {
    if (d->is_imported) return;
    switch (d->kind) {
        case DECL_PREPROC:
            fprintf(cg->out, "%s\n", d->u.preproc);
            break;

        case DECL_IMPORT:
            emit_import_include(cg, d->u.import_path);
            break;

        case DECL_ASM:
            emit_line_directive(cg, d->line);
            fprintf(cg->out, "%s;\n\n", d->u.asm_code);
            break;

        case DECL_EXTERN_TYPE:
            /* Checked by frontend only; already provided by #include */
            break;

        case DECL_STRUCT: {
            bool already_td = false;
            if (d->u.struct_d.name) {
                for (size_t k = 0; k < cg->fwd_count; k++) {
                    if (strcmp(cg->fwd_typedefs[k], d->u.struct_d.name) == 0) {
                        already_td = true;
                        break;
                    }
                }
            }
            emit_line_directive(cg, d->line);
            if (already_td) {
                fputs("struct ", cg->out);
            } else {
                fputs("typedef struct ", cg->out);
            }
            if (d->u.struct_d.pre_attrs) fprintf(cg->out, "%s ", d->u.struct_d.pre_attrs);
            fprintf(cg->out, "%s {\n", d->u.struct_d.name ? d->u.struct_d.name : "");
            cg->indent = 1;
            emit_fields_ordered(cg, d->u.struct_d.fields, d->u.struct_d.field_count, d->u.struct_d.is_compact);
            cg->indent = 0;
            fputc('}', cg->out);
            if (d->u.struct_d.post_attrs) fprintf(cg->out, " %s", d->u.struct_d.post_attrs);
            if (already_td) {
                fputs(";\n\n", cg->out);
            } else {
                fprintf(cg->out, " %s;\n\n", d->u.struct_d.name ? d->u.struct_d.name : "");
            }
            if (d->u.struct_d.state_count > 0 && d->u.struct_d.name) {
                fprintf(cg->out, "#ifndef CeState_%s_DEFINED\n#define CeState_%s_DEFINED\n",
                        d->u.struct_d.name, d->u.struct_d.name);
                fprintf(cg->out, "typedef struct CeState_%s { int tag; %s val; } CeState_%s;\n",
                        d->u.struct_d.name, d->u.struct_d.name, d->u.struct_d.name);
                fputs("#endif\n\n", cg->out);
            }
            break;
        }

        case DECL_CHOICE: {
            const char *cname = d->u.choice_d.name;
            bool already_td = false;
            if (cname) {
                for (size_t k = 0; k < cg->fwd_count; k++) {
                    if (strcmp(cg->fwd_typedefs[k], cname) == 0) {
                        already_td = true;
                        break;
                    }
                }
            }
            emit_line_directive(cg, d->line);
            fprintf(cg->out, "typedef enum {\n");
            for (size_t i = 0; i < d->u.choice_d.variant_count; i++) {
                fprintf(cg->out, "    %s_%s%s\n", cname, d->u.choice_d.variants[i].name,
                        (i + 1 < d->u.choice_d.variant_count) ? "," : "");
            }
            fprintf(cg->out, "} %s_Tag;\n", cname);

            bool any_fields = false;
            for (size_t i = 0; i < d->u.choice_d.variant_count; i++) {
                if (d->u.choice_d.variants[i].field_count > 0) {
                    any_fields = true;
                    break;
                }
            }

            if (already_td) {
                fprintf(cg->out, "struct %s {\n", cname);
            } else {
                fprintf(cg->out, "typedef struct %s {\n", cname);
            }
            fprintf(cg->out, "    %s_Tag tag;\n", cname);
            if (any_fields) {
                fprintf(cg->out, "    union {\n");
                for (size_t i = 0; i < d->u.choice_d.variant_count; i++) {
                    const VariantDecl *vd = &d->u.choice_d.variants[i];
                    if (vd->field_count == 0) continue;
                    fprintf(cg->out, "        struct {\n");
                    cg->indent = 3;
                    emit_fields_ordered(cg, vd->fields, vd->field_count, d->u.choice_d.is_compact);
                    cg->indent = 0;
                    fprintf(cg->out, "        } %s;\n", vd->name);
                }
                fprintf(cg->out, "    } as;\n");
            }
            if (already_td) {
                fputs("};\n\n", cg->out);
            } else {
                fprintf(cg->out, "} %s;\n\n", cname);
            }
            break;
        }

        case DECL_TYPEDEF:
            if (d->u.typedef_d.alias && d->u.typedef_d.target->is_struct_kw) {
                DA_PUSH(cg->fwd_typedefs, cg->fwd_count, cg->fwd_cap, d->u.typedef_d.alias);
            }
            emit_line_directive(cg, d->line);
            fputs("typedef ", cg->out);
            emit_type_and_name(cg, d->u.typedef_d.target, d->u.typedef_d.alias);
            fputs(";\n\n", cg->out);
            break;

        case DECL_ENUM:
            emit_line_directive(cg, d->line);
            if (d->u.enum_d.name) {
                fprintf(cg->out, "typedef enum %s {\n", d->u.enum_d.name);
            } else {
                fputs("enum {\n", cg->out);
            }
            for (size_t i = 0; i < d->u.enum_d.count; i++) {
                fprintf(cg->out, "    %s", d->u.enum_d.items[i]);
                if (d->u.enum_d.values[i]) {
                    fputs(" = ", cg->out);
                    emit_expr(cg, d->u.enum_d.values[i]);
                }
                fputs((i + 1 < d->u.enum_d.count) ? ",\n" : "\n", cg->out);
            }
            if (d->u.enum_d.name) {
                fprintf(cg->out, "} %s;\n\n", d->u.enum_d.name);
            } else {
                fputs("};\n\n", cg->out);
            }
            break;

        case DECL_FUNC:
            if (d->u.func_d.is_extern && !d->u.func_d.body) {
                /* Extern prototype is for frontend checking only; #include supplies the C decl */
                break;
            }
            emit_line_directive(cg, d->line);
            if (d->u.func_d.prefix_attrs) fprintf(cg->out, "%s ", d->u.func_d.prefix_attrs);
            if (d->u.func_d.is_static) fputs("static ", cg->out);
            if (d->u.func_d.is_inline) fputs("inline ", cg->out);
            emit_type(cg, d->u.func_d.ret_type);
            if (d->u.func_d.ret_type->pointer_depth == 0) fputc(' ', cg->out);
            if (d->u.func_d.call_conv) fprintf(cg->out, "%s ", d->u.func_d.call_conv);
            fprintf(cg->out, "%s(", d->u.func_d.name);
            if (d->u.func_d.param_count == 0 && !d->u.func_d.is_variadic) {
                fputs("void", cg->out);
            } else {
                for (size_t i = 0; i < d->u.func_d.param_count; i++) {
                    if (i > 0) fputs(", ", cg->out);
                    emit_type_and_name(cg, d->u.func_d.params[i].type, d->u.func_d.params[i].name);
                    if (d->u.func_d.params[i].attrs) fprintf(cg->out, " %s", d->u.func_d.params[i].attrs);
                }
                if (d->u.func_d.is_variadic) {
                    if (d->u.func_d.param_count > 0) fputs(", ", cg->out);
                    fputs("...", cg->out);
                }
            }
            fputc(')', cg->out);
            if (d->u.func_d.suffix_attrs) fprintf(cg->out, " %s", d->u.func_d.suffix_attrs);
            if (d->u.func_d.body) {
                fputc('\n', cg->out);
                cg->indent = 0;
                cg->cur_ret_type = d->u.func_d.ret_type;
                cg->scope_depth = 0;
                cg->defer_count = 0;
                cg->defer_active_mask = 0;
                cg->ctrl_count = 0;
                emit_stmt(cg, d->u.func_d.body);
                cg->cur_ret_type = NULL;
                fputc('\n', cg->out);
            } else {
                fputs(";\n\n", cg->out);
            }
            break;

        case DECL_GLOBAL_VAR:
            if (d->u.var_d.is_extern) break;
            emit_line_directive(cg, d->line);
            if (d->u.var_d.prefix_attrs) fprintf(cg->out, "%s ", d->u.var_d.prefix_attrs);
            if (d->u.var_d.is_static) fputs("static ", cg->out);
            emit_type_and_name(cg, d->u.var_d.type, d->u.var_d.name);
            if (d->u.var_d.suffix_attrs) fprintf(cg->out, " %s", d->u.var_d.suffix_attrs);
            if (d->u.var_d.init) {
                fputs(" = ", cg->out);
                emit_expr(cg, d->u.var_d.init);
            }
            fputs(";\n\n", cg->out);
            break;
    }
}

typedef struct {
    const TypeRef **items;
    size_t count;
    size_t cap;
    const TypeRef **lists;
    size_t list_count;
    size_t list_cap;
    bool uses_allocator;
} SliceSet;

static void collect_slice_type(SliceSet *ss, const TypeRef *tr) {
    if (!tr) return;
    if (tr->base_name && strcmp(tr->base_name, "Allocator") == 0) {
        ss->uses_allocator = true;
    }
    if (tr->is_list) {
        ss->uses_allocator = true;
        char mbuf[128], existing[128];
        ce_list_mangle(tr, mbuf, sizeof(mbuf));
        for (size_t i = 0; i < ss->list_count; i++) {
            ce_list_mangle(ss->lists[i], existing, sizeof(existing));
            if (strcmp(mbuf, existing) == 0) return;
        }
        DA_PUSH(ss->lists, ss->list_count, ss->list_cap, tr);
        TypeRef *sl = (TypeRef *)calloc(1, sizeof(TypeRef));
        sl->base_name = ce_strdup(tr->base_name);
        sl->is_const = tr->is_const;
        sl->is_volatile = tr->is_volatile;
        sl->is_struct_kw = tr->is_struct_kw;
        sl->elem_ptr_depth = tr->elem_ptr_depth;
        sl->is_slice = true;
        collect_slice_type(ss, sl);
        return;
    }
    if (!tr->is_slice) return;
    char mbuf[128], existing[128];
    ce_slice_mangle(tr, mbuf, sizeof(mbuf));
    for (size_t i = 0; i < ss->count; i++) {
        ce_slice_mangle(ss->items[i], existing, sizeof(existing));
        if (strcmp(mbuf, existing) == 0) return;
    }
    DA_PUSH(ss->items, ss->count, ss->cap, tr);
}

static void collect_slices_stmt(SliceSet *ss, const Stmt *s) {
    if (!s) return;
    switch (s->kind) {
        case STMT_BLOCK:
            for (size_t i = 0; i < s->u.block.count; i++) collect_slices_stmt(ss, s->u.block.stmts[i]);
            break;
        case STMT_MULTI_DECL:
            for (size_t i = 0; i < s->u.multi_decl.count; i++) {
                collect_slices_stmt(ss, s->u.multi_decl.decls[i]);
            }
            break;

        case STMT_VAR_DECL:
            collect_slice_type(ss, s->u.var_decl.type);
            break;
        case STMT_IF:
            collect_slices_stmt(ss, s->u.if_s.then_s);
            collect_slices_stmt(ss, s->u.if_s.else_s);
            break;
        case STMT_WHILE:
        case STMT_DO_WHILE:
            collect_slices_stmt(ss, s->u.while_s.body);
            break;
        case STMT_FOR:
            collect_slices_stmt(ss, s->u.for_s.init);
            collect_slices_stmt(ss, s->u.for_s.body);
            break;
        case STMT_CHOICE_BIND:
            for (size_t b = 0; b < s->u.choice_bind.bind_case.binding_count; b++) {
                if (s->u.choice_bind.bind_case.binding_types)
                    collect_slice_type(ss, s->u.choice_bind.bind_case.binding_types[b]);
            }
            for (size_t i = 0; i < s->u.choice_bind.case_count; i++) {
                const SwitchCase *sc = &s->u.choice_bind.cases[i];
                for (size_t b = 0; b < sc->binding_count; b++) {
                    if (sc->binding_types) collect_slice_type(ss, sc->binding_types[b]);
                }
                for (size_t j = 0; j < sc->stmt_count; j++) collect_slices_stmt(ss, sc->stmts[j]);
            }
            break;
        case STMT_SWITCH:
            for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                const SwitchCase *sc = &s->u.switch_s.cases[i];
                for (size_t b = 0; b < sc->binding_count; b++) {
                    if (sc->binding_types) collect_slice_type(ss, sc->binding_types[b]);
                }
                for (size_t j = 0; j < sc->stmt_count; j++) collect_slices_stmt(ss, sc->stmts[j]);
            }
            break;
        case STMT_DEFER:
            collect_slices_stmt(ss, s->u.defer_s.body);
            break;
        case STMT_LABEL:
            collect_slices_stmt(ss, s->u.label_s.stmt);
            break;
        default:
            break;
    }
}

static void collect_slices_prog(SliceSet *ss, const Program *prog) {
    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        switch (d->kind) {
            case DECL_STRUCT:
                for (size_t f = 0; f < d->u.struct_d.field_count; f++)
                    collect_slice_type(ss, d->u.struct_d.fields[f].type);
                break;
            case DECL_CHOICE:
                for (size_t v = 0; v < d->u.choice_d.variant_count; v++)
                    for (size_t f = 0; f < d->u.choice_d.variants[v].field_count; f++)
                        collect_slice_type(ss, d->u.choice_d.variants[v].fields[f].type);
                break;
            case DECL_FUNC:
                collect_slice_type(ss, d->u.func_d.ret_type);
                for (size_t p = 0; p < d->u.func_d.param_count; p++)
                    collect_slice_type(ss, d->u.func_d.params[p].type);
                collect_slices_stmt(ss, d->u.func_d.body);
                break;
            case DECL_GLOBAL_VAR:
                collect_slice_type(ss, d->u.var_d.type);
                break;
            case DECL_TYPEDEF:
                collect_slice_type(ss, d->u.typedef_d.target);
                break;
            default:
                break;
        }
    }
}

static bool is_local_type_decl(const Program *prog, const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        if (d->kind == DECL_STRUCT && d->u.struct_d.name && strcmp(d->u.struct_d.name, name) == 0) return true;
        if (d->kind == DECL_CHOICE && d->u.choice_d.name && strcmp(d->u.choice_d.name, name) == 0) return true;
        if (d->kind == DECL_ENUM && d->u.enum_d.name && strcmp(d->u.enum_d.name, name) == 0) return true;
        if (d->kind == DECL_TYPEDEF && d->u.typedef_d.alias && strcmp(d->u.typedef_d.alias, name) == 0) return true;
    }
    return false;
}

static bool has_local_struct_or_choice(const Program *prog, const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        if (d->kind == DECL_STRUCT && d->u.struct_d.name && strcmp(d->u.struct_d.name, name) == 0) return true;
        if (d->kind == DECL_CHOICE && d->u.choice_d.name && strcmp(d->u.choice_d.name, name) == 0) return true;
    }
    return false;
}

static void emit_one_slice_def(const TypeRef *tr, FILE *out) {
    char mbuf[128], stars[16];
    ce_slice_mangle(tr, mbuf, sizeof(mbuf));
    size_t sp = 0;
    for (int k = 0; k < tr->elem_ptr_depth && sp + 1 < sizeof(stars); k++) stars[sp++] = '*';
    stars[sp] = '\0';
    fprintf(out, "#ifndef %s_DEFINED\n#define %s_DEFINED\n", mbuf, mbuf);
    fprintf(out, "typedef struct %s { %s%s%s%s %s*ptr; size_t len; } %s;\n",
            mbuf,
            tr->is_const ? "const " : "",
            tr->is_volatile ? "volatile " : "",
            tr->is_struct_kw ? "struct " : "",
            tr->base_name,
            stars,
            mbuf);
    fputs("#endif\n", out);
}

static bool is_linear_type_name(const Program *prog, const char *name) {
    if (!prog || !name) return false;
    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->kind == DECL_STRUCT && d->u.struct_d.is_linear && d->u.struct_d.name && strcmp(d->u.struct_d.name, name) == 0) return true;
        if (d->kind == DECL_CHOICE && d->u.choice_d.is_linear && d->u.choice_d.name && strcmp(d->u.choice_d.name, name) == 0) return true;
    }
    return false;
}

static void emit_one_list_def(const Program *prog, const TypeRef *tr, FILE *out) {
    char mbuf[128], stars[16];
    ce_list_mangle(tr, mbuf, sizeof(mbuf));
    size_t sp = 0;
    for (int k = 0; k < tr->elem_ptr_depth && sp + 1 < sizeof(stars); k++) stars[sp++] = '*';
    stars[sp] = '\0';
    const char *cqual = tr->is_const ? "const " : "";
    const char *vqual = tr->is_volatile ? "volatile " : "";
    const char *squal = tr->is_struct_kw ? "struct " : "";
    bool elem_lin = (tr->elem_ptr_depth == 0) && is_linear_type_name(prog, tr->base_name);
    fprintf(out, "#ifndef %s_DEFINED\n#define %s_DEFINED\n", mbuf, mbuf);
    fprintf(out, "typedef struct %s { %s%s%s%s %s*ptr; size_t len; size_t cap; } %s;\n",
            mbuf, cqual, vqual, squal, tr->base_name, stars, mbuf);
    fprintf(out, "typedef enum %s_Result_Tag { %s_Result_Ok, %s_Result_Oom } %s_Result_Tag;\n",
            mbuf, mbuf, mbuf, mbuf);
    if (elem_lin) {
        fprintf(out, "typedef struct %s_Result { %s_Result_Tag tag; union { struct { %s list; } Ok; struct { %s list; %s%s%s%s%s value; } Oom; } as; } %s_Result;\n",
                mbuf, mbuf, mbuf, mbuf, cqual, vqual, squal, tr->base_name, stars, mbuf);
        fprintf(out, "typedef enum %s_PopResult_Tag { %s_PopResult_Some, %s_PopResult_Empty } %s_PopResult_Tag;\n",
                mbuf, mbuf, mbuf, mbuf);
        fprintf(out, "typedef struct %s_PopResult { %s_PopResult_Tag tag; union { struct { %s list; %s%s%s%s%s value; } Some; struct { %s list; } Empty; } as; } %s_PopResult;\n",
                mbuf, mbuf, mbuf, cqual, vqual, squal, tr->base_name, stars, mbuf, mbuf);
        fprintf(out, "typedef enum %s_ReleaseResult_Tag { %s_ReleaseResult_Ok, %s_ReleaseResult_NotEmpty } %s_ReleaseResult_Tag;\n",
                mbuf, mbuf, mbuf, mbuf);
        fprintf(out, "typedef struct %s_ReleaseResult { %s_ReleaseResult_Tag tag; union { struct { %s list; } NotEmpty; } as; } %s_ReleaseResult;\n",
                mbuf, mbuf, mbuf, mbuf);
    } else {
        fprintf(out, "typedef struct %s_Result { %s_Result_Tag tag; union { struct { %s list; } Ok; struct { %s list; } Oom; } as; } %s_Result;\n",
                mbuf, mbuf, mbuf, mbuf, mbuf);
    }
    fprintf(out, "static inline %s_Result %s_push(CeAllocator a, %s xs, %s%s%s%s%s val) {\n",
            mbuf, mbuf, mbuf, cqual, vqual, squal, tr->base_name, stars);
    fprintf(out, "    %s_Result r;\n", mbuf);
    fprintf(out, "    if (xs.len >= xs.cap) {\n");
    fprintf(out, "        if (!ce_list_grow_raw(a, (void **)&xs.ptr, &xs.cap, sizeof(%s%s%s%s%s), xs.len + 1)) {\n",
            cqual, vqual, squal, tr->base_name, stars);
    if (elem_lin) {
        fprintf(out, "            r.tag = %s_Result_Oom; r.as.Oom.list = xs; r.as.Oom.value = val; return r;\n", mbuf);
    } else {
        fprintf(out, "            r.tag = %s_Result_Oom; r.as.Oom.list = xs; return r;\n", mbuf);
    }
    fprintf(out, "        }\n    }\n");
    fprintf(out, "    xs.ptr[xs.len++] = val;\n");
    fprintf(out, "    r.tag = %s_Result_Ok; r.as.Ok.list = xs; return r;\n}\n", mbuf);
    if (!elem_lin) {
        fprintf(out, "static inline bool %s_push_ptr(CeAllocator a, %s *xs, %s%s%s%s%s val) {\n",
                mbuf, mbuf, cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    if (xs->len >= xs->cap) {\n");
        fprintf(out, "        if (!ce_list_grow_raw(a, (void **)&xs->ptr, &xs->cap, sizeof(%s%s%s%s%s), xs->len + 1)) return false;\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    }\n    xs->ptr[xs->len++] = val;\n    return true;\n}\n");
        fprintf(out, "static inline %s_Result %s_copy(CeAllocator dst, %s xs) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_Result r;\n    %s out = { NULL, 0, 0 };\n", mbuf, mbuf);
        fprintf(out, "    if (xs.len > 0) {\n");
        fprintf(out, "        if (!ce_list_grow_raw(dst, (void **)&out.ptr, &out.cap, sizeof(%s%s%s%s%s), xs.len)) {\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "            r.tag = %s_Result_Oom; r.as.Oom.list = out; return r;\n", mbuf);
        fprintf(out, "        }\n");
        fprintf(out, "        memcpy(out.ptr, xs.ptr, xs.len * sizeof(%s%s%s%s%s));\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "        out.len = xs.len;\n    }\n");
        fprintf(out, "    r.tag = %s_Result_Ok; r.as.Ok.list = out; return r;\n}\n", mbuf);
    }
    fprintf(out, "typedef enum %s_MoveResult_Tag { %s_MoveResult_Ok, %s_MoveResult_Oom } %s_MoveResult_Tag;\n",
            mbuf, mbuf, mbuf, mbuf);
    fprintf(out, "typedef struct %s_MoveResult { %s_MoveResult_Tag tag; union { struct { %s list; } Ok; struct { %s list; } Oom; } as; } %s_MoveResult;\n",
            mbuf, mbuf, mbuf, mbuf, mbuf);
    if (elem_lin) {
        fprintf(out, "static inline %s_MoveResult %s_reserve(CeAllocator a, %s xs, size_t min_cap) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_MoveResult r;\n", mbuf);
        fprintf(out, "    if (min_cap > xs.cap) {\n");
        fprintf(out, "        if (!ce_list_grow_raw(a, (void **)&xs.ptr, &xs.cap, sizeof(%s%s%s%s%s), min_cap)) {\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "            r.tag = %s_MoveResult_Oom; r.as.Oom.list = xs; return r;\n", mbuf);
        fprintf(out, "        }\n    }\n");
        fprintf(out, "    r.tag = %s_MoveResult_Ok; r.as.Ok.list = xs; return r;\n}\n", mbuf);
    } else {
        fprintf(out, "static inline %s_Result %s_reserve(CeAllocator a, %s xs, size_t min_cap) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_Result r;\n", mbuf);
        fprintf(out, "    if (min_cap > xs.cap) {\n");
        fprintf(out, "        if (!ce_list_grow_raw(a, (void **)&xs.ptr, &xs.cap, sizeof(%s%s%s%s%s), min_cap)) {\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "            r.tag = %s_Result_Oom; r.as.Oom.list = xs; return r;\n", mbuf);
        fprintf(out, "        }\n    }\n");
        fprintf(out, "    r.tag = %s_Result_Ok; r.as.Ok.list = xs; return r;\n}\n", mbuf);
    }
    if (!elem_lin) {
        fprintf(out, "static inline bool %s_reserve_ptr(CeAllocator a, %s *xs, size_t min_cap) {\n", mbuf, mbuf);
        fprintf(out, "    if (min_cap > xs->cap) {\n");
        fprintf(out, "        if (!ce_list_grow_raw(a, (void **)&xs->ptr, &xs->cap, sizeof(%s%s%s%s%s), min_cap)) return false;\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    }\n    return true;\n}\n");
    }
    fprintf(out, "static inline %s_MoveResult %s_move(CeAllocator src, CeAllocator dst, %s xs) {\n", mbuf, mbuf, mbuf);
    fprintf(out, "    %s_MoveResult r;\n    %s out = { NULL, 0, 0 };\n", mbuf, mbuf);
    fprintf(out, "    if (xs.len > 0) {\n");
    fprintf(out, "        if (!ce_list_grow_raw(dst, (void **)&out.ptr, &out.cap, sizeof(%s%s%s%s%s), xs.len)) {\n",
            cqual, vqual, squal, tr->base_name, stars);
    fprintf(out, "            r.tag = %s_MoveResult_Oom; r.as.Oom.list = xs; return r;\n", mbuf);
    fprintf(out, "        }\n");
    fprintf(out, "        memcpy(out.ptr, xs.ptr, xs.len * sizeof(%s%s%s%s%s));\n",
            cqual, vqual, squal, tr->base_name, stars);
    fprintf(out, "        out.len = xs.len;\n    }\n");
    fprintf(out, "    if (src.ce_i_free && xs.ptr) src.ce_i_free(src.ce_i_ctx, xs.ptr, xs.cap * sizeof(%s%s%s%s%s));\n",
            cqual, vqual, squal, tr->base_name, stars);
    fprintf(out, "    r.tag = %s_MoveResult_Ok; r.as.Ok.list = out; return r;\n}\n", mbuf);
    fprintf(out, "static inline %s %s_try_compact(CeAllocator a, %s xs) {\n", mbuf, mbuf, mbuf);
    fprintf(out, "    ce_list_compact_raw(a, (void **)&xs.ptr, &xs.cap, sizeof(%s%s%s%s%s), xs.len);\n",
            cqual, vqual, squal, tr->base_name, stars);
    fprintf(out, "    return xs;\n}\n");
    if (elem_lin) {
        fprintf(out, "static inline %s_PopResult %s_pop(%s xs) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_PopResult r;\n", mbuf);
        fprintf(out, "    if (xs.len == 0) { r.tag = %s_PopResult_Empty; r.as.Empty.list = xs; return r; }\n", mbuf);
        fprintf(out, "    xs.len--;\n");
        fprintf(out, "    r.tag = %s_PopResult_Some; r.as.Some.list = xs; r.as.Some.value = xs.ptr[xs.len]; return r;\n}\n", mbuf);
        fprintf(out, "static inline %s_PopResult %s_take(%s xs, size_t idx) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_PopResult r;\n", mbuf);
        fprintf(out, "    if (idx >= xs.len) { r.tag = %s_PopResult_Empty; r.as.Empty.list = xs; return r; }\n", mbuf);
        fprintf(out, "    %s%s%s%s%s v = xs.ptr[idx];\n", cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    xs.len--;\n    xs.ptr[idx] = xs.ptr[xs.len];\n");
        fprintf(out, "    r.tag = %s_PopResult_Some; r.as.Some.list = xs; r.as.Some.value = v; return r;\n}\n", mbuf);
        fprintf(out, "static inline void %s_release_with(CeAllocator a, %s xs, void (*drop_fn)(%s%s%s%s%s)) {\n",
                mbuf, mbuf, cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    for (size_t i = 0; i < xs.len; i++) drop_fn(xs.ptr[i]);\n");
        fprintf(out, "    if (a.ce_i_free && xs.ptr) a.ce_i_free(a.ce_i_ctx, xs.ptr, xs.cap * sizeof(%s%s%s%s%s));\n}\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "static inline %s_ReleaseResult %s_release(CeAllocator a, %s xs) {\n", mbuf, mbuf, mbuf);
        fprintf(out, "    %s_ReleaseResult r;\n", mbuf);
        fprintf(out, "    if (xs.len != 0) { r.tag = %s_ReleaseResult_NotEmpty; r.as.NotEmpty.list = xs; return r; }\n", mbuf);
        fprintf(out, "    if (a.ce_i_free && xs.ptr) a.ce_i_free(a.ce_i_ctx, xs.ptr, xs.cap * sizeof(%s%s%s%s%s));\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "    r.tag = %s_ReleaseResult_Ok; return r;\n}\n", mbuf);
    } else {
        fprintf(out, "static inline bool %s_try_compact_ptr(CeAllocator a, %s *xs) {\n", mbuf, mbuf);
        fprintf(out, "    return ce_list_compact_raw(a, (void **)&xs->ptr, &xs->cap, sizeof(%s%s%s%s%s), xs->len);\n}\n",
                cqual, vqual, squal, tr->base_name, stars);
        fprintf(out, "static inline void %s_release(CeAllocator a, %s xs) {\n", mbuf, mbuf);
        fprintf(out, "    if (a.ce_i_free && xs.ptr) a.ce_i_free(a.ce_i_ctx, xs.ptr, xs.cap * sizeof(%s%s%s%s%s));\n}\n",
                cqual, vqual, squal, tr->base_name, stars);
    }
    fputs("#endif\n", out);
}

static void emit_slices_for_type_name(const Program *prog, const SliceSet *ss, const char *type_name, FILE *out) {
    if (!type_name || ss->count == 0) return;
    bool emitted = false;
    for (size_t i = 0; i < ss->count; i++) {
        const TypeRef *tr = ss->items[i];
        if (tr->base_name && strcmp(tr->base_name, type_name) == 0) {
            emit_one_slice_def(tr, out);
            emitted = true;
        }
    }
    for (size_t i = 0; i < ss->list_count; i++) {
        const TypeRef *tr = ss->lists[i];
        if (tr->base_name && strcmp(tr->base_name, type_name) == 0) {
            emit_one_list_def(prog, tr, out);
            emitted = true;
        }
    }
    if (emitted) fputc('\n', out);
}

static void emit_slice_preamble(const Program *prog, SliceSet *ss, FILE *out, bool include_checks, bool defer_local_types) {
    collect_slices_prog(ss, prog);
    if (ss->count == 0) return;

    fputs("#include <stddef.h>\n", out);
    if (include_checks) {
        fputs("#include <stdio.h>\n"
              "#include <stdlib.h>\n"
              "#ifndef CE_NO_BOUNDS_CHECK\n"
              "static inline void ce_bounds_check(size_t idx, size_t len) {\n"
              "    if (idx >= len) {\n"
              "        fprintf(stderr, \"ce: slice index out of bounds (index=%zu, len=%zu)\\n\", idx, len);\n"
              "        abort();\n"
              "    }\n"
              "}\n"
              "static inline void ce_slice_check(size_t start, size_t end, size_t len) {\n"
              "    if (start > end || end > len) {\n"
              "        fprintf(stderr, \"ce: sub-slice out of bounds (%zu..%zu, len=%zu)\\n\", start, end, len);\n"
              "        abort();\n"
              "    }\n"
              "}\n"
              "#define CE_BOUNDS_CHECK(i, n) ce_bounds_check((i), (n))\n"
              "#define CE_SLICE_CHECK(s, e, n) ce_slice_check((s), (e), (n))\n"
              "#else\n"
              "#define CE_BOUNDS_CHECK(i, n) ((void)0)\n"
              "#define CE_SLICE_CHECK(s, e, n) ((void)0)\n"
              "#endif\n\n",
              out);
    }

    for (size_t i = 0; i < ss->count; i++) {
        const TypeRef *tr = ss->items[i];
        if (defer_local_types && tr->elem_ptr_depth == 0 && is_local_type_decl(prog, tr->base_name)) continue;
        if (defer_local_types && tr->elem_ptr_depth > 0 && is_local_type_decl(prog, tr->base_name)) {
            fprintf(out, "typedef struct %s %s;\n", tr->base_name, tr->base_name);
        }
        emit_one_slice_def(tr, out);
    }
    if (ss->uses_allocator || ss->list_count > 0) {
        fputs("#ifndef CE_ALLOCATOR_DEFINED\n#define CE_ALLOCATOR_DEFINED\n"
              "#include <stdbool.h>\n"
              "#include <string.h>\n"
              "typedef struct CeAllocator {\n"
              "    void *ce_i_ctx;\n"
              "    void *(*ce_i_grow)(void *ctx, void *ptr, size_t old_bytes, size_t new_bytes);\n"
              "    void (*ce_i_free)(void *ctx, void *ptr, size_t bytes);\n"
              "} CeAllocator;\n"
              "static inline bool ce_list_grow_raw(CeAllocator a, void **ptr, size_t *cap, size_t elem_size, size_t min_cap) {\n"
              "    size_t new_cap = (*cap == 0) ? 8 : (*cap * 2);\n"
              "    if (new_cap < min_cap) new_cap = min_cap;\n"
              "    void *np = a.ce_i_grow(a.ce_i_ctx, *ptr, (*cap) * elem_size, new_cap * elem_size);\n"
              "    if (!np) return false;\n"
              "    *ptr = np;\n"
              "    *cap = new_cap;\n"
              "    return true;\n"
              "}\n"
              "static inline bool ce_list_compact_raw(CeAllocator a, void **ptr, size_t *cap, size_t elem_size, size_t len) {\n"
              "    if (len >= *cap) return true;\n"
              "    if (len == 0) {\n"
              "        if (a.ce_i_free && *ptr) a.ce_i_free(a.ce_i_ctx, *ptr, (*cap) * elem_size);\n"
              "        *ptr = NULL;\n"
              "        *cap = 0;\n"
              "        return true;\n"
              "    }\n"
              "    if (!a.ce_i_grow) return false;\n"
              "    void *np = a.ce_i_grow(a.ce_i_ctx, *ptr, (*cap) * elem_size, len * elem_size);\n"
              "    if (!np) return false;\n"
              "    *ptr = np;\n"
              "    *cap = len;\n"
              "    return true;\n"
              "}\n"
              "#endif\n",
              out);
    }
    for (size_t i = 0; i < ss->list_count; i++) {
        const TypeRef *tr = ss->lists[i];
        if (defer_local_types && tr->elem_ptr_depth == 0 && is_local_type_decl(prog, tr->base_name)) continue;
        if (defer_local_types && tr->elem_ptr_depth > 0 && is_local_type_decl(prog, tr->base_name)) {
            fprintf(out, "typedef struct %s %s;\n", tr->base_name, tr->base_name);
        }
        emit_one_list_def(prog, tr, out);
    }
    fputc('\n', out);
}

int ce_codegen(const Program *prog, FILE *out, const char *self_header) {
    Codegen cg = {0};
    cg.out = out;
    cg.prog = prog;
    cg.filename = prog->filename;

    fprintf(out, "/* Generated by ce (C Extended: Higher RAII + Typestate) from %s */\n", prog->filename);
    fprintf(out, "#if defined(__GNUC__) || defined(__clang__)\n"
                 "#define CE_UNREACHABLE() __builtin_unreachable()\n"
                 "#elif defined(_MSC_VER)\n"
                 "#define CE_UNREACHABLE() __assume(0)\n"
                 "#else\n"
                 "#define CE_UNREACHABLE() ((void)0)\n"
                 "#endif\n\n");

    if (self_header) {
        /* Include this module's own generated header first: type definitions
         * (struct/choice/typedef/enum) live there, and the header is
         * #pragma once — so an import cycle that pulls this module's header
         * back in (via a back-importing module) cannot re-define its types.
         * The .c then emits only function bodies and globals. */
        fprintf(out, "#include \"%s\"\n\n", self_header);
    }

    /* Emit #include / import preproc lines first so types like uint8_t exist before slice typedefs.
     * With a sibling header these already arrived via the include above (the header
     * forwards every non-imported preproc line); re-emitting them is harmless but
     * redundant, so skip when the header covers it. */
    if (!self_header) {
        for (size_t i = 0; i < prog->count; i++) {
            if (!prog->decls[i]->is_imported &&
                (prog->decls[i]->kind == DECL_PREPROC || prog->decls[i]->kind == DECL_IMPORT)) {
                emit_decl(&cg, prog->decls[i]);
            }
        }
    }
    SliceSet ss = {0};
    emit_slice_preamble(prog, &ss, out, true, !self_header);

    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->kind == DECL_PREPROC || d->kind == DECL_IMPORT) continue;
        /* With a sibling header, type definitions come from it (included
         * above); re-emitting them here would duplicate under a cycle. */
        if (self_header &&
            (d->kind == DECL_STRUCT || d->kind == DECL_CHOICE ||
             d->kind == DECL_TYPEDEF || d->kind == DECL_ENUM)) continue;
        emit_decl(&cg, d);
        if (!self_header && !d->is_imported) {
            if (d->kind == DECL_STRUCT) emit_slices_for_type_name(prog, &ss, d->u.struct_d.name, out);
            else if (d->kind == DECL_CHOICE) emit_slices_for_type_name(prog, &ss, d->u.choice_d.name, out);
            else if (d->kind == DECL_ENUM) emit_slices_for_type_name(prog, &ss, d->u.enum_d.name, out);
            else if (d->kind == DECL_TYPEDEF && !has_local_struct_or_choice(prog, d->u.typedef_d.alias))
                emit_slices_for_type_name(prog, &ss, d->u.typedef_d.alias, out);
        }
    }
    free(ss.items);
    free(ss.lists);
    return 0;
}

int ce_codegen_header(const Program *prog, FILE *out) {
    Codegen cg = {0};
    cg.out = out;
    cg.prog = prog;
    cg.filename = prog->filename;

    fprintf(out, "/* Generated header by ce from %s */\n", prog->filename);
    fprintf(out, "#pragma once\n\n");

    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        if (d->kind == DECL_PREPROC) {
            /* Forward every non-imported preproc line (includes, defines,
             * pragma blocks, ...) so the header is self-sufficient for the
             * type definitions below. #pragma once keeps it from leaking
             * into other translation units. */
            fprintf(out, "%s\n", d->u.preproc);
        } else if (d->kind == DECL_IMPORT) {
            emit_import_include(&cg, d->u.import_path);
        }
    }
    SliceSet ss = {0};
    emit_slice_preamble(prog, &ss, out, false, true);

    for (size_t i = 0; i < prog->count; i++) {
        const Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        switch (d->kind) {
            case DECL_STRUCT:
                emit_decl(&cg, d);
                emit_slices_for_type_name(prog, &ss, d->u.struct_d.name, out);
                break;
            case DECL_CHOICE:
                emit_decl(&cg, d);
                emit_slices_for_type_name(prog, &ss, d->u.choice_d.name, out);
                break;
            case DECL_TYPEDEF:
                emit_decl(&cg, d);
                if (!has_local_struct_or_choice(prog, d->u.typedef_d.alias))
                    emit_slices_for_type_name(prog, &ss, d->u.typedef_d.alias, out);
                break;
            case DECL_ENUM:
                emit_decl(&cg, d);
                emit_slices_for_type_name(prog, &ss, d->u.enum_d.name, out);
                break;
            case DECL_FUNC:
                if (d->u.func_d.is_static || d->u.func_d.is_extern) break;
                if (strcmp(d->u.func_d.name, "main") == 0) break;
                if (d->u.func_d.prefix_attrs) fprintf(out, "%s ", d->u.func_d.prefix_attrs);
                if (d->u.func_d.is_inline) fputs("inline ", out);
                emit_type(&cg, d->u.func_d.ret_type);
                if (d->u.func_d.ret_type->pointer_depth == 0) fputc(' ', out);
                if (d->u.func_d.call_conv) fprintf(out, "%s ", d->u.func_d.call_conv);
                fprintf(out, "%s(", d->u.func_d.name);
                if (d->u.func_d.param_count == 0 && !d->u.func_d.is_variadic) {
                    fputs("void", out);
                } else {
                    for (size_t p = 0; p < d->u.func_d.param_count; p++) {
                        if (p > 0) fputs(", ", out);
                        emit_type_and_name(&cg, d->u.func_d.params[p].type, d->u.func_d.params[p].name);
                        if (d->u.func_d.params[p].attrs) fprintf(out, " %s", d->u.func_d.params[p].attrs);
                    }
                    if (d->u.func_d.is_variadic) {
                        if (d->u.func_d.param_count > 0) fputs(", ", out);
                        fputs("...", out);
                    }
                }
                fputc(')', out);
                if (d->u.func_d.suffix_attrs) fprintf(out, " %s", d->u.func_d.suffix_attrs);
                fputs(";\n", out);
                break;
            default:
                break;
        }
    }
    return 0;
}
