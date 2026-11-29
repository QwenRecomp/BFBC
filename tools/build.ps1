# build.ps1 - configure and/or build a ReXGlue project in one call, with logs.
#
#   pwsh -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Target bfbc_codegen
#   pwsh -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Jobs 12
#
# The shell here is Windows PowerShell 5.1 (Desktop) even though it is called pwsh, so
# this script stays 5.1-compatible (no && / ||, no Process.Kill(bool), no -AsByteStream).
#
# Logs land in <project>/out/logs/ and the exit code is printed explicitly: cmake,
# ninja and clang all write progress and warnings to stderr, so a PowerShell caller
# must not infer success from stream content or from $? - read the printed exit code
# and the final summary lines instead.

param(
    [string]$Project = 'project\bfbc',      # project dir, relative to the workspace root
    [string]$Preset = 'win-amd64-release',  # CMakePresets.json preset
    [string[]]$Target = @(),                # build only these targets (empty = everything)
    [int]$Jobs = 0,                         # 0 = let CMake choose the parallelism
    [switch]$ConfigureOnly
)

$ErrorActionPreference = 'Continue'
$ws = Split-Path -Parent $PSScriptRoot

. (Join-Path $PSScriptRoot 'vs-env.ps1')
if ($LASTEXITCODE) { "vs-env reported $LASTEXITCODE" }

$projPath = Join-Path $ws $Project
if (-not (Test-Path (Join-Path $projPath 'CMakePresets.json'))) {
    throw "build.ps1: no CMakePresets.json under $projPath - pass -Project <dir>"
}

# Which SDK to build against, decided by name and not by the order Get-ChildItem happens to
# return: the previous drop is kept under a versioned directory name as a rollback path, and
# picking it by accident builds the project against the wrong headers (find_package would then
# fail on the version the project asks for, which blames the project instead of the path).
# The current drop is always refs/rexglue-sdk; the bundled package config sits at
# <sdk-root>/lib/cmake/rexglue/rexglueConfig.cmake, four levels down from the root.
$sdkRoot = Join-Path $ws 'refs\rexglue-sdk\win-amd64'
$sdkConfigFile = Join-Path $sdkRoot 'lib\cmake\rexglue\rexglueConfig.cmake'
if (-not (Test-Path -LiteralPath $sdkConfigFile)) {
    $found = @(Get-ChildItem (Join-Path $ws 'refs') -Recurse -Filter 'rexglueConfig.cmake' -ErrorAction SilentlyContinue)
    if (-not $found) { throw "build.ps1: no refs/rexglue-sdk/win-amd64 and no refs/**/lib/cmake/rexglue/rexglueConfig.cmake" }
    $sdkRoot = $found[0].FullName
    foreach ($up in 1..4) { $sdkRoot = Split-Path $sdkRoot -Parent }
    "sdk_root: $sdkRoot (found by search, not by the refs/rexglue-sdk name)"
} else {
    "sdk_root: $sdkRoot"
}
# Say which runtime this build will link against: a generated tree, a project and a set of DLLs
# only agree when all three come from the same build of the SDK.
$sdkTool = Join-Path $sdkRoot 'bin\rexglue.exe'
if (Test-Path -LiteralPath $sdkTool) {
    $versionLine = @(& $sdkTool --version 2>&1 | ForEach-Object { "$_" }) | Select-Object -First 1
    "sdk_version: $versionLine"
}

$logDir = Join-Path $projPath 'out\logs'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
Set-Location $projPath

$cache = Join-Path $projPath "out\build\$Preset\CMakeCache.txt"
if ($ConfigureOnly -or -not (Test-Path $cache)) {
    $cfgLog = Join-Path $logDir "configure_$stamp.log"
    & cmake --preset $Preset "-DCMAKE_PREFIX_PATH=$($sdkRoot -replace '\\','/')" *> $cfgLog
    "configure exit=$LASTEXITCODE log=$cfgLog"
    Get-Content $cfgLog -Tail 30
    if ($LASTEXITCODE -ne 0) { exit 1 }
    if ($ConfigureOnly) { exit 0 }
}

$buildArgs = @('--build', '--preset', $Preset)
if ($Target) { $buildArgs += @('--target') + $Target }
if ($Jobs -gt 0) { $buildArgs += @('--parallel', $Jobs) }

$buildLog = Join-Path $logDir "build_$stamp.log"
$started = Get-Date
& cmake @buildArgs *> $buildLog
$code = $LASTEXITCODE
$elapsed = (Get-Date) - $started
"build exit=$code log=$buildLog elapsed=$([int]$elapsed.TotalSeconds)s"
Get-Content $buildLog -Tail 40

# Windows tags downloaded files with a Zone.Identifier stream (mark of the web), and
# SmartScreen then interrupts the first launch of anything carrying it with "publisher could
# not be verified" - an SDK delivered as a zip brings that mark with it, and rexglue.exe,
# rexruntime.dll and the GPU plugin all inherit it. Clear it as part of the build so the
# game can be started without anyone having to click through a dialog. NTFS metadata only:
# clean files are untouched, and this never runs on a per-file basis twice.
$motw = @(Get-ChildItem $sdkRoot -Recurse -Include *.exe, *.dll -File -ErrorAction SilentlyContinue |
    Where-Object { Get-Item -LiteralPath $_.FullName -Stream Zone.Identifier -ErrorAction SilentlyContinue })
$motw += @(Get-ChildItem (Join-Path $projPath "out\build\$Preset") -Recurse -Include *.exe, *.dll -File -ErrorAction SilentlyContinue |
    Where-Object { Get-Item -LiteralPath $_.FullName -Stream Zone.Identifier -ErrorAction SilentlyContinue })
if ($motw.Count -gt 0) {
    $motw | ForEach-Object { Unblock-File -LiteralPath $_.FullName }
    "unblocked $($motw.Count) download-marked binary(ies): " + (($motw | Select-Object -First 3 | ForEach-Object { $_.Name }) -join ', ')
}

exit $code
