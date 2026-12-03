# Sanitizing, Analyzing & Verifying Emitted C99

Because `ce` transpiles directly to clean C99 with `#line` directives—and `ce build` keeps all lowered `.c` and `.h` units in `.ce_tmp/`—you can run existing C static analyzers, sanitizers, fuzzers, and formal verifiers directly against the emitted C without any extra language features or solver inside `ce`.

Diagnostics from these tools map back to your original `.ce` file and line numbers via `#line`.

---

## 1. Getting the Emitted C99

- **Multi-file projects (automatic via `.ce_tmp/`):**
  ```powershell
  .\ce.exe build examples/mod_demo/main.ce -o build/mod_app.exe
  # Lowered C99 + headers are now in .ce_tmp/ (e.g., .ce_tmp/arena.c, .ce_tmp/arena.h, .ce_tmp/main.c)
  ```
- **Single-file transpile:**
  ```powershell
  .\ce.exe examples/slice_demo.ce -o build/slice_demo.c
  # Emits build/slice_demo.c and sibling build/slice_demo.h
  ```

> **Tip:** Keep CE's runtime slice bounds checks enabled when sanitizing or model checking (do **not** pass `-DCE_NO_BOUNDS_CHECK`).

---

## 2. GCC Static Analyzer (`-fanalyzer`)

Zero extra dependencies if you already build with GCC. Catches null dereferences, uninitialized reads, double-frees, and inter-procedural leaks inside raw C code that lives *below* CE's linear wrapper boundary.

**Directly through `ce build`:**
```powershell
.\ce.exe build examples/slice_demo.ce -o build/slice_demo.exe --no-cache -fanalyzer
```

**Or directly on lowered `.ce_tmp/` files (no linking required):**
```powershell
gcc -std=c99 -Wall -Wextra -fanalyzer -fsyntax-only -I.ce_tmp .ce_tmp/arena.c .ce_tmp/file.c
```

---

## 3. AddressSanitizer & UndefinedBehaviorSanitizer (ASan / UBSan)

Catches out-of-bounds raw pointer accesses, use-after-free, stack/heap buffer overflows, signed integer overflow, shift UB, and misaligned accesses at runtime.

> **Platform note:** On Windows, MinGW/WinLibs GCC does not always ship libasan; use **Clang** (`--cc clang`), MSVC, or Linux/WSL GCC/Clang for full ASan + UBSan support.

**Directly through `ce build`:**
```powershell
.\ce.exe build examples/borrow_demo.ce -o build/borrow_san.exe --cc clang --no-cache -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
.\build\borrow_san.exe
```

**Or compile lowered `.ce_tmp/` files manually (multi-module):**
```powershell
clang -std=c99 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer `
  -I.ce_tmp .ce_tmp/arena.c .ce_tmp/main.c -o build/mod_san.exe
.\build\mod_san.exe
```

For multi-threaded code, swap in ThreadSanitizer on Linux/macOS:
```bash
clang -std=c99 -g -O1 -fsanitize=thread -I.ce_tmp .ce_tmp/*.c -lpthread -o build/app_tsan
```

---

## 4. Bounded Model Checking (`cbmc`)

[CBMC](https://www.cprover.org/cbmc/) mathematically checks **all possible inputs** (up to a loop unwind bound) on C99 code—proving absence of buffer overflows, pointer errors, signed integer overflows, division by zero, and `assert(...)` violations. Best used on pure/leaf modules (parsers, framers, serializers, allocators).

**Check a standalone emitted `.c` file:**
```powershell
.\ce.exe examples/slice_demo.ce -o build/slice_demo.c
cbmc build/slice_demo.c `
  --bounds-check --pointer-check --signed-overflow-check --div-by-zero-check `
  --unwind 16 --unwinding-assertions
```

**Check a specific function in a multi-module project from `.ce_tmp/`:**
```powershell
cbmc -I.ce_tmp .ce_tmp/arena.c .ce_tmp/lexer.c `
  --function ce_lex `
  --bounds-check --pointer-check --signed-overflow-check `
  --unwind 32
```

- `--unwinding-assertions` verifies that your `--unwind` limit was actually large enough to cover every loop iteration (if it fails, increase `--unwind` or bound the harness input size).
- To verify a function with arbitrary symbolic inputs, write a small C harness (`cbmc_harness.c`) that `#include`s `.ce_tmp/<mod>.h`, creates nondeterministic inputs (`uint8_t buf[16]; __CPROVER_assume(...)`), and calls your function.

---

## 5. Formal Hoare-Logic Proofs (`frama-c -wp`)

If you ever need full mathematical proofs of functional postconditions on a critical pure C99 leaf module (similar to Truss's contracts), [Frama-C](https://frama-c.com/) with its WP plugin verifies C99 directly using ACSL `/*@ ... */` annotations and Z3/Alt-Ergo:

```bash
frama-c -wp -wp-rte -cpp-extra-args="-I.ce_tmp" .ce_tmp/my_parser.c
```

- `-wp-rte` automatically generates proof obligations for runtime errors (overflows, null pointers, out-of-bounds indexing).

---

## 6. Coverage-Guided Fuzzing (`libFuzzer`)

Great for parsers, binary framers, and network decoders. Write a tiny C harness that includes the emitted `.ce_tmp/<mod>.h`:

```c
/* fuzz_parser.c */
#include <stddef.h>
#include <stdint.h>
#include "my_parser.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ce_slice_const_uint8_t view = { .ptr = data, .len = size };
    parse_frame(view);
    return 0;
}
```

Compile and run against the lowered `.ce_tmp/` module (Linux/macOS or Clang with libFuzzer):
```bash
clang -std=c99 -g -O1 -fsanitize=fuzzer,address,undefined \
  -I.ce_tmp fuzz_parser.c .ce_tmp/my_parser.c -o build/fuzz_parser
./build/fuzz_parser -max_total_time=60
```

---

## Quick Checkpoint Workflow

When reaching a milestone or freezing a module:

1. **CE static checks + strict C99:** `.\ce.exe build <entry.ce> -o <out.exe> --no-cache`
2. **Static analysis on raw C layer:** `gcc -std=c99 -fanalyzer -fsyntax-only -I.ce_tmp .ce_tmp/<mod>.c`
3. **Runtime / formal check on critical modules:** Run your test suite under ASan/UBSan (`--cc clang -fsanitize=address,undefined`), and optionally run `cbmc` or `libFuzzer` on parsers/codecs/allocators.
