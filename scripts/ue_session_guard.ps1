# The viewer and GPU automation both load a complete map into memory.
$C2UUnrealMutex = [System.Threading.Mutex]::new($false, 'Local\C2URendererStartup')
try {
    $C2UUnrealLockHeld = $C2UUnrealMutex.WaitOne(0)
} catch [System.Threading.AbandonedMutexException] {
    $C2UUnrealLockHeld = $true
}
if (-not $C2UUnrealLockHeld) {
    $C2UUnrealMutex.Dispose()
    throw 'A C2U viewer launch or UE test is already in progress.'
}
try {
    $C2UEditors = Get-CimInstance Win32_Process -Filter "Name = 'UnrealEditor.exe' OR Name = 'UnrealEditor-Cmd.exe'" -ErrorAction Stop
    if ($C2UEditors | Where-Object { $_.CommandLine -match '(?i)(?:^|\s)-game(?:\s|$)' -or $_.CommandLine -like '*C2URenderer.uproject*' }) {
        throw 'Close the Unreal viewer or C2U editor before launching or running the C2U tests.'
    }
} catch {
    $C2UUnrealMutex.ReleaseMutex()
    $C2UUnrealMutex.Dispose()
    throw
}
