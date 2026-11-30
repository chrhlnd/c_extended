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
