#include "ce.h"
#include <stdarg.h>

/* =========================================================================
 * Symbol Tables
 * ========================================================================= */
typedef enum {
    TSYM_EXTERN,
    TSYM_STRUCT,
    TSYM_CHOICE,
    TSYM_TYPEDEF,
    TSYM_ENUM
} TypeSymKind;

typedef struct {
    char *name;
    TypeSymKind kind;
    bool is_linear;
    bool is_explicit_linear; /* true for 'linear struct', false for contagiously-linear struct */
    char **states;
    size_t state_count;
    Decl *decl; /* AST node */
    bool is_used;
} TypeSym;

typedef struct {
    char *name;
    Decl *decl; /* DECL_FUNC */
    bool is_used;
} FuncSym;

/* =========================================================================
 * Per-Function Linear Dataflow State
 * ========================================================================= */
typedef enum {
    VSTATE_UNINIT = 0,
    VSTATE_LIVE,
    VSTATE_CONSUMED
} VarStatus;

#define STATE_VAR_BASE_BIT 38
#define STATE_VAR_MASK (~((1ULL << STATE_VAR_BASE_BIT) - 1ULL))

typedef struct {
    uint64_t bound[26];
    bool has_any;
} StateSubst;

typedef struct {
    char *name;
    TypeRef *type;
    TypeSym *tsym;
    bool is_linear;
    bool is_borrowed;
    uint64_t declared_mask; /* allowed typestate bitmask (0 if non-typestate) */
    StateSubst subst;       /* bound state vars for polymorphic choice values */
    int scope_depth;
    int decl_line;
    uint64_t last_borrow_use_seq;
    int last_borrow_use_line;
} VarSlot;

typedef enum {
    BOUND_UNKNOWN = 0,
    BOUND_CONST,
    BOUND_SYM,
    BOUND_END
} BoundKind;

typedef struct {
    BoundKind kind;
    int64_t val;    /* BOUND_CONST: constant index; BOUND_SYM: constant offset */
    int var_slot;   /* BOUND_SYM: VarSlot index */
} SliceBound;

typedef struct {
    int root_id;    /* 0 = unknown, >0 = local slot (idx + 1), <0 = global (-(gidx + 1)) */
    SliceBound lo;
    SliceBound hi;
} SliceProv;

typedef struct {
    int field_idx;
    int owner_slot;
    uint64_t owner_version;
} FieldBorrowEntry;

typedef struct {
    FieldBorrowEntry entries[32];
    int count;
} FieldBorrowList;

typedef struct {
    VarStatus status;
    uint64_t state_mask;      /* current typestate bitmask when LIVE */
    uint64_t field_live_mask; /* bitmask of currently live linear fields for structs */
    uint64_t version;         /* incremented whenever linear slot is (re)bound */
    int borrow_owner_slot;    /* >= 0 for borrow(owner) alias, -1 unborrowed, -2 poisoned */
    uint64_t borrow_owner_version; /* owner SlotState.version when borrow was bound */
    int field_borrow_id;      /* 0 when none, else 1-based index into Checker.field_borrows */
    int clone_pending_line;   /* > 0 if clone() took a field from this linear var and requires forget() */
    int consumed_line;
    SliceProv slice_prov;
} SlotState;

typedef struct {
    SlotState *slots;
    size_t count;
    uint64_t defer_active_mask; /* bit i = 1 if defer i is currently active */
    bool terminated;
} FlowState;

typedef struct {
    FlowState *break_states;
    size_t break_count;
    size_t break_cap;

    FlowState *cont_states;
    size_t cont_count;
    size_t cont_cap;

    int loop_scope_depth;
    bool is_switch; /* true for switch (handles break only, not continue) */
    bool is_state_switch;
    int state_scrutinee_slot;
    int state_bind_slot;
    uint64_t state_case_mask;
    int state_member_obj_slot;
    int state_member_field_idx;
    const TypeSym *state_tsym;
    Expr *state_scrutinee_expr;
} ControlCtx;

typedef struct {
    char *label;
    int line;
    FlowState state;
} GotoRecord;

typedef struct {
    char *label;
    int line;
    FlowState entry_state;
} LabelRecord;

typedef struct {
    char *name; /* NULL for anonymous defer */
    Stmt *stmt;
    int scope_depth;
} DeferEntry;

typedef struct {
    char *name;
    TypeRef *type; /* NULL for enum constants */
} GlobalSym;

typedef struct {
    const char *filename;
    const char *source;
    int err_count;

    TypeSym *types;
    size_t type_count;
    size_t type_cap;

    FuncSym *funcs;
    size_t func_count;
    size_t func_cap;

    GlobalSym *globals;
    size_t global_count;
    size_t global_cap;

    /* Current function context */
    Decl *cur_func;
    VarSlot *vars;
    size_t var_count;
    size_t var_cap;
    int scope_depth;

    ControlCtx *ctx_stack;
    size_t ctx_count;
    size_t ctx_cap;

    GotoRecord *gotos;
    size_t goto_count;
    size_t goto_cap;

    LabelRecord *labels;
    size_t label_count;
    size_t label_cap;

    DeferEntry *defers;
    size_t defer_count;
    size_t defer_cap;

    /* Interned '?name' state variables (up to 26) */
    char *state_var_names[26];
    int state_var_count;

    FieldBorrowList *field_borrows;
    size_t field_borrow_count;
    size_t field_borrow_cap;

    bool called_choice_fn;
    bool track_uses;
    int cur_func_borrow_slot; /* slot index of param named in borrow(param) return, or -1 */
    uint64_t check_seq;       /* monotonic counter for borrow-alias use ordering */
} Checker;

typedef struct {
    TypeRef *type;
    TypeSym *tsym;
    bool is_linear;
    uint64_t state_mask;
    StateSubst subst;
    int var_idx;   /* >= 0 if direct reference to a local VarSlot, else -1 */
    int field_idx; /* >= 0 if direct linear field access var.field, else -1 */
    bool is_borrow_alias;
    bool borrow_from_borrow; /* true if derived from borrow param, borrow(owner) local, or borrow(param) call */
    bool is_cloned; /* true if produced by clone(), allowed only into a linear struct/choice field */
    int borrow_owner_slot;
    int field_borrow_id;
    const char *borrow_var_name;
    SliceProv slice_prov;
} ExprVal;

/* =========================================================================
 * Diagnostics & Symbol Helpers
 * ========================================================================= */
static void print_source_snippet(const char *src, int target_line) {
    if (!src || target_line <= 0) return;
    int line = 1;
    const char *p = src;
    while (*p && line < target_line) {
        if (*p == '\n') line++;
        p++;
    }
    if (line != target_line || !*p) return;
    const char *end = p;
    while (*end && *end != '\n' && *end != '\r') end++;
    size_t len = (size_t)(end - p);
    if (len == 0) return;

    fprintf(stderr, "  %4d | %.*s\n", target_line, (int)len, p);
    /* Underline from first non-whitespace char to end of line */
    size_t lead = 0;
    while (lead < len && (p[lead] == ' ' || p[lead] == '\t')) lead++;
    fprintf(stderr, "       | ");
    for (size_t i = 0; i < lead; i++) fputc(p[i] == '\t' ? '\t' : ' ', stderr);
    fputc('^', stderr);
    for (size_t i = lead + 1; i < len; i++) fputc('~', stderr);
    fputc('\n', stderr);
}

static void check_error(Checker *c, int line, const char *fmt, ...) {
    fprintf(stderr, "%s:%d: error: ", c->filename, line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    print_source_snippet(c->source, line);
    c->err_count++;
}

static TypeSym *find_type(Checker *c, const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < c->type_count; i++) {
        if (strcmp(c->types[i].name, name) == 0) {
            if (c->track_uses) c->types[i].is_used = true;
            if (c->types[i].kind == TSYM_TYPEDEF && c->types[i].decl &&
                strcmp(c->types[i].decl->u.typedef_d.target->base_name, name) != 0) {
                TypeSym *inner = find_type(c, c->types[i].decl->u.typedef_d.target->base_name);
                if (inner) return inner;
            }
            return &c->types[i];
        }
    }
    return NULL;
}

static FuncSym *find_func(Checker *c, const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < c->func_count; i++) {
        if (strcmp(c->funcs[i].name, name) == 0) {
            if (c->track_uses) c->funcs[i].is_used = true;
            return &c->funcs[i];
        }
    }
    return NULL;
}

static int find_global_idx(Checker *c, const char *name) {
    if (!name) return -1;
    for (size_t i = 0; i < c->global_count; i++) {
        if (strcmp(c->globals[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static GlobalSym *find_global(Checker *c, const char *name) {
    int idx = find_global_idx(c, name);
    return (idx >= 0) ? &c->globals[idx] : NULL;
}

static int find_state_bit(const TypeSym *ts, const char *state_name) {
    if (!ts) return -1;
    for (size_t i = 0; i < ts->state_count; i++) {
        if (strcmp(ts->states[i], state_name) == 0) return (int)i;
    }
    return -1;
}

static uint64_t all_states_mask(const TypeSym *ts) {
    if (!ts || ts->state_count == 0) return 0;
    if (ts->state_count >= 64) return ~0ULL;
    return (1ULL << ts->state_count) - 1ULL;
}

static bool is_state_var_name(const char *s) {
    return s && s[0] == '?' && s[1] != '\0';
}

static int intern_state_var(Checker *c, const char *s, int line) {
    for (int i = 0; i < c->state_var_count; i++) {
        if (strcmp(c->state_var_names[i], s) == 0) return i;
    }
    if (c->state_var_count >= 26) {
        check_error(c, line, "too many distinct state variables (max 26)");
        return 0;
    }
    int id = c->state_var_count++;
    c->state_var_names[id] = ce_strdup(s);
    return id;
}

static uint64_t subst_state_mask(uint64_t mask, const StateSubst *subst) {
    if (!subst || !subst->has_any || (mask & STATE_VAR_MASK) == 0) return mask;
    uint64_t out = mask & ~STATE_VAR_MASK;
    for (int v = 0; v < 26; v++) {
        uint64_t bit = 1ULL << (STATE_VAR_BASE_BIT + v);
        if (mask & bit) {
            out |= subst->bound[v] ? subst->bound[v] : bit;
        }
    }
    return out;
}

static uint64_t resolve_state_mask(Checker *c, const TypeRef *tr, const TypeSym *ts, int line) {
    if (!ts || ts->state_count == 0) {
        if (tr && tr->has_state_args) {
            check_error(c, line, "type '%s' does not declare typestates", tr->base_name);
        }
        return 0;
    }
    if (!tr || !tr->has_state_args) {
        return all_states_mask(ts);
    }
    if (tr->state_wildcard) {
        return all_states_mask(ts);
    }
    uint64_t mask = 0;
    for (size_t i = 0; i < tr->state_count; i++) {
        if (is_state_var_name(tr->state_names[i])) {
            int vid = intern_state_var(c, tr->state_names[i], line);
            mask |= (1ULL << (STATE_VAR_BASE_BIT + vid));
        } else {
            int bit = find_state_bit(ts, tr->state_names[i]);
            if (bit >= 0) {
                mask |= (1ULL << bit);
            } else {
                check_error(c, line, "unknown state '%s' for type '%s'", tr->state_names[i], ts->name);
            }
        }
    }
    return mask;
}

static void format_state_mask(const Checker *c, const TypeSym *ts, uint64_t mask, char *buf, size_t bufsz) {
    buf[0] = '\0';
    if (!ts || ts->state_count == 0) {
        snprintf(buf, bufsz, "<none>");
        return;
    }
    bool first = true;
    for (size_t i = 0; i < ts->state_count; i++) {
        if (mask & (1ULL << i)) {
            if (!first) strncat(buf, " | ", bufsz - strlen(buf) - 1);
            strncat(buf, ts->states[i], bufsz - strlen(buf) - 1);
            first = false;
        }
    }
    for (int v = 0; v < c->state_var_count; v++) {
        if (mask & (1ULL << (STATE_VAR_BASE_BIT + v))) {
            if (!first) strncat(buf, " | ", bufsz - strlen(buf) - 1);
            strncat(buf, c->state_var_names[v], bufsz - strlen(buf) - 1);
            first = false;
        }
    }
    if (first) snprintf(buf, bufsz, "<empty>");
}

static bool is_type_linear(Checker *c, const TypeRef *tr, bool explicit_linear_return) {
    if (explicit_linear_return) return true;
    if (!tr || tr->is_slice) return false;
    if (tr->is_list) return tr->is_linear_list && tr->pointer_depth == 0;
    TypeSym *ts = find_type(c, tr->base_name);
    if (!ts || !ts->is_linear) return false;
    /* Extern linear types (like FILE*) are linear even as pointers;
     * structs/choices are linear by value (pointer_depth == 0). */
    if (ts->kind == TSYM_EXTERN) return true;
    return tr->pointer_depth == 0;
}

static bool is_slice_of_linear(Checker *c, const TypeRef *tr) {
    if (!tr || !tr->is_slice || tr->elem_ptr_depth > 0) return false;
    TypeSym *ts = find_type(c, tr->base_name);
    return ts && ts->is_linear && tr->pointer_depth == 0;
}

static bool is_list_of_linear(Checker *c, const TypeRef *tr) {
    if (!tr || !tr->is_list || tr->elem_ptr_depth > 0) return false;
    TypeSym *ts = find_type(c, tr->base_name);
    return ts && ts->is_linear && tr->pointer_depth == 0;
}

static uint64_t struct_linear_fields_mask(Checker *c, const TypeSym *ts) {
    if (!ts || ts->kind != TSYM_STRUCT || !ts->decl) return 0;
    uint64_t mask = 0;
    size_t n = ts->decl->u.struct_d.field_count;
    if (n > 64) n = 64;
    for (size_t i = 0; i < n; i++) {
        if (is_type_linear(c, ts->decl->u.struct_d.fields[i].type, false)) {
            mask |= (1ULL << i);
        }
    }
    return mask;
}

static bool is_encapsulated_external(const TypeSym *ts) {
    return ts && ts->kind == TSYM_STRUCT && ts->is_explicit_linear &&
           ts->decl && ts->decl->is_imported;
}

static int struct_find_field(const TypeSym *ts, const char *fname) {
    if (!ts || ts->kind != TSYM_STRUCT || !ts->decl || !fname) return -1;
    for (size_t i = 0; i < ts->decl->u.struct_d.field_count; i++) {
        if (strcmp(ts->decl->u.struct_d.fields[i].name, fname) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* =========================================================================
 * FlowState Helpers
 * ========================================================================= */
static FlowState flow_clone(const FlowState *fs) {
    FlowState out = {0};
    out.count = fs->count;
    out.defer_active_mask = fs->defer_active_mask;
    out.terminated = fs->terminated;
    if (fs->count > 0) {
        out.slots = (SlotState *)malloc(fs->count * sizeof(SlotState));
        memcpy(out.slots, fs->slots, fs->count * sizeof(SlotState));
    }
    return out;
}

static void flow_free(FlowState *fs) {
    free(fs->slots);
    fs->slots = NULL;
    fs->count = 0;
}

static SliceProv slice_prov_none(void) {
    SliceProv p = {0};
    return p;
}

static SliceProv slice_prov_full(int root_id) {
    SliceProv p = {0};
    p.root_id = root_id;
    p.lo.kind = BOUND_CONST;
    p.lo.val = 0;
    p.hi.kind = BOUND_END;
    return p;
}

static bool slice_bound_eq(SliceBound a, SliceBound b) {
    if (a.kind != b.kind) return false;
    if (a.kind == BOUND_CONST) return a.val == b.val;
    if (a.kind == BOUND_SYM) return a.var_slot == b.var_slot && a.val == b.val;
    return true;
}

static bool slice_bound_le(SliceBound a, SliceBound b) {
    if (a.kind == BOUND_CONST && b.kind == BOUND_CONST) return a.val <= b.val;
    if (a.kind == BOUND_SYM && b.kind == BOUND_SYM && a.var_slot == b.var_slot) return a.val <= b.val;
    return false;
}

static bool slice_ranges_disjoint(SliceProv a, SliceProv b) {
    return slice_bound_le(a.hi, b.lo) || slice_bound_le(b.hi, a.lo);
}

static void invalidate_slice_sym_var(FlowState *fs, int var_slot) {
    if (var_slot < 0) return;
    for (size_t i = 0; i < fs->count; i++) {
        if (fs->slots[i].slice_prov.lo.kind == BOUND_SYM &&
            fs->slots[i].slice_prov.lo.var_slot == var_slot) {
            fs->slots[i].slice_prov.lo.kind = BOUND_UNKNOWN;
            fs->slots[i].slice_prov.lo.val = 0;
            fs->slots[i].slice_prov.lo.var_slot = 0;
        }
        if (fs->slots[i].slice_prov.hi.kind == BOUND_SYM &&
            fs->slots[i].slice_prov.hi.var_slot == var_slot) {
            fs->slots[i].slice_prov.hi.kind = BOUND_UNKNOWN;
            fs->slots[i].slice_prov.hi.val = 0;
            fs->slots[i].slice_prov.hi.var_slot = 0;
        }
    }
}

static void flow_grow(FlowState *fs, size_t new_count) {
    if (new_count <= fs->count) return;
    fs->slots = (SlotState *)realloc(fs->slots, new_count * sizeof(SlotState));
    for (size_t i = fs->count; i < new_count; i++) {
        fs->slots[i].status = VSTATE_UNINIT;
        fs->slots[i].state_mask = 0;
        fs->slots[i].field_live_mask = 0;
        fs->slots[i].version = 0;
        fs->slots[i].borrow_owner_slot = -1;
        fs->slots[i].borrow_owner_version = 0;
        fs->slots[i].field_borrow_id = 0;
        fs->slots[i].clone_pending_line = 0;
        fs->slots[i].consumed_line = 0;
        fs->slots[i].slice_prov = slice_prov_none();
    }
    fs->count = new_count;
}

static int add_var_slot(Checker *c, FlowState *fs, const char *name, TypeRef *type,
                        bool is_linear, bool is_borrowed, uint64_t decl_mask,
                        VarStatus init_status, uint64_t init_mask, int line) {
    VarSlot vs = {0};
    vs.name = ce_strdup(name);
    vs.type = type;
    vs.tsym = type ? find_type(c, type->base_name) : NULL;
    vs.is_linear = is_linear;
    vs.is_borrowed = is_borrowed;
    vs.declared_mask = decl_mask;
    vs.scope_depth = c->scope_depth;
    vs.decl_line = line;
    int idx = (int)c->var_count;
    DA_PUSH(c->vars, c->var_count, c->var_cap, vs);
    flow_grow(fs, c->var_count);
    fs->slots[idx].status = init_status;
    fs->slots[idx].state_mask = init_mask;
    fs->slots[idx].field_live_mask = (init_status == VSTATE_LIVE) ? struct_linear_fields_mask(c, vs.tsym) : 0;
    fs->slots[idx].version = (is_linear && init_status == VSTATE_LIVE) ? 1 : 0;
    fs->slots[idx].borrow_owner_slot = -1;
    fs->slots[idx].borrow_owner_version = 0;
    fs->slots[idx].field_borrow_id = 0;
    fs->slots[idx].clone_pending_line = 0;
    fs->slots[idx].consumed_line = 0;
    fs->slots[idx].slice_prov = (type && type->is_slice) ? slice_prov_full(idx + 1) : slice_prov_none();
    return idx;
}

static int find_var_slot(Checker *c, const char *name) {
    for (int i = (int)c->var_count - 1; i >= 0; i--) {
        if (c->vars[i].scope_depth >= 0 && strcmp(c->vars[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void check_scope_leaks(Checker *c, const FlowState *fs, int min_depth, int line, const char *reason) {
    for (size_t i = 0; i < c->var_count && i < fs->count; i++) {
        VarSlot *v = &c->vars[i];
        if (v->scope_depth < min_depth) continue;
        if (!v->is_linear || v->is_borrowed) continue;
        if (fs->slots[i].status == VSTATE_LIVE) {
            if (fs->slots[i].clone_pending_line > 0) {
                check_error(c, line,
                            "linear variable '%s' must be sacrificed with forget() after clone() at line %d (leaked at %s)",
                            v->name, fs->slots[i].clone_pending_line, reason);
                continue;
            }
            uint64_t full = struct_linear_fields_mask(c, v->tsym);
            if (full != 0 && fs->slots[i].field_live_mask != full) {
                /* Report each still-live linear field of partially-consumed struct */
                for (size_t f = 0; f < v->tsym->decl->u.struct_d.field_count && f < 64; f++) {
                    if (fs->slots[i].field_live_mask & (1ULL << f)) {
                        check_error(c, line, "linear field '%s.%s' leaked at %s",
                                    v->name, v->tsym->decl->u.struct_d.fields[f].name, reason);
                    }
                }
            } else if (v->tsym && v->tsym->state_count > 0) {
                char sbuf[128];
                format_state_mask(c, v->tsym, fs->slots[i].state_mask, sbuf, sizeof(sbuf));
                check_error(c, line, "linear variable '%s' (state %s<%s>) leaked at %s",
                            v->name, v->tsym->name, sbuf, reason);
            } else {
                check_error(c, line, "linear variable '%s' leaked at %s", v->name, reason);
            }
        }
    }
}

static void check_stmt(Checker *c, Stmt *s, FlowState *fs);

static void run_defers_down_to(Checker *c, FlowState *fs, int min_depth) {
    size_t saved_count = c->defer_count;
    for (int i = (int)saved_count - 1; i >= 0; i--) {
        if (c->defers[i].scope_depth < min_depth) break;
        if (i < 64) {
            if ((fs->defer_active_mask & (1ULL << i)) == 0) continue;
            fs->defer_active_mask &= ~(1ULL << i);
        }
        check_stmt(c, c->defers[i].stmt, fs);
    }
}

static void pop_scope(Checker *c, FlowState *fs, int line, const char *reason) {
    if (!fs->terminated) {
        run_defers_down_to(c, fs, c->scope_depth);
        check_scope_leaks(c, fs, c->scope_depth, line, reason);
    }
    while (c->defer_count > 0 && c->defers[c->defer_count - 1].scope_depth == c->scope_depth) {
        c->defer_count--;
        if (c->defer_count < 64) {
            fs->defer_active_mask &= ~(1ULL << c->defer_count);
        }
    }
    for (size_t i = 0; i < c->var_count; i++) {
        if (c->vars[i].scope_depth == c->scope_depth) {
            c->vars[i].scope_depth = -1; /* out of scope */
        }
    }
    c->scope_depth--;
}

static bool is_union_state_mask(uint64_t mask) {
    uint64_t concrete = mask & ~STATE_VAR_MASK;
    return concrete != 0 && (concrete & (concrete - 1)) != 0;
}

static int state_mask_first_bit(uint64_t mask) {
    uint64_t concrete = mask & ~STATE_VAR_MASK;
    for (int i = 0; i < CE_MAX_STATES; i++) {
        if (concrete & (1ULL << i)) return i;
    }
    return -1;
}

static bool typeref_is_explicit_union(const TypeRef *tr) {
    return tr && tr->has_state_args && !tr->state_wildcard && tr->state_count > 1;
}

static void maybe_annotate_state_wrap(Expr *e, const TypeSym *ts, const TypeRef *expected_tr,
                                      uint64_t expected_mask, uint64_t val_mask, const TypeRef *val_tr) {
    (void)expected_mask;
    if (!e || !ts || ts->state_count == 0) return;
    bool exp_union = typeref_is_explicit_union(expected_tr);
    bool val_union = typeref_is_explicit_union(val_tr) || is_union_state_mask(val_mask);
    if (exp_union && !val_union) {
        uint64_t concrete_val = val_mask & ~STATE_VAR_MASK;
        if (concrete_val == 0) return;
        int bit = state_mask_first_bit(concrete_val);
        if (bit >= 0) {
            e->wrap_state_type = ts->name;
            e->wrap_state_tag = bit;
        }
    } else if (!exp_union && typeref_is_explicit_union(val_tr)) {
        e->unwrap_state_val = true;
    }
}

static void widen_union_slots_for_loop(const Checker *c, FlowState *fs, size_t n) {
    if (fs->count < n) n = fs->count;
    for (size_t i = 0; i < n; i++) {
        const VarSlot *v = &c->vars[i];
        if (v->scope_depth < 0 || !v->is_linear || v->is_borrowed) continue;
        if (fs->slots[i].status == VSTATE_LIVE && is_union_state_mask(v->declared_mask)) {
            fs->slots[i].state_mask = v->declared_mask;
        }
    }
}

static bool slot_same_borrow_owners(const Checker *c, const SlotState *a, const SlotState *b);

static void verify_states_match(Checker *c, FlowState *a, const FlowState *b,
                                size_t limit_vars, int line, const char *context) {
    size_t n = limit_vars;
    if (a->count < n) n = a->count;
    if (b->count < n) n = b->count;

    /* Pass 1: check non-linear borrow states before owner versions are updated */
    for (size_t i = 0; i < n; i++) {
        VarSlot *v = &c->vars[i];
        if (v->scope_depth < 0 || v->is_linear) continue;
        SlotState sa = a->slots[i];
        SlotState sb = b->slots[i];
        int oa = sa.borrow_owner_slot;
        int ob = sb.borrow_owner_slot;
        if (oa != ob) {
            check_error(c, line, "inconsistent borrow owner for '%s' at %s", v->name, context);
        } else if (oa >= 0 && sa.borrow_owner_version != sb.borrow_owner_version &&
                   (size_t)oa < a->count && (size_t)oa < b->count) {
            uint64_t va = a->slots[oa].version;
            uint64_t vb = b->slots[oa].version;
            if (sa.borrow_owner_version == va && sb.borrow_owner_version == vb) {
                a->slots[i].borrow_owner_version = (va > vb) ? va : vb;
            } else {
                check_error(c, line, "inconsistent borrow version for '%s' at %s", v->name, context);
            }
        }
        if (sa.slice_prov.root_id != sb.slice_prov.root_id) {
            a->slots[i].slice_prov = slice_prov_none();
        } else if (sa.slice_prov.root_id != 0) {
            if (!slice_bound_eq(sa.slice_prov.lo, sb.slice_prov.lo)) {
                a->slots[i].slice_prov.lo.kind = BOUND_UNKNOWN;
                a->slots[i].slice_prov.lo.val = 0;
                a->slots[i].slice_prov.lo.var_slot = 0;
            }
            if (!slice_bound_eq(sa.slice_prov.hi, sb.slice_prov.hi)) {
                a->slots[i].slice_prov.hi.kind = BOUND_UNKNOWN;
                a->slots[i].slice_prov.hi.val = 0;
                a->slots[i].slice_prov.hi.var_slot = 0;
            }
        }
    }

    /* Pass 2: check linear states and propagate max owner version */
    for (size_t i = 0; i < n; i++) {
        VarSlot *v = &c->vars[i];
        if (v->scope_depth < 0 || v->is_borrowed) continue;
        if (!v->is_linear) {
            if (is_union_state_mask(v->declared_mask) &&
                a->slots[i].state_mask != b->slots[i].state_mask &&
                (a->slots[i].state_mask & ~v->declared_mask) == 0 &&
                (b->slots[i].state_mask & ~v->declared_mask) == 0) {
                a->slots[i].state_mask = a->slots[i].state_mask | b->slots[i].state_mask;
            }
            continue;
        }
        SlotState sa = a->slots[i];
        SlotState sb = b->slots[i];
        if (sa.status != sb.status) {
            check_error(c, line,
                        "inconsistent linear state for '%s' at %s (live on one path, consumed/uninit on another)",
                        v->name, context);
        } else if (sa.status == VSTATE_LIVE && sa.field_live_mask != sb.field_live_mask) {
            check_error(c, line,
                        "inconsistent linear field state for '%s' at %s (field consumed on one path but not another)",
                        v->name, context);
        } else if (sa.status == VSTATE_LIVE && sa.state_mask != sb.state_mask) {
            if (is_union_state_mask(v->declared_mask) &&
                (sa.state_mask & ~v->declared_mask) == 0 &&
                (sb.state_mask & ~v->declared_mask) == 0) {
                a->slots[i].state_mask = sa.state_mask | sb.state_mask;
            } else {
                char ba[128], bb[128];
                format_state_mask(c, v->tsym, sa.state_mask, ba, sizeof(ba));
                format_state_mask(c, v->tsym, sb.state_mask, bb, sizeof(bb));
                check_error(c, line,
                            "inconsistent typestate for '%s' at %s (%s<%s> vs %s<%s>)",
                            v->name, context, v->tsym->name, ba, v->tsym->name, bb);
            }
        }
        if (sa.status == VSTATE_LIVE && sb.status == VSTATE_LIVE &&
            !slot_same_borrow_owners(c, &sa, &sb)) {
            check_error(c, line, "inconsistent borrow owner for '%s' at %s", v->name, context);
        }
        if (sb.version > a->slots[i].version) {
            a->slots[i].version = sb.version;
        }
        if (sa.status == VSTATE_LIVE && sb.status == VSTATE_LIVE &&
            a->slots[i].clone_pending_line == 0 && sb.clone_pending_line > 0) {
            a->slots[i].clone_pending_line = sb.clone_pending_line;
        }
    }
    if (a->defer_active_mask != b->defer_active_mask) {
        check_error(c, line, "inconsistent defer cancel state at %s (cancelled on one path, active on another)",
                    context);
    }
}

static void check_loop_rebind_borrows(Checker *c, const FlowState *entry, const FlowState *back,
                                      size_t outer_vars, uint64_t loop_seq) {
    size_t n = outer_vars;
    if (entry->count < n) n = entry->count;
    if (back->count < n) n = back->count;
    for (size_t i = 0; i < n; i++) {
        VarSlot *v = &c->vars[i];
        if (v->scope_depth < 0) continue;
        if (v->is_linear) {
            if (!v->is_borrowed && entry->slots[i].clone_pending_line == 0 &&
                back->slots[i].clone_pending_line > 0) {
                check_error(c, back->slots[i].clone_pending_line,
                            "linear variable '%s' cloned inside loop without forget() before next iteration; "
                            "to share without sacrificing the owner, use 'borrow' (e.g. borrow(%s) []T)",
                            v->name, v->name);
            }
            continue;
        }
        if (v->last_borrow_use_seq <= loop_seq) continue;
        SlotState bb = back->slots[i];
        if (bb.borrow_owner_slot >= 0 && (size_t)bb.borrow_owner_slot < back->count) {
            int oslot = bb.borrow_owner_slot;
            SlotState bo = back->slots[oslot];
            if (bo.status != VSTATE_LIVE) {
                check_error(c, v->last_borrow_use_line,
                            "use of borrowed variable '%s' after owner '%s' was consumed",
                            v->name, c->vars[oslot].name);
            } else if (bo.version != bb.borrow_owner_version) {
                check_error(c, v->last_borrow_use_line,
                            "use of borrowed variable '%s' after owner '%s' was rebound",
                            v->name, c->vars[oslot].name);
            }
        }
        if (bb.field_borrow_id > 0 && (size_t)(bb.field_borrow_id - 1) < c->field_borrow_count) {
            const FieldBorrowList *fl = &c->field_borrows[bb.field_borrow_id - 1];
            for (int k = 0; k < fl->count; k++) {
                int oslot = fl->entries[k].owner_slot;
                if (oslot < 0 || (size_t)oslot >= back->count) continue;
                SlotState bo = back->slots[oslot];
                if (bo.status != VSTATE_LIVE) {
                    check_error(c, v->last_borrow_use_line,
                                "use of borrowed variable '%s' after owner '%s' was consumed",
                                v->name, c->vars[oslot].name);
                } else if (bo.version != fl->entries[k].owner_version) {
                    check_error(c, v->last_borrow_use_line,
                                "use of borrowed variable '%s' after owner '%s' was rebound",
                                v->name, c->vars[oslot].name);
                }
            }
        }
    }
}

/* =========================================================================
 * Expression Checking
 * ========================================================================= */
static bool is_compact_value_expr(const ExprVal *ev) {
    if (!ev || !ev->tsym) return false;
    if (ev->type && (ev->type->pointer_depth > 0 || ev->type->is_slice || ev->type->is_list || ev->type->is_array)) {
        return false;
    }
    if (ev->tsym->kind == TSYM_STRUCT && ev->tsym->decl->u.struct_d.is_compact) return true;
    if (ev->tsym->kind == TSYM_CHOICE && ev->tsym->decl->u.choice_d.is_compact) return true;
    return false;
}

static void check_compact_addr(Checker *c, const ExprVal *inner, bool is_compact_addr, int line) {
    bool is_cmp = is_compact_value_expr(inner);
    if (is_cmp && !is_compact_addr) {
        check_error(c, line,
                    "cannot take plain address '&' of compact type '%s' (use '&compact expr')",
                    inner->tsym->name);
    } else if (!is_cmp && is_compact_addr) {
        check_error(c, line, "'&compact' used on non-compact expression");
    }
}

static void expand_compact_struct_inits(const TypeSym *ts, FieldInit *inits, size_t init_count) {
    if (!ts || ts->kind != TSYM_STRUCT || !ts->decl->u.struct_d.is_compact) return;
    if (init_count == 1 && !inits[0].field_name &&
        inits[0].value && inits[0].value->kind == EXPR_INT &&
        strcmp(inits[0].value->u.lit, "0") == 0) {
        return; /* preserve C99 {0} zero-initializer */
    }
    size_t fcount = ts->decl->u.struct_d.field_count;
    for (size_t i = 0; i < init_count; i++) {
        if (!inits[i].field_name && i < fcount) {
            inits[i].field_name = ts->decl->u.struct_d.fields[i].name;
        }
    }
}

static ExprVal check_expr(Checker *c, Expr *e, FlowState *fs);

static int field_borrow_alloc(Checker *c, const FieldBorrowList *list) {
    if (list->count <= 0) return 0;
    DA_PUSH(c->field_borrows, c->field_borrow_count, c->field_borrow_cap, *list);
    return (int)c->field_borrow_count;
}

static bool field_list_has_pair(const FieldBorrowList *list, int fidx, int owner_slot) {
    for (int k = 0; k < list->count; k++) {
        if (list->entries[k].field_idx == fidx && list->entries[k].owner_slot == owner_slot) return true;
    }
    return false;
}

static void field_list_add(Checker *c, FieldBorrowList *list, int fidx, int owner_slot, uint64_t version, int line) {
    if (owner_slot < 0) return;
    if (field_list_has_pair(list, fidx, owner_slot)) return;
    if (list->count < 32) {
        list->entries[list->count].field_idx = fidx;
        list->entries[list->count].owner_slot = owner_slot;
        list->entries[list->count].owner_version = version;
        list->count++;
    } else {
        check_error(c, line, "too many distinct field borrow entries on variable (max 32)");
    }
}

static void slot_clear_borrow_owners(SlotState *st) {
    st->borrow_owner_slot = -1;
    st->borrow_owner_version = 0;
    st->field_borrow_id = 0;
}

static bool slot_has_any_borrow_owner(const SlotState *st) {
    return st->borrow_owner_slot >= 0 || st->field_borrow_id > 0;
}

static bool slot_has_borrow_owner(const Checker *c, const SlotState *st, int owner_slot) {
    if (owner_slot < 0) return false;
    if (st->borrow_owner_slot == owner_slot) return true;
    if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[st->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (fl->entries[k].owner_slot == owner_slot) return true;
        }
    }
    return false;
}

static bool slot_same_borrow_owners(const Checker *c, const SlotState *a, const SlotState *b) {
    if (a->borrow_owner_slot >= 0 && !slot_has_borrow_owner(c, b, a->borrow_owner_slot)) return false;
    if (a->field_borrow_id > 0 && (size_t)(a->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[a->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (!slot_has_borrow_owner(c, b, fl->entries[k].owner_slot)) return false;
        }
    }
    if (b->borrow_owner_slot >= 0 && !slot_has_borrow_owner(c, a, b->borrow_owner_slot)) return false;
    if (b->field_borrow_id > 0 && (size_t)(b->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[b->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (!slot_has_borrow_owner(c, a, fl->entries[k].owner_slot)) return false;
        }
    }
    return true;
}

static void slot_add_borrow_owner(Checker *c, SlotState *st, const FlowState *fs, int owner_slot, int line) {
    if (owner_slot < 0 || (size_t)owner_slot >= fs->count) return;
    if (slot_has_borrow_owner(c, st, owner_slot)) return;
    if (st->borrow_owner_slot < 0 && st->field_borrow_id == 0) {
        st->borrow_owner_slot = owner_slot;
        st->borrow_owner_version = fs->slots[owner_slot].version;
    } else {
        FieldBorrowList next = {0};
        if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
            next = c->field_borrows[st->field_borrow_id - 1];
        }
        field_list_add(c, &next, -1, owner_slot, fs->slots[owner_slot].version, line);
        st->field_borrow_id = field_borrow_alloc(c, &next);
    }
}

static void slot_remove_field_borrow(Checker *c, SlotState *st, int fidx) {
    if (st->field_borrow_id <= 0 || (size_t)(st->field_borrow_id - 1) >= c->field_borrow_count) return;
    const FieldBorrowList *old = &c->field_borrows[st->field_borrow_id - 1];
    FieldBorrowList next = {0};
    bool changed = false;
    for (int k = 0; k < old->count; k++) {
        if (old->entries[k].field_idx == fidx) {
            changed = true;
            continue;
        }
        next.entries[next.count++] = old->entries[k];
    }
    if (changed) {
        st->field_borrow_id = field_borrow_alloc(c, &next);
    }
}

static void expr_collapse_single_owner(const Checker *c, ExprVal *ev) {
    if (!ev->is_borrow_alias || ev->field_borrow_id <= 0) return;
    if ((size_t)(ev->field_borrow_id - 1) >= c->field_borrow_count) return;
    const FieldBorrowList *fl = &c->field_borrows[ev->field_borrow_id - 1];
    if (fl->count <= 0) {
        ev->field_borrow_id = 0;
        return;
    }
    int sole = fl->entries[0].owner_slot;
    if (ev->borrow_owner_slot >= 0 && ev->borrow_owner_slot != sole) return;
    for (int k = 1; k < fl->count; k++) {
        if (fl->entries[k].owner_slot != sole) return;
    }
    ev->borrow_owner_slot = sole;
    ev->field_borrow_id = 0;
}

static bool expr_has_any_borrow_owner(const ExprVal *ev) {
    return ev->is_borrow_alias && (ev->borrow_owner_slot >= 0 || ev->field_borrow_id > 0);
}

static bool expr_has_borrow_owner(const Checker *c, const ExprVal *ev, int owner_slot) {
    if (owner_slot < 0 || !ev->is_borrow_alias) return false;
    if (ev->borrow_owner_slot == owner_slot) return true;
    if (ev->field_borrow_id > 0 && (size_t)(ev->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[ev->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (fl->entries[k].owner_slot == owner_slot) return true;
        }
    }
    return false;
}

static void expr_add_field_borrow_owner(Checker *c, ExprVal *ev, int fidx, int owner_slot, uint64_t version, int line) {
    if (owner_slot < 0) return;
    if (!ev->is_borrow_alias) {
        ev->is_borrow_alias = true;
        ev->borrow_owner_slot = -1;
    }
    if (!ev->borrow_var_name && (size_t)owner_slot < c->var_count) {
        ev->borrow_var_name = c->vars[owner_slot].name;
    }
    FieldBorrowList next = {0};
    if (ev->field_borrow_id > 0 && (size_t)(ev->field_borrow_id - 1) < c->field_borrow_count) {
        next = c->field_borrows[ev->field_borrow_id - 1];
    }
    field_list_add(c, &next, fidx, owner_slot, version, line);
    ev->field_borrow_id = field_borrow_alloc(c, &next);
}

static void expr_add_borrow_owner(Checker *c, ExprVal *ev, int owner_slot, int line) {
    if (owner_slot < 0) return;
    if (expr_has_borrow_owner(c, ev, owner_slot)) return;
    if (!ev->is_borrow_alias || (ev->borrow_owner_slot < 0 && ev->field_borrow_id == 0)) {
        ev->is_borrow_alias = true;
        ev->borrow_owner_slot = owner_slot;
        if (!ev->borrow_var_name && (size_t)owner_slot < c->var_count) {
            ev->borrow_var_name = c->vars[owner_slot].name;
        }
    } else {
        expr_add_field_borrow_owner(c, ev, -1, owner_slot, 0, line);
    }
}

static void slot_set_field_borrow_from_expr(Checker *c, SlotState *st, const FlowState *fs, int fidx, const ExprVal *ev, int line) {
    FieldBorrowList next = {0};
    if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *old = &c->field_borrows[st->field_borrow_id - 1];
        for (int k = 0; k < old->count; k++) {
            if (old->entries[k].field_idx == fidx) continue;
            next.entries[next.count++] = old->entries[k];
        }
    }
    if (ev->is_borrow_alias) {
        if (ev->borrow_owner_slot >= 0 && (size_t)ev->borrow_owner_slot < fs->count) {
            field_list_add(c, &next, fidx, ev->borrow_owner_slot, fs->slots[ev->borrow_owner_slot].version, line);
        }
        if (ev->field_borrow_id > 0 && (size_t)(ev->field_borrow_id - 1) < c->field_borrow_count) {
            const FieldBorrowList *fl = &c->field_borrows[ev->field_borrow_id - 1];
            for (int k = 0; k < fl->count; k++) {
                int os = fl->entries[k].owner_slot;
                if (os >= 0 && (size_t)os < fs->count) {
                    field_list_add(c, &next, fidx, os, fs->slots[os].version, line);
                }
            }
        }
    }
    st->field_borrow_id = field_borrow_alloc(c, &next);
}

static void slot_copy_borrow_owners_from_expr(Checker *c, SlotState *st, const FlowState *fs, const ExprVal *ev, int line) {
    if (!ev->is_borrow_alias) return;
    if (ev->field_borrow_id > 0 && (size_t)(ev->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[ev->field_borrow_id - 1];
        FieldBorrowList next = {0};
        if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
            next = c->field_borrows[st->field_borrow_id - 1];
        }
        for (int k = 0; k < fl->count; k++) {
            int os = fl->entries[k].owner_slot;
            if (os >= 0 && (size_t)os < fs->count) {
                field_list_add(c, &next, fl->entries[k].field_idx, os, fs->slots[os].version, line);
            }
        }
        st->field_borrow_id = field_borrow_alloc(c, &next);
    }
    if (ev->borrow_owner_slot >= 0) {
        slot_add_borrow_owner(c, st, fs, ev->borrow_owner_slot, line);
    }
}

static void expr_copy_borrow_owners_from_slot(Checker *c, ExprVal *ev, const SlotState *st, int line) {
    if (st->borrow_owner_slot >= 0) {
        expr_add_borrow_owner(c, ev, st->borrow_owner_slot, line);
    }
    if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[st->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            expr_add_field_borrow_owner(c, ev, fl->entries[k].field_idx, fl->entries[k].owner_slot, fl->entries[k].owner_version, line);
        }
    }
}

static void expr_extract_field_borrow_from_slot(Checker *c, ExprVal *ev, const SlotState *st, int fidx, int line) {
    bool found_exact = false;
    if (st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[st->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (fl->entries[k].field_idx == fidx) {
                expr_add_field_borrow_owner(c, ev, fidx, fl->entries[k].owner_slot, fl->entries[k].owner_version, line);
                found_exact = true;
            }
        }
    }
    if (!found_exact && st->borrow_owner_slot >= 0) {
        expr_add_borrow_owner(c, ev, st->borrow_owner_slot, line);
    }
    if (!found_exact && st->field_borrow_id > 0 && (size_t)(st->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[st->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            if (fl->entries[k].field_idx < 0) {
                expr_add_borrow_owner(c, ev, fl->entries[k].owner_slot, line);
            }
        }
    }
}

static void expr_copy_borrow_owners_from_expr(Checker *c, ExprVal *dst, const ExprVal *src, int line) {
    if (!src->is_borrow_alias) return;
    if (src->borrow_owner_slot >= 0) {
        expr_add_borrow_owner(c, dst, src->borrow_owner_slot, line);
    }
    if (src->field_borrow_id > 0 && (size_t)(src->field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[src->field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            expr_add_field_borrow_owner(c, dst, fl->entries[k].field_idx, fl->entries[k].owner_slot, fl->entries[k].owner_version, line);
        }
    }
}

static void check_borrow_alias_liveness(Checker *c, int slot_idx, const FlowState *fs, int line) {
    if (slot_idx < 0 || (size_t)slot_idx >= c->var_count || (size_t)slot_idx >= fs->count) return;
    VarSlot *v = &c->vars[slot_idx];
    v->last_borrow_use_seq = ++c->check_seq;
    v->last_borrow_use_line = line;
    SlotState st = fs->slots[slot_idx];
    if (st.borrow_owner_slot >= 0 && (size_t)st.borrow_owner_slot < fs->count) {
        SlotState ost = fs->slots[st.borrow_owner_slot];
        if (ost.status != VSTATE_LIVE) {
            check_error(c, line, "use of borrowed variable '%s' after owner '%s' was consumed",
                        v->name, c->vars[st.borrow_owner_slot].name);
        } else if (ost.version != st.borrow_owner_version) {
            check_error(c, line, "use of borrowed variable '%s' after owner '%s' was rebound",
                        v->name, c->vars[st.borrow_owner_slot].name);
        }
    }
    if (st.field_borrow_id > 0 && (size_t)(st.field_borrow_id - 1) < c->field_borrow_count) {
        const FieldBorrowList *fl = &c->field_borrows[st.field_borrow_id - 1];
        for (int k = 0; k < fl->count; k++) {
            int oslot = fl->entries[k].owner_slot;
            if (oslot < 0 || (size_t)oslot >= fs->count) continue;
            SlotState ost = fs->slots[oslot];
            if (ost.status != VSTATE_LIVE) {
                check_error(c, line, "use of borrowed variable '%s' after owner '%s' was consumed",
                            v->name, c->vars[oslot].name);
            } else if (ost.version != fl->entries[k].owner_version) {
                check_error(c, line, "use of borrowed variable '%s' after owner '%s' was rebound",
                            v->name, c->vars[oslot].name);
            }
        }
    }
}

static int validate_borrow_binding(Checker *c, const FlowState *fs, const char *var_name,
                                   const char *borrow_owner, bool var_is_linear,
                                   bool has_init, const ExprVal *init_val, int line) {
    int owner_slot = find_var_slot(c, borrow_owner);
    if (owner_slot < 0) {
        check_error(c, line, "unknown owner variable '%s' in borrow(%s)", borrow_owner, borrow_owner);
    } else if (!c->vars[owner_slot].is_linear) {
        check_error(c, line, "borrow owner '%s' must be a linear variable", borrow_owner);
        owner_slot = -1;
    } else if (fs->slots[owner_slot].status != VSTATE_LIVE) {
        check_error(c, line, "cannot borrow from consumed or uninitialized owner '%s'", borrow_owner);
        owner_slot = -1;
    }
    (void)var_is_linear;
    if (has_init && init_val->is_borrow_alias && owner_slot >= 0 &&
        !expr_has_borrow_owner(c, init_val, owner_slot)) {
        check_error(c, line, "borrow(%s) on '%s' does not match borrowed owner '%s'",
                    borrow_owner, var_name,
                    init_val->borrow_var_name ? init_val->borrow_var_name : "?");
    }
    return owner_slot;
}

static void check_borrow_arg(Checker *c, const ExprVal *val, const FlowState *fs,
                             uint64_t expected_mask, const TypeSym *expected_tsym,
                             int line, const char *what) {
    if (!val->is_linear) return;
    if (expected_tsym && val->tsym && expected_tsym != val->tsym) {
        check_error(c, line, "type mismatch in %s: expected '%s', got '%s'",
                    what, expected_tsym->name, val->tsym->name);
        return;
    }
    if (val->var_idx >= 0 && val->field_idx >= 0) {
        VarSlot *v = &c->vars[val->var_idx];
        SlotState st = fs->slots[val->var_idx];
        const char *fname = v->tsym->decl->u.struct_d.fields[val->field_idx].name;
        uint64_t fbit = 1ULL << val->field_idx;
        if (st.status == VSTATE_CONSUMED || (st.field_live_mask & fbit) == 0) {
            check_error(c, line, "cannot borrow consumed linear field '%s.%s'", v->name, fname);
            return;
        }
        if (st.status == VSTATE_UNINIT) {
            check_error(c, line, "cannot borrow uninitialized linear field '%s.%s'", v->name, fname);
            return;
        }
        if (expected_mask != 0 && (val->state_mask & ~expected_mask) != 0) {
            char got[128], exp[128];
            format_state_mask(c, val->tsym, val->state_mask, got, sizeof(got));
            format_state_mask(c, val->tsym, expected_mask, exp, sizeof(exp));
            check_error(c, line, "wrong typestate for '%s.%s' in %s: expected %s<%s>, got %s<%s>",
                        v->name, fname, what, val->tsym->name, exp, val->tsym->name, got);
        }
        return;
    }
    if (val->var_idx >= 0) {
        VarSlot *v = &c->vars[val->var_idx];
        SlotState st = fs->slots[val->var_idx];
        if (st.status == VSTATE_CONSUMED) {
            check_error(c, line, "cannot borrow consumed linear variable '%s' (consumed at line %d)",
                        v->name, st.consumed_line);
            return;
        }
        if (st.status == VSTATE_UNINIT) {
            check_error(c, line, "cannot borrow uninitialized linear variable '%s'", v->name);
            return;
        }
        if (expected_mask != 0 && (st.state_mask & ~expected_mask) != 0) {
            char got[128], exp[128];
            format_state_mask(c, v->tsym, st.state_mask, got, sizeof(got));
            format_state_mask(c, v->tsym, expected_mask, exp, sizeof(exp));
            check_error(c, line, "wrong typestate for '%s' in %s: expected %s<%s>, got %s<%s>",
                        v->name, what, v->tsym->name, exp, v->tsym->name, got);
        }
    }
}

static void consume_val(Checker *c, const ExprVal *val, FlowState *fs,
                        uint64_t expected_mask, const TypeSym *expected_tsym,
                        int line, const char *what) {
    if (!val->is_linear) return;
    if (val->var_idx >= 0 && c->vars[val->var_idx].is_borrowed) {
        check_error(c, line, "cannot consume borrowed parameter '%s' in %s",
                    c->vars[val->var_idx].name, what);
        return;
    }
    if (expected_tsym && val->tsym && expected_tsym != val->tsym) {
        check_error(c, line, "type mismatch in %s: expected '%s', got '%s'",
                    what, expected_tsym->name, val->tsym->name);
        return;
    }
    if (val->var_idx >= 0 && val->field_idx >= 0) {
        /* Consuming a single linear field of a struct: var.field */
        VarSlot *v = &c->vars[val->var_idx];
        SlotState *st = &fs->slots[val->var_idx];
        const char *fname = v->tsym->decl->u.struct_d.fields[val->field_idx].name;
        uint64_t fbit = 1ULL << val->field_idx;
        if (st->status == VSTATE_CONSUMED || (st->field_live_mask & fbit) == 0) {
            check_error(c, line, "double consume of linear field '%s.%s'", v->name, fname);
            return;
        }
        if (st->status == VSTATE_UNINIT) {
            check_error(c, line, "cannot consume field '%s.%s' of uninitialized variable", v->name, fname);
            return;
        }
        if (st->clone_pending_line > 0) {
            check_error(c, line,
                        "cannot consume field '%s.%s' via %s after clone() at line %d: "
                        "clone() requires sacrificing '%s' with forget(); "
                        "to share without sacrificing the owner, use 'borrow' (e.g. borrow(%s) []T)",
                        v->name, fname, what, st->clone_pending_line, v->name, v->name);
        }
        if (expected_mask != 0 && (val->state_mask & ~expected_mask) != 0) {
            char got[128], exp[128];
            format_state_mask(c, val->tsym, val->state_mask, got, sizeof(got));
            format_state_mask(c, val->tsym, expected_mask, exp, sizeof(exp));
            check_error(c, line, "wrong typestate for '%s.%s' in %s: expected %s<%s>, got %s<%s>",
                        v->name, fname, what, val->tsym->name, exp, val->tsym->name, got);
        }
        st->field_live_mask &= ~fbit;
        slot_remove_field_borrow(c, st, val->field_idx);
        if (st->field_live_mask == 0) {
            st->status = VSTATE_CONSUMED;
            slot_clear_borrow_owners(st);
            st->consumed_line = line;
        }
        return;
    }
    if (val->var_idx >= 0) {
        VarSlot *v = &c->vars[val->var_idx];
        SlotState *st = &fs->slots[val->var_idx];
        if (st->status == VSTATE_CONSUMED) {
            check_error(c, line, "double consume of linear variable '%s' (already consumed at line %d)",
                        v->name, st->consumed_line);
            return;
        }
        if (st->status == VSTATE_UNINIT) {
            check_error(c, line, "cannot consume uninitialized linear variable '%s'", v->name);
            return;
        }
        uint64_t full = struct_linear_fields_mask(c, v->tsym);
        if (full != 0 && st->field_live_mask != full) {
            uint64_t missing = full & ~st->field_live_mask;
            for (size_t f = 0; f < v->tsym->decl->u.struct_d.field_count && f < 64; f++) {
                if (missing & (1ULL << f)) {
                    check_error(c, line, "cannot consume partially-moved struct '%s' (missing field '%s.%s')",
                                v->name, v->name, v->tsym->decl->u.struct_d.fields[f].name);
                    break;
                }
            }
            return;
        }
        if (expected_mask != 0 && (st->state_mask & ~expected_mask) != 0) {
            char got[128], exp[128];
            format_state_mask(c, v->tsym, st->state_mask, got, sizeof(got));
            format_state_mask(c, v->tsym, expected_mask, exp, sizeof(exp));
            check_error(c, line, "wrong typestate for '%s' in %s: expected %s<%s>, got %s<%s>",
                        v->name, what, v->tsym->name, exp, v->tsym->name, got);
        }
        if (st->clone_pending_line > 0) {
            if (strcmp(what, "forget()") != 0) {
                check_error(c, line,
                            "cannot consume '%s' via %s after clone() at line %d: "
                            "clone() requires sacrificing '%s' with forget(); "
                            "to share without sacrificing the owner, use 'borrow' (e.g. borrow(%s) []T)",
                            v->name, what, st->clone_pending_line, v->name, v->name);
            }
            st->clone_pending_line = 0;
        }
        for (size_t j = 0; j < c->var_count && j < fs->count; j++) {
            if ((int)j == val->var_idx) continue;
            if (c->vars[j].scope_depth < 0 || !c->vars[j].is_linear) continue;
            if (fs->slots[j].status == VSTATE_LIVE &&
                slot_has_borrow_owner(c, &fs->slots[j], val->var_idx)) {
                check_error(c, line,
                            "cannot consume '%s' while dependent linear variable '%s' is still live",
                            v->name, c->vars[j].name);
            }
        }
        st->status = VSTATE_CONSUMED;
        st->field_live_mask = 0;
        slot_clear_borrow_owners(st);
        st->consumed_line = line;
    } else if (expected_mask != 0 && (val->state_mask & ~expected_mask) != 0) {
        char got[128], exp[128];
        format_state_mask(c, val->tsym, val->state_mask, got, sizeof(got));
        format_state_mask(c, val->tsym, expected_mask, exp, sizeof(exp));
        check_error(c, line, "wrong typestate in %s: expected %s<%s>, got %s<%s>",
                    what, val->tsym->name, exp, val->tsym->name, got);
    }
}

static void check_non_linear_state(Checker *c, const ExprVal *val, const FlowState *fs,
                                   uint64_t expected_mask, const TypeSym *expected_ts,
                                   int line, const char *what) {
    if (expected_mask == 0 || !expected_ts) return;
    if (val->tsym != expected_ts) return;
    uint64_t got_mask = val->state_mask;
    const char *vname = NULL;
    if (val->var_idx >= 0 && (size_t)val->var_idx < fs->count) {
        vname = c->vars[val->var_idx].name;
        if (got_mask == 0) got_mask = fs->slots[val->var_idx].state_mask;
    }
    if (got_mask != 0 && (got_mask & ~expected_mask) != 0) {
        char got[128], exp[128];
        format_state_mask(c, expected_ts, got_mask, got, sizeof(got));
        format_state_mask(c, expected_ts, expected_mask, exp, sizeof(exp));
        if (vname) {
            check_error(c, line, "wrong typestate for '%s' in %s: expected %s<%s>, got %s<%s>",
                        vname, what, expected_ts->name, exp, expected_ts->name, got);
        } else {
            check_error(c, line, "wrong typestate in %s: expected %s<%s>, got %s<%s>",
                        what, expected_ts->name, exp, expected_ts->name, got);
        }
    }
}

static SliceBound eval_slice_bound(Checker *c, const Expr *e) {
    SliceBound b = {0};
    if (!e) return b;
    if (e->kind == EXPR_INT) {
        b.kind = BOUND_CONST;
        b.val = (int64_t)strtoll(e->u.lit, NULL, 0);
        return b;
    }
    if (e->kind == EXPR_IDENT) {
        int idx = find_var_slot(c, e->u.lit);
        if (idx >= 0) {
            b.kind = BOUND_SYM;
            b.var_slot = idx;
            b.val = 0;
        }
        return b;
    }
    if (e->kind == EXPR_UNARY && e->u.unary.op == TOK_MINUS) {
        SliceBound inner = eval_slice_bound(c, e->u.unary.operand);
        if (inner.kind == BOUND_CONST) {
            inner.val = -inner.val;
            return inner;
        }
        return b;
    }
    if (e->kind == EXPR_BINARY && (e->u.binary.op == TOK_PLUS || e->u.binary.op == TOK_MINUS)) {
        SliceBound l = eval_slice_bound(c, e->u.binary.lhs);
        SliceBound r = eval_slice_bound(c, e->u.binary.rhs);
        bool is_plus = (e->u.binary.op == TOK_PLUS);
        if (l.kind == BOUND_CONST && r.kind == BOUND_CONST) {
            b.kind = BOUND_CONST;
            b.val = is_plus ? (l.val + r.val) : (l.val - r.val);
            return b;
        }
        if (l.kind == BOUND_SYM && r.kind == BOUND_CONST) {
            b.kind = BOUND_SYM;
            b.var_slot = l.var_slot;
            b.val = is_plus ? (l.val + r.val) : (l.val - r.val);
            return b;
        }
        if (is_plus && l.kind == BOUND_CONST && r.kind == BOUND_SYM) {
            b.kind = BOUND_SYM;
            b.var_slot = r.var_slot;
            b.val = r.val + l.val;
            return b;
        }
    }
    return b;
}

static SliceBound compose_slice_bound(SliceBound base_lo, SliceBound sub_b) {
    SliceBound out = {0};
    if (base_lo.kind == BOUND_CONST && base_lo.val == 0) return sub_b;
    if (base_lo.kind == BOUND_CONST) {
        if (sub_b.kind == BOUND_CONST) {
            out.kind = BOUND_CONST;
            out.val = base_lo.val + sub_b.val;
            return out;
        }
        if (sub_b.kind == BOUND_SYM) {
            out.kind = BOUND_SYM;
            out.var_slot = sub_b.var_slot;
            out.val = base_lo.val + sub_b.val;
            return out;
        }
        return out;
    }
    if (base_lo.kind == BOUND_SYM && sub_b.kind == BOUND_CONST) {
        out.kind = BOUND_SYM;
        out.var_slot = base_lo.var_slot;
        out.val = base_lo.val + sub_b.val;
        return out;
    }
    return out;
}

static SliceProv compute_subslice_prov(Checker *c, SliceProv base, const Expr *start_e, const Expr *end_e) {
    if (base.root_id == 0) return slice_prov_none();
    SliceProv out = {0};
    out.root_id = base.root_id;
    out.lo = start_e ? compose_slice_bound(base.lo, eval_slice_bound(c, start_e)) : base.lo;
    out.hi = end_e ? compose_slice_bound(base.lo, eval_slice_bound(c, end_e)) : base.hi;
    return out;
}

static const char *slice_root_name(Checker *c, int root_id) {
    if (root_id > 0 && (size_t)(root_id - 1) < c->var_count) {
        return c->vars[root_id - 1].name;
    }
    if (root_id < 0 && (size_t)((-root_id) - 1) < c->global_count) {
        return c->globals[(-root_id) - 1].name;
    }
    return "?";
}

#define LIST_ELEM_OWNER_FIDX 1024
#define LIST_MOVE_SRC_OWNER_FIDX 1025

static int expr_get_list_fidx_owner(Checker *c, const ExprVal *ev, int fidx) {
    if (!ev || ev->field_borrow_id <= 0 || (size_t)ev->field_borrow_id > c->field_borrow_count) return -1;
    const FieldBorrowList *fbl = &c->field_borrows[ev->field_borrow_id - 1];
    for (int i = 0; i < fbl->count; i++) {
        if (fbl->entries[i].field_idx == fidx) return fbl->entries[i].owner_slot;
    }
    return -1;
}

static int expr_get_list_elem_owner(Checker *c, const ExprVal *ev) {
    return expr_get_list_fidx_owner(c, ev, LIST_ELEM_OWNER_FIDX);
}

static int slot_get_list_elem_owner(Checker *c, const SlotState *st) {
    if (!st || st->field_borrow_id <= 0 || (size_t)st->field_borrow_id > c->field_borrow_count) return -1;
    const FieldBorrowList *fbl = &c->field_borrows[st->field_borrow_id - 1];
    for (int i = 0; i < fbl->count; i++) {
        if (fbl->entries[i].field_idx == LIST_ELEM_OWNER_FIDX) return fbl->entries[i].owner_slot;
    }
    return -1;
}

static void expr_set_list_elem_owner(Checker *c, ExprVal *ev, const FlowState *fs, int owner_slot, int line) {
    if (owner_slot < 0 || (size_t)owner_slot >= fs->count) return;
    expr_add_field_borrow_owner(c, ev, LIST_ELEM_OWNER_FIDX, owner_slot, fs->slots[owner_slot].version, line);
}

static void slot_set_list_elem_owner(Checker *c, SlotState *st, const FlowState *fs, int owner_slot, int line) {
    if (owner_slot < 0 || (size_t)owner_slot >= fs->count) return;
    FieldBorrowList list = {0};
    if (st->field_borrow_id > 0 && (size_t)st->field_borrow_id <= c->field_borrow_count) {
        list = c->field_borrows[st->field_borrow_id - 1];
    }
    for (int i = 0; i < list.count; i++) {
        if (list.entries[i].field_idx == LIST_ELEM_OWNER_FIDX) {
            list.entries[i].owner_slot = owner_slot;
            list.entries[i].owner_version = fs->slots[owner_slot].version;
            st->field_borrow_id = field_borrow_alloc(c, &list);
            return;
        }
    }
    if (list.count >= 32) {
        check_error(c, line, "too many distinct field borrow entries (max 32)");
        return;
    }
    list.entries[list.count].field_idx = LIST_ELEM_OWNER_FIDX;
    list.entries[list.count].owner_slot = owner_slot;
    list.entries[list.count].owner_version = fs->slots[owner_slot].version;
    list.count++;
    st->field_borrow_id = field_borrow_alloc(c, &list);
}

static TypeSym *ensure_list_move_result_type(Checker *c, const TypeRef *list_ty) {
    char mbuf[128], rname[160];
    ce_list_mangle(list_ty, mbuf, sizeof(mbuf));
    snprintf(rname, sizeof(rname), "%s_MoveResult", mbuf);
    TypeSym *existing = find_type(c, rname);
    if (existing) return existing;

    Decl *cd = (Decl *)calloc(1, sizeof(Decl));
    cd->kind = DECL_CHOICE;
    cd->u.choice_d.name = ce_strdup(rname);
    cd->u.choice_d.is_linear = true;
    cd->u.choice_d.variant_count = 2;
    cd->u.choice_d.variants = (VariantDecl *)calloc(2, sizeof(VariantDecl));

    const char *vnames[2] = { "Ok", "Oom" };
    for (int i = 0; i < 2; i++) {
        VariantDecl *vd = &cd->u.choice_d.variants[i];
        vd->name = ce_strdup(vnames[i]);
        vd->field_count = 1;
        vd->fields = (FieldDecl *)calloc(1, sizeof(FieldDecl));
        vd->fields[0].name = ce_strdup("list");
        vd->fields[0].is_borrow = true;
        vd->fields[0].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        *vd->fields[0].type = *list_ty;
        vd->fields[0].type->base_name = ce_strdup(list_ty->base_name);
        vd->fields[0].type->pointer_depth = 0;
        vd->fields[0].type->is_list = true;
    }

    TypeSym ts = {0};
    ts.name = cd->u.choice_d.name;
    ts.kind = TSYM_CHOICE;
    ts.is_linear = true;
    ts.decl = cd;
    DA_PUSH(c->types, c->type_count, c->type_cap, ts);
    return &c->types[c->type_count - 1];
}

static TypeSym *ensure_list_result_type(Checker *c, const TypeRef *list_ty) {
    char mbuf[128], rname[160];
    ce_list_mangle(list_ty, mbuf, sizeof(mbuf));
    snprintf(rname, sizeof(rname), "%s_Result", mbuf);
    TypeSym *existing = find_type(c, rname);
    if (existing) return existing;

    bool elem_lin = is_list_of_linear(c, list_ty);
    Decl *cd = (Decl *)calloc(1, sizeof(Decl));
    cd->kind = DECL_CHOICE;
    cd->u.choice_d.name = ce_strdup(rname);
    cd->u.choice_d.is_linear = list_ty->is_linear_list;
    cd->u.choice_d.variant_count = 2;
    cd->u.choice_d.variants = (VariantDecl *)calloc(2, sizeof(VariantDecl));

    const char *vnames[2] = { "Ok", "Oom" };
    for (int i = 0; i < 2; i++) {
        VariantDecl *vd = &cd->u.choice_d.variants[i];
        vd->name = ce_strdup(vnames[i]);
        vd->field_count = (elem_lin && i == 1) ? 2 : 1;
        vd->fields = (FieldDecl *)calloc(vd->field_count, sizeof(FieldDecl));
        vd->fields[0].name = ce_strdup("list");
        vd->fields[0].is_borrow = list_ty->is_linear_list;
        vd->fields[0].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        *vd->fields[0].type = *list_ty;
        vd->fields[0].type->base_name = ce_strdup(list_ty->base_name);
        vd->fields[0].type->pointer_depth = 0;
        vd->fields[0].type->is_list = true;
        if (elem_lin && i == 1) {
            vd->fields[1].name = ce_strdup("value");
            vd->fields[1].is_borrow = false;
            vd->fields[1].type = (TypeRef *)calloc(1, sizeof(TypeRef));
            vd->fields[1].type->base_name = ce_strdup(list_ty->base_name);
            vd->fields[1].type->is_const = list_ty->is_const;
            vd->fields[1].type->is_volatile = list_ty->is_volatile;
            vd->fields[1].type->is_struct_kw = list_ty->is_struct_kw;
            vd->fields[1].type->pointer_depth = list_ty->elem_ptr_depth;
        }
    }

    TypeSym ts = {0};
    ts.name = cd->u.choice_d.name;
    ts.kind = TSYM_CHOICE;
    ts.is_linear = list_ty->is_linear_list;
    ts.decl = cd;
    DA_PUSH(c->types, c->type_count, c->type_cap, ts);
    return &c->types[c->type_count - 1];
}

static TypeSym *ensure_list_pop_result_type(Checker *c, const TypeRef *list_ty) {
    char mbuf[128], rname[160];
    ce_list_mangle(list_ty, mbuf, sizeof(mbuf));
    snprintf(rname, sizeof(rname), "%s_PopResult", mbuf);
    TypeSym *existing = find_type(c, rname);
    if (existing) return existing;

    Decl *cd = (Decl *)calloc(1, sizeof(Decl));
    cd->kind = DECL_CHOICE;
    cd->u.choice_d.name = ce_strdup(rname);
    cd->u.choice_d.is_linear = true;
    cd->u.choice_d.variant_count = 2;
    cd->u.choice_d.variants = (VariantDecl *)calloc(2, sizeof(VariantDecl));

    const char *vnames[2] = { "Some", "Empty" };
    for (int i = 0; i < 2; i++) {
        VariantDecl *vd = &cd->u.choice_d.variants[i];
        vd->name = ce_strdup(vnames[i]);
        vd->field_count = (i == 0) ? 2 : 1;
        vd->fields = (FieldDecl *)calloc(vd->field_count, sizeof(FieldDecl));
        vd->fields[0].name = ce_strdup("list");
        vd->fields[0].is_borrow = true;
        vd->fields[0].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        *vd->fields[0].type = *list_ty;
        vd->fields[0].type->base_name = ce_strdup(list_ty->base_name);
        vd->fields[0].type->pointer_depth = 0;
        vd->fields[0].type->is_list = true;
        if (i == 0) {
            vd->fields[1].name = ce_strdup("value");
            vd->fields[1].is_borrow = false;
            vd->fields[1].type = (TypeRef *)calloc(1, sizeof(TypeRef));
            vd->fields[1].type->base_name = ce_strdup(list_ty->base_name);
            vd->fields[1].type->is_const = list_ty->is_const;
            vd->fields[1].type->is_volatile = list_ty->is_volatile;
            vd->fields[1].type->is_struct_kw = list_ty->is_struct_kw;
            vd->fields[1].type->pointer_depth = list_ty->elem_ptr_depth;
        }
    }

    TypeSym ts = {0};
    ts.name = cd->u.choice_d.name;
    ts.kind = TSYM_CHOICE;
    ts.is_linear = true;
    ts.decl = cd;
    DA_PUSH(c->types, c->type_count, c->type_cap, ts);
    return &c->types[c->type_count - 1];
}

static TypeSym *ensure_list_release_result_type(Checker *c, const TypeRef *list_ty) {
    char mbuf[128], rname[160];
    ce_list_mangle(list_ty, mbuf, sizeof(mbuf));
    snprintf(rname, sizeof(rname), "%s_ReleaseResult", mbuf);
    TypeSym *existing = find_type(c, rname);
    if (existing) return existing;

    Decl *cd = (Decl *)calloc(1, sizeof(Decl));
    cd->kind = DECL_CHOICE;
    cd->u.choice_d.name = ce_strdup(rname);
    cd->u.choice_d.is_linear = true;
    cd->u.choice_d.variant_count = 2;
    cd->u.choice_d.variants = (VariantDecl *)calloc(2, sizeof(VariantDecl));

    cd->u.choice_d.variants[0].name = ce_strdup("Ok");
    cd->u.choice_d.variants[0].field_count = 0;

    cd->u.choice_d.variants[1].name = ce_strdup("NotEmpty");
    cd->u.choice_d.variants[1].field_count = 1;
    cd->u.choice_d.variants[1].fields = (FieldDecl *)calloc(1, sizeof(FieldDecl));
    cd->u.choice_d.variants[1].fields[0].name = ce_strdup("list");
    cd->u.choice_d.variants[1].fields[0].is_borrow = true;
    cd->u.choice_d.variants[1].fields[0].type = (TypeRef *)calloc(1, sizeof(TypeRef));
    *cd->u.choice_d.variants[1].fields[0].type = *list_ty;
    cd->u.choice_d.variants[1].fields[0].type->base_name = ce_strdup(list_ty->base_name);
    cd->u.choice_d.variants[1].fields[0].type->pointer_depth = 0;
    cd->u.choice_d.variants[1].fields[0].type->is_list = true;

    TypeSym ts = {0};
    ts.name = cd->u.choice_d.name;
    ts.kind = TSYM_CHOICE;
    ts.is_linear = true;
    ts.decl = cd;
    DA_PUSH(c->types, c->type_count, c->type_cap, ts);
    return &c->types[c->type_count - 1];
}

static uint8_t check_allocator_arg(Checker *c, const ExprVal *av, int line, const char *what, bool need_grow, bool need_free) {
    if (!av->type || !av->type->base_name || av->type->pointer_depth > 0) {
        check_error(c, line, "%s expects an allocator struct value as argument", what);
        return 0;
    }
    TypeSym *ats = find_type(c, av->type->base_name);
    if (!ats || ats->kind != TSYM_STRUCT || !ats->decl) {
        check_error(c, line, "%s expects a struct allocator (got '%s')", what, av->type->base_name);
        return 0;
    }
    bool has_ctx = false, has_grow = false, has_free = false;
    Decl *ad = ats->decl;
    for (size_t i = 0; i < ad->u.struct_d.field_count; i++) {
        FieldDecl *fd = &ad->u.struct_d.fields[i];
        if (!fd->name || !fd->type) continue;
        if (strcmp(fd->name, "ce_i_ctx") == 0 && fd->type->pointer_depth >= 1) has_ctx = true;
        else if (strcmp(fd->name, "ce_i_grow") == 0 && fd->type->is_fn_ptr) has_grow = true;
        else if (strcmp(fd->name, "ce_i_free") == 0 && fd->type->is_fn_ptr) has_free = true;
    }
    if (!has_ctx) {
        check_error(c, line, "allocator '%s' in %s is missing pointer field 'ce_i_ctx'", av->type->base_name, what);
        return 0;
    }
    if (need_grow && !has_grow) {
        check_error(c, line, "allocator '%s' in %s is missing function pointer field 'ce_i_grow'", av->type->base_name, what);
        return 0;
    }
    if (need_free && !has_free) {
        check_error(c, line, "allocator '%s' in %s is missing function pointer field 'ce_i_free'", av->type->base_name, what);
        return 0;
    }
    if (av->is_linear && av->var_idx < 0) {
        check_error(c, line, "linear allocator argument in %s must be a live variable", what);
        return 0;
    }
    if (strcmp(av->type->base_name, "Allocator") == 0) return 0;
    if (has_grow && has_free) return 1;
    if (has_grow) return 2;
    return 3;
}

static ExprVal check_expr(Checker *c, Expr *e, FlowState *fs) {
    ExprVal res = {0};
    res.var_idx = -1;
    res.field_idx = -1;
    res.borrow_owner_slot = -1;
    if (!e) return res;

    switch (e->kind) {
        case EXPR_INT:
        case EXPR_FLOAT:
        case EXPR_STR:
        case EXPR_CHAR:
            return res;

        case EXPR_IDENT: {
            int idx = find_var_slot(c, e->u.lit);
            if (idx >= 0) {
                VarSlot *v = &c->vars[idx];
                res.type = v->type;
                res.tsym = v->tsym;
                res.is_linear = v->is_linear;
                res.var_idx = idx;
                res.slice_prov = fs->slots[idx].slice_prov;
                if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                    check_borrow_alias_liveness(c, idx, fs, e->line);
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    expr_copy_borrow_owners_from_slot(c, &res, &fs->slots[idx], e->line);
                    res.borrow_var_name = v->name;
                }
                if (v->is_linear) {
                    SlotState st = fs->slots[idx];
                    if (st.status == VSTATE_CONSUMED) {
                        check_error(c, e->line, "use of consumed linear variable '%s' (consumed at line %d)",
                                    v->name, st.consumed_line);
                    } else if (st.status == VSTATE_UNINIT) {
                        check_error(c, e->line, "use of uninitialized linear variable '%s'", v->name);
                    } else {
                        res.state_mask = st.state_mask;
                    }
                } else {
                    res.state_mask = fs->slots[idx].state_mask;
                }
            } else {
                GlobalSym *gs = find_global(c, e->u.lit);
                if (gs && gs->type) {
                    res.type = gs->type;
                    res.tsym = find_type(c, gs->type->base_name);
                } else {
                    FuncSym *fsym = find_func(c, e->u.lit);
                    if (fsym) fsym->is_used = true;
                }
            }
            return res;
        }

        case EXPR_UNARY: {
            /* Special case: &linear_var for passing to borrow pointer params */
            if (e->u.unary.op == TOK_AMP && e->u.unary.operand->kind == EXPR_IDENT) {
                ExprVal inner = check_expr(c, e->u.unary.operand, fs);
                if (inner.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (inner.is_borrow_alias) {
                    check_error(c, e->line, "cannot take address of borrowed variable '%s'",
                                inner.borrow_var_name ? inner.borrow_var_name : "?");
                }
                check_compact_addr(c, &inner, e->u.unary.is_compact_addr, e->line);
                if (inner.var_idx >= 0) invalidate_slice_sym_var(fs, inner.var_idx);
                return inner;
            }
            ExprVal inner = check_expr(c, e->u.unary.operand, fs);
            if (inner.is_cloned) {
                check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
            }
            if ((e->u.unary.op == TOK_PLUSPLUS || e->u.unary.op == TOK_MINUSMINUS) &&
                e->u.unary.operand->kind == EXPR_IDENT && inner.var_idx >= 0) {
                invalidate_slice_sym_var(fs, inner.var_idx);
            }
            if (e->u.unary.op == TOK_AMP) {
                if (inner.is_borrow_alias) {
                    check_error(c, e->line, "cannot take address of borrowed variable '%s'",
                                inner.borrow_var_name ? inner.borrow_var_name : "?");
                }
                check_compact_addr(c, &inner, e->u.unary.is_compact_addr, e->line);
            }
            return res;
        }

        case EXPR_BINARY: {
            ExprVal lv = check_expr(c, e->u.binary.lhs, fs);
            ExprVal rv = {0};
            rv.var_idx = -1;
            rv.field_idx = -1;
            if (e->u.binary.op == TOK_AND || e->u.binary.op == TOK_OR) {
                FlowState rhs_state = flow_clone(fs);
                rv = check_expr(c, e->u.binary.rhs, &rhs_state);
                verify_states_match(c, fs, &rhs_state, c->var_count, e->line,
                                    e->u.binary.op == TOK_AND ? "short-circuit '&&'" : "short-circuit '||'");
                flow_free(&rhs_state);
                if (lv.is_cloned || rv.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
            } else {
                rv = check_expr(c, e->u.binary.rhs, fs);
                if (e->u.binary.op == TOK_PLUS || e->u.binary.op == TOK_MINUS) {
                    if (lv.is_borrow_alias) {
                        res.is_borrow_alias = true;
                        res.borrow_from_borrow = lv.borrow_from_borrow;
                        res.borrow_owner_slot = lv.borrow_owner_slot;
                        res.borrow_var_name = lv.borrow_var_name;
                    } else if (rv.is_borrow_alias) {
                        res.is_borrow_alias = true;
                        res.borrow_from_borrow = rv.borrow_from_borrow;
                        res.borrow_owner_slot = rv.borrow_owner_slot;
                        res.borrow_var_name = rv.borrow_var_name;
                    }
                    if (lv.is_cloned || rv.is_cloned) {
                        res.is_cloned = true;
                    }
                } else if (lv.is_cloned || rv.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
            }
            return res;
        }

        case EXPR_TERNARY: {
            check_expr(c, e->u.ternary.cond, fs);
            FlowState s1 = flow_clone(fs);
            FlowState s2 = flow_clone(fs);
            ExprVal v1 = check_expr(c, e->u.ternary.then_e, &s1);
            ExprVal v2 = check_expr(c, e->u.ternary.else_e, &s2);
            verify_states_match(c, &s1, &s2, c->var_count, e->line, "ternary expression");
            flow_free(fs);
            *fs = s1;
            flow_free(&s2);
            if (!v1.is_borrow_alias && v2.is_borrow_alias) {
                v1.is_borrow_alias = true;
                v1.borrow_from_borrow = v2.borrow_from_borrow;
                v1.borrow_owner_slot = v2.borrow_owner_slot;
                v1.borrow_var_name = v2.borrow_var_name;
            } else if (v2.is_borrow_alias && v2.borrow_from_borrow) {
                v1.borrow_from_borrow = true;
            }
            if (v2.is_cloned) v1.is_cloned = true;
            return v1;
        }

        case EXPR_ASSIGN: {
            /* Case 1: Assigning to a struct field */
            if (e->u.assign.lhs->kind == EXPR_MEMBER &&
                !e->u.assign.lhs->u.member.is_arrow &&
                e->u.assign.lhs->u.member.obj->kind == EXPR_IDENT) {
                int lhs_idx = find_var_slot(c, e->u.assign.lhs->u.member.obj->u.lit);
                if (lhs_idx >= 0 && c->vars[lhs_idx].tsym && c->vars[lhs_idx].tsym->kind == TSYM_STRUCT) {
                    VarSlot *v = &c->vars[lhs_idx];
                    if (v->is_borrowed) {
                        check_error(c, e->line, "cannot modify field of borrowed parameter '%s'", v->name);
                        check_expr(c, e->u.assign.rhs, fs);
                        return res;
                    }
                    if (is_encapsulated_external(v->tsym)) {
                        check_error(c, e->line,
                                    "cannot access private field '%s' of linear struct '%s' outside its defining module '%s'",
                                    e->u.assign.lhs->u.member.member, v->tsym->name, v->tsym->decl->origin_file);
                        check_expr(c, e->u.assign.rhs, fs);
                        return res;
                    }
                    int fidx = struct_find_field(v->tsym, e->u.assign.lhs->u.member.member);
                    if (fidx >= 0) {
                        FieldDecl *fd = &v->tsym->decl->u.struct_d.fields[fidx];
                        if (is_type_linear(c, fd->type, false)) {
                            ExprVal rv = check_expr(c, e->u.assign.rhs, fs);
                            uint64_t fbit = 1ULL << fidx;
                            if (fs->slots[lhs_idx].status == VSTATE_LIVE &&
                                (fs->slots[lhs_idx].field_live_mask & fbit) != 0) {
                                check_error(c, e->line,
                                            "cannot overwrite live linear field '%s.%s' without consuming it first",
                                            v->name, fd->name);
                            }
                            TypeSym *fts = find_type(c, fd->type->base_name);
                            uint64_t fmask = resolve_state_mask(c, fd->type, fts, fd->line);
                            consume_val(c, &rv, fs, fmask, fts, e->line, "field assignment");
                            maybe_annotate_state_wrap(e->u.assign.rhs, fts, fd->type, fmask, rv.state_mask, rv.type);
                            fs->slots[lhs_idx].field_live_mask |= fbit;
                            if (fs->slots[lhs_idx].status != VSTATE_LIVE) {
                                fs->slots[lhs_idx].version++;
                            }
                            fs->slots[lhs_idx].status = VSTATE_LIVE;
                            slot_set_field_borrow_from_expr(c, &fs->slots[lhs_idx], fs, fidx, &rv, e->line);
                            return res;
                        } else if (v->is_linear && e->u.assign.op == TOK_ASSIGN) {
                            ExprVal rv = check_expr(c, e->u.assign.rhs, fs);
                            if (rv.is_cloned) {
                                check_error(c, e->line,
                                            "cloned value can only initialize a field of a linear struct or choice");
                            }
                            if (rv.is_borrow_alias && !expr_has_any_borrow_owner(&rv)) {
                                check_error(c, e->line,
                                            "cannot assign borrowed variable '%s' (borrowed aliases cannot escape)",
                                            rv.borrow_var_name ? rv.borrow_var_name : "?");
                            }
                            slot_set_field_borrow_from_expr(c, &fs->slots[lhs_idx], fs, fidx, &rv, e->line);
                            return res;
                        }
                    }
                }
            }

            /* Case 2: Assigning to a whole variable (or non-linear lvalue) */
            int lhs_idx = -1;
            if (e->u.assign.lhs->kind == EXPR_IDENT) {
                lhs_idx = find_var_slot(c, e->u.assign.lhs->u.lit);
            } else {
                check_expr(c, e->u.assign.lhs, fs);
            }

            ExprVal rv = check_expr(c, e->u.assign.rhs, fs);
            if (rv.is_cloned) {
                check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
            }
            if (e->u.assign.borrow_owner) {
                if (lhs_idx < 0) {
                    check_error(c, e->line, "borrow(%s) can only rebind a variable", e->u.assign.borrow_owner);
                } else if (c->vars[lhs_idx].is_borrowed) {
                    check_error(c, e->line, "cannot reassign borrowed parameter '%s'", c->vars[lhs_idx].name);
                } else {
                    int owner_slot = validate_borrow_binding(c, fs, c->vars[lhs_idx].name,
                                                             e->u.assign.borrow_owner,
                                                             c->vars[lhs_idx].is_linear,
                                                             true, &rv, e->line);
                    slot_clear_borrow_owners(&fs->slots[lhs_idx]);
                    if (expr_has_any_borrow_owner(&rv)) {
                        slot_copy_borrow_owners_from_expr(c, &fs->slots[lhs_idx], fs, &rv, e->line);
                    }
                    if (owner_slot >= 0 && !slot_has_borrow_owner(c, &fs->slots[lhs_idx], owner_slot)) {
                        slot_add_borrow_owner(c, &fs->slots[lhs_idx], fs, owner_slot, e->line);
                    }
                }
            } else {
                if (rv.is_borrow_alias) {
                    const char *oname = (rv.borrow_owner_slot >= 0 && (size_t)rv.borrow_owner_slot < c->var_count)
                                        ? c->vars[rv.borrow_owner_slot].name
                                        : (rv.borrow_var_name ? rv.borrow_var_name : "?");
                    if (lhs_idx < 0 || e->u.assign.rhs->kind == EXPR_IDENT) {
                        check_error(c, e->line, "cannot assign borrowed variable '%s' (borrowed aliases cannot escape)",
                                    rv.borrow_var_name ? rv.borrow_var_name : "?");
                    } else {
                        check_error(c, e->line, "borrowed value from '%s' must be bound with 'borrow(%s)'",
                                    oname, oname);
                    }
                } else if (lhs_idx >= 0 && e->u.assign.op == TOK_ASSIGN && !c->vars[lhs_idx].is_linear) {
                    slot_clear_borrow_owners(&fs->slots[lhs_idx]);
                }
                if (lhs_idx >= 0 && e->u.assign.op != TOK_ASSIGN && slot_has_any_borrow_owner(&fs->slots[lhs_idx])) {
                    check_error(c, e->line, "cannot modify borrowed variable '%s' with compound assignment",
                                c->vars[lhs_idx].name);
                }
            }

            if (lhs_idx >= 0 && !c->vars[lhs_idx].is_linear) {
                invalidate_slice_sym_var(fs, lhs_idx);
                if (c->vars[lhs_idx].type && c->vars[lhs_idx].type->is_slice) {
                    if (rv.slice_prov.root_id != 0) {
                        fs->slots[lhs_idx].slice_prov = rv.slice_prov;
                    } else {
                        fs->slots[lhs_idx].slice_prov = slice_prov_full(lhs_idx + 1);
                    }
                }
            }

            if (lhs_idx >= 0 && c->vars[lhs_idx].is_linear) {
                VarSlot *v = &c->vars[lhs_idx];
                if (v->is_borrowed) {
                    check_error(c, e->line, "cannot assign to borrowed linear variable '%s'", v->name);
                    return res;
                }
                if (fs->slots[lhs_idx].status == VSTATE_LIVE) {
                    check_error(c, e->line,
                                "cannot overwrite live linear variable '%s' without consuming it first",
                                v->name);
                }
                uint64_t assign_mask = is_union_state_mask(v->declared_mask) ? v->declared_mask : 0;
                consume_val(c, &rv, fs, assign_mask, v->tsym, e->line, "assignment");
                maybe_annotate_state_wrap(e->u.assign.rhs, v->tsym, v->type, v->declared_mask, rv.state_mask, rv.type);
                fs->slots[lhs_idx].status = VSTATE_LIVE;
                fs->slots[lhs_idx].version++;
                fs->slots[lhs_idx].state_mask = rv.state_mask ? rv.state_mask : v->declared_mask;
                fs->slots[lhs_idx].field_live_mask = struct_linear_fields_mask(c, v->tsym);
                fs->slots[lhs_idx].clone_pending_line = 0;
                if (!e->u.assign.borrow_owner) {
                    slot_clear_borrow_owners(&fs->slots[lhs_idx]);
                }
            } else if (lhs_idx >= 0 && c->vars[lhs_idx].declared_mask != 0) {
                VarSlot *v = &c->vars[lhs_idx];
                check_non_linear_state(c, &rv, fs, v->declared_mask, v->tsym, e->line, "assignment");
                maybe_annotate_state_wrap(e->u.assign.rhs, v->tsym, v->type, v->declared_mask, rv.state_mask, rv.type);
                fs->slots[lhs_idx].state_mask = rv.state_mask ? rv.state_mask : v->declared_mask;
            }
            return res;
        }

        case EXPR_CALL: {
            if (e->u.call.callee->kind != EXPR_IDENT) {
                check_expr(c, e->u.call.callee, fs);
                for (size_t i = 0; i < e->u.call.arg_count; i++) {
                    check_expr(c, e->u.call.args[i], fs);
                }
                return res;
            }

            const char *fname = e->u.call.callee->u.lit;

            if (strcmp(fname, "list_new") == 0) {
                if (e->u.call.arg_count == 0) {
                    TypeRef *lt = (TypeRef *)calloc(1, sizeof(TypeRef));
                    lt->base_name = ce_strdup("void");
                    lt->is_list = true;
                    res.type = lt;
                    res.is_linear = false;
                    return res;
                }
                if (e->u.call.arg_count != 1 || e->u.call.args[0]->kind != EXPR_IDENT) {
                    check_error(c, e->line, "list_new() expects 0 arguments (inferred from LHS) or a single element type name");
                    return res;
                }
                TypeRef *lt = (TypeRef *)calloc(1, sizeof(TypeRef));
                lt->base_name = ce_strdup(e->u.call.args[0]->u.lit);
                lt->is_list = true;
                char mbuf[128];
                ce_list_mangle(lt, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.type = lt;
                res.tsym = find_type(c, lt->base_name);
                res.is_linear = false;
                return res;
            }
            if (strcmp(fname, "list_push") == 0) {
                if (e->u.call.arg_count != 3) {
                    check_error(c, e->line, "list_push() expects 3 arguments: (alloc, list, value)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_push()", true, false);
                bool is_ptr_push = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                ExprVal lv = check_expr(c, is_ptr_push ? e->u.call.args[1]->u.unary.operand : e->u.call.args[1], fs);
                ExprVal vv = check_expr(c, e->u.call.args[2], fs);
                if (is_ptr_push) {
                    if (!lv.type || !lv.type->is_list) {
                        check_error(c, e->line, "list_push() argument 2 pointer must point to a non-linear '[..]T' list");
                        return res;
                    }
                    if (lv.type->is_linear_list) {
                        check_error(c, e->line, "cannot use '&list' in-place push on a linear '[..]T' list (pass by value)");
                        return res;
                    }
                    char mbuf[128];
                    ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                    e->u.call.resolved_slice_type = ce_strdup(mbuf);
                    TypeRef *bt = (TypeRef *)calloc(1, sizeof(TypeRef));
                    bt->base_name = ce_strdup("bool");
                    res.type = bt;
                    return res;
                }
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0) {
                    check_error(c, e->line, "list_push() argument 2 must be a '[..]T' list");
                    return res;
                }
                bool elem_lin = is_list_of_linear(c, lv.type);
                int elem_owner = expr_get_list_elem_owner(c, &lv);
                if (elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                if (elem_lin && !lv.type->is_linear_list) {
                    check_error(c, e->line, "list of linear type '%s' must be declared with 'linear [..]%s'", lv.type->base_name, lv.type->base_name);
                    return res;
                }
                if (elem_lin) {
                    if (vv.is_borrow_alias) {
                        int vo = vv.borrow_owner_slot;
                        if (vo >= 0) {
                            if (elem_owner >= 0 && elem_owner != vo) {
                                check_error(c, e->line,
                                            "cannot push element borrowed from '%s' into list whose elements are owned by '%s'",
                                            c->vars[vo].name, c->vars[elem_owner].name);
                            } else {
                                elem_owner = vo;
                            }
                        }
                    }
                    if (vv.is_linear) {
                        consume_val(c, &vv, fs, 0, NULL, e->line, "list_push()");
                    }
                }
                if (lv.type->is_linear_list) {
                    if (!av.is_linear) {
                        check_error(c, e->line, "list_push() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                    } else if (av.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, av.var_idx))) {
                        check_error(c, e->line, "argument 2 in call to 'list_push' must be borrowed from '%s'", c->vars[av.var_idx].name);
                    }
                    consume_val(c, &lv, fs, 0, NULL, e->line, "list_push()");
                }
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                TypeSym *rsym = ensure_list_result_type(c, lv.type);
                res.tsym = rsym;
                res.is_linear = lv.type->is_linear_list;
                if (lv.type->is_linear_list && av.var_idx >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = av.var_idx;
                    res.borrow_var_name = c->vars[av.var_idx].name;
                }
                if (elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, elem_owner, e->line);
                if (res.is_linear) c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_move") == 0) {
                if (e->u.call.arg_count != 3) {
                    check_error(c, e->line, "list_move() expects 3 arguments: (src_alloc, dst_alloc, list)");
                    return res;
                }
                ExprVal sav = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &sav, e->line, "list_move()", false, true);
                ExprVal dav = check_expr(c, e->u.call.args[1], fs);
                e->u.call.alloc_arg1_kind = check_allocator_arg(c, &dav, e->line, "list_move()", true, false);
                ExprVal lv = check_expr(c, e->u.call.args[2], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0 || !lv.type->is_linear_list) {
                    check_error(c, e->line, "list_move() argument 3 must be a 'linear [..]T' list");
                    return res;
                }
                int elem_owner = expr_get_list_elem_owner(c, &lv);
                if (elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                if (!sav.is_linear || !dav.is_linear) {
                    check_error(c, e->line, "list_move() on linear '[..]%s' requires linear allocators", lv.type->base_name);
                } else if (sav.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, sav.var_idx))) {
                    check_error(c, e->line, "argument 3 in call to 'list_move' must be borrowed from '%s'", c->vars[sav.var_idx].name);
                }
                consume_val(c, &lv, fs, 0, NULL, e->line, "list_move()");
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.tsym = ensure_list_move_result_type(c, lv.type);
                res.is_linear = true;
                if (dav.var_idx >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = dav.var_idx;
                    res.borrow_var_name = c->vars[dav.var_idx].name;
                }
                if (sav.var_idx >= 0 && (size_t)sav.var_idx < fs->count) {
                    expr_add_field_borrow_owner(c, &res, LIST_MOVE_SRC_OWNER_FIDX, sav.var_idx, fs->slots[sav.var_idx].version, e->line);
                }
                if (elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, elem_owner, e->line);
                c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_pop") == 0) {
                if (e->u.call.arg_count != 1) {
                    check_error(c, e->line, "list_pop() expects 1 argument: (list)");
                    return res;
                }
                ExprVal lv = check_expr(c, e->u.call.args[0], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0 || !lv.type->is_linear_list || !is_list_of_linear(c, lv.type)) {
                    check_error(c, e->line, "list_pop() expects a 'linear [..]T' list of linear elements");
                    return res;
                }
                int elem_owner = expr_get_list_elem_owner(c, &lv);
                if (elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                consume_val(c, &lv, fs, 0, NULL, e->line, "list_pop()");
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.tsym = ensure_list_pop_result_type(c, lv.type);
                res.is_linear = true;
                if (lv.is_borrow_alias && lv.borrow_owner_slot >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = lv.borrow_owner_slot;
                    res.borrow_var_name = lv.borrow_var_name;
                }
                if (elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, elem_owner, e->line);
                c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_take") == 0) {
                if (e->u.call.arg_count != 2) {
                    check_error(c, e->line, "list_take() expects 2 arguments: (list, index)");
                    return res;
                }
                ExprVal lv = check_expr(c, e->u.call.args[0], fs);
                check_expr(c, e->u.call.args[1], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0 || !lv.type->is_linear_list || !is_list_of_linear(c, lv.type)) {
                    check_error(c, e->line, "list_take() expects a 'linear [..]T' list of linear elements");
                    return res;
                }
                int elem_owner = expr_get_list_elem_owner(c, &lv);
                if (elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                consume_val(c, &lv, fs, 0, NULL, e->line, "list_take()");
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.tsym = ensure_list_pop_result_type(c, lv.type);
                res.is_linear = true;
                if (lv.is_borrow_alias && lv.borrow_owner_slot >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = lv.borrow_owner_slot;
                    res.borrow_var_name = lv.borrow_var_name;
                }
                if (elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, elem_owner, e->line);
                c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_copy") == 0) {
                if (e->u.call.arg_count != 2) {
                    check_error(c, e->line, "list_copy() expects 2 arguments: (dst_alloc, list)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_copy()", true, false);
                ExprVal lv = check_expr(c, e->u.call.args[1], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0) {
                    check_error(c, e->line, "list_copy() argument 2 must be a '[..]T' list");
                    return res;
                }
                if (lv.type->is_linear_list && !av.is_linear) {
                    check_error(c, e->line, "list_copy() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                }
                if (is_list_of_linear(c, lv.type)) {
                    check_error(c, e->line, "cannot copy list of linear type '%s' (use list_move in Phase 2b)", lv.type->base_name);
                    return res;
                }
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                TypeSym *rsym = ensure_list_result_type(c, lv.type);
                res.tsym = rsym;
                res.is_linear = lv.type->is_linear_list;
                if (lv.type->is_linear_list && av.var_idx >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = av.var_idx;
                    res.borrow_var_name = c->vars[av.var_idx].name;
                }
                if (res.is_linear) c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_release_with") == 0) {
                if (e->u.call.arg_count != 3) {
                    check_error(c, e->line, "list_release_with() expects 3 arguments: (alloc, list, drop_fn)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_release_with()", false, true);
                ExprVal lv = check_expr(c, e->u.call.args[1], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0 || !lv.type->is_linear_list || !is_list_of_linear(c, lv.type)) {
                    check_error(c, e->line, "list_release_with() argument 2 must be a 'linear [..]T' list of linear elements");
                    return res;
                }
                if (!av.is_linear) {
                    check_error(c, e->line, "list_release_with() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                } else if (av.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, av.var_idx))) {
                    check_error(c, e->line, "argument 2 in call to 'list_release_with' must be borrowed from '%s'", c->vars[av.var_idx].name);
                }
                consume_val(c, &lv, fs, 0, NULL, e->line, "list_release_with()");
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                return res;
            }
            if (strcmp(fname, "list_release") == 0) {
                if (e->u.call.arg_count != 2) {
                    check_error(c, e->line, "list_release() expects 2 arguments: (alloc, list)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_release()", false, true);
                ExprVal lv = check_expr(c, e->u.call.args[1], fs);
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0) {
                    check_error(c, e->line, "list_release() argument 2 must be a '[..]T' list");
                    return res;
                }
                int rel_elem_owner = expr_get_list_elem_owner(c, &lv);
                if (rel_elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    rel_elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                if (lv.type->is_linear_list) {
                    if (!av.is_linear) {
                        check_error(c, e->line, "list_release() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                    } else if (av.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, av.var_idx))) {
                        check_error(c, e->line, "argument 2 in call to 'list_release' must be borrowed from '%s'", c->vars[av.var_idx].name);
                    }
                    consume_val(c, &lv, fs, 0, NULL, e->line, "list_release()");
                }
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                if (lv.type->is_linear_list && is_list_of_linear(c, lv.type)) {
                    res.tsym = ensure_list_release_result_type(c, lv.type);
                    res.is_linear = true;
                    if (av.var_idx >= 0) {
                        res.is_borrow_alias = true;
                        res.borrow_from_borrow = true;
                        res.borrow_owner_slot = av.var_idx;
                        res.borrow_var_name = c->vars[av.var_idx].name;
                    }
                    if (rel_elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, rel_elem_owner, e->line);
                    c->called_choice_fn = true;
                }
                return res;
            }
            if (strcmp(fname, "list_reserve") == 0) {
                if (e->u.call.arg_count != 3) {
                    check_error(c, e->line, "list_reserve() expects 3 arguments: (alloc, list, min_cap)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_reserve()", true, false);
                bool is_ptr_reserve = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                ExprVal lv = check_expr(c, is_ptr_reserve ? e->u.call.args[1]->u.unary.operand : e->u.call.args[1], fs);
                check_expr(c, e->u.call.args[2], fs);
                if (is_ptr_reserve) {
                    if (!lv.type || !lv.type->is_list) {
                        check_error(c, e->line, "list_reserve() argument 2 pointer must point to a non-linear '[..]T' list");
                        return res;
                    }
                    if (lv.type->is_linear_list) {
                        check_error(c, e->line, "cannot use '&list' in-place reserve on a linear '[..]T' list (pass by value)");
                        return res;
                    }
                    char mbuf[128];
                    ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                    e->u.call.resolved_slice_type = ce_strdup(mbuf);
                    TypeRef *bt = (TypeRef *)calloc(1, sizeof(TypeRef));
                    bt->base_name = ce_strdup("bool");
                    res.type = bt;
                    return res;
                }
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0) {
                    check_error(c, e->line, "list_reserve() argument 2 must be a '[..]T' list");
                    return res;
                }
                int rsv_elem_owner = expr_get_list_elem_owner(c, &lv);
                if (rsv_elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    rsv_elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                if (lv.type->is_linear_list) {
                    if (!av.is_linear) {
                        check_error(c, e->line, "list_reserve() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                    } else if (av.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, av.var_idx))) {
                        check_error(c, e->line, "argument 2 in call to 'list_reserve' must be borrowed from '%s'", c->vars[av.var_idx].name);
                    }
                    consume_val(c, &lv, fs, 0, NULL, e->line, "list_reserve()");
                }
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                TypeSym *rsym = is_list_of_linear(c, lv.type)
                                ? ensure_list_move_result_type(c, lv.type)
                                : ensure_list_result_type(c, lv.type);
                res.tsym = rsym;
                res.is_linear = lv.type->is_linear_list;
                if (lv.type->is_linear_list && av.var_idx >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = av.var_idx;
                    res.borrow_var_name = c->vars[av.var_idx].name;
                }
                if (rsv_elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, rsv_elem_owner, e->line);
                if (res.is_linear) c->called_choice_fn = true;
                return res;
            }
            if (strcmp(fname, "list_try_compact") == 0) {
                if (e->u.call.arg_count != 2) {
                    check_error(c, e->line, "list_try_compact() expects 2 arguments: (alloc, list)");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                e->u.call.alloc_arg0_kind = check_allocator_arg(c, &av, e->line, "list_try_compact()", true, true);
                bool is_ptr_compact = (e->u.call.args[1]->kind == EXPR_UNARY && e->u.call.args[1]->u.unary.op == TOK_AMP);
                ExprVal lv = check_expr(c, is_ptr_compact ? e->u.call.args[1]->u.unary.operand : e->u.call.args[1], fs);
                if (is_ptr_compact) {
                    if (!lv.type || !lv.type->is_list) {
                        check_error(c, e->line, "list_try_compact() argument 2 pointer must point to a non-linear '[..]T' list");
                        return res;
                    }
                    if (lv.type->is_linear_list) {
                        check_error(c, e->line, "cannot use '&list' in-place try_compact on a linear '[..]T' list (pass by value)");
                        return res;
                    }
                    char mbuf[128];
                    ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                    e->u.call.resolved_slice_type = ce_strdup(mbuf);
                    TypeRef *bt = (TypeRef *)calloc(1, sizeof(TypeRef));
                    bt->base_name = ce_strdup("bool");
                    res.type = bt;
                    return res;
                }
                if (!lv.type || !lv.type->is_list || lv.type->pointer_depth > 0) {
                    check_error(c, e->line, "list_try_compact() argument 2 must be a '[..]T' list");
                    return res;
                }
                int cmp_elem_owner = expr_get_list_elem_owner(c, &lv);
                if (cmp_elem_owner < 0 && lv.var_idx >= 0 && (size_t)lv.var_idx < fs->count) {
                    cmp_elem_owner = slot_get_list_elem_owner(c, &fs->slots[lv.var_idx]);
                }
                if (lv.type->is_linear_list) {
                    if (!av.is_linear) {
                        check_error(c, e->line, "list_try_compact() on linear '[..]%s' requires a linear allocator", lv.type->base_name);
                    } else if (av.var_idx >= 0 && (!lv.is_borrow_alias || !expr_has_borrow_owner(c, &lv, av.var_idx))) {
                        check_error(c, e->line, "argument 2 in call to 'list_try_compact' must be borrowed from '%s'", c->vars[av.var_idx].name);
                    }
                    consume_val(c, &lv, fs, 0, NULL, e->line, "list_try_compact()");
                }
                char mbuf[128];
                ce_list_mangle(lv.type, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.type = lv.type;
                res.is_linear = lv.type->is_linear_list;
                if (lv.type->is_linear_list && av.var_idx >= 0) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = true;
                    res.borrow_owner_slot = av.var_idx;
                    res.borrow_var_name = c->vars[av.var_idx].name;
                }
                if (cmp_elem_owner >= 0) expr_set_list_elem_owner(c, &res, fs, cmp_elem_owner, e->line);
                return res;
            }
            /* Built-in span/slice constructors: span_str("..."), span_from(ptr, len), span_array(arr) */
            if (strcmp(fname, "span_str") == 0) {
                if (e->u.call.arg_count != 1 || e->u.call.args[0]->kind != EXPR_STR) {
                    check_error(c, e->line, "span_str() expects a single string literal argument");
                }
                TypeRef *st = (TypeRef *)calloc(1, sizeof(TypeRef));
                st->base_name = ce_strdup("char");
                st->is_const = true;
                st->is_slice = true;
                char mbuf[128];
                ce_slice_mangle(st, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.type = st;
                return res;
            }
            if (strcmp(fname, "span_array") == 0) {
                if (e->u.call.arg_count != 1) {
                    check_error(c, e->line, "span_array() expects 1 array argument");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                if (av.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (!av.type || !av.type->is_array) {
                    check_error(c, e->line, "span_array() argument must be a fixed-size C array");
                    return res;
                }
                TypeRef *st = typeref_clone(av.type);
                st->is_array = false;
                st->is_slice = true;
                char mbuf[128];
                ce_slice_mangle(st, mbuf, sizeof(mbuf));
                e->u.call.resolved_slice_type = ce_strdup(mbuf);
                res.type = st;
                if (av.var_idx >= 0) {
                    res.slice_prov = slice_prov_full(av.var_idx + 1);
                } else if (e->u.call.args[0]->kind == EXPR_IDENT) {
                    int gidx = find_global_idx(c, e->u.call.args[0]->u.lit);
                    if (gidx >= 0) res.slice_prov = slice_prov_full(-(gidx + 1));
                }
                return res;
            }
            if (strcmp(fname, "span_from") == 0) {
                if (e->u.call.arg_count != 2) {
                    check_error(c, e->line, "span_from() expects 2 arguments (ptr, len)");
                    return res;
                }
                ExprVal pv = check_expr(c, e->u.call.args[0], fs);
                ExprVal lv = check_expr(c, e->u.call.args[1], fs);
                if (pv.is_cloned || lv.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (pv.is_borrow_alias) {
                    res.is_borrow_alias = true;
                    res.borrow_from_borrow = pv.borrow_from_borrow;
                    res.borrow_owner_slot = pv.borrow_owner_slot;
                    res.borrow_var_name = pv.borrow_var_name;
                }
                if (pv.type && pv.type->pointer_depth > 0) {
                    TypeRef *st = typeref_clone(pv.type);
                    st->pointer_depth--;
                    st->is_slice = true;
                    char mbuf[128];
                    ce_slice_mangle(st, mbuf, sizeof(mbuf));
                    e->u.call.resolved_slice_type = ce_strdup(mbuf);
                    res.type = st;
                } else {
                    /* Fallback for string literal or raw pointer expression */
                    TypeRef *st = (TypeRef *)calloc(1, sizeof(TypeRef));
                    st->base_name = ce_strdup("char");
                    st->is_const = (e->u.call.args[0]->kind == EXPR_STR);
                    st->is_slice = true;
                    char mbuf[128];
                    ce_slice_mangle(st, mbuf, sizeof(mbuf));
                    e->u.call.resolved_slice_type = ce_strdup(mbuf);
                    res.type = st;
                }
                return res;
            }
            if (strcmp(fname, "va_start") == 0 || strcmp(fname, "va_end") == 0 || strcmp(fname, "va_copy") == 0) {
                for (size_t i = 0; i < e->u.call.arg_count; i++) {
                    ExprVal av = check_expr(c, e->u.call.args[i], fs);
                    if (av.is_cloned) {
                        check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                    }
                }
                return res;
            }

            if (strcmp(fname, "clone") == 0) {
                if (e->u.call.arg_count != 1) {
                    check_error(c, e->line, "clone() expects 1 argument");
                    return res;
                }
                ExprVal av = check_expr(c, e->u.call.args[0], fs);
                if (av.is_linear) {
                    check_error(c, e->line, "cannot clone() linear value directly (use a pointer/scalar member of an owned linear variable)");
                    return res;
                }
                if (av.is_borrow_alias && av.borrow_from_borrow) {
                    check_error(c, e->line, "cannot clone() from borrowed '%s'",
                                av.borrow_var_name ? av.borrow_var_name : "?");
                    return res;
                }
                if (av.is_borrow_alias && av.borrow_owner_slot >= 0 &&
                    (size_t)av.borrow_owner_slot < fs->count) {
                    if (fs->slots[av.borrow_owner_slot].clone_pending_line == 0) {
                        fs->slots[av.borrow_owner_slot].clone_pending_line = e->line;
                    }
                }
                res = av;
                res.is_borrow_alias = false;
                res.borrow_from_borrow = false;
                res.borrow_owner_slot = -1;
                res.borrow_var_name = NULL;
                res.is_cloned = true;
                return res;
            }

            FuncSym *fsym = find_func(c, fname);
            if (!fsym) {
                /* Allow calling a local/param/global function pointer variable */
                int vidx = find_var_slot(c, fname);
                bool is_fp = (vidx >= 0 && c->vars[vidx].type &&
                              (c->vars[vidx].type->is_fn_ptr ||
                               (c->vars[vidx].tsym && c->vars[vidx].tsym->kind == TSYM_TYPEDEF &&
                                c->vars[vidx].tsym->decl && c->vars[vidx].tsym->decl->u.typedef_d.target->is_fn_ptr)));
                if (!is_fp && vidx < 0) {
                    int gidx = find_global_idx(c, fname);
                    if (gidx >= 0 && c->globals[gidx].type) {
                        const TypeRef *gt = c->globals[gidx].type;
                        if (gt->is_fn_ptr) {
                            is_fp = true;
                        } else {
                            TypeSym *gts = find_type(c, gt->base_name);
                            if (gts && gts->kind == TSYM_TYPEDEF && gts->decl &&
                                gts->decl->u.typedef_d.target->is_fn_ptr) {
                                is_fp = true;
                            }
                        }
                    }
                }
                if (is_fp) {
                    for (size_t i = 0; i < e->u.call.arg_count; i++) {
                        check_expr(c, e->u.call.args[i], fs);
                    }
                    return res;
                }
                check_error(c, e->line,
                            "call to undeclared function '%s' (declare it or add an 'extern' prototype)",
                            fname);
                for (size_t i = 0; i < e->u.call.arg_count; i++) {
                    check_expr(c, e->u.call.args[i], fs);
                }
                return res;
            }

            Decl *fd = fsym->decl;
            size_t pcount = fd->u.func_d.param_count;
            if (!fd->u.func_d.is_variadic && e->u.call.arg_count != pcount) {
                check_error(c, e->line, "function '%s' expects %zu argument(s), got %zu",
                            fname, pcount, e->u.call.arg_count);
            } else if (fd->u.func_d.is_variadic && e->u.call.arg_count < pcount) {
                check_error(c, e->line, "function '%s' expects at least %zu argument(s), got %zu",
                            fname, pcount, e->u.call.arg_count);
            }

            StateSubst call_subst = {0};
            int borrowed_owners[64];
            const char *borrowed_names[64];
            size_t borrowed_count = 0;
            int borrow_ret_arg_slot = -1;
            int call_arg_slots[64];
            int consumed_dep_owner = -1;
            SliceProv slice_args[64];
            bool slice_is_mut[64];
            bool slice_is_restrict[64];
            size_t slice_arg_idx[64];
            size_t slice_arg_count = 0;

            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                Expr *arg = e->u.call.args[i];
                /* Don't pre-error on ident if we'll report double-consume with param context */
                ExprVal av = {0};
                av.var_idx = -1;
                av.field_idx = -1;
                if (arg->kind == EXPR_IDENT) {
                    int idx = find_var_slot(c, arg->u.lit);
                    if (idx >= 0) {
                        VarSlot *v = &c->vars[idx];
                        av.type = v->type;
                        av.tsym = v->tsym;
                        av.is_linear = v->is_linear;
                        av.var_idx = idx;
                        av.subst = v->subst;
                        av.slice_prov = fs->slots[idx].slice_prov;
                        if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                            check_borrow_alias_liveness(c, idx, fs, e->line);
                            av.is_borrow_alias = true;
                            expr_copy_borrow_owners_from_slot(c, &av, &fs->slots[idx], e->line);
                            av.borrow_var_name = v->name;
                        }
                        if (fs->slots[idx].status == VSTATE_LIVE) {
                            av.state_mask = fs->slots[idx].state_mask;
                        }
                    }
                } else {
                    av = check_expr(c, arg, fs);
                }

                if (av.is_cloned) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }

                if (fd->u.func_d.borrow_param_idx >= 0 && i == (size_t)fd->u.func_d.borrow_param_idx) {
                    borrow_ret_arg_slot = av.var_idx;
                }
                if (i < 64) call_arg_slots[i] = av.var_idx;

                if (av.is_borrow_alias && av.borrow_owner_slot >= 0 &&
                    (size_t)av.borrow_owner_slot < fs->count &&
                    fs->slots[av.borrow_owner_slot].status == VSTATE_LIVE &&
                    borrowed_count < 64) {
                    borrowed_owners[borrowed_count] = av.borrow_owner_slot;
                    borrowed_names[borrowed_count] = av.borrow_var_name ? av.borrow_var_name : "?";
                    borrowed_count++;
                }

                if (av.type && av.type->is_slice && av.slice_prov.root_id != 0 && slice_arg_count < 64) {
                    bool is_mut = !av.type->is_const;
                    bool is_rest = false;
                    if (i < pcount && fd->u.func_d.params[i].type && fd->u.func_d.params[i].type->is_slice) {
                        is_mut = !fd->u.func_d.params[i].type->is_const;
                        is_rest = fd->u.func_d.params[i].is_restrict;
                    }
                    slice_args[slice_arg_count] = av.slice_prov;
                    slice_is_mut[slice_arg_count] = is_mut;
                    slice_is_restrict[slice_arg_count] = is_rest;
                    slice_arg_idx[slice_arg_count] = i + 1;
                    slice_arg_count++;
                }

                if (i < pcount) {
                    ParamDecl *pd = &fd->u.func_d.params[i];
                    TypeSym *pts = find_type(c, pd->type->base_name);
                    uint64_t pmask = resolve_state_mask(c, pd->type, pts, pd->line);
                    bool p_linear = is_type_linear(c, pd->type, false);

                    /* Bind any state variable (e.g. Arena<S>) from the caller's argument */
                    if ((pmask & STATE_VAR_MASK) != 0 && av.state_mask != 0) {
                        for (int v = 0; v < 26; v++) {
                            uint64_t vbit = 1ULL << (STATE_VAR_BASE_BIT + v);
                            if (pmask & vbit) {
                                if (call_subst.bound[v] == 0) {
                                    call_subst.bound[v] = av.state_mask;
                                    call_subst.has_any = true;
                                }
                            }
                        }
                        pmask = subst_state_mask(pmask, &call_subst);
                    }

                    if (p_linear || av.is_linear) {
                        char what[128];
                        snprintf(what, sizeof(what), "call to '%s'", fname);
                        if (pd->is_borrow) {
                            check_borrow_arg(c, &av, fs, pmask, pts, e->line, what);
                            if (av.var_idx >= 0 && fs->slots[av.var_idx].status == VSTATE_LIVE && borrowed_count < 64) {
                                borrowed_owners[borrowed_count] = av.var_idx;
                                borrowed_names[borrowed_count] = c->vars[av.var_idx].name;
                                borrowed_count++;
                            }
                        } else {
                            if (pd->borrow_owner) {
                                int expected_owner_slot = -1;
                                for (size_t pk = 0; pk < pcount && pk < 64; pk++) {
                                    if (fd->u.func_d.params[pk].name &&
                                        strcmp(fd->u.func_d.params[pk].name, pd->borrow_owner) == 0) {
                                        if (pk <= i) expected_owner_slot = call_arg_slots[pk];
                                        break;
                                    }
                                }
                                if (expected_owner_slot >= 0 &&
                                    (!av.is_borrow_alias || !expr_has_borrow_owner(c, &av, expected_owner_slot))) {
                                    check_error(c, e->line,
                                                "argument %zu in call to '%s' must be borrowed from '%s'",
                                                i + 1, fname, c->vars[expected_owner_slot].name);
                                }
                            }
                            if (av.is_borrow_alias && av.borrow_owner_slot >= 0) {
                                if (consumed_dep_owner < 0) {
                                    consumed_dep_owner = av.borrow_owner_slot;
                                } else if (consumed_dep_owner != av.borrow_owner_slot) {
                                    check_error(c, e->line,
                                                "cannot mix dependent linear arguments from different owners ('%s' and '%s') in call to '%s'",
                                                c->vars[consumed_dep_owner].name,
                                                c->vars[av.borrow_owner_slot].name, fname);
                                }
                            }
                            consume_val(c, &av, fs, pmask, pts, e->line, what);
                            maybe_annotate_state_wrap(e->u.call.args[i], pts, pd->type, pmask, av.state_mask, av.type);
                        }
                    } else if (pmask != 0) {
                        char what[128];
                        snprintf(what, sizeof(what), "call to '%s'", fname);
                        check_non_linear_state(c, &av, fs, pmask, pts, e->line, what);
                        maybe_annotate_state_wrap(e->u.call.args[i], pts, pd->type, pmask, av.state_mask, av.type);
                    }
                } else if (av.is_linear) {
                    consume_val(c, &av, fs, 0, NULL, e->line, fname);
                }
            }

            for (size_t bi = 0; bi < borrowed_count; bi++) {
                int oslot = borrowed_owners[bi];
                if (oslot >= 0 && (size_t)oslot < fs->count && fs->slots[oslot].status != VSTATE_LIVE) {
                    check_error(c, e->line,
                                "cannot pass borrowed '%s' and consume its owner '%s' in the same call to '%s'",
                                borrowed_names[bi], c->vars[oslot].name, fname);
                }
            }

            for (size_t si = 0; si < slice_arg_count; si++) {
                for (size_t sj = si + 1; sj < slice_arg_count; sj++) {
                    if (slice_args[si].root_id == slice_args[sj].root_id &&
                        (slice_is_restrict[si] || slice_is_restrict[sj]) &&
                        (slice_is_mut[si] || slice_is_mut[sj]) &&
                        !slice_ranges_disjoint(slice_args[si], slice_args[sj])) {
                        check_error(c, e->line,
                                    "potential mutable slice aliasing on '%s' between arguments %zu and %zu in call to '%s' (restrict requires provably disjoint ranges)",
                                    slice_root_name(c, slice_args[si].root_id),
                                    slice_arg_idx[si], slice_arg_idx[sj], fname);
                    }
                }
            }

            res.type = fd->u.func_d.ret_type;
            res.tsym = find_type(c, fd->u.func_d.ret_type->base_name);
            res.is_linear = is_type_linear(c, fd->u.func_d.ret_type, fd->u.func_d.returns_linear);
            if (res.tsym && res.tsym->kind == TSYM_CHOICE && res.is_linear) {
                c->called_choice_fn = true;
            }
            res.state_mask = subst_state_mask(
                resolve_state_mask(c, fd->u.func_d.ret_type, res.tsym, fd->line),
                &call_subst);
            res.subst = call_subst;
            if (fd->u.func_d.borrow_param_idx >= 0 && borrow_ret_arg_slot >= 0) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = true;
                res.borrow_owner_slot = borrow_ret_arg_slot;
                res.borrow_var_name = c->vars[borrow_ret_arg_slot].name;
            } else if (consumed_dep_owner >= 0 && res.is_linear) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = true;
                res.borrow_owner_slot = consumed_dep_owner;
                res.borrow_var_name = c->vars[consumed_dep_owner].name;
            }
            return res;
        }

        case EXPR_MEMBER: {
            if (!e->u.member.is_arrow && e->u.member.obj->kind == EXPR_IDENT) {
                int idx = find_var_slot(c, e->u.member.obj->u.lit);
                if (idx >= 0 && c->vars[idx].tsym && c->vars[idx].tsym->kind == TSYM_STRUCT) {
                    VarSlot *v = &c->vars[idx];
                    if (is_encapsulated_external(v->tsym)) {
                        check_error(c, e->line,
                                    "cannot access private field '%s' of linear struct '%s' outside its defining module '%s'",
                                    e->u.member.member, v->tsym->name, v->tsym->decl->origin_file);
                        return res;
                    }
                    int fidx = struct_find_field(v->tsym, e->u.member.member);
                    if (fidx >= 0) {
                        FieldDecl *fd = &v->tsym->decl->u.struct_d.fields[fidx];
                        if (is_type_linear(c, fd->type, false)) {
                            TypeSym *fts = find_type(c, fd->type->base_name);
                            res.type = fd->type;
                            res.tsym = fts;
                            res.is_linear = true;
                            res.state_mask = resolve_state_mask(c, fd->type, fts, fd->line);
                            res.var_idx = idx;
                            res.field_idx = fidx;
                            if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                                check_borrow_alias_liveness(c, idx, fs, e->line);
                                res.is_borrow_alias = true;
                                res.borrow_from_borrow = true;
                                expr_extract_field_borrow_from_slot(c, &res, &fs->slots[idx], fidx, e->line);
                                res.borrow_var_name = v->name;
                            }
                            return res;
                        }
                    }
                }
            }
            ExprVal ov = check_expr(c, e->u.member.obj, fs);
            if (ov.is_linear && ov.var_idx >= 0 && ov.field_idx >= 0) {
                VarSlot *v = &c->vars[ov.var_idx];
                SlotState st = fs->slots[ov.var_idx];
                const char *fname = v->tsym->decl->u.struct_d.fields[ov.field_idx].name;
                uint64_t fbit = 1ULL << ov.field_idx;
                if (st.status == VSTATE_CONSUMED || (st.field_live_mask & fbit) == 0) {
                    check_error(c, e->line, "use of consumed linear field '%s.%s'", v->name, fname);
                } else if (st.status == VSTATE_UNINIT) {
                    check_error(c, e->line, "use of uninitialized linear field '%s.%s'", v->name, fname);
                }
            }
            if (ov.tsym && ov.tsym->kind == TSYM_STRUCT) {
                int fidx = struct_find_field(ov.tsym, e->u.member.member);
                if (fidx >= 0) {
                    FieldDecl *fd = &ov.tsym->decl->u.struct_d.fields[fidx];
                    if (typeref_is_explicit_union(ov.type)) {
                        e->u.member.obj->unwrap_state_val = true;
                    }
                    res.type = fd->type;
                    res.tsym = find_type(c, fd->type->base_name);
                    if (!e->u.member.is_arrow && (fd->type->pointer_depth > 0 || fd->type->is_slice)) {
                        if (ov.is_linear && ov.var_idx >= 0) {
                            res.is_borrow_alias = true;
                            res.borrow_from_borrow = c->vars[ov.var_idx].is_borrowed || slot_has_any_borrow_owner(&fs->slots[ov.var_idx]);
                            res.borrow_owner_slot = ov.var_idx;
                            res.borrow_var_name = c->vars[ov.var_idx].name;
                        } else if (ov.is_borrow_alias) {
                            res.is_borrow_alias = true;
                            res.borrow_from_borrow = ov.borrow_from_borrow;
                            res.borrow_owner_slot = ov.borrow_owner_slot;
                            res.borrow_var_name = ov.borrow_var_name;
                        }
                    }
                }
            } else if (!e->u.member.is_arrow && ov.type && (ov.type->is_slice || ov.type->is_list) &&
                       strcmp(e->u.member.member, "ptr") == 0 && ov.is_borrow_alias) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = ov.borrow_from_borrow;
                res.borrow_owner_slot = ov.borrow_owner_slot;
                res.borrow_var_name = ov.borrow_var_name;
            }
            return res;
        }

        case EXPR_INDEX: {
            ExprVal ov = check_expr(c, e->u.index.obj, fs);
            check_expr(c, e->u.index.index, fs);
            if (ov.type && (ov.type->is_slice || ov.type->is_list)) {
                e->u.index.is_slice_index = true;
            }
            if (ov.type && ov.type->is_list && is_list_of_linear(c, ov.type)) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = true;
                res.borrow_var_name = ov.type->base_name;
            }
            if (ov.tsym && ov.type &&
                ((ov.type->pointer_depth == 1 && !ov.type->is_array && !ov.type->is_slice && !ov.type->is_list) ||
                 (ov.type->pointer_depth == 0 && (ov.type->is_array || ov.type->is_slice || ov.type->is_list)))) {
                res.tsym = ov.tsym;
            }
            return res;
        }

        case EXPR_SLICE_OP: {
            ExprVal ov = check_expr(c, e->u.slice_op.obj, fs);
            if (e->u.slice_op.start) check_expr(c, e->u.slice_op.start, fs);
            if (e->u.slice_op.end) check_expr(c, e->u.slice_op.end, fs);
            if (!ov.type || (!ov.type->is_slice && !ov.type->is_list)) {
                check_error(c, e->line, "sub-slice '[a..b]' requires a slice or list operand");
                return res;
            }
            if (ov.type->is_list && is_list_of_linear(c, ov.type)) {
                check_error(c, e->line, "cannot slice list of linear type '%s'", ov.type->base_name);
                return res;
            }
            TypeRef *st = ov.type;
            if (ov.type->is_list) {
                st = (TypeRef *)calloc(1, sizeof(TypeRef));
                st->base_name = ce_strdup(ov.type->base_name);
                st->is_const = ov.type->is_const;
                st->is_volatile = ov.type->is_volatile;
                st->is_struct_kw = ov.type->is_struct_kw;
                st->elem_ptr_depth = ov.type->elem_ptr_depth;
                st->is_slice = true;
            }
            char mbuf[128];
            ce_slice_mangle(st, mbuf, sizeof(mbuf));
            e->u.slice_op.resolved_slice_type = ce_strdup(mbuf);
            res.type = st;
            res.tsym = ov.tsym;
            res.is_borrow_alias = ov.is_borrow_alias;
            res.borrow_from_borrow = ov.borrow_from_borrow;
            res.borrow_owner_slot = ov.borrow_owner_slot;
            res.borrow_var_name = ov.borrow_var_name;
            res.slice_prov = compute_subslice_prov(c, ov.slice_prov, e->u.slice_op.start, e->u.slice_op.end);
            return res;
        }

        case EXPR_CAST: {
            ExprVal ov = check_expr(c, e->u.cast.operand, fs);
            res.type = e->u.cast.type;
            res.tsym = find_type(c, e->u.cast.type->base_name);
            res.is_borrow_alias = ov.is_borrow_alias;
            res.borrow_from_borrow = ov.borrow_from_borrow;
            res.borrow_owner_slot = ov.borrow_owner_slot;
            res.borrow_var_name = ov.borrow_var_name;
            res.is_cloned = ov.is_cloned;
            return res;
        }

        case EXPR_SIZEOF: {
            if (!e->u.sizeof_e.is_type) {
                check_expr(c, e->u.sizeof_e.operand, fs);
            }
            return res;
        }

        case EXPR_VA_ARG: {
            check_expr(c, e->u.va_arg_e.ap, fs);
            res.type = e->u.va_arg_e.type;
            res.tsym = e->u.va_arg_e.type ? find_type(c, e->u.va_arg_e.type->base_name) : NULL;
            return res;
        }

        case EXPR_STRUCT_LIT: {
            TypeSym *ts = e->u.struct_lit.type ? find_type(c, e->u.struct_lit.type->base_name) : NULL;
            bool struct_is_lin = e->u.struct_lit.type ? is_type_linear(c, e->u.struct_lit.type, false) : false;
            bool has_cloned = false;
            int lit_borrow_owner = -1;
            bool lit_borrow_from_borrow = false;
            const char *lit_borrow_name = NULL;
            expand_compact_struct_inits(ts, e->u.struct_lit.inits, e->u.struct_lit.init_count);
            if (is_encapsulated_external(ts)) {
                check_error(c, e->line,
                            "cannot construct linear struct '%s' outside its defining module '%s'",
                            ts->name, ts->decl->origin_file);
            }
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++) {
                ExprVal fv = check_expr(c, e->u.struct_lit.inits[i].value, fs);
                if (fv.is_cloned) {
                    if (e->u.struct_lit.type) {
                        if (!struct_is_lin) {
                            check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                        }
                    } else {
                        has_cloned = true;
                    }
                }
                if (fv.is_borrow_alias) {
                    if ((!e->u.struct_lit.type || struct_is_lin) && expr_has_any_borrow_owner(&fv)) {
                        int fidx = (int)i;
                        if (ts && e->u.struct_lit.inits[i].field_name) {
                            int found = struct_find_field(ts, e->u.struct_lit.inits[i].field_name);
                            if (found >= 0) fidx = found;
                        }
                        if (lit_borrow_owner < 0) {
                            lit_borrow_owner = fv.borrow_owner_slot >= 0 ? fv.borrow_owner_slot : 0;
                            lit_borrow_from_borrow = fv.borrow_from_borrow;
                            lit_borrow_name = fv.borrow_var_name;
                        }
                        if (fv.borrow_owner_slot >= 0 && (size_t)fv.borrow_owner_slot < fs->count) {
                            expr_add_field_borrow_owner(c, &res, fidx, fv.borrow_owner_slot, fs->slots[fv.borrow_owner_slot].version, e->line);
                        }
                        if (fv.field_borrow_id > 0 && (size_t)(fv.field_borrow_id - 1) < c->field_borrow_count) {
                            const FieldBorrowList *fl = &c->field_borrows[fv.field_borrow_id - 1];
                            for (int k = 0; k < fl->count; k++) {
                                int os = fl->entries[k].owner_slot;
                                if (os >= 0 && (size_t)os < fs->count) {
                                    expr_add_field_borrow_owner(c, &res, fidx, os, fs->slots[os].version, e->line);
                                }
                            }
                        }
                    } else {
                        check_error(c, e->line, "cannot store borrowed variable '%s' in struct literal (borrowed aliases cannot escape)",
                                    fv.borrow_var_name ? fv.borrow_var_name : "?");
                    }
                }
                if (fv.is_linear) {
                    if (e->u.struct_lit.inits[i].value) {
                        e->u.struct_lit.inits[i].value->resolved_state_mask = fv.state_mask;
                    }
                    FieldDecl *target_fd = NULL;
                    if (ts && ts->kind == TSYM_STRUCT && ts->decl) {
                        if (e->u.struct_lit.inits[i].field_name) {
                            int found = struct_find_field(ts, e->u.struct_lit.inits[i].field_name);
                            if (found >= 0) target_fd = &ts->decl->u.struct_d.fields[found];
                        } else if (i < ts->decl->u.struct_d.field_count) {
                            target_fd = &ts->decl->u.struct_d.fields[i];
                        }
                    }
                    if (target_fd) {
                        TypeSym *fts = find_type(c, target_fd->type->base_name);
                        uint64_t fmask = resolve_state_mask(c, target_fd->type, fts, target_fd->line);
                        consume_val(c, &fv, fs, fmask, fts, e->line, "struct initializer");
                        maybe_annotate_state_wrap(e->u.struct_lit.inits[i].value, fts, target_fd->type, fmask, fv.state_mask, fv.type);
                    } else {
                        consume_val(c, &fv, fs, 0, NULL, e->line, "struct initializer");
                    }
                }
            }
            if (e->u.struct_lit.type) {
                res.type = e->u.struct_lit.type;
                res.tsym = ts;
                res.is_linear = struct_is_lin;
                res.state_mask = e->u.struct_lit.type->has_state_args
                    ? resolve_state_mask(c, e->u.struct_lit.type, ts, e->line)
                    : 0;
            } else {
                res.is_cloned = has_cloned;
            }
            if (lit_borrow_owner >= 0) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = lit_borrow_from_borrow;
                if (!res.borrow_var_name) res.borrow_var_name = lit_borrow_name ? lit_borrow_name : c->vars[lit_borrow_owner].name;
                expr_collapse_single_owner(c, &res);
            }
            return res;
        }

        case EXPR_CHOICE_LIT: {
            const char *cname = e->u.choice_lit.choice_name;
            if (!cname && c->cur_func && c->cur_func->u.func_d.ret_type) {
                cname = c->cur_func->u.func_d.ret_type->base_name;
            }
            TypeSym *cs = find_type(c, cname);
            if (!cs || cs->kind != TSYM_CHOICE) {
                check_error(c, e->line, "unknown choice type '%s'", cname ? cname : "<none>");
                return res;
            }
            if (!e->u.choice_lit.choice_name) {
                e->u.choice_lit.choice_name = ce_strdup(cs->name);
            }
            Decl *cd = cs->decl;
            VariantDecl *vd = NULL;
            for (size_t i = 0; i < cd->u.choice_d.variant_count; i++) {
                if (strcmp(cd->u.choice_d.variants[i].name, e->u.choice_lit.variant_name) == 0) {
                    vd = &cd->u.choice_d.variants[i];
                    break;
                }
            }
            if (!vd) {
                check_error(c, e->line, "unknown variant '%s' in choice '%s'",
                            e->u.choice_lit.variant_name, cs->name);
                return res;
            }
            int lit_borrow_owner = -1;
            bool lit_borrow_from_borrow = false;
            const char *lit_borrow_name = NULL;
            for (size_t i = 0; i < e->u.choice_lit.init_count; i++) {
                FieldInit *fi = &e->u.choice_lit.inits[i];
                FieldDecl *target_fd = NULL;
                if (fi->field_name) {
                    for (size_t j = 0; j < vd->field_count; j++) {
                        if (strcmp(vd->fields[j].name, fi->field_name) == 0) {
                            target_fd = &vd->fields[j];
                            break;
                        }
                    }
                    if (!target_fd) {
                        check_error(c, e->line, "unknown field '%s' in %s::%s",
                                    fi->field_name, cs->name, vd->name);
                    }
                } else if (i < vd->field_count) {
                    target_fd = &vd->fields[i];
                    if (cs->decl->u.choice_d.is_compact) {
                        fi->field_name = target_fd->name;
                    }
                }

                ExprVal fv = {0};
                fv.var_idx = -1;
                fv.field_idx = -1;
                if (fi->value->kind == EXPR_IDENT) {
                    int idx = find_var_slot(c, fi->value->u.lit);
                    if (idx >= 0) {
                        VarSlot *v = &c->vars[idx];
                        fv.type = v->type;
                        fv.tsym = v->tsym;
                        fv.is_linear = v->is_linear;
                        fv.var_idx = idx;
                        if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                            check_borrow_alias_liveness(c, idx, fs, e->line);
                            fv.is_borrow_alias = true;
                            fv.borrow_from_borrow = true;
                            expr_copy_borrow_owners_from_slot(c, &fv, &fs->slots[idx], e->line);
                            fv.borrow_var_name = v->name;
                        }
                        if (fs->slots[idx].status == VSTATE_LIVE) fv.state_mask = fs->slots[idx].state_mask;
                    }
                } else {
                    fv = check_expr(c, fi->value, fs);
                }

                if (fv.is_cloned && !cs->is_linear) {
                    check_error(c, e->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (fv.is_borrow_alias) {
                    bool field_accepts_borrow = cs->is_linear && target_fd &&
                                                (is_type_linear(c, target_fd->type, false) || target_fd->is_borrow);
                    if (field_accepts_borrow && expr_has_any_borrow_owner(&fv)) {
                        if (lit_borrow_owner < 0) {
                            lit_borrow_owner = fv.borrow_owner_slot >= 0 ? fv.borrow_owner_slot : 0;
                            lit_borrow_from_borrow = fv.borrow_from_borrow;
                            lit_borrow_name = fv.borrow_var_name;
                        }
                        expr_copy_borrow_owners_from_expr(c, &res, &fv, e->line);
                    } else {
                        check_error(c, e->line, "cannot store borrowed variable '%s' in choice literal (borrowed aliases cannot escape)",
                                    fv.borrow_var_name ? fv.borrow_var_name : "?");
                    }
                }

                if (target_fd) {
                    TypeSym *fts = find_type(c, target_fd->type->base_name);
                    uint64_t fmask = resolve_state_mask(c, target_fd->type, fts, target_fd->line);
                    if (is_type_linear(c, target_fd->type, false) || fv.is_linear) {
                        char what[128];
                        snprintf(what, sizeof(what), "%s::%s.%s", cs->name, vd->name, target_fd->name);
                        consume_val(c, &fv, fs, fmask, fts, e->line, what);
                        maybe_annotate_state_wrap(e->u.choice_lit.inits[i].value, fts, target_fd->type, fmask, fv.state_mask, fv.type);
                    }
                }
            }
            res.tsym = cs;
            res.is_linear = cs->is_linear;
            if (lit_borrow_owner >= 0) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = lit_borrow_from_borrow;
                if (!res.borrow_var_name) res.borrow_var_name = lit_borrow_name ? lit_borrow_name : c->vars[lit_borrow_owner].name;
                expr_collapse_single_owner(c, &res);
            }
            return res;
        }

        case EXPR_TRANSITION: {
            TypeSym *new_ts = find_type(c, e->u.transition.new_type->base_name);
            if (!new_ts) {
                check_error(c, e->line, "unknown target type '%s' in transition()",
                            e->u.transition.new_type->base_name);
                return res;
            }
            if (is_encapsulated_external(new_ts)) {
                check_error(c, e->line,
                            "cannot call transition() on linear struct '%s' outside its defining module '%s'",
                            new_ts->name, new_ts->decl->origin_file);
            }
            uint64_t new_mask = resolve_state_mask(c, e->u.transition.new_type, new_ts, e->line);

            ExprVal tv = {0};
            tv.var_idx = -1;
            tv.field_idx = -1;
            if (e->u.transition.target->kind == EXPR_IDENT) {
                int idx = find_var_slot(c, e->u.transition.target->u.lit);
                if (idx >= 0) {
                    VarSlot *v = &c->vars[idx];
                    tv.type = v->type;
                    tv.tsym = v->tsym;
                    tv.is_linear = v->is_linear;
                    tv.var_idx = idx;
                    if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                        check_borrow_alias_liveness(c, idx, fs, e->line);
                        tv.is_borrow_alias = true;
                        tv.borrow_from_borrow = true;
                        expr_copy_borrow_owners_from_slot(c, &tv, &fs->slots[idx], e->line);
                        tv.borrow_var_name = v->name;
                    }
                    if (fs->slots[idx].status == VSTATE_LIVE) tv.state_mask = fs->slots[idx].state_mask;
                }
            } else {
                tv = check_expr(c, e->u.transition.target, fs);
            }

            if (tv.tsym != new_ts) {
                check_error(c, e->line, "transition() target type mismatch (expected '%s')", new_ts->name);
            }
            consume_val(c, &tv, fs, 0, new_ts, e->line, "transition()");

            res.type = e->u.transition.new_type;
            res.tsym = new_ts;
            res.is_linear = new_ts->is_linear;
            res.state_mask = new_mask;
            if (tv.is_borrow_alias) {
                res.is_borrow_alias = true;
                res.borrow_from_borrow = tv.borrow_from_borrow;
                expr_copy_borrow_owners_from_expr(c, &res, &tv, e->line);
                res.borrow_var_name = tv.borrow_var_name;
            }
            return res;
        }
    }
    return res;
}

/* =========================================================================
 * Statement Checking
 * ========================================================================= */
static void check_stmt(Checker *c, Stmt *s, FlowState *fs);

static VariantDecl *match_choice_variant(Decl *cd, SwitchCase *sc) {
    const char *vname = sc->variant_name;
    if (!vname && sc->case_expr && sc->case_expr->kind == EXPR_IDENT) {
        vname = sc->case_expr->u.lit;
    }
    if (!vname) return NULL;

    /* 1. Direct match: Ok */
    for (size_t i = 0; i < cd->u.choice_d.variant_count; i++) {
        if (strcmp(cd->u.choice_d.variants[i].name, vname) == 0) {
            return &cd->u.choice_d.variants[i];
        }
    }
    /* 2. Long-form underscore match: WriteResult_Ok */
    size_t clen = strlen(cd->u.choice_d.name);
    if (strncmp(vname, cd->u.choice_d.name, clen) == 0 && vname[clen] == '_') {
        const char *short_v = vname + clen + 1;
        for (size_t i = 0; i < cd->u.choice_d.variant_count; i++) {
            if (strcmp(cd->u.choice_d.variants[i].name, short_v) == 0) {
                return &cd->u.choice_d.variants[i];
            }
        }
    }
    return NULL;
}

static void check_choice_switch(Checker *c, Stmt *s, ExprVal *sv, FlowState *fs) {
    TypeSym *cs = sv->tsym;
    Decl *cd = cs->decl;
    s->u.switch_s.is_choice_switch = true;
    s->u.switch_s.resolved_choice = ce_strdup(cs->name);

    /* Consume scrutinee if linear */
    if (sv->is_linear) {
        consume_val(c, sv, fs, 0, cs, s->line, "switch");
    }

    size_t vcount = cd->u.choice_d.variant_count;
    bool *covered = (bool *)calloc(vcount ? vcount : 1, sizeof(bool));
    bool has_default = false;

    size_t outer_var_count = c->var_count;
    FlowState base_state = flow_clone(fs);

    FlowState *exit_states = NULL;
    size_t exit_count = 0;
    size_t exit_cap = 0;

    for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
        SwitchCase *sc = &s->u.switch_s.cases[i];
        FlowState cstate = flow_clone(&base_state);

        /* Push switch control context so 'break' exits this case cleanly */
        ControlCtx ctx = {0};
        ctx.loop_scope_depth = c->scope_depth + 1;
        ctx.is_switch = true;
        DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);

        c->scope_depth++;

        if (sc->is_default) {
            has_default = true;
        } else {
            if (sc->choice_name && strcmp(sc->choice_name, cs->name) != 0) {
                check_error(c, sc->line, "case qualifier '%s' does not match choice '%s'",
                            sc->choice_name, cs->name);
            }
            VariantDecl *vd = match_choice_variant(cd, sc);
            if (!vd) {
                check_error(c, sc->line, "unknown variant in switch on '%s'", cs->name);
            } else {
                size_t vidx = (size_t)(vd - cd->u.choice_d.variants);
                if (covered[vidx]) {
                    check_error(c, sc->line, "duplicate case '%s::%s'", cs->name, vd->name);
                }
                covered[vidx] = true;

                sc->is_choice_case = true;
                sc->resolved_choice_name = ce_strdup(cs->name);
                if (!sc->variant_name || strcmp(sc->variant_name, vd->name) != 0) {
                    sc->variant_name = ce_strdup(vd->name);
                }

                if (sc->binding_count != vd->field_count) {
                    check_error(c, sc->line, "case '%s::%s' expects %zu binding(s), got %zu",
                                cs->name, vd->name, vd->field_count, sc->binding_count);
                } else if (vd->field_count > 0) {
                    sc->binding_field_names = (char **)calloc(vd->field_count, sizeof(char *));
                    sc->binding_types = (TypeRef **)calloc(vd->field_count, sizeof(TypeRef *));
                    for (size_t b = 0; b < vd->field_count; b++) {
                        FieldDecl *fd = &vd->fields[b];
                        sc->binding_field_names[b] = ce_strdup(fd->name);
                        TypeRef *bty = typeref_clone(fd->type);
                        bool is_ref = (sc->binding_ref_kind && sc->binding_ref_kind[b] != 0);
                        if (is_ref) {
                            if (is_type_linear(c, fd->type, false) || fd->is_borrow) {
                                check_error(c, sc->line, "cannot bind linear or borrowed field '%s.%s' with '&' (bind it by value)", vd->name, fd->name);
                            }
                            if (bty->is_array) {
                                bty->is_array = false;
                                bty->array_size_expr = NULL;
                                sc->binding_ref_kind[b] = 2;
                            } else {
                                sc->binding_ref_kind[b] = 1;
                            }
                            bty->pointer_depth++;
                        }
                        sc->binding_types[b] = bty;

                        TypeSym *fts = find_type(c, bty->base_name);
                        uint64_t fmask = subst_state_mask(
                            resolve_state_mask(c, bty, fts, fd->line),
                            &sv->subst);
                        bool flin = is_type_linear(c, bty, false);
                        if (strcmp(sc->bindings[b], "_") == 0 && !flin) continue;
                        int bidx = add_var_slot(c, &cstate, sc->bindings[b], bty, flin, false,
                                                fmask, VSTATE_LIVE, fmask, sc->line);
                        if (expr_has_any_borrow_owner(sv) && (flin || fd->is_borrow)) {
                            slot_copy_borrow_owners_from_expr(c, &cstate.slots[bidx], &cstate, sv, sc->line);
                        }
                    }
                }
            }
        }

        for (size_t j = 0; j < sc->stmt_count; j++) {
            check_stmt(c, sc->stmts[j], &cstate);
        }

        /* Pop case scope: any case-local linear vars must be consumed */
        pop_scope(c, &cstate, sc->line, "end of switch case");

        ControlCtx popped = c->ctx_stack[--c->ctx_count];
        for (size_t b = 0; b < popped.break_count; b++) {
            DA_PUSH(exit_states, exit_count, exit_cap, popped.break_states[b]);
        }
        free(popped.break_states);
        free(popped.cont_states);

        if (!cstate.terminated) {
            DA_PUSH(exit_states, exit_count, exit_cap, cstate);
        } else {
            flow_free(&cstate);
        }
    }

    /* Exhaustiveness check */
    for (size_t i = 0; i < vcount; i++) {
        if (!covered[i]) {
            VariantDecl *vd = &cd->u.choice_d.variants[i];
            if (!has_default) {
                check_error(c, s->line, "non-exhaustive switch on '%s': missing case '%s::%s'",
                            cs->name, cs->name, vd->name);
            } else {
                /* Even with default:, cannot silently drop a variant holding a linear field */
                for (size_t f = 0; f < vd->field_count; f++) {
                    if (is_type_linear(c, vd->fields[f].type, false)) {
                        check_error(c, s->line,
                                    "default case in switch on '%s' would leak linear field '%s' of variant '%s'",
                                    cs->name, vd->fields[f].name, vd->name);
                    }
                }
            }
        }
    }

    free(covered);
    flow_free(&base_state);

    /* Merge all non-terminating case exit states */
    flow_free(fs);
    if (exit_count == 0) {
        *fs = (FlowState){0};
        flow_grow(fs, c->var_count);
        fs->terminated = true;
    } else {
        for (size_t i = 1; i < exit_count; i++) {
            verify_states_match(c, &exit_states[0], &exit_states[i], outer_var_count, s->line, "switch merge");
            flow_free(&exit_states[i]);
        }
        *fs = exit_states[0];
        flow_grow(fs, c->var_count);
    }
    free(exit_states);
}

static bool try_auto_rebind_state_switch(Checker *c, const ControlCtx *ctx, FlowState *fs, Stmt *ctrl_stmt) {
    if (!ctx->is_state_switch || ctx->state_bind_slot < 0) return false;
    int bslot = ctx->state_bind_slot;
    if ((size_t)bslot >= fs->count || fs->slots[bslot].status != VSTATE_LIVE) return false;

    if (ctx->state_scrutinee_slot >= 0) {
        int sslot = ctx->state_scrutinee_slot;
        if ((size_t)sslot < fs->count && fs->slots[sslot].status == VSTATE_CONSUMED) {
            fs->slots[sslot].status = VSTATE_LIVE;
            fs->slots[sslot].version++;
            fs->slots[sslot].state_mask = fs->slots[bslot].state_mask ? fs->slots[bslot].state_mask : ctx->state_case_mask;
            fs->slots[sslot].field_live_mask = struct_linear_fields_mask(c, ctx->state_tsym);
            fs->slots[sslot].clone_pending_line = 0;
            fs->slots[sslot].consumed_line = 0;
            if (slot_has_any_borrow_owner(&fs->slots[bslot])) {
                ExprVal tmp_ev = {0};
                tmp_ev.var_idx = bslot;
                tmp_ev.field_idx = -1;
                tmp_ev.is_borrow_alias = true;
                expr_copy_borrow_owners_from_slot(c, &tmp_ev, &fs->slots[bslot], ctrl_stmt ? ctrl_stmt->line : 0);
                slot_copy_borrow_owners_from_expr(c, &fs->slots[sslot], fs, &tmp_ev, ctrl_stmt ? ctrl_stmt->line : 0);
            }

            fs->slots[bslot].status = VSTATE_CONSUMED;
            fs->slots[bslot].consumed_line = ctrl_stmt ? ctrl_stmt->line : 0;

            if (ctrl_stmt) {
                ctrl_stmt->u.ctrl_s.state_auto_rebind = true;
                ctrl_stmt->u.ctrl_s.rebind_is_union = is_union_state_mask(c->vars[bslot].declared_mask);
                ctrl_stmt->u.ctrl_s.rebind_tsym = ce_strdup(ctx->state_tsym->name);
                ctrl_stmt->u.ctrl_s.rebind_tag = state_mask_first_bit(fs->slots[sslot].state_mask);
                ctrl_stmt->u.ctrl_s.rebind_bind_name = ce_strdup(c->vars[bslot].name);
                ctrl_stmt->u.ctrl_s.rebind_scrutinee = ctx->state_scrutinee_expr;
            }
            return true;
        }
    } else if (ctx->state_member_obj_slot >= 0 && ctx->state_member_field_idx >= 0) {
        int oslot = ctx->state_member_obj_slot;
        uint64_t fbit = 1ULL << ctx->state_member_field_idx;
        if ((size_t)oslot < fs->count && (fs->slots[oslot].field_live_mask & fbit) == 0) {
            fs->slots[oslot].field_live_mask |= fbit;
            if (fs->slots[oslot].status != VSTATE_LIVE) {
                fs->slots[oslot].version++;
            }
            fs->slots[oslot].status = VSTATE_LIVE;

            fs->slots[bslot].status = VSTATE_CONSUMED;
            fs->slots[bslot].consumed_line = ctrl_stmt ? ctrl_stmt->line : 0;

            if (ctrl_stmt) {
                uint64_t rmask = fs->slots[bslot].state_mask ? fs->slots[bslot].state_mask : ctx->state_case_mask;
                ctrl_stmt->u.ctrl_s.state_auto_rebind = true;
                ctrl_stmt->u.ctrl_s.rebind_tsym = ce_strdup(ctx->state_tsym->name);
                ctrl_stmt->u.ctrl_s.rebind_tag = state_mask_first_bit(rmask);
                ctrl_stmt->u.ctrl_s.rebind_bind_name = ce_strdup(c->vars[bslot].name);
                ctrl_stmt->u.ctrl_s.rebind_scrutinee = ctx->state_scrutinee_expr;
            }
            return true;
        }
    }
    return false;
}

static void check_state_switch(Checker *c, Stmt *s, ExprVal *sv, FlowState *fs) {
    TypeSym *ts = sv->tsym;
    Expr *scr = s->u.switch_s.scrutinee;
    int scr_slot = (sv->field_idx < 0) ? sv->var_idx : -1;
    int mem_obj_slot = -1;
    int mem_field_idx = -1;
    uint64_t scr_decl_mask = sv->state_mask;

    if (scr_slot >= 0) {
        VarSlot *v = &c->vars[scr_slot];
        if (v->is_borrowed) {
            check_error(c, s->line, "cannot state-switch on borrowed parameter '%s'", v->name);
            return;
        }
        if (fs->slots[scr_slot].status != VSTATE_LIVE) {
            check_error(c, s->line, "cannot switch on consumed or uninitialized variable '%s'", v->name);
            return;
        }
        scr_decl_mask = v->declared_mask;
    } else if (scr->kind == EXPR_MEMBER && scr->u.member.obj->kind == EXPR_IDENT) {
        int oslot = find_var_slot(c, scr->u.member.obj->u.lit);
        if (oslot >= 0) {
            VarSlot *ov = &c->vars[oslot];
            if (ov->is_borrowed) {
                check_error(c, s->line, "cannot state-switch on field of borrowed parameter '%s'", ov->name);
                return;
            }
            int fidx = ov->tsym ? struct_find_field(ov->tsym, scr->u.member.member) : -1;
            if (fidx >= 0) {
                FieldDecl *fd = &ov->tsym->decl->u.struct_d.fields[fidx];
                uint64_t fbit = 1ULL << fidx;
                if (fs->slots[oslot].status != VSTATE_LIVE || (fs->slots[oslot].field_live_mask & fbit) == 0) {
                    check_error(c, s->line, "cannot switch on consumed linear field '%s.%s'", ov->name, fd->name);
                    return;
                }
                mem_obj_slot = oslot;
                mem_field_idx = fidx;
                scr_decl_mask = resolve_state_mask(c, fd->type, ts, fd->line);
            }
        }
    }

    if (scr_slot < 0 && mem_obj_slot < 0) {
        check_error(c, s->line, "state-switch requires a linear variable or struct field");
        return;
    }

    s->u.switch_s.is_state_switch = true;
    s->u.switch_s.resolved_state_tsym = ce_strdup(ts->name);

    size_t outer_var_count = c->var_count;
    FlowState base_state = flow_clone(fs);
    FlowState *exit_states = NULL;
    size_t exit_count = 0, exit_cap = 0;
    uint64_t covered_mask = 0;
    bool has_default = false;

    for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
        SwitchCase *sc = &s->u.switch_s.cases[i];
        FlowState cstate = flow_clone(&base_state);

        ControlCtx ctx = {0};
        ctx.loop_scope_depth = c->scope_depth + 1;
        ctx.is_switch = true;
        ctx.is_state_switch = true;
        ctx.state_scrutinee_slot = scr_slot;
        ctx.state_bind_slot = -1;
        ctx.state_member_obj_slot = mem_obj_slot;
        ctx.state_member_field_idx = mem_field_idx;
        ctx.state_tsym = ts;
        ctx.state_scrutinee_expr = scr;

        c->scope_depth++;

        uint64_t case_mask = 0;
        if (sc->is_default) {
            has_default = true;
            case_mask = scr_decl_mask & ~covered_mask;
        } else if (!sc->is_state_case || !sc->state_type) {
            check_error(c, sc->line, "expected '%s<State>' case in state-switch", ts->name);
        } else {
            TypeSym *case_ts = find_type(c, sc->state_type->base_name);
            if (case_ts != ts) {
                check_error(c, sc->line, "case type '%s' does not match switch type '%s'",
                            sc->state_type->base_name, ts->name);
            } else {
                case_mask = resolve_state_mask(c, sc->state_type, ts, sc->line);
                if ((case_mask & ~scr_decl_mask) != 0) {
                    char cbuf[128], sbuf[128];
                    format_state_mask(c, ts, case_mask, cbuf, sizeof(cbuf));
                    format_state_mask(c, ts, scr_decl_mask, sbuf, sizeof(sbuf));
                    check_error(c, sc->line, "case '%s<%s>' is not in '%s<%s>'",
                                ts->name, cbuf, ts->name, sbuf);
                }
                if ((case_mask & covered_mask) != 0) {
                    char cbuf[128];
                    format_state_mask(c, ts, case_mask & covered_mask, cbuf, sizeof(cbuf));
                    check_error(c, sc->line, "duplicate state case '%s<%s>'", ts->name, cbuf);
                }
                covered_mask |= case_mask;
                sc->state_mask = case_mask;
                sc->resolved_state_tsym = ce_strdup(ts->name);
            }
        }

        ctx.state_case_mask = case_mask;

        if (!sc->is_default && case_mask != 0) {
            if (sc->state_bind_name) {
                if (scr_slot >= 0) {
                    cstate.slots[scr_slot].status = VSTATE_CONSUMED;
                    cstate.slots[scr_slot].consumed_line = sc->line;
                } else if (mem_obj_slot >= 0 && mem_field_idx >= 0) {
                    cstate.slots[mem_obj_slot].field_live_mask &= ~(1ULL << mem_field_idx);
                }
                int bidx = add_var_slot(c, &cstate, sc->state_bind_name, sc->state_type, true, false,
                                        case_mask, VSTATE_LIVE, case_mask, sc->line);
                if (expr_has_any_borrow_owner(sv)) {
                    slot_copy_borrow_owners_from_expr(c, &cstate.slots[bidx], &cstate, sv, sc->line);
                }
                ctx.state_bind_slot = bidx;
            } else if (scr_slot >= 0) {
                cstate.slots[scr_slot].state_mask = case_mask;
            }
        }

        DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);

        for (size_t j = 0; j < sc->stmt_count; j++) {
            check_stmt(c, sc->stmts[j], &cstate);
        }

        ControlCtx *top_ctx = &c->ctx_stack[c->ctx_count - 1];
        if (!cstate.terminated && top_ctx->state_bind_slot >= 0) {
            if (try_auto_rebind_state_switch(c, top_ctx, &cstate, NULL)) {
                sc->state_auto_rebind_end = true;
            }
        }

        pop_scope(c, &cstate, sc->line, "end of state switch case");

        ControlCtx popped = c->ctx_stack[--c->ctx_count];
        for (size_t b = 0; b < popped.break_count; b++) {
            DA_PUSH(exit_states, exit_count, exit_cap, popped.break_states[b]);
        }
        free(popped.break_states);
        free(popped.cont_states);

        if (!cstate.terminated) {
            DA_PUSH(exit_states, exit_count, exit_cap, cstate);
        } else {
            flow_free(&cstate);
        }
    }

    uint64_t missing = scr_decl_mask & ~covered_mask;
    if (!has_default && missing != 0) {
        char mbuf[128];
        format_state_mask(c, ts, missing, mbuf, sizeof(mbuf));
        check_error(c, s->line, "non-exhaustive switch on '%s': missing state(s) <%s>", ts->name, mbuf);
    }

    flow_free(&base_state);

    flow_free(fs);
    if (exit_count == 0) {
        *fs = (FlowState){0};
        flow_grow(fs, c->var_count);
        fs->terminated = true;
    } else {
        for (size_t i = 1; i < exit_count; i++) {
            verify_states_match(c, &exit_states[0], &exit_states[i], outer_var_count, s->line, "switch merge");
            flow_free(&exit_states[i]);
        }
        *fs = exit_states[0];
        flow_grow(fs, c->var_count);
    }
    free(exit_states);
}

static bool types_same_c_type(const TypeRef *a, const TypeRef *b) {
    if (!a || !b) return false;
    if (a->is_const != b->is_const || a->is_volatile != b->is_volatile ||
        a->is_struct_kw != b->is_struct_kw ||
        a->is_slice != b->is_slice || a->is_list != b->is_list || a->elem_ptr_depth != b->elem_ptr_depth || a->pointer_depth != b->pointer_depth ||
        a->is_array != b->is_array || a->is_fn_ptr != b->is_fn_ptr) return false;
    if (!a->base_name || !b->base_name) return false;
    return strcmp(a->base_name, b->base_name) == 0;
}

static bool bind_or_reassign_choice_var(Checker *c, FlowState *fs, const char *name,
                                        FieldDecl *fd, const StateSubst *subst, int borrow_owner_slot,
                                        bool is_list_choice, int list_elem_owner, int line) {
    TypeSym *fts = find_type(c, fd->type->base_name);
    uint64_t fmask = subst_state_mask(
        resolve_state_mask(c, fd->type, fts, fd->line),
        subst);
    bool flin = is_type_linear(c, fd->type, false);
    int eff_owner = borrow_owner_slot;
    bool apply_borrow = (borrow_owner_slot >= 0) && (flin || fd->is_borrow);
    if (is_list_choice && !fd->type->is_list) {
        eff_owner = list_elem_owner;
        apply_borrow = (list_elem_owner >= 0) && flin;
    }

    int existing = find_var_slot(c, name);
    if (existing >= 0 && types_same_c_type(c->vars[existing].type, fd->type)) {
        VarSlot *v = &c->vars[existing];
        if (v->is_linear) {
            if (fs->slots[existing].status == VSTATE_LIVE) {
                check_error(c, line, "cannot overwrite live linear variable '%s' without consuming it first", name);
            }
            fs->slots[existing].status = VSTATE_LIVE;
            fs->slots[existing].version++;
            fs->slots[existing].state_mask = fmask ? fmask : v->declared_mask;
            fs->slots[existing].field_live_mask = struct_linear_fields_mask(c, v->tsym);
            fs->slots[existing].clone_pending_line = 0;
            fs->slots[existing].consumed_line = 0;
            fs->slots[existing].borrow_owner_slot = apply_borrow ? eff_owner : -1;
            fs->slots[existing].borrow_owner_version = apply_borrow ? fs->slots[eff_owner].version : 0;
            if (is_list_choice && fd->type->is_list && list_elem_owner >= 0) {
                slot_set_list_elem_owner(c, &fs->slots[existing], fs, list_elem_owner, line);
            }
            return true;
        }
        if (v->scope_depth == c->scope_depth) {
            fs->slots[existing].borrow_owner_slot = apply_borrow ? eff_owner : -1;
            fs->slots[existing].borrow_owner_version = apply_borrow ? fs->slots[eff_owner].version : 0;
            return true;
        }
    }

    int slot = add_var_slot(c, fs, name, fd->type, flin, false, fmask, VSTATE_LIVE, fmask, line);
    if (apply_borrow) {
        fs->slots[slot].borrow_owner_slot = eff_owner;
        fs->slots[slot].borrow_owner_version = fs->slots[eff_owner].version;
    }
    return false;
}

static void check_choice_bind(Checker *c, Stmt *s, FlowState *fs) {
    Expr *rhs = s->u.choice_bind.rhs;
    ExprVal sv = {0};
    sv.var_idx = -1;
    sv.field_idx = -1;
    sv.borrow_owner_slot = -1;
    if (rhs->kind == EXPR_IDENT) {
        int idx = find_var_slot(c, rhs->u.lit);
        if (idx >= 0) {
            VarSlot *v = &c->vars[idx];
            sv.type = v->type;
            sv.tsym = v->tsym;
            sv.is_linear = v->is_linear;
            sv.var_idx = idx;
            sv.subst = v->subst;
            if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                check_borrow_alias_liveness(c, idx, fs, s->line);
                sv.is_borrow_alias = true;
                sv.borrow_from_borrow = true;
                expr_copy_borrow_owners_from_slot(c, &sv, &fs->slots[idx], s->line);
                sv.borrow_var_name = v->name;
            }
            if (fs->slots[idx].status == VSTATE_LIVE) sv.state_mask = fs->slots[idx].state_mask;
        }
    } else {
        sv = check_expr(c, rhs, fs);
    }

    if (!sv.tsym || sv.tsym->kind != TSYM_CHOICE) {
        check_error(c, s->line, "choice destructuring requires a choice expression");
        return;
    }

    int bind_owner_slot = -1;
    if (s->u.choice_bind.borrow_owner) {
        bind_owner_slot = validate_borrow_binding(c, fs,
                                                  s->u.choice_bind.bind_case.variant_name ? s->u.choice_bind.bind_case.variant_name : "choice",
                                                  s->u.choice_bind.borrow_owner, true, true, &sv, s->line);
    } else if (sv.is_borrow_alias) {
        const char *oname = (sv.borrow_owner_slot >= 0 && (size_t)sv.borrow_owner_slot < c->var_count)
                            ? c->vars[sv.borrow_owner_slot].name
                            : (sv.borrow_var_name ? sv.borrow_var_name : "?");
        check_error(c, s->line, "borrowed choice from '%s' must be bound with 'borrow(%s)'", oname, oname);
        bind_owner_slot = sv.borrow_owner_slot;
    }

    TypeSym *cs = sv.tsym;
    Decl *cd = cs->decl;
    s->u.choice_bind.resolved_choice = ce_strdup(cs->name);

    if (sv.is_linear) {
        consume_val(c, &sv, fs, 0, cs, s->line, "choice destructuring");
    }

    size_t vcount = cd->u.choice_d.variant_count;
    bool *covered = (bool *)calloc(vcount ? vcount : 1, sizeof(bool));
    bool has_default = false;

    SwitchCase *bc = &s->u.choice_bind.bind_case;
    if (bc->choice_name && strcmp(bc->choice_name, cs->name) != 0) {
        check_error(c, bc->line, "destructuring qualifier '%s' does not match choice '%s'",
                    bc->choice_name, cs->name);
    }
    VariantDecl *happy_vd = match_choice_variant(cd, bc);
    if (!happy_vd) {
        check_error(c, bc->line, "unknown variant '%s' in choice '%s'",
                    bc->variant_name ? bc->variant_name : "<none>", cs->name);
    } else {
        size_t hidx = (size_t)(happy_vd - cd->u.choice_d.variants);
        covered[hidx] = true;
        bc->resolved_choice_name = ce_strdup(cs->name);
        if (!bc->variant_name || strcmp(bc->variant_name, happy_vd->name) != 0) {
            bc->variant_name = ce_strdup(happy_vd->name);
        }
        if (bc->binding_count != happy_vd->field_count) {
            check_error(c, bc->line, "variant '%s::%s' expects %zu binding(s), got %zu",
                        cs->name, happy_vd->name, happy_vd->field_count, bc->binding_count);
        } else if (happy_vd->field_count > 0) {
            bc->binding_field_names = (char **)calloc(happy_vd->field_count, sizeof(char *));
            bc->binding_types = (TypeRef **)calloc(happy_vd->field_count, sizeof(TypeRef *));
            bc->binding_is_reassign = (bool *)calloc(happy_vd->field_count, sizeof(bool));
            for (size_t b = 0; b < happy_vd->field_count; b++) {
                FieldDecl *fd = &happy_vd->fields[b];
                bc->binding_field_names[b] = ce_strdup(fd->name);
                TypeRef *bty = typeref_clone(fd->type);
                if (bc->binding_ref_kind && bc->binding_ref_kind[b] != 0) {
                    if (is_type_linear(c, fd->type, false) || fd->is_borrow) {
                        check_error(c, bc->line, "cannot bind linear or borrowed field '%s.%s' with '&' (bind it by value)", happy_vd->name, fd->name);
                    }
                    if (bty->is_array) {
                        bty->is_array = false;
                        bty->array_size_expr = NULL;
                        bc->binding_ref_kind[b] = 2;
                    } else {
                        bc->binding_ref_kind[b] = 1;
                    }
                    bty->pointer_depth++;
                }
                bc->binding_types[b] = bty;
            }
        }
    }

    FlowState base_state = flow_clone(fs);

    for (size_t i = 0; i < s->u.choice_bind.case_count; i++) {
        SwitchCase *sc = &s->u.choice_bind.cases[i];
        FlowState cstate = flow_clone(&base_state);
        c->scope_depth++;

        const char *arm_label = "default";
        if (sc->is_default) {
            has_default = true;
        } else {
            if (sc->choice_name && strcmp(sc->choice_name, cs->name) != 0) {
                check_error(c, sc->line, "case qualifier '%s' does not match choice '%s'",
                            sc->choice_name, cs->name);
            }
            VariantDecl *vd = match_choice_variant(cd, sc);
            if (!vd) {
                check_error(c, sc->line, "unknown variant in else block on '%s'", cs->name);
            } else {
                arm_label = vd->name;
                size_t vidx = (size_t)(vd - cd->u.choice_d.variants);
                if (covered[vidx]) {
                    check_error(c, sc->line, "duplicate case '%s::%s' in choice destructuring", cs->name, vd->name);
                }
                covered[vidx] = true;

                sc->is_choice_case = true;
                sc->resolved_choice_name = ce_strdup(cs->name);
                if (!sc->variant_name || strcmp(sc->variant_name, vd->name) != 0) {
                    sc->variant_name = ce_strdup(vd->name);
                }

                if (sc->binding_count != vd->field_count) {
                    check_error(c, sc->line, "case '%s::%s' expects %zu binding(s), got %zu",
                                cs->name, vd->name, vd->field_count, sc->binding_count);
                } else if (vd->field_count > 0) {
                    sc->binding_field_names = (char **)calloc(vd->field_count, sizeof(char *));
                    sc->binding_types = (TypeRef **)calloc(vd->field_count, sizeof(TypeRef *));
                    sc->binding_is_reassign = (bool *)calloc(vd->field_count, sizeof(bool));
                    bool is_list_choice = (strncmp(cs->name, "ce_list_", 8) == 0);
                    int list_elem_owner = is_list_choice ? expr_get_list_elem_owner(c, &sv) : -1;
                    int arm_owner_slot = bind_owner_slot;
                    if (is_list_choice && strcmp(vd->name, "Oom") == 0) {
                        int move_src = expr_get_list_fidx_owner(c, &sv, LIST_MOVE_SRC_OWNER_FIDX);
                        if (move_src >= 0) arm_owner_slot = move_src;
                    }
                    for (size_t b = 0; b < vd->field_count; b++) {
                        FieldDecl *fd = &vd->fields[b];
                        sc->binding_field_names[b] = ce_strdup(fd->name);
                        TypeRef *bty = typeref_clone(fd->type);
                        bool is_ref = (sc->binding_ref_kind && sc->binding_ref_kind[b] != 0);
                        if (is_ref) {
                            if (is_type_linear(c, fd->type, false) || fd->is_borrow) {
                                check_error(c, sc->line, "cannot bind linear or borrowed field '%s.%s' with '&' (bind it by value)", vd->name, fd->name);
                            }
                            if (bty->is_array) {
                                bty->is_array = false;
                                bty->array_size_expr = NULL;
                                sc->binding_ref_kind[b] = 2;
                            } else {
                                sc->binding_ref_kind[b] = 1;
                            }
                            bty->pointer_depth++;
                        }
                        sc->binding_types[b] = bty;
                        if (strcmp(sc->bindings[b], "_") == 0 && !is_type_linear(c, bty, false)) {
                            sc->binding_is_reassign[b] = false;
                            continue;
                        }
                        if (is_ref) {
                            add_var_slot(c, &cstate, sc->bindings[b], bty, false, false, 0, VSTATE_LIVE, 0, sc->line);
                            sc->binding_is_reassign[b] = false;
                        } else {
                            sc->binding_is_reassign[b] = bind_or_reassign_choice_var(c, &cstate, sc->bindings[b], fd, &sv.subst, arm_owner_slot, is_list_choice, list_elem_owner, sc->line);
                        }
                        if (is_list_choice && fd->type->is_list && list_elem_owner >= 0) {
                            int bslot = find_var_slot(c, sc->bindings[b]);
                            if (bslot >= 0 && (size_t)bslot < cstate.count) {
                                slot_set_list_elem_owner(c, &cstate.slots[bslot], &cstate, list_elem_owner, sc->line);
                            }
                        }
                    }
                }
            }
        }

        for (size_t j = 0; j < sc->stmt_count; j++) {
            check_stmt(c, sc->stmts[j], &cstate);
        }

        pop_scope(c, &cstate, sc->line, "end of choice destructuring else arm");

        if (!cstate.terminated) {
            if (bc->binding_count == 0) {
                verify_states_match(c, fs, &cstate, fs->count, sc->line, "choice destructuring else arm");
            } else {
                check_error(c, sc->line,
                            "else arm '%s::%s' in choice destructuring must diverge (return, break, continue, or goto)",
                            cs->name, arm_label);
            }
        }
        flow_free(&cstate);
    }

    for (size_t i = 0; i < vcount; i++) {
        if (!covered[i]) {
            VariantDecl *vd = &cd->u.choice_d.variants[i];
            if (!has_default) {
                check_error(c, s->line, "non-exhaustive choice destructuring on '%s': missing case '%s::%s'",
                            cs->name, cs->name, vd->name);
            } else {
                for (size_t f = 0; f < vd->field_count; f++) {
                    if (is_type_linear(c, vd->fields[f].type, false)) {
                        check_error(c, s->line,
                                    "default case in choice destructuring on '%s' would leak linear field '%s' of variant '%s'",
                                    cs->name, vd->fields[f].name, vd->name);
                    }
                }
            }
        }
    }

    free(covered);
    flow_free(&base_state);

    /* Bind or re-assign happy-path variables into the enclosing scope */
    if (happy_vd && bc->binding_count == happy_vd->field_count) {
        bool is_list_choice = (strncmp(cs->name, "ce_list_", 8) == 0);
        int list_elem_owner = is_list_choice ? expr_get_list_elem_owner(c, &sv) : -1;
        for (size_t b = 0; b < happy_vd->field_count; b++) {
            FieldDecl *fd = &happy_vd->fields[b];
            if (strcmp(bc->bindings[b], "_") == 0 && !is_type_linear(c, bc->binding_types[b], false)) {
                bc->binding_is_reassign[b] = false;
                continue;
            }
            if (bc->binding_ref_kind && bc->binding_ref_kind[b] != 0) {
                add_var_slot(c, fs, bc->bindings[b], bc->binding_types[b], false, false, 0, VSTATE_LIVE, 0, bc->line);
                bc->binding_is_reassign[b] = false;
            } else {
                bc->binding_is_reassign[b] = bind_or_reassign_choice_var(c, fs, bc->bindings[b], fd, &sv.subst, bind_owner_slot, is_list_choice, list_elem_owner, bc->line);
            }
            if (is_list_choice && fd->type->is_list && list_elem_owner >= 0) {
                int bslot = find_var_slot(c, bc->bindings[b]);
                if (bslot >= 0 && (size_t)bslot < fs->count) {
                    slot_set_list_elem_owner(c, &fs->slots[bslot], fs, list_elem_owner, bc->line);
                }
            }
        }
    }
    flow_grow(fs, c->var_count);
}

static void check_stmt(Checker *c, Stmt *s, FlowState *fs) {
    if (!s) return;
    if (fs->terminated && s->kind != STMT_LABEL) {
        return; /* unreachable after return/break/continue/goto */
    }

    switch (s->kind) {
        case STMT_EMPTY:
        case STMT_ASM:
            return;

        case STMT_BLOCK: {
            c->scope_depth++;
            for (size_t i = 0; i < s->u.block.count; i++) {
                check_stmt(c, s->u.block.stmts[i], fs);
            }
            pop_scope(c, fs, s->line, "end of block");
            return;
        }

        case STMT_MULTI_DECL: {
            for (size_t i = 0; i < s->u.multi_decl.count; i++) {
                check_stmt(c, s->u.multi_decl.decls[i], fs);
            }
            return;
        }

        case STMT_VAR_DECL: {
            TypeRef *ty = s->u.var_decl.type;
            if (s->u.var_decl.is_linear_decl && ty->is_list) ty->is_linear_list = true;
            TypeSym *ts = find_type(c, ty->base_name);
            uint64_t dmask = resolve_state_mask(c, ty, ts, s->line);
            bool lin = is_type_linear(c, ty, false);
            if (ty->is_array && lin) {
                check_error(c, s->line,
                            "raw array of linear type '%s' is not allowed (use a linear container backed by '%s *')",
                            ty->base_name, ty->base_name);
            }
            if (is_slice_of_linear(c, ty)) {
                check_error(c, s->line,
                            "slice of linear type '%s' is not allowed (use a linear container instead)",
                            ty->base_name);
            }
            if (is_list_of_linear(c, ty) && !ty->is_linear_list) {
                check_error(c, s->line,
                            "list of linear type '%s' must be declared with 'linear [..]%s'",
                            ty->base_name, ty->base_name);
            }

            VarStatus init_st = lin ? VSTATE_UNINIT : VSTATE_LIVE;
            uint64_t init_mask = dmask;
            StateSubst init_subst = {0};
            ExprVal iv = {0};
            iv.var_idx = -1;
            iv.field_idx = -1;

            if (s->u.var_decl.init) {
                Expr *init = s->u.var_decl.init;
                if (init->kind == EXPR_STRUCT_LIT && !init->u.struct_lit.type) {
                    expand_compact_struct_inits(ts, init->u.struct_lit.inits, init->u.struct_lit.init_count);
                }
                if (init->kind == EXPR_STRUCT_LIT && !init->u.struct_lit.type && is_encapsulated_external(ts)) {
                    check_error(c, s->line,
                                "cannot construct linear struct '%s' outside its defining module '%s'",
                                ts->name, ts->decl->origin_file);
                }
                if (init->kind == EXPR_IDENT) {
                    int idx = find_var_slot(c, init->u.lit);
                    if (idx >= 0) {
                        VarSlot *v = &c->vars[idx];
                        iv.type = v->type;
                        iv.tsym = v->tsym;
                        iv.is_linear = v->is_linear;
                        iv.var_idx = idx;
                        iv.subst = v->subst;
                        iv.slice_prov = fs->slots[idx].slice_prov;
                        if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                            check_borrow_alias_liveness(c, idx, fs, s->line);
                            iv.is_borrow_alias = true;
                            expr_copy_borrow_owners_from_slot(c, &iv, &fs->slots[idx], s->line);
                            iv.borrow_var_name = v->name;
                        }
                        if (fs->slots[idx].status == VSTATE_LIVE) iv.state_mask = fs->slots[idx].state_mask;
                    }
                } else {
                    iv = check_expr(c, init, fs);
                    if (ty->is_list && init->kind == EXPR_CALL && init->u.call.callee->kind == EXPR_IDENT &&
                        strcmp(init->u.call.callee->u.lit, "list_new") == 0 && init->u.call.arg_count == 0) {
                        char mbuf[128];
                        ce_list_mangle(ty, mbuf, sizeof(mbuf));
                        init->u.call.resolved_slice_type = ce_strdup(mbuf);
                        iv.type = ty;
                    }
                    if (ty->is_slice && init->kind == EXPR_CALL && init->u.call.resolved_slice_type) {
                        char mbuf[128];
                        ce_slice_mangle(ty, mbuf, sizeof(mbuf));
                        init->u.call.resolved_slice_type = ce_strdup(mbuf);
                    }
                }

                if (iv.is_cloned && !(init->kind == EXPR_STRUCT_LIT && !init->u.struct_lit.type && lin)) {
                    check_error(c, s->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (iv.is_borrow_alias && !s->u.var_decl.borrow_owner) {
                    const char *oname = iv.borrow_var_name ? iv.borrow_var_name : "?";
                    if (init->kind == EXPR_IDENT) {
                        check_error(c, s->line, "cannot copy borrowed variable '%s' into '%s' (borrowed aliases cannot escape)",
                                    oname, s->u.var_decl.name);
                    } else {
                        const char *owner_nm = (iv.borrow_owner_slot >= 0 && (size_t)iv.borrow_owner_slot < c->var_count)
                                               ? c->vars[iv.borrow_owner_slot].name
                                               : oname;
                        check_error(c, s->line, "borrowed value from '%s' must be bound with 'borrow(%s)'",
                                    owner_nm, owner_nm);
                    }
                }
                if (iv.is_linear && !(ty->is_list && !ty->is_linear_list)) lin = true; /* e.g., FILE *f = fopen(...) */
                if (lin) {
                    consume_val(c, &iv, fs, dmask, ts, s->line, "variable initialization");
                    maybe_annotate_state_wrap(s->u.var_decl.init, ts, ty, dmask, iv.state_mask, iv.type);
                    init_st = VSTATE_LIVE;
                    init_mask = iv.state_mask ? iv.state_mask : dmask;
                } else if (dmask != 0) {
                    check_non_linear_state(c, &iv, fs, dmask, ts, s->line, "variable initialization");
                    maybe_annotate_state_wrap(s->u.var_decl.init, ts, ty, dmask, iv.state_mask, iv.type);
                    init_mask = iv.state_mask ? iv.state_mask : dmask;
                }
                if (init->kind == EXPR_STRUCT_LIT && !init->u.struct_lit.type &&
                    ts && ts->kind == TSYM_STRUCT && ts->decl) {
                    for (size_t fi = 0; fi < init->u.struct_lit.init_count; fi++) {
                        FieldDecl *tfd = NULL;
                        if (init->u.struct_lit.inits[fi].field_name) {
                            int found = struct_find_field(ts, init->u.struct_lit.inits[fi].field_name);
                            if (found >= 0) tfd = &ts->decl->u.struct_d.fields[found];
                        } else if (fi < ts->decl->u.struct_d.field_count) {
                            tfd = &ts->decl->u.struct_d.fields[fi];
                        }
                        if (tfd) {
                            TypeSym *fts = find_type(c, tfd->type->base_name);
                            uint64_t fmask = resolve_state_mask(c, tfd->type, fts, tfd->line);
                            Expr *val_e = init->u.struct_lit.inits[fi].value;
                            if (val_e) {
                                maybe_annotate_state_wrap(val_e, fts, tfd->type, fmask, val_e->resolved_state_mask, NULL);
                            }
                        }
                    }
                }
                init_subst = iv.subst;
            }

            if (lin && !ty->is_array && !s->u.var_decl.is_linear_decl) {
                check_error(c, s->line,
                            "linear variable '%s' of type '%s' must be declared with 'linear'",
                            s->u.var_decl.name, ty->base_name);
            } else if (!lin && s->u.var_decl.is_linear_decl) {
                check_error(c, s->line,
                            "variable '%s' is marked 'linear' but type '%s' is not linear",
                            s->u.var_decl.name, ty->base_name);
            }

            int owner_slot = -1;
            if (s->u.var_decl.borrow_owner) {
                owner_slot = validate_borrow_binding(c, fs, s->u.var_decl.name,
                                                     s->u.var_decl.borrow_owner, lin,
                                                     s->u.var_decl.init != NULL, &iv, s->line);
            }

            int slot_idx = add_var_slot(c, fs, s->u.var_decl.name, ty, lin, false, dmask, init_st, init_mask, s->line);
            c->vars[slot_idx].subst = init_subst;
            slot_clear_borrow_owners(&fs->slots[slot_idx]);
            if (s->u.var_decl.init && expr_has_any_borrow_owner(&iv)) {
                slot_copy_borrow_owners_from_expr(c, &fs->slots[slot_idx], fs, &iv, s->line);
            }
            if (owner_slot >= 0 && !slot_has_borrow_owner(c, &fs->slots[slot_idx], owner_slot)) {
                slot_add_borrow_owner(c, &fs->slots[slot_idx], fs, owner_slot, s->line);
            }
            if (ty->is_slice && s->u.var_decl.init && iv.slice_prov.root_id != 0) {
                fs->slots[slot_idx].slice_prov = iv.slice_prov;
            }
            return;
        }

        case STMT_EXPR: {
            ExprVal ev = check_expr(c, s->u.expr_s.expr, fs);
            if (ev.is_cloned) {
                check_error(c, s->line, "cloned value can only initialize a field of a linear struct or choice");
            }
            if (ev.is_linear && ev.var_idx < 0) {
                check_error(c, s->line, "linear return value is discarded without being consumed");
            } else if (ev.tsym && ev.tsym->kind == TSYM_CHOICE && ev.var_idx < 0) {
                check_error(c, s->line, "choice return value '%s' is discarded without being handled",
                            ev.tsym->name);
            }
            return;
        }

        case STMT_DEFER: {
            DeferEntry de = { s->u.defer_s.name, s->u.defer_s.body, c->scope_depth };
            size_t idx = c->defer_count;
            DA_PUSH(c->defers, c->defer_count, c->defer_cap, de);
            if (idx < 64) fs->defer_active_mask |= (1ULL << idx);
            return;
        }

        case STMT_CANCEL: {
            const char *dname = s->u.cancel_s.name;
            int found = -1;
            for (int i = (int)c->defer_count - 1; i >= 0; i--) {
                if (c->defers[i].name && strcmp(c->defers[i].name, dname) == 0) {
                    found = i;
                    break;
                }
            }
            if (found < 0) {
                check_error(c, s->line, "cancel() target '%s' does not match any active defer", dname);
                return;
            }
            if (found < 64) {
                if ((fs->defer_active_mask & (1ULL << found)) == 0) {
                    check_error(c, s->line, "defer '%s' was already cancelled", dname);
                    return;
                }
                fs->defer_active_mask &= ~(1ULL << found);
            }
            return;
        }

        case STMT_FORGET: {
            Expr *tgt = s->u.forget_s.target;
            if (tgt->kind != EXPR_IDENT) {
                check_error(c, s->line, "forget() requires a linear variable identifier");
                return;
            }
            int idx = find_var_slot(c, tgt->u.lit);
            if (idx < 0 || !c->vars[idx].is_linear) {
                check_error(c, s->line, "forget() target '%s' is not a linear variable", tgt->u.lit);
                return;
            }
            if (is_encapsulated_external(c->vars[idx].tsym)) {
                check_error(c, s->line,
                            "cannot call forget() on linear struct '%s' outside its defining module '%s'",
                            c->vars[idx].tsym->name, c->vars[idx].tsym->decl->origin_file);
            }
            ExprVal ev = {0};
            ev.var_idx = idx;
            ev.field_idx = -1;
            ev.is_linear = true;
            ev.tsym = c->vars[idx].tsym;
            consume_val(c, &ev, fs, 0, NULL, s->line, "forget()");
            return;
        }

        case STMT_IF: {
            check_expr(c, s->u.if_s.cond, fs);
            size_t outer_vars = c->var_count;
            FlowState s_then = flow_clone(fs);
            FlowState s_else = flow_clone(fs);

            check_stmt(c, s->u.if_s.then_s, &s_then);
            if (s->u.if_s.else_s) {
                check_stmt(c, s->u.if_s.else_s, &s_else);
            }

            flow_free(fs);
            if (!s_then.terminated && !s_else.terminated) {
                verify_states_match(c, &s_then, &s_else, outer_vars, s->line, "if/else merge");
                *fs = s_then;
                flow_free(&s_else);
            } else if (!s_then.terminated) {
                *fs = s_then;
                flow_free(&s_else);
            } else if (!s_else.terminated) {
                *fs = s_else;
                flow_free(&s_then);
            } else {
                *fs = s_then;
                fs->terminated = true;
                flow_free(&s_else);
            }
            flow_grow(fs, c->var_count);
            return;
        }

        case STMT_WHILE: {
            uint64_t loop_seq = c->check_seq;
            check_expr(c, s->u.while_s.cond, fs);
            size_t outer_vars = c->var_count;
            widen_union_slots_for_loop(c, fs, outer_vars);
            FlowState entry_state = flow_clone(fs);

            ControlCtx ctx = {0};
            ctx.loop_scope_depth = c->scope_depth + 1;
            ctx.is_switch = false;
            DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);

            FlowState body_state = flow_clone(&entry_state);
            check_stmt(c, s->u.while_s.body, &body_state);

            ControlCtx popped = c->ctx_stack[--c->ctx_count];

            /* Verify back-edge: normal fallthrough + all continue states must match entry_state */
            if (!body_state.terminated) {
                check_loop_rebind_borrows(c, &entry_state, &body_state, outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &body_state, outer_vars, s->line, "while loop back-edge");
            }
            for (size_t i = 0; i < popped.cont_count; i++) {
                check_loop_rebind_borrows(c, &entry_state, &popped.cont_states[i], outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &popped.cont_states[i], outer_vars, s->line, "continue back-edge");
                flow_free(&popped.cont_states[i]);
            }
            /* Verify break states match entry_state (loop-exit merge) */
            for (size_t i = 0; i < popped.break_count; i++) {
                verify_states_match(c, &entry_state, &popped.break_states[i], outer_vars, s->line, "while break merge");
                flow_free(&popped.break_states[i]);
            }

            free(popped.break_states);
            free(popped.cont_states);
            flow_free(&body_state);
            flow_free(fs);
            *fs = entry_state;
            if (s->u.while_s.cond && s->u.while_s.cond->kind == EXPR_INT &&
                strcmp(s->u.while_s.cond->u.lit, "0") != 0 && popped.break_count == 0) {
                fs->terminated = true;
            }
            flow_grow(fs, c->var_count);
            return;
        }

        case STMT_DO_WHILE: {
            uint64_t loop_seq = c->check_seq;
            size_t outer_vars = c->var_count;
            widen_union_slots_for_loop(c, fs, outer_vars);
            FlowState entry_state = flow_clone(fs);

            ControlCtx ctx = {0};
            ctx.loop_scope_depth = c->scope_depth + 1;
            ctx.is_switch = false;
            DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);

            FlowState body_state = flow_clone(&entry_state);
            check_stmt(c, s->u.while_s.body, &body_state);
            if (!body_state.terminated && s->u.while_s.cond) {
                check_expr(c, s->u.while_s.cond, &body_state);
            }

            ControlCtx popped = c->ctx_stack[--c->ctx_count];

            if (!body_state.terminated) {
                check_loop_rebind_borrows(c, &entry_state, &body_state, outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &body_state, outer_vars, s->line, "do-while back-edge");
            }
            for (size_t i = 0; i < popped.cont_count; i++) {
                check_loop_rebind_borrows(c, &entry_state, &popped.cont_states[i], outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &popped.cont_states[i], outer_vars, s->line, "do-while continue back-edge");
                flow_free(&popped.cont_states[i]);
            }
            for (size_t i = 0; i < popped.break_count; i++) {
                verify_states_match(c, &entry_state, &popped.break_states[i], outer_vars, s->line, "do-while break merge");
                flow_free(&popped.break_states[i]);
            }

            free(popped.break_states);
            free(popped.cont_states);
            flow_free(&body_state);
            flow_free(fs);
            *fs = entry_state;
            if (s->u.while_s.cond && s->u.while_s.cond->kind == EXPR_INT &&
                strcmp(s->u.while_s.cond->u.lit, "0") != 0 && popped.break_count == 0) {
                fs->terminated = true;
            }
            flow_grow(fs, c->var_count);
            return;
        }

        case STMT_FOR: {
            c->scope_depth++;
            if (s->u.for_s.init) check_stmt(c, s->u.for_s.init, fs);
            uint64_t loop_seq = c->check_seq;
            if (s->u.for_s.cond) check_expr(c, s->u.for_s.cond, fs);

            size_t outer_vars = c->var_count;
            widen_union_slots_for_loop(c, fs, outer_vars);
            FlowState entry_state = flow_clone(fs);

            ControlCtx ctx = {0};
            ctx.loop_scope_depth = c->scope_depth + 1;
            ctx.is_switch = false;
            DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);

            FlowState body_state = flow_clone(&entry_state);
            check_stmt(c, s->u.for_s.body, &body_state);
            if (!body_state.terminated && s->u.for_s.post) {
                check_expr(c, s->u.for_s.post, &body_state);
            }

            ControlCtx popped = c->ctx_stack[--c->ctx_count];

            if (!body_state.terminated) {
                check_loop_rebind_borrows(c, &entry_state, &body_state, outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &body_state, outer_vars, s->line, "for loop back-edge");
            }
            for (size_t i = 0; i < popped.cont_count; i++) {
                check_loop_rebind_borrows(c, &entry_state, &popped.cont_states[i], outer_vars, loop_seq);
                verify_states_match(c, &entry_state, &popped.cont_states[i], outer_vars, s->line, "continue back-edge");
                flow_free(&popped.cont_states[i]);
            }
            for (size_t i = 0; i < popped.break_count; i++) {
                verify_states_match(c, &entry_state, &popped.break_states[i], outer_vars, s->line, "for break merge");
                flow_free(&popped.break_states[i]);
            }

            free(popped.break_states);
            free(popped.cont_states);
            flow_free(&body_state);
            flow_free(fs);
            *fs = entry_state;
            if (!s->u.for_s.cond && popped.break_count == 0) {
                fs->terminated = true;
            }
            flow_grow(fs, c->var_count);
            pop_scope(c, fs, s->line, "end of for loop");
            return;
        }

        case STMT_CHOICE_BIND:
            check_choice_bind(c, s, fs);
            return;

        case STMT_SWITCH: {
            Expr *scr = s->u.switch_s.scrutinee;
            ExprVal sv = {0};
            sv.var_idx = -1;
            sv.field_idx = -1;
            if (scr->kind == EXPR_IDENT) {
                int idx = find_var_slot(c, scr->u.lit);
                if (idx >= 0) {
                    VarSlot *v = &c->vars[idx];
                    sv.type = v->type;
                    sv.tsym = v->tsym;
                    sv.is_linear = v->is_linear;
                    sv.var_idx = idx;
                    sv.subst = v->subst;
                    if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                        sv.is_borrow_alias = true;
                        expr_copy_borrow_owners_from_slot(c, &sv, &fs->slots[idx], s->line);
                        sv.borrow_var_name = v->name;
                    }
                    if (fs->slots[idx].status == VSTATE_LIVE) sv.state_mask = fs->slots[idx].state_mask;
                }
            } else {
                sv = check_expr(c, scr, fs);
            }

            if (sv.tsym && sv.tsym->kind == TSYM_CHOICE) {
                check_choice_switch(c, s, &sv, fs);
                return;
            }
            if (sv.tsym && sv.tsym->kind == TSYM_STRUCT && sv.tsym->state_count > 0) {
                check_state_switch(c, s, &sv, fs);
                return;
            }
            for (size_t ci = 0; ci < s->u.switch_s.case_count; ci++) {
                if (s->u.switch_s.cases[ci].is_state_case) {
                    check_error(c, s->u.switch_s.cases[ci].line,
                                "state case requires a typestated linear scrutinee");
                }
            }

            /* Plain integer/enum switch */
            size_t outer_vars = c->var_count;
            FlowState base = flow_clone(fs);
            FlowState *exits = NULL;
            size_t exit_count = 0, exit_cap = 0;
            bool has_default = false;

            for (size_t i = 0; i < s->u.switch_s.case_count; i++) {
                SwitchCase *sc = &s->u.switch_s.cases[i];
                if (sc->is_default) has_default = true;
                FlowState cs = flow_clone(&base);
                ControlCtx ctx = {0};
                ctx.loop_scope_depth = c->scope_depth + 1;
                ctx.is_switch = true;
                DA_PUSH(c->ctx_stack, c->ctx_count, c->ctx_cap, ctx);
                c->scope_depth++;
                for (size_t j = 0; j < sc->stmt_count; j++) {
                    check_stmt(c, sc->stmts[j], &cs);
                }
                pop_scope(c, &cs, sc->line, "end of switch case");
                ControlCtx popped = c->ctx_stack[--c->ctx_count];
                for (size_t b = 0; b < popped.break_count; b++) {
                    DA_PUSH(exits, exit_count, exit_cap, popped.break_states[b]);
                }
                free(popped.break_states);
                free(popped.cont_states);
                if (!cs.terminated) DA_PUSH(exits, exit_count, exit_cap, cs);
                else flow_free(&cs);
            }
            if (!has_default) {
                DA_PUSH(exits, exit_count, exit_cap, flow_clone(&base));
            }
            flow_free(&base);
            flow_free(fs);
            if (exit_count == 0) {
                *fs = (FlowState){0};
                flow_grow(fs, c->var_count);
                fs->terminated = true;
            } else {
                for (size_t i = 1; i < exit_count; i++) {
                    verify_states_match(c, &exits[0], &exits[i], outer_vars, s->line, "switch merge");
                    flow_free(&exits[i]);
                }
                *fs = exits[0];
                flow_grow(fs, c->var_count);
            }
            free(exits);
            return;
        }

        case STMT_RETURN: {
            if (s->u.ret_s.defer_first) {
                run_defers_down_to(c, fs, 0);
            }
            if (s->u.ret_s.expr) {
                Expr *re = s->u.ret_s.expr;
                ExprVal rv = {0};
                rv.var_idx = -1;
                rv.field_idx = -1;
                if (re->kind == EXPR_IDENT) {
                    int idx = find_var_slot(c, re->u.lit);
                    if (idx >= 0) {
                        VarSlot *v = &c->vars[idx];
                        rv.type = v->type;
                        rv.tsym = v->tsym;
                        rv.is_linear = v->is_linear;
                        rv.var_idx = idx;
                        if (slot_has_any_borrow_owner(&fs->slots[idx])) {
                            check_borrow_alias_liveness(c, idx, fs, s->line);
                            rv.is_borrow_alias = true;
                            expr_copy_borrow_owners_from_slot(c, &rv, &fs->slots[idx], s->line);
                            rv.borrow_var_name = v->name;
                        }
                        if (fs->slots[idx].status == VSTATE_LIVE) rv.state_mask = fs->slots[idx].state_mask;
                    }
                } else {
                    rv = check_expr(c, re, fs);
                }

                if (rv.is_cloned) {
                    check_error(c, s->line, "cloned value can only initialize a field of a linear struct or choice");
                }
                if (rv.is_borrow_alias) {
                    if (c->cur_func_borrow_slot >= 0 && expr_has_borrow_owner(c, &rv, c->cur_func_borrow_slot)) {
                        /* Allowed: matches callee's borrow(param) return annotation */
                    } else if (c->cur_func_borrow_slot >= 0) {
                        check_error(c, s->line,
                                    "returned borrow from '%s' does not match function's 'borrow(%s)' annotation",
                                    rv.borrow_var_name ? rv.borrow_var_name : "?",
                                    c->vars[c->cur_func_borrow_slot].name);
                    } else {
                        check_error(c, s->line, "cannot return borrowed variable '%s' (borrowed aliases cannot escape)",
                                    rv.borrow_var_name ? rv.borrow_var_name : "?");
                    }
                }

                TypeRef *ret_tr = c->cur_func->u.func_d.ret_type;
                TypeSym *ret_ts = find_type(c, ret_tr->base_name);
                uint64_t ret_mask = resolve_state_mask(c, ret_tr, ret_ts, c->cur_func->line);
                if (is_type_linear(c, ret_tr, c->cur_func->u.func_d.returns_linear) || rv.is_linear) {
                    consume_val(c, &rv, fs, ret_mask, ret_ts, s->line, "return");
                    maybe_annotate_state_wrap(s->u.ret_s.expr, ret_ts, ret_tr, ret_mask, rv.state_mask, rv.type);
                } else if (ret_mask != 0) {
                    check_non_linear_state(c, &rv, fs, ret_mask, ret_ts, s->line, "return");
                    maybe_annotate_state_wrap(s->u.ret_s.expr, ret_ts, ret_tr, ret_mask, rv.state_mask, rv.type);
                }
                if (s->u.ret_s.with_alias) {
                    if (re->kind != EXPR_CHOICE_LIT || !rv.tsym || rv.tsym->kind != TSYM_CHOICE) {
                        check_error(c, s->line, "'return ... with (%s)' requires a choice variant literal", s->u.ret_s.with_alias);
                    } else {
                        Decl *cd = rv.tsym->decl;
                        VariantDecl *vd = NULL;
                        for (size_t vi = 0; vi < cd->u.choice_d.variant_count; vi++) {
                            if (strcmp(cd->u.choice_d.variants[vi].name, re->u.choice_lit.variant_name) == 0) {
                                vd = &cd->u.choice_d.variants[vi];
                                break;
                            }
                        }
                        if (vd) {
                            Decl *sd = (Decl *)calloc(1, sizeof(Decl));
                            sd->kind = DECL_STRUCT;
                            sd->u.struct_d.name = ce_strdup(vd->name);
                            sd->u.struct_d.fields = vd->fields;
                            sd->u.struct_d.field_count = vd->field_count;
                            TypeSym *sts = (TypeSym *)calloc(1, sizeof(TypeSym));
                            sts->name = sd->u.struct_d.name;
                            sts->kind = TSYM_STRUCT;
                            sts->decl = sd;
                            TypeRef *tr = (TypeRef *)calloc(1, sizeof(TypeRef));
                            tr->base_name = ce_strdup(vd->name);
                            c->scope_depth++;
                            int slot = add_var_slot(c, fs, s->u.ret_s.with_alias, tr, false, false, 0, VSTATE_LIVE, 0, s->line);
                            c->vars[slot].tsym = sts;
                            if (s->u.ret_s.with_body && s->u.ret_s.with_body->kind == STMT_BLOCK) {
                                for (size_t wi = 0; wi < s->u.ret_s.with_body->u.block.count; wi++) {
                                    check_stmt(c, s->u.ret_s.with_body->u.block.stmts[wi], fs);
                                }
                            }
                            pop_scope(c, fs, s->line, "end of return with block");
                        }
                    }
                }
            }
            if (!s->u.ret_s.defer_first) {
                run_defers_down_to(c, fs, 0);
            }
            check_scope_leaks(c, fs, 0, s->line, "return");
            fs->terminated = true;
            return;
        }

        case STMT_BREAK: {
            if (c->ctx_count == 0) {
                check_error(c, s->line, "'break' outside loop or switch");
                return;
            }
            ControlCtx *ctx = &c->ctx_stack[c->ctx_count - 1];
            run_defers_down_to(c, fs, ctx->loop_scope_depth);
            try_auto_rebind_state_switch(c, ctx, fs, s);
            check_scope_leaks(c, fs, ctx->loop_scope_depth, s->line, "break");
            FlowState snap = flow_clone(fs);
            DA_PUSH(ctx->break_states, ctx->break_count, ctx->break_cap, snap);
            fs->terminated = true;
            return;
        }

        case STMT_CONTINUE: {
            /* Find innermost non-switch loop */
            int k = (int)c->ctx_count - 1;
            while (k >= 0 && c->ctx_stack[k].is_switch) k--;
            if (k < 0) {
                check_error(c, s->line, "'continue' outside loop");
                return;
            }
            ControlCtx *ctx = &c->ctx_stack[k];
            run_defers_down_to(c, fs, ctx->loop_scope_depth);
            for (int ci = (int)c->ctx_count - 1; ci > k; ci--) {
                try_auto_rebind_state_switch(c, &c->ctx_stack[ci], fs, s);
            }
            check_scope_leaks(c, fs, ctx->loop_scope_depth, s->line, "continue");
            FlowState snap = flow_clone(fs);
            DA_PUSH(ctx->cont_states, ctx->cont_count, ctx->cont_cap, snap);
            fs->terminated = true;
            return;
        }

        case STMT_GOTO: {
            GotoRecord gr = {0};
            gr.label = ce_strdup(s->u.goto_s.label);
            gr.line = s->line;
            gr.state = flow_clone(fs);
            DA_PUSH(c->gotos, c->goto_count, c->goto_cap, gr);
            fs->terminated = true;
            return;
        }

        case STMT_LABEL: {
            /* Merge any forward gotos targeting this label with fallthrough state */
            bool has_incoming = !fs->terminated;
            FlowState merged = flow_clone(fs);
            for (size_t i = 0; i < c->goto_count; i++) {
                if (strcmp(c->gotos[i].label, s->u.label_s.label) == 0) {
                    if (!has_incoming) {
                        flow_free(&merged);
                        merged = flow_clone(&c->gotos[i].state);
                        merged.terminated = false;
                        has_incoming = true;
                    } else {
                        verify_states_match(c, &merged, &c->gotos[i].state,
                                            c->gotos[i].state.count, s->line, "goto label");
                    }
                }
            }
            flow_free(fs);
            *fs = merged;
            flow_grow(fs, c->var_count);

            LabelRecord lr = {0};
            lr.label = ce_strdup(s->u.label_s.label);
            lr.line = s->line;
            lr.entry_state = flow_clone(fs);
            DA_PUSH(c->labels, c->label_count, c->label_cap, lr);

            if (s->u.label_s.stmt) {
                check_stmt(c, s->u.label_s.stmt, fs);
            }
            return;
        }
    }
}

/* =========================================================================
 * Top-Level Pass
 * ========================================================================= */
static void check_function(Checker *c, Decl *fd) {
    if (!fd->u.func_d.body) return;

    c->cur_func = fd;
    c->var_count = 0;
    c->scope_depth = 0;
    c->ctx_count = 0;
    c->goto_count = 0;
    c->label_count = 0;
    c->defer_count = 0;
    c->called_choice_fn = false;
    c->cur_func_borrow_slot = -1;

    FlowState fs = {0};

    /* Register parameters */
    for (size_t i = 0; i < fd->u.func_d.param_count; i++) {
        ParamDecl *pd = &fd->u.func_d.params[i];
        if (!pd->name) continue;
        TypeSym *ts = find_type(c, pd->type->base_name);
        uint64_t mask = resolve_state_mask(c, pd->type, ts, pd->line);
        bool lin = is_type_linear(c, pd->type, false);
        int pidx = add_var_slot(c, &fs, pd->name, pd->type, lin, pd->is_borrow, mask, VSTATE_LIVE, mask, pd->line);
        if (pd->borrow_owner) {
            int ow = find_var_slot(c, pd->borrow_owner);
            if (ow < 0 || !c->vars[ow].is_linear) {
                check_error(c, pd->line, "unknown or non-linear owner parameter '%s' in borrow(%s)",
                            pd->borrow_owner, pd->borrow_owner);
            } else {
                fs.slots[pidx].borrow_owner_slot = ow;
                fs.slots[pidx].borrow_owner_version = fs.slots[ow].version;
            }
        }
        if (fd->u.func_d.borrow_param_idx >= 0 && i == (size_t)fd->u.func_d.borrow_param_idx) {
            c->cur_func_borrow_slot = pidx;
        }
    }

    check_stmt(c, fd->u.func_d.body, &fs);

    /* Verify all gotos matched their target labels (including backward gotos) */
    for (size_t i = 0; i < c->goto_count; i++) {
        GotoRecord *gr = &c->gotos[i];
        LabelRecord *lr = NULL;
        for (size_t j = 0; j < c->label_count; j++) {
            if (strcmp(c->labels[j].label, gr->label) == 0) {
                lr = &c->labels[j];
                break;
            }
        }
        if (!lr) {
            check_error(c, gr->line, "goto target label '%s' not found", gr->label);
        } else {
            verify_states_match(c, &gr->state, &lr->entry_state,
                                gr->state.count < lr->entry_state.count ? gr->state.count : lr->entry_state.count,
                                gr->line, "goto");
        }
        flow_free(&gr->state);
    }
    for (size_t j = 0; j < c->label_count; j++) {
        flow_free(&c->labels[j].entry_state);
    }

    if (!fs.terminated) {
        check_scope_leaks(c, &fs, 0, fd->line, "end of function");
    }

    TypeSym *ret_ts = find_type(c, fd->u.func_d.ret_type->base_name);
    bool returns_choice = (ret_ts && ret_ts->kind == TSYM_CHOICE);
    if (c->called_choice_fn && !fd->u.func_d.is_boundary && !returns_choice) {
        check_error(c, fd->line,
                    "function '%s' calls a linear choice-returning function and must return a choice or be marked 'boundary'",
                    fd->u.func_d.name);
    } else if (fd->u.func_d.is_boundary && returns_choice) {
        check_error(c, fd->line,
                    "redundant 'boundary' on function '%s' (already returns a choice)",
                    fd->u.func_d.name);
    } else if (fd->u.func_d.is_boundary && !c->called_choice_fn) {
        check_error(c, fd->line,
                    "redundant 'boundary' on function '%s' (does not call any linear choice-returning function)",
                    fd->u.func_d.name);
    }
    flow_free(&fs);
}

int ce_check(Program *prog) {
    Checker c = {0};
    c.filename = prog->filename;
    c.source = prog->source;

    /* Pass 1: Register all types, functions, globals */
    int pack_depth = 0;
    const char *prev_origin = NULL;
    for (size_t i = 0; i < prog->count; i++) {
        Decl *d = prog->decls[i];
        if (d->origin_file != prev_origin) {
            pack_depth = 0;
            prev_origin = d->origin_file;
        }
        switch (d->kind) {
            case DECL_EXTERN_TYPE: {
                TypeSym ts = {0};
                ts.name = d->u.extern_type.name;
                ts.kind = TSYM_EXTERN;
                ts.is_linear = d->u.extern_type.is_linear;
                ts.states = d->u.extern_type.states;
                ts.state_count = d->u.extern_type.state_count;
                ts.decl = d;
                DA_PUSH(c.types, c.type_count, c.type_cap, ts);
                break;
            }
            case DECL_STRUCT: {
                if (!d->u.struct_d.name) break;
                if (d->u.struct_d.is_compact && pack_depth > 0) {
                    check_error(&c, d->line,
                                "compact struct '%s' cannot be declared under active '#pragma pack'",
                                d->u.struct_d.name);
                }
                TypeSym *existing = find_type(&c, d->u.struct_d.name);
                if (existing) {
                    if (existing->kind == TSYM_TYPEDEF) {
                        /* Forward 'typedef struct Foo Foo;' resolved by full definition */
                        existing->kind = TSYM_STRUCT;
                        existing->is_linear = d->u.struct_d.is_linear;
                        existing->is_explicit_linear = d->u.struct_d.is_linear;
                        existing->states = d->u.struct_d.states;
                        existing->state_count = d->u.struct_d.state_count;
                        existing->decl = d;
                    }
                    break;
                }
                TypeSym ts = {0};
                ts.name = d->u.struct_d.name;
                ts.kind = TSYM_STRUCT;
                ts.is_linear = d->u.struct_d.is_linear;
                ts.is_explicit_linear = d->u.struct_d.is_linear;
                ts.states = d->u.struct_d.states;
                ts.state_count = d->u.struct_d.state_count;
                ts.decl = d;
                DA_PUSH(c.types, c.type_count, c.type_cap, ts);
                break;
            }
            case DECL_CHOICE: {
                if (d->u.choice_d.is_compact && pack_depth > 0) {
                    check_error(&c, d->line,
                                "compact choice '%s' cannot be declared under active '#pragma pack'",
                                d->u.choice_d.name ? d->u.choice_d.name : "<choice>");
                }
                TypeSym *existing = find_type(&c, d->u.choice_d.name);
                if (existing) {
                    if (existing->kind == TSYM_TYPEDEF) {
                        existing->kind = TSYM_CHOICE;
                        existing->is_linear = d->u.choice_d.is_linear;
                        existing->decl = d;
                    }
                    break;
                }
                TypeSym ts = {0};
                ts.name = d->u.choice_d.name;
                ts.kind = TSYM_CHOICE;
                ts.is_linear = d->u.choice_d.is_linear;
                ts.decl = d;
                DA_PUSH(c.types, c.type_count, c.type_cap, ts);
                break;
            }
            case DECL_TYPEDEF: {
                if (find_type(&c, d->u.typedef_d.alias)) break;
                TypeSym ts = {0};
                ts.name = d->u.typedef_d.alias;
                ts.kind = TSYM_TYPEDEF;
                ts.decl = d;
                DA_PUSH(c.types, c.type_count, c.type_cap, ts);
                break;
            }
            case DECL_ENUM: {
                if (d->u.enum_d.name && !find_type(&c, d->u.enum_d.name)) {
                    TypeSym ts = {0};
                    ts.name = d->u.enum_d.name;
                    ts.kind = TSYM_ENUM;
                    ts.decl = d;
                    DA_PUSH(c.types, c.type_count, c.type_cap, ts);
                }
                for (size_t k = 0; k < d->u.enum_d.count; k++) {
                    GlobalSym gs = { d->u.enum_d.items[k], NULL };
                    DA_PUSH(c.globals, c.global_count, c.global_cap, gs);
                }
                break;
            }
            case DECL_FUNC: {
                d->u.func_d.borrow_param_idx = -1;
                if (d->u.func_d.borrow_ret_param) {
                    const char *bp = d->u.func_d.borrow_ret_param;
                    int found_idx = -1;
                    for (size_t p = 0; p < d->u.func_d.param_count; p++) {
                        if (d->u.func_d.params[p].name && strcmp(d->u.func_d.params[p].name, bp) == 0) {
                            found_idx = (int)p;
                            break;
                        }
                    }
                    if (found_idx < 0) {
                        check_error(&c, d->line,
                                    "unknown borrow parameter '%s' in return annotation of '%s'",
                                    bp, d->u.func_d.name);
                    } else if (!d->u.func_d.params[found_idx].is_borrow) {
                        check_error(&c, d->line,
                                    "return annotation 'borrow(%s)' in '%s' requires parameter '%s' to be declared 'borrow'",
                                    bp, d->u.func_d.name, bp);
                    } else if (d->u.func_d.ret_type->pointer_depth == 0 && !d->u.func_d.ret_type->is_slice &&
                               !is_type_linear(&c, d->u.func_d.ret_type, d->u.func_d.returns_linear)) {
                        check_error(&c, d->line,
                                    "'borrow(%s)' return annotation in '%s' requires a pointer, slice, or linear return type",
                                    bp, d->u.func_d.name);
                    } else {
                        d->u.func_d.borrow_param_idx = found_idx;
                    }
                }
                /* Avoid duplicate entry if prototype + definition both exist */
                FuncSym *existing = find_func(&c, d->u.func_d.name);
                if (existing) {
                    if (d->u.func_d.body) existing->decl = d;
                } else {
                    FuncSym fs = { d->u.func_d.name, d, false };
                    DA_PUSH(c.funcs, c.func_count, c.func_cap, fs);
                }
                break;
            }
            case DECL_GLOBAL_VAR: {
                GlobalSym gs = { d->u.var_d.name, d->u.var_d.type };
                DA_PUSH(c.globals, c.global_count, c.global_cap, gs);
                break;
            }
            case DECL_PREPROC: {
                const char *pp = d->u.preproc;
                if (pp && strstr(pp, "pragma") && strstr(pp, "pack")) {
                    const char *lp = strchr(strstr(pp, "pack"), '(');
                    if (lp) {
                        if (strstr(lp, "pop")) {
                            if (pack_depth > 0) pack_depth--;
                        } else {
                            const char *q = lp + 1;
                            while (*q == ' ' || *q == '\t') q++;
                            if (*q == ')') {
                                pack_depth = 0; /* #pragma pack() resets */
                            } else {
                                pack_depth++;
                            }
                        }
                    }
                }
                break;
            }
            case DECL_IMPORT:
            case DECL_ASM:
                break;
        }
    }

    /* Pass 2: Contagious linearity propagation (fixed point) */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < c.type_count; i++) {
            TypeSym *ts = &c.types[i];
            if (ts->is_linear) continue;
            if (ts->kind == TSYM_STRUCT) {
                Decl *sd = ts->decl;
                for (size_t f = 0; f < sd->u.struct_d.field_count; f++) {
                    if (is_type_linear(&c, sd->u.struct_d.fields[f].type, false)) {
                        ts->is_linear = true;
                        changed = true;
                        break;
                    }
                }
            } else if (ts->kind == TSYM_CHOICE) {
                Decl *cd = ts->decl;
                for (size_t v = 0; v < cd->u.choice_d.variant_count; v++) {
                    VariantDecl *vd = &cd->u.choice_d.variants[v];
                    for (size_t f = 0; f < vd->field_count; f++) {
                        if (is_type_linear(&c, vd->fields[f].type, false)) {
                            ts->is_linear = true;
                            changed = true;
                            break;
                        }
                    }
                    if (ts->is_linear) break;
                }
            }
        }
    }

    /* Pass 2b: Reject raw arrays and slices of linear types in structs, functions, and globals */
    if (!find_type(&c, "Allocator")) {
        Decl *ad = (Decl *)calloc(1, sizeof(Decl));
        ad->kind = DECL_STRUCT;
        ad->u.struct_d.name = ce_strdup("Allocator");
        ad->u.struct_d.is_linear = true;
        ad->u.struct_d.field_count = 3;
        ad->u.struct_d.fields = (FieldDecl *)calloc(3, sizeof(FieldDecl));
        ad->u.struct_d.fields[0].name = ce_strdup("ce_i_ctx");
        ad->u.struct_d.fields[0].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        ad->u.struct_d.fields[0].type->base_name = ce_strdup("void");
        ad->u.struct_d.fields[0].type->pointer_depth = 1;
        ad->u.struct_d.fields[1].name = ce_strdup("ce_i_grow");
        ad->u.struct_d.fields[1].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        ad->u.struct_d.fields[1].type->base_name = ce_strdup("void");
        ad->u.struct_d.fields[1].type->pointer_depth = 1;
        ad->u.struct_d.fields[1].type->is_fn_ptr = true;
        ad->u.struct_d.fields[2].name = ce_strdup("ce_i_free");
        ad->u.struct_d.fields[2].type = (TypeRef *)calloc(1, sizeof(TypeRef));
        ad->u.struct_d.fields[2].type->base_name = ce_strdup("void");
        ad->u.struct_d.fields[2].type->is_fn_ptr = true;
        TypeSym ats = {0};
        ats.name = ad->u.struct_d.name;
        ats.kind = TSYM_STRUCT;
        ats.is_linear = true;
        ats.is_explicit_linear = true;
        ats.decl = ad;
        DA_PUSH(c.types, c.type_count, c.type_cap, ats);
    }
    for (size_t i = 0; i < prog->count; i++) {
        Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        if (d->kind == DECL_STRUCT) {
            for (size_t f = 0; f < d->u.struct_d.field_count; f++) {
                FieldDecl *fd = &d->u.struct_d.fields[f];
                bool flin = is_type_linear(&c, fd->type, false);
                if (fd->type->is_array && flin) {
                    check_error(&c, fd->line,
                                "raw array of linear type '%s' is not allowed in struct '%s'",
                                fd->type->base_name, d->u.struct_d.name ? d->u.struct_d.name : "<anon>");
                } else if (flin && !fd->is_linear_decl) {
                    check_error(&c, fd->line,
                                "linear field '%s.%s' of type '%s' must be declared with 'linear'",
                                d->u.struct_d.name ? d->u.struct_d.name : "<anon>",
                                fd->name ? fd->name : "?", fd->type->base_name);
                } else if (!flin && fd->is_linear_decl) {
                    check_error(&c, fd->line,
                                "field '%s.%s' is marked 'linear' but type '%s' is not linear",
                                d->u.struct_d.name ? d->u.struct_d.name : "<anon>",
                                fd->name ? fd->name : "?", fd->type->base_name);
                }
                if (is_slice_of_linear(&c, fd->type)) {
                    check_error(&c, fd->line,
                                "slice of linear type '%s' is not allowed in struct '%s'",
                                fd->type->base_name, d->u.struct_d.name ? d->u.struct_d.name : "<anon>");
                }
                if (is_list_of_linear(&c, fd->type) && !fd->type->is_linear_list) {
                    check_error(&c, fd->line,
                                "list of linear type '%s' must be declared with 'linear [..]%s' in struct '%s'",
                                fd->type->base_name, fd->type->base_name, d->u.struct_d.name ? d->u.struct_d.name : "<anon>");
                }
            }
        } else if (d->kind == DECL_FUNC) {
            bool rlin = is_type_linear(&c, d->u.func_d.ret_type, false);
            if (rlin && !d->u.func_d.returns_linear) {
                check_error(&c, d->line,
                            "linear return type '%s' of function '%s' must be declared with 'linear'",
                            d->u.func_d.ret_type->base_name, d->u.func_d.name);
            } else if (!rlin && d->u.func_d.returns_linear &&
                       !(d->u.func_d.is_extern && d->u.func_d.ret_type->pointer_depth > 0)) {
                check_error(&c, d->line,
                            "function '%s' is marked 'linear' but return type '%s' is not linear",
                            d->u.func_d.name, d->u.func_d.ret_type->base_name);
            }
            for (size_t p = 0; p < d->u.func_d.param_count; p++) {
                ParamDecl *pd = &d->u.func_d.params[p];
                if (is_slice_of_linear(&c, pd->type)) {
                    check_error(&c, pd->line,
                                "slice of linear type '%s' is not allowed",
                                pd->type->base_name);
                }
                if (is_list_of_linear(&c, pd->type) && !pd->type->is_linear_list) {
                    check_error(&c, pd->line,
                                "list of linear type '%s' must be declared with 'linear [..]%s'",
                                pd->type->base_name, pd->type->base_name);
                }
                bool plin = is_type_linear(&c, pd->type, false);
                if (pd->is_borrow) {
                    if (pd->is_linear_decl) {
                        check_error(&c, pd->line,
                                    "borrow parameter '%s' in '%s' does not need 'linear' (use 'borrow %s %s')",
                                    pd->name ? pd->name : "?", d->u.func_d.name,
                                    pd->type->base_name, pd->name ? pd->name : "?");
                    }
                } else if (plin && !pd->is_linear_decl) {
                    check_error(&c, pd->line,
                                "consuming linear parameter '%s' of type '%s' in '%s' must be declared with 'linear'",
                                pd->name ? pd->name : "?", pd->type->base_name, d->u.func_d.name);
                } else if (!plin && pd->is_linear_decl) {
                    check_error(&c, pd->line,
                                "parameter '%s' in '%s' is marked 'linear' but type '%s' is not linear",
                                pd->name ? pd->name : "?", d->u.func_d.name, pd->type->base_name);
                }
            }
        } else if (d->kind == DECL_GLOBAL_VAR) {
            if (d->u.var_d.type->is_array && is_type_linear(&c, d->u.var_d.type, false)) {
                check_error(&c, d->line,
                            "raw array of linear type '%s' is not allowed",
                            d->u.var_d.type->base_name);
            }
            if (is_slice_of_linear(&c, d->u.var_d.type)) {
                check_error(&c, d->line,
                            "slice of linear type '%s' is not allowed",
                            d->u.var_d.type->base_name);
            }
        }
    }

    /* Pass 3: Check every function body */
    c.track_uses = true;
    for (size_t i = 0; i < prog->count; i++) {
        Decl *d = prog->decls[i];
        if (d->is_imported) continue;
        if (d->kind == DECL_STRUCT) {
            for (size_t f = 0; f < d->u.struct_d.field_count; f++) {
                if (d->u.struct_d.fields[f].type) find_type(&c, d->u.struct_d.fields[f].type->base_name);
            }
        } else if (d->kind == DECL_CHOICE) {
            for (size_t v = 0; v < d->u.choice_d.variant_count; v++) {
                for (size_t f = 0; f < d->u.choice_d.variants[v].field_count; f++) {
                    if (d->u.choice_d.variants[v].fields[f].type) {
                        find_type(&c, d->u.choice_d.variants[v].fields[f].type->base_name);
                    }
                }
            }
        } else if (d->kind == DECL_TYPEDEF) {
            if (d->u.typedef_d.target) find_type(&c, d->u.typedef_d.target->base_name);
        } else if (d->kind == DECL_GLOBAL_VAR) {
            if (d->u.var_d.type) find_type(&c, d->u.var_d.type->base_name);
        } else if (d->kind == DECL_FUNC && d->u.func_d.body) {
            if (d->u.func_d.ret_type) find_type(&c, d->u.func_d.ret_type->base_name);
            for (size_t p = 0; p < d->u.func_d.param_count; p++) {
                if (d->u.func_d.params[p].type) find_type(&c, d->u.func_d.params[p].type->base_name);
            }
        }
    }

    for (size_t i = 0; i < prog->count; i++) {
        if (prog->decls[i]->kind == DECL_FUNC && prog->decls[i]->u.func_d.body) {
            check_function(&c, prog->decls[i]);
        }
    }

    for (size_t i = 0; i < c.func_count; i++) {
        FuncSym *fs = &c.funcs[i];
        if (fs->decl && !fs->decl->is_imported && fs->decl->u.func_d.is_extern && !fs->decl->u.func_d.body && !fs->is_used) {
            check_error(&c, fs->decl->line, "unused extern function '%s'", fs->name);
        }
    }
    for (size_t i = 0; i < c.type_count; i++) {
        TypeSym *ts = &c.types[i];
        if (ts->kind == TSYM_EXTERN && ts->decl && !ts->decl->is_imported && !ts->is_used) {
            check_error(&c, ts->decl->line, "unused extern type '%s'", ts->name);
        }
    }

    return c.err_count;
}
