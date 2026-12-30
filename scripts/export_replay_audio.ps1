# Build the optional replay action audio cache from the installed CS2 VPK.
param(
    [string]$C2u = '',
    [string]$Viewer = '',
    [string]$Output = '',
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path "$PSScriptRoot/..").Path
if (-not $C2u) { $C2u = "$Root/target/release/c2u.exe" }
if (-not $Viewer) { $Viewer = "$Root/tools/source2viewer/Source2Viewer-CLI.exe" }
if (-not $Output) { $Output = "$env:LOCALAPPDATA/C2U/weapons/replay-audio" }
$Output = [IO.Path]::GetFullPath($Output)
$InstallLine = & $C2u locate | Where-Object { $_ -like 'CS2: *' } | Select-Object -First 1
if (-not $InstallLine) { throw 'Could not locate the local CS2 installation' }
$Game = Join-Path $InstallLine.Substring(5) 'game/csgo'
$Vpk = Get-Item -LiteralPath (Join-Path $Game 'pak01_dir.vpk')
$Tool = Get-Item -LiteralPath $Viewer
$Runtime = Join-Path $Root 'ue-plugin/C2UImporter/Source/C2URuntime/Private'
$Wanted = @(& {
    [regex]::Matches([IO.File]::ReadAllText((Join-Path $Runtime 'C2UReplayAudio.cpp')), 'TEXT\("([A-Za-z][A-Za-z0-9_]*\.[A-Za-z0-9_.]+)"\)')
    [regex]::Matches([IO.File]::ReadAllText((Join-Path $Runtime 'C2UCombatEffects.cpp')), 'TEXT\("(C4\.[A-Za-z0-9_.]+)"\)')
} | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
$Hash = (Get-FileHash -LiteralPath $PSCommandPath).Hash
$Stamp = "v1-$($Vpk.Length)-$($Vpk.LastWriteTimeUtc.Ticks)-$($Tool.LastWriteTimeUtc.Ticks)-$Hash-$($Wanted -join ',')"
$Manifest = Join-Path $Output 'manifest.json'
if (-not $Force -and (Test-Path -LiteralPath $Manifest)) {
    try {
        $Cached = Get-Content -Raw -LiteralPath $Manifest | ConvertFrom-Json
        if ($Cached.stamp -eq $Stamp) {
            $Missing = @($Cached.events.PSObject.Properties.Value | ForEach-Object { $_.tracks } |
                ForEach-Object { $_ } | ForEach-Object { $_ } | Where-Object { $_.wav -and -not (Test-Path (Join-Path $Output $_.wav)) })
            if ($Missing.Count -eq 0) { Write-Output $Manifest; return }
        }
    } catch { Write-Verbose $_ }
}

$Stage = Join-Path $Output ('staging-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Stage -Force | Out-Null
function Export-LocalResources([string[]]$Names) {
    if ($Names.Count -eq 0) { return }
    $ErrorActionPreference = 'Continue'
    & $Tool.FullName --game $Game -i $Vpk.FullName -d -q -f ($Names -join ',') -o $Stage | Out-Host
    if ($LASTEXITCODE) { throw "Source2Viewer replay audio export failed ($LASTEXITCODE)" }
}
function Read-Layer([string]$Name) {
    if (-not $Defs.ContainsKey($Name)) { return }
    $Body = $Defs[$Name]
    $Values = @{}
    foreach ($Field in [regex]::Matches($Body, '(?m)^\t\t(\w+) = (-?[0-9.]+)\r?$')) {
        $Values[$Field.Groups[1].Value] = [double]::Parse($Field.Groups[2].Value, [Globalization.CultureInfo]::InvariantCulture)
    }
    $Tracks = @()
    foreach ($Track in [regex]::Matches($Body, '(?m)^\t\tvsnd_files_track_\d+ =\s*\[([^\]]*)\]')) {
        $Variants = @()
        foreach ($Source in [regex]::Matches($Track.Groups[1].Value, '"(sounds/[a-zA-Z0-9_./-]+\.vsnd)"')) {
            $Resource = $Source.Groups[1].Value
            $Wav = [IO.Path]::ChangeExtension($Resource, 'wav')
            $Variants += @{ source = $Resource; wav = $Wav }
            [void]$Sources.Add($Resource + '_c')
        }
        if ($Variants.Count) { $Tracks += ,$Variants }
    }
    if (-not $Tracks.Count) { return }
    $Curve = @()
    $CurveBlock = [regex]::Match($Body, '(?ms)^\t\tdistance_volume_mapping_curve =\s*\[(.*?)^\t\t\]')
    foreach ($Key in [regex]::Matches($CurveBlock.Groups[1].Value, '\[\s*([0-9.]+)\s*,\s*([0-9.]+),')) {
        $Culture = [Globalization.CultureInfo]::InvariantCulture
        $Curve += ,@(([double]::Parse($Key.Groups[1].Value, $Culture) * 2.54), [double]::Parse($Key.Groups[2].Value, $Culture))
    }
    $Volume = 1.0
    $Pitch = 1.0
    if ($Values.ContainsKey('volume')) { $Volume = $Values.volume }
    if ($Values.ContainsKey('pitch')) { $Pitch = $Values.pitch }
    return @{ event = $Name; volume = $Volume; pitch = $Pitch; distance_curve = $Curve;
        pitch_random = @([double]$Values.pitch_random_min, [double]$Values.pitch_random_max); tracks = $Tracks }
}
# The original impact events can layer other named events (e.g. helmet dink + flesh).
function Read-EventLayers([string]$Name, [string[]]$Ancestors = @()) {
    if ($Name -in $Ancestors -or -not $Defs.ContainsKey($Name)) { return }
    Read-Layer $Name
    foreach ($Child in [regex]::Matches($Defs[$Name], '(?m)^\t\tsoundevent_\d+ =\s*\[([^\]]*)\]')) {
        foreach ($Ref in [regex]::Matches($Child.Groups[1].Value, '"([A-Za-z0-9_.]+)"')) {
            Read-EventLayers $Ref.Groups[1].Value ($Ancestors + $Name)
        }
    }
}
try {
    $Tables = @('footsteps', 'weapons', 'player') | ForEach-Object { "soundevents/game_sounds_$_.vsndevts" }
    Export-LocalResources @($Tables | ForEach-Object { $_ + '_c' })
    $Defs = @{}
    foreach ($Table in $Tables) {
        foreach ($Match in [regex]::Matches([IO.File]::ReadAllText((Join-Path $Stage $Table)), '(?ms)^\t(\S+) =[^\n]*\n\t\{(.*?)^\t\}')) {
            $Defs[$Match.Groups[1].Value] = $Match.Groups[2].Value
        }
    }
    $Events = [ordered]@{}
    $Sources = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($Name in $Wanted) {
        $Layers = @(if ($Name -like 'Player.*') { Read-EventLayers $Name } else { Read-Layer $Name })
        if (-not $Layers.Count) { throw "No sound samples for $Name in the installed CS2 event tables" }
        if ($Name -eq 'BaseGrenade.Explode') {
            $Distant = Read-Layer 'BaseGrenade.ExplodeDistant'
            if ($Distant) { $Layers += $Distant }
        }
        $Events[$Name] = $Layers
    }
    $ResourceList = @($Sources | Sort-Object)
    for ($I = 0; $I -lt $ResourceList.Count; $I += 60) {
        Export-LocalResources $ResourceList[$I..([Math]::Min($I + 59, $ResourceList.Count - 1))]
    }
    foreach ($Resource in $ResourceList) {
        $Wav = [IO.Path]::ChangeExtension($Resource, 'wav')
        $StagedWav = Join-Path $Stage $Wav
        if (-not (Test-Path -LiteralPath $StagedWav)) {
            $Compressed = @('mp3', 'ogg', 'aac') | ForEach-Object {
                Join-Path $Stage ([IO.Path]::ChangeExtension($Resource, $_))
            } | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
            if ($Compressed) {
                $Ffmpeg = Get-Command ffmpeg -ErrorAction SilentlyContinue
                if ($Ffmpeg) {
                    & $Ffmpeg.Source -nostdin -v error -i $Compressed -c:a pcm_s16le -y $StagedWav
                    if ($LASTEXITCODE) { throw "FFmpeg could not decode $Resource" }
                }
            }
        }
        $InputFile = Get-Item -LiteralPath $StagedWav -ErrorAction SilentlyContinue
        if (-not $InputFile -or $InputFile.Length -le 44) {
            Write-Warning "Skipping unavailable PCM sample for $Resource"
            continue
        }
        $File = Join-Path $Output $Wav
        New-Item -ItemType Directory -Path (Split-Path -Parent $File) -Force | Out-Null
        Copy-Item -LiteralPath $InputFile.FullName -Destination $File -Force
    }
    $Complete = $true
    foreach ($Name in @($Events.Keys)) {
        $Layers = @()
        foreach ($Layer in $Events[$Name]) {
            $Tracks = @()
            foreach ($Track in $Layer.tracks) {
                $Variants = @($Track | Where-Object { Test-Path -LiteralPath (Join-Path $Output $_.wav) })
                if ($Variants.Count -ne $Track.Count) { $Complete = $false }
                if ($Variants.Count) { $Tracks += ,$Variants }
            }
            $Layer.tracks = $Tracks
            if ($Tracks.Count) { $Layers += $Layer }
        }
        if ($Layers.Count) { $Events[$Name] = $Layers } else { $Events.Remove($Name) }
    }
    $Json = @{ version = 1; stamp = $(if ($Complete) { $Stamp } else { '' }); events = $Events } | ConvertTo-Json -Depth 12
    $Temporary = Join-Path $Stage 'manifest.json'
    [IO.File]::WriteAllText($Temporary, $Json, [Text.UTF8Encoding]::new($false))
    Move-Item -LiteralPath $Temporary -Destination $Manifest -Force
    Write-Output $Manifest
} finally {
    $ResolvedStage = (Resolve-Path -LiteralPath $Stage).Path
    if ((Split-Path -Parent $ResolvedStage) -eq $Output -and (Split-Path -Leaf $ResolvedStage) -match '^staging-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $ResolvedStage -Recurse -Force
    }
}
