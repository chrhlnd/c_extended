# Agent & Contributor Commands

Short procedures for recurring workflows in `c_extended`.

---

## `feature` / `implement feature`

Standard workflow for adding or changing a language/checker feature:

1. **Track in an issue (optional/when requested):** Open a GitHub issue (`gh issue create`) capturing the syntax, rules, and edge cases before editing code.
2. **Implement in Stage-0 (`src/`) first:**
   - Update `src/ce.h`, `src/lexer.c`, `src/parser.c`, `src/checker.c`, and/or `src/codegen.c`.
   - Build Stage-0 directly to verify clean C11 compilation (`-Wall -Wextra -Werror`):
     ```powershell
     gcc -std=c11 -Wall -Wextra -Werror -O2 -o build/ce_stage0.exe src/lexer.c src/parser.c src/checker.c src/codegen.c src/main.c
     ```
3. **Mirror in Stage-2 (`selfhost/`):**
   - Apply the exact same changes to `selfhost/ast.ce`, `selfhost/lexer.ce`, `selfhost/parser.ce`, `selfhost/checker.ce`, and/or `selfhost/codegen.ce`.
   - *Bootstrap note:* `selfhost/` is compiled by `build/ce_stage0.exe` (Stage-1) and then by `build/ce_stage1.exe` (Stage-2), so Stage-0 must support any new syntax **before** using that syntax inside `selfhost/` itself.
4. **Update syntax highlighting (if adding keywords/built-ins):**
   - Add new keywords/built-ins to `editors/vscode/syntaxes/ce.tmLanguage.json`.
5. **Add tests:**
   - Add positive coverage to an appropriate demo in `examples/`.
   - Add negative static-checker tests (`tests/err_*.ce`) and register them in `run_tests.ps1`.
6. **Verify full 3-stage bootstrap & test parity:** Run the `verify` procedure below (`mingw32-make clean; mingw32-make`, then `run_tests.ps1` on both `.\build\ce_stage0.exe` and `.\ce.exe`).

---

## `verify` / `bootstrap`

Whenever compiler code in `src/` or `selfhost/` changes, mirror the change in **both** compilers and verify fixed-point parity:

```powershell
mingw32-make clean
if ($LASTEXITCODE -eq 0) { mingw32-make }
.\run_tests.ps1 -CeExe .\build\ce_stage0.exe
.\run_tests.ps1 -CeExe .\ce.exe
```

Both Stage-0 (`.\build\ce_stage0.exe`) and Stage-2 (`.\ce.exe`) must pass 100% of positive and negative tests with zero C compiler warnings (`-Wall -Wextra -Werror`).

---

## `sync`

1. Inspect `git status --short` to ensure no temporary/scratch files are tracked.
2. Stage and commit outstanding changes (`git add -A; git commit -m "..."`). Reference `(closes #<N>)` in the commit message for any finished GitHub issue.
3. Push to `main` (`git push`).

---

## `release` / `make release`

Follow these steps in order when cutting a new `vX.Y.Z` release:

1. **Verify build & tests:** Run the `verify` procedure above (clean 3-stage bootstrap + `run_tests.ps1` on both `ce_stage0.exe` and `ce.exe`).
2. **Scan docs for freshness and update if needed:**
   - `README.md` — language rules, syntax examples, keyword list, test count (positive + negative), and project layout.
   - `sdk/README.md` — SDK reference, syntax examples, keyword/built-in summary, and test count.
   - `editors/vscode/syntaxes/ce.tmLanguage.json` — ensure any new keywords or built-ins are highlighted.
3. **Bump version** (check latest tag with `gh release list --limit 5`):
   - `editors/vscode/package.json` (`"version": "X.Y.Z"`)
   - `build_sdk.ps1` (`[string]$Version = "X.Y.Z"`)
4. **Commit & push outstanding changes:**
   - `git add -A; git commit -m "..."` (include `(closes #<N>)` if closing an issue).
   - `git push`
   - If closing a GitHub issue, post a concise summary comment (`gh issue comment <N> --body "..."`).
5. **Build release assets:**
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\build_sdk.ps1
   Push-Location editors/vscode
   powershell -ExecutionPolicy Bypass -File .\build_vsix.ps1
   Pop-Location
   Copy-Item "build/ce-lang-0.1.0.vsix" "build/ce-lang-X.Y.Z.vsix" -Force
   ```
6. **Publish GitHub release:**
   ```powershell
   gh release create vX.Y.Z build/ce-sdk-windows-x64.zip build/ce-lang-X.Y.Z.vsix `
     --title "vX.Y.Z — <short summary>" `
     --notes "<highlights + verified test count>"
   ```
