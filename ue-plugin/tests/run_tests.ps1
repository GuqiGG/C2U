# Builds and runs the plugin's standalone .c2u reader test with MSVC (no Unreal Engine needed).
#
#   powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_tests.ps1 [-Demo path\to\match.dem]
#
# Converts the demo to .c2u and .json with the Rust CLI, decodes the .c2u with the
# C++ reader, and checks both sides agree. Without -Demo, uses out/test_demo.dem.
# Compiler flags mirror Unreal's (C++20, no exceptions, warnings as errors).

param([string]$Demo = "")

$ErrorActionPreference = "Stop"
$Root = Resolve-Path "$PSScriptRoot\..\.."
$Src = "$Root\ue-plugin\C2UImporter\Source\C2URuntime"
$Build = "$Root\target\ue-plugin-tests"
New-Item -ItemType Directory -Force $Build | Out-Null

if (-not $Demo) { $Demo = "$Root\out\test_demo.dem" }
if (-not (Test-Path $Demo)) { throw "demo not found: $Demo (pass -Demo)" }

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "MSVC C++ build tools not found" }
$vcvars = "$vs\VC\Auxiliary\Build\vcvars64.bat"
# vcvars64.bat looks for vswhere on PATH.
$env:PATH += ";" + (Split-Path $vswhere)

Write-Host "== converting demo with the Rust CLI"
$Scene = "$Build\scene.c2u"
$Json = "$Build\scene.json"
cargo run -q --release -p c2u-cli -- convert $Demo -o $Scene
if ($LASTEXITCODE) { throw "c2u convert failed" }
cargo run -q --release -p c2u-cli -- convert $Demo -o $Json
if ($LASTEXITCODE) { throw "c2u convert (json) failed" }

Write-Host "== compiling C++ reader test"
$cl = "cl /nologo /std:c++20 /O2 /W4 /WX /EHs-c- /D_HAS_EXCEPTIONS=0 /permissive- /utf-8 " +
      "/I`"$Src\Public`" /I`"$Src\Private`" " +
      "`"$Root\ue-plugin\tests\scene_reader_test.cpp`" `"$Src\Private\C2USceneData.cpp`" `"$Src\Private\C2USolar.cpp`" " +
      "/Fo`"$Build\\`" /Fe`"$Build\scene_reader_test.exe`""
cmd /c "call `"$vcvars`" >nul && $cl"
if ($LASTEXITCODE) { throw "compile failed" }

Write-Host "== running C++ reader test"
$Actual = & "$Build\scene_reader_test.exe" $Scene
$Code = $LASTEXITCODE
$Actual | ForEach-Object { Write-Host $_ }
if ($Code) { throw "reader test failed" }

Write-Host "== comparing with Rust output"
$Expected = python -I "$PSScriptRoot\expected_summary.py" $Json
if ($LASTEXITCODE) { throw "expected_summary.py failed" }
$ActualSummary = $Actual | Where-Object { $_ -notmatch '^(truncation|corruption|ALL PASSED)' }
$Diff = Compare-Object $Expected $ActualSummary -SyncWindow 0
if ($Diff) {
    $Diff | Format-Table -AutoSize | Out-String | Write-Host
    throw "C++ reader disagrees with the Rust writer"
}
Write-Host "OK: C++ reader matches Rust output ($($Expected.Count) summary lines)"
