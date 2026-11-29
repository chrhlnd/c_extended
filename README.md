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

---

## Building & Running

Requires a C11 compiler (tested with WinLibs GCC 15.2.0 on Windows).

```powershell
# Build the transpiler
mingw32-make

# Check + transpile a .ce file to C99
.\ce.exe examples/winsock_demo.ce -o build/winsock_demo.c

# Compile and run the generated C99
gcc -std=c99 -Wall -Wextra -Werror build/winsock_demo.c -o build/winsock_demo.exe -lws2_32
.\build\winsock_demo.exe

# Run the full test suite (3 end-to-end runnable demos + 13 negative checker tests)
powershell -ExecutionPolicy Bypass -File .\run_tests.ps1
```

---

## Project Layout

- `src/` — Compiler implementation in C11 (`ce.h`, `lexer.c`, `parser.c`, `checker.c`, `codegen.c`, `main.c`)
- `examples/`
  - `socket_demo.ce` — Split `Readable`/`Writeable` streams, partial writes, `WouldBlock`, fatal `Errored` transition
  - `arena_demo.ce` — `Arena<Owned, External>` with `Arena<?own>` shared workload (heap + static buffer)
  - `winsock_demo.ce` — Real Winsock2 (`ws2_32`) TCP loopback using a 4 KB static `Arena<External>`, zero `malloc`, linear `WsaCtx`, and split read/write handles
- `tests/` — Negative static-analysis tests (leaks on `return`/`if`/`while`/`goto`, double-consume, use-after-consume, wrong typestate, live overwrite, non-exhaustive `switch`, discarded returns, missing `boundary`, undeclared calls)
- `Tasks.md` — Roadmap and open design notes
