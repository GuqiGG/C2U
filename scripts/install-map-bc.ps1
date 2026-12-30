# Installs the published BC texture sidecars for one locally exported map.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('\A[A-Za-z0-9_]+\z')]
    [string]$MapName,

    [Parameter(Mandatory)]
    [ValidateNotNullOrEmpty()]
    [string]$MapFile,

    [scriptblock]$ProgressCallback
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

function Send-BcProgress([string]$Message) {
    if ($ProgressCallback) { $null = & $ProgressCallback $Message }
}

function Get-PathAttributes([string]$Path) {
    try { [IO.File]::GetAttributes($Path) }
    catch [IO.FileNotFoundException] { return $null }
}

function Assert-RegularPath([string]$Path, [switch]$AllowMissing) {
    $Attributes = Get-PathAttributes $Path
    if ($null -eq $Attributes) {
        if ($AllowMissing) { return }
        throw "File not found: $Path"
    }
    if ($Attributes -band ([IO.FileAttributes]::Directory -bor [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular file: $Path"
    }
}

function Assert-DirectoryPath([string]$Path) {
    for ($Directory = [IO.DirectoryInfo]::new($Path); $null -ne $Directory; $Directory = $Directory.Parent) {
        $Attributes = Get-PathAttributes $Directory.FullName
        if (-not ($Attributes -band [IO.FileAttributes]::Directory) -or
            ($Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Expected a regular directory: $($Directory.FullName)"
        }
    }
}

function Test-JsonInteger($Value) {
    return $Value -is [int] -or $Value -is [long]
}

function Assert-HashValue($Value) {
    if ($Value -isnot [string] -or $Value -notmatch '\A[0-9a-fA-F]{64}\z') {
        throw 'Expected a 64-digit SHA-256 hash.'
    }
}

function Assert-FileHash([string]$Path, [string]$Expected) {
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Expected) {
        throw "SHA-256 mismatch: $Path"
    }
}

function Read-BcJson([string]$Path, [long]$MaxSize) {
    Assert-RegularPath $Path
    if ([IO.FileInfo]::new($Path).Length -gt $MaxSize) { throw "JSON file too large: $Path" }
    $Json = [IO.File]::ReadAllText($Path, [Text.UTF8Encoding]::new($false, $true))
    if (-not $Json.TrimStart().StartsWith('{')) { throw "Expected a JSON object: $Path" }
    return ConvertFrom-Json -InputObject $Json
}

function Read-BcManifest([string]$Path) {
    $Manifest = Read-BcJson $Path 1MB
    if ($Manifest -isnot [pscustomobject] -or -not (Test-JsonInteger $Manifest.version) -or
        $Manifest.version -ne 1 -or $Manifest.map -isnot [string] -or $Manifest.map -cne $MapName -or
        $Manifest.file -isnot [string] -or $Manifest.file -cne "$MapName.zip" -or
        -not (Test-JsonInteger $Manifest.size) -or $Manifest.size -le 0) {
        throw "Invalid BC manifest for $MapName."
    }
    Assert-HashValue $Manifest.gltfSha256
    Assert-HashValue $Manifest.sha256
    Assert-FileHash $MapPath $Manifest.gltfSha256
    return $Manifest
}

function Assert-RelativeTexturePath($Path) {
    if ($Path -isnot [string] -or -not $Path -or $Path -match '[\\:%<>"|?*#\x00-\x1f\x7f]') {
        throw "Invalid relative texture path: $Path"
    }
    foreach ($Segment in $Path.Split('/')) {
        if (-not $Segment -or $Segment.EndsWith('.') -or $Segment.EndsWith(' ') -or
            $Segment -match '\A(?:con|prn|aux|nul|conin\$|conout\$|(?:com|lpt)[0-9\u00b9\u00b2\u00b3]) *(?:\.|\z)') {
            throw "Invalid relative texture path: $Path"
        }
    }
}

function Read-BcIndex([string]$Path) {
    $Index = Read-BcJson $Path 16MB
    if ($Index -isnot [pscustomobject] -or -not (Test-JsonInteger $Index.version) -or
        $Index.version -ne 1 -or $Index.textures -isnot [array] -or $Index.textures.Length -eq 0) {
        throw 'Invalid BC index.'
    }

    $Seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($Texture in $Index.textures) {
        Assert-RelativeTexturePath $Texture.source
        $Sidecar = $Texture.source + '.c2u.dds'
        if ($Texture.source.EndsWith('.c2u.dds', [StringComparison]::OrdinalIgnoreCase) -or
            -not $ImageUris.Contains($Texture.source) -or -not $Seen.Add($Sidecar)) {
            throw "Unexpected or duplicate BC texture: $($Texture.source)"
        }
        Assert-HashValue $Texture.sourceSha256
        Assert-HashValue $Texture.sha256
        $SourcePath = [IO.Path]::Combine($MapDirectory, $Texture.source.Replace('/', [IO.Path]::DirectorySeparatorChar))
        Assert-DirectoryPath ([IO.Path]::GetDirectoryName($SourcePath))
        Assert-RegularPath $SourcePath
        Assert-RegularPath ($SourcePath + '.c2u.dds') -AllowMissing
        [pscustomobject]@{
            ArchivePath = $Sidecar
            SourcePath = $SourcePath
            Destination = $SourcePath + '.c2u.dds'
            SourceTimestamp = $null
            SourceHash = $Texture.sourceSha256
            DdsHash = $Texture.sha256
        }
    }
}

function Assert-BcDds([string]$Path) {
    $Stream = [IO.File]::OpenRead($Path)
    try {
        $Reader = [IO.BinaryReader]::new($Stream)
        $Header = $Reader.ReadBytes(148)
        if ($Header.Length -lt 128 -or [BitConverter]::ToUInt32($Header, 0) -ne 0x20534444 -or
            [BitConverter]::ToUInt32($Header, 4) -ne 124 -or [BitConverter]::ToUInt32($Header, 76) -ne 32 -or
            ([BitConverter]::ToUInt32($Header, 80) -band 4) -eq 0 -or
            [BitConverter]::ToUInt32($Header, 112) -ne 0) {
            throw "Invalid BC DDS header: $Path"
        }
        $Height = [BitConverter]::ToUInt32($Header, 12)
        $Width = [BitConverter]::ToUInt32($Header, 16)
        $MipCount = [BitConverter]::ToUInt32($Header, 28)
        $FourCC = [Text.Encoding]::ASCII.GetString($Header, 84, 4)
        $HeaderSize = 128
        $BlockSize = 16
        switch -CaseSensitive ($FourCC) {
            'DXT1' { $BlockSize = 8 }
            'DXT5' { }
            'DX10' {
                if ($Header.Length -lt 148 -or [BitConverter]::ToUInt32($Header, 128) -ne 83 -or
                    [BitConverter]::ToUInt32($Header, 132) -ne 3 -or [BitConverter]::ToUInt32($Header, 136) -ne 0 -or
                    [BitConverter]::ToUInt32($Header, 140) -ne 1) {
                    throw "Invalid BC5 DDS header: $Path"
                }
                $HeaderSize = 148
            }
            default { throw "Unsupported BC DDS format: $Path" }
        }
        # Match the dimensions, full mip chain and size limits of LoadOfflineTexture.
        if ($Width -lt 4 -or $Height -lt 4 -or $Width -gt 16384 -or $Height -gt 16384 -or
            ($Width % 4) -ne 0 -or ($Height % 4) -ne 0 -or $Stream.Length -gt 128MB) {
            throw "Unsupported BC DDS dimensions or size: $Path"
        }
        $RequiredLength = $HeaderSize
        $RequiredMips = 0
        while ($true) {
            $RequiredLength += [Math]::Ceiling($Width / 4) * [Math]::Ceiling($Height / 4) * $BlockSize
            $RequiredMips++
            if ($Width -eq 1 -and $Height -eq 1) { break }
            $Width = [Math]::Max(1, ($Width -shr 1))
            $Height = [Math]::Max(1, ($Height -shr 1))
        }
        if ($RequiredMips -ne $MipCount -or $RequiredLength -ne $Stream.Length) {
            throw "Invalid BC DDS mip chain or payload length: $Path"
        }
    } finally {
        $Stream.Dispose()
    }
}

function Copy-BcStream($InputStream, [string]$Path, [long]$Limit, [switch]$Download) {
    $OutputStream = [IO.File]::Open($Path, 'CreateNew', 'Write', 'None')
    try {
        $Buffer = [byte[]]::new(128KB)
        $Written = 0L
        $Clock = [Diagnostics.Stopwatch]::StartNew()
        if ($Download) { Send-BcProgress "Downloading BC textures | 0 / $Limit bytes" }
        while (($Count = $InputStream.Read($Buffer, 0, $Buffer.Length)) -gt 0) {
            $Written += $Count
            if ($Written -gt $Limit) { throw "File exceeds its declared size limit: $Path" }
            $OutputStream.Write($Buffer, 0, $Count)
            if ($Download -and $Clock.ElapsedMilliseconds -ge 350 -and $Written -lt $Limit) {
                Send-BcProgress "Downloading BC textures | $Written / $Limit bytes"
                $Clock.Restart()
            }
        }
        if ($Download) { Send-BcProgress "Downloading BC textures | $Written / $Limit bytes" }
        return $Written
    } finally {
        $OutputStream.Dispose()
    }
}

function Receive-BcFile([uri]$Uri, [string]$Path, [long]$Limit, [switch]$Download) {
    $Request = [Net.HttpWebRequest][Net.WebRequest]::Create($Uri)
    $Request.Timeout = 15000
    $Request.ReadWriteTimeout = 30000
    $Request.AllowAutoRedirect = $false
    try { $Response = $Request.GetResponse() }
    catch [Net.WebException] {
        if ($_.Exception.Response) { $_.Exception.Response.Dispose() }
        throw
    }
    try {
        if ([int]$Response.StatusCode -ne 200 -or $Response.ContentLength -gt $Limit -or
            ($Download -and $Response.ContentLength -ge 0 -and $Response.ContentLength -ne $Limit)) {
            throw "Unexpected HTTP status or content length: $Uri"
        }
        $Stream = $Response.GetResponseStream()
        try { return Copy-BcStream $Stream $Path $Limit -Download:$Download }
        finally { $Stream.Dispose() }
    } finally {
        $Response.Dispose()
    }
}

function Expand-BcEntry($Entry, [string]$Path, [long]$Limit) {
    if ($Entry.Length -le 0 -or $Entry.Length -gt $Limit) {
        throw "Invalid BC ZIP entry size: $($Entry.FullName)"
    }
    $Stream = $Entry.Open()
    try {
        if ((Copy-BcStream $Stream $Path $Entry.Length) -ne $Entry.Length) {
            throw "Truncated BC ZIP entry: $($Entry.FullName)"
        }
    } finally {
        $Stream.Dispose()
    }
}

function Publish-BcFile([string]$Staged, [string]$Destination) {
    Assert-RegularPath $Destination -AllowMissing
    if ([IO.File]::Exists($Destination)) { [IO.File]::Replace($Staged, $Destination, [NullString]::Value) }
    else { [IO.File]::Move($Staged, $Destination) }
}

function Get-VerifiedSourceTimestamp($Texture) {
    # Hold a read-only share while capturing the timestamp for the verified bytes.
    $Source = [IO.File]::OpenRead($Texture.SourcePath)
    try {
        Assert-FileHash $Texture.SourcePath $Texture.SourceHash
        return [IO.File]::GetLastWriteTimeUtc($Texture.SourcePath)
    } finally {
        $Source.Dispose()
    }
}

function Set-BcTimestamp([datetime]$Stamp, [string]$Sidecar) {
    if ([IO.File]::GetLastWriteTimeUtc($Sidecar) -ne $Stamp) {
        [IO.File]::SetLastWriteTimeUtc($Sidecar, $Stamp)
    }
}

function Test-BcCache {
    if (-not [IO.File]::Exists($CachedManifest) -or -not [IO.File]::Exists($CachedIndex)) { return $false }
    try {
        $Manifest = Read-BcManifest $CachedManifest
        Assert-HashValue $Manifest.indexSha256
        Assert-RegularPath $CachedIndex
        Assert-FileHash $CachedIndex $Manifest.indexSha256
        $Textures = @(Read-BcIndex $CachedIndex)
        $Count = 0
        foreach ($Texture in $Textures) {
            $Texture.SourceTimestamp = Get-VerifiedSourceTimestamp $Texture
            Assert-RegularPath $Texture.Destination
            Assert-BcDds $Texture.Destination
            Assert-FileHash $Texture.Destination $Texture.DdsHash
            $Count++
            if (($Count % 32) -eq 0 -or $Count -eq $Textures.Count) {
                Send-BcProgress "Verifying cached BC textures | $Count / $($Textures.Count) files"
            }
        }
        foreach ($Texture in $Textures) { Set-BcTimestamp $Texture.SourceTimestamp $Texture.Destination }
    } catch {
        Write-Verbose "BC cache miss: $($_.Exception.Message)"
        return $false
    }
    Send-BcProgress "Cached BC textures ready | $($Textures.Count) / $($Textures.Count) files"
    return $true
}

$MapPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($MapFile)
if ([IO.Path]::GetExtension($MapPath) -ne '.gltf') { throw "Expected a .gltf map: $MapPath" }
$MapDirectory = [IO.Path]::GetDirectoryName($MapPath)
Assert-DirectoryPath $MapDirectory
Assert-RegularPath $MapPath

$CachePrefix = Join-Path $MapDirectory ".c2u-bc-$MapName"
$CachedManifest = "$CachePrefix.manifest.json"
$CachedIndex = "$CachePrefix.index.json"
$Sha256 = [Security.Cryptography.SHA256]::Create()
try {
    $LockId = [BitConverter]::ToString($Sha256.ComputeHash([Text.Encoding]::UTF8.GetBytes($MapDirectory.ToUpperInvariant()))).Replace('-', '')
} finally {
    $Sha256.Dispose()
}
$Lock = [Threading.Mutex]::new($false, "Local\C2U.MapBC.$LockId")
$LockHeld = $false
$MapStream = $null
$Staging = $null
try {
    try { $LockHeld = $Lock.WaitOne([TimeSpan]::FromMinutes(5)) }
    catch [Threading.AbandonedMutexException] { $LockHeld = $true }
    if (-not $LockHeld) { throw "Timed out waiting for the BC installer for $MapName." }

    # Keep the glTF stable on Windows throughout the install.
    Assert-RegularPath $MapPath
    $MapStream = [IO.File]::OpenRead($MapPath)
    $Reader = [IO.StreamReader]::new($MapStream, [Text.UTF8Encoding]::new($false, $true), $true, 4096, $true)
    try { $Gltf = ConvertFrom-Json -InputObject $Reader.ReadToEnd() }
    finally { $Reader.Dispose() }
    $ImageUris = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    if ($Gltf.PSObject.Properties['images']) {
        foreach ($Image in $Gltf.images) {
            if ($Image.PSObject.Properties['uri'] -and $Image.uri -is [string]) {
                [void]$ImageUris.Add($Image.uri)
            }
        }
    }

    if (Test-BcCache) { return }
    Assert-RegularPath $CachedManifest -AllowMissing
    Assert-RegularPath $CachedIndex -AllowMissing
    Add-Type -AssemblyName System.IO.Compression
    $Staging = Join-Path $MapDirectory ('.c2u-bc-' + [Guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($Staging)
    $ManifestPath = Join-Path $Staging 'manifest.json'
    $ArchivePath = Join-Path $Staging 'map.zip'
    $IndexPath = Join-Path $Staging 'index.json'
    $BaseUri = "https://c2u.gvqi.top/bccompress/maps/$MapName"
    Send-BcProgress "Checking BC texture manifest | $MapName"
    $null = Receive-BcFile "$BaseUri/manifest.json" $ManifestPath 1MB
    $Manifest = Read-BcManifest $ManifestPath
    if ((Receive-BcFile "$BaseUri/$($Manifest.file)" $ArchivePath $Manifest.size -Download) -ne $Manifest.size) {
        throw "Wrong BC ZIP length for $MapName."
    }
    Assert-FileHash $ArchivePath $Manifest.sha256

    $ArchiveStream = [IO.File]::OpenRead($ArchivePath)
    try {
        $Archive = [IO.Compression.ZipArchive]::new($ArchiveStream, [IO.Compression.ZipArchiveMode]::Read, $true)
        try {
            $Entries = [Collections.Generic.Dictionary[string, IO.Compression.ZipArchiveEntry]]::new([StringComparer]::OrdinalIgnoreCase)
            foreach ($Entry in $Archive.Entries) {
                Assert-RelativeTexturePath $Entry.FullName
                $UnixFileType = ($Entry.ExternalAttributes -shr 16) -band 0xF000
                if (($UnixFileType -ne 0 -and $UnixFileType -ne 0x8000) -or
                    ($Entry.ExternalAttributes -band 0x410) -or $Entries.ContainsKey($Entry.FullName)) {
                    throw "Unexpected or duplicate BC ZIP entry: $($Entry.FullName)"
                }
                $Entries.Add($Entry.FullName, $Entry)
            }
            if (-not $Entries.ContainsKey('index.json') -or $Entries['index.json'].FullName -cne 'index.json') {
                throw 'BC ZIP is missing index.json.'
            }
            Expand-BcEntry $Entries['index.json'] $IndexPath 16MB
            $Textures = @(Read-BcIndex $IndexPath)
            if ($Entries.Count -ne ($Textures.Count + 1)) { throw 'BC ZIP entries do not match the texture index.' }

            $Count = 0
            Send-BcProgress "Verifying BC textures | 0 / $($Textures.Count) files"
            foreach ($Texture in $Textures) {
                if (-not $Entries.ContainsKey($Texture.ArchivePath) -or
                    $Entries[$Texture.ArchivePath].FullName -cne $Texture.ArchivePath) {
                    throw "BC ZIP is missing $($Texture.ArchivePath)."
                }
                $StagedFile = Join-Path $Staging "$Count.dds"
                Expand-BcEntry $Entries[$Texture.ArchivePath] $StagedFile 128MB
                Assert-BcDds $StagedFile
                Assert-FileHash $StagedFile $Texture.DdsHash
                $Count++
                if (($Count % 32) -eq 0 -or $Count -eq $Textures.Count) {
                    Send-BcProgress "Verifying BC textures | $Count / $($Textures.Count) files"
                }
            }
        } finally {
            $Archive.Dispose()
        }
    } finally {
        $ArchiveStream.Dispose()
    }

    foreach ($Texture in $Textures) { $Texture.SourceTimestamp = Get-VerifiedSourceTimestamp $Texture }
    $Count = 0
    foreach ($Texture in $Textures) {
        $StagedFile = Join-Path $Staging "$Count.dds"
        Set-BcTimestamp $Texture.SourceTimestamp $StagedFile
        Publish-BcFile $StagedFile $Texture.Destination
        $Count++
        if (($Count % 32) -eq 0 -or $Count -eq $Textures.Count) {
            Send-BcProgress "Installing BC textures | $Count / $($Textures.Count) files"
        }
    }
    # Publish the manifest last and bind it to the verified local index.
    $IndexHash = (Get-FileHash -LiteralPath $IndexPath -Algorithm SHA256).Hash
    $Manifest | Add-Member -NotePropertyName indexSha256 -NotePropertyValue $IndexHash -Force
    [IO.File]::WriteAllText($ManifestPath, ($Manifest | ConvertTo-Json -Compress))
    Publish-BcFile $IndexPath $CachedIndex
    Publish-BcFile $ManifestPath $CachedManifest
    Send-BcProgress "BC textures ready | $Count / $($Textures.Count) files"
} finally {
    try {
        if ($MapStream) { $MapStream.Dispose() }
        if ($Staging -and [IO.Directory]::Exists($Staging)) { [IO.Directory]::Delete($Staging, $true) }
    } finally {
        if ($LockHeld) { $Lock.ReleaseMutex() }
        $Lock.Dispose()
    }
}
