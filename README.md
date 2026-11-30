# `ce` — C Extended (Higher RAII + Typestate Prototype)

A lightweight C-to-C transpiler written in C11 that adds **opt-in, zero-cost static checks** to C:

- **Higher RAII (Linear Types):** Resources cannot be silently dropped, overwritten, double-consumed, or used after consumption.
- **Zero-Cost Typestate:** Attach compile-time states to structs (`Socket<Unbound, Listening, Readable, Writeable, Errored>`). All states erase to the exact same C struct with zero runtime overhead and zero monomorphization.
- **Function-Scoped Result Choices (`<fn>.Result`):** Declare outcomes directly above a function; callers must handle every variant exhaustively.
- **Choice-Propagation & `boundary`:** Functions calling a `choice`-returning operation must return a `choice` themselves unless explicitly marked `boundary` (for entry points, C ABI callbacks, or error sinks).
- **State-Preserving Polymorphism (`<?var>`):** Write a single C function that works across ownership or lifecycle states (e.g., `Arena<?own>`) while preserving the caller's exact concrete state.
- **Compiler-Agnostic C99 Output:** Emits clean C99 with `#line` directives and passes `#include` directives straight through, fronting `gcc`, `clang`, or MSVC.

---

## Core Patterns

### 1. Function-Scoped Results & Pure Consume-and-Return
Passing a `linear` value always consumes it; operations return the resource in `<fn>.Result` (possibly in a new state):

```c
linear struct Socket<Unbound, Listening, Readable, Writeable, Errored> {
    SocketCtrl *ctrl;
};

linear choice {
    Ok         { Socket<Writeable> sock; int written; };
    WouldBlock { Socket<Writeable> sock; };
    Errored    { Socket<Errored>   sock; int err; };
}
socket_write(Socket<Writeable> s, const char *buf, int len) {
    int n = send(s.ctrl->fd, buf, len, 0);
    if (n < 0) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return WouldBlock { .sock = s };
        return Errored { .sock = transition(s, Socket<Errored>), .err = err };
    }
    return Ok { .sock = s, .written = n };
}
```

At the call site:

```c
socket_write.Result r = socket_write(w, buf, len);
switch (r) {
    case Ok(sock, n):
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
arena_alloc(Arena<?own> a, size_t n);
```

Passing an `Arena<External>` through `arena_alloc` preserves `External`, so calling `arena_destroy(Arena<Owned>)` on it afterward is a compile error.

### 3. Concrete Linear Containers (Implementor Pattern)
Raw C arrays of linear types (`Handle arr[4];`) are rejected at compile time because dynamic indexing `arr[i]` cannot be statically tracked. Instead, wrap collections in a concrete `linear struct` container backed by `T *items` using the same `<Owned, External>` ownership pattern (see `examples/vec_demo.ce`):

- **`push(v, item)`** → returns `Ok { vec }` or `Full { vec, item }` (hands `item` back on failure so nothing leaks).
- **`take(v, idx)`** → O(1) swap-remove handing out a real local linear `item`, avoiding dead holes in the array when an item errors and is closed.
- **`destroy(Owned)` / `release(External)`** → drains any remaining linear items before freeing (or releasing) the backing buffer.
- *(Macro/template generation for containers is intentionally deferred—concrete structs keep the compiler simple and output 100% readable C.)*

### 4. C-Like File Modules (`import`) & Encapsulation
Each `.ce` file is a C-like module (`import "arena.ce";`) that auto-emits its sibling `.h` header. Primitive `linear struct` fields, construction (`Arena<Owned>{ ... }`), `transition()`, and `forget()` are **private to the defining `.ce` file**, while composite `struct` types (like `ClientSession`) stay public and support per-field linear move-out/put-back (`sess.reader`).

---

## Building & Running

Requires a C11 compiler (tested with WinLibs GCC 15.2.0 on Windows).

```powershell
# Build the transpiler
mingw32-make

# Build & run in one step (auto-discovers imported .ce modules and invokes gcc)
.\ce.exe build examples/mod_demo/main.ce -o build/mod_app.exe
.\build\mod_app.exe

# Forward linker/compiler flags (e.g., -lws2_32, -O2, --cc clang, --keep-c)
.\ce.exe build examples/winsock_demo.ce -o build/winsock_demo.exe -lws2_32
.\build\winsock_demo.exe

# Or transpile-only to inspect generated C99 (+ sibling .h header)
.\ce.exe examples/winsock_demo.ce -o build/winsock_demo.c

# Run the full test suite (9 end-to-end runnable demos + 29 negative checker tests)
powershell -ExecutionPolicy Bypass -File .\run_tests.ps1
```

---

## Project Layout

- `src/` — Compiler implementation in C11 (`ce.h`, `lexer.c`, `parser.c`, `checker.c`, `codegen.c`, `main.c`) with chained 64 KB bump-arena allocation
- `examples/`
  - `socket_demo.ce` — Split `Readable`/`Writeable` streams, partial writes, `WouldBlock`, fatal `Errored` transition
  - `arena_demo.ce` — `Arena<Owned, External>` with `Arena<?own>` shared workload (heap + static buffer)
  - `winsock_demo.ce` — Real Winsock2 (`ws2_32`) TCP loopback using a 4 KB static `Arena<External>`, zero `malloc`, linear `WsaCtx`, and split read/write handles
  - `session_demo.ce` — Contagiously linear composite struct (`ClientSession`) with per-field move-out/put-back
  - `vec_demo.ce` — Concrete linear container (`ClientVec<Owned, External>`) with O(1) swap-remove `take` and draining `release`
  - `defer_demo.ce` — Block-scoped LIFO `defer` + zero-overhead static `defer(rb)` / `cancel(rb)` transactions
  - `slice_demo.ce` — `[]T` / `const []T` spans (`span_str`, `span_array`, `span_from`) with bounds-checked indexing and sub-slicing (`s[a..b]`, `s[a..]`)
  - `cfg_stress_demo.ce` — C99 `do/while`, bitwise/modulo assignments, multi-decl, function pointers, nested `switch`-in-loop, `for`/`continue` + `defer`, backward `goto`
  - `mod_demo/` — Multi-file module composition (`arena.ce` + `main.ce`) with automatic `.h` emission, `ce build`, and `linear struct` encapsulation
- `tests/` — 29 negative static-analysis tests covering leaks, double-consume, use-after-consume, typestates, live overwrites, exhaustive `switch`, `boundary`, per-field moves, raw arrays/slices, module privacy, short-circuit `&&`/`||`, `defer`/`cancel`, and nested loop/switch CFGs
- `editors/vscode/` — VS Code TextMate syntax highlighting extension for `.ce`/`.ceh` + `build_vsix.ps1`
- `Tasks.md` — Roadmap and design notes
