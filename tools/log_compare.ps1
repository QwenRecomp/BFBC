<#
log_compare.ps1 - one health profile per game log, printed side by side.

Why this exists: every question about a run ("did it reach the level", "is it still 30 fps",
"did the picture settings hold", "did the runtime decide to repair something") is answered by
grepping a game log, and the same handful of greps is rewritten every time. Two runs are only
comparable when the same metrics come out of both, so they live here instead of in shell history.

What it reads (patterns taken from the emitter wording, never from a guess):

  runtime log   project/<slug>/out/build/<preset>/logs/bfbc_<n>.log   both formats:
                "2026-11-15 00:00:18.036 W gpu t02172 ..."          (0.11, 0.12)
                "[2026-11-12 18:05:26.525] [warning] [krnl] ..."    (0.10)
  perf probe    our own guest hook on VdSwap prints
                "bfbc perf: <n> frames in <ms> ms = <f> fps"        (needs BFBC_FPS=1)
                and in the same line "gap between submissions: min N ms, mean N ms, max N ms",
                which is what the pacing rows below come from. A run without BFBC_FPS=1 has no
                fps or pacing rows at all - that is a missing measurement, not a healthy number.

Usage:
  & tools\log_compare.ps1 project\bfbc\out\build\win-amd64-release\logs\bfbc_297.log,...
  & tools\log_compare.ps1 <log> -Marker 'sp_08'      # add your own marker name
  & tools\log_compare.ps1 <log> -ShowSamples         # print the first line of every metric
#>

param(
    [Parameter(Mandatory = $true, Position = 0)][string[]]$Logs,
    [string[]]$Marker = @(),          # extra substrings to report a first-hit time for
    [switch]$ShowSamples
)

$ErrorActionPreference = 'Continue'

function Parse-Timestamp([string]$line) {
    # Two log layouts, one regex each. Anything else returns $null and the line is counted but not timed.
    $m = [regex]::Match($line, '^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})')
    if ($m.Success) { return [datetime]::ParseExact($m.Groups[1].Value, 'yyyy-MM-dd HH:mm:ss.fff', $null) }
    $m = [regex]::Match($line, '^\[(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\]')
    if ($m.Success) { return [datetime]::ParseExact($m.Groups[1].Value, 'yyyy-MM-dd HH:mm:ss.fff', $null) }
    return $null
}

function Profile-Log([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { return $null }
    $r = [ordered]@{}
    $r.file = Split-Path -Leaf $path
    $lines = [System.IO.File]::ReadLines($path)

    $t0 = $null; $tEnd = $null
    $count = 0
    $level = $null; $pathData = $null
    $perf = New-Object System.Collections.Generic.List[double]
    # Frame pacing comes from the same probe line: "gap between submissions: min N ms, mean N ms, max N ms".
    # A loading stall is not pacing, so gaps are only kept once the level has finished loading.
    $gaps = New-Object System.Collections.Generic.List[object]
    $levelStamp = $null
    $errHist = @{}
    $sample = @{}
    # 'lines' is deliberately not a key here: the line count is the $count variable, and a
    # zeroed key with the same name would overwrite it when the counters are copied out.
    $counters = [ordered]@{
        'level archives'          = 0
        'pathdata opens'          = 0
        'guard-page repairs'      = 0
        'MSAA emulation marker'   = 0
        'readback lines'          = 0
        'perf windows'            = 0
        'error-level lines'       = 0
        'Call to invalid'         = 0
        'unknown setting'         = 0
        'stale protection fixes'  = 0
        'indirect buffer failed'  = 0
        'thread still running'    = 0
        'guest faults logged'     = 0
        'heap-corruption exits'   = 0
        'title shutdown'          = 0
    }
    $markers = @{}

    foreach ($line in $lines) {
        $count++
        $ts = Parse-Timestamp $line
        if ($ts) { if (-not $t0) { $t0 = $ts }; $tEnd = $ts }
        $rel = if ($ts -and $t0) { [int]($ts - $t0).TotalMilliseconds } else { $null }

        # The counters are keyed on the exact wording the emitters use.
        if ($line -match '\\levels\\[^\\]+\\level-\d+\.fbrb') {
            $counters['level archives']++
            if ($null -eq $level) { $level = $rel; $levelStamp = $ts; $sample['level archives'] = $line.Trim() }
        }
        if ($line -match 'PathData\.hpd') {
            $counters['pathdata opens']++
            if ($null -eq $pathData) { $pathData = $rel; $sample['pathdata opens'] = $line.Trim() }
        }
        if ($line -match 'is a no-access page with a readable writable stack') { $counters['guard-page repairs']++ }
        if ($line -match '2x MSAA is not supported') { $counters['MSAA emulation marker']++; $sample['MSAA emulation marker'] = $line.Trim() }
        if ($line -match 'readback') { $counters['readback lines']++ }
        if ($line -match 'bfbc perf: \d+ frames in \d+ ms = ([0-9.]+) fps') {
            $counters['perf windows']++
            if ($rel -gt 15000) { $perf.Add([double]$matches[1]) }   # skip the loading burst
            $g = [regex]::Match($line, 'gap between submissions: min (\d+) ms, mean (\d+) ms, max (\d+) ms')
            if ($g.Success -and $levelStamp -and $ts -and $ts -gt $levelStamp.AddSeconds(20)) {
                $gaps.Add([pscustomobject]@{
                    min  = [int]$g.Groups[1].Value
                    mean = [int]$g.Groups[2].Value
                    max  = [int]$g.Groups[3].Value
                })
            }
        }
        $m = [regex]::Match($line, '^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} E ([a-z]+)')
        if ($m.Success) {
            $counters['error-level lines']++
            $c = $m.Groups[1].Value
            if (-not $errHist.ContainsKey($c)) { $errHist[$c] = 0 }
            $errHist[$c]++
        }
        if ($line -match 'Call to invalid') { $counters['Call to invalid']++ }
        if ($line -match "unknown setting '") { $counters['unknown setting']++; $sample['unknown setting'] = $line.Trim() }
        if ($line -match 'Recovered stale') { $counters['stale protection fixes']++ }
        if ($line -match 'indirect buffer failed') { $counters['indirect buffer failed']++ }
        if ($line -match 'still running after \d+ ms') { $counters['thread still running']++ }
        if ($line -match 'bfbc fault: exception 0x') { $counters['guest faults logged']++ }
        if ($line -match '0xC0000374') { $counters['heap-corruption exits']++ }
        if ($line -match 'VdShutdownEngines') { $counters['title shutdown']++ }
        foreach ($mk in $Marker) {
            if (-not $markers.ContainsKey($mk) -and $line -match [regex]::Escape($mk)) {
                $markers[$mk] = $rel
                $sample["marker $mk"] = $line.Trim()
            }
        }
    }

    $r.lines = $count
    $r.window_s = if ($t0 -and $tEnd) { [Math]::Round(($tEnd - $t0).TotalSeconds, 1) } else { 'n/a' }
    $r.level_ms = if ($null -ne $level) { $level } else { 'never' }
    $r.pathdata_ms = if ($null -ne $pathData) { $pathData } else { 'never' }
    foreach ($k in $counters.Keys) { $r.$k = $counters[$k] }
    if ($perf.Count) {
        $sorted = @($perf | Sort-Object)
        $r.'fps windows' = $perf.Count
        $r.'fps min' = [Math]::Round($sorted[0], 1)
        $r.'fps mean' = [Math]::Round(($perf | Measure-Object -Average).Average, 1)
        $r.'fps median' = [Math]::Round($sorted[[int][Math]::Floor($sorted.Count / 2)], 1)
        $r.'fps max' = [Math]::Round($sorted[-1], 1)
    } else {
        $r.'fps windows' = 0; $r.'fps min' = '-'; $r.'fps mean' = '-'; $r.'fps median' = '-'; $r.'fps max' = '-'
    }
    if ($gaps.Count) {
        # A short gap list is the difference between "30 fps" and "30 fps that feels like it".
        $r.'pacing windows' = $gaps.Count
        $r.'gap mean avg ms' = [Math]::Round(($gaps.mean | Measure-Object -Average).Average, 1)
        $r.'gap worst ms' = ($gaps.max | Measure-Object -Maximum).Maximum
        $r.'gap windows over 40ms' = @($gaps | Where-Object { $_.max -ge 40 }).Count
    } else {
        $r.'pacing windows' = 0; $r.'gap mean avg ms' = '-'; $r.'gap worst ms' = '-'; $r.'gap windows over 40ms' = '-'
    }
    $r.'error categories' = if ($errHist.Count) { (($errHist.GetEnumerator() | Sort-Object Value -Descending) | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join ',' } else { 'none' }
    foreach ($mk in $Marker) { $r."marker $mk" = if ($markers.ContainsKey($mk)) { $markers[$mk] } else { 'not seen' } }
    $r._sample = $sample
    return [pscustomobject]$r
}

$profiles = @()
foreach ($l in $Logs) {
    $p = Profile-Log $l
    if (-not $p) { Write-Warning "no such log: $l"; continue }
    $profiles += $p
}
if (-not $profiles.Count) { throw 'nothing to profile' }

# Rows are the metrics, columns the logs: that is the shape a comparison is read in.
$fields = @('file','lines','window_s','level_ms','pathdata_ms','fps windows','fps min','fps mean','fps median','fps max',
            'pacing windows','gap mean avg ms','gap worst ms','gap windows over 40ms',
            'level archives','pathdata opens','guard-page repairs','MSAA emulation marker','readback lines',
            'Call to invalid','unknown setting','error-level lines','error categories','stale protection fixes',
            'indirect buffer failed','thread still running','guest faults logged','heap-corruption exits',
            'title shutdown')
foreach ($mk in $Marker) { $fields += "marker $mk" }

$rows = foreach ($f in $fields) {
    $o = [ordered]@{ metric = $f }
    for ($i = 0; $i -lt $profiles.Count; $i++) { $o["run$($i+1)"] = $profiles[$i].($f) }
    [pscustomobject]$o
}
$rows | Format-Table -AutoSize -Wrap

if ($ShowSamples) {
    foreach ($p in $profiles) {
        "=== samples: $($p.file) ==="
        foreach ($k in $p._sample.Keys) { "  [$k] " + $p._sample[$k] }
    }
}
