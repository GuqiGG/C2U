# Opens a demo in the C2U renderer with a free camera.
#
#   powershell -ExecutionPolicy Bypass -File scripts/play.ps1 [-Demo match.dem] [-Time 17.5]
#
# Converts the demo, exports the map and models from the local CS2 install, builds
# the renderer and starts it in a window. Keys are shown on screen (H hides them).
# Needs: Rust, UE 5.8, CS2, and tools from scripts/fetch_tools.ps1.

param(
    [string]$Demo = "",
    [float]$Time = 19.5,
    [string]$Engine = "D:\UE_5.8",
    [int]$ResX = 1920,
    [int]$ResY = 1080,
    [switch]$NoRayTracing,
    [switch]$Storm,
    [switch]$Cinematic,
    [switch]$PrepareBcTextures
)

# Native tools print progress on stderr, which Windows PowerShell 5.1 turns into errors
# under "Stop"; failures are caught through $LASTEXITCODE instead.
$ErrorActionPreference = "Continue"
$Root = (Resolve-Path "$PSScriptRoot\..").Path
. "$PSScriptRoot/ue_session_guard.ps1"

if (-not $Demo) {
    $Demo = 'D:\Downloads\perfect-world-shanghai-major-2024-spirit-vs-heroic-bo3-018EYi9WUlxFktmzaCDD6z\spirit-vs-heroic-m2-mirage.dem'
    if (-not (Test-Path -LiteralPath $Demo -PathType Leaf)) { throw "Default demo was not found. Drag a .dem onto play.bat or pass -Demo." }
}
$Demo = (Resolve-Path -LiteralPath $Demo -ErrorAction Stop).Path
$Work = "$Root\target\play"
New-Item -ItemType Directory -Force $Work | Out-Null

Write-Host "== building c2u"
cargo build -q --release -p c2u-cli
if ($LASTEXITCODE) { throw "cargo build failed" }
$C2u = "$Root\target\release\c2u.exe"

Write-Host "== converting $Demo"
$Scene = "$Work\$([IO.Path]::GetFileNameWithoutExtension($Demo)).c2u"
& $C2u convert $Demo -o $Scene
if ($LASTEXITCODE) { throw "convert failed" }

$MapName = (& $C2u info $Demo 2>$null | Select-String -Pattern '^map:\s+(\S+)').Matches[0].Groups[1].Value
if (-not $MapName) { throw "could not read the map name from the demo" }
Write-Host "== exporting map $MapName"
$MapFile = $null
for ($Attempt = 1; $Attempt -le 2; $Attempt++) {
    $MapOutput = & $C2u map $MapName
    $MapExitCode = $LASTEXITCODE
    $MapFile = [string]($MapOutput | Select-Object -Last 1)
    $MapFile = $MapFile.Trim()
    if ($MapExitCode -eq 0 -and $MapFile -and (Test-Path -LiteralPath $MapFile -PathType Leaf)) { break }
    if ($Attempt -eq 2) { throw "Map export failed for $MapName (exit $MapExitCode, output: '$MapFile'). See the exporter output above." }
    Write-Warning "Map export failed for $MapName (exit $MapExitCode). Retrying once."
}

Write-Host "== exporting player agents"
& $C2u agents $Scene -o "$Scene.agents.json"
if ($LASTEXITCODE) { throw "agent export failed" }

Write-Host "== exporting weapons"
& $C2u weapons $Scene
if ($LASTEXITCODE) { throw "weapon export failed" }

if ($PrepareBcTextures) {
    & "$PSScriptRoot/prepare-all-bc.ps1" -AdditionalInputs @($MapFile)
}

Write-Host "== preparing original replay action sounds"
try {
    & "$PSScriptRoot/export_replay_audio.ps1" -C2u $C2u | Out-Null
} catch {
    Write-Warning "Replay action audio unavailable: $_"
}

Write-Host "== preparing original player movement clips"
& $C2u locomotion
if ($LASTEXITCODE) { throw "locomotion export failed" }

Write-Host "== building renderer"
& "$Engine\Engine\Build\BatchFiles\Build.bat" C2URendererEditor Win64 Development "-Project=$Root\renderer\C2URenderer.uproject" -WaitMutex -NoHotReload
if ($LASTEXITCODE) { throw "Renderer build failed (exit $LASTEXITCODE). See the build output above." }

Write-Host "== starting (loading the map takes ~20 s; the first start also compiles shaders)"
$Args = @(
    "`"$Root\renderer\C2URenderer.uproject`"", "-game", "-windowed", "-ResX=$ResX", "-ResY=$ResY",
    "`"-C2UScene=$Scene`"", "`"-C2UMap=$MapFile`"", "-C2UTime=$Time", "-log"
)
if ($Storm) {
    $Args += '-C2UStorm'
}
if (-not $Cinematic) {
    $Args += '-C2UPreview'
}
if ($NoRayTracing) {
    $Args += '-noraytracing'
    Write-Host '== hardware ray tracing off (software Lumen)'
}
Start-Process -FilePath "$Engine\Engine\Binaries\Win64\UnrealEditor.exe" -ArgumentList $Args
