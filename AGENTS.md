# AGENTS.md — C Extended (`ce`)

Project-level toolchain configuration, repository scope, and `.ce` conventions for the C Extended compiler.

For all `.ce` code in `selfhost/`, follow the baseline conventions in [`sdk/templates/AGENTS.md`](sdk/templates/AGENTS.md) and the repeatable cleanup workflow in [`sdk/templates/HOWTO_CLEANUP.md`](sdk/templates/HOWTO_CLEANUP.md).

## Project Goal & Scope

- **Goal:** C Extended (`ce`) compiler/transpiler emitting dependency-free C99 with linear types, typestates, `choice` types, `defer`/`cancel`, slices, and module encapsulation.
- **Scope rules:**
  - `selfhost/` — Self-hosted `ce` compiler in `.ce`. **Apply [`sdk/templates/AGENTS.md`](sdk/templates/AGENTS.md) conventions here.**
  - `src/` — Stage 0 bootstrap compiler in C11 (`-std=c11 -Wall -Wextra -Werror`). Keep in sync with `selfhost/` when changing language/checker semantics.
  - `tests/` and `examples/` — Standalone test fixtures and demos. **Do not run cleanup passes on `tests/` or `examples/`;** keep them as-is so test expectations and minimal examples stay stable.
  - `sdk/` — SDK documentation and starter templates (`sdk/templates/AGENTS.md`, `ARCHITECTURE.md`, `HOWTO_CLEANUP.md`).
- **Targets / platforms:** Windows x64 (primary dev/test) and POSIX/Linux.

## Toolchain

- **Stage 0 compiler:** `gcc -std=c11 -Wall -Wextra -Werror -O2` compiling `src/*.c` → `build/ce_stage0.exe`.
- **Self-hosted compiler:** `ce.exe` (built via `stage0` → `stage1` → `ce.exe` bootstrap in [`Makefile`](Makefile)).
- **Generated C standard:** C99 (`-std=c99 -Wall -Wextra -Werror`).
- **Shell:** Windows PowerShell 5.1 (use `;` instead of `&&`/`||`).

## Common Commands

```powershell
# Type / linear / typestate check a single selfhost file
.\ce.exe selfhost\main.ce --check-only

# Full bootstrap build (stage0 -> stage1 -> ce.exe)
make

# Run full positive + negative test suite against ce.exe
powershell -ExecutionPolicy Bypass -File .\run_tests.ps1

# Build SDK package
make sdk
```

## Selfhost-Specific Notes

- **Bootstrap compatibility:** Any `.ce` syntax or pattern used in `selfhost/*.ce` must be accepted by both the Stage 0 C compiler (`build/ce_stage0.exe`) and the previous `ce.exe` during bootstrap.
- **Generated directories:** Never hand-edit files in `build/` or `.ce_tmp/`.
- **Cleanups:** Keep cleanup passes scoped to `selfhost/*.ce` unless explicitly asked to touch `src/`, `tests/`, or `examples/`.
- **Known intentional `boundary` functions in `selfhost/`:**
  - `main` (top-level entrypoint returning process exit code)
  - `ce_check`, `ce_codegen`, `ce_codegen_header` (internal `boundary int` entrypoints called by `ce_*_unit` linear wrappers)
  - `ce_read_file` (returns `char *` or `NULL` across the arena-backed helper API)
  - `str_list_push` (fatal OOM abort wrapper for `list_push`)
  - OS/file I/O helpers in `main.ce` that cross the `file.ce` linear handle boundary — prefer returning `choice` where clean without unnecessary churn.
