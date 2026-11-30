# `ce` SDK — C Extended (Higher RAII + Typestate)

`ce` is a self-hosted C-to-C transpiler that adds **opt-in, zero-cost static safety** to C99: linear resource ownership (Higher RAII), compile-time typestate, exhaustive tagged-union `choice`s, bounds-checked `[]T` spans, static `defer`/`cancel`, and C-like file modules.

Emits clean, dependency-free C99 (`-Wall -Wextra -Werror`) with `#line` directives for `gcc`, `clang`, or MSVC.

---

## Contents
- `bin/ce.exe` — Self-hosted `ce` compiler binary (Windows x64)
- `examples/` — Runnable `.ce` examples (sockets, arenas, Winsock2, spans, `defer`/`cancel`, containers, modules)
- `tests/` — 29 negative static-checker tests demonstrating every compile-time error check
- `run_tests.ps1` — Full 38-test verification suite (`powershell -ExecutionPolicy Bypass -File .\run_tests.ps1 -CeExe .\bin\ce.exe`)
- `README.md` — This SDK reference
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
ce build <entry.ce> [-o <out.exe>] [--cc <compiler>] [--keep-c] [cc flags...]
```

| Flag | Description |
| :--- | :--- |
| `-o <file>` | Output `.c` (transpile mode) or executable (`ce build` mode) |
| `--emit-header <file>` | Explicitly write generated module `.h` header |
| `--check-only` | Run parser and linear/typestate checker without emitting C |
| `--cc <compiler>` | C compiler for `ce build` (default: `gcc`) |
| `--keep-c` | Keep intermediate `.ce_tmp/*.c` and `.h` files after `ce build` |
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
socket_write(Socket<Writeable> s, const []char data) {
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
socket_write.Result r = socket_write(w, rem);
switch (r) {
    case Ok(sock, n):        rem = rem[n..]; w = sock; break;
    case WouldBlock(sock):   w = sock; break;
    case Errored(sock, err): socket_close(sock); return WriteFailed { .err = err };
}
```

### 2. Choice-Propagation & `boundary`
Any function calling a `choice`-returning function must return a `choice` itself unless explicitly marked `boundary` (e.g., `boundary int main(void)` or error-handling sinks).

### 3. Typestate Polymorphism (`<?var>`) & Wildcards (`<_>`)
- `Arena<?own>` preserves the caller's concrete state (`Owned` vs `External`) across calls without duplicating code.
- `FileHandle<_>` accepts a linear resource in any state (useful for destructors/sinks).
- `Socket<Unbound | Listening | Errored>` accepts a union of specific states.

### 4. Linear Owner + Non-Linear Handle
For high-frequency allocators or streams, pair a `linear` owner (enforcing cleanup via `defer`) with a plain non-linear pointer/handle:

```c
linear choice {
    Ok    { ArenaOwner owner; CeArena *arena; };
    Error {};
}
arena_create(void);

// Caller:
case Ok(owner, arena): {
    defer arena_destroy(owner); // guaranteed on every exit path
    // pass plain CeArena* to helper functions
}
```

### 5. Spans (`[]T` / `const []T`)
Fat `{ T *ptr; size_t len; }` views with runtime bounds checking:
- `span_str("hello")` — `const []char` from string literal (`len = sizeof - 1`, strips `\0`)
- `span_array(buf)` — `[]T` from fixed-size C array
- `span_from(ptr, len)` — `[]T` / `const []T` from pointer + length
- Indexing `s[i]` and sub-slicing `s[a..b]`, `s[a..]`, `s[..b]` are bounds-checked (opt out with `-DCE_NO_BOUNDS_CHECK`).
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

### Keywords & Built-ins Summary
- **Keywords:** `linear`, `choice`, `boundary`, `import`, `defer`, `cancel`, `forget`, `transition`, contextual `extern [linear] type`
- **Built-ins:** `span_str`, `span_array`, `span_from`
- **Syntax:** `[]T`, `const []T`, `s[a..b]`, `<S1 | S2>`, `<?var>`, `<_>`, `<fn>.Result`
