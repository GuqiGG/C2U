# Bake and warm the installed exports, one UE process at a time.
[CmdletBinding()]
param(
    [ValidateSet('de_dust2', 'de_nuke', 'de_anubis', 'de_mirage')]
    [string[]]$Maps = @('de_dust2', 'de_nuke', 'de_anubis'),
    [string]$Engine = 'D:\UE_5.8'
)
$ErrorActionPreference = 'Stop'
$Inputs = foreach ($Map in ($Maps | Select-Object -Unique)) {
    (Resolve-Path -LiteralPath (Join-Path $env:LOCALAPPDATA "C2U/maps/$Map/$Map.gltf")).Path
}
$SkipBuild = $false
$FailedMaps = @()
foreach ($Path in $Inputs) {
    Write-Host "== baking $([IO.Path]::GetFileNameWithoutExtension($Path))"
    try {
        & "$PSScriptRoot/bake-native.ps1" -Map $Path -Engine $Engine -Stage Map,MapLighting -ReuseMap -SkipBuild:$SkipBuild
        $SkipBuild = $true
    } catch {
        Write-Warning $_.Exception.Message
        $FailedMaps += [IO.Path]::GetFileNameWithoutExtension($Path)
    }
}
if ($FailedMaps.Count) { throw "Map lighting bake failed for $($FailedMaps -join ', ')." }
