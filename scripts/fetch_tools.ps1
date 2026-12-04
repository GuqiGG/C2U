# Downloads the external tools C2U runs, pinned and checksum-verified, into tools/.
#
#   powershell -ExecutionPolicy Bypass -File scripts/fetch_tools.ps1
#
# Source2Viewer CLI (ValveResourceFormat, MIT): exports CS2 maps/models to glTF.
# https://github.com/ValveResourceFormat/ValveResourceFormat

$ErrorActionPreference = "Stop"
$Root = Resolve-Path "$PSScriptRoot\.."

$Version = "21.2"
$Url = "https://github.com/ValveResourceFormat/ValveResourceFormat/releases/download/$Version/cli-windows-x64.zip"
$Sha256 = "baf2c34a5d6a7b8424a9f67444823871bdf585f3a3be8d1bd1c2e92974da41ba"
$Dest = "$Root\tools\source2viewer"

if (Test-Path "$Dest\Source2Viewer-CLI.exe") {
    $Have = & "$Dest\Source2Viewer-CLI.exe" --version | Select-String -Pattern "^Version: $([regex]::Escape($Version))\."
    if ($Have) { Write-Host "Source2Viewer CLI $Version already in $Dest"; exit 0 }
}

$Download = "$Root\tools\.download"
New-Item -ItemType Directory -Force $Download | Out-Null
$Zip = "$Download\source2viewer-cli-$Version.zip"
Write-Host "Downloading Source2Viewer CLI $Version ..."
Invoke-WebRequest -Uri $Url -OutFile $Zip -UseBasicParsing
$Actual = (Get-FileHash $Zip -Algorithm SHA256).Hash.ToLower()
if ($Actual -ne $Sha256) { throw "checksum mismatch for $Zip`n expected $Sha256`n got      $Actual" }

if (Test-Path $Dest) { Remove-Item -Recurse -Force $Dest }
Expand-Archive -Path $Zip -DestinationPath $Dest
Remove-Item $Zip
Write-Host "Installed to $Dest"
