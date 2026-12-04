# Builds the renderer project and runs the plugin's Unreal automation tests headless.
#
#   powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_ue_tests.ps1 [-Engine D:\UE_5.8]
#
# Run run_tests.ps1 first: the tests read the scene it converts (target/ue-plugin-tests/scene.c2u).

# -NoRender skips the GPU snapshot test (C2U.Render.*), e.g. on machines without a GPU.
# -Only runs just the listed test groups, e.g. -Only C2U.Render.PlayerSnapshots,C2U.Runtime
param([string]$Engine = "D:\UE_5.8", [switch]$NoRender, [string[]]$Only = @())

$ErrorActionPreference = "Stop"
$Root = Resolve-Path "$PSScriptRoot\..\.."
$Project = "$Root\renderer\C2URenderer.uproject"
$Report = "$Root\target\ue-automation"
. "$Root/scripts/ue_session_guard.ps1"

Write-Host "== exporting de_mirage from the local CS2 install"
cargo run -q --release -p c2u-cli -- map de_mirage --cache "$Root\target\ue-plugin-tests\maps"
if ($LASTEXITCODE) { throw "map export failed" }
if (-not $NoRender) {
    cargo run -q --release -p c2u-cli -- map de_mirage --normal-strength 0 --cache "$Root\target\ue-plugin-tests\maps-flat"
    if ($LASTEXITCODE) { throw "baseline map export failed" }
}

if (-not $NoRender) {
    $Scene = "$Root/target/ue-plugin-tests/scene.c2u"
    Write-Host "== exporting original player agents and weapons"
    cargo run -q --release -p c2u-cli -- agents $Scene
    if ($LASTEXITCODE) { throw "agent export failed" }
    cargo run -q --release -p c2u-cli -- weapons $Scene
    if ($LASTEXITCODE) { throw "weapon export failed" }
    cargo run -q --release -p c2u-cli -- locomotion
    if ($LASTEXITCODE) { throw "locomotion export failed" }
}

Write-Host "== building C2URendererEditor"
& "$Engine\Engine\Build\BatchFiles\Build.bat" C2URendererEditor Win64 Development "-Project=$Project" -WaitMutex -NoHotReload
if ($LASTEXITCODE) { throw "build failed" }

# Run the GPU tests in separate processes so large transient maps cannot accumulate
# in the renderer's resource pools between tests.
if (Test-Path $Report) { Remove-Item -Recurse -Force $Report }
$Groups = if ($NoRender) { 'C2U' } else {
    'C2U.Render.MapSnapshots', 'C2U.Render.NormalSnapshots', 'C2U.Render.ParallaxSnapshots', 'C2U.Render.PlayerSnapshots', 'C2U.Render.SkySnapshots', 'C2U.Runtime'
}
# -File passes "A,B" as one string, so split the list here as well.
if ($Only.Count -gt 0) { $Groups = @($Only -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ }) }
$RenderArg = if ($NoRender) { '-nullrhi' } else { '-RenderOffScreen' }
$Summary = [ordered]@{succeeded=0; succeededWithWarnings=0; failed=0; notRun=0; inProcess=0; totalDuration=0.0; tests=@()}
foreach ($Group in $Groups) {
    Write-Host "== running automation tests ($Group)"
    $GroupReport = Join-Path $Report $Group
    $EditorArgs = @(
        $Project, "-ExecCmds=Automation RunTests $Group", "-TestExit=Automation Test Queue Empty",
        "-ReportExportPath=$GroupReport", $RenderArg, '-unattended', '-nosplash', '-nosound', '-nopause', '-stdout', '-FullStdOutLogOutput'
    )
    & "$Engine/Engine/Binaries/Win64/UnrealEditor-Cmd.exe" @EditorArgs |
        Where-Object { $_ -match 'C2U|Test Completed|LogAutomation|Fatal error|Out of video memory' } | ForEach-Object { Write-Host $_ }

    $Index = Join-Path $GroupReport 'index.json'
    if (-not (Test-Path $Index)) { throw "no automation report at $Index (editor exit code $LASTEXITCODE)" }
    $Results = Get-Content $Index -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($Results.tests.Count -eq 0) { throw "no tests ran for $Group" }
    foreach ($Key in @('succeeded', 'succeededWithWarnings', 'failed', 'notRun', 'inProcess', 'totalDuration')) {
        $Summary[$Key] += $Results.$Key
    }
    $Summary.tests += @($Results.tests)
}
$Summary | ConvertTo-Json -Depth 20 | Set-Content -Path (Join-Path $Report 'index.json') -Encoding UTF8
foreach ($T in $Summary.tests) {
    Write-Host ("{0,-40} {1}" -f $T.fullTestPath, $T.state)
    foreach ($E in $T.entries) {
        if ($E.event.type -ne "Info") { Write-Host ("    [{0}] {1}" -f $E.event.type, $E.event.message) }
    }
}
Write-Host ("succeeded={0} failed={1} warnings={2}" -f $Summary.succeeded, $Summary.failed, $Summary.succeededWithWarnings)
if ($Summary.failed -gt 0 -or $Summary.notRun -gt 0 -or $Summary.inProcess -gt 0) { throw "automation tests failed" }
