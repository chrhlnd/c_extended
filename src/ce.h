#ifndef CE_H
#define CE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Dynamic Array Helper
 * ========================================================================= */
#define DA_PUSH(arr, count, cap, item)                                         \
    do {                                                                       \
        if ((count) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                     \
            (arr) = realloc((arr), (cap) * sizeof(*(arr)));                    \
            if (!(arr)) {                                                      \
                fprintf(stderr, "ce: out of memory\n");                        \
                exit(1);                                                       \
            }                                                                  \
        }                                                                      \
        (arr)[(count)++] = (item);                                             \
    } while (0)

/* =========================================================================
 * Bump Arena Allocator (Frontend AST, Tokens & Strings)
 * ========================================================================= */
void *ce_alloc(size_t size);
void ce_arena_free_all(void);
char *ce_strndup(const char *s, size_t n);
char *ce_strdup(const char *s);

/* =========================================================================
 * Lexer / Tokens
 * ========================================================================= */
typedef enum {
    TOK_EOF = 0,
    TOK_PREPROC, /* Raw preprocessor line e.g. #include <stdio.h> */
    TOK_IDENT,
    TOK_INT_LIT,
    TOK_FLOAT_LIT,
    TOK_STR_LIT,
    TOK_CHAR_LIT,

    /* Keywords - C core */
    TOK_KW_STRUCT,
    TOK_KW_TYPEDEF,
    TOK_KW_ENUM,
    TOK_KW_EXTERN,
    TOK_KW_STATIC,
    TOK_KW_CONST,
    TOK_KW_VOLATILE,
    TOK_KW_ASM,
    TOK_KW_VOID,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_WHILE,
    TOK_KW_DO,
    TOK_KW_FOR,
    TOK_KW_SWITCH,
    TOK_KW_CASE,
    TOK_KW_DEFAULT,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_RETURN,
    TOK_KW_GOTO,
    TOK_KW_SIZEOF,

    /* Keywords - C Extended (Higher RAII + Typestate) */
    TOK_KW_LINEAR,
    TOK_KW_CHOICE,
    TOK_KW_BOUNDARY,
    TOK_KW_IMPORT,
    TOK_KW_DEFER,
    TOK_KW_CANCEL,
    TOK_KW_FORGET,
    TOK_KW_TRANSITION,
    TOK_KW_TYPE,
    TOK_KW_BORROW,
    TOK_KW_COMPACT,
    TOK_KW_RESTRICT,

    /* Punctuation & Operators */
    TOK_LPAREN,    /* ( */
    TOK_RPAREN,    /* ) */
    TOK_LBRACE,    /* { */
    TOK_RBRACE,    /* } */
    TOK_LBRACKET,  /* [ */
    TOK_RBRACKET,  /* ] */
    TOK_SEMI,      /* ; */
    TOK_COMMA,     /* , */
    TOK_DOT,       /* . */
    TOK_DOTDOT,    /* .. */
    TOK_ELLIPSIS,  /* ... */
    TOK_COLON,     /* : */
    TOK_COLONCOLON,/* :: */
    TOK_ARROW,     /* -> */
    TOK_QUESTION,  /* ? */

    TOK_ASSIGN,    /* = */
    TOK_PLUS_EQ,   /* += */
    TOK_MINUS_EQ,  /* -= */
    TOK_STAR_EQ,   /* *= */
    TOK_SLASH_EQ,  /* /= */
    TOK_PERCENT_EQ,/* %= */
    TOK_PIPE_EQ,   /* |= */
    TOK_AMP_EQ,    /* &= */
    TOK_CARET_EQ,  /* ^= */
    TOK_SHL_EQ,    /* <<= */
    TOK_SHR_EQ,    /* >>= */

    TOK_PLUS,      /* + */
    TOK_MINUS,     /* - */
    TOK_STAR,      /* * */
    TOK_SLASH,     /* / */
    TOK_PERCENT,   /* % */
    TOK_PLUSPLUS,  /* ++ */
    TOK_MINUSMINUS,/* -- */

    TOK_EQ,        /* == */
    TOK_NEQ,       /* != */
    TOK_LT,        /* < */
    TOK_GT,        /* > */
    TOK_LE,        /* <= */
    TOK_GE,        /* >= */

    TOK_AND,       /* && */
    TOK_OR,        /* || */
    TOK_NOT,       /* ! */

    TOK_AMP,       /* & */
    TOK_PIPE,      /* | */
    TOK_CARET,     /* ^ */
    TOK_TILDE,     /* ~ */
    TOK_SHL,       /* << */
    TOK_SHR        /* >> */
} TokenKind;

typedef struct {
    TokenKind kind;
    const char *text; /* owned nul-terminated copy */
    int line;
    int col;
} Token;

typedef struct {
    Token *items;
    size_t count;
    size_t cap;
} TokenList;

TokenList ce_lex(const char *src, const char *filename, int *err_count);

/* =========================================================================
 * Type References (AST)
 * ========================================================================= */
#define CE_MAX_STATES 64

typedef struct {
    char *base_name;       /* e.g. "int", "size_t", "Socket", "FILE" */
    bool is_const;
    bool is_volatile;
    bool is_struct_kw;     /* written with 'struct Foo' */
    bool is_slice;         /* written as []T or const []T */
    bool is_list;          /* written as [..]T (linear dynamic list) */
    bool is_linear_list;   /* true when declared with 'linear [..]T' */
    int elem_ptr_depth;    /* pointer depth inside [](T) / [..](T) */
    int pointer_depth;     /* number of '*' */
    bool is_array;
    char *array_size_expr; /* optional raw text for fixed array size */

    /* Function pointer type: Ret ([call_conv] *name)(params) */
    bool is_fn_ptr;
    char *fn_ptr_call_conv;/* optional calling convention e.g. WINAPI / __stdcall */
    char *fn_ptr_params;   /* raw C parameter list text */

    /* Typestate arguments: e.g. Socket<Connected | WriteClosed> or Socket<_> */
    bool has_state_args;
    bool state_wildcard;   /* <_> */
    char **state_names;
    size_t state_count;
    size_t state_cap;
} TypeRef;

TypeRef *typeref_clone(const TypeRef *t);

/* =========================================================================
 * Expressions (AST)
 * ========================================================================= */
typedef enum {
    EXPR_INT,
    EXPR_FLOAT,
    EXPR_STR,
    EXPR_CHAR,
    EXPR_IDENT,
    EXPR_UNARY,
    EXPR_BINARY,
    EXPR_ASSIGN,
    EXPR_CALL,
    EXPR_MEMBER,      /* a.b or a->b */
    EXPR_INDEX,       /* a[i] */
    EXPR_SLICE_OP,    /* a[start..end] or a[start..] */
    EXPR_CAST,        /* (Type)expr */
    EXPR_SIZEOF,      /* sizeof(Type) or sizeof(expr) */
    EXPR_VA_ARG,      /* va_arg(ap, Type) */
    EXPR_STRUCT_LIT,  /* (Type){ .f = v, ... } or { .f = v, ... } */
    EXPR_CHOICE_LIT,  /* Choice::Variant { .f = v, ... } */
    EXPR_TRANSITION,  /* transition(expr, Type<State>) */
    EXPR_TERNARY      /* cond ? a : b */
} ExprKind;

typedef struct Expr Expr;

typedef struct {
    char *field_name; /* NULL for positional */
    Expr *value;
} FieldInit;

struct Expr {
    ExprKind kind;
    int line;
    int col;
    /* Union-typestate wrapping annotation (set by checker when widening concrete T<A> -> T<A|B>) */
    const char *wrap_state_type;
    int wrap_state_tag;
    bool unwrap_state_val;
    uint64_t resolved_state_mask;
    union {
        char *lit; /* INT, FLOAT, STR, CHAR, IDENT */
        struct {
            TokenKind op;
            bool is_postfix;
            bool is_compact_addr; /* &compact expr */
            Expr *operand;
        } unary;
        struct {
            TokenKind op;
            Expr *lhs;
            Expr *rhs;
        } binary;
        struct {
            TokenKind op; /* =, +=, -=, etc. */
            Expr *lhs;
            Expr *rhs;
            char *borrow_owner; /* non-NULL for: x = borrow(owner) expr */
        } assign;
        struct {
            Expr *callee;
            Expr **args;
            size_t arg_count;
            size_t arg_cap;
            char *resolved_slice_type; /* set by checker for slice()/str()/slice_array() */
            uint8_t alloc_arg0_kind;   /* 0=Allocator, 1=grow+free, 2=grow, 3=free */
            uint8_t alloc_arg1_kind;   /* used by list_move dst allocator */
        } call;
        struct {
            Expr *obj;
            char *member;
            bool is_arrow;
        } member;
        struct {
            Expr *obj;
            Expr *index;
            bool is_slice_index; /* set by checker when obj is a slice */
        } index;
        struct {
            Expr *obj;
            Expr *start; /* may be NULL (defaults to 0) */
            Expr *end;   /* may be NULL (defaults to obj.len) */
            char *resolved_slice_type; /* set by checker */
        } slice_op;
        struct {
            TypeRef *type;
            Expr *operand;
        } cast;
        struct {
            bool is_type;
            TypeRef *type;
            Expr *operand;
        } sizeof_e;
        struct {
            Expr *ap;
            TypeRef *type;
        } va_arg_e;
        struct {
            TypeRef *type; /* NULL for bare initializer list { ... } */
            FieldInit *inits;
            size_t init_count;
            size_t init_cap;
        } struct_lit;
        struct {
            char *choice_name;
            char *variant_name;
            FieldInit *inits;
            size_t init_count;
            size_t init_cap;
        } choice_lit;
        struct {
            Expr *target;
            TypeRef *new_type;
        } transition;
        struct {
            Expr *cond;
            Expr *then_e;
            Expr *else_e;
        } ternary;
        struct {
            bool state_auto_rebind; /* set by checker when break/continue auto-rebinds state-switch var */
            bool rebind_is_union;
            char *rebind_tsym;
            int rebind_tag;
            char *rebind_bind_name;
            Expr *rebind_scrutinee;
        } ctrl_s;
    } u;
};

/* =========================================================================
 * Statements (AST)
 * ========================================================================= */
typedef enum {
    STMT_BLOCK,
    STMT_VAR_DECL,
    STMT_MULTI_DECL,
    STMT_EXPR,
    STMT_IF,
    STMT_WHILE,
    STMT_DO_WHILE,
    STMT_FOR,
    STMT_SWITCH,
    STMT_CHOICE_BIND,
    STMT_RETURN,
    STMT_BREAK,
    STMT_CONTINUE,
    STMT_GOTO,
    STMT_LABEL,
    STMT_DEFER,
    STMT_CANCEL,
    STMT_FORGET,
    STMT_ASM,
    STMT_EMPTY
} StmtKind;

typedef struct Stmt Stmt;

typedef struct {
    bool is_default;
    bool is_choice_case;
    /* For choice case: case [Choice::]Variant(bind1, bind2): */
    char *choice_name;   /* optional qualifier */
    char *variant_name;
    char **bindings;
    int *binding_ref_kind; /* 0 = value, 1 = &field (scalar/struct ptr), 2 = field (array decay ptr) */
    size_t binding_count;
    size_t binding_cap;
    /* Resolved during typecheck for codegen: */
    char *resolved_choice_name;
    char **binding_field_names;
    TypeRef **binding_types;
    bool *binding_is_reassign;

    /* For state-switch case: case Type<State> [bind_name]: */
    bool is_state_case;
    TypeRef *state_type;
    char *state_bind_name;
    uint64_t state_mask;          /* resolved by checker */
    char *resolved_state_tsym;    /* resolved by checker */
    bool state_auto_rebind_end;   /* resolved by checker: end of case auto-rebinds */

    /* For plain integer case: case EXPR: */
    Expr *case_expr;

    Stmt **stmts;
    size_t stmt_count;
    size_t stmt_cap;
    int line;
    int col;
} SwitchCase;

struct Stmt {
    StmtKind kind;
    int line;
    int col;
    /* Union-typestate wrapping annotation (set by checker when widening concrete T<A> -> T<A|B>) */
    const char *wrap_state_type;
    int wrap_state_tag;
    bool unwrap_state_val;
    uint64_t resolved_state_mask;
    union {
        struct {
            Stmt **stmts;
            size_t count;
            size_t cap;
        } block;
        struct {
            TypeRef *type;
            char *name;
            Expr *init; /* may be NULL */
            char *borrow_owner; /* non-NULL for: T x = borrow(owner) expr; */
            bool is_linear_decl; /* true for: linear T x = ...; */
            char *prefix_attrs; /* optional __attribute__((...)) / __declspec(...) */
            char *suffix_attrs; /* optional trailing attributes */
        } var_decl;
        struct {
            Stmt **decls;
            size_t count;
            size_t cap;
        } multi_decl;
        struct {
            Expr *expr;
        } expr_s;
        struct {
            Expr *cond;
            Stmt *then_s;
            Stmt *else_s; /* may be NULL */
        } if_s;
        struct {
            Expr *cond;
            Stmt *body;
        } while_s;
        struct {
            Stmt *init; /* STMT_VAR_DECL or STMT_EXPR or NULL */
            Expr *cond; /* may be NULL */
            Expr *post; /* may be NULL */
            Stmt *body;
        } for_s;
        struct {
            Expr *scrutinee;
            bool is_choice_switch; /* resolved by checker */
            char *resolved_choice; /* resolved by checker */
            bool is_state_switch;  /* resolved by checker */
            char *resolved_state_tsym; /* resolved by checker */
            SwitchCase *cases;
            size_t case_count;
            size_t case_cap;
        } switch_s;
        struct {
            Expr *rhs;
            char *borrow_owner;    /* non-NULL for: Ok(x) = borrow(owner) expr else { ... }; */
            char *resolved_choice; /* resolved by checker */
            SwitchCase bind_case;  /* happy-path variant + bindings */
            SwitchCase *cases;     /* else { case ... } diverging arms */
            size_t case_count;
            size_t case_cap;
        } choice_bind;
        struct {
            Expr *expr; /* may be NULL */
            bool defer_first; /* defer return <expr>; */
            char *with_alias; /* optional internal alias ("__ce_with") for: return Variant { ... } { ... }; */
            Stmt *with_body;  /* STMT_BLOCK */
        } ret_s;
        struct {
            char *label;
        } goto_s;
        struct {
            char *label;
            Stmt *stmt; /* may be NULL */
        } label_s;
        struct {
            char *name; /* NULL for anonymous defer */
            Stmt *body;
        } defer_s;
        struct {
            char *name;
        } cancel_s;
        struct {
            Expr *target;
        } forget_s;
        struct {
            char *code;
        } asm_s;
        struct {
            bool state_auto_rebind; /* set by checker when break/continue auto-rebinds state-switch var */
            bool rebind_is_union;
            char *rebind_tsym;
            int rebind_tag;
            char *rebind_bind_name;
            Expr *rebind_scrutinee;
        } ctrl_s;
    } u;
};

/* =========================================================================
 * Top-level Declarations (AST)
 * ========================================================================= */
typedef struct {
    TypeRef *type;
    char *name;
    bool is_linear_decl; /* true for: linear T field; in struct */
    bool is_borrow;      /* true for: borrow T field; in choice variant */
    char *attrs;         /* optional __attribute__((...)) / __declspec(...) */
    int line;
} FieldDecl;

typedef struct {
    char *name;
    FieldDecl *fields;
    size_t field_count;
    size_t field_cap;
    int line;
} VariantDecl;

typedef struct {
    TypeRef *type;
    char *name; /* may be NULL in extern prototypes */
    bool is_borrow;
    bool is_restrict;
    bool is_linear_decl; /* true for: linear T param (consuming linear param) */
    char *borrow_owner; /* non-NULL for: borrow(owner_param) LinearType x */
    char *attrs;        /* optional __attribute__((...)) */
    int line;
} ParamDecl;

typedef enum {
    DECL_PREPROC,
    DECL_IMPORT,
    DECL_ASM,
    DECL_EXTERN_TYPE,
    DECL_STRUCT,
    DECL_CHOICE,
    DECL_TYPEDEF,
    DECL_ENUM,
    DECL_FUNC,
    DECL_GLOBAL_VAR
} DeclKind;

typedef struct {
    DeclKind kind;
    int line;
    int col;
    const char *origin_file;
    bool is_imported;
    /* Union-typestate wrapping annotation (set by checker when widening concrete T<A> -> T<A|B>) */
    const char *wrap_state_type;
    int wrap_state_tag;
    bool unwrap_state_val;
    uint64_t resolved_state_mask;
    union {
        char *preproc;     /* DECL_PREPROC */
        char *import_path; /* DECL_IMPORT */
        char *asm_code;    /* DECL_ASM */
        struct {
            char *name;
            bool is_linear;
            char **states;
            size_t state_count;
            size_t state_cap;
        } extern_type;
        struct {
            char *name;
            bool is_linear;
            bool is_compact;
            bool is_typedef;
            char *pre_attrs;  /* e.g. struct __attribute__((packed)) Foo */
            char *post_attrs; /* e.g. struct Foo { ... } __attribute__((aligned(16))) */
            char **states;
            size_t state_count;
            size_t state_cap;
            FieldDecl *fields;
            size_t field_count;
            size_t field_cap;
        } struct_d;
        struct {
            char *name;
            bool is_linear;
            bool is_compact;
            VariantDecl *variants;
            size_t variant_count;
            size_t variant_cap;
        } choice_d;
        struct {
            TypeRef *target;
            char *alias;
        } typedef_d;
        struct {
            char *name;
            char **items;
            Expr **values;
            size_t count;
            size_t cap;
        } enum_d;
        struct {
            bool is_extern;
            bool is_static;
            bool is_inline;
            bool is_boundary;
            bool returns_linear; /* e.g. extern linear FILE* fopen(...) */
            char *prefix_attrs;  /* e.g. __declspec(dllexport) __attribute__((noinline)) */
            char *call_conv;     /* e.g. WINAPI / CALLBACK / __stdcall / __attribute__((ms_abi)) */
            char *suffix_attrs;  /* e.g. __attribute__((noreturn)) after ')' */
            TypeRef *ret_type;
            char *name;
            char *borrow_ret_param; /* non-NULL for: borrow(param) T fn(...) */
            int borrow_param_idx;   /* resolved 0-based param index, or -1 */
            ParamDecl *params;
            size_t param_count;
            size_t param_cap;
            bool is_variadic;
            Stmt *body; /* NULL if prototype / extern */
        } func_d;
        struct {
            bool is_extern;
            bool is_static;
            char *prefix_attrs;
            char *suffix_attrs;
            TypeRef *type;
            char *name;
            Expr *init;
        } var_d;
        struct {
            bool state_auto_rebind; /* set by checker when break/continue auto-rebinds state-switch var */
            bool rebind_is_union;
            char *rebind_tsym;
            int rebind_tag;
            char *rebind_bind_name;
            Expr *rebind_scrutinee;
        } ctrl_s;
    } u;
} Decl;

typedef struct {
    const char *filename;
    const char *source;
    Decl **decls;
    size_t count;
    size_t cap;

    char **imported_paths;
    size_t imported_count;
    size_t imported_cap;
} Program;

/* =========================================================================
 * Compiler Passes
 * ========================================================================= */
char *ce_read_file(const char *path);
Program *ce_parse(const TokenList *tokens, const char *filename, int *err_count);
int ce_check(Program *prog);
void ce_slice_mangle(const TypeRef *tr, char *buf, size_t bufsz);
void ce_list_mangle(const TypeRef *tr, char *buf, size_t bufsz);
int ce_codegen(const Program *prog, FILE *out, const char *self_header);
int ce_codegen_header(const Program *prog, FILE *out);

#endif /* CE_H */
