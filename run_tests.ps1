param(
    [string]$CeExe = ".\ce.exe"
)
$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path build | Out-Null

$passed = 0
$failed = 0

Write-Host "=== Positive End-to-End Tests (transpile -> gcc -Wall -Wextra -Werror -> run) ===" -ForegroundColor Cyan
$examples = @(
    @{ File = "examples/socket_demo.ce";     Libs = @() },
    @{ File = "examples/arena_demo.ce";      Libs = @() },
    @{ File = "examples/winsock_demo.ce";    Libs = @("-lws2_32") },
    @{ File = "examples/session_demo.ce";    Libs = @() },
    @{ File = "examples/vec_demo.ce";        Libs = @() },
    @{ File = "examples/defer_demo.ce";      Libs = @() },
    @{ File = "examples/slice_demo.ce";       Libs = @() },
    @{ File = "examples/cfg_stress_demo.ce";  Libs = @() },
    @{ File = "examples/choice_bind_demo.ce"; Libs = @() },
    @{ File = "examples/borrow_demo.ce";      Libs = @() },
    @{ File = "examples/compact_demo.ce";     Libs = @() },
    @{ File = "examples/c99_passthrough_demo.ce"; Libs = @() },
    @{ File = "examples/list_demo.ce"; Libs = @() },
    @{ File = "examples/list_linear_demo.ce"; Libs = @() },
    @{ File = "examples/return_with_demo.ce"; Libs = @() },
    @{ File = "tests/state_switch_demo.ce"; Libs = @() },
    @{ File = "tests/choice_bind_fallthrough_demo.ce"; Libs = @() }
)
foreach ($ex in $examples) {
    $path = $ex.File
    $libs = $ex.Libs
    $name = [System.IO.Path]::GetFileNameWithoutExtension($path)
    $outC = "build/$name.c"
    $outExe = "build/$name.exe"

    & $CeExe $path -o $outC
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[FAIL] $path (ce failed)" -ForegroundColor Red
        $failed++
        continue
    }

    gcc -std=c99 -Wall -Wextra -Werror $outC -o $outExe @libs
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[FAIL] $path (gcc failed)" -ForegroundColor Red
        $failed++
        continue
    }

    & ".\$outExe"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[FAIL] $path (runtime exit $LASTEXITCODE)" -ForegroundColor Red
        $failed++
        continue
    }

    Write-Host "[PASS] $path" -ForegroundColor Green
    $passed++
}

# Multi-file module test via 'ce build' (examples/mod_demo: arena.ce + main.ce)
& $CeExe build examples/mod_demo/main.ce -o build/mod_demo_app.exe
if ($LASTEXITCODE -eq 0) {
    & ".\build\mod_demo_app.exe"
    if ($LASTEXITCODE -eq 0) {
        Write-Host "[PASS] examples/mod_demo (ce build)" -ForegroundColor Green
        $passed++
    } else {
        Write-Host "[FAIL] examples/mod_demo (runtime exit $LASTEXITCODE)" -ForegroundColor Red
        $failed++
    }
} else {
    Write-Host "[FAIL] examples/mod_demo (ce build failed)" -ForegroundColor Red
    $failed++
}

# Relative subdirectory import test via 'ce build' (Issue #2: app/subdir_main.ce -> ../arena.ce)
& $CeExe build examples/mod_demo/app/subdir_main.ce -o build/subdir_demo_app.exe
if ($LASTEXITCODE -eq 0) {
    & ".\build\subdir_demo_app.exe"
    if ($LASTEXITCODE -eq 0) {
        Write-Host "[PASS] examples/mod_demo/app/subdir_main.ce (relative ../ import)" -ForegroundColor Green
        $passed++
    } else {
        Write-Host "[FAIL] examples/mod_demo/app/subdir_main.ce (runtime exit $LASTEXITCODE)" -ForegroundColor Red
        $failed++
    }
} else {
    Write-Host "[FAIL] examples/mod_demo/app/subdir_main.ce (ce build failed)" -ForegroundColor Red
    $failed++
}

# Incremental build cache & write-if-changed test
$cacheDir = "build/cache_test"
New-Item -ItemType Directory -Force -Path $cacheDir | Out-Null
$libCe = "$cacheDir/cache_lib.ce"
$appCe = "$cacheDir/cache_app.ce"
$appExe = "$cacheDir/cache_app.exe"
@"
#include <stdio.h>
enum { CACHE_TAG = 10 };
int cache_val(void) { return 1; }
"@ | Set-Content -Path $libCe -Encoding ASCII
@"
#include <stdio.h>
import "cache_lib.ce";
extern int printf(const char *fmt, ...);
int main(void) {
    printf("%d:%d\n", CACHE_TAG, cache_val());
    return 0;
}
"@ | Set-Content -Path $appCe -Encoding ASCII

$cacheOk = $true
& $CeExe build $appCe -o $appExe --no-cache
if ($LASTEXITCODE -ne 0) { $cacheOk = $false }
$out1 = if ($cacheOk) { (& ".\$appExe" | Out-String).Trim() } else { "" }
if ($out1 -ne "10:1") { $cacheOk = $false }

if ($cacheOk) {
    # 1. Warm rebuild: mtimes of .c, .h, .o, and .exe must be unchanged
    Start-Sleep -Milliseconds 50
    $tLibC1 = (Get-Item ".ce_tmp/cache_lib.c").LastWriteTimeUtc
    $tLibH1 = (Get-Item ".ce_tmp/cache_lib.h").LastWriteTimeUtc
    $tAppO1 = (Get-Item ".ce_tmp/cache_app.o").LastWriteTimeUtc
    $tExe1  = (Get-Item $appExe).LastWriteTimeUtc
    & $CeExe build $appCe -o $appExe
    if ($LASTEXITCODE -ne 0 -or
        (Get-Item ".ce_tmp/cache_lib.c").LastWriteTimeUtc -ne $tLibC1 -or
        (Get-Item ".ce_tmp/cache_lib.h").LastWriteTimeUtc -ne $tLibH1 -or
        (Get-Item ".ce_tmp/cache_app.o").LastWriteTimeUtc -ne $tAppO1 -or
        (Get-Item $appExe).LastWriteTimeUtc -ne $tExe1) {
        $cacheOk = $false
    }
}

if ($cacheOk) {
    # 2. Body-only edit in cache_lib.ce: cache_lib.h and cache_app.o stay untouched, exe updates
    Start-Sleep -Milliseconds 50
    @"
#include <stdio.h>
enum { CACHE_TAG = 10 };
int cache_val(void) { return 2; }
"@ | Set-Content -Path $libCe -Encoding ASCII
    & $CeExe build $appCe -o $appExe
    $out2 = (& ".\$appExe" | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $out2 -ne "10:2" -or
        (Get-Item ".ce_tmp/cache_lib.h").LastWriteTimeUtc -ne $tLibH1 -or
        (Get-Item ".ce_tmp/cache_app.o").LastWriteTimeUtc -ne $tAppO1) {
        $cacheOk = $false
    }
}

if ($cacheOk) {
    # 3. Public header edit (enum CACHE_TAG): cache_lib.h and cache_app.o must update
    Start-Sleep -Milliseconds 50
    @"
#include <stdio.h>
enum { CACHE_TAG = 20 };
int cache_val(void) { return 2; }
"@ | Set-Content -Path $libCe -Encoding ASCII
    & $CeExe build $appCe -o $appExe
    $out3 = (& ".\$appExe" | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $out3 -ne "20:2" -or
        (Get-Item ".ce_tmp/cache_lib.h").LastWriteTimeUtc -eq $tLibH1 -or
        (Get-Item ".ce_tmp/cache_app.o").LastWriteTimeUtc -eq $tAppO1) {
        $cacheOk = $false
    }
}

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $cacheDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/cache_lib.*", ".ce_tmp/cache_app.*"
if ($cacheOk) {
    Write-Host "[PASS] incremental build cache (warm hit, header write-if-changed, transitive invalidation)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] incremental build cache" -ForegroundColor Red
    $failed++
}

# Import cycle test: `import` is a visibility directive, so a cycle is legal -
# the parser stops re-entering the ancestor chain and the build/run must succeed
$cycleDir = "build/cycle_test"
New-Item -ItemType Directory -Force -Path $cycleDir | Out-Null
$cyA = "$cycleDir/cy_a.ce"
$cyB = "$cycleDir/cy_b.ce"
$cyMain = "$cycleDir/cy_main.ce"
$cyExe = "$cycleDir/cy_main.exe"
@"
import "cy_b.ce";

int cy_a(void) {
    return cy_b() + 1;
}
"@ | Set-Content -Path $cyA -Encoding ASCII
@"
import "cy_a.ce";

int cy_b(void) {
    return 41;
}
"@ | Set-Content -Path $cyB -Encoding ASCII
@"
#include <stdio.h>

import "cy_a.ce";

extern int printf(const char *fmt, ...);

int main(void) {
    printf("%d\n", cy_a());
    return 0;
}
"@ | Set-Content -Path $cyMain -Encoding ASCII

$cycleOk = $true
& $CeExe build $cyMain -o $cyExe --no-cache
if ($LASTEXITCODE -ne 0) { $cycleOk = $false }
$outCyc = if ($cycleOk) { (& ".\$cyExe" | Out-String).Trim() } else { "" }
if ($outCyc -ne "42") { $cycleOk = $false }

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $cycleDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/cy_a.*", ".ce_tmp/cy_b.*", ".ce_tmp/cy_main.*"
if ($cycleOk) {
    Write-Host "[PASS] import cycle (a -> b -> a builds and runs; visibility directive, no error)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] import cycle" -ForegroundColor Red
    $failed++
}

# Import cycle through the ROOT file (issue #22): a module importing back into
# the compile root must be recognized as a cycle. If the root is not on the
# ancestor chain, the back-import re-parses the root and pulls its own decls
# back with is_imported = true, breaking encapsulation checks on the root's
# own linear structs ("cannot construct/access ... outside its defining
# module" reported inside the defining module itself).
$rootCycleDir = "build/root_cycle_test"
New-Item -ItemType Directory -Force -Path $rootCycleDir | Out-Null
$rcA = "$rootCycleDir/rc_a.ce"
$rcB = "$rootCycleDir/rc_b.ce"
$rcExe = "$rootCycleDir/rc_a.exe"
@"
#include <stdio.h>

import "rc_b.ce";

extern int printf(const char *fmt, ...);

int rc_shared = 0;

linear struct RcBox {
    int *payload;
};

linear RcBox rc_box_make(void) {
    return RcBox { .payload = &rc_shared };
}

int main(void) {
    rc_shared = 41;
    linear RcBox box = rc_box_make();
    printf("%d\n", *(box.payload) + rc_helper());
    forget(box);
    return 0;
}
"@ | Set-Content -Path $rcA -Encoding ASCII
@"
import "rc_a.ce";

int rc_helper(void) {
    return 1;
}
"@ | Set-Content -Path $rcB -Encoding ASCII

$rootCycleOk = $true
& $CeExe build $rcA -o $rcExe --no-cache 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { $rootCycleOk = $false }
$outRoot = if ($rootCycleOk) { (& ".\$rcExe" | Out-String).Trim() } else { "" }
if ($outRoot -ne "42") { $rootCycleOk = $false }

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $rootCycleDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/rc_a.*", ".ce_tmp/rc_b.*"
if ($rootCycleOk) {
    Write-Host "[PASS] import cycle through root (root <-> module builds and runs; root's linear struct stays encapsulated)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] import cycle through root" -ForegroundColor Red
    $failed++
}

# Same-module typedef struct used as [..]T / []T element type (issue #29)
$listOrderDir = "build/list_order_test"
New-Item -ItemType Directory -Force -Path $listOrderDir | Out-Null
$loCe = "$listOrderDir/meshes.ce"
$loExe = "$listOrderDir/meshes.exe"
@"
#include <stdio.h>
#include <stdlib.h>

extern int printf(const char *fmt, ...);
extern void *realloc(void *ptr, size_t size);
extern void free(void *ptr);

typedef struct Vertex3D {
    float px;
    float py;
    float pz;
} Vertex3D;

struct MeshBuilder {
    [..]Vertex3D verts;
};

static void *lo_grow(void *ctx, void *ptr, size_t old_bytes, size_t new_bytes) {
    (void)ctx;
    (void)old_bytes;
    return realloc(ptr, new_bytes);
}

static void lo_free(void *ctx, void *ptr, size_t bytes) {
    (void)ctx;
    (void)bytes;
    free(ptr);
}

static void lo_drop(linear Allocator a) {
    forget(a);
}

int main(void) {
    linear Allocator a = Allocator { .ce_i_ctx = NULL, .ce_i_grow = lo_grow, .ce_i_free = lo_free };
    MeshBuilder mb = { 0 };
    Vertex3D v = Vertex3D { .px = 1.0f, .py = 2.0f, .pz = 3.0f };
    if (!list_push(a, &mb.verts, v)) {
        list_release(a, mb.verts);
        lo_drop(a);
        return 1;
    }
    []Vertex3D view = mb.verts[0..mb.verts.len];
    printf("%.0f,%.0f,%.0f\n", view[0].px, view[0].py, view[0].pz);
    list_release(a, mb.verts);
    lo_drop(a);
    return 0;
}
"@ | Set-Content -Path $loCe -Encoding ASCII

$loOk = $true
& $CeExe build $loCe -o $loExe --no-cache
if ($LASTEXITCODE -ne 0) { $loOk = $false }
$loOut = if ($loOk) { (& ".\$loExe" | Out-String).Trim() } else { "" }
if ($loOut -ne "1,2,3") { $loOk = $false }

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $listOrderDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/meshes.*"
if ($loOk) {
    Write-Host "[PASS] same-module struct as [..]T/[]T element type (issue #29)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] same-module struct as [..]T/[]T element type (issue #29)" -ForegroundColor Red
    $failed++
}

# Multiple '_' wildcard bindings in a single choice case / choice_bind (issue #38)
$wildDir = "build/wildcard_test"
New-Item -ItemType Directory -Force -Path $wildDir | Out-Null
$wildCe = "$wildDir/wild.ce"
$wildExe = "$wildDir/wild.exe"
@"
#include <stdio.h>
extern int printf(const char *fmt, ...);

choice WildRes {
    Pair { int a; int b; };
    None {};
};

WildRes wild_make(int flag) {
    if (flag) return Pair { .a = 1, .b = 2 };
    return None {};
}

int main(void) {
    int ok = 0;
    switch (wild_make(1)) {
        case Pair(_, _): ok += 1; break;
        case None:       return 1;
    }
    Pair(_, _) = wild_make(1) else {
        case None: return 2;
    };
    ok += 1;
    None() = wild_make(0) else {
        case Pair(_, _): return 3;
    };
    ok += 1;
    printf("%d\n", ok);
    return (ok == 3) ? 0 : 1;
}
"@ | Set-Content -Path $wildCe -Encoding ASCII

$wildOk = $true
& $CeExe build $wildCe -o $wildExe --no-cache
if ($LASTEXITCODE -ne 0) { $wildOk = $false }
$wildOut = if ($wildOk) { (& ".\$wildExe" | Out-String).Trim() } else { "" }
if ($wildOut -ne "3") { $wildOk = $false }

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $wildDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/wild.*"
if ($wildOk) {
    Write-Host "[PASS] multiple '_' wildcard bindings in choice case / bind (issue #38)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] multiple '_' wildcard bindings in choice case / bind (issue #38)" -ForegroundColor Red
    $failed++
}

# Non-linear struct <State> typestate & union substate test (issue #39)
$nlStateDir = "build/nl_state_test"
New-Item -ItemType Directory -Force -Path $nlStateDir | Out-Null
$nlStateCe = "$nlStateDir/nl_state.ce"
$nlStateExe = "$nlStateDir/nl_state.exe"
@"
#include <stdio.h>
extern int printf(const char *fmt, ...);

struct Job<Idle, Running, Done> {
    int id;
};

int job_id(Job<?S> j) { return j.id; }
Job<Running> job_start(Job<Idle> j) { return Job<Running> { .id = j.id + 1 }; }
Job<Done> job_finish(Job<Running> j) { return Job<Done> { .id = j.id + 10 }; }

int main(void) {
    Job<Idle> a = Job { .id = 1 };
    Job<Running> b = job_start(a);
    Job<Done> c = job_finish(b);
    Job<Idle | Running> u = a;
    if (c.id > 0) { u = b; }
    printf("%d,%d,%d\n", job_id(a), job_id(c), job_id(u));
    return 0;
}
"@ | Set-Content -Path $nlStateCe -Encoding ASCII

$nlStateOk = $true
& $CeExe build $nlStateCe -o $nlStateExe --no-cache
if ($LASTEXITCODE -ne 0) { $nlStateOk = $false }
$nlStateOut = if ($nlStateOk) { (& ".\$nlStateExe" | Out-String).Trim() } else { "" }
if ($nlStateOut -ne "1,12,2") { $nlStateOk = $false }

Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $nlStateDir
Remove-Item -Force -ErrorAction SilentlyContinue ".ce_tmp/nl_state.*"
if ($nlStateOk) {
    Write-Host "[PASS] non-linear struct <State> typestate & union substate (issue #39)" -ForegroundColor Green
    $passed++
} else {
    Write-Host "[FAIL] non-linear struct <State> typestate & union substate (issue #39)" -ForegroundColor Red
    $failed++
}

Write-Host "`n=== Negative Static Checker Tests (must reject with expected diagnostic) ===" -ForegroundColor Cyan
$negTests = @(
    @{ File = "tests/err_leak_return.ce";          Expect = "leaked at return" },
    @{ File = "tests/err_leak_branch.ce";          Expect = "inconsistent linear state" },
    @{ File = "tests/err_double_consume.ce";       Expect = "double consume" },
    @{ File = "tests/err_use_after_consume.ce";    Expect = "use of consumed linear variable" },
    @{ File = "tests/err_wrong_state.ce";          Expect = "wrong typestate" },
    @{ File = "tests/err_overwrite_live.ce";       Expect = "cannot overwrite live linear variable" },
    @{ File = "tests/err_non_exhaustive.ce";       Expect = "non-exhaustive switch" },
    @{ File = "tests/err_discard_linear_ret.ce";   Expect = "discarded without being consumed" },
    @{ File = "tests/err_loop_consume_mismatch.ce";Expect = "inconsistent linear state" },
    @{ File = "tests/err_goto_leak.ce";            Expect = "inconsistent linear state" },
    @{ File = "tests/err_unknown_fn.ce";           Expect = "undeclared function" },
    @{ File = "tests/err_free_external_arena.ce";  Expect = "wrong typestate" },
    @{ File = "tests/err_missing_boundary.ce";     Expect = "must return a choice or be marked 'boundary'" },
    @{ File = "tests/err_field_leak.ce";           Expect = "linear field 'p.b' leaked" },
    @{ File = "tests/err_field_double_consume.ce"; Expect = "double consume of linear field 'p.a'" },
    @{ File = "tests/err_field_partial_move.ce";   Expect = "cannot consume partially-moved struct 'p'" },
    @{ File = "tests/err_field_overwrite.ce";      Expect = "cannot overwrite live linear field 'p.a'" },
    @{ File = "tests/err_linear_array.ce";         Expect = "raw array of linear type 'Handle' is not allowed" },
    @{ File = "tests/err_mod_private_field.ce";    Expect = "cannot access private field 'offset' of linear struct 'Arena'" },
    @{ File = "tests/err_mod_forge_struct.ce";     Expect = "cannot construct linear struct 'Arena' outside its defining module" },
    @{ File = "tests/err_mod_forget.ce";           Expect = "cannot call forget() on linear struct 'Arena' outside its defining module" },
    @{ File = "tests/err_mod_transition.ce";       Expect = "cannot call transition() on linear struct 'Arena' outside its defining module" },
    @{ File = "tests/err_short_circuit.ce";        Expect = "short-circuit '&&'" },
    @{ File = "tests/err_defer_double_consume.ce"; Expect = "double consume of linear variable 'h'" },
    @{ File = "tests/err_cancel_leak.ce";               Expect = "linear variable 'tx' leaked at return" },
    @{ File = "tests/err_linear_slice.ce";              Expect = "slice of linear type 'Handle' is not allowed" },
    @{ File = "tests/err_for_continue_leak.ce";         Expect = "linear variable 'h' leaked at continue" },
    @{ File = "tests/err_dowhile_consume_mismatch.ce";     Expect = "inconsistent linear state for 'h' at do-while back-edge" },
    @{ File = "tests/err_nested_switch_while_leak.ce";     Expect = "linear variable 'tok' leaked at return" },
    @{ File = "tests/err_choice_bind_non_exhaustive.ce";   Expect = "non-exhaustive choice destructuring on 'acquire_Result': missing case 'acquire_Result::Minimized'" },
    @{ File = "tests/err_choice_bind_no_diverge.ce";       Expect = "else arm 'acquire_Result::Error' in choice destructuring must diverge" },
    @{ File = "tests/err_choice_bind_omit_else_multi.ce";  Expect = "non-exhaustive choice destructuring on 'acquire_Result': missing case 'acquire_Result::Error'" },
    @{ File = "tests/err_choice_bind_overwrite_live.ce";   Expect = "cannot overwrite live linear variable 'r' without consuming it first" },
    @{ File = "tests/err_defer_wrong_order.ce";            Expect = "double consume of linear variable 'dev'" },
    @{ File = "tests/err_defer_return_consumed.ce";        Expect = "double consume of linear variable 'd'" },
    @{ File = "tests/err_borrow_assign.ce";                Expect = "cannot assign borrowed variable 'p'" },
    @{ File = "tests/err_borrow_copy_init.ce";             Expect = "cannot copy borrowed variable 'p' into 'copy'" },
    @{ File = "tests/err_borrow_addr_of.ce";               Expect = "cannot take address of borrowed variable 'p'" },
    @{ File = "tests/err_borrow_return.ce";                Expect = "cannot return borrowed variable 'p'" },
    @{ File = "tests/err_borrow_cast_escape.ce";           Expect = "cannot assign borrowed variable 'p'" },
    @{ File = "tests/err_borrow_use_after_consume.ce";     Expect = "use of borrowed variable 'p' after owner 'b' was consumed" },
    @{ File = "tests/err_borrow_param_consume.ce";         Expect = "cannot consume borrowed parameter 'b'" },
    @{ File = "tests/err_borrow_same_call_alias.ce";       Expect = "cannot pass borrowed 'p' and consume its owner 'b' in the same call to 'close_and_use'" },
    @{ File = "tests/err_borrow_same_call_param.ce";       Expect = "cannot pass borrowed 'b' and consume its owner 'b' in the same call to 'borrow_and_consume'" },
    @{ File = "tests/err_compact_pragma_pack.ce";          Expect = "compact struct 'BadPacked' cannot be declared under active '#pragma pack'" },
    @{ File = "tests/err_compact_plain_addr.ce";           Expect = "cannot take plain address '&' of compact type 'Item' (use '&compact expr')" },
    @{ File = "tests/err_borrow_member_escape.ce";         Expect = "borrowed value from 'b' must be bound with 'borrow(b)'" },
    @{ File = "tests/err_borrow_ret_unannotated.ce";       Expect = "cannot return borrowed variable 'b'" },
    @{ File = "tests/err_borrow_call_missing_local.ce";    Expect = "borrowed value from 'owner' must be bound with 'borrow(owner)'" },
    @{ File = "tests/err_borrow_call_wrong_owner.ce";      Expect = "borrow(owner1) on 'p' does not match borrowed owner 'owner2'" },
    @{ File = "tests/err_clone_borrowed.ce";               Expect = "cannot clone() from borrowed 'b'" },
    @{ File = "tests/err_clone_non_linear.ce";             Expect = "cloned value can only initialize a field of a linear struct or choice" },
    @{ File = "tests/err_borrow_after_owner_rebind.ce";    Expect = "use of borrowed variable 'p' after owner 'b' was rebound" },
    @{ File = "tests/err_borrow_branch_mismatch.ce";       Expect = "inconsistent borrow owner for 'p' at if/else merge" },
    @{ File = "tests/err_borrow_rebind_missing.ce";        Expect = "borrowed value from 'b' must be bound with 'borrow(b)'" },
    @{ File = "tests/err_borrow_loop_rebind.ce";           Expect = "use of borrowed variable 'p' after owner 'b' was rebound" },
    @{ File = "tests/err_clone_no_forget.ce";              Expect = "clone() requires sacrificing 'a' with forget()" },
    @{ File = "tests/err_clone_loop_no_forget.ce";         Expect = "linear variable 'a' cloned inside loop without forget()" },
    @{ File = "tests/err_field_use_after_move.ce";         Expect = "use of consumed linear field 'p.a'" },
    @{ File = "tests/err_field_borrow_after_move.ce";      Expect = "cannot borrow consumed linear field 'p.a'" },
    @{ File = "tests/err_slice_alias_same.ce";             Expect = "potential mutable slice aliasing on 'arr' between arguments 1 and 2 in call to 'touch'" },
    @{ File = "tests/err_slice_alias_overlap.ce";          Expect = "potential mutable slice aliasing on 'arr' between arguments 1 and 2 in call to 'mark_halves'" },
    @{ File = "tests/err_slice_alias_mut_const.ce";        Expect = "potential mutable slice aliasing on 'raw' between arguments 1 and 2 in call to 'copy_span'" },
    @{ File = "tests/err_slice_alias_mutated_idx.ce";      Expect = "potential mutable slice aliasing on 'arr' between arguments 1 and 2 in call to 'mark_halves'" },
    @{ File = "tests/err_var_missing_linear.ce";           Expect = "linear variable 'b' of type 'Buf' must be declared with 'linear'" },
    @{ File = "tests/err_var_spurious_linear.ce";          Expect = "variable 'x' is marked 'linear' but type 'int' is not linear" },
    @{ File = "tests/err_field_missing_linear.ce";         Expect = "linear field 'Holder.b' of type 'Buf' must be declared with 'linear'" },
    @{ File = "tests/err_dep_linear_owner_dies_first.ce";  Expect = "cannot consume 'a' while dependent linear variable 'blk' is still live" },
    @{ File = "tests/err_dep_linear_missing_borrow.ce";    Expect = "borrowed choice from 'a' must be bound with 'borrow(a)'" },
    @{ File = "tests/err_dep_linear_wrong_owner.ce";       Expect = "argument 2 in call to 'free_blk' must be borrowed from 'a2'" },
    @{ File = "tests/err_dep_linear_transform_escape.ce";  Expect = "borrowed value from 'a' must be bound with 'borrow(a)'" },
    @{ File = "tests/err_dep_linear_field_wrong_owner.ce"; Expect = "argument 2 in call to 'free_blk' must be borrowed from 'a2'" },
    @{ File = "tests/err_dep_linear_field_assign_mix.ce";   Expect = "cannot consume 'a2' while dependent linear variable 'pair' is still live" },
    @{ File = "tests/err_dep_linear_multi_owner_dies.ce";   Expect = "cannot consume 'a2' while dependent linear variable 'pair' is still live" },
    @{ File = "tests/err_dep_linear_per_field_wrong_owner.ce"; Expect = "argument 2 in call to 'free_blk' must be borrowed from 'a2'" },
    @{ File = "tests/err_dep_linear_field_assign_owner_dies.ce"; Expect = "cannot consume 'a' while dependent linear variable 'b' is still live" },
    @{ File = "tests/err_borrow_choice_field_escape.ce";   Expect = "cannot store borrowed variable 'a' in choice literal" },
    @{ File = "tests/err_borrow_choice_borrow_field_escape.ce"; Expect = "cannot return borrowed variable 'view'" },
    @{ File = "tests/err_param_missing_linear.ce";         Expect = "consuming linear parameter 'b' of type 'Buf' in 'buf_drop' must be declared with 'linear'" },
    @{ File = "tests/err_param_spurious_linear.ce";        Expect = "parameter 'x' in 'bad_fn' is marked 'linear' but type 'int' is not linear" },
    @{ File = "tests/err_param_borrow_linear.ce";          Expect = "borrow parameter 'b' in 'bad_borrow' does not need 'linear'" },
    @{ File = "tests/err_ret_missing_linear.ce";           Expect = "linear return type 'Buf' of function 'buf_new' must be declared with 'linear'" },
    @{ File = "tests/err_ret_spurious_linear.ce";          Expect = "function 'bad_ret' is marked 'linear' but return type 'int' is not linear" },
    @{ File = "tests/err_parse_stall_struct_field.ce";     Expect = "type name (got 'borrow')" },
    @{ File = "tests/err_parse_stall_choice_local.ce";     Expect = "type name (got 'choice')" },
    @{ File = "tests/err_list_wrong_alloc.ce";             Expect = "argument 2 in call to 'list_push' must be borrowed from 'a2'" },
    @{ File = "tests/err_list_alloc_dies_first.ce";        Expect = "cannot consume 'a1' while dependent linear variable 'xs' is still live" },
    @{ File = "tests/err_list_linear_elem.ce";             Expect = "must be declared with 'linear [..]Handle'" },
    @{ File = "tests/err_list_linear_copy.ce";             Expect = "cannot copy list of linear type 'Handle'" },
    @{ File = "tests/err_list_linear_slice.ce";            Expect = "cannot slice list of linear type 'Handle'" },
    @{ File = "tests/err_list_linear_mixed_owner.ce";      Expect = "whose elements are owned by 'a2'" },
    @{ File = "tests/err_list_linear_elem_owner_dies.ce";  Expect = "cannot consume 'a2' while dependent linear variable 'xs1' is still live" },
    @{ File = "tests/err_list_ptr_push_linear.ce";         Expect = "cannot use '&list' in-place push on a linear '[..]T' list" },
    @{ File = "tests/err_state_switch_non_exhaustive.ce";  Expect = "non-exhaustive switch on 'Pipe': missing state(s) <Closed>" },
    @{ File = "tests/err_choice_ref_linear.ce";            Expect = "cannot bind linear or borrowed field 'Ok.h' with '&'" },
    @{ File = "tests/err_redundant_boundary.ce";           Expect = "redundant 'boundary' on function 'bad_boundary'" },
    @{ File = "tests/err_non_linear_wrong_state.ce";       Expect = "wrong typestate for 'j' in call to 'need_run': expected Job<Running>, got Job<Idle>" },
    @{ File = "tests/err_unused_extern.ce";                Expect = "unused extern function 'never_called'" },
    @{ File = "tests/err_redundant_boundary_choice_ret.ce"; Expect = "redundant 'boundary' on function 'bad_wrapper' (already returns a choice)" }
)

$ErrorActionPreference = "Continue"
$ceExeFull = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($CeExe)
foreach ($t in $negTests) {
    # Run with a hard timeout: a parser/checker regression that hangs
    # (issue #23) must fail the suite, not wedge it.
    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo.FileName = $ceExeFull
    $proc.StartInfo.Arguments = '"{0}" --check-only' -f $t.File
    $proc.StartInfo.UseShellExecute = $false
    $proc.StartInfo.RedirectStandardOutput = $true
    $proc.StartInfo.RedirectStandardError = $true
    $proc.StartInfo.WorkingDirectory = (Get-Location).Path
    [void]$proc.Start()
    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()
    if (-not $proc.WaitForExit(60000)) {
        $proc.Kill()
        Write-Host "[FAIL] $($t.File) (timed out after 60s - error recovery did not terminate)" -ForegroundColor Red
        $failed++
        continue
    }
    $output = $stdoutTask.Result + $stderrTask.Result
    $code = $proc.ExitCode
    if ($code -ne 0 -and $output -match [regex]::Escape($t.Expect)) {
        Write-Host "[PASS] $($t.File) -> $($output.Trim().Split("`n")[0])" -ForegroundColor Green
        $passed++
    } else {
        Write-Host "[FAIL] $($t.File) (exit=$code, expected '$($t.Expect)')" -ForegroundColor Red
        Write-Host $output
        $failed++
    }
}

Write-Host "`n=== Summary: $passed passed, $failed failed ===" -ForegroundColor Cyan
if ($failed -gt 0) { exit 1 }
