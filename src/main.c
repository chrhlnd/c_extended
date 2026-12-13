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

/* =========================================================================
 * Hashing, File Comparison & Write-If-Changed Helpers
 * ========================================================================= */
#define CE_FNV_OFFSET 0xcbf29ce484222325ULL
#define CE_FNV_PRIME  0x100000001b3ULL

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= CE_FNV_PRIME;
    }
    return h;
}

static uint64_t fnv1a_str(uint64_t h, const char *s) {
    if (s) {
        h = fnv1a_bytes(h, s, strlen(s));
    }
    unsigned char sep = 0xff;
    return fnv1a_bytes(h, &sep, 1);
}

static uint64_t fnv1a_u64(uint64_t h, uint64_t v) {
    unsigned char buf[8];
    for (int i = 0; i < 8; i++) {
        buf[i] = (unsigned char)((v >> (i * 8)) & 0xffU);
    }
    return fnv1a_bytes(h, buf, 8);
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static uint64_t fnv1a_file(uint64_t h, const char *path, bool *ok) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (ok) *ok = false;
        return h;
    }
    unsigned char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        h = fnv1a_bytes(h, buf, n);
    }
    fclose(f);
    if (ok) *ok = true;
    return h;
}

static bool files_equal(const char *path_a, const char *path_b) {
    FILE *fa = fopen(path_a, "rb");
    if (!fa) return false;
    FILE *fb = fopen(path_b, "rb");
    if (!fb) {
        fclose(fa);
        return false;
    }
    unsigned char ba[4096], bb[4096];
    bool same = true;
    for (;;) {
        size_t na = fread(ba, 1, sizeof(ba), fa);
        size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || (na > 0 && memcmp(ba, bb, na) != 0)) {
            same = false;
            break;
        }
        if (na == 0) break;
    }
    fclose(fa);
    fclose(fb);
    return same;
}

static bool commit_if_changed(const char *tmp_path, const char *dst_path) {
    if (file_exists(dst_path) && files_equal(tmp_path, dst_path)) {
        remove(tmp_path);
        return false;
    }
    remove(dst_path);
    if (rename(tmp_path, dst_path) != 0) {
        /* Fallback copy if rename fails across devices */
        char *data = ce_read_file(tmp_path);
        if (data) {
            FILE *out = fopen(dst_path, "wb");
            if (out) {
                fwrite(data, 1, strlen(data), out);
                fclose(out);
            }
            free(data);
        }
        remove(tmp_path);
    }
    return true;
}

static bool read_hash_file(const char *path, uint64_t *out_hash) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[32];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n < 16) return false;
    buf[n] = '\0';
    uint64_t val = 0;
    for (int i = 0; i < 16; i++) {
        char c = buf[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return false;
        val = (val << 4) | d;
    }
    *out_hash = val;
    return true;
}

static void write_hash_file(const char *path, uint64_t hash) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "%016llx\n", (unsigned long long)hash);
    fclose(f);
}

static uint64_t compute_compiler_hash(const char *argv0) {
    uint64_t h = fnv1a_str(CE_FNV_OFFSET, "ce-cache-v1");
    bool ok = false;
    if (argv0 && argv0[0]) {
        h = fnv1a_file(h, argv0, &ok);
        if (!ok) {
            char exe_path[512];
            snprintf(exe_path, sizeof(exe_path), "%s.exe", argv0);
            h = fnv1a_file(h, exe_path, &ok);
        }
        if (!ok) {
            h = fnv1a_str(h, argv0);
        }
    }
    return h;
}

/* =========================================================================
 * Path Normalization & Stem Extraction
 * ========================================================================= */
static void normalize_path(char *path) {
    for (char *p = path; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    char drive[3] = {0, 0, 0};
    char *s = path;
    if (s[0] && s[1] == ':') {
        drive[0] = s[0];
        drive[1] = ':';
        s += 2;
    }
    bool is_abs = (*s == '/');
    const char *segs[128];
    size_t seg_lens[128];
    int nseg = 0;

    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char *start = s;
        while (*s && *s != '/') s++;
        size_t len = (size_t)(s - start);
        if (len == 1 && start[0] == '.') {
            continue;
        } else if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (nseg > 0 && !(seg_lens[nseg - 1] == 2 && segs[nseg - 1][0] == '.' && segs[nseg - 1][1] == '.')) {
                nseg--;
            } else if (!is_abs && nseg < 128) {
                segs[nseg] = start;
                seg_lens[nseg] = len;
                nseg++;
            }
        } else if (nseg < 128) {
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

/* =========================================================================
 * Lightweight Import & Local C #include Scanner + Module Graph
 * ========================================================================= */
typedef struct {
    char *path;
    char *stem;
    uint64_t src_hash;
    bool src_ok;

    size_t *deps;
    size_t dep_count;
    size_t dep_cap;

    char **c_includes;
    size_t c_inc_count;
    size_t c_inc_cap;

    uint64_t obj_hash;
} BuildModule;

typedef struct {
    BuildModule *mods;
    size_t count;
    size_t cap;

    size_t *topo;
    size_t topo_count;
    size_t topo_cap;

    const char **inc_dirs;
    size_t inc_dir_count;
} BuildGraph;

static bool is_ident_start_ch(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_ch(char c) {
    return is_ident_start_ch(c) || (c >= '0' && c <= '9');
}

static void add_c_include(BuildModule *m, const char *path) {
    for (size_t i = 0; i < m->c_inc_count; i++) {
        if (strcmp(m->c_includes[i], path) == 0) return;
    }
    DA_PUSH(m->c_includes, m->c_inc_count, m->c_inc_cap, ce_strdup(path));
}

static void add_dep_idx(BuildModule *m, size_t dep_idx) {
    for (size_t i = 0; i < m->dep_count; i++) {
        if (m->deps[i] == dep_idx) return;
    }
    DA_PUSH(m->deps, m->dep_count, m->dep_cap, dep_idx);
}

static void scan_module_deps(const char *src, const char *mod_path,
                             const char **inc_dirs, size_t inc_dir_count,
                             char ***out_imports, size_t *out_imp_count, size_t *out_imp_cap,
                             BuildModule *m) {
    size_t i = 0;
    bool at_line_start = true;
    while (src[i]) {
        char c = src[i];
        if (c == '\n') {
            at_line_start = true;
            i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        if (c == '/' && src[i + 1] == '/') {
            i += 2;
            while (src[i] && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && src[i + 1] == '*') {
            i += 2;
            while (src[i] && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') at_line_start = true;
                i++;
            }
            if (src[i]) i += 2;
            continue;
        }
        if (at_line_start && c == '#') {
            size_t j = i + 1;
            while (src[j] == ' ' || src[j] == '\t') j++;
            if (strncmp(src + j, "include", 7) == 0 &&
                (src[j + 7] == ' ' || src[j + 7] == '\t' || src[j + 7] == '"')) {
                j += 7;
                while (src[j] == ' ' || src[j] == '\t') j++;
                if (src[j] == '"') {
                    j++;
                    size_t start = j;
                    while (src[j] && src[j] != '"' && src[j] != '\n') j++;
                    if (src[j] == '"' && j > start && (j - start) < 256) {
                        char inc[256];
                        memcpy(inc, src + start, j - start);
                        inc[j - start] = '\0';
                        char resolved[512];
                        resolve_relative_path(mod_path, inc, resolved, sizeof(resolved));
                        if (file_exists(resolved)) {
                            add_c_include(m, resolved);
                        } else {
                            for (size_t d = 0; d < inc_dir_count; d++) {
                                snprintf(resolved, sizeof(resolved), "%s/%s", inc_dirs[d], inc);
                                normalize_path(resolved);
                                if (file_exists(resolved)) {
                                    add_c_include(m, resolved);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            /* Skip rest of preprocessor line (handling line continuations) */
            while (src[i]) {
                if (src[i] == '\\' && src[i + 1] == '\r' && src[i + 2] == '\n') {
                    i += 3;
                } else if (src[i] == '\\' && src[i + 1] == '\n') {
                    i += 2;
                } else if (src[i] == '\n') {
                    break;
                } else {
                    i++;
                }
            }
            at_line_start = false;
            continue;
        }
        at_line_start = false;
        if (c == '"' || c == '\'') {
            char q = c;
            i++;
            while (src[i] && src[i] != q) {
                if (src[i] == '\\' && src[i + 1]) i += 2;
                else i++;
            }
            if (src[i]) i++;
            continue;
        }
        if (is_ident_start_ch(c)) {
            size_t start = i;
            while (is_ident_ch(src[i])) i++;
            size_t len = i - start;
            if (len == 6 && memcmp(src + start, "import", 6) == 0) {
                /* Skip whitespace and comments before string literal */
                size_t j = i;
                for (;;) {
                    while (src[j] == ' ' || src[j] == '\t' || src[j] == '\r' || src[j] == '\n') j++;
                    if (src[j] == '/' && src[j + 1] == '/') {
                        j += 2;
                        while (src[j] && src[j] != '\n') j++;
                    } else if (src[j] == '/' && src[j + 1] == '*') {
                        j += 2;
                        while (src[j] && !(src[j] == '*' && src[j + 1] == '/')) j++;
                        if (src[j]) j += 2;
                    } else {
                        break;
                    }
                }
                if (src[j] == '"') {
                    j++;
                    size_t sstart = j;
                    while (src[j] && src[j] != '"' && src[j] != '\n') {
                        if (src[j] == '\\' && src[j + 1]) j += 2;
                        else j++;
                    }
                    if (src[j] == '"' && j > sstart && (j - sstart) < 256) {
                        char rel[256];
                        memcpy(rel, src + sstart, j - sstart);
                        rel[j - sstart] = '\0';
                        char full_path[512];
                        resolve_relative_path(mod_path, rel, full_path, sizeof(full_path));
                        DA_PUSH(*out_imports, *out_imp_count, *out_imp_cap, ce_strdup(full_path));
                        i = j + 1;
                    }
                }
            }
            continue;
        }
        i++;
    }
}

static size_t discover_module(BuildGraph *g, const char *raw_path) {
    char norm[512];
    snprintf(norm, sizeof(norm), "%s", raw_path);
    normalize_path(norm);

    for (size_t i = 0; i < g->count; i++) {
        if (strcmp(g->mods[i].path, norm) == 0) {
            return i;
        }
    }

    size_t idx = g->count;
    BuildModule zero;
    memset(&zero, 0, sizeof(zero));
    zero.path = ce_strdup(norm);
    char stem_buf[128];
    extract_stem(norm, stem_buf, sizeof(stem_buf));
    zero.stem = ce_strdup(stem_buf);
    DA_PUSH(g->mods, g->count, g->cap, zero);

    char *src = ce_read_file(norm);
    char **direct_imports = NULL;
    size_t imp_count = 0, imp_cap = 0;
    if (src) {
        g->mods[idx].src_ok = true;
        uint64_t h = fnv1a_str(CE_FNV_OFFSET, norm);
        g->mods[idx].src_hash = fnv1a_bytes(h, src, strlen(src));
        scan_module_deps(src, norm, g->inc_dirs, g->inc_dir_count,
                         &direct_imports, &imp_count, &imp_cap, &g->mods[idx]);
        free(src);
    }

    for (size_t i = 0; i < imp_count; i++) {
        size_t dep_idx = discover_module(g, direct_imports[i]);
        add_dep_idx(&g->mods[idx], dep_idx);
    }
    free(direct_imports);

    DA_PUSH(g->topo, g->topo_count, g->topo_cap, idx);
    return idx;
}

static void hash_ce_dfs(const BuildGraph *g, size_t idx, bool *seen, uint64_t *h) {
    if (seen[idx]) return;
    seen[idx] = true;
    const BuildModule *m = &g->mods[idx];
    *h = fnv1a_str(*h, m->path);
    *h = fnv1a_u64(*h, m->src_ok ? 1ULL : 0ULL);
    *h = fnv1a_u64(*h, m->src_hash);
    for (size_t i = 0; i < m->dep_count; i++) {
        hash_ce_dfs(g, m->deps[i], seen, h);
    }
}

static uint64_t compute_module_ce_hash(const BuildGraph *g, size_t idx, uint64_t compiler_hash) {
    bool *seen = (bool *)calloc(g->count, sizeof(bool));
    uint64_t h = compiler_hash;
    hash_ce_dfs(g, idx, seen, &h);
    free(seen);
    return h;
}

static void hash_obj_deps_dfs(const BuildGraph *g, size_t root_idx, size_t idx,
                              const char *tmp_dir, bool *seen, uint64_t *h) {
    if (seen[idx]) return;
    seen[idx] = true;
    const BuildModule *m = &g->mods[idx];
    if (idx != root_idx) {
        char mh[512];
        snprintf(mh, sizeof(mh), "%s/%s.h", tmp_dir, m->stem);
        bool ok = false;
        *h = fnv1a_str(*h, mh);
        *h = fnv1a_file(*h, mh, &ok);
        *h = fnv1a_u64(*h, ok ? 1ULL : 0ULL);
    }
    for (size_t i = 0; i < m->c_inc_count; i++) {
        bool ok = false;
        *h = fnv1a_str(*h, m->c_includes[i]);
        *h = fnv1a_file(*h, m->c_includes[i], &ok);
        *h = fnv1a_u64(*h, ok ? 1ULL : 0ULL);
    }
    for (size_t i = 0; i < m->dep_count; i++) {
        hash_obj_deps_dfs(g, root_idx, m->deps[i], tmp_dir, seen, h);
    }
}

static uint64_t compute_module_obj_hash(const BuildGraph *g, size_t idx,
                                        const char *tmp_dir, uint64_t compile_cfg_hash) {
    const BuildModule *m = &g->mods[idx];
    char mc[512];
    snprintf(mc, sizeof(mc), "%s/%s.c", tmp_dir, m->stem);
    bool ok = false;
    uint64_t h = fnv1a_str(compile_cfg_hash, mc);
    h = fnv1a_file(h, mc, &ok);
    h = fnv1a_u64(h, ok ? 1ULL : 0ULL);

    bool *seen = (bool *)calloc(g->count, sizeof(bool));
    hash_obj_deps_dfs(g, idx, idx, tmp_dir, seen, &h);
    free(seen);
    return h;
}

static bool is_linker_only_flag(const char *arg) {
    if (!arg || !arg[0]) return false;
    if (arg[0] != '-') return true; /* extra .c/.o/.a/.lib file goes to link step */
    if (strncmp(arg, "-l", 2) == 0) return true;
    if (strncmp(arg, "-L", 2) == 0) return true;
    if (strncmp(arg, "-Wl,", 4) == 0) return true;
    if (strcmp(arg, "-shared") == 0 || strcmp(arg, "-static") == 0 ||
        strcmp(arg, "-s") == 0 || strcmp(arg, "-rdynamic") == 0) {
        return true;
    }
    return false;
}

/* =========================================================================
 * Single Unit Compilation (with Write-If-Changed)
 * ========================================================================= */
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
        char tmp_c[560];
        snprintf(tmp_c, sizeof(tmp_c), "%s.ce_tmp_out", c_out);
        FILE *out = fopen(tmp_c, "wb");
        if (!out) {
            fprintf(stderr, "ce: cannot open output '%s'\n", c_out);
            free(src);
            return 1;
        }
        /* When a sibling header is emitted, the .c includes it (by basename —
         * it sits next to the .h) and leaves type definitions to it; pragma
         * once dedupes import cycles. */
        char self_hdr[128];
        const char *self_hdr_arg = NULL;
        if (h_out) {
            const char *hs1 = strrchr(h_out, '/');
            const char *hs2 = strrchr(h_out, '\\');
            const char *hbase = (hs1 > hs2 ? hs1 : hs2);
            hbase = hbase ? hbase + 1 : h_out;
            snprintf(self_hdr, sizeof(self_hdr), "%s", hbase);
            self_hdr_arg = self_hdr;
        }
        ce_codegen(prog, out, self_hdr_arg);
        fclose(out);
        commit_if_changed(tmp_c, c_out);
    }

    if (h_out) {
        char tmp_h[560];
        snprintf(tmp_h, sizeof(tmp_h), "%s.ce_tmp_out", h_out);
        FILE *hout = fopen(tmp_h, "wb");
        if (!hout) {
            fprintf(stderr, "ce: cannot open header output '%s'\n", h_out);
            free(src);
            return 1;
        }
        ce_codegen_header(prog, hout);
        fclose(hout);
        commit_if_changed(tmp_h, h_out);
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
            "  ce build <entry.ce> [-o <out.exe>] [--cc <compiler>] [--keep-c] [--no-cache] [cc flags...]\n"
            "\n"
            "Options:\n"
            "  -o <file>              Output .c (transpile mode) or executable (build mode)\n"
            "  --emit-header <file>   Explicitly write generated module header to <file>\n"
            "  --check-only           Run parser and linear/typestate checker without emitting C\n"
            "  --cc <compiler>        C compiler for 'ce build' (default: gcc)\n"
            "  --keep-c               Keep intermediate .ce_tmp/*.c and .h files (kept by default for caching)\n"
            "  --no-cache             Ignore cached .ce_tmp/ lowering and .o files and force full rebuild\n");
}

static int run_build_mode(int argc, char **argv) {
    const char *entry_path = NULL;
    const char *out_exe = NULL;
    const char *cc = "gcc";
    bool no_cache = false;

    const char **extra_flags = NULL;
    size_t extra_count = 0, extra_cap = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_exe = argv[++i];
        } else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) {
            cc = argv[++i];
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            /* Cache directory .ce_tmp/ is kept by default */
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            no_cache = true;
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

    /* Partition extra_flags into compile_flags (-c) and collect -I dirs for C header hashing */
    const char **compile_flags = NULL;
    size_t compile_flag_count = 0, compile_flag_cap = 0;
    const char **inc_dirs = NULL;
    size_t inc_dir_count = 0, inc_dir_cap = 0;

    for (size_t i = 0; i < extra_count; i++) {
        const char *f = extra_flags[i];
        if (strcmp(f, "-I") == 0 && i + 1 < extra_count) {
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, f);
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, extra_flags[i + 1]);
            DA_PUSH(inc_dirs, inc_dir_count, inc_dir_cap, extra_flags[i + 1]);
            i++;
        } else if (strncmp(f, "-I", 2) == 0 && f[2]) {
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, f);
            DA_PUSH(inc_dirs, inc_dir_count, inc_dir_cap, f + 2);
        } else if ((strcmp(f, "-L") == 0 || strcmp(f, "-l") == 0) && i + 1 < extra_count) {
            i++; /* linker-only pair */
        } else if ((strcmp(f, "-D") == 0 || strcmp(f, "-U") == 0) && i + 1 < extra_count) {
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, f);
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, extra_flags[i + 1]);
            i++;
        } else if (!is_linker_only_flag(f)) {
            DA_PUSH(compile_flags, compile_flag_count, compile_flag_cap, f);
        }
    }

    const char *tmp_dir = ".ce_tmp";
    CE_MKDIR(tmp_dir);

    /* 1. Discover full transitive import graph in topological order (deps before dependents) */
    BuildGraph g;
    memset(&g, 0, sizeof(g));
    g.inc_dirs = inc_dirs;
    g.inc_dir_count = inc_dir_count;
    size_t entry_idx = discover_module(&g, entry_path);

    uint64_t compiler_hash = compute_compiler_hash(argc > 0 ? argv[0] : NULL);

    /* 2. Lower each dirty .ce module into .ce_tmp/<stem>.c + .h (write-if-changed) */
    for (size_t t = 0; t < g.topo_count; t++) {
        size_t idx = g.topo[t];
        BuildModule *m = &g.mods[idx];
        char mc[512], mh[512], mhash[512];
        snprintf(mc, sizeof(mc), "%s/%s.c", tmp_dir, m->stem);
        snprintf(mh, sizeof(mh), "%s/%s.h", tmp_dir, m->stem);
        snprintf(mhash, sizeof(mhash), "%s/%s.ce.hash", tmp_dir, m->stem);

        uint64_t ce_hash = compute_module_ce_hash(&g, idx, compiler_hash);
        uint64_t cached_hash = 0;
        bool fresh = !no_cache && m->src_ok && file_exists(mc) && file_exists(mh) &&
                     read_hash_file(mhash, &cached_hash) && cached_hash == ce_hash;
        if (!fresh) {
            if (compile_unit(m->path, mc, mh, NULL) != 0) {
                return 1;
            }
            write_hash_file(mhash, ce_hash);
        }
    }

    /* 3. Compile each dirty .ce_tmp/<stem>.c into .ce_tmp/<stem>.o */
    uint64_t compile_cfg_hash = fnv1a_str(CE_FNV_OFFSET, "ce-obj-v1");
    compile_cfg_hash = fnv1a_str(compile_cfg_hash, cc);
    for (size_t i = 0; i < compile_flag_count; i++) {
        compile_cfg_hash = fnv1a_str(compile_cfg_hash, compile_flags[i]);
    }

    bool any_obj_rebuilt = false;
    for (size_t t = 0; t < g.topo_count; t++) {
        size_t idx = g.topo[t];
        BuildModule *m = &g.mods[idx];
        char mc[512], mo[512], ohash[512];
        snprintf(mc, sizeof(mc), "%s/%s.c", tmp_dir, m->stem);
        snprintf(mo, sizeof(mo), "%s/%s.o", tmp_dir, m->stem);
        snprintf(ohash, sizeof(ohash), "%s/%s.obj.hash", tmp_dir, m->stem);

        uint64_t obj_hash = compute_module_obj_hash(&g, idx, tmp_dir, compile_cfg_hash);
        m->obj_hash = obj_hash;
        uint64_t cached_hash = 0;
        bool fresh = !no_cache && file_exists(mo) &&
                     read_hash_file(ohash, &cached_hash) && cached_hash == obj_hash;
        if (!fresh) {
            char cmd[4096];
            snprintf(cmd, sizeof(cmd), "%s -std=c99 -Wall -Wextra -Werror -I%s -c \"%s\" -o \"%s\"",
                     cc, tmp_dir, mc, mo);
            for (size_t i = 0; i < compile_flag_count; i++) {
                strncat(cmd, " ", sizeof(cmd) - strlen(cmd) - 1);
                strncat(cmd, compile_flags[i], sizeof(cmd) - strlen(cmd) - 1);
            }
            int rc = system(cmd);
            if (rc != 0) {
                return 1;
            }
            write_hash_file(ohash, obj_hash);
            any_obj_rebuilt = true;
        }
    }

    /* 4. Link .ce_tmp/<stem>.o files into out_exe (skip if all inputs and out_exe are fresh) */
    uint64_t link_hash = fnv1a_str(CE_FNV_OFFSET, "ce-link-v1");
    link_hash = fnv1a_str(link_hash, cc);
    link_hash = fnv1a_str(link_hash, out_exe);
    for (size_t t = 0; t < g.topo_count; t++) {
        size_t idx = g.topo[t];
        link_hash = fnv1a_str(link_hash, g.mods[idx].stem);
        link_hash = fnv1a_u64(link_hash, g.mods[idx].obj_hash);
    }
    for (size_t i = 0; i < extra_count; i++) {
        link_hash = fnv1a_str(link_hash, extra_flags[i]);
        if (extra_flags[i][0] != '-' && file_exists(extra_flags[i])) {
            bool ok = false;
            link_hash = fnv1a_file(link_hash, extra_flags[i], &ok);
        }
    }

    char lhash[512];
    snprintf(lhash, sizeof(lhash), "%s/%s.link.hash", tmp_dir, g.mods[entry_idx].stem);
    uint64_t cached_link = 0;
    bool link_fresh = !no_cache && !any_obj_rebuilt && file_exists(out_exe) &&
                      read_hash_file(lhash, &cached_link) && cached_link == link_hash;
    if (!link_fresh) {
        char cmd[4096];
        snprintf(cmd, sizeof(cmd), "%s", cc);
        for (size_t t = 0; t < g.topo_count; t++) {
            size_t idx = g.topo[t];
            char mo[512];
            snprintf(mo, sizeof(mo), "%s/%s.o", tmp_dir, g.mods[idx].stem);
            strncat(cmd, " \"", sizeof(cmd) - strlen(cmd) - 1);
            strncat(cmd, mo, sizeof(cmd) - strlen(cmd) - 1);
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
        if (rc != 0) {
            return 1;
        }
        write_hash_file(lhash, link_hash);
    }

    return 0;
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
        char self_hdr[128];
        const char *self_hdr_arg = NULL;
        if (hdr_path) {
            const char *hs1 = strrchr(hdr_path, '/');
            const char *hs2 = strrchr(hdr_path, '\\');
            const char *hbase = (hs1 > hs2 ? hs1 : hs2);
            hbase = hbase ? hbase + 1 : hdr_path;
            snprintf(self_hdr, sizeof(self_hdr), "%s", hbase);
            self_hdr_arg = self_hdr;
        }
        ce_codegen(prog, stdout, self_hdr_arg);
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
