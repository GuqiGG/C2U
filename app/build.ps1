param([string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
if (!$OutputDirectory) { $OutputDirectory = Join-Path $Root 'target/launcher' }
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$Framework = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319'
$References = @('System.dll', 'System.Core.dll', 'System.Xaml.dll', 'System.Web.Extensions.dll', 'System.Net.Http.dll', 'WPF/WindowsBase.dll', 'WPF/PresentationCore.dll', 'WPF/PresentationFramework.dll') | ForEach-Object { '/reference:' + (Join-Path $Framework $_) }
$Sources = Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.cs' -File | Select-Object -ExpandProperty FullName
$Output = Join-Path $OutputDirectory 'C2U.exe'
& (Join-Path $Framework 'csc.exe') /nologo /target:winexe /platform:x64 /optimize+ /utf8output "/out:$Output" "/resource:$PSScriptRoot/Launcher.xaml,Launcher.xaml" "/resource:$Root/site/assets/clip-poster.jpg,Cover.jpg" @References @Sources
if ($LASTEXITCODE) { throw "Launcher compiler exited $LASTEXITCODE" }
Write-Output $Output
