# run.ps1 - launch the recompiled game with the paths this workspace uses, watch it
# for a fixed number of seconds, then stop it and show what it logged.
#
#   . tools\run.ps1 -Seconds 45                              # dot-source so -ExtraArgs can be an array
#   . tools\run.ps1 -Seconds 45 -ExtraArgs @('--log_verbose')
#   . tools\run.ps1 -Keep                                    # leave it running, print the pid
#
# Cvars are "--name value" pairs, never "--name=value" (see below).  Bool cvars are
# passed bare.
#
# Start-Process from a scripted (sandboxed) shell sometimes hangs the caller while the
# GUI child is alive.  For a one-off manual launch, detach it and read the log:
#   cmd /c start "" "<bin>\bfbc.exe" --game_data_root "<ws>\extracted"
#
# Scratch data stays under <project>/out/ so nothing is written next to the game tree
# or inside generated/.  ($Args is a PowerShell automatic variable, so the extra-cvar
# parameter is deliberately named -ExtraArgs.)

param(
    [string]$Project = 'project\bfbc',
    [string]$Preset = 'win-amd64-release',
    [string]$Exe = 'bfbc.exe',
    [int]$Seconds = 30,                 # stop the process after this long (0 = wait forever)
    [switch]$Keep,                      # leave it running; print its pid instead
    [string[]]$ExtraArgs = @()          # extra cvars, e.g. --gpu_backend=vulkan
)

$ErrorActionPreference = 'Continue'
$ws = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'vs-env.ps1')   # MSVC runtime DLLs (MSVCP140/VCRUNTIME140) come from VS

$bin = Join-Path (Join-Path $ws $Project) "out\build\$Preset"
$exePath = Join-Path $bin $Exe
if (-not (Test-Path $exePath)) { throw "run.ps1: $exePath not built yet (run tools/build.ps1 first)" }

# The runtime has no baked-in game path: PPCImageConfig carries code ranges only, so
# the roots come from cvars on the command line.  Cvars are consumed as
# "--name value" PAIRS - "--name=value" is not taken as a value, so the app starts
# with no game root and dies shortly after "Function table initialized" (or, when it
# restarts itself, with "--game_data_root was not provided").
$argsList = @(
    '--title.game_root', (Join-Path $ws 'extracted'),
    '--app.user_root', (Join-Path $bin 'userdata'),
    '--app.cache_root',     (Join-Path $bin 'cache')
) + $ExtraArgs

New-Item -ItemType Directory -Force -Path (Join-Path $bin 'userdata') | Out-Null
"launch: $exePath"
"args:   $($argsList -join ' ')"
$p = Start-Process -FilePath $exePath -ArgumentList $argsList -WorkingDirectory $bin -PassThru
if (-not $p) { throw 'Start-Process returned no process' }
"pid=$($p.Id) (waiting up to ${Seconds}s)"

if ($Keep) { "pid=$($p.Id) left running"; exit 0 }

# The shell that runs this is Windows PowerShell 5.1 (Desktop edition), not
# PowerShell 7 - even though the executable is called pwsh.  Stay 5.1-safe:
# no Process.Kill(bool), no -AsByteStream, no && / || operators.
$deadline = (Get-Date).AddSeconds([Math]::Max($Seconds, 1))
while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
    Start-Sleep -Milliseconds 500
    $p.Refresh()
}
if (-not $p.HasExited) {
    "still running after ${Seconds}s - stopping pid=$($p.Id)"
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
} else {
    try { "exited on its own with code 0x{0:X8} ({0})" -f [int]$p.ExitCode }
    catch { "exited on its own (exit code unavailable: $($_.Exception.Message))" }
}

# Only the runtime's own log dir is inspected.  The build tree holds GB-sized
# files (PCHs, objects, shader caches) and a broad -Recurse scan plus
# 'Get-Content -Tail' over a huge match can hang for minutes - that cost one run.
$logDir = Join-Path $bin 'logs'
if (-not (Test-Path $logDir)) {
    "no log directory at $logDir - the process died before logging initialised"
    exit 1
}
"--- logs in $logDir ---"
Get-ChildItem $logDir -Filter '*.log' | Sort-Object LastWriteTime |
    Select-Object -Last 3 | ForEach-Object { "$($_.Name)  $($_.Length) B  $($_.LastWriteTime)" }
$latest = Get-ChildItem $logDir -Filter '*.log' | Sort-Object LastWriteTime | Select-Object -Last 1
if ($latest) {
    "--- tail: $($latest.Name) ---"
    Get-Content $latest.FullName -Tail 60
}
