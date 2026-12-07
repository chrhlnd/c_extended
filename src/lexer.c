#include "ce.h"
#include <ctype.h>

/* =========================================================================
 * Chained Bump Arena (64 KB blocks, 8-byte aligned)
 * ========================================================================= */
#define CE_ARENA_BLOCK_SIZE (64 * 1024)

typedef struct CeArenaBlock {
    struct CeArenaBlock *next;
    size_t cap;
    size_t used;
    unsigned char data[];
} CeArenaBlock;

static CeArenaBlock *g_arena_head = NULL;

void *ce_alloc(size_t size) {
    if (size == 0) size = 1;
    size_t aligned = (size + 7) & ~((size_t)7);
    if (!g_arena_head || g_arena_head->used + aligned > g_arena_head->cap) {
        size_t bcap = aligned > CE_ARENA_BLOCK_SIZE ? aligned : CE_ARENA_BLOCK_SIZE;
        CeArenaBlock *b = (CeArenaBlock *)malloc(sizeof(CeArenaBlock) + bcap);
        if (!b) {
            fprintf(stderr, "ce: out of memory\n");
            exit(1);
        }
        b->next = g_arena_head;
        b->cap = bcap;
        b->used = 0;
        g_arena_head = b;
    }
    void *ptr = g_arena_head->data + g_arena_head->used;
    g_arena_head->used += aligned;
    memset(ptr, 0, size);
    return ptr;
}

void ce_arena_free_all(void) {
    CeArenaBlock *b = g_arena_head;
    while (b) {
        CeArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    g_arena_head = NULL;
}

char *ce_strndup(const char *s, size_t n) {
    char *p = (char *)ce_alloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *ce_strdup(const char *s) {
    return ce_strndup(s, strlen(s));
}

static TokenKind lookup_keyword(const char *s, size_t len) {
    struct { const char *kw; TokenKind kind; } table[] = {
        {"struct",     TOK_KW_STRUCT},
        {"typedef",    TOK_KW_TYPEDEF},
        {"enum",       TOK_KW_ENUM},
        {"extern",     TOK_KW_EXTERN},
        {"static",     TOK_KW_STATIC},
        {"const",      TOK_KW_CONST},
        {"volatile",   TOK_KW_VOLATILE},
        {"__volatile__", TOK_KW_VOLATILE},
        {"__asm__",    TOK_KW_ASM},
        {"__asm",      TOK_KW_ASM},
        {"asm",        TOK_KW_ASM},
        {"void",       TOK_KW_VOID},
        {"if",         TOK_KW_IF},
        {"else",       TOK_KW_ELSE},
        {"while",      TOK_KW_WHILE},
        {"do",         TOK_KW_DO},
        {"for",        TOK_KW_FOR},
        {"switch",     TOK_KW_SWITCH},
        {"case",       TOK_KW_CASE},
        {"default",    TOK_KW_DEFAULT},
        {"break",      TOK_KW_BREAK},
        {"continue",   TOK_KW_CONTINUE},
        {"return",     TOK_KW_RETURN},
        {"goto",       TOK_KW_GOTO},
        {"sizeof",     TOK_KW_SIZEOF},
        {"linear",     TOK_KW_LINEAR},
        {"choice",     TOK_KW_CHOICE},
        {"boundary",   TOK_KW_BOUNDARY},
        {"import",     TOK_KW_IMPORT},
        {"defer",      TOK_KW_DEFER},
        {"cancel",     TOK_KW_CANCEL},
        {"forget",     TOK_KW_FORGET},
        {"transition", TOK_KW_TRANSITION},
        {"borrow",     TOK_KW_BORROW},
        {"compact",    TOK_KW_COMPACT},
        {"restrict",   TOK_KW_RESTRICT},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strlen(table[i].kw) == len && memcmp(s, table[i].kw, len) == 0) {
            return table[i].kind;
        }
    }
    return TOK_IDENT;
}

static void push_tok(TokenList *list, TokenKind kind, const char *start, size_t len, int line, int col) {
    Token t;
    t.kind = kind;
    t.text = ce_strndup(start, len);
    t.line = line;
    t.col = col;
    DA_PUSH(list->items, list->count, list->cap, t);
}

TokenList ce_lex(const char *src, const char *filename, int *err_count) {
    TokenList list = {0};
    size_t i = 0;
    size_t len = strlen(src);
    int line = 1;
    int col = 1;
    bool at_line_start = true;

    while (i < len) {
        char c = src[i];

        /* Whitespace */
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            col++;
            continue;
        }
        if (c == '\n') {
            i++;
            line++;
            col = 1;
            at_line_start = true;
            continue;
        }

        /* Line comment */
        if (c == '/' && i + 1 < len && src[i + 1] == '/') {
            while (i < len && src[i] != '\n') {
                i++;
                col++;
            }
            continue;
        }

        /* Block comment */
        if (c == '/' && i + 1 < len && src[i + 1] == '*') {
            int start_line = line;
            i += 2;
            col += 2;
            bool closed = false;
            while (i + 1 < len) {
                if (src[i] == '*' && src[i + 1] == '/') {
                    i += 2;
                    col += 2;
                    closed = true;
                    break;
                }
                if (src[i] == '\n') {
                    line++;
                    col = 1;
                } else {
                    col++;
                }
                i++;
            }
            if (!closed) {
                fprintf(stderr, "%s:%d: error: unterminated block comment\n", filename, start_line);
                (*err_count)++;
                break;
            }
            continue;
        }

        /* Preprocessor line (passthrough) */
        if (c == '#' && at_line_start) {
            size_t start = i;
            int start_line = line;
            int start_col = col;
            while (i < len) {
                if (src[i] == '\\' && i + 1 < len && src[i + 1] == '\n') {
                    i += 2;
                    line++;
                    col = 1;
                    continue;
                }
                if (src[i] == '\\' && i + 2 < len && src[i + 1] == '\r' && src[i + 2] == '\n') {
                    i += 3;
                    line++;
                    col = 1;
                    continue;
                }
                if (src[i] == '\n') {
                    break;
                }
                i++;
                col++;
            }
            size_t plen = i - start;
            while (plen > 0 && src[start + plen - 1] == '\r') plen--;
            push_tok(&list, TOK_PREPROC, src + start, plen, start_line, start_col);
            continue;
        }

        at_line_start = false;
        int start_line = line;
        int start_col = col;

        /* Wide / UTF string & char literals: L"...", L'...', u"...", U"...", u8"..." */
        if (((c == 'L' || c == 'u' || c == 'U') && i + 1 < len && (src[i + 1] == '"' || src[i + 1] == '\'')) ||
            (c == 'u' && i + 2 < len && src[i + 1] == '8' && src[i + 2] == '"')) {
            size_t start = i;
            size_t prefix_len = (c == 'u' && i + 2 < len && src[i + 1] == '8' && src[i + 2] == '"') ? 2 : 1;
            char quote = src[i + prefix_len];
            i += prefix_len + 1;
            col += (int)(prefix_len + 1);
            while (i < len && src[i] != quote) {
                if (src[i] == '\\' && i + 1 < len) {
                    i += 2;
                    col += 2;
                    continue;
                }
                if (src[i] == '\n') {
                    fprintf(stderr, "%s:%d:%d: error: unterminated %s literal\n",
                            filename, start_line, start_col, quote == '"' ? "string" : "char");
                    (*err_count)++;
                    break;
                }
                i++;
                col++;
            }
            if (i < len && src[i] == quote) {
                i++;
                col++;
            }
            push_tok(&list, quote == '"' ? TOK_STR_LIT : TOK_CHAR_LIT,
                     src + start, i - start, start_line, start_col);
            continue;
        }

        /* Identifiers & keywords */
        if (isalpha((unsigned char)c) || c == '_') {
            size_t start = i;
            while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_')) {
                i++;
                col++;
            }
            TokenKind kind = lookup_keyword(src + start, i - start);
            push_tok(&list, kind, src + start, i - start, start_line, start_col);
            continue;
        }

        /* Numbers (decimal, hex, float with optional scientific exponent) */
        if (isdigit((unsigned char)c) ||
            (c == '.' && i + 1 < len && isdigit((unsigned char)src[i + 1]))) {
            size_t start = i;
            bool is_float = false;
            if (c == '0' && i + 1 < len && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                col += 2;
                while (i < len && isxdigit((unsigned char)src[i])) {
                    i++;
                    col++;
                }
                if (i < len && src[i] == '.' && i + 1 < len && isxdigit((unsigned char)src[i + 1])) {
                    is_float = true;
                    i++;
                    col++;
                    while (i < len && isxdigit((unsigned char)src[i])) {
                        i++;
                        col++;
                    }
                }
                if (i < len && (src[i] == 'p' || src[i] == 'P')) {
                    size_t ep = i + 1;
                    if (ep < len && (src[ep] == '+' || src[ep] == '-')) ep++;
                    if (ep < len && isdigit((unsigned char)src[ep])) {
                        is_float = true;
                        col += (int)(ep - i);
                        i = ep;
                        while (i < len && isdigit((unsigned char)src[i])) {
                            i++;
                            col++;
                        }
                    }
                }
            } else {
                if (c == '.') {
                    is_float = true;
                    i++;
                    col++;
                    while (i < len && isdigit((unsigned char)src[i])) {
                        i++;
                        col++;
                    }
                } else {
                    while (i < len && isdigit((unsigned char)src[i])) {
                        i++;
                        col++;
                    }
                    if (i < len && src[i] == '.' && i + 1 < len && isdigit((unsigned char)src[i + 1])) {
                        is_float = true;
                        i++;
                        col++;
                        while (i < len && isdigit((unsigned char)src[i])) {
                            i++;
                            col++;
                        }
                    }
                }
                if (i < len && (src[i] == 'e' || src[i] == 'E')) {
                    size_t ep = i + 1;
                    if (ep < len && (src[ep] == '+' || src[ep] == '-')) ep++;
                    if (ep < len && isdigit((unsigned char)src[ep])) {
                        is_float = true;
                        col += (int)(ep - i);
                        i = ep;
                        while (i < len && isdigit((unsigned char)src[i])) {
                            i++;
                            col++;
                        }
                    }
                }
            }
            /* Suffixes (u, l, ll, f, etc.) */
            while (i < len && (isalpha((unsigned char)src[i]))) {
                if (src[i] == 'f' || src[i] == 'F') is_float = true;
                i++;
                col++;
            }
            push_tok(&list, is_float ? TOK_FLOAT_LIT : TOK_INT_LIT, src + start, i - start, start_line, start_col);
            continue;
        }

        /* String literal */
        if (c == '"') {
            size_t start = i;
            i++;
            col++;
            while (i < len && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < len) {
                    i += 2;
                    col += 2;
                    continue;
                }
                if (src[i] == '\n') {
                    fprintf(stderr, "%s:%d:%d: error: unterminated string literal\n", filename, start_line, start_col);
                    (*err_count)++;
                    break;
                }
                i++;
                col++;
            }
            if (i < len && src[i] == '"') {
                i++;
                col++;
            }
            push_tok(&list, TOK_STR_LIT, src + start, i - start, start_line, start_col);
            continue;
        }

        /* Char literal */
        if (c == '\'') {
            size_t start = i;
            i++;
            col++;
            while (i < len && src[i] != '\'') {
                if (src[i] == '\\' && i + 1 < len) {
                    i += 2;
                    col += 2;
                    continue;
                }
                i++;
                col++;
            }
            if (i < len && src[i] == '\'') {
                i++;
                col++;
            }
            push_tok(&list, TOK_CHAR_LIT, src + start, i - start, start_line, start_col);
            continue;
        }

        /* 3-char operators */
        if (c == '.' && i + 2 < len && src[i + 1] == '.' && src[i + 2] == '.') {
            push_tok(&list, TOK_ELLIPSIS, "...", 3, start_line, start_col);
            i += 3;
            col += 3;
            continue;
        }
        if (c == '<' && i + 2 < len && src[i + 1] == '<' && src[i + 2] == '=') {
            push_tok(&list, TOK_SHL_EQ, "<<=", 3, start_line, start_col);
            i += 3;
            col += 3;
            continue;
        }
        if (c == '>' && i + 2 < len && src[i + 1] == '>' && src[i + 2] == '=') {
            push_tok(&list, TOK_SHR_EQ, ">>=", 3, start_line, start_col);
            i += 3;
            col += 3;
            continue;
        }

        /* 2-char operators */
        if (i + 1 < len) {
            char n = src[i + 1];
            TokenKind k2 = TOK_EOF;
            if (c == ':' && n == ':') k2 = TOK_COLONCOLON;
            else if (c == '.' && n == '.') k2 = TOK_DOTDOT;
            else if (c == '-' && n == '>') k2 = TOK_ARROW;
            else if (c == '=' && n == '=') k2 = TOK_EQ;
            else if (c == '!' && n == '=') k2 = TOK_NEQ;
            else if (c == '<' && n == '=') k2 = TOK_LE;
            else if (c == '>' && n == '=') k2 = TOK_GE;
            else if (c == '&' && n == '&') k2 = TOK_AND;
            else if (c == '|' && n == '|') k2 = TOK_OR;
            else if (c == '+' && n == '+') k2 = TOK_PLUSPLUS;
            else if (c == '-' && n == '-') k2 = TOK_MINUSMINUS;
            else if (c == '+' && n == '=') k2 = TOK_PLUS_EQ;
            else if (c == '-' && n == '=') k2 = TOK_MINUS_EQ;
            else if (c == '*' && n == '=') k2 = TOK_STAR_EQ;
            else if (c == '/' && n == '=') k2 = TOK_SLASH_EQ;
            else if (c == '%' && n == '=') k2 = TOK_PERCENT_EQ;
            else if (c == '|' && n == '=') k2 = TOK_PIPE_EQ;
            else if (c == '&' && n == '=') k2 = TOK_AMP_EQ;
            else if (c == '^' && n == '=') k2 = TOK_CARET_EQ;
            else if (c == '<' && n == '<') k2 = TOK_SHL;
            else if (c == '>' && n == '>') k2 = TOK_SHR;

            if (k2 != TOK_EOF) {
                push_tok(&list, k2, src + i, 2, start_line, start_col);
                i += 2;
                col += 2;
                continue;
            }
        }

        /* 1-char operators & punctuation */
        TokenKind k1 = TOK_EOF;
        switch (c) {
            case '(': k1 = TOK_LPAREN; break;
            case ')': k1 = TOK_RPAREN; break;
            case '{': k1 = TOK_LBRACE; break;
            case '}': k1 = TOK_RBRACE; break;
            case '[': k1 = TOK_LBRACKET; break;
            case ']': k1 = TOK_RBRACKET; break;
            case ';': k1 = TOK_SEMI; break;
            case ',': k1 = TOK_COMMA; break;
            case '.': k1 = TOK_DOT; break;
            case ':': k1 = TOK_COLON; break;
            case '?': k1 = TOK_QUESTION; break;
            case '=': k1 = TOK_ASSIGN; break;
            case '+': k1 = TOK_PLUS; break;
            case '-': k1 = TOK_MINUS; break;
            case '*': k1 = TOK_STAR; break;
            case '/': k1 = TOK_SLASH; break;
            case '%': k1 = TOK_PERCENT; break;
            case '<': k1 = TOK_LT; break;
            case '>': k1 = TOK_GT; break;
            case '!': k1 = TOK_NOT; break;
            case '&': k1 = TOK_AMP; break;
            case '|': k1 = TOK_PIPE; break;
            case '^': k1 = TOK_CARET; break;
            case '~': k1 = TOK_TILDE; break;
            default: break;
        }
        if (k1 != TOK_EOF) {
            push_tok(&list, k1, src + i, 1, start_line, start_col);
            i++;
            col++;
            continue;
        }

        fprintf(stderr, "%s:%d:%d: error: unexpected character '%c'\n", filename, start_line, start_col, c);
        (*err_count)++;
        i++;
        col++;
    }

    push_tok(&list, TOK_EOF, "", 0, line, col);
    return list;
}
