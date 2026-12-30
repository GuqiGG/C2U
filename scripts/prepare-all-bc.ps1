[CmdletBinding()]
param(
    [string]$CacheRoot = (Join-Path $env:LOCALAPPDATA 'C2U'),
    [string[]]$AdditionalInputs = @()
)

$ErrorActionPreference = 'Stop'
$Python = Get-Command python.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if (!$Python) { throw 'Python with a Pillow DDS encoder is required.' }

$Inputs = @($AdditionalInputs)
foreach ($Group in @('maps', 'agents', 'weapons')) {
    $Folder = Join-Path $CacheRoot $Group
    if ((Test-Path -LiteralPath $Folder -PathType Container) -and
        (Get-ChildItem -LiteralPath $Folder -File -Recurse -Filter '*.gltf' | Select-Object -First 1)) {
        $Inputs += $Folder
    }
}
if (!$Inputs.Count) { throw "No exported glTF files found under $CacheRoot." }

Write-Host '== preparing BC textures for local maps, agents and weapons'
& $Python.Source "$PSScriptRoot/prepare-bc-textures.py" @Inputs
if ($LASTEXITCODE) { throw "BC texture preparation failed (exit $LASTEXITCODE). See the output above." }
