# Opens a demo in an existing C2U renderer and returns its exit code.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateNotNullOrEmpty()]
    [string]$Demo,

    [Parameter(Mandatory)]
    [ValidateNotNullOrEmpty()]
    [string]$ProjectDirectory,

    [ValidateNotNullOrEmpty()]
    [string]$Renderer,

    [string]$LauncherExe
)

$ErrorActionPreference = 'Stop'
# c2u writes UTF-8 to pipes, including exported paths with non-ASCII names.
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$Root = Split-Path -Parent $PSScriptRoot
$Log = $null
$LogFile = $null
$C2UUnrealLockHeld = $false
$ExitCode = 1

function Write-LaunchLog([string]$Message) {
    $Line = '{0:yyyy-MM-dd HH:mm:ss} {1}' -f (Get-Date), $Message
    if ($Log) { $Log.WriteLine($Line) }
    Write-Host $Line
}

# Keep machine-readable progress separate from the human-readable launch log.
function Send-LaunchProgress([int]$Step, [string]$Detail, [string]$Kind = 'stage') {
    $Json = @{ step = $Step; detail = $Detail; kind = $Kind } | ConvertTo-Json -Compress
    [Console]::WriteLine('C2U_PROGRESS ' + $Json)
}

function Find-FirstFile([string[]]$Candidates) {
    foreach ($Candidate in $Candidates) {
        if ($Candidate -and (Test-Path -LiteralPath $Candidate -PathType Leaf)) {
            return (Get-Item -LiteralPath $Candidate).FullName
        }
    }
}

function Find-PackagedRenderer([string]$Directory) {
    # Prefer the game executable to Unreal's root bootstrapper so we can report
    # the game process's exit status. Accept both staged and installed layouts.
    foreach ($Package in @($Directory, "$Directory/Windows", "$Directory/Win64")) {
        $GameBin = Join-Path $Package 'C2URenderer/Binaries/Win64'
        $Found = Find-FirstFile @(
            "$GameBin/C2URenderer-Win64-Shipping.exe"
            "$GameBin/C2URenderer.exe"
            "$GameBin/C2URenderer-Win64-Development.exe"
            "$Package/C2URenderer.exe"
            "$Package/C2URenderer-Win64-Shipping.exe"
        )
        if ($Found) { return $Found }
    }
}

function Invoke-C2u([string[]]$Arguments, [switch]$AllowFailure) {
    # Windows PowerShell wraps native stderr in ErrorRecord objects. Keep those
    # lines in the log and use stdout separately for the CLI's data contract.
    $ErrorActionPreference = 'Continue'
    $PSNativeCommandUseErrorActionPreference = $false
    $Output = [Collections.Generic.List[string]]::new()
    $LastDetail = [Diagnostics.Stopwatch]::StartNew()
    & $C2u @Arguments 2>&1 | ForEach-Object {
        $Line = $_.ToString()
        Write-LaunchLog "[c2u] $Line"
        if ($LastDetail.ElapsedMilliseconds -ge 350 -and $Line.Trim()) {
            Send-LaunchProgress $Step $Line 'detail'
            $LastDetail.Restart()
        }
        if ($_ -isnot [Management.Automation.ErrorRecord]) { $Output.Add($Line) }
    }
    $Code = $LASTEXITCODE
    if ($Code -ne 0 -and -not $AllowFailure) {
        $script:ExitCode = $Code
        throw "c2u $($Arguments[0]) failed (exit $Code)."
    }
    return @{ Code = $Code; Output = $Output }
}

try {
    $ProjectDirectory = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ProjectDirectory)
    [void][IO.Directory]::CreateDirectory($ProjectDirectory)
    $LogPath = Join-Path $ProjectDirectory 'launcher.log'
    # Keep the log readable while holding an exclusive writer for this project.
    $LogFile = [IO.File]::Open($LogPath, 'OpenOrCreate', 'Write', 'Read')
    $LogFile.SetLength(0)
    $Log = [IO.StreamWriter]::new($LogFile, [Text.UTF8Encoding]::new($false))
    $Log.AutoFlush = $true

    $DemoFile = Get-Item -LiteralPath $Demo
    if ($DemoFile -isnot [IO.FileInfo] -or $DemoFile.Extension -ne '.dem') {
        throw "Demo must be an existing .dem file: $Demo"
    }
    $Step = 1
    Send-LaunchProgress $Step ('{0} | {1:N1} MB' -f $DemoFile.Name, ($DemoFile.Length / 1MB))
    Write-LaunchLog "Preparing $($DemoFile.FullName)"

    $ProjectFile = $null
    $PackageDirectory = $null
    $RendererExe = $null
    if ($Renderer) {
        $RendererItem = Get-Item -LiteralPath $Renderer
        if ($RendererItem -is [IO.DirectoryInfo]) {
            $PackageDirectory = $RendererItem.FullName
            $RendererExe = Find-PackagedRenderer $PackageDirectory
        } elseif ($RendererItem -is [IO.FileInfo] -and $RendererItem.Extension -eq '.exe') {
            $PackageDirectory = $RendererItem.DirectoryName
            $RendererExe = $RendererItem.FullName
            if ($RendererItem.Name -eq 'C2URenderer.exe') {
                $RendererExe = Find-PackagedRenderer $PackageDirectory
            }
        }
        if (-not $RendererExe) { throw "Packaged renderer executable not found at $Renderer" }
    } else {
        foreach ($Location in @("$Root/Renderer", $Root)) {
            $RendererExe = Find-PackagedRenderer $Location
            if ($RendererExe) {
                $PackageDirectory = $Location
                break
            }
        }
        if (-not $RendererExe) {
            $ProjectFile = Find-FirstFile @("$Root/renderer/C2URenderer.uproject")
            $RendererExe = Find-FirstFile @('D:/UE_5.8/Engine/Binaries/Win64/UnrealEditor.exe')
            if (-not $ProjectFile -or -not $RendererExe) {
                throw 'Renderer not found. Install the packaged renderer in Renderer/ or pass -Renderer. The development fallback requires renderer/C2URenderer.uproject and D:/UE_5.8.'
            }
            if (-not (Test-Path -LiteralPath "$Root/renderer/Binaries/Win64/UnrealEditor-C2URenderer.dll" -PathType Leaf)) {
                throw 'The C2URenderer editor module is missing. Build the development renderer before using this launcher.'
            }
            . "$PSScriptRoot/ue_session_guard.ps1"
        }
    }

    $CliCandidates = @()
    if ($PackageDirectory) {
        $CliCandidates += Join-Path $PackageDirectory 'c2u.exe'
        $CliCandidates += Join-Path (Split-Path -Parent $RendererExe) 'c2u.exe'
    }
    $C2u = Find-FirstFile ($CliCandidates + @("$Root/cli/c2u.exe", "$Root/target/release/c2u.exe", $(if (!$LauncherExe) { "$Root/c2u.exe" })))
    if (-not $C2u) {
        throw 'c2u.exe not found. Install the C2U CLI with the launcher or run cargo build --release -p c2u-cli in the source checkout.'
    }
    Write-LaunchLog "CLI: $C2u"
    Write-LaunchLog "Renderer: $RendererExe"

    $Scene = Join-Path $ProjectDirectory 'scene.c2u'
    $Step = 2
    Send-LaunchProgress $Step 'c2u convert | .dem to scene.c2u'
    Write-LaunchLog 'Converting demo'
    $null = Invoke-C2u @('convert', $DemoFile.FullName, '-o', $Scene)
    if (-not (Test-Path -LiteralPath $Scene -PathType Leaf)) { throw "Scene was not created: $Scene" }

    $Info = Invoke-C2u @('info', $DemoFile.FullName)
    $MapLine = $Info.Output | Select-String -Pattern '^map:\s+(\S+)' | Select-Object -First 1
    if (-not $MapLine) { throw 'Could not read the map name from the demo.' }
    $MapName = $MapLine.Matches[0].Groups[1].Value
    $SceneBytes = (Get-Item -LiteralPath $Scene).Length
    Send-LaunchProgress $Step ('scene.c2u | {0:N1} MB' -f ($SceneBytes / 1MB)) 'result'
    $MapFile = ''
    $Step = 3
    for ($Attempt = 1; $Attempt -le 2; $Attempt++) {
        Send-LaunchProgress $Step ('{0} | {1}/2' -f $MapName, $Attempt)
        Write-LaunchLog "Exporting map $MapName (attempt $Attempt of 2)"
        $Map = Invoke-C2u @('map', $MapName) -AllowFailure
        $MapPath = [string]($Map.Output | Select-Object -Last 1)
        if ($Map.Code -eq 0 -and $MapPath) {
            $MapPath = $MapPath.Trim()
            $MapFile = Find-FirstFile @($MapPath)
            if ($MapFile) { break }
        }
    }
    if (-not $MapFile) {
        if ($Map.Code -ne 0) { $ExitCode = $Map.Code }
        throw "Map export failed for $MapName (exit $($Map.Code), output: '$MapPath')."
    }

    Send-LaunchProgress $Step ('{0} | {1:N1} MB glTF' -f $MapName, ((Get-Item -LiteralPath $MapFile).Length / 1MB)) 'result'
    $Step = 4
    Send-LaunchProgress $Step $MapName
    Write-LaunchLog "Checking required BC texture pack for $MapName"
    & "$PSScriptRoot/install-map-bc.ps1" -MapName $MapName -MapFile $MapFile -ProgressCallback {
        param([string]$Detail)
        Send-LaunchProgress 4 $Detail 'detail'
        if ($Log) { $Log.WriteLine("[BC] $Detail") }
    }
    Send-LaunchProgress $Step $MapName 'result'
    $Step = 5
    Send-LaunchProgress $Step 'c2u agents'
    Write-LaunchLog 'Exporting player agents and weapons'
    $null = Invoke-C2u @('agents', $Scene, '-o', "$Scene.agents.json")
    $Step = 6
    Send-LaunchProgress $Step 'c2u weapons'
    $null = Invoke-C2u @('weapons', $Scene)
    if ($LauncherExe) {
        $Step = 7
        Send-LaunchProgress $Step 'agents + weapons'
        $Cache = Join-Path $env:LOCALAPPDATA 'C2U'
        $Inputs = @(foreach ($Group in 'agents', 'weapons') {
            $Directory = Join-Path $Cache $Group
            if ((Test-Path -LiteralPath $Directory -PathType Container) -and
                (Get-ChildItem -LiteralPath $Directory -File -Recurse -Filter '*.gltf' | Select-Object -First 1)) { $Directory }
        })
        if ($Inputs.Count) {
            $BcLog = Join-Path $ProjectDirectory 'model-bc.log'
            $QuotedInputs = @($Inputs | ForEach-Object { '"' + $_ + '"' })
            $Child = Start-Process -FilePath $LauncherExe -ArgumentList (@('--prepare-model-bc', ('"'+$BcLog+'"')) + $QuotedInputs) -PassThru -WindowStyle Hidden
            try {
                $PreviousBcLine = $null
                do {
                    $Line = Get-Content -LiteralPath $BcLog -Tail 1 -Encoding UTF8 -ErrorAction SilentlyContinue
                    if ($Line -and $Line -ne $PreviousBcLine) {
                        Send-LaunchProgress $Step $Line 'detail'
                        $PreviousBcLine = $Line
                    }
                } while (!$Child.WaitForExit(400))
                $Child.WaitForExit()
                if ($Child.ExitCode) {
                    $Reason = Get-Content -LiteralPath $BcLog -Tail 1 -Encoding UTF8 -ErrorAction SilentlyContinue
                    throw "Model BC compression failed (exit $($Child.ExitCode)): $Reason"
                }
                Send-LaunchProgress $Step 'BC texture cache ready' 'result'
            } finally { $Child.Dispose() }
        } else { Send-LaunchProgress $Step 'No model textures to compress' 'result' }
    }
    $Step = 8
    Send-LaunchProgress $Step 'Replay audio / VPK'

    Write-LaunchLog 'Preparing original replay action sounds'
    try {
        $AudioScript = Join-Path $PSScriptRoot 'export_replay_audio.ps1'
        if (-not (Test-Path -LiteralPath $AudioScript -PathType Leaf)) { throw 'Replay audio helper not installed.' }
        $ViewerCandidates = @()
        if ($env:C2U_SOURCE2VIEWER) { $ViewerCandidates += $env:C2U_SOURCE2VIEWER }
        $CliDirectory = Split-Path -Parent $C2u
        while ($CliDirectory) {
            $ViewerCandidates += Join-Path $CliDirectory 'tools/source2viewer/Source2Viewer-CLI.exe'
            $CliDirectory = Split-Path -Parent $CliDirectory
        }
        $Viewer = Find-FirstFile $ViewerCandidates
        & $AudioScript -C2u $C2u -Viewer $Viewer 3>&1 | ForEach-Object { Write-LaunchLog "[replay audio] $_" }
    } catch {
        Write-LaunchLog "Warning: replay action audio unavailable: $($_.Exception.Message)"
        Send-LaunchProgress $Step $_.Exception.Message 'warning'
    }

    $Step = 9
    Send-LaunchProgress $Step 'c2u locomotion'
    Write-LaunchLog 'Preparing original player movement clips'
    $null = Invoke-C2u @('locomotion')

    $RendererLog = Join-Path $ProjectDirectory ('renderer-' + [Guid]::NewGuid().ToString('N') + '.log')
    $RendererArguments = @(
        '-windowed', '-ResX=1920', '-ResY=1080', '-C2UTime=19.5', '-C2UPreview',
        "-C2UScene=`"$Scene`"", "-C2UMap=`"$MapFile`"", "-C2UCli=`"$C2u`"", "-abslog=`"$RendererLog`""
    )
    if ($ProjectFile) { $RendererArguments = @(('"' + $ProjectFile + '"'), '-game') + $RendererArguments }
    $Step = 10
    Send-LaunchProgress $Step $MapName
    Write-LaunchLog "Starting renderer (log: $RendererLog)"
    $StartInfo = [Diagnostics.ProcessStartInfo]::new()
    $StartInfo.FileName = $RendererExe
    $StartInfo.WorkingDirectory = Split-Path -Parent $RendererExe
    $StartInfo.Arguments = $RendererArguments -join ' '
    $StartInfo.UseShellExecute = $false
    $Process = [Diagnostics.Process]::Start($StartInfo)
    if ($C2UUnrealLockHeld) {
        $C2UUnrealMutex.ReleaseMutex()
        $C2UUnrealMutex.Dispose()
        $C2UUnrealLockHeld = $false
    }
    try {
        $Reader = $null
        $MapLoaded = $false
        $MapSummary = $MapName
        $ViewerReady = $false
        try {
            do {
                if (!$Reader -and (Test-Path -LiteralPath $RendererLog -PathType Leaf)) {
                    $Stream = [IO.File]::Open($RendererLog, 'Open', 'Read', [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
                    $Reader = [IO.StreamReader]::new($Stream, [Text.Encoding]::UTF8, $true)
                }
                $Detail = $null
                while ($Reader -and ($Line = $Reader.ReadLine()) -ne $null) {
                    if ($Line -match 'LogC2UMap: Loaded map.*?: (.+)$') { $MapLoaded = $true; $MapSummary = $Matches[1]; $Detail = $MapSummary }
                    elseif ($Line -match 'LogC2UReplay: Loaded .*?: (.+)$') { $Detail = $Matches[1] }
                    elseif ($MapLoaded -and $Line -match 'Load map complete') { $ViewerReady = $true; break }
                    elseif ($Line -match 'LogShaderCompilers:.*(?:remaining|jobs)') { $Detail = $Line }
                }
                if ($Detail) { Send-LaunchProgress $Step $Detail 'detail' }
                if ($ViewerReady) { Send-LaunchProgress $Step ($MapName + ' | ' + $MapSummary) 'ready'; break }
            } while (!$Process.WaitForExit(350))
        } finally { if ($Reader) { $Reader.Dispose() } }
        $Process.WaitForExit()
        $ExitCode = $Process.ExitCode
        Write-LaunchLog "Renderer exited with code $ExitCode"
    } finally {
        $Process.Dispose()
    }
} catch {
    Send-LaunchProgress ([Math]::Max(1, $Step)) $_.Exception.Message 'error'
    $Message = "Error: $($_.Exception.Message)"
    if ($Log) { $Log.WriteLine($Message) }
    [Console]::Error.WriteLine($Message)
} finally {
    if ($C2UUnrealLockHeld) {
        $C2UUnrealMutex.ReleaseMutex()
        $C2UUnrealMutex.Dispose()
    }
    if ($Log) { $Log.Dispose() } elseif ($LogFile) { $LogFile.Dispose() }
}
exit $ExitCode
