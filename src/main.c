#include "ce.h"

char *ce_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)sz, f);
    buf[nread] = '\0';
    fclose(f);
    return buf;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: ce <input.ce> [-o <output.c>] [--emit-header <output.h>] [--check-only]\n"
            "\n"
            "Options:\n"
            "  -o <file>              Write generated C99 to <file> (default: stdout;\n"
            "                         also auto-emits sibling .h header)\n"
            "  --emit-header <file>   Explicitly write generated module header to <file>\n"
            "  --check-only           Run parser and linear/typestate checker without emitting C\n");
}

int main(int argc, char **argv) {
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *hdr_path = NULL;
    bool check_only = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--emit-header") == 0 && i + 1 < argc) {
            hdr_path = argv[++i];
        } else if (strcmp(argv[i], "--check-only") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (!in_path) {
            in_path = argv[i];
        } else {
            fprintf(stderr, "ce: unexpected argument '%s'\n", argv[i]);
            usage();
            return 1;
        }
    }

    if (!in_path) {
        usage();
        return 1;
    }

    char *src = ce_read_file(in_path);
    if (!src) {
        fprintf(stderr, "ce: cannot open '%s'\n", in_path);
        return 1;
    }

    int err_count = 0;
    TokenList toks = ce_lex(src, in_path, &err_count);
    if (err_count > 0) {
        fprintf(stderr, "ce: %d lex error(s)\n", err_count);
        free(src);
        return 1;
    }

    Program *prog = ce_parse(&toks, in_path, &err_count);
    if (err_count > 0) {
        fprintf(stderr, "ce: %d parse error(s)\n", err_count);
        free(src);
        return 1;
    }
    prog->source = src;

    int check_errs = ce_check(prog);
    if (check_errs > 0) {
        fprintf(stderr, "ce: %d check error(s)\n", check_errs);
        free(src);
        return 1;
    }

    if (!check_only) {
        FILE *out = stdout;
        if (out_path) {
            out = fopen(out_path, "wb");
            if (!out) {
                fprintf(stderr, "ce: cannot open output '%s'\n", out_path);
                free(src);
                return 1;
            }
        }
        ce_codegen(prog, out);
        if (out_path) fclose(out);

        /* Emit module header (.h) if requested or auto-derived from -o <foo>.c */
        char auto_hdr[512];
        const char *target_hdr = hdr_path;
        if (!target_hdr && out_path) {
            size_t olen = strlen(out_path);
            if (olen > 2 && strcmp(out_path + olen - 2, ".c") == 0 && olen < sizeof(auto_hdr)) {
                memcpy(auto_hdr, out_path, olen - 2);
                strcpy(auto_hdr + olen - 2, ".h");
                target_hdr = auto_hdr;
            }
        }
        if (target_hdr) {
            FILE *hout = fopen(target_hdr, "wb");
            if (!hout) {
                fprintf(stderr, "ce: cannot open header output '%s'\n", target_hdr);
                free(src);
                return 1;
            }
            ce_codegen_header(prog, hout);
            fclose(hout);
        }
    }

    free(src);
    return 0;
}
