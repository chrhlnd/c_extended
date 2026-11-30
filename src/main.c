#include "ce.h"
#ifdef _WIN32
#include <direct.h>
#define CE_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define CE_MKDIR(p) mkdir((p), 0755)
#endif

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

static void extract_stem(const char *path, char *out, size_t outsz) {
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *base = (s1 > s2 ? s1 : s2);
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t len = dot ? (size_t)(dot - base) : strlen(base);
    if (len >= outsz) len = outsz - 1;
    memcpy(out, base, len);
    out[len] = '\0';
}

static int compile_unit(const char *in_path, const char *c_out, const char *h_out, Program **out_prog) {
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

    if (c_out) {
        FILE *out = fopen(c_out, "wb");
        if (!out) {
            fprintf(stderr, "ce: cannot open output '%s'\n", c_out);
            free(src);
            return 1;
        }
        ce_codegen(prog, out);
        fclose(out);
    }

    if (h_out) {
        FILE *hout = fopen(h_out, "wb");
        if (!hout) {
            fprintf(stderr, "ce: cannot open header output '%s'\n", h_out);
            free(src);
            return 1;
        }
        ce_codegen_header(prog, hout);
        fclose(hout);
    }

    if (out_prog) {
        *out_prog = prog;
    } else {
        free(src);
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  ce <input.ce> [-o <output.c>] [--emit-header <output.h>] [--check-only]\n"
            "  ce build <entry.ce> [-o <out.exe>] [--cc <compiler>] [--keep-c] [cc flags...]\n"
            "\n"
            "Options:\n"
            "  -o <file>              Output .c (transpile mode) or executable (build mode)\n"
            "  --emit-header <file>   Explicitly write generated module header to <file>\n"
            "  --check-only           Run parser and linear/typestate checker without emitting C\n"
            "  --cc <compiler>        C compiler for 'ce build' (default: gcc)\n"
            "  --keep-c               Keep intermediate .ce_tmp/*.c and .h files after 'ce build'\n");
}

static int run_build_mode(int argc, char **argv) {
    const char *entry_path = NULL;
    const char *out_exe = NULL;
    const char *cc = "gcc";
    bool keep_c = false;

    const char **extra_flags = NULL;
    size_t extra_count = 0, extra_cap = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_exe = argv[++i];
        } else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) {
            cc = argv[++i];
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            keep_c = true;
        } else if (strcmp(argv[i], "--") == 0) {
            for (int j = i + 1; j < argc; j++) {
                DA_PUSH(extra_flags, extra_count, extra_cap, argv[j]);
            }
            break;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (argv[i][0] == '-') {
            /* Forward unknown flags like -lws2_32, -O2, -g straight to cc */
            DA_PUSH(extra_flags, extra_count, extra_cap, argv[i]);
        } else if (!entry_path) {
            entry_path = argv[i];
        } else {
            DA_PUSH(extra_flags, extra_count, extra_cap, argv[i]);
        }
    }

    if (!entry_path) {
        fprintf(stderr, "ce build: missing entry .ce file\n");
        usage();
        return 1;
    }

    char default_exe[256];
    if (!out_exe) {
        char stem[128];
        extract_stem(entry_path, stem, sizeof(stem));
#ifdef _WIN32
        snprintf(default_exe, sizeof(default_exe), "%s.exe", stem);
#else
        snprintf(default_exe, sizeof(default_exe), "%s", stem);
#endif
        out_exe = default_exe;
    }

    const char *tmp_dir = ".ce_tmp";
    CE_MKDIR(tmp_dir);

    /* 1. Compile entry module first to discover all transitive imports */
    char entry_stem[128];
    extract_stem(entry_path, entry_stem, sizeof(entry_stem));
    char entry_c[512], entry_h[512];
    snprintf(entry_c, sizeof(entry_c), "%s/%s.c", tmp_dir, entry_stem);
    snprintf(entry_h, sizeof(entry_h), "%s/%s.h", tmp_dir, entry_stem);

    Program *entry_prog = NULL;
    if (compile_unit(entry_path, entry_c, entry_h, &entry_prog) != 0) {
        return 1;
    }

    char **gen_c_files = NULL;
    size_t gen_c_count = 0, gen_c_cap = 0;
    char **gen_h_files = NULL;
    size_t gen_h_count = 0, gen_h_cap = 0;

    /* 2. Compile each imported module into .ce_tmp/<stem>.c + .h */
    for (size_t i = 0; i < entry_prog->imported_count; i++) {
        const char *mpath = entry_prog->imported_paths[i];
        char mstem[128];
        extract_stem(mpath, mstem, sizeof(mstem));
        char mc[512], mh[512];
        snprintf(mc, sizeof(mc), "%s/%s.c", tmp_dir, mstem);
        snprintf(mh, sizeof(mh), "%s/%s.h", tmp_dir, mstem);

        if (compile_unit(mpath, mc, mh, NULL) != 0) {
            return 1;
        }
        DA_PUSH(gen_c_files, gen_c_count, gen_c_cap, ce_strdup(mc));
        DA_PUSH(gen_h_files, gen_h_count, gen_h_cap, ce_strdup(mh));
    }

    DA_PUSH(gen_c_files, gen_c_count, gen_c_cap, ce_strdup(entry_c));
    DA_PUSH(gen_h_files, gen_h_count, gen_h_cap, ce_strdup(entry_h));

    /* 3. Assemble and invoke C compiler command */
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "%s -std=c99 -Wall -Wextra -Werror -I%s", cc, tmp_dir);
    for (size_t i = 0; i < gen_c_count; i++) {
        strncat(cmd, " \"", sizeof(cmd) - strlen(cmd) - 1);
        strncat(cmd, gen_c_files[i], sizeof(cmd) - strlen(cmd) - 1);
        strncat(cmd, "\"", sizeof(cmd) - strlen(cmd) - 1);
    }
    strncat(cmd, " -o \"", sizeof(cmd) - strlen(cmd) - 1);
    strncat(cmd, out_exe, sizeof(cmd) - strlen(cmd) - 1);
    strncat(cmd, "\"", sizeof(cmd) - strlen(cmd) - 1);

    for (size_t i = 0; i < extra_count; i++) {
        strncat(cmd, " ", sizeof(cmd) - strlen(cmd) - 1);
        strncat(cmd, extra_flags[i], sizeof(cmd) - strlen(cmd) - 1);
    }

    int rc = system(cmd);

    if (!keep_c) {
        for (size_t i = 0; i < gen_c_count; i++) remove(gen_c_files[i]);
        for (size_t i = 0; i < gen_h_count; i++) remove(gen_h_files[i]);
    }

    return rc == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    atexit(ce_arena_free_all);
    if (argc >= 2 && strcmp(argv[1], "build") == 0) {
        return run_build_mode(argc, argv);
    }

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

    if (check_only) {
        return compile_unit(in_path, NULL, NULL, NULL);
    }

    if (!out_path) {
        /* Emit to stdout */
        Program *prog = NULL;
        if (compile_unit(in_path, NULL, hdr_path, &prog) != 0) return 1;
        ce_codegen(prog, stdout);
        return 0;
    }

    char auto_hdr[512];
    const char *target_hdr = hdr_path;
    if (!target_hdr) {
        size_t olen = strlen(out_path);
        if (olen > 2 && strcmp(out_path + olen - 2, ".c") == 0 && olen < sizeof(auto_hdr)) {
            memcpy(auto_hdr, out_path, olen - 2);
            strcpy(auto_hdr + olen - 2, ".h");
            target_hdr = auto_hdr;
        }
    }

    return compile_unit(in_path, out_path, target_hdr, NULL);
}
