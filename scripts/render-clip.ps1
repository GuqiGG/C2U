# Record a player POV clip from the UE game viewport and encode it with local FFmpeg.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Scene,
    [Parameter(Mandatory)][string]$Map,
    [Parameter(Mandatory)][string]$Editor,
    [Parameter(Mandatory)][string]$Output,
    [Parameter(Mandatory)][ValidateRange(1,2147483647)][int]$Player,
    [Parameter(Mandatory)][string]$StartSeconds,
    [Parameter(Mandatory)][string]$DurationSeconds,
    [string]$TimeOfDay = '12',
    [ValidateRange(0,2147483647)][int]$ViewerPid = 0,
    [switch]$Storm,
    [switch]$Stylized,
    [string]$NightLift = '0.5',
    [ValidateRange(0, 1)][int]$WaxyWetReflections,
    [switch]$NoRayTracing,
    [ValidateRange(2, 3840)][int]$Width = 1920,
    [ValidateRange(2, 2160)][int]$Height = 1080,
    [ValidateRange(1, 120)][int]$Fps = 30,
    [ValidateRange(0, 200)][int]$BitrateMbps = 0
)

$ErrorActionPreference = 'Stop'
$Culture = [Globalization.CultureInfo]::InvariantCulture
$Output = [IO.Path]::GetFullPath($Output)
$Folder = [IO.Path]::GetDirectoryName($Output)
$Status = Join-Path $Folder 'status.txt'
$ProgressPath = Join-Path $Folder 'progress.txt'
$ProgressTemp = $ProgressPath + '.ps.tmp'

# UTF-8 without BOM, one LF-terminated line: v1 <phase> <framesDone> <framesTotal>.
function Write-ClipProgress([string]$Phase, [int]$Done, [int]$Total) {
    try {
        $Line = 'v1 {0} {1} {2}' -f $Phase, $Done.ToString($Culture), $Total.ToString($Culture)
        [IO.File]::WriteAllText($ProgressTemp, $Line + "`n")
        if ([IO.File]::Exists($ProgressPath)) {
            [IO.File]::Replace($ProgressTemp, $ProgressPath, [NullString]::Value)
        } else {
            [IO.File]::Move($ProgressTemp, $ProgressPath)
        }
    } catch [IO.IOException], [UnauthorizedAccessException] {
        # A reader may temporarily prevent replacement; keep the previous snapshot.
    }
}

$Lock = $null
$Held = $false
try {
    if ([IO.Path]::GetExtension($Output) -ne '.mp4' -or (Test-Path -LiteralPath $Output)) {
        throw 'Choose a new .mp4 output file.'
    }
    $Start = [double]::Parse($StartSeconds, $Culture)
    $Duration = [double]::Parse($DurationSeconds, $Culture)
    $SunTime = [double]::Parse($TimeOfDay, $Culture)
    foreach ($Value in @($Start, $Duration, $SunTime)) {
        if ([double]::IsNaN($Value) -or [double]::IsInfinity($Value)) { throw 'Clip timing must be finite.' }
    }
    if ($Start -lt 0 -or $Duration -le 0 -or $SunTime -lt 0 -or $SunTime -gt 24) {
        throw 'The clip range or time of day is invalid.'
    }
    if ($Width % 2 -ne 0 -or $Height % 2 -ne 0) { throw 'Export dimensions must be even for yuv420p.' }
    $FpsText = $Fps.ToString($Culture)
    $WidthText = $Width.ToString($Culture)
    $HeightText = $Height.ToString($Culture)
    $Root = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
    $Project = Get-Item -LiteralPath (Join-Path $Root 'renderer/C2URenderer.uproject')
    $SceneFile = Get-Item -LiteralPath $Scene
    $MapFile = Get-Item -LiteralPath $Map
    $EditorFile = Get-Item -LiteralPath $Editor
    if ($SceneFile.PSIsContainer -or $MapFile.PSIsContainer -or $EditorFile.PSIsContainer -or $EditorFile.Name -ne 'UnrealEditor-Cmd.exe') {
        throw 'Expected a scene file, a map file and UnrealEditor-Cmd.exe.'
    }
    $Ffmpeg = Get-Command ffmpeg.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $Ffmpeg) { throw 'FFmpeg is required to export an MP4. Add ffmpeg.exe to PATH.' }

    # Share the viewer/test startup mutex. The caller has already released its map.
    $Lock = [System.Threading.Mutex]::new($false, 'Local\C2URendererStartup')
    try { $Held = $Lock.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $Held = $true }
    if (-not $Held) { throw 'Another C2U launch, UE test or clip export is in progress.' }
    if ($ViewerPid -gt 0) {
        $ThisProcess = Get-CimInstance Win32_Process -Filter "ProcessId = $PID"
        if ($ThisProcess.ParentProcessId -ne $ViewerPid) { throw 'The specified viewer is not the parent of this export.' }
    }
    $Editors = Get-CimInstance Win32_Process -Filter "Name = 'UnrealEditor.exe' OR Name = 'UnrealEditor-Cmd.exe'"
    $OtherViewer = $Editors | Where-Object {
        $_.ProcessId -ne $ViewerPid -and (-not $_.CommandLine -or
            $_.CommandLine -match '(?i)(?:^|\s)-game(?:\s|$)' -or $_.CommandLine -like '*C2URenderer.uproject*')
    }
    if ($OtherViewer) { throw 'Close other Unreal viewers and C2U editor sessions before exporting a clip.' }

    New-Item -ItemType Directory -Path $Folder -Force | Out-Null
    Write-ClipProgress 'loading' 0 0
    $Stage = Join-Path $Folder ('capture-' + [guid]::NewGuid().ToString('N'))
    $Frames = Join-Path $Stage 'frames'
    $EditorLog = Join-Path $Stage 'renderer.log'
    New-Item -ItemType Directory -Path $Frames -Force | Out-Null
    # The viewer records itself (-C2URecord): the clip looks exactly like the viewer (lighting,
    # exposure, GPU effects, HUD), which a scene capture in a separate world could not match.
    $EditorArgs = @(
        $Project.FullName, '-game', '-RenderOffScreen', '-windowed', "-ResX=$WidthText", "-ResY=$HeightText", '-ForceRes',
        "-C2URecordWidth=$WidthText", "-C2URecordHeight=$HeightText", "-C2UFps=$FpsText",
        "-C2UScene=$($SceneFile.FullName)", "-C2UMap=$($MapFile.FullName)",
        ('-C2UTime=' + $SunTime.ToString('R', $Culture)),
        "-C2URecord=$Frames", "-C2UProgress=$ProgressPath",
        ('-C2UStart=' + $Start.ToString('R', $Culture)), ('-C2USeconds=' + $Duration.ToString('R', $Culture)),
        ('-C2UPov=' + $Player.ToString($Culture)),
        "-abslog=$EditorLog", '-unattended', '-nosplash', '-nosound', '-nopause', '-stdout', '-FullStdOutLogOutput'
    )
    if ($Storm) { $EditorArgs += '-C2UStorm' }
    if ($Stylized) { $EditorArgs += '-C2UStylizedClip' }
    $Lift = [double]::Parse($NightLift, $Culture)
    if ($Lift -lt 0 -or $Lift -gt 1) { throw 'NightLift must be between 0 and 1.' }
    $EditorArgs += ('-C2UNightLift=' + $Lift.ToString('R', $Culture))
    if ($PSBoundParameters.ContainsKey('WaxyWetReflections')) {
        $EditorArgs += ('-C2UWaxyWetReflections=' + $WaxyWetReflections.ToString($Culture))
    }
    # Full shadow page pool: at 2048 pages the clips lost shadows (page pool overflow warnings).
    $EditorArgs += '-ini:Engine:[SystemSettings]:r.Shadow.Virtual.MaxPhysicalPages=4096,[SystemSettings]:r.MaterialQualityLevel=3'
    if ($NoRayTracing) { $EditorArgs += '-noraytracing' }
    # Piping the native program also forces Windows PowerShell to wait for it.
    $ErrorActionPreference = 'Continue'
    & $EditorFile.FullName @EditorArgs | Out-Null
    $EditorExit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($EditorExit -ne 0) {
        throw "UE clip recording failed (exit $EditorExit). See $EditorLog"
    }

    $FrameCount = 0
    $Capture = Select-String -LiteralPath $EditorLog -Pattern 'C2U movie: player .*?, (\d+) frames at (\d+) fps$' | Select-Object -Last 1
    if ($Capture -and [int]$Capture.Matches[0].Groups[2].Value -eq $Fps) {
        $FrameCount = [int]$Capture.Matches[0].Groups[1].Value
    }
    if ($FrameCount -lt 1 -or @(Get-ChildItem -LiteralPath $Frames -Filter 'frame-*.jpg' -File).Count -ne $FrameCount) {
        throw "UE clip capture produced incomplete frames. See $EditorLog"
    }
    $Audio = Join-Path $Stage 'audio.wav'
    if (-not (Test-Path -LiteralPath $Audio -PathType Leaf) -or (Get-Item -LiteralPath $Audio).Length -le 44) {
        throw "UE clip recording did not produce its audio track. See $EditorLog"
    }
    $Temporary = Join-Path $Stage 'clip.mp4'
    Write-ClipProgress 'encoding' 0 $FrameCount
    $EncodeArgs = @('-nostdin', '-hide_banner', '-loglevel', 'error', '-nostats', '-stats_period', '0.5',
        '-progress', 'pipe:1', '-f', 'image2', '-framerate', $FpsText,
        '-start_number', '0', '-i', (Join-Path $Frames 'frame-%06d.jpg'), '-i', $Audio,
        '-map', '0:v:0', '-map', '1:a:0',
        '-c:a', 'aac', '-b:a', '192k', '-c:v', 'libx264', '-pix_fmt', 'yuv420p')
    if ($BitrateMbps -gt 0) {
        $RateLimit = $BitrateMbps.ToString($Culture) + 'M'
        $RateBuffer = ($BitrateMbps * 250).ToString($Culture) + 'k'
        $EncodeArgs += @('-b:v', $RateLimit, '-maxrate', $RateLimit, '-bufsize', $RateBuffer, '-x264-params', 'vbv-init=0.1')
    } else {
        $EncodeArgs += @('-crf', '18')
    }
    $EncodeArgs += @('-movflags', '+faststart', $Temporary)
    $ErrorActionPreference = 'Continue'
    $Encoded = 0
    & $Ffmpeg.Source @EncodeArgs | ForEach-Object {
        if ($_ -cmatch '^frame=\s*(\d+)\s*$') {
            $Done = [Math]::Min([int]$Matches[1], $FrameCount)
            if ($Done -gt $Encoded) {
                $Encoded = $Done
                Write-ClipProgress 'encoding' $Encoded $FrameCount
            }
        }
    }
    $EncodeExit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($EncodeExit -ne 0 -or $Encoded -ne $FrameCount -or -not (Test-Path -LiteralPath $Temporary -PathType Leaf) -or (Get-Item -LiteralPath $Temporary).Length -le 0) {
        throw "FFmpeg could not encode the MP4 (exit $EncodeExit). See $Stage"
    }
    [IO.File]::Move($Temporary, $Output)
    Remove-Item -LiteralPath $Audio -ErrorAction SilentlyContinue
    Write-ClipProgress 'encoding' $FrameCount $FrameCount
    Get-ChildItem -LiteralPath $Frames -Filter 'frame-*.jpg' -File | Remove-Item -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $Frames -ErrorAction SilentlyContinue
    Write-Output $Output
} catch {
    if (Test-Path -LiteralPath $Folder -PathType Container) {
        $_.Exception.Message | Set-Content -LiteralPath $Status -Encoding UTF8 -ErrorAction SilentlyContinue
    }
    Write-Error $_ -ErrorAction Continue
    exit 1
} finally {
    if ($Held) {
        Remove-Item -LiteralPath $ProgressTemp -ErrorAction SilentlyContinue
        $Lock.ReleaseMutex()
    }
    if ($Lock) { $Lock.Dispose() }
}
