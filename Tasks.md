# `ce` (C Extended) — Next Steps & Discussion Tasks

## Locked-In Design (Implemented in v0.1)
- [x] **Function-scoped result types (`<fn>.Result`)**: Inline `linear choice { ... } fn_name(...)` lowers to `<fn_name>_Result` with namespaced tags `<fn_name>_Result_<Variant>`. Unqualified `return Ok { ... };` resolves against the enclosing function's result choice.
- [x] **Pure consume-and-return linearity (no `borrow` / `consume` keywords)**: Passing a linear value to a function always consumes it; state transitions return the resource in `<fn>.Result`.
- [x] **Split stream handles (`Socket<Readable>` + `Socket<Writeable>`)**: `socket_accept` returns independent linear read and write handles, eliminating `ReadClosed`/`WriteClosed` sub-types.
- [x] **3-way ownership pattern with `<?var>` state polymorphism (`<Owned, External>`)**:
  1. `create(...)` → `<Owned>` (managed allocation, must end in `destroy`)
  2. `from_buffer(p, ...)` → `<External>` (uses static/stack/external memory without owning it, must end in `release`)
  3. `adopt(p, ...)` → `<Owned>` (explicitly takes ownership of an external allocation, must end in `destroy`)
  - Functions taking `Arena<?own>` work on both and preserve the caller's exact state with zero monomorphization, keeping headers small and avoiding complex `byref` lowering.
- [x] **Exhaustive choice `switch` + `CE_UNREACHABLE()`**: Compiler verifies all variants are handled and emits `CE_UNREACHABLE()` so `gcc -Werror=return-type` stays happy.
- [x] **Choice-propagation enforcement + `boundary` keyword**: Any function calling a `choice`-returning function must return a `choice` itself unless explicitly marked `boundary` (for entry points like `main`/`WinMain`, C ABI callbacks, or error sinks). Discarding any `choice` return value is also a compile error.
- [x] **Split handles backed by a caller-provided `Arena`**: When one underlying OS resource must be split into independent linear handles (e.g., `Socket<Readable>` + `Socket<Writeable>` that can finish in separate contexts/threads):
  > **Pattern Callout (Arena-Backed Shared Control Block):** Uncommon in general, but when two linear handles share one OS handle and close independently, have the caller pass an explicit `Arena<?own>` (e.g., a pre-allocated static buffer `Arena<External>`, or a freelist `Pool` for long-lived servers) to allocate a tiny shared control block (`{ fd, open_halves }`). Higher RAII statically proves each linear half decrements `open_halves` (`2 → 1 → 0`) **exactly once**, so the final close runs once with zero leaks, zero double-close, zero hidden globals, and zero `malloc`. (See [winsock_demo.ce](file:///e:/projects/c_extended/examples/winsock_demo.ce).)
- [x] **Per-field linear struct tracking (`field_live_mask`)**: Structs holding linear fields are automatically contagiously linear and track liveness per field—supporting direct move-out/put-back (`socket_read(sess.reader); sess.reader = r;`) and full teardown (`close(sess.reader); close(sess.writer);`) with zero new keywords. (See [session_demo.ce](file:///e:/projects/c_extended/examples/session_demo.ce).)
- [x] **Raw arrays of linear types forbidden + concrete linear container pattern**: `T arr[N]` of a linear type is rejected at compile time (closing the unchecked indexing hole). Collections wrap `T *items` inside a `linear struct` (e.g., `ClientVec<Owned, External>` with `push`, O(1) swap-remove `take(idx)`, and draining `release`/`destroy` in [vec_demo.ce](file:///e:/projects/c_extended/examples/vec_demo.ce)).
- [x] **C-like file modules (`import "arena.ce";`) + `linear struct` encapsulation**:
  - Compiling a `.ce` module auto-emits its sibling `.h` header; `import "arena.ce";` parses its public types/signatures with zero prototype duplication and emits `#include "arena.h"`.
  - Primitive `linear struct` fields, construction, `transition()`, and `forget()` are strictly private to the defining `.ce` file; composite `struct` types stay public. (See [examples/mod_demo/](file:///e:/projects/c_extended/examples/mod_demo/main.ce) and `tests/err_mod_*.ce`.)

## 1. Language & Syntax Decisions to Review
- [x] **Linear containers pattern (concrete structs; macros deferred)**: Implementors write concrete `linear struct` containers backed by `T *items` using the `<Owned, External>` pattern (`push`, O(1) swap-remove `take(idx)`, and draining `release`/`destroy` — documented in [README.md](file:///e:/projects/c_extended/README.md) and demonstrated in [vec_demo.ce](file:///e:/projects/c_extended/examples/vec_demo.ce)). Revisit a minimal macro/instantiation feature later only if container repetition becomes a pain point.

## 2. Checker Hardening & Edge Cases
- [x] **Short-circuiting boolean expressions (`&&`, `||`)**: Conditional linear consumption inside the RHS of `&&`/`||` is flagged as an inconsistent state (verified by [err_short_circuit.ce](file:///e:/projects/c_extended/tests/err_short_circuit.ce)).
- [x] **Richer diagnostics**: Errors print the offending source line with a `^~~~` underline gutter.
- [x] **Contagious linearity tests**: Covered by [session_demo.ce](file:///e:/projects/c_extended/examples/session_demo.ce) and `tests/err_field_*.ce`.

## 3. High-Leverage Next Features
- [x] **Real Winsock2 / POSIX socket demo**: Built [winsock_demo.ce](file:///e:/projects/c_extended/examples/winsock_demo.ce) wrapping real `ws2_32` TCP loopback sockets with a user-preallocated 4 KB static `Arena<External>`, split `Readable`/`Writeable` streams, and linear `WsaCtx`.
- [x] **Block-scoped `defer` + static `defer(name)` / `cancel(name)`**: `defer stmt;` runs in LIFO order at block exit, `return`, `break`, and `continue`. Named `defer(rb) tx_rollback(tx);` can be statically cancelled with `cancel(rb);` for zero-overhead transaction semantics (no runtime `bool` flag). (See [defer_demo.ce](file:///e:/projects/c_extended/examples/defer_demo.ce), [err_defer_double_consume.ce](file:///e:/projects/c_extended/tests/err_defer_double_consume.ce), and [err_cancel_leak.ce](file:///e:/projects/c_extended/tests/err_cancel_leak.ce).)
- [x] **Driver mode (`ce build`)**: Automatically discovers transitive `import`ed `.ce` modules, transpiles and checks each unit, invokes `gcc` (or `--cc <compiler>`), forwards linker/compiler flags (e.g., `-lws2_32`), and cleans up `.ce_tmp/` unless `--keep-c` is passed.
- [x] **Slices & string views (`[]T` / `const []T`)**: 16-byte `{ ptr, len }` fat pointers with `span_str("...")`, `span_array(arr)`, `span_from(ptr, len)`, bounds-checked `s[i]` and sub-slicing `s[a..b]`/`s[a..]` (zero-cost under `-DCE_NO_BOUNDS_CHECK`). `[]LinearType` is forbidden. (See [slice_demo.ce](file:///e:/projects/c_extended/examples/slice_demo.ce) and [err_linear_slice.ce](file:///e:/projects/c_extended/tests/err_linear_slice.ce).)

## 4. Compiler Internals & C99 Coverage
- [x] **Arena memory management**: Frontend AST nodes, `TypeRef`s, and interned strings allocate from a chained 64 KB bump arena (`ce_alloc` / `ce_arena_free_all`).
- [x] **Broader C99 parser coverage**: Added `do { ... } while (...)`, multi-variable declarations (`int a = 1, b = 2;`), bitwise/modulo assignment operators (`%=`, `|=`, `&=`, `^=`, `<<=`, `>>=`), and function pointer types (`typedef void (*Cb)(int);`, `void (*cb)(int)`).
- [ ] **Expanded test suite**: Add tests for nested `switch`-inside-`while`, `continue` inside `for` with linear vars, and `goto` jumping backward/forward across scopes.
