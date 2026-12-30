# Stage a Windows release payload. The optional BC compressor is fetched in the launcher.
param([string]$Engine = 'D:/UE_5.8', [string]$OutputDirectory, [string]$StagedRenderer)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
if (!$OutputDirectory) { $OutputDirectory = Join-Path $Root 'target/launcher-release' }
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
$Payload = Join-Path $OutputDirectory 'C2U'
if (Test-Path -LiteralPath $Payload) { throw "Choose an output directory with no existing C2U payload: $Payload" }
New-Item -ItemType Directory -Force -Path $Payload | Out-Null
Push-Location $Root
try {
    cargo build --release --locked -p c2u-cli
    if ($LASTEXITCODE) { throw 'Rust CLI build failed' }
    if (!$StagedRenderer) {
        $Archive = Join-Path $OutputDirectory 'engine-stage'
        $Uat = Join-Path $Engine 'Engine/Build/BatchFiles/RunUAT.bat'
        & $Uat BuildCookRun "-project=$Root/renderer/C2URenderer.uproject" -noP4 -platform=Win64 -clientconfig=Development -build -cook -stage -pak -package -archive "-archivedirectory=$Archive" -unattended
        if ($LASTEXITCODE) { throw 'UE packaging failed' }
        $StagedRenderer = Join-Path $Archive 'Windows'
    }
    if (!(Test-Path -LiteralPath (Join-Path $StagedRenderer 'C2URenderer.exe') -PathType Leaf)) { throw 'The staged renderer root must contain C2URenderer.exe.' }
    Copy-Item -LiteralPath $StagedRenderer -Destination (Join-Path $Payload 'Renderer') -Recurse
    & "$Root/app/build.ps1" -OutputDirectory $Payload
    $CliDirectory = Join-Path $Payload 'cli'
    New-Item -ItemType Directory -Force -Path $CliDirectory | Out-Null
    Copy-Item -LiteralPath "$Root/target/release/c2u.exe" -Destination $CliDirectory
    foreach ($File in @('scripts/launch-project.ps1', 'scripts/install-map-bc.ps1', 'scripts/export_replay_audio.ps1', 'scripts/ue_session_guard.ps1', 'ue-plugin/C2UImporter/Source/C2URuntime/Private/C2UReplayAudio.cpp', 'ue-plugin/C2UImporter/Source/C2URuntime/Private/C2UCombatEffects.cpp')) {
        $Destination = Join-Path $Payload $File
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Destination) | Out-Null
        Copy-Item -LiteralPath (Join-Path $Root $File) -Destination $Destination
    }
    $Viewer = Join-Path $Root 'tools/source2viewer'
    if (!(Test-Path -LiteralPath (Join-Path $Viewer 'Source2Viewer-CLI.exe') -PathType Leaf)) { throw 'Run scripts/fetch_tools.ps1 before staging.' }
    New-Item -ItemType Directory -Force -Path (Join-Path $Payload 'tools') | Out-Null
    Copy-Item -LiteralPath $Viewer -Destination (Join-Path $Payload 'tools/source2viewer') -Recurse
    Write-Output $Payload
} finally {
    Pop-Location
}
