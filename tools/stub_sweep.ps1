# stub_sweep.ps1 - close the loop between "the title branched to a guest function that
# codegen never registered" and the codegen config, one round at a time.
#
#   pwsh -NoProfile -ExecutionPolicy Bypass -File tools\stub_sweep.ps1
#   pwsh -NoProfile -ExecutionPolicy Bypass -File tools\stub_sweep.ps1 -MaxRounds 20
#
# Each round runs the built executable, and if the runtime reports
#   [FATAL] Call to invalid or unregistered function at guest address 0x…
# (system/function_dispatcher.cpp:37-40, the address is ctx.last_indirect_target) the round
# appends that address to project/bfbc/config/bfbc_stub_sweep.toml - which the manifest
# pulls in as a codegen include - together with the last thing the title did before it, as
# evidence. Then it rebuilds (which re-runs codegen) and runs again.
#
# A round that reports no such fatal, or one where the title is still alive after
# -RunSeconds seconds, ends the sweep: the first means the wall is now something else, the
# second means the title is running.
#
# Windows PowerShell 5.1 compatible (see build.ps1).

param(
    [int]$MaxRounds = 12,
    [int]$RunSeconds = 40,
    [int]$Jobs = 6
)

$ErrorActionPreference = 'Continue'
$ws = Split-Path -Parent $PSScriptRoot
$proj = Join-Path $ws 'project\bfbc'
$bin = Join-Path $proj 'out\build\win-amd64-release'
$exe = Join-Path $bin 'bfbc.exe'
$sweepPath = Join-Path $proj 'config\bfbc_stub_sweep.toml'

if (-not (Test-Path $exe)) { throw "stub_sweep: no $exe - build first" }
if (-not (Test-Path $sweepPath)) { throw "stub_sweep: no $sweepPath - it must exist to be included" }

function Get-NewestLog {
    Get-ChildItem (Join-Path $bin 'logs\*.log') -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime | Select-Object -Last 1
}

$seen = @{}
for ($round = 1; $round -le $MaxRounds; $round++) {
    "=== round $round ==="

    $proc = Start-Process -FilePath $exe -WorkingDirectory $bin -PassThru -WindowStyle Hidden -ArgumentList @(
        '--title.game_root', "`"$ws\extracted`"",
        '--app.user_root', "`"$bin\userdata`"",
        '--app.cache_root', "`"$bin\cache`"",
        '--log.level=trace',
        '--log_flush_interval', '0'
    )

    if (-not $proc.WaitForExit($RunSeconds * 1000)) {
        "round ${round}: still running after $RunSeconds seconds - the title is up, stopping the sweep"
        Stop-Process -Id $proc.Id -Force
        break
    }
    $code = 'unknown'
    try { $code = '0x{0:X8}' -f $proc.ExitCode } catch { }

    $log = Get-NewestLog
    if (-not $log) { "round ${round}: no log written - stopping"; break }
    $lines = @(Get-Content $log.FullName)

    $fatalLine = ''
    $fatalIndex = -1
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match 'Call to invalid or unregistered function at guest address (0x[0-9A-Fa-f]+)') {
            $fatalLine = $lines[$i]
            $fatalIndex = $i
            break
        }
    }

    if ($fatalIndex -lt 0) {
        "round ${round}: exit $code, no unregistered-function fatal - the wall moved, stopping"
        $lines | Select-Object -Last 8 | ForEach-Object { '  ' + $_.Substring(0, [Math]::Min(170, $_.Length)) }
        break
    }

    $addr = $matches[1]
    if ($seen.ContainsKey($addr)) {
        "round ${round}: $addr is already registered and was hit again - stopping"
        break
    }
    $seen[$addr] = $round

    # Evidence: what the title was doing when it took this branch. Kept in the config file so
    # the entry can be judged later without replaying the run.
    $context = ''
    for ($i = $fatalIndex - 1; $i -ge 0 -and $i -ge $fatalIndex - 25; $i--) {
        if ($lines[$i] -match 'bfbc file:|VFS resolved|bfbc import:|SetThreadName') {
            $context = $lines[$i] -replace '^\[[^\]]+\] \[[a-z]+\] \[[a-z]+\] \[t\d+\] ', ''
            break
        }
    }
    if ($context.Length -gt 160) { $context = $context.Substring(0, 160) }
    if (-not $context) { $context = "exit $code" }

    Add-Content -Path $sweepPath -Encoding ASCII -Value "# ${addr}: indirect branch target first seen in round $round. Before it: $context"
    Add-Content -Path $sweepPath -Encoding ASCII -Value "$addr = {}"
    "round ${round}: registering $addr (exit $code)"

    & (Join-Path $ws 'tools\build.ps1') -Jobs $Jobs 2>&1 |
        Select-String -Pattern 'Codegen summary|error C[0-9]+|error LNK|FAILED|Build succeeded' |
        Select-Object -First 8 | ForEach-Object { '  ' + $_.ToString() }
    if ($LASTEXITCODE) { "round ${round}: build reported exit $LASTEXITCODE - stopping"; break }
}

"=== sweep done: $($seen.Count) address(es) registered ==="
Get-Content $sweepPath | Select-String -Pattern '^0x' | ForEach-Object { '  ' + $_.ToString() }
