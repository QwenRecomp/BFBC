# tools/playtest.ps1 - run the game from a scripted gamepad session and report how far it got.
#
# This is the replay half of tools/gamepad_record.ps1. The game is started with --hid.drivers=xinput,sdl3, which
# puts the runtime's XInput driver first in its priority list; that driver loads "xinput1_4.dll" from the
# executable's directory by name (0.11: refs\rexglue-src\src\hid\xinput\xinput_input_driver.cpp:59-71; 0.10 had
# the same code in src\input\xinput\xinput_input_driver.cpp:92 under the option name --input_backend=xinput).
# We put our own implementation of that name there for the duration of one run and remove it afterwards, so
# ordinary play keeps using the real pad and SDL. From 0.11 that driver also polls for controllers on its own
# thread, which is why the shim is locked internally - see the note at the top of
# project\bfbc\src\input_shim\xinput_shim.cpp.
#
# Usage:
#   pwsh -File tools\playtest.ps1 -Script project\bfbc\input_sessions\boot_to_level_start.session.txt
#   pwsh -File tools\playtest.ps1 -Script <file> -Seconds 240 -Tag run2 -CompareLog <game log>
#   pwsh -File tools\playtest.ps1 -Script <file> -ExtraArg @('--mnk_mode')      # extra cvars
#   pwsh -File tools\playtest.ps1 -Script <file> -FreshCache                    # start cold, see below
#
# -FreshCache points --cache_root at a throwaway directory under out\test-cache instead of the build's own
# cache. That is not about disk space: with the shader storage present the runtime re-creates every pipeline
# variant it has ever seen before the title runs a single instruction - measured 6797 pipelines in 175413 ms,
# which is 175 of the 182 seconds this title spends starting (logs/bfbc_164.log, REPORT.md E76). Starting cold
# brings that down to 6.5 s and turns a 245 s scripted run from 29 s of level play into 205 s of it. The
# player's own warm cache is deliberately left alone, because the runtime's help text for store_shaders says the
# storage exists "to avoid runtime spikes and freezes when playing the game not for the first time" - a trade
# the player should choose, not a test harness.
#
# The session file may contain "wait_log <pattern>" barriers: the shim holds the pad until the runtime log
# (whose directory it is told through BFBC_GAME_LOG_DIR) shows the title reaching that point, and the times
# after it count from there. That is what makes a scripted run follow the game instead of a clock.

param(
  [Parameter(Mandatory = $true)][string]$Script,
  [int]$Seconds = 240,
  [string]$Tag = (Get-Date -Format 'yyyyMMdd-HHmmss'),
  [string]$CompareLog = '',
  [string[]]$ExtraArg = @(),
  [string]$CacheRoot = '',
  [switch]$KeepShim,
  [switch]$FreshCache
)

$ErrorActionPreference = 'Stop'
$ws = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $ws 'project\bfbc\out\build\win-amd64-release'
$exe = Join-Path $bin 'bfbc.exe'
$shimBuilt = Join-Path $bin 'input_shim\xinput1_4.dll'
$shimHere = Join-Path $bin 'xinput1_4.dll'
$logDir = Join-Path $bin 'logs'
$outDir = Join-Path $ws 'out\input'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

# What a run did, counted from the game's own log. Reads of 131072 bytes are the streaming the title does
# while it loads a level, so the count is a milestone; the FATAL line is where an incomplete recompile stops.
function Get-RunStats([string]$path) {
  $fatal = ''
  $hit = Select-String -Path $path -Pattern 'Call to invalid or unregistered function at guest address 0x([0-9A-Fa-f]{8})' |
         Select-Object -Last 1
  if ($hit) { $fatal = '0x' + $hit.Matches[0].Groups[1].Value }
  [pscustomobject]@{
    reads  = @(Select-String -Path $path -Pattern 'NtReadFile handle=.* r9=0x00020000').Count
    opens  = @(Select-String -Path $path -Pattern 'NtCreateFile').Count
    fatal  = $fatal
    device = @(Select-String -Path $path -Pattern 'New controller connected').Count
    ended  = @(Select-String -Path $path -Pattern 'Title terminated').Count
  }
}

if (Get-Process bfbc -ErrorAction SilentlyContinue) {
  Write-Output 'REFUSED: bfbc is running (you are playing). Close it or run me later.'
  exit 1
}
foreach ($need in @(,@($exe, $shimBuilt, $Script))) {
  if (-not (Test-Path $need)) { Write-Output "missing: $need"; exit 1 }
}
$scriptPath = (Resolve-Path $Script).Path
Write-Output ("session: $scriptPath  lines=" + @(Get-Content $scriptPath | Where-Object { $_ -and $_ -notmatch '^\s*#' }).Count)

$traceLog = Join-Path $outDir "$Tag.shimtrace.txt"
if (Test-Path $traceLog) { Remove-Item $traceLog -Force }
$logBefore = @(Get-ChildItem (Join-Path $logDir '*.log') -ErrorAction SilentlyContinue).Count

# Clear any leftover from an earlier run before staging a new one: a stand-in xinput1_4.dll in this directory is
# picked up by the runtime's xinput backend *and* by SDL's XInput backend, so a leak would corrupt both this test
# and the player's own double-click.
if (Test-Path $shimHere) { Remove-Item $shimHere -Force -ErrorAction SilentlyContinue }
Copy-Item $shimBuilt $shimHere -Force
$env:BFBC_INPUT_SCRIPT = $scriptPath
$env:BFBC_GAME_LOG_DIR = $logDir
$env:BFBC_RUMBLE_LOG = $traceLog

# The cache root is what decides whether the title starts warm (the pipeline storage is re-created first) or
# cold. -FreshCache gives every run its own empty one under out\test-cache and never touches the cache the
# player double-clicks into.
# Note the local is called $cacheRootPath, not $cacheRoot: PowerShell variable names are case-INSENSITIVE, so
# a local $cacheRoot is the same variable as the -CacheRoot parameter. Assigning the default to it before the
# option is read silently destroys the caller's value and every "warm" measurement then runs against the
# player's own cache while reporting that it used another one.
$cacheRootPath = Join-Path $bin 'cache'
if ($FreshCache) {
  $cacheRootPath = Join-Path $ws ('out\test-cache\' + $Tag)
  if (Test-Path $cacheRootPath) { Remove-Item $cacheRootPath -Recurse -Force -ErrorAction SilentlyContinue }
  New-Item -ItemType Directory -Force -Path $cacheRootPath | Out-Null
}
if ($CacheRoot) {
  # An explicit root that is deliberately NOT wiped: this is how a warm pipeline storage is measured.
  # -FreshCache makes a run cold and never reuses anything, so "how long does it take to re-create the
  # pipelines it already stored" cannot be measured with it. Relative paths resolve against the workspace,
  # so the cache the player double-clicks into is still never the thing under test.
  $cacheRootPath = if ([System.IO.Path]::IsPathRooted($CacheRoot)) { $CacheRoot } else { Join-Path $ws $CacheRoot }
  New-Item -ItemType Directory -Force -Path $cacheRootPath | Out-Null
}
# The cache root decides whether the run starts warm or cold, so a run that was meant to measure one and got
# another is not just slower - it is a different measurement. Print what was actually passed, and how big the
# pipeline storage in it is ((size - 12) / 72 = stored pipeline descriptions).
$stored = Join-Path $cacheRootPath 'shaders\shareable'
$descCount = 0
if (Test-Path $stored) {
  foreach ($f in (Get-ChildItem $stored -Filter '*.xpso' -ErrorAction SilentlyContinue)) {
    $descCount += [math]::Floor(($f.Length - 12) / 72)
  }
}
Write-Output ("cache root: " + $cacheRootPath + " (pipeline descriptions present: " + $descCount + ")")

$started = Get-Date
try {
  # Option names are the current scoped ones. Since 0.11 the old flat names are still read as aliases but
  # every use logs a warning, and a name that is not a setting at all stops startup instead of being
  # ignored - input_backend in particular has no alias (the replacement is hid.drivers), so a script that
  # still passed it would produce a run that exits at once and looks like a game problem
  # (docs:reference/cvars.md:575-587, docs:app/settings.md:147-158).
  $argv = @('--hid.drivers=xinput,sdl3', '--title.game_root', (Join-Path $ws 'extracted'),
            '--app.user_root', (Join-Path $bin 'userdata'), '--app.cache_root', $cacheRootPath) + $ExtraArg
  # Not Start-Process: that goes through the Windows shell, and the shell is where the "publisher could not
  # be verified / Run" check lives. Here that prompt appears for an executable that carries no mark of the web
  # (the build script clears it), so unblocking cannot answer it - the answer is not to go through the shell.
  # CreateProcess starts the same binary with no dialog, which is what makes a scripted run unattended.
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $exe
  $psi.WorkingDirectory = $bin
  $psi.UseShellExecute = $false
  $psi.Arguments = (($argv | ForEach-Object { if ($_ -match '\s') { '"' + $_.Replace('"', '\"') + '"' } else { $_ } }) -join ' ')
  $proc = [System.Diagnostics.Process]::Start($psi)
  Write-Output ("started pid=" + $proc.Id + " (scripted input) args: " + ($argv -join ' '))
  $deadline = $started.AddSeconds($Seconds)
  while (-not $proc.HasExited -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 500 }
  if (-not $proc.HasExited) {
    Write-Output "still running after $Seconds s - stopping it"
    Stop-Process -Id $proc.Id -Force
    $proc.WaitForExit()
  }
  Write-Output ("exit code: " + ('0x{0:X}' -f $proc.ExitCode) + "  ran " + [int]((Get-Date) - $started).TotalSeconds + "s")
} finally {
  if (-not $KeepShim) {
    # Deleting it can fail for a moment after the title crashes, while the loader still holds the file. It matters
    # far more than it looks: SDL's XInput backend *also* loads xinput1_4.dll from the executable's directory, so
    # a leftover replay shim answers for the player's own gamepad on their next double-click and the pad simply
    # appears dead - which is what happened after the last test run. Retry briefly, then say so loudly instead of
    # leaving it for a person at the couch to discover.
    for ($try = 0; $try -lt 20; $try++) {
      Remove-Item $shimHere -Force -ErrorAction SilentlyContinue
      if (-not (Test-Path $shimHere)) { break }
      Start-Sleep -Milliseconds 250
    }
  }
  Remove-Item Env:\BFBC_INPUT_SCRIPT, Env:\BFBC_GAME_LOG_DIR, Env:\BFBC_RUMBLE_LOG -ErrorAction SilentlyContinue
  if (Test-Path $shimHere) {
    Write-Output 'LEAKED: xinput1_4.dll is still beside bfbc.exe - delete it before playing, a real gamepad will not work while it is there'
  } else {
    Write-Output 'shim removed: True'
  }
}

$logs = Get-ChildItem (Join-Path $logDir '*.log') -ErrorAction SilentlyContinue | Sort-Object LastWriteTime
if (@($logs).Count -le $logBefore) { Write-Output 'no new game log was written'; exit 1 }
$gameLog = $logs[-1]
Write-Output ("game log: " + $gameLog.FullName)
$run = Get-RunStats $gameLog.FullName
Write-Output ("scripted run: reads=" + $run.reads + " opens=" + $run.opens + " wall=" + $(if ($run.fatal) { $run.fatal } else { 'none' }) + " controller-granted=" + $run.device + " title-terminated=" + $run.ended)

if ($CompareLog -and (Test-Path $CompareLog)) {
  $base = Get-RunStats $CompareLog
  Write-Output ("recorded run:   reads=" + $base.reads + " opens=" + $base.opens + " wall=" + $(if ($base.fatal) { $base.fatal } else { 'none' }))
  $tol = [Math]::Max(20, [int](0.02 * [Math]::Max(1, $base.reads)))
  $delta = [int]$run.reads - [int]$base.reads
  Write-Output ("difference: " + $delta + " reads (tolerance " + $tol + ") -> " +
    $(if ([Math]::Abs($delta) -le $tol) { 'the replay follows the recorded session' } else { 'the replay does NOT follow the recorded session' }))
}
if (Test-Path $traceLog) {
  $tl = @(Get-Content $traceLog)
  Write-Output ("shim trace: " + $tl.Count + " lines - barriers and the title's own reaction:")
  $tl | Select-Object -First 14 | ForEach-Object { "  $_" }
  # The session file and the shim have to agree about how many events exist. A line the shim cannot parse is
  # a silent no-op, and that is how a run in which no press was ever delivered looked like a game that
  # ignored input. Counting the same lines both ways turns it into a two-second check.
  $expected = 0
  foreach ($line in (Get-Content $scriptPath)) {
    if (-not $line.Trim() -or $line -match '^\s*#') { continue }
    if ($line -match '^\s*(\d+\s+)?every\s+(\d+)\s+(\d+)\s+\S') { $expected += 2 * [int]$Matches[3]; continue }
    if ($line -match '^\s*(wait_log\b|every\b|\d+\s)') { $expected += 1 }
  }
  $loaded = -1
  foreach ($l in $tl) { if ($l -match 'script loaded events=(\d+)') { $loaded = [int]$Matches[1]; break } }
  Write-Output ("events: session implies " + $expected + ", shim loaded " + $loaded + $(
    if ($expected -eq $loaded) { ' - agreement' } else { ' - MISMATCH: the shim parsed fewer events than the session defines' }))
}
Write-Output ("artifacts: $outDir\$Tag.*")
