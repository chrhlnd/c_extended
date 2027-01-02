# HOWTO_CLEANUP.md — Repeatable Codebase Cleanup Process

A repeatable, multi-pass workflow for bringing existing `.ce` code back into alignment with [`AGENTS.md`](AGENTS.md) and [`ARCHITECTURE.md`](ARCHITECTURE.md).

> **When to run this process:** run a cleanup pass whenever [`AGENTS.md`](AGENTS.md) gains new rules or conventions over time, after major feature pushes, or when switching/onboarding agents — existing code written under older conventions will drift otherwise.

## Tracking Files (Local, Gitignored)

Keep working state in gitignored markdown files at the repo root so history stays clean:

- **`CLEANUP.md`** — Pass-by-pass tracker listing every active `.ce` file/item in order (`Pass 1`, `Pass 2`, ...), checked off (`[x]`) as each item is verified clean. Skip unused reference/vendored copies.
- **`REFACTOR.md`** — Short scratch audit of the **current file/batch** only (overwritten as you move from file to file).
- **`BIG_FUNCTIONS.md`** *(optional)* — Sorted list of large functions (`>= 80` lines) with `#Lstart-Lend` links for incremental decomposition.

## Step-by-Step Workflow

### 1. Audit one file (or small cohesive batch) at a time
Check the file against current [`AGENTS.md`](AGENTS.md) and [`ARCHITECTURE.md`](ARCHITECTURE.md) rules:
- **Linear handles & typestate:** external resources wrapped in `linear struct`; ownership/mode/stage flags modeled with `<S1, S2>` or runtime union `<S1 | S2>` (`<_>` for shared ops/teardown), not `bool` flags. Use scoped `{ ... defer(rm_tmp) ...; defer file_close(f); ... cancel(rm_tmp); }` instead of `bool ok` flags when a handle must close before a follow-up step.
- **`choice` returns instead of magic values or mutating `bool`:**
  - Anonymous inline `choice { ... }` for single-function returns.
  - **1-variant anonymous inline `choice`** for single-use multi-value returns (no `typedef struct` just to return 2+ values — destructure flatly with `Range(a, b) = fn(...);`).
  - Reserve `bool` strictly for pure predicates (`is_*`, `matches_*`, `has_*`, `eq_*`, `contains_*`).
  - No sentinel `-1` index returns, magic ints, or temporary `bool _ok` flags unwrapping a `choice`.
  - Return updated counts/state in `choice` variants rather than `int *count` / `bool *dirty` / `out_*` parameters.
  - Split mode-switching `bool` parameters into focused functions.
  - Bubble `choice` errors up to the service/loop boundary and report unexpected failures to `stderr`.
- **Happy-path unwrap formatting:**
  - Prefer `Variant(x) = expr else { ... };` when bringing one success value into scope, re-binding consumed linear handles in place (including in loops and `else` arms: `case Error(f): return ...;`).
  - For **0-field variants**, use empty parens: `Saved() = expr else { ... };` (not `Saved(_)` or bare `Saved = ...`).
  - Format non-trivial `else` blocks across multiple indented lines (`else {\n    case ...:\n        ...;\n};`).
  - Use exhaustive `switch` when two or more variants are peer outcomes with distinct behavior.
- **Spans & shared helpers:**
  - Use `[]T` / `const []T` spans (`span_array`, `span_from`) instead of raw `(ptr, cap)` pairs.
  - Consolidate duplicated string/path/format helpers into a shared utility module.
- **Boundaries & function size:** respect Storage vs. Transport, drop redundant `boundary` qualifiers on `choice`-returning functions, and break up large multi-path functions.

### 2. Apply changes & bubble caller signatures
- Update all callers affected by signature changes in the same batch.
- Keep commits focused on one file or cohesive batch — don't mix feature work into cleanup commits.
- If a `ce` compiler/transpiler limitation blocks a clean pattern, isolate a minimal repro (`ce <file>.ce --check-only`) and open an issue instead of silently working around it.

### 3. Verify before checking off
- Run your project build (`-Wall -Wextra -Werror`) and smoke/unit tests.
- Confirm zero compiler errors and warnings before checking off `[x]` in `CLEANUP.md`.

### 4. Commit, push, and repeat
- Commit each clean file/batch with a descriptive `refactor:` or `style:` message and push.
- **When cleanup feels done, restart with a fresh full scan** (not just re-running old regexes) — read through every active `.ce` file again for newly exposed or deeper drift, capture any new project-specific patterns in `CLEANUP.md`, and run another pass until a full scan finds nothing actionable.

## Full-File Scan & Example Patterns (PowerShell 5.1)

> **These regexes are starting-point examples only — they will not catch everything and will vary from project to project.** For example, a sentinel-int regex for `return -1;` misses `int idx = -1; ... return idx;`, and it misses dead `bool` flags, mode-switching `bool` + nullable pointer pairs, or project-specific wrapper patterns.

Always pair them with a **full scan of every active `.ce` file**:
1. Read through each active module and note any violations against [`AGENTS.md`](AGENTS.md) and [`ARCHITECTURE.md`](ARCHITECTURE.md).
2. Turn recurring issues you discover into **project-local scan commands** and save them at the top of your gitignored `CLEANUP.md` so you can sweep the whole repo consistently.
3. After each round of fixes feels complete, **re-scan all files from scratch** to surface patterns that were previously masked or missed, adding new local patterns as needed.

Example starting-point searches (adapt paths/exclusions to your project):

```powershell
# Remaining boundary functions (expect only top-level OS/C entrypoints and boundary voids)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "^boundary\s"

# Remaining out_* parameters (expect only extern C APIs and C function-pointer callbacks)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "\*\s*out_"

# bool-returning functions (verify every one is a pure predicate)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "^(static\s+)?bool\s+\w+\("

# Raw (char*, size_t) buffer pairs (candidates for []char spans)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "char\s+\*(dst|out|buf),\s*size_t\s+(cap|len|n|max)"

# Sentinel -1 returns (candidates for Found|Missing/Empty choices)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "return\s+-1;"

# Single-line else blocks with logging (candidates for multi-line formatting)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "else \{ case \w+: fprintf\("

# Temporary bool flags used to unwrap a choice
Select-String -Path src\*.ce, src\*\*.ce -Pattern "bool _\w+\s*=|switch \([^)]+\) \{ case \w+: _\w+ = true"

# Temporary <fn>.Result variables (candidates to re-bind consumed linear handles directly)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "\b\w+\.Result\s+\w+\s*="

# Redundant f1/fn/nf linear rebind temporaries (re-bind f directly)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "Ok\((f1|fn|nf|f_next)\)|^\s*f\s*=\s*(f1|fn|nf);"

# remove() + rename() pairs (prefer atomic file_replace helper)
Select-String -Path src\*.ce, src\*\*.ce -Pattern "\brename\("
```

## Verified `ce` Notes for Cleanup

- Anonymous inline `choice { ... }` cannot be combined with `static` or `boundary` before or after the choice block.
- 0-field happy-path unwrap uses empty parens (`Saved() = expr else { ... };`). `Saved(_)` fails (`expects 0 binding(s), got 1`), and bare `Saved =` is a parse error.
- `else` arms in 0-binding `Variant()` unwraps can fall through without diverging; binding unwraps (`Ok(x) = ...`) still require diverging `else` arms.
- Consumed linear handles can be re-bound in place inside loops, sequential calls, and `else` arms (`case Error(f): return ...;`).
- Unpacking an embedded array field from a `choice` uses `&field` (`Ok(&buf, n) = ...`) with `span_from(buf, N)`.
- `span_array(x)` requires a fixed-size array; for 2D array rows use `span_from(row, CAP)`.
- When returning a named `choice` inside a function returning a different `choice`, construct the inner `choice` via a small helper function so bare variant names aren't ambiguous.
- Genuine boundaries intentionally left alone: top-level entrypoints returning process exit codes (`main`), `extern` C APIs, and C function-pointer callbacks.
