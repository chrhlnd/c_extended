# AGENTS.md — `<Project Name>`

Project-level toolchain configuration, C Extended (`.ce`) conventions, and architectural direction.
Replace `<...>` placeholders when starting a new project. When a new convention emerges during work, discuss with the user whether to add it here.

## Project Goal & Scope

- **Goal:** `<One-sentence summary of what this app/tool does.>`
- **Core features:**
  - `<Feature 1>`
  - `<Feature 2>`
- **Targets / platforms:** `<e.g. Windows x64, Linux, Android>`

## Toolchain

- **Checker / transpiler (`ce`):** `<path\to\ce.exe>`
  - Emits dependency-free C99 (`-Wall -Wextra -Werror`) with `#line` directives.
- **C compiler:** `<gcc / clang>` (pass `--cc <compiler>` if not first on `PATH`).
- **Shell:** `<Windows PowerShell 5.1 (use ; instead of &&/||) | bash>`

## Common Commands

```powershell
# Type / linear / typestate check only (fast, no C emission)
ce src\main.ce --check-only

# Build executable (auto-discovers imported .ce modules, caches lowered C in .ce_tmp\)
ce build src\main.ce -o build\<app>.exe

# Full rebuild without cache
ce build src\main.ce -o build\<app>.exe --no-cache

# Static analysis on lowered C99
gcc -std=c99 -Wall -Wextra -fanalyzer -fsyntax-only -I.ce_tmp .ce_tmp\<mod>.c
```

## Project Organization

```text
<project>\
  AGENTS.md         # Tooling, CE conventions, and project scope
  ARCHITECTURE.md   # Layering and separation-of-concerns rules
  HOWTO_CLEANUP.md  # Repeatable cleanup workflow (run as AGENTS.md evolves)
  src\              # .ce source modules
  tests\            # Standalone test programs / harnesses
  build\            # Compiled binaries (generated; gitignore)
  .ce_tmp\          # ce build cache: lowered .c/.h and .o files (generated; gitignore)
```

## Baseline `ce` Conventions

- **Write all new modules and application logic in `.ce`** — including OS/networking, HTTP/JSON parsing, and file I/O.
- **Do not create new `.c`/`.h` files** unless wrapping a C-only API that genuinely cannot be called from `.ce` (e.g. COM/platform SDK) or vendored third-party code. Keep any such bridge strictly minimal with zero business logic, and **ask the user first**.
- **Avoid same-name header collisions:** never give a raw `.h` file the same basename as a `.ce` module, because `ce` emits `.ce_tmp\<mod>.h` and an `#include "<mod>.h"` can shadow the raw header.
- **All external resources are linear structs:** wrap every external handle/allocation (files, sockets, OS/library handles, decoders, windows/GPU handles, heap allocations) in an encapsulated `linear struct` (with typestate `<S1, S2>` where appropriate).
  - Use `defer` / `cancel` for guaranteed LIFO cleanup and `defer return` when returning a consumed linear handle after releasing children.
  - When a handle must close before a follow-up step (e.g. replacing a file), scope it inside `{ ... defer(rm_tmp) remove(tmp); defer file_close(f); ... cancel(rm_tmp); }` instead of tracking `bool ok`.
  - For atomic file saves on Windows/POSIX, wrap `MoveFileExA(..., MOVEFILE_REPLACE_EXISTING)` / `rename()` in an I/O helper (e.g. `file_replace(tmp_path, dst_path)`) instead of `remove(dst)` + `rename(tmp, dst)`.
  - Prefer `borrow` parameters for non-consuming operations and `borrow(owner)` for scoped raw C API accessors and dependent linear resources.
  - Never expose raw owning pointers outside their wrapper module.
- **Modules & interop:** use `import "mod.ce";` between `.ce` modules, and `#include` only for C/system/vendored headers (paired with local `extern` prototypes as the checker's contract).
- **Cross-module constants:** export integer constants and capacities with `enum { ... };` (since `#define` stays inside the emitted `.c`).
- **Use `choice` instead of `enum`/int/magic return values:** represent outcomes, states, and tagged results with `ce` `choice` types and handle them exhaustively.
  - **Default to anonymous inline `choice { ... }`** for single-function return types (including single-variant structs with embedded buffers filled via return-with blocks: `return Ok { ... } { memcpy(.buf, ...); };`, unpacked with `Ok(&buf, ...) = ...;`). Use a **named `choice`** only when the type is shared across multiple functions/APIs.
  - **Do not return magic ints** like `-1`/`-2` or integer status enums, and never unwrap a `choice` back into a sentinel `int` (like `int n = -1;`) or a temporary `bool _ok = false;` flag.
  - **Single-use multi-value returns:** don't introduce a named `typedef struct` just to return multiple values from one function (e.g. `TextRange`, `FontSize`, `Layout`). Use a **1-variant anonymous inline `choice`** (`choice { Range { size_t a; size_t b; }; }`) — callers destructure it flatly with no `else {}` needed (`Range(a, b) = sel_range(te);`, using `_` for unused fields).
  - **Happy-path unwrap (`Variant(x) = expr else { ... };`):** prefer when there is one primary success value to bring into scope and other variants return/continue/fallback (e.g. `Size(sz) = file_size(f) else { case Error: return Error {}; };`).
    - Consumed linear handles can be **re-bound in place** (in loops, sequential calls, and `else` arms) without a temporary `<fn>.Result` or `f1`/`fn`/`ef` variable (e.g. `Line(f, text) = file_read_line(f, span_array(buf)) else { case Eof(f): break; };`, `Ok(f) = file_write_span(f, hdr) else { case Error(f): return IoError {}; };`).
    - For **0-field variants**, use empty parens: `Saved() = expr else { case IoError: return IoError {}; };` (not `Saved(_)` or bare `Saved = ...`).
    - Format non-trivial `else` blocks across multiple indented lines (`else {\n    case ...:\n        ...;\n};`) rather than one long line.
  - **Exhaustive `switch`:** prefer when two or more variants are peer outcomes with distinct behavior.
  - **Mutating/fallible ops vs. predicates:** prefer `choice` over bare `bool` for any fallible I/O, network, OS, or **state-mutating / multi-outcome** function (never combine `bool` return with `bool *dirty` / `bool *out_*` out-parameters). Reserve `bool` strictly for pure predicates (`str_eq_ci`, `hit_rect`, `is_valid`).
  - **Return updated counts/state in `choice`, not out-params:** avoid `int *count` / `bool *dirty` / `size_t *out_*` mutation parameters when a `choice` can carry the new value (e.g. `Inserted { int new_count; } | Updated {} | Unchanged {} | Full {}`).
  - **Split mode-switching `bool` parameters:** instead of a `bool is_resolve` flag that changes behavior and return meaning, write two focused functions (e.g. `resolve_rows` vs. `record_row`).
  - **Keep functions focused:** split large multi-path functions (e.g. distinct profile/role flows, duplicated update/save/serialize blocks, or mode-switching branches) into small, single-purpose helpers with clear `choice` contracts.
  - **Bubble `choice` errors to the service/loop boundary:** don't swallow `Error` arms inside mid-level helpers; propagate them (reusing `<fn>.Result` where it fits) up to the loop boundary and report unexpected failures to `stderr`.
- **Model staged processes and ownership/mode flags with typestate `<S1, S2>` or `choice`, not ad-hoc flags:** avoid runtime `bool active; bool busy; int done;` flags for multi-stage objects, and avoid ownership/mode/capability booleans on handles (e.g. `bool owns_ctx;` → `linear struct Handle<OwnsCtx, BorrowedCtx>`).
  - When a single struct transitions between states at runtime without different payloads, use a runtime typestate union `Foo<S1 | S2>` and `switch (x) { case Foo<S1> a: ... case Foo<S2> b: ... }` instead of duplicating fields across a `choice`. Use `Foo<_>` for shared operations/teardown when every state behaves the same.
- **Bounds checking & slices:** use `[]T` / `const []T` spans (`span_array`, `span_from`) instead of raw `(ptr, cap)` pairs, and keep runtime bounds checks enabled during development and testing.
- **Generated directories:** never hand-edit files in `build\` or `.ce_tmp\`.
- **Architecture:** follow the layering, widget/view boundaries, and "Stop & Place" rules in [`ARCHITECTURE.md`](ARCHITECTURE.md).
- **Compiler issues:** if hitting a `ce` compiler/transpiler bug, isolate a minimal repro (e.g. via `ce <file>.ce --check-only`) and open an issue rather than silently working around it.
