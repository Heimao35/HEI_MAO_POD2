param(
    [switch]$Foreground,
    [int]$WaitSeconds = 90
)

$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$Python = Join-Path $Root "venv\Scripts\python.exe"
$Server = Join-Path $Root "whisper_server.py"
$LogDir = Join-Path $Root "logs"
$PidFile = Join-Path $LogDir "whisper-sidecar.pid"
$LogFile = Join-Path $LogDir "whisper-server.log"
New-Item -ItemType Directory -Force $LogDir | Out-Null
New-Item -ItemType Directory -Force (Join-Path $Root "tmp") | Out-Null

# Defaults: local model, CUDA float16, Chinese
$env:WHISPER_MODEL = Join-Path $Root "models\faster-whisper-large-v3-turbo"
$env:WHISPER_DEVICE = "cuda"
$env:WHISPER_COMPUTE_TYPE = "float16"
$env:WHISPER_LANGUAGE = "zh"
$env:WHISPER_BEAM_SIZE = "5"
$env:WHISPER_VAD_FILTER = "1"
$env:WHISPER_HOST = "127.0.0.1"
$env:WHISPER_PORT = "9000"
$env:WHISPER_LOG = $LogFile
$env:WHISPER_PID_FILE = $PidFile
$env:HF_HOME = Join-Path $Root "hf-cache"
$env:TEMP = Join-Path $Root "tmp"
$env:TMP = Join-Path $Root "tmp"

# Default Chinese punctuation/Simplified-Chinese initial_prompt lives in
# whisper_server.py. To test without it, set $env:WHISPER_PROMPT = "off"
# before launching; to override it, set a custom prompt string here.

$HealthUrl = "http://127.0.0.1:$($env:WHISPER_PORT)/health"

function Test-Health {
    try {
        $r = Invoke-RestMethod -Uri $HealthUrl -TimeoutSec 2
        return ($r.status -eq "ok")
    } catch {
        return $false
    }
}

if (Test-Health) {
    Write-Host "Whisper sidecar already running: $HealthUrl"
    exit 0
}

if ($Foreground) {
    & $Python $Server
    exit $LASTEXITCODE
}

Remove-Item $PidFile -ErrorAction SilentlyContinue
$proc = Start-Process -FilePath $Python -ArgumentList "`"$Server`"" -WorkingDirectory $Root -WindowStyle Hidden -PassThru
Write-Host "Starting Whisper sidecar (launcher PID $($proc.Id))..."

$deadline = (Get-Date).AddSeconds($WaitSeconds)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 500
    if (Test-Health) {
        $sidecarPid = ""
        if (Test-Path $PidFile) {
            $sidecarPid = (Get-Content $PidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
        }
        if (-not $sidecarPid) { $sidecarPid = [string]$proc.Id }
        Write-Host "Whisper sidecar ready (PID $sidecarPid): $HealthUrl"
        exit 0
    }
}

Write-Host "Timed out waiting for Whisper sidecar. Log tail:"
if (Test-Path $LogFile) { Get-Content $LogFile -Tail 40 }
exit 1
