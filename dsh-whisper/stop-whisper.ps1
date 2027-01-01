$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$PidFile = Join-Path $Root "logs\whisper-sidecar.pid"
$ScriptPath = (Join-Path $Root "whisper_server.py")
$stopped = $false

function Stop-SidecarProcess([int]$procId) {
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if (-not $p) { return $false }
    if ($p.ProcessName -notmatch '^pythonw?$') { return $false }
    $wmi = Get-CimInstance Win32_Process -Filter "ProcessId=$procId" -ErrorAction SilentlyContinue
    if (-not $wmi) { return $false }
    if ($wmi.CommandLine -notmatch 'whisper_server\.py') { return $false }
    Stop-Process -Id $procId -Force
    Write-Host "Stopped Whisper sidecar (PID $procId)."
    return $true
}

if (Test-Path $PidFile) {
    $raw = Get-Content $PidFile -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($raw -match '^\d+$') {
        if (Stop-SidecarProcess ([int]$raw)) { $stopped = $true }
    }
    Remove-Item $PidFile -ErrorAction SilentlyContinue
}

if (-not $stopped) {
    $procs = Get-CimInstance Win32_Process -Filter "Name='pythonw.exe' OR Name='python.exe'" -ErrorAction SilentlyContinue
    foreach ($w in $procs) {
        if (-not $w.CommandLine) { continue }
        if ($w.CommandLine -notmatch 'whisper_server\.py') { continue }
        if ($w.CommandLine -like "*$ScriptPath*" -or $w.CommandLine -like "*$Root*") {
            Stop-Process -Id ([int]$w.ProcessId) -Force
            Write-Host "Stopped Whisper sidecar (PID $($w.ProcessId))."
            $stopped = $true
        }
    }
}

if (-not $stopped) {
    Write-Host "Whisper sidecar is not running."
}
