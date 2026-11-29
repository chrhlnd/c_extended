#include "ce.h"

static char *read_entire_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "ce: cannot open '%s'\n", path);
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
            "Usage: ce <input.ce> [-o <output.c>] [--check-only]\n"
            "\n"
            "Options:\n"
            "  -o <file>      Write generated C99 to <file> (default: stdout)\n"
            "  --check-only   Run parser and linear/typestate checker without emitting C\n");
}

int main(int argc, char **argv) {
    const char *in_path = NULL;
    const char *out_path = NULL;
    bool check_only = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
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

    char *src = read_entire_file(in_path);
    if (!src) return 1;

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
    }

    free(src);
    return 0;
}
