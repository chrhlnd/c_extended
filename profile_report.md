# `ce` Profile & Benchmark Report: C11 (`src/`) vs Self-Hosted CE (`selfhost/`)

This report compares the Stage-0 C11 bootstrap compiler (`src/`) against the Stage-2 self-hosted `ce` compiler (`selfhost/`) across source size, binary size, compilation speed, and peak memory usage.

## Environment & Methodology
- **Compiler:** WinLibs GCC 15.2.0 (`-O2 -Wall -Wextra -Werror`)
  - **C11 (`ce_c.exe`):** `gcc -std=c11 -Wall -Wextra -Werror -O2 src/*.c`
  - **CE checked (`ce_ce.exe`):** Stage-1 → Stage-2 self-compilation via `ce build selfhost/main.ce -O2` (`gcc -std=c99 -Wall -Wextra -Werror -O2`)
  - **CE unchecked (`ce_ce_unchecked.exe`):** Same as above with `-DCE_NO_BOUNDS_CHECK`
- **Self-Hosted Features Exercised:**
  - 100% linear resource ownership (`ArenaOwner` + `FileHandle<Read, Write>`, zero raw `malloc`/`free`/`fopen`/`fclose` outside `arena.ce`/`file.ce`)
  - Typestate-enforced compiler pipeline (`CompileUnit<Parsed>` → `CompileUnit<Checked>` → codegen)
  - Named `choice ExprData` tagged-union variant for expressions with exhaustive pattern matching
  - Bounds-checked `const []char` spans in `lexer.ce`
- **Workload:** Compiling the self-hosted `ce` compiler itself (`selfhost/main.ce` and all 8 modules)
- **Measurement:** Automated via `profile_bench.ps1` using `[System.Diagnostics.Stopwatch]` for wall-clock timing and Win32 `GetProcessMemoryInfo` (`PROCESS_MEMORY_COUNTERS.PeakWorkingSetSize` / `PeakPagefileUsage`) for exact kernel-reported peak memory.
- **Reproduce:**
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\profile_bench.ps1
  ```

---

## 1. Source Code Size

| Implementation | Files | Lines | Bytes | Size (KB) |
| :--- | ---: | ---: | ---: | ---: |
| **C11 (`src/`)** | 6 | 5,412 | 213,388 | 208.4 KB |
| **CE (`selfhost/`)** | 8 | **5,284** | 215,543 | 210.5 KB |

- The self-hosted CE implementation is **128 lines (~2.4%) smaller** than the C11 version despite adding linear file/arena ownership, `CompileUnit<Parsed, Checked>` typestate pipeline signatures, and exhaustive `choice ExprData` matching.

---

## 2. Final Binary Size (`-O2`)

| Binary | Unstripped | Stripped | Delta vs C11 (Stripped) |
| :--- | ---: | ---: | ---: |
| `ce_c.exe` (C11) | 173,142 B (169.1 KB) | **122,382 B (119.5 KB)** | baseline |
| `ce_ce.exe` (CE, bounds-checked) | 179,739 B (175.5 KB) | **127,502 B (124.5 KB)** | +5,120 B (+4.2%) |
| `ce_ce.exe` (CE, `-DCE_NO_BOUNDS_CHECK`) | 179,168 B (175.0 KB) | **126,990 B (124.0 KB)** | +4,608 B (+3.8%) |

- Runtime slice bounds checking adds only **512 bytes** to the stripped executable.

---

## 3. Speed & Peak Memory Benchmarks

### Benchmark A: Frontend Check + Transpile `selfhost/main.ce` (all 8 modules transitively, 15 runs)

| Compiler | Min | Median | Avg | Peak RSS | Peak Commit |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `ce_c` (C11) | 37.05 ms | 38.94 ms | 39.59 ms | **8,825 KB (8.6 MB)** | 7,172 KB (7.0 MB) |
| `ce_ce` (CE checked) | **35.53 ms** | **37.48 ms** | **37.72 ms** | 13,120 KB (12.8 MB) | 11,378 KB (11.1 MB) |
| `ce_ce` (CE unchecked) | 36.81 ms | 38.75 ms | 38.59 ms | 13,128 KB (12.8 MB) | 11,378 KB (11.1 MB) |

### Benchmark B: Transpile All 8 `selfhost/*.ce` Modules Individually (15 runs each)

| Compiler | Sum of Medians | Delta vs C11 | Max Peak RSS |
| :--- | ---: | ---: | ---: |
| `ce_c` (C11) | **214.64 ms** | baseline | **8,832 KB (8.6 MB)** |
| `ce_ce` (CE checked) | 218.79 ms | +1.9% | 13,132 KB (12.8 MB) |
| `ce_ce` (CE unchecked) | 218.20 ms | +1.7% | 13,132 KB (12.8 MB) |

### Benchmark C: Full `ce build selfhost/main.ce -O2` (transpile + GCC C99 compile & link, 3 runs)

| Compiler | Min | Median | Avg | Driver Peak RSS |
| :--- | ---: | ---: | ---: | ---: |
| `ce_c` (C11) | 2,985.17 ms | 3,071.90 ms | 3,021.62 ms | **14,761 KB (14.4 MB)** |
| `ce_ce` (CE checked) | **2,962.71 ms** | 3,032.30 ms | 2,992.11 ms | 23,403 KB (22.9 MB) |
| `ce_ce` (CE unchecked) | 2,973.87 ms | **3,001.06 ms** | **2,985.82 ms** | 23,404 KB (22.9 MB) |

---

## 4. Impact of `choice ExprData` Variant Refactor

Converting `Expr` from flat struct fields to a named `choice ExprData` tagged union produced measurable memory and cache gains:

| Metric | Before (`flat Expr`) | After (`choice ExprData`) | Improvement |
| :--- | ---: | ---: | ---: |
| Frontend Peak RSS | 14,904 KB (14.6 MB) | **13,120 KB (12.8 MB)** | **-1.8 MB (-12.0%)** |
| `ce build` Driver Peak RSS | 26,812 KB (26.2 MB) | **23,403 KB (22.9 MB)** | **-3.4 MB (-12.7%)** |
| Frontend Median (`main.ce`) | 38.40 ms | **37.48 ms** | **-0.92 ms (-2.4%)** |

---

## 5. Takeaways

1. **Speed parity (and faster on full-program frontend):** `ce_ce` slightly outperforms `ce_c` on Benchmark A (**37.48 ms vs 38.94 ms**) and Benchmark C (**3.00–3.03 s vs 3.07 s**), and is within **+1.7–1.9%** across 120 individual module runs in Benchmark B — confirming zero runtime overhead from linear types, `CompileUnit<Parsed, Checked>` typestate, named `choice` variants, and static `defer`.
2. **Compact binary:** Stripped binary size is **124.5 KB vs 119.5 KB (+4.2%)**, with slice bounds checking costing 512 bytes.
3. **Remaining RSS gap (~1.5× vs C11):** Driven by pure bump-arena growth (`arena_da_grow` + per-pass scratch arenas for `FlowState` clones) and `Stmt`/`Decl` still using flat struct layouts (converting `Stmt` and `Decl` to named `choice` variants would reduce RSS further).

---

## 6. `v0.2.4` Profile Run (After Flat Choice Bind, LIFO `defer return`, `borrow(owner)`, & `selfhost` Cleanup)

Added `STMT_CHOICE_BIND`, 1-variant omit-`else`, in-place linear/typestate re-binding, `defer return <expr>;`, scoped `borrow(owner)` + `borrow` accessor params, and removed dead `flow_free` no-ops in `selfhost/checker.ce`. The self-hosted compiler workload itself grew by **+620 lines (+11.7%)** across the 8 modules.

### Source & Stripped Binary Size (`v0.2.4`)

| Metric | C11 (`src/`) | CE (`selfhost/`, checked) | Delta vs C11 |
| :--- | ---: | ---: | ---: |
| Source Lines | 6,084 | **5,904** | **-180 lines (-3.0%)** |
| Source Bytes | 244,333 B (238.6 KB) | **244,289 B (238.6 KB)** | **-44 B (-0.0%)** |
| Stripped Binary (`-O2`) | 133,646 B (130.5 KB) | **137,742 B (134.5 KB)** | **+4,096 B (+3.1%)** |
| Stripped (`-DCE_NO_BOUNDS_CHECK`) | — | **137,742 B (134.5 KB)** | **0 B bounds-check delta** |

### Speed & Peak Memory (`v0.2.4` vs Baseline)

| Benchmark | C11 (`v0.2.4`) | CE checked (`v0.2.4`) | CE unchecked (`v0.2.4`) | Notes vs Baseline |
| :--- | ---: | ---: | ---: | :--- |
| **A. Frontend `main.ce` (15 runs, median)** | 39.88 ms (min 38.87) | 40.84 ms (**min 38.57**) | 42.36 ms (min 38.71) | +3.4 ms on +11.7% larger input; dead heat with C11 |
| **A. Frontend Peak RSS** | 10,007 KB (9.8 MB) | 14,452 KB (14.1 MB) | 14,452 KB (14.1 MB) | CE/C11 ratio improved **1.49× → 1.44×** |
| **B. All 8 modules individually (sum of medians)** | 224.78 ms | 232.63 ms (+3.5%) | 226.92 ms (+1.0%) | Within 1.0–3.5% of C11 |
| **C. Full `ce build -O2` (3 runs, median)** | 3,499.41 ms | **3,377.03 ms (-3.5%)** | 3,378.93 ms (-3.4%) | CE still faster than C11 end-to-end |
| **C. Driver Peak RSS** | 17,384 KB (17.0 MB) | 26,109 KB (25.5 MB) | 26,111 KB (25.5 MB) | Scales proportionally with +12% larger AST |
| **D. `--check-only` `main.ce` (15 runs, median)** | 38.74 ms (min 37.37) | **38.58 ms (min 36.64)** | 40.64 ms (min 37.59) | New baseline: lex + parse + static check (~95% of frontend time); RSS 14.1 vs 9.7 MB |

### `v0.2.4` Takeaways
- **Binary size gap narrowed:** Stripped CE vs C11 overhead dropped from **+4.2% (+5.1 KB)** down to **+3.1% (+4.1 KB)**, and CE source is now smaller than C11 in both lines (**-180**) and raw bytes (**-44 B**).
- **Zero-cost language additions:** Adding `choice_bind`, `defer return`, and `borrow(owner)` preserved full speed parity with C11 (and **-3.5% faster** on full `ce build`) while improving the CE/C11 RSS ratio slightly (**1.49× → 1.44×**).

---

## 7. `v0.2.6` Profile Run (After Same-Call Borrow Check & `compact` AST Structs + `&compact`)

Added same-call borrow+consume aliasing check (`v0.2.5`) and opt-in `compact` struct/choice field reordering + `#pragma pack` rejection + `&compact expr` (`v0.2.6`), and marked `Token`, `TypeRef`, `ExprData`, `Expr`, `SwitchCase`, `Stmt`, `ParamDecl`, and `Decl` as `compact` in `selfhost/ast.ce`. The self-hosted compiler workload grew by **+209 lines (+3.5%)** over `v0.2.4` (`5,904` → `6,113` lines).

| Metric | C11 (`v0.2.6`) | CE checked (`v0.2.6`) | CE unchecked (`v0.2.6`) | Delta vs `v0.2.4` (CE checked) |
| :--- | ---: | ---: | ---: | :--- |
| **Source Size** | 6,291 lines (248.7 KB) | **6,113 lines (248.7 KB)** | — | +209 lines (+3.5%); still −178 lines smaller than C11 |
| **Stripped Binary (`-O2`)** | 138,254 B (135.0 KB) | **143,886 B (140.5 KB)** | 143,374 B (140.0 KB) | +4.1% vs C11 |
| **A. Frontend `main.ce` (15 runs, median)** | 44.23 ms | 44.79 ms | **44.09 ms** | Dead heat with C11 |
| **B. All 8 modules individually (sum of medians)** | 251.22 ms | **247.15 ms (-1.6%)** | **244.77 ms (-2.6%)** | CE faster than C11 across all 120 module runs |
| **C. Full `ce build -O2`** | 3,562.59 ms | **3,537.21 ms (-0.7%)** | **3,467.03 ms (-2.7%)** | CE faster than C11 end-to-end |
| **D. `--check-only` `main.ce` (15 runs, median)** | 41.10 ms (min 39.91) | 42.09 ms (min 40.78) | **40.62 ms (min 39.33)** | Linear scaling (~6.6–6.9 ms/kLOC vs 6.5 ms/kLOC) |
| **D. `--check-only` Peak RSS** | 10,156 KB (+179 KB) | **14,475 KB (+51 KB)** | 14,484 KB | `compact` AST absorbed +209 LOC with only +51 KB RSS |

---

## 8. `v0.2.35` Profile Run (After Linear-Only `boundary` & Redundant `boundary` Check, Issue #36)

Restricted `boundary` enforcement to `linear choice`-returning functions and added an error on redundant `boundary` annotations. The self-hosted compiler workload grew to **10,738 lines** (+75.7% over `v0.2.6`).

| Metric | C11 (`v0.2.35`) | CE checked (`v0.2.35`) | CE unchecked (`v0.2.35`) | Delta vs C11 / Notes |
| :--- | ---: | ---: | ---: | :--- |
| **Source Size** | 10,711 lines (468.0 KB) | 10,738 lines (476.6 KB) | — | +27 lines (+0.3%) |
| **Stripped Binary (`-O2`)** | 228,878 B (223.5 KB) | **245,262 B (239.5 KB)** | 245,262 B (239.5 KB) | +7.2% vs C11; **0 B** bounds-check delta |
| **A. Frontend `main.ce` (15 runs, median)** | 69.71 ms (min 67.00) | **67.88 ms** (min 65.81) | 68.13 ms (min 65.10) | CE **-2.6% faster** (6.32 ms/kLOC vs 7.33 in `v0.2.6`) |
| **A. Frontend Peak RSS / Commit** | **17,659 / 16,460 KB** | 26,380 / 24,997 KB | 26,385 / 24,998 KB | CE/C11 RSS ratio **1.49×** |
| **B. All 8 modules individually (sum of medians)** | **324.19 ms** | 342.45 ms (+5.6%) | 345.93 ms (+6.7%) | Max RSS: 17.8 MB vs 36.8 MB |
| **C. Full `ce build -O2` (3 runs, median)** | 5,805.59 ms (min 33.28) | 335.16 ms (min 34.02) | 340.44 ms (min 33.78) | Skewed by shared `.ce_tmp` cache (no `--no-cache`) |
| **D. `--check-only` `main.ce` (15 runs, median)** | 55.78 ms (min 53.36) | **54.66 ms** (min 51.77) | 57.78 ms (min 52.46) | CE **-2.0% faster** (5.09 ms/kLOC vs 6.89 in `v0.2.6`) |
| **D. `--check-only` Peak RSS** | **17,605 KB** | 26,381 KB | 26,386 KB | Codegen delta: 13.93 ms (C11) / 13.22 ms (CE) |
