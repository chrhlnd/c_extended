param(
    [string]$Version = "0.2.42",
    [string]$OutDir = "build/sdk",
    [string]$ZipPath = "build/ce-sdk-windows-x64.zip"
)

$ErrorActionPreference = "Stop"

if (!(Test-Path "ce.exe")) {
    throw "ce.exe not found. Run 'mingw32-make' first."
}

if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }

New-Item -ItemType Directory -Force "$OutDir/bin" | Out-Null
New-Item -ItemType Directory -Force "$OutDir/examples" | Out-Null
New-Item -ItemType Directory -Force "$OutDir/tests" | Out-Null
New-Item -ItemType Directory -Force "$OutDir/templates" | Out-Null

# 1. Copy and strip self-hosted Stage-2 binary
Copy-Item "ce.exe" "$OutDir/bin/ce.exe" -Force
& strip "$OutDir/bin/ce.exe"
if ($LASTEXITCODE -ne 0) { throw "strip failed" }

# 2. Copy SDK README, SANITIZE guide, LICENSE, examples, tests, and test runner
Copy-Item "sdk/README.md" "$OutDir/README.md" -Force
Copy-Item "sdk/templates/*" "$OutDir/templates/" -Recurse -Force
Copy-Item "SANITIZE.md" "$OutDir/SANITIZE.md" -Force
Copy-Item "LICENSE" "$OutDir/LICENSE" -Force
Copy-Item "examples/*" "$OutDir/examples/" -Recurse -Force
Copy-Item "tests/*" "$OutDir/tests/" -Recurse -Force
Copy-Item "run_tests.ps1" "$OutDir/run_tests.ps1" -Force

# 3. Smoke-test the packaged SDK binary
Write-Host "=== Smoke-testing packaged SDK binary ($OutDir/bin/ce.exe) ===" -ForegroundColor Cyan
& ".\$OutDir\bin\ce.exe" build "$OutDir/examples/slice_demo.ce" -o "build/sdk_smoke.exe"
if ($LASTEXITCODE -ne 0) { throw "SDK smoke build failed" }
& ".\build\sdk_smoke.exe" | Out-Null
if ($LASTEXITCODE -ne 0) { throw "SDK smoke run failed" }
Remove-Item -Force "build/sdk_smoke.exe"

# 4. Package zip archive
Compress-Archive -Path "$OutDir/*" -DestinationPath $ZipPath -Force

$exeSz = [math]::Round((Get-Item "$OutDir/bin/ce.exe").Length / 1024.0, 1)
$zipSz = [math]::Round((Get-Item $ZipPath).Length / 1024.0, 1)
Write-Host "[OK] Built SDK v$Version -> $OutDir/ (ce.exe: ${exeSz} KB) and $ZipPath (${zipSz} KB)" -ForegroundColor Green
