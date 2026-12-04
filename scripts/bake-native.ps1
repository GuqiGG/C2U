# Generate and validate local UE packages from the existing Source 2 exports.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Map,
    [Parameter(Mandatory)][string]$Scene,
    [string]$Engine = 'D:\UE_5.8',
    [ValidateSet('Map','MapVerify','ReplayAssets','Locomotion')][string[]]$Stage = @('Map','MapVerify','ReplayAssets','Locomotion'),
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
$Project = (Resolve-Path -LiteralPath "$Root/renderer/C2URenderer.uproject").Path
$Editor = (Resolve-Path -LiteralPath "$Engine/Engine/Binaries/Win64/UnrealEditor-Cmd.exe").Path
$env:C2U_NATIVE_MAP_GLTF = (Resolve-Path -LiteralPath $Map).Path
$env:C2U_NATIVE_SCENE = (Resolve-Path -LiteralPath $Scene).Path
$env:C2U_TEST_SCENE = $env:C2U_NATIVE_SCENE
. "$PSScriptRoot/ue_session_guard.ps1"
try {
    if (!$SkipBuild) {
        & "$Engine/Engine/Build/BatchFiles/Build.bat" C2URendererEditor Win64 Development "-Project=$Project" -WaitMutex -NoHotReload
        if ($LASTEXITCODE) { throw 'UE build failed.' }
    }
    $Run = Join-Path $Root ('target/native-assets/' + [guid]::NewGuid().ToString('N'))
    foreach ($Name in $Stage) {
        $Test = if ($Name -eq "MapVerify") { "C2U.Native.Map.Verify" } else { "C2U.Native.$Name.Generate" }
        $Report = Join-Path $Run $Name
        New-Item -ItemType Directory -Force $Report | Out-Null
        $ErrorActionPreference = 'Continue'
        & $Editor $Project "-ExecCmds=Automation RunTests $Test" '-TestExit=Automation Test Queue Empty' "-ReportExportPath=$Report" "-abslog=$Report/editor.log" -unattended -nosplash -nosound -NullRHI -nopause -stdout | Out-Host
        $Exit = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        $Index = Join-Path $Report 'index.json'
        if ($Exit -or !(Test-Path -LiteralPath $Index -PathType Leaf)) { throw "UE failed in $Test. See $Report/editor.log" }
        $Result = Get-Content -Raw -Encoding UTF8 -LiteralPath $Index | ConvertFrom-Json
        $Entry = @($Result.tests | Where-Object { $_.fullTestPath -eq $Test -and $_.state -eq 'Success' })
        if ($Result.failed -or $Entry.Count -ne 1) { throw "Asset generation failed in $Test. See $Index" }
    }
    Write-Output $Run
} finally {
    $C2UUnrealMutex.ReleaseMutex()
    $C2UUnrealMutex.Dispose()
}
