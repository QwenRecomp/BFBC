<#
.Assembles the handoff set - the files another person needs, given their own game tree and their own
copy of the ReXGlue SDK, to produce a working executable from this project.
It copies rather than archives so the result can be opened and inspected, and it writes a manifest
(path, size, SHA-256) plus VERSIONS.txt so the version every file was produced with travels with it.
Nothing is invented here: the required list is the set the build and the runtime actually read, and a
missing entry is reported instead of quietly skipped.
#>
param(
    [string]$Out = 'out/handoff',
    [string]$Doc = '',                 # file to ship as README.md (the instructions a builder needs)
    [switch]$IncludeGenerated,   # 190 MB of decompiled C++; normally regenerate instead of shipping
    [switch]$WithAnalysisTools,  # coverage/screenshot/launcher helpers: a release set leaves them out
    [switch]$KeepConfigComments, # ship tool-written config files verbatim, with their evidence comments
    [switch]$WithReport,         # the findings log: useful to a reader, not needed to build
    [switch]$Clean               # remove an existing $Out first
)
$ErrorActionPreference = 'Stop'
$ws = (Get-Location).Path

# What the build reads (bfbc_manifest.toml -> config/*.toml -> generated/), what CMake reads
# (CMakeLists.txt -> CMakePresets.json, src/** including the headers those .cpp files include),
# what the runtime reads (<exe_dir>/bfbc.toml, staged from config/bfbc.toml), and what the tools
# use. This list is derived from those reads, not from a guess - and the check that it is complete
# is building the produced set in a clean directory, not reading the list.
$required = @(
    'project/bfbc/bfbc_manifest.toml',
    'project/bfbc/CMakeLists.txt',
    'project/bfbc/CMakePresets.json',
    'project/bfbc/config/bfbc.toml',
    'project/bfbc/config/bfbc_overrides.toml',
    'project/bfbc/config/bfbc_stub_sweep.toml',
    'project/bfbc/src/main.cpp',
    'project/bfbc/src/bfbc_app.h',
    'project/bfbc/src/bfbc_log.h',
    'project/bfbc/src/bfbc_compat_hooks.h',
    'project/bfbc/src/bfbc_compat_hooks.cpp',
    'project/bfbc/src/bfbc_fault_report.h',
    'project/bfbc/src/bfbc_fault_report.cpp',
    'project/bfbc/src/input_shim/xinput_shim.cpp',
    'project/bfbc/src/input_shim/xinput1_4.def',
    'tools/build.ps1',
    'tools/vs-env.ps1',
    'tools/vs.cmd',
    'tools/run.ps1',
    'tools/playtest.ps1',
    'tools/gamepad_record.ps1',
    'tools/log_compare.ps1',
    'tools/stub_sweep.ps1',          # writes config/bfbc_stub_sweep.toml: its annotated source
    'tools/package_handoff.ps1'
)
# Analysis helpers a reader may want but a build does not need.
$optionalTools = @(
    'tools/coverage_scan.ps1',
    'tools/coverage_fixpoint.ps1',
    'tools/screenshot.ps1',
    'tools/compare_frames.ps1',
    'tools/capture_on_event.ps1',
    'tools/bfbc_launcher.ps1'
)
# The findings log travels only when asked for: it is the reasoning behind this project, and it is
# ~200 KB of prose. A reader building the game does not need it; a reader judging the project does.
$optionalDocs = @($Doc, $(if ($WithReport) { 'REPORT.md' } else { $null }))
# Recorded input for the scripted test runs. Needed only to repeat the automated play sessions.
$forTesting = @(Get-ChildItem 'project/bfbc/input_sessions' -Filter '*.session.txt' -ErrorAction SilentlyContinue |
                ForEach-Object { $_.FullName.Substring($ws.Length + 1) })

$missing = @($required + $forTesting + ($optionalDocs | Where-Object { $_ }) | Where-Object { -not (Test-Path $_) })
if ($missing.Count) {
    Write-Output "MISSING - these are named as required but are not present:"
    $missing | ForEach-Object { "   $_" }
    exit 1
}

$outRoot = Join-Path $ws $Out
if ((Test-Path $outRoot) -and $Clean) { Remove-Item $outRoot -Recurse -Force }
New-Item -ItemType Directory -Path $outRoot -Force | Out-Null

function Copy-Tree([string]$rel) {
    $src = Join-Path $ws $rel
    $dst = Join-Path $outRoot $rel
    New-Item -ItemType Directory -Path (Split-Path $dst) -Force | Out-Null
    if (Test-Path $src -PathType Container) { Copy-Item $src $dst -Recurse -Force } else { Copy-Item $src $dst -Force }
}

# Config files that a tool wrote rather than a person: their comments are evidence for whoever
# maintains the project (which round first produced an entry, what the title was doing at the time),
# and they are most of the bytes. The shipped copy keeps the entries and drops that apparatus, which
# is a presentation change only - verified by counting entries on both sides, and refused if anything
# in the file looks like an entry hiding inside a comment. -KeepConfigComments ships it verbatim.
$generatedConfigs = @('project/bfbc/config/bfbc_stub_sweep.toml')

function Get-CommentlessToml([string]$rel) {
    $lines = Get-Content -LiteralPath (Join-Path $ws $rel)
    $kept = New-Object System.Collections.Generic.List[string]
    $entries = 0; $hidden = 0; $triple = 0
    foreach ($line in $lines) {
        if ($line.Contains('"""')) { $triple++ }
        # A '#' only starts a comment outside a quoted string, so scan character by character and
        # remember whether a string is open. Substring-to-'#' is wrong the first time a path or a
        # log line inside a value contains one.
        $quote = $null; $cut = -1
        for ($i = 0; $i -lt $line.Length; $i++) {
            $c = $line[$i]
            if ($quote) {
                if ($c -eq '\') { $i++ }
                elseif ($c -eq $quote) { $quote = $null }
            }
            elseif ($c -eq '"' -or $c -eq "'") { $quote = $c }
            elseif ($c -eq '#') { $cut = $i; break }
        }
        $text = if ($cut -ge 0) { $line.Substring(0, $cut).TrimEnd() } else { $line }
        if ($line -match '^\s*#\s*0x[0-9A-Fa-f]{1,16}\s*=') { $hidden++ }        # an entry in a comment
        if ($text -match '^\s*0x[0-9A-Fa-f]{1,16}\s*=') { $entries++ }
        if ($text.Trim().Length -gt 0) { $kept.Add($text) }
    }
    @{ Text = $kept; Entries = $entries; HiddenEntries = $hidden; TripleQuoteLines = $triple }
}

function Copy-ConfigStripped([string]$rel) {
    $src = Join-Path $ws $rel
    $dst = Join-Path $outRoot $rel
    $with = Get-CommentlessToml $rel
    $before = @(Get-Content -LiteralPath $src | Where-Object { $_ -match '^\s*0x[0-9A-Fa-f]{1,16}\s*=' }).Count
    if ($with.HiddenEntries -gt 0 -or $with.TripleQuoteLines -gt 0 -or $with.Entries -ne $before) {
        Copy-Item -LiteralPath $src -Destination $dst -Force
        Write-Output ("  comments KEPT in " + $rel + " - entries in a comment=" + $with.HiddenEntries +
                      " triple-quoted=" + $with.TripleQuoteLines + " counted=" + $with.Entries + "/" + $before)
        return
    }
    New-Item -ItemType Directory -Path (Split-Path $dst) -Force | Out-Null
    Set-Content -LiteralPath $dst -Value $with.Text -Encoding UTF8
    $after = (Get-Item -LiteralPath $dst).Length
    $full = (Get-Item -LiteralPath $src).Length
    Write-Output ("  comments stripped from " + $rel + ": entries " + $with.Entries + " kept (same as source " +
                  $before + "), " + $full + " B -> " + $after + " B")
}

foreach ($rel in $required + $forTesting) {
    if ($generatedConfigs -contains $rel -and -not $KeepConfigComments) { continue }
    Copy-Tree $rel
}
if (-not $KeepConfigComments) { foreach ($rel in $generatedConfigs) { if (Test-Path $rel) { Copy-ConfigStripped $rel } } }
if ($WithAnalysisTools) { foreach ($rel in $optionalTools) { if (Test-Path $rel) { Copy-Tree $rel } } }
if ($IncludeGenerated) { Copy-Tree 'project/bfbc/generated' }

# The instructions are what makes the set usable by someone who was not here, so they are shipped as
# README.md (the name a git host renders) whatever they are called on the inside.
foreach ($doc in $optionalDocs) {
    if (-not $doc) { continue }
    $dst = Join-Path $outRoot $(if ($doc -eq $Doc) { 'README.md' } else { $doc })
    New-Item -ItemType Directory -Path (Split-Path $dst) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $ws $doc) -Destination $dst -Force
}

# What a recipient should not commit back: everything in this set that is regenerable or supplied by
# them. Written rather than assumed, because the set is defined by the same list above.
$ignore = @(
    '# supplied by you', 'extracted/', 'refs/',
    '# produced by the build (rexglue codegen, CMake, the runtime itself)',
    'project/bfbc/generated/', 'project/bfbc/out/', 'out/',
    'project/bfbc/backup_*/', 'project/bfbc/codegen_*.txt', 'project/bfbc/codegen_*.log',
    'project/bfbc/probe_*.toml', '*.log', '*.map', '.vs/'
)
Set-Content -Path (Join-Path $outRoot '.gitignore') -Value $ignore -Encoding UTF8

# The versions every artifact in this set was produced with. A recompile is version-sensitive: the
# codegen config refers to guest addresses, and those move with the analyser.
$versionLines = @()
$rex = 'refs/rexglue-sdk/win-amd64/bin/rexglue.exe'
if (Test-Path $rex) {
    $versionLines += "rexglue: " + (& $rex --version 2>&1 | Select-Object -First 1)
    $versionLines += "sdk config: refs/rexglue-sdk/win-amd64/lib/cmake/rexglue/rexglueConfig.cmake present=" +
                     (Test-Path 'refs/rexglue-sdk/win-amd64/lib/cmake/rexglue/rexglueConfig.cmake')
    $versionLines += "sdk size (NOT copied here, obtain it yourself): files=" +
                     @(Get-ChildItem 'refs/rexglue-sdk' -Recurse -File).Count
}
$cl = Get-Command cl -ErrorAction SilentlyContinue
if ($cl) { $versionLines += "compiler on PATH: " + (($cl.Source)) }
$vs = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\2022' -Directory -ErrorAction SilentlyContinue |
      Select-Object -First 1
if ($vs) {
    $versionLines += "visual studio: " + $vs.FullName
    # The build does not use what is on PATH: tools/vs-env.ps1 selects these inside the VS install,
    # so record them from there. File version rather than running each tool: no process, no side effects.
    foreach ($probe in @(
        @('clang',     "$($vs.FullName)\VC\Tools\Llvm\x64\bin\clang.exe"),
        @('clang++',   "$($vs.FullName)\VC\Tools\Llvm\x64\bin\clang++.exe"),
        @('msvc cl',   "$($vs.FullName)\VC\Tools\MSVC"),
        @('cmake',     "$($vs.FullName)\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"),
        @('ninja',     "$($vs.FullName)\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"))) {
        $item = Get-Item $probe[1] -ErrorAction SilentlyContinue
        if (-not $item) { $versionLines += ($probe[0] + ": not at " + $probe[1]); continue }
        if ($item.PSIsContainer) {
            $msvc = @(Get-ChildItem $item.FullName -Directory | Sort-Object Name -Descending | Select-Object -First 1)
            $versionLines += ($probe[0] + ": " + $(if ($msvc) { $msvc[0].Name } else { 'no MSVC tool dir' }))
        } else {
            $versionLines += ($probe[0] + ": " + $item.VersionInfo.FileProductName + " " + $item.VersionInfo.FileVersion)
        }
    }
}
# cmake is not on PATH in a plain shell here (it comes from tools/vs-env.ps1), so probing it
# unconditionally just writes an error record into the log.
$cm = Get-Command cmake -ErrorAction SilentlyContinue
if ($cm) { cmake --version 2>$null | Select-Object -First 1 | ForEach-Object { $versionLines += "cmake: " + $_ } }
else { $versionLines += "cmake: not on PATH in this shell; tools/vs-env.ps1 puts the Visual Studio copy on it during a build" }
$versionLines += "captured: " + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')
Set-Content -Path (Join-Path $outRoot 'VERSIONS.txt') -Value $versionLines -Encoding UTF8

# Manifest: relative path, size, hash. So a recipient can tell an intact set from a partial one.
$copied = @(Get-ChildItem $outRoot -Recurse -File | Where-Object { $_.Name -ne 'FILES.sha256' })
$rows = $copied | ForEach-Object {
    $rel = $_.FullName.Substring($outRoot.Length + 1)
    "{0}  {1}  {2}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash, $_.Length, $rel
}
Set-Content -Path (Join-Path $outRoot 'FILES.sha256') -Value $rows -Encoding UTF8

$shipped = @(Get-ChildItem $outRoot -Recurse -File)          # counted after the manifest exists: the
$totalMB = [Math]::Round((($shipped | Measure-Object Length -Sum).Sum / 1MB), 2)  # real number shipped
Write-Output ("handoff written to " + $Out)
Write-Output ("  files=" + $shipped.Count + " (FILES.sha256 covers " + $copied.Count + ")  MB=" + $totalMB +
              "  generated/" + $(if ($IncludeGenerated) { "included" } else { "NOT included - regenerate with rexglue codegen" }))
Write-Output ("  manifest: " + $Out + "/FILES.sha256   versions: " + $Out + "/VERSIONS.txt")
Write-Output "  not included on purpose: extracted/ (yours, copyrighted), refs/ (the ReXGlue SDK, third-party),"
Write-Output "    out/ (build output, logs, shader cache), project/bfbc/backup_*/ (save points),"
Write-Output "    project/bfbc/codegen_*.txt|log and probe_*.toml (leftovers of experiments)."
