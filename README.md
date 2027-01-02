# `ce` — C Extended (Higher RAII + Typestate)

A **self-hosted** C-to-C transpiler (Stage-0 bootstrap in C11 under `src/`, default Stage-2 compiler written in `ce` under `selfhost/`) that adds **opt-in, zero-cost static checks** to C:

- **Higher RAII (Linear Types):** Resources cannot be silently dropped, overwritten, double-consumed, or used after consumption.
- **Zero-Cost Typestate:** Attach compile-time states to structs (`Socket<Unbound, Listening, Readable, Writeable, Errored>`, `CompileUnit<Parsed, Checked>`). All states erase to the exact same C struct with zero runtime overhead and zero monomorphization.
- **Function-Scoped & Named Choices (`<fn>.Result` / `choice Name`):** Tagged unions with exhaustive `switch` pattern matching and field bindings.
- **Choice-Propagation & `boundary`:** Functions calling a `choice`-returning operation must return a `choice` themselves unless explicitly marked `boundary` (for entry points, C ABI callbacks, or error sinks).
- **State-Preserving Polymorphism (`<?var>` & `<_>`):** Write a single C function that works across ownership or lifecycle states (e.g., `Arena<?own>`) while preserving the caller's exact concrete state, or accept any state in a sink (`FileHandle<_>`).
- **Spans (`[]T` / `const []T`):** Fat pointer + length views (`span_str`, `span_array`, `span_from`) with bounds-checked indexing (`s[i]`) and sub-slicing (`s[a..b]`, `s[a..]`), opt-out via `-DCE_NO_BOUNDS_CHECK`.
- **Static `defer` & `cancel`:** Block-scoped LIFO `defer` (plus `defer return <expr>;`) and zero-overhead compile-time named `defer(name)` / `cancel(name)` for rollback/commit transactions.
- **Scoped `borrow` & `borrow(owner)` Aliases:** Non-consuming `borrow` parameters eliminate handle-threading boilerplate, while `borrow(owner)` binds a non-escaping raw pointer alias checked against `=`, `&`, `return`, and use-after-consume.
- **Opt-In `compact` Layout Optimization:** Unadorned `struct`/`choice` keeps C99's exact WYSIWYG layout; mark internal types `compact` to pack fields by descending alignment, auto-expand positional initializers, reject `#pragma pack` conflicts, and guard address-taking with `&compact expr`.
- **C-Like File Modules (`import`) & Encapsulation:** Single-file modules auto-emitting sibling `.h` headers, with private fields/construction/`transition`/`forget` for primitive `linear struct`s.
- **Compiler-Agnostic C99 Output:** Emits clean C99 (`-Wall -Wextra -Werror`) with `#line` directives and passes `#include` directives straight through, fronting `gcc`, `clang`, or MSVC.

---

## Core Patterns

### 1. Function-Scoped Results & Pure Consume-and-Return
Passing a `linear` value always consumes it; operations return the resource in `<fn>.Result` (possibly in a new state):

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

At the call site, handle results with `switch`, or flatten sequential resource acquisition using `Variant(x) = expr else { case ... };` (zero new keywords; `else {}` can be omitted on 1-variant choices, existing consumed linear locals like `dev` are re-bound in place, and every `else` arm must cover all remaining variants and diverge via `return`, `break`, `continue`, or `goto` — see `examples/choice_bind_demo.ce`):

```c
Ok(ctx) = init_video() else {
    case Error(msg): return 1;
};
defer quit_video(ctx);

Ok(win) = create_window("App") else {
    case Error(msg): return 1;
};
defer destroy_window(win);
```

Or with a full `switch`:

```c
linear socket_write.Result r = socket_write(w, rem);
switch (r) {
    case Ok(sock, n):
        rem = rem[n..];
        w = sock;
        break;
    case WouldBlock(sock):
        w = sock;
        break;
    case Errored(sock, err):
        socket_close(sock);
        return WriteFailed { .err = err };
}
```

### 2. Three-Way Ownership with `<?var>` State Polymorphism
One `Arena` struct, two compile-time ownership states—no duplicate classes and no runtime `bool owns_memory` flag:

```c
linear struct Arena<Owned, External> {
    char *base;
    size_t cap;
    size_t offset;
};

// 1. Managed heap allocation -> Arena<Owned> (must end in arena_destroy)
// 2. Static/stack buffer     -> Arena<External> (must end in arena_release, never freed)
// 3. Adopted external heap   -> Arena<Owned> (explicitly transfers ownership)

linear choice {
    Ok  { Arena<?own> arena; Block block; };
    Oom { Arena<?own> arena; };
}
arena_alloc(linear Arena<?own> a, size_t n);
```

Passing an `Arena<External>` through `arena_alloc` preserves `External`, so calling `arena_destroy(Arena<Owned>)` on it afterward is a compile error.

### 3. Non-Consuming `borrow` Parameters, `borrow(owner)` Aliases & `clone()`
For non-consuming operations on linear handles (allocators, GPU devices, shared read-only assets, composite structs), mark parameters `borrow` so callers keep ownership without threading the handle back through every return value. Inside the callee, a `borrow` parameter cannot be consumed, `forget()`-ed, `transition()`-ed, or modified. Accessors returning a pointer or slice tied to a `borrow` parameter declare `borrow(param)` on the return type:

```c
linear choice { Ok { ArenaOwner owner; }; Error {}; }
arena_create(void);

borrow(o) CeArena *arena_ptr(borrow ArenaOwner o) { return o.arena; } // non-consuming accessor
borrow(f) FILE *file_fp(borrow FileHandle<_> f)   { return f.fp; }    // works with typestate wildcards
```

When interoperating with legacy C APIs that require a raw pointer (`FILE *` with `fprintf`, `CeArena *`, SDL3) or returning borrowed slices (`borrow(a) []char`), bind or rebind a **non-escaping local alias** tied to the live linear owner using RHS `borrow(owner)` (see `examples/borrow_demo.ce`, `examples/arena_demo.ce`, and `selfhost/`):

```c
Ok(fh) = file_open_write(path) else { case Error: return 1; };
defer file_close(fh);

FILE *fp = borrow(fh) file_fp(fh);
fprintf(fp, "hello\n"); // OK: passed downward to C/CE functions or dereferenced
// global = fp;          // ERROR: cannot assign borrowed variable (cannot escape)
// FILE *copy = fp;      // ERROR: cannot copy borrowed variable
// FILE **pp = &fp;      // ERROR: cannot take address of borrowed variable
// return fp;            // ERROR: cannot return borrowed variable
```

- **Flow-sensitive borrow tracking:** Taint propagates from linear struct pointer/slice fields, `borrow(param)` calls, casts (`(void *)fp`), pointer arithmetic (`fp + n`), and ternaries (`?:`). Cursor rebinds (`p = borrow(owner) p + 1;`) are allowed; using a borrowed alias after its owner is consumed or rebound (including across loop back-edges), passing a borrowed alias/parameter alongside consuming its owner in the same call (`foo(fp, fh)` / `foo(fh, fh)`), or disagreeing on borrow owner/version across branch merges is rejected at compile time.
- **Dependent linear resources:** `borrow(owner)` also works on **linear** return types (`borrow(a) linear Block fn(...)`), inline `linear choice`s (`borrow(a) linear choice { Ok { Block blk; borrow []char view; }; Error { const char *msg; }; }`), local declarations (`linear Block blk = borrow(a) ...;`), choice destructuring (`Ok(blk, view) = borrow(a) ...`), and owner-matched consuming parameters (`void block_free(borrow Buf b, borrow(b) linear Block blk)`). The owner cannot be consumed while any dependent linear variable is still live, and dependencies propagate automatically through composite struct linear fields (`pair.a`), `transition()`, and linear-returning transforms. In a `borrow(owner) linear choice`, non-linear pointer/slice fields stay untainted (e.g., `Error { const char *msg; }`) unless explicitly marked `borrow`.
- **`clone()` sacrifice rule:** When splitting an owned linear handle into new linear structs (e.g., splitting a connected `Socket<Unbound>` into ref-counted `Socket<Readable>` + `Socket<Writeable>` in `examples/winsock_demo.ce`), `clone(owner.field)` strips borrow taint **only** into a `linear struct` or `linear choice` field and **requires sacrificing `owner` via `forget(owner)`** on every path. Keeping `owner` alive alongside a cloned alias is rejected (use `borrow(owner) []T` instead).

### 4. Spans (`[]T` / `const []T`) & Static Disjoint-Range Aliasing
Fat `{ T *ptr; size_t len; }` views with runtime bounds checking (disabled under `-DCE_NO_BOUNDS_CHECK`):

- `span_str("hello")` — `const []char` from a string literal (strips trailing `\0`, `len = sizeof - 1`)
- `span_array(buf)` — `[]T` from a fixed-size C array (`len = sizeof(buf) / sizeof(buf[0])`)
- `span_from(ptr, len)` — `[]T` / `const []T` from a raw pointer + length
- Indexing `s[i]` and sub-slicing `s[a..b]` / `s[a..]` / `s[..b]` are bounds-checked; `[]LinearType` is rejected at compile time.
- **Opt-in `restrict` slice-aliasing check:** Unadorned `[]T` parameters allow overlapping/dynamic sub-slices (C-like, e.g. `memmove`-style shifts). Marking a slice parameter `restrict []T` opts into static disjoint-range checking at call sites: provably disjoint constant or symbolic splits (`s[0..2], s[2..4]`, `s[..mid], s[mid..]`) and shared `const []T` reads pass, while overlapping or unproven mutable pairs (`s, s`, `s[0..3], s[2..4]`, `buf, buf[1..]`, or mutating `mid` between sub-slices) are rejected at compile time.

### 5. Block-Scoped LIFO `defer`, `cancel(name)` & `defer return`
`defer` runs in reverse (LIFO) order on block exit, `return`, `break`, and `continue`, and is statically tracked at exit points by the linear checker. Use `defer return <expr>;` to run active LIFO `defer`s **before** evaluating `<expr>` (useful when helpers release child resources back into a linear parent handle before returning it):

```c
defer(rb) tx_rollback(tx);
if (step_failed) {
    return -1; // rb runs automatically, consuming tx
}
cancel(rb);    // statically deactivates rb (zero runtime flag)
tx_commit(tx);
```

### 6. Named `choice` (Tagged-Union Variants) & Pipeline Typestate
Standalone named choices compile to C99 tagged unions (`enum` + `union`) with exhaustive `switch` pattern matching, and support forward typedefs (`typedef struct Expr Expr;`) for recursive ASTs (see `selfhost/ast.ce`):

```c
choice ExprData {
    Int    { char *lit; };
    Binary { TokenKind op; Expr *lhs; Expr *rhs; };
    ...
};

switch (e->data) {
    case Int(lit):            fputs(lit, out); break;
    case Binary(op, lhs, rhs): ... break;
    // missing any variant is a compile-time error
}
```

Pipeline stages can also be enforced with typestate subtypes (as in `selfhost/`):
- `ce_parse_unit(...)` → `CompileUnit<Parsed>`
- `ce_check_unit(..., CompileUnit<Parsed>, ...)` → `CompileUnit<Checked>`
- `ce_codegen_unit(CompileUnit<Checked>, ...)` — compile-time error to codegen an unchecked unit.

### 7. Concrete Linear Containers (Implementor Pattern)
Raw C arrays (`Handle arr[4];`) and slices (`[]Handle`) of linear types are rejected at compile time because dynamic indexing cannot be statically tracked. Wrap collections in a concrete `linear struct` container backed by `T *items` using the `<Owned, External>` pattern (see `examples/vec_demo.ce`):

- **`push(v, item)`** → returns `Ok { vec }` or `Full { vec, item }` (hands `item` back on failure so nothing leaks).
- **`take(v, idx)`** → O(1) swap-remove handing out a real local linear `item`.
- **`destroy(Owned)` / `release(External)`** → drains any remaining linear items before freeing/releasing the backing buffer.

### 8. C-Like File Modules (`import`) & Encapsulation
Each `.ce` file is a module (`import "arena.ce";`) that auto-emits its sibling `.h` header. Primitive `linear struct` fields, construction (`Arena<Owned>{ ... }`), `transition()`, and `forget()` are **private to the defining `.ce` file**, while composite `struct` types (like `ClientSession`) stay public and support per-field linear move-out/put-back (`sess.reader`).

**Interop guidance — `#include` vs `import` vs local `extern`:**

- **`#include <foo.h>` / `#include "foo.h"` is the passthrough for C declarations.** Preprocessor lines are forwarded verbatim to the emitted C (and into the module's sibling `.h`), so anything a system or vendored header declares reaches the C compiler through the include — never through `ce`.
- **`import "mod.ce"` is for other CE code only.** It pulls in a `.ce` module's public surface (types, functions, `enum` constants) and emits `#include "mod.h"` in the generated C.
- **Local code should be CE.** When you vendor third-party C and want to keep it exactly as it is, `#include` its header as usual and **redeclare its exports locally** in the calling `.ce` module (`extern int foo(void);`, `extern type HANDLE;`, ...). Those local prototypes are the checker's contract — they let `ce` typecheck calls and document what the module uses — and they are deliberately **not** emitted into the generated C, because the forwarded `#include` already supplies the authoritative declaration (emitting a second one can clash with platform headers, e.g. MinGW/UCRT's `__declspec(dllimport)` marks).
- See `examples/winsock_demo.ce` and `examples/socket_demo.ce` for the pattern in practice: `#include <winsock2.h>` plus local `extern` prototypes for every Winsock/CRT function the module calls.

**`import` is a visibility directive — cycles are legal.** Importing a module makes its public surface visible in the current module; importing it again (directly, or through any path that re-enters a module already being imported — including the compile root itself) does nothing and moves on — the symbols resolve against the declarations already pulled in. Mutual recursion across modules (`a.ce` imports `b.ce` and vice versa) is therefore a legal program shape, whether the cycle sits inside the imports or runs back through the root file: the parser seeds the ancestor chain with the compile root, so back-imports into it are cycles too. On the C side each emitted `.c` includes its own `#pragma once`-guarded `.h` (which carries the type definitions and prototypes), so a cycle that pulls the root's header back in cannot re-define its types, and the build graph deduplicates modules, so nothing double-compiles or loops. Nothing is reported for a cycle — there is nothing wrong with it.

### 9. Opt-In `compact` Struct & Choice Layout Optimization
Unadorned `struct` and `choice` declarations preserve C99's exact "what you see is what you get" field layout (use them by default whenever exact memory layout matters — C ABI, GPU vertex buffers, `memcpy`, wire formats — or when you prefer plain `&x` syntax). Mark a type `compact` (`compact struct`, `compact linear struct`, `compact choice`) when **its exact in-memory field order isn't important** and you allow the compiler to reorder fields for better packing/alignment as an optimization (see `examples/compact_demo.ce` and `selfhost/ast.ce`):

```c
compact struct Packed { bool a; void *ptr; bool b; double val; }; // 24 B instead of 32 B
Packed p = { true, &x, false, 3.25 };  // positional init auto-expands to designated (.a = ..., .ptr = ...)
const Packed *cp = &compact p;         // explicit &compact callout required to take address
```

- Normal unadorned structs are completely fine everywhere else, especially when fields are already aligned or ABI-fixed, since they allow plain `&s` without extra ceremony.
- Declaring a `compact` struct/choice under an active `#pragma pack(...)` is a compile-time error.
- Taking a plain `&expr` of a `compact` struct/choice value is rejected (`use '&compact expr'`) so reordered layouts are never silently passed to C APIs expecting source field order. (In pointer-heavy builder functions, bind a local alias once — e.g. `OverlayBatch *obp = &compact ob;` — to avoid repeating `&compact`.)
- **Practical tip:** `compact` shrinks runtime `sizeof` and array/pool memory (not binary size) and pays off most when combined with narrow `bool` flags and `uint8_t` state/enum fields since you don't have to manually keep fields sorted in source.

---

## Real-World Architectural Patterns

Distilled from wrapping real C APIs (such as SDL3 GPU/audio/windowing in `ce_sdl3_wrap`):

- **Wrap every external handle/allocation in a linear type:** Keep OS/library handles (`FILE *`, sockets, GPU/audio handles, `malloc` blocks) behind encapsulated `linear struct`s in thin boundary modules so app code never holds raw resource pointers.
- **Co-locating coupled typestate resources vs. cross-module wrapping:** Keep resources sharing joint C-handle state transitions (e.g. `SdlWindow<Unclaimed, Claimed>` + `GpuDevice`) in the same `.ce` module; when scaling across multiple independent backends, wrap the resource in a backend-private `linear struct` (e.g. `GpuClaimedWindow`) that consumes `SdlWindow` on claim and returns it on release.
- **Scoped pass tokens (`Begin*`/`End*`):** `begin_pass(Parent p)` consumes `p` into a `PassToken` and `end_pass(PassToken t)` returns `Parent` — statically preventing forgotten `EndPass`, nested passes, or mid-pass submission at zero runtime cost.
- **Safe C-buffer mapping via typestate + spans:** Pair `linear struct TransferBuf<Unmapped, Mapped>` with a bounds-checked `[]uint8_t` span returned by `map` (`release` requires `Unmapped`).
- **`borrow` parameters for non-consuming ops & shared assets:** Pass `borrow GpuDevice dev` to resource creation/destruction/queries and `borrow GpuMesh` / `borrow GameMeshes` into draw loops; reserve consuming parameters strictly for destroy or typestate transitions — eliminating `*Owner`/`*Ref` aliasing pairs and `dev` return-threading.
- **Transactional multi-resource init:** Register named `defer(dN)` after each fallible step; on final success, `cancel(dN)` each and move all owners into the returned struct.
- **`defer return <expr>;` for consumed-resource helpers:** When a helper consumes and returns a linear resource after temporary child cleanup (e.g. typestate transitions or `Arena<?own>`), use `defer return <expr>;` so active LIFO `defer`s run *before* `<expr>` is evaluated (capture thread-local C error strings like `SDL_GetError()` beforehand).
- **Reuse `<fn>.Result` across sibling builders:** Declare sibling builders to return `mesh_upload.Result` (or a shared named `choice`) for zero-boilerplate tail-return delegation.
- **Linear swap-on-resize inside loops:** Create the new resource first (`Ok(new_depth) = ...`); only on `Ok`, release the old one and immediately re-assign (`gpu_release_texture(dev, depth); depth = new_depth;`) so loop linear-state invariance holds on both paths.
- **Contagiously linear state bundles & `enum` module constants:** Keep long-lived handles (`dev`, `audio`, `win`, `meshes`) in `main()` with `defer` and pass them via `borrow`; put only per-frame swapped/transitioned resources (`depth`, `overlay_tb`) in `struct FrameState`, and use `enum { MAX_ENEMIES = 128 };` instead of `#define` for cross-module integer constants (since `enum` exports into `.h`).
- **Opt-in `compact` for internal/pooled structs:** Pair `compact` with narrow `bool` flags and `uint8_t` states to shrink runtime `sizeof` and pool memory (`SdlInputState`: 136 B → 52 B), bind a local `T *p = &compact x;` alias in pointer-heavy builders, and keep FFI/GPU/shader ABI structs (`Vertex3D`, `FrameUBO`) unadorned.

---

## Language Reference (Additions Over C99)

- **Keywords:** `linear`, `choice`, `boundary`, `import`, `defer`, `cancel`, `forget`, `transition`, `borrow`, `compact`, `restrict` (plus contextual `extern [linear] type Name[<S1, S2>];`)
- **Types:** `[]T` / `const []T` (fat slice `{ ptr, len }`), `[](T)` (slice of pointer/qualified element), `[..]T` / `[..](T)` (non-linear growable list `{ ptr, len, cap }`), `linear [..]T` / `linear [..](T)` (linear owning growable list), built-in `linear struct Allocator` (and any duck-typed linear or non-linear struct implementing the `ce_i_*` allocator interface)
- **Typestate Syntax:** `<S1, S2>` on decls, `<S1 | S2>` union states, `<?var>` state-preserving polymorphism, `<_>` wildcard sink, `<fn>.Result` for inline function-scoped choices
- **C99 Interop:** `#include` / `#define` / `#ifdef` passthrough (the canonical way C declarations reach the compiler — see [interop guidance](#8-c-like-file-modules-import--encapsulation)), checker-only `extern` prototypes for C stdlib/OS APIs (not emitted; the `#include` supplies the real declaration), `volatile`, `inline`, wide/UTF string & char literals (`L"..."`, `L'x'`), scientific-notation float literals (`1e9`, `1e-3`), GCC/Clang/MSVC attributes & calling conventions (`__attribute__((...))`, `__declspec(...)`, `WINAPI`/`CALLBACK`/`__stdcall`), inline assembly (`__asm__ [volatile] (...)`), variadic CE definitions (`...`, `va_list`, `va_start`/`va_arg`/`va_copy`/`va_end`), `do/while`, bitwise/modulo assignments, multi-variable declarations, function pointers, forward `typedef struct Foo Foo;`

### Built-ins Reference

| Built-in | Signature / Usage | Notes |
| :--- | :--- | :--- |
| **`span_str(lit)`** | `const []char s = span_str("hello");` | Slice from string literal (`len = sizeof - 1`, strips trailing `\0`). |
| **`span_array(arr)`** | `[]T s = span_array(buf);` | Slice from a fixed-size C array (`len = sizeof(buf) / sizeof(buf[0])`). |
| **`span_from(ptr, len)`** | `[]T s = span_from(ptr, len);` | Slice from a raw pointer + length. Inherit `borrow(owner)` if `ptr` is borrowed. |
| **`list_new([T])`** | `linear [..]T xs = borrow(a) list_new();` | Creates an empty dynamic list tied to `a` (`list_new(T)` also supported for simple `T`). |
| **`list_push(a, &xs, val)`** | `if (!list_push(a, &p->names, s)) return false;` | Non-linear `[..]T` only: mutates `&xs` in place and returns `bool` (`true` on ok, `false` on OOM). |
| **`list_push(a, xs, val)`** | `Ok(next) = borrow(a) list_push(a, xs, val) else { case Oom(kept): ... };` | By-value push returning `Ok { list }` / `Oom { list }`. On `linear [..]T`, consumes `xs` and verifies owner `a`. For linear element types, consumes `val`, returns `Oom { list, value }`, and locks a single uniform element owner (which may differ from `a`). |
| **`list_copy(dst, xs)`** | `Ok(cp) = borrow(dst) list_copy(dst, xs) else { case Oom(empty): ... };` | Borrows `xs` without consuming it; allocates a copy in `dst` and returns `Ok { list }` or `Oom { list }`. Rejected for linear element types. |
| **`list_move(src, dst, xs)`** | `Ok(moved) = borrow(dst) list_move(src, dst, xs) else { case Oom(kept): ... };` | Moves a `linear [..]T` list's backing buffer from `src` to `dst` (preserving any element owner). On `Ok`, `moved` is owned by `dst` and `src`'s buffer is freed; on `Oom`, `kept` stays owned by `src`. |
| **`list_pop(xs)`** | `Some(xs, item) = borrow(a) list_pop(xs) else { case Empty(xs): ... };` | Pops the last element from a `linear [..]T` of linear elements (no allocator arg). Returns `Some { list, value }` or `Empty { list }`; `value` inherits the list's element owner if any. |
| **`list_take(xs, idx)`** | `Some(xs, item) = borrow(a) list_take(xs, i) else { case Empty(xs): ... };` | O(1) swap-remove of element `idx` from a `linear [..]T` of linear elements (returns `Empty { list }` if `idx >= len`). |
| **`list_reserve(a, xs, min_cap)`** | `Ok(xs) = borrow(a) list_reserve(a, xs, 64) else { case Oom(kept): ... };` | Pre-allocates capacity for at least `min_cap` elements. Always returns 1-field `Ok { list }` / `Oom { list }` (including for linear element types). Supports `&xs` returning `bool` on non-linear `[..]T`. |
| **`list_try_compact(a, xs)`** | `xs = borrow(a) list_try_compact(a, xs);` | Best-effort shrink to fit `xs.len` via `a.ce_i_grow(a.ce_i_ctx, ptr, old, new)` (or `a.ce_i_free` if `len == 0`). Returns list unchanged if allocator returns `NULL` (non-linear `&xs` returns `bool`). |
| **`list_release(a, xs)`** | `list_release(a, xs);` | Verifies `xs` is borrowed from `a`, consumes `xs`, and calls `a.ce_i_free` if non-`NULL`. For linear element types, returns `Ok {}` / `NotEmpty { list }` instead of dropping non-empty elements. |
| **`list_release_with(a, xs, drop_fn)`** | `defer list_release_with(a, xs, handle_close);` | Drains all remaining elements in a `linear [..]T` of linear elements by calling `drop_fn(elem)`, then frees the backing buffer via `a.ce_i_free`. |
| **`forget(val)`** | `forget(h);` | Statically consumes a linear variable (destructor/sink, private to defining `.ce` module for encapsulated structs). |
| **`transition(val, Type<S>)`** | `transition(s, Socket<Errored>)` | Zero-cost compile-time typestate transition (private to defining `.ce` module for encapsulated structs). |
| **`clone(owner.field)`** | `clone(s.ctrl)` | Strips borrow taint only into a `linear struct` or `linear choice` field; requires sacrificing `owner` via `forget(owner)` on every path. |
| **`cancel(name)`** | `cancel(rb);` | Statically deactivates a named `defer(name)` (zero runtime flag). |

> **Dynamic lists (`linear [..]T` / `linear [..](T)`) & the duck-typed `Allocator` interface:** All allocator-taking `list_*` built-ins accept **any struct value** (linear or non-linear, regardless of struct name) implementing the subset of the `ce_i_*` allocator interface that the operation requires:
>
> ```c
> void *ce_i_ctx;                                                          // always required
> void *(*ce_i_grow)(void *ctx, void *ptr, size_t old_bytes, size_t new_bytes); // list_push, list_copy, list_reserve, list_move (dst), list_try_compact
> void (*ce_i_free)(void *ctx, void *ptr, size_t bytes);                   // list_release, list_release_with, list_move (src), list_try_compact
> ```
>
> Passing a **linear** allocator struct (including the built-in `linear struct Allocator`) enables full ownership and borrow-owner enforcement; `linear [..]T` lists require a linear allocator. Passing a **non-linear** struct (e.g., a bump arena wrapper with only `ce_i_ctx` and `ce_i_grow`) works directly on non-linear `[..]T` lists without `defer` drop boilerplate. Use parentheses for pointer/qualified element types (`linear [..](const char *) names;`, `linear [..](char **) list;`) so outer pointers (`linear [..](char *) *out;`) stay unambiguous. Sub-slicing `xs[a..b]` yields a borrowed `[]T` view, and `xs[i]` is bounds-checked (opt out with `-DCE_NO_BOUNDS_CHECK`). See [examples/list_demo.ce](examples/list_demo.ce) and [examples/list_linear_demo.ce](examples/list_linear_demo.ce).

---

## Design Principles & Contributor Workflow

- **Explicit & opt-in by default:** Keep plain C constructs C-like with zero surprise restrictions. Static checks beyond direct linear ownership are opt-in (e.g., `compact` for layout packing, `restrict []T` for static slice-aliasing proofs, `borrow(param)` for lifetime-tied returns/dependents). Plain C pointers inside non-linear sub-structs or behind `->` are intentionally **not** auto-tainted — embed a `linear` field or expose an explicit `borrow(param)` accessor when checking is desired.
- **Explicit `linear` declarations:** Local variables, struct fields, consuming parameters (`linear T` vs `borrow T` vs copyable `T`), and linear return types (`linear T fn(...)`) must be declared with `linear` so ownership and moves are visible at a glance; non-consuming `borrow` parameters, choice variant fields, and inferred destructuring bindings (`Ok(x) = ...`, `case Ok(x):`) stay uncluttered.
- **Stage-0 ↔ Stage-2 parity:** Mirror every compiler change in both `src/` (C11 Stage-0) and `selfhost/` (CE Stage-2), then verify with a clean 3-stage bootstrap and `run_tests.ps1` on both `.\build\ce_stage0.exe` and `.\ce.exe`.
- **Standard workflows (`feature`, `verify`, `sync`, `release`):** See [COMMANDS.md](COMMANDS.md).

---

## Building, Bootstrapping & Testing

Requires a C11/C99 compiler (tested with WinLibs GCC 15.2.0 on Windows).

```powershell
# Default build: Stage-0 (src/) -> Stage-1 -> Stage-2 self-hosted ce.exe (-O2)
mingw32-make

# Or build only the C11 Stage-0 bootstrap compiler (build/ce_stage0.exe)
mingw32-make stage0

# Build & run in one step (incremental cache in .ce_tmp/ with transitive import traversal; pass --no-cache to force full rebuild)
.\ce.exe build examples/mod_demo/main.ce -o build/mod_app.exe
.\build\mod_app.exe

# Forward linker/compiler flags (e.g., -lws2_32, -O2, -DCE_NO_BOUNDS_CHECK, --cc clang, --no-cache)
.\ce.exe build examples/winsock_demo.ce -o build/winsock_demo.exe -lws2_32
.\build\winsock_demo.exe

# Transpile-only to inspect generated C99 (+ sibling .h header, write-if-changed)
.\ce.exe examples/winsock_demo.ce -o build/winsock_demo.c

# Run the full 117-test suite (22 end-to-end runnable/build tests + 95 negative checker tests)
powershell -ExecutionPolicy Bypass -File .\run_tests.ps1
# (Optional: test a specific binary via -CeExe .\build\ce_stage0.exe)

# Run the C11 vs self-hosted CE speed/memory/size benchmark
powershell -ExecutionPolicy Bypass -File .\profile_bench.ps1
```

---

## Project Layout

- `selfhost/` — **Self-hosted `ce` compiler** (default `ce.exe` via Stage-2 bootstrap; 100% linearly owned memory/files, `CompileUnit<Parsed, Checked>` typestate, `compact choice ExprData` / `compact` AST structs, fixed-point verified):
  - `arena.ce` — Chained 64 KB bump arena (`ArenaOwner` + `arena_ptr(borrow ArenaOwner)`)
  - `file.ce` — `linear struct FileHandle<Read, Write>`, `file_open_read`, `file_open_write`, `file_fp(borrow FileHandle<_>)`, `file_close`, `ce_read_file`
  - `ast.ce` — `compact` Tokens, `TypeRef`, `compact choice ExprData`, `SwitchCase`, `Stmt`, `ParamDecl`, `Decl`, `Program`, `CompileUnit<Parsed, Checked>`
  - `lexer.ce`, `parser.ce`, `checker.ce`, `codegen.ce`, `main.ce` — Full compiler pipeline & `ce build` driver
- `src/` — Stage-0 C11 bootstrap compiler (`ce.h`, `lexer.c`, `parser.c`, `checker.c`, `codegen.c`, `main.c`)
- `examples/`
  - `socket_demo.ce` — Split `Readable`/`Writeable` streams, partial writes, `WouldBlock`, fatal `Errored` transition
  - `arena_demo.ce` — `Arena<Owned, External>` with `Arena<?own>` shared workload, flat `Ok(...) = ...`, and `defer return`
  - `winsock_demo.ce` — Real Winsock2 (`ws2_32`) TCP loopback using a 4 KB static `Arena<External>`, zero `malloc`, linear `WsaCtx`, split read/write handles, and `[]char` spans
  - `session_demo.ce` — Contagiously linear composite struct (`ClientSession`) with per-field move-out/put-back and flat choice destructuring
  - `vec_demo.ce` — Concrete linear container (`ClientVec<Owned, External>`) with O(1) swap-remove `take` and draining `release`
  - `defer_demo.ce` — Block-scoped LIFO `defer`, `defer return <expr>;`, and zero-overhead static `defer(rb)` / `cancel(rb)` transactions
  - `slice_demo.ce` — `[]T` / `const []T` spans (`span_str`, `span_array`, `span_from`) with bounds-checked indexing, sub-slicing (`s[a..b]`, `s[a..]`, `s[..b]`), disjoint-range mutable slices, and shared `const` reads
  - `choice_bind_demo.ce` — Flat `Variant(x) = expr else { ... };` destructuring, 1-variant omitted `else`, in-place re-binding, and `borrow` parameters
  - `borrow_demo.ce` — Non-consuming `borrow` accessor parameters, `borrow(param)` returns, RHS `borrow(owner)` local bindings, cursor rebinds, owner rebinding, and dependent linear resources (`Buf` → `Block`)
  - `compact_demo.ce` — Opt-in `compact struct`/`linear struct`/`choice` layout packing (`sizeof` shrinkage), positional-to-designated init expansion, and `&compact expr`
  - `cfg_stress_demo.ce` — C99 `do/while`, bitwise/modulo assignments, multi-decl, function pointers, nested `switch`-in-loop, `for`/`continue` + `defer`, backward `goto`
  - `mod_demo/` — Multi-file module composition (`arena.ce` + `main.ce` + `app/subdir_main.ce`) with automatic `.h` emission, `ce build`, `borrow(a) []char`, and `linear struct` encapsulation
- `tests/` — 89 negative static-analysis tests covering leaks, double-consume, use-after-consume, typestates, live overwrites, explicit `linear` local/field/param/return declarations, exhaustive `switch`, `boundary`, per-field moves/reads/borrows, raw arrays/slices, dynamic lists (`[..]T` / `Allocator`), module privacy, short-circuit `&&`/`||`, `defer`/`cancel`/`defer return`, `choice_bind`, `borrow` (escape, rebind, loop/branch mismatch, dependent linear parent-child ordering, composite fields, multi-owner/per-field tracking, explicit `borrow` choice fields), `clone()` sacrifice, opt-in `restrict` slice aliasing, `compact` (`#pragma pack` + `&compact`), and nested loop/switch CFGs
- `profile_bench.ps1` & `profile_report.md` — C11 vs self-hosted CE benchmark harness and latest performance/memory/binary-size report
- `editors/vscode/` — VS Code TextMate syntax highlighting extension for `.ce`/`.ceh` + `build_vsix.ps1`
- `COMMANDS.md` — Agent & contributor procedures (`feature`, `verify`, `sync`, `release`)
- `SANITIZE.md` — Guide for running `-fanalyzer`, ASan/UBSan/TSan, CBMC, Frama-C, and `libFuzzer` on emitted C99
- `Tasks.md` — Roadmap and design notes
- `LICENSE` — zlib License
