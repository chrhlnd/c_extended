# `ce` SDK — C Extended (Higher RAII + Typestate)

`ce` is a self-hosted C-to-C transpiler that adds **opt-in, zero-cost static safety** to C99: linear resource ownership (Higher RAII), compile-time typestate, exhaustive tagged-union `choice`s, bounds-checked `[]T` spans, static `defer`/`cancel`, and C-like file modules.

Emits clean, dependency-free C99 (`-Wall -Wextra -Werror`) with `#line` directives for `gcc`, `clang`, or MSVC.

---

## Contents
- `bin/ce.exe` — Self-hosted `ce` compiler binary (Windows x64)
- `examples/` — Runnable `.ce` examples (sockets, arenas, Winsock2, spans, `defer`/`cancel`, containers, modules)
- `templates/` — Starter project docs (`AGENTS.md`, `ARCHITECTURE.md`, `HOWTO_CLEANUP.md`) to copy into new `.ce` repos
- `tests/` — Static-checker and end-to-end tests demonstrating compile-time checks
- `run_tests.ps1` — Full 117-test verification suite (`powershell -ExecutionPolicy Bypass -File .\run_tests.ps1 -CeExe .\bin\ce.exe`)
- `README.md` — This SDK reference
- `SANITIZE.md` — Guide for running `-fanalyzer`, ASan/UBSan/TSan, CBMC, Frama-C, and `libFuzzer` on emitted C99
- `LICENSE` — zlib License

## Quick Start

Requires a C99 compiler on `PATH` (e.g., MinGW/WinLibs `gcc` or `clang`).

```powershell
# Optional: add bin/ to PATH, or invoke .\bin\ce.exe directly
.\bin\ce.exe build examples/slice_demo.ce -o slice_demo.exe
.\slice_demo.exe

# Multi-file module project (auto-discovers imported .ce files)
.\bin\ce.exe build examples/mod_demo/main.ce -o mod_app.exe
.\mod_app.exe

# Forward C compiler / linker flags (-O2, -lws2_32, -DCE_NO_BOUNDS_CHECK, --cc clang)
.\bin\ce.exe build examples/winsock_demo.ce -o winsock_demo.exe -lws2_32 -O2
.\winsock_demo.exe
```

### CLI Reference

```text
ce <input.ce> [-o <output.c>] [--emit-header <output.h>] [--check-only]
ce build <entry.ce> [-o <out.exe>] [--cc <compiler>] [--keep-c] [--no-cache] [cc flags...]
```

| Flag | Description |
| :--- | :--- |
| `-o <file>` | Output `.c` (transpile mode, write-if-changed) or executable (`ce build` mode) |
| `--emit-header <file>` | Explicitly write generated module `.h` header |
| `--check-only` | Run parser and linear/typestate checker without emitting C |
| `--cc <compiler>` | C compiler for `ce build` (default: `gcc`) |
| `--keep-c` | Keep intermediate `.ce_tmp/*.c` and `.h` files (kept by default for incremental caching) |
| `--no-cache` | Ignore cached `.ce_tmp/` lowering and `.o` files and force a full rebuild |
| `-DCE_NO_BOUNDS_CHECK` | Disable runtime bounds checks on `[]T` span indexing/sub-slicing |

---

## Language Patterns & Reference

### 1. Linear Types & Pure Consume-and-Return
Declare a resource with `linear struct` (optionally with compile-time states `<S1, S2>`). Passing a linear value always consumes it; functions return it back in `<fn>.Result` (possibly transitioned to a new state via `transition(val, Type<NewState>)`) or destroy it with `forget(val)`:

```c
linear struct Socket<Unbound, Listening, Readable, Writeable, Errored> {
    SocketCtrl *ctrl;
};

linear choice {
    Ok         { Socket<Writeable> sock; size_t written; };
    WouldBlock { Socket<Writeable> sock; };
    Errored    { Socket<Errored>   sock; int err; };
}
socket_write(linear Socket<Writeable> s, const []char data) {
    int n = send(s.ctrl->fd, data.ptr, (int)data.len, 0);
    if (n < 0) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return WouldBlock { .sock = s };
        return Errored { .sock = transition(s, Socket<Errored>), .err = err };
    }
    return Ok { .sock = s, .written = (size_t)n };
}
```

Handle results exhaustively with `switch`, or destructure the happy path flatly in the current scope with `Variant(x) = expr else { case ... };` (for 1-variant choices, `else {}` can be omitted: `Ok(dev, fmt) = query(dev);`; existing consumed linear locals like `dev` are automatically re-bound in place without shadowing):

```c
Ok(ctx) = init_video() else {
    case Error(msg):
        printf("init failed: %s\n", msg);
        return 1;
};
defer quit_video(ctx);

Ok(win) = create_window("App", 1280, 720) else {
    case Error(msg):
        printf("window failed: %s\n", msg);
        return 1;
};
defer destroy_window(win);
```

Or with a full `switch`:

```c
linear socket_write.Result r = socket_write(w, rem);
switch (r) {
    case Ok(sock, n):        rem = rem[n..]; w = sock; break;
    case WouldBlock(sock):   w = sock; break;
    case Errored(sock, err): socket_close(sock); return WriteFailed { .err = err };
}
```

### 2. Choice-Propagation & `boundary`
Any function calling a `linear choice`-returning function must return a `choice` itself unless explicitly marked `boundary` (e.g., `boundary int main(void)` or error-handling sinks). Redundant `boundary` annotations and plain value `choice` calls are checked statically.

### 3. Typestate Polymorphism (`<?var>`), Wildcards (`<_>`) & Runtime Typestate Unions (`<S1 | S2>`)
- `Arena<?own>` preserves the caller's concrete state (`Owned` vs `External`) across calls without duplicating code.
- `FileHandle<_>` accepts a linear resource in any state at **compile time** — use this for shared operations or teardown when every state behaves identically.
- `InputHandle<Ready | Armed | Closed>` declares a **runtime typestate union** (tagged with its current state at runtime) when behavior or teardown differs per state. Exhaustively inspect and transition it with `switch`:

```c
linear InputHandle<Ready | Armed | Closed> h = handle_new(1);
defer handle_close(h);

switch (h) {
    case InputHandle<Ready> r:
        h = handle_arm(r);
        break;
    case InputHandle<Armed> a:
        h = handle_fire(a);
        break;
    case InputHandle<Closed> c:
        /* no-op: auto-rebinds c -> h on break */
        break;
}
```

When a case arm leaves the bound handle unconsumed (like `c` above), `ce` automatically rebinds it back into the switched variable or struct field (`box.h`) at `break`. See `examples/state_switch_demo.ce` (and `tests/state_switch_demo.ce`) for a complete runnable example including struct-field switching and per-state teardown.

### 4. Non-Consuming `borrow` Parameters, `borrow(owner)` Aliases & `clone()`
Prefer `borrow` parameters for non-consuming operations on linear handles (allocators, GPU devices, shared read-only meshes/assets) so callers keep ownership without threading the handle back through every return value. Accessors returning pointers or slices tied to a `borrow` parameter annotate `borrow(param)` on the return type:

```c
linear choice { Ok { Arena<Owned> arena; }; Error {}; }
arena_create(void);

borrow(a) []char arena_alloc(borrow Arena<_> a, size_t n); // non-consuming; result tied to a

// Caller:
Ok(arena) = arena_create() else { case Error: return 1; };
defer arena_destroy(arena); // guaranteed on every exit path
[]char buf = borrow(arena) arena_alloc(arena, 256);
```

When interoperating with raw C APIs (e.g. `FILE *` with `fprintf`), expose a `borrow(param)` accessor and bind/rebind a non-escaping local alias with RHS `borrow(owner)`:

```c
borrow(f) FILE *file_fp(borrow FileHandle<_> f) { return f.fp; }

Ok(fh) = file_open_write(path) else { case Error: return 1; };
defer file_close(fh);
FILE *fp = borrow(fh) file_fp(fh);
fprintf(fp, "hello\n"); // OK: downward calls & dereference; cannot escape via =, &, or return
```

When splitting an owned linear struct into new linear handles (e.g., ref-counted read/write socket halves), `clone(owner.field)` strips borrow taint only into a `linear struct` or `linear choice` field and requires sacrificing `owner` via `forget(owner)` on every path. For parent-child linear lifetimes (`GpuDevice` → `GpuPipeline`, `Arena` → `Block`), return `borrow(owner) linear Child` (or `borrow(owner) linear choice { ... }`) and bind with `linear Child c = borrow(owner) ...;` / `Ok(c) = borrow(owner) ...` — the owner cannot be consumed while `c` is still live, and linear fields of a `borrow(owner)` composite struct (`pair.a`) inherit `owner`. In a `borrow(owner) linear choice`, non-linear pointer/slice fields (such as `Error { const char *msg; }`) stay untainted unless explicitly marked `borrow` (`borrow []uint8_t bytes;`).

### 5. Spans (`[]T` / `const []T`) & Static Slice-Aliasing Check
Fat `{ T *ptr; size_t len; }` views with runtime bounds checking:
- `span_str("hello")` — `const []char` from string literal (`len = sizeof - 1`, strips `\0`)
- `span_array(buf)` — `[]T` from fixed-size C array
- `span_from(ptr, len)` — `[]T` / `const []T` from pointer + length
- Indexing `s[i]` and sub-slicing `s[a..b]`, `s[a..]`, `s[..b]` are bounds-checked (opt out with `-DCE_NO_BOUNDS_CHECK`).
- Unadorned `[]T` allows overlapping/dynamic sub-slices; marking a slice parameter `restrict []T` opts into static disjoint-range checking at call sites (allowing provably disjoint constant/symbolic splits like `s[0..2], s[2..4]` or `s[..mid], s[mid..]` and shared `const []T` reads, while rejecting overlapping mutable slices at compile time).
- `[]LinearType` and raw `LinearType arr[N]` are forbidden; wrap linear collections in a concrete `linear struct` container (see `examples/vec_demo.ce`).

### 6. Block-Scoped LIFO `defer`, `cancel(name)` & `defer return`
`defer` statements execute in LIFO order on block exit, `return`, `break`, and `continue`. Use `defer return <expr>;` when active LIFO `defer`s must run **before** `<expr>` is evaluated (e.g., releasing child resources back into a parent handle `dev` before returning `Error { .dev = dev }`):

```c
defer(rb) tx_rollback(tx);
if (failed) return -1; // rb runs automatically
cancel(rb);            // statically cancelled (zero runtime flag)
tx_commit(tx);
```

### 7. Named `choice` (Variants) & Forward Typedefs
Standalone tagged unions (`choice ExprData { Int { char *lit; }; Binary { ... }; };`) compile to C99 `enum` + `union` with exhaustive `switch` checking, and support forward typedefs (`typedef struct Expr Expr;`).

### 8. Modules (`import`) & Encapsulation
`import "arena.ce";` imports declarations and auto-emits sibling `.h` headers. Primitive `linear struct` fields, construction, `transition()`, and `forget()` are private to their defining `.ce` file; composite structs remain public with per-field linear move-out/put-back.

**Interop guidance — `#include` vs `import` vs local `extern`:**

- **`#include <foo.h>` / `#include "foo.h"` is the passthrough for C declarations.** Preprocessor lines are forwarded verbatim to the emitted C (and into the module's sibling `.h`), so anything a system or vendored header declares reaches the C compiler through the include — never through `ce`.
- **`import "mod.ce"` is for other CE code only.** It pulls in a `.ce` module's public surface (types, functions, `enum` constants) and emits `#include "mod.h"` in the generated C.
- **Local code should be CE.** When you vendor third-party C and want to keep it exactly as it is, `#include` its header as usual and **redeclare its exports locally** in the calling `.ce` module (`extern int foo(void);`, `extern type HANDLE;`, ...). Those local prototypes are the checker's contract — they let `ce` typecheck calls and document what the module uses — and they are deliberately **not** emitted into the generated C, because the forwarded `#include` already supplies the authoritative declaration (emitting a second one can clash with platform headers, e.g. MinGW/UCRT's `__declspec(dllimport)` marks).
- See `examples/winsock_demo.ce` and `examples/socket_demo.ce` for the pattern in practice: `#include <winsock2.h>` plus local `extern` prototypes for every Winsock/CRT function the module calls.

**`import` is a visibility directive — cycles are legal.** Importing a module makes its public surface visible; importing it again (including through a cycle that re-enters a module already being imported, or back through the compile root itself) does nothing and moves on. Mutual recursion across modules is a legal program shape: each emitted `.c` includes its own `#pragma once`-guarded `.h` (types and prototypes live there), so cycles cannot re-define types, and the build graph deduplicates modules, so nothing double-compiles or loops. Nothing is reported for a cycle.

---

## Real-World Architectural Patterns

Distilled from wrapping real C APIs (such as SDL3 GPU/audio/windowing in `ce_sdl3_wrap`):

1. **Wrap Every External Handle or Allocation in a Linear Type:** Keep every OS/library handle (`FILE *`, sockets, GPU/audio handles, `malloc` blocks) behind an encapsulated `linear struct` in a thin boundary module so application code never holds raw resource pointers (e.g., `File<Read, Write>` with `file_read_line(File<Read>, []char)`, `file_write_span(File<Write>, const []char)`, and `file_close(File<_>)`).
2. **Co-Locating Coupled Typestate Resources vs. Cross-Module Linear Wrapping:**
   - **Tightly coupled pair:** Place resources that share low-level C-handle state transitions (e.g. `SdlWindow<Unclaimed, Claimed>` and `GpuDevice`) in the same `.ce` module since `transition()` and fields are module-private.
   - **Multi-backend scaling:** When one resource (`SdlWindow`) may be claimed by multiple independent backends (`sdl_gpu.ce`, `sdl_gl.ce`), have each backend define a private `linear struct` (e.g. `GpuClaimedWindow`) that **consumes** `SdlWindow` on claim and **returns** `SdlWindow` on release — statically preventing `sdl_destroy_window(win)` while wrapped across module boundaries.
3. **Scoped Pass Tokens (`Begin*` / `End*` Nested Lifetimes):** For paired APIs (`BeginRenderPass`/`EndRenderPass`, `BeginCopyPass`/`EndCopyPass`, DB transactions, mutex guards), have `begin_pass(Parent p)` consume `p` (storing its raw pointer inside the pass token and calling `forget(p)`) and `end_pass(PassToken t)` return `Parent`:
   ```c
   linear struct GpuCmdBuf     { SDL_GPUCommandBuffer *ptr; };
   linear struct GpuRenderPass { SDL_GPUCommandBuffer *cb_ptr; SDL_GPURenderPass *rp_ptr; };

   linear choice { Ok { GpuRenderPass rp; }; Error { GpuCmdBuf cb; const char *msg; }; }
   gpu_begin_render_pass(GpuCmdBuf cb, ...);

   GpuCmdBuf gpu_end_render_pass(GpuRenderPass rp);
   ```
   Statically prevents forgetting `EndRenderPass`, nesting two passes, or submitting mid-pass, while chaining passes cleanly (`GpuCmdBuf` -> `GpuCopyPass` -> `GpuCmdBuf` -> `GpuRenderPass` -> `GpuCmdBuf` -> `submit`).
4. **Safe C-Buffer Mapping via Typestate + Spans:** Pair a two-state `linear struct GpuTransferBuf<Unmapped, Mapped>` with a bounds-checked `[]uint8_t` span returned by `map` (`unmap` transitions `Mapped` -> `Unmapped`; `release` requires `Unmapped`, statically rejecting double-mapping or releasing while mapped).
5. **`borrow` Parameters for Non-Consuming Operations & Shared Assets:** Pass `borrow GpuDevice dev` to resource creation/destruction/queries and `borrow GpuMesh` / `borrow GameMeshes` (with direct field access like `meshes.grunt`) into draw loops. Reserve consuming parameters strictly for operations that destroy or transition typestate (`gpu_destroy_device`, `gpu_release_buffer`, `gpu_map_transfer_buf`, `gpu_begin_render_pass`). This eliminates `*Owner`/`*Ref` aliasing pairs and avoids threading `dev` back through every `Ok`/`Error` return.
6. **Transactional Multi-Resource Init (`defer(dN)` + `cancel(dN)`):** Register a named `defer(dN)` immediately after each fallible init step succeeds. On final success, `cancel(dN)` each defer and move all owners into the returned composite struct — zero runtime flags and zero duplicated cleanup.
7. **`defer return <expr>;` for Returning a Consumed Linear Resource After Child Cleanup:** With `borrow GpuDevice dev`, simple resource-creation helpers don't need to return `dev` at all. When a helper *does* consume and return a linear resource (e.g. typestate transitions, `Arena<?own>` bump-and-free, or `GpuCmdBuf` pass builders that hold temporary children), use `defer return <expr>;` so active LIFO `defer`s release children *before* `<expr>` is evaluated:
   ```c
   Ok(a, b1) = arena_alloc(a, 64) else {
       case Oom(a): return Oom { .arena = a };
   };
   defer a = arena_free(a, b1);
   ...
   defer return Ok { .arena = a };
   ```
   *(Tip: if `<expr>` reads thread-local C error state like `SDL_GetError()`, capture `const char *err = SDL_GetError();` before `defer return` so cleanup calls don't overwrite it.)*
8. **Reusing `<fn>.Result` Across Sibling Builders:** Anonymous `linear choice { ... } fn(...)` creates a distinct nominal type `<fn>.Result`. Declare sibling builders to return `mesh_upload.Result` (or a shared named `choice`) directly for zero-boilerplate tail-return delegation (`return mesh_upload(dev, &mb);`).
9. **Linear Resource Swap-on-Resize Inside Loops:** To recreate a linear resource (e.g., a depth texture on window resize) inside a loop without breaking loop invariance, allocate the new resource first; only on `Ok(new_depth)`, release the old one and immediately re-assign (`gpu_release_texture(dev, depth); depth = new_depth;`). On error, the old handle stays live and intact.
10. **Contagiously Linear State Bundles & `enum` Module Constants:**
    - Keep long-lived handles (`dev`, `audio`, `win`, `meshes`) in `main()` with `defer` and pass them as `borrow` parameters; put only linear resources that are **swapped or typestate-transitioned** per frame (e.g., `depth`, `overlay_tb`) into a contagiously linear `struct FrameState` (leveraging per-field move-out and put-back).
    - `#define` stays in the emitted `.c` file; declare cross-module integer constants and array capacities with `enum { MAX_ENEMIES = 128 };` so `ce` exports them into the generated `.h` header.
11. **Both Halves of `borrow` (Parameters + Scoped Raw-Pointer Aliases):**
    - **`borrow T x` parameters:** Use for non-consuming methods, draw-loop asset reads, and composite linear structs (`borrow GameMeshes`, passing `meshes.grunt` directly). Validated for liveness + typestate at call sites without consuming the caller's handle.
    - **`T *p = borrow(owner) accessor(owner);`:** Use when calling legacy C APIs that require a raw pointer (`FILE *` with `fprintf`, `CeArena *`, etc.) while keeping return choices minimal (`Ok { FileHandle<Write> file; }`):
      ```c
      Ok(fh) = file_open_write(path) else { case Error: return 1; };
      defer file_close(fh);
      FILE *fp = borrow(fh) file_fp(fh);
      fprintf(fp, "hello\n"); // OK: downward calls & dereference allowed
      ```
      Cursor rebinding (`p = borrow(owner) p + 1;`) is allowed; the checker rejects `fp` escaping via `=`, initializers, `return`, `&`, or being used after `fh` is consumed or rebound (see `examples/borrow_demo.ce`).
12. **Opt-In `compact` Layout Optimization (`compact struct` / `compact choice`):**
    - **Keep layout-sensitive & normal structs unadorned by default:** Any struct with a fixed layout contract (FFI / GPU / shader / wire-format ABI structs like `Vertex3D`, `FrameUBO`) or already-aligned / homogeneous structs should remain plain unadorned `struct`s — C99 WYSIWYG layout with plain `&x` everywhere.
    - **Use `compact` when field order isn't important:** Marking an internal struct/choice `compact` tells `ce` you allow field reordering as an optimization (and lets you organize fields logically alongside narrow `bool` / `uint8_t` flags without manual sorting; e.g., in `ce_sdl3_wrap`, `SdlInputState` dropped **136 B → 52 B (−62%)** and `WorldState` entity pools dropped **−1,160 B**).
    - **Positional initializers & safety guardrails:** Positional initializers auto-expand to designated initializers (preserving `{0}`), `#pragma pack` + `compact` is rejected, and taking the address of a `compact` value requires explicit `&compact expr` (see `examples/compact_demo.ce`).
    - **Local pointer alias tip:** When passing a local `compact` builder struct by pointer many times in one function, bind a local alias once (`OverlayBatch *obp = &compact ob;`) instead of repeating `&compact ob` at every call site.

---

### Keywords & Built-ins Reference
- **Keywords:** `linear`, `choice`, `boundary`, `import`, `defer`, `cancel`, `forget`, `transition`, `borrow`, `compact`, `restrict`, contextual `extern [linear] type`
- **Syntax:** `[]T`, `const []T`, `[](T)`, `restrict []T`, `linear [..]T`, `linear [..](T)`, built-in `linear struct Allocator` (or any duck-typed linear/non-linear struct with `ce_i_ctx`, `ce_i_grow`, `ce_i_free`), `s[a..b]`, `<S1 | S2>`, `<?var>`, `<_>`, `<fn>.Result`, `linear Type x = ...;` / `linear Type fn(linear Type x)` (required on linear locals, struct fields, consuming params & linear returns), `Variant(x) = expr [else { case ... }];`, `defer return <expr>;`, `T x = borrow(owner) expr;`, `x = borrow(owner) expr;`, `borrow(param) [linear] RetType fn(...)`, `&compact expr`
- **C99/GCC passthrough:** `volatile`, `inline`, wide/UTF literals (`L"..."`, `L'x'`, `u8"..."`), scientific float literals (`1e9`, `1e-3`), `__attribute__((...))` / `__declspec(...)` / calling conventions (`WINAPI`, `CALLBACK`, `__stdcall`, ...), inline assembly (`__asm__ [volatile] (...)`), variadic definitions (`...`, `va_list`, `va_start`/`va_arg`/`va_copy`/`va_end`) — see `examples/c99_passthrough_demo.ce`

| Built-in | Usage | Description |
| :--- | :--- | :--- |
| **`span_str(lit)`** | `const []char s = span_str("hello");` | Slice from string literal (`len = sizeof - 1`, strips `\0`). |
| **`span_array(arr)`** | `[]T s = span_array(buf);` | Slice from a fixed-size C array. |
| **`span_from(ptr, len)`** | `[]T s = span_from(ptr, len);` | Slice from raw pointer + length (inherits `borrow(owner)` if `ptr` is borrowed). |
| **`list_new([T])`** | `linear [..]T xs = borrow(a) list_new();` | Empty dynamic list tied to `a` (`list_new(T)` also allowed for simple `T`). |
| **`list_push(a, &xs, val)`** | `if (!list_push(a, &p->names, s)) return false;` | Non-linear `[..]T` only: mutates `&xs` in place, returns `bool`. |
| **`list_push(a, xs, val)`** | `Ok(next) = borrow(a) list_push(a, xs, val) else { case Oom(kept): ... };` | By-value push returning `Ok { list }` / `Oom { list }`; on `linear [..]T` consumes `xs` and verifies owner `a`. For linear elements, consumes `val`, returns `Oom { list, value }`, and locks one uniform element owner. |
| **`list_copy(dst, xs)`** | `Ok(cp) = borrow(dst) list_copy(dst, xs) else { case Oom(empty): ... };` | Borrows `xs`; copies elements into a new list owned by `dst`. Rejected for linear element types. |
| **`list_move(src, dst, xs)`** | `Ok(moved) = borrow(dst) list_move(src, dst, xs) else { case Oom(kept): ... };` | Moves a `linear [..]T` backing buffer from `src` to `dst` (`kept` stays owned by `src` on `Oom`; element owner preserved). |
| **`list_pop(xs)`** | `Some(xs, item) = borrow(a) list_pop(xs) else { case Empty(xs): ... };` | Pops the last linear element (`value` inherits element owner if any). |
| **`list_take(xs, idx)`** | `Some(xs, item) = borrow(a) list_take(xs, i) else { case Empty(xs): ... };` | O(1) swap-remove of element `idx` from a `linear [..]T` of linear elements. |
| **`list_reserve(a, xs, min_cap)`** | `Ok(xs) = borrow(a) list_reserve(a, xs, 64) else { case Oom(kept): ... };` | Pre-allocates capacity for at least `min_cap` elements; always returns 1-field `Ok { list }` / `Oom { list }` (`&xs` returns `bool` on non-linear `[..]T`). |
| **`list_try_compact(a, xs)`** | `xs = borrow(a) list_try_compact(a, xs);` | Best-effort shrink to fit `xs.len` via `a.ce_i_grow` (or `a.ce_i_free` if `len == 0`); leaves buffer untouched on `NULL` (`&xs` returns `bool`). |
| **`list_release(a, xs)`** | `list_release(a, xs);` | Verifies owner `a`, consumes `xs`, calls `a.ce_i_free` if non-`NULL`. Returns `Ok {}` / `NotEmpty { list }` for linear elements. |
| **`list_release_with(a, xs, drop_fn)`** | `defer list_release_with(a, xs, handle_close);` | Drains remaining linear elements via `drop_fn`, then frees buffer via `a.ce_i_free`. |
| **`forget(val)`** | `forget(h);` | Statically consumes a linear variable (private to defining module for encapsulated structs). |
| **`transition(val, Type<S>)`** | `transition(s, Socket<Errored>)` | Zero-cost typestate transition (private to defining module for encapsulated structs). |
| **`clone(owner.field)`** | `clone(s.ctrl)` | Strips borrow taint into a `linear struct`/`choice` field; requires `forget(owner)` on every path. |
| **`cancel(name)`** | `cancel(rb);` | Statically deactivates a named `defer(name)` (zero runtime flag). |

> **Duck-typed `Allocator` interface (`ce_i_*`):** Allocator-taking `list_*` built-ins accept any struct value (linear or non-linear, any name) defining the required bespoke fields:
> - `void *ce_i_ctx;` (always required)
> - `void *(*ce_i_grow)(void *ctx, void *ptr, size_t old_bytes, size_t new_bytes);` (`list_push`, `list_copy`, `list_reserve`, `list_move` dst, `list_try_compact`)
> - `void (*ce_i_free)(void *ctx, void *ptr, size_t bytes);` (`list_release`, `list_release_with`, `list_move` src, `list_try_compact`)
>
> Linear allocator structs (such as the built-in `linear struct Allocator`) trigger full ownership/borrow checks; `linear [..]T` lists require a linear allocator. Non-linear structs work directly on non-linear `[..]T` lists.
