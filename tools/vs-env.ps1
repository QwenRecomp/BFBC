# vs-env.ps1 - import the Visual Studio 2022 x64 developer environment into the
# *current* PowerShell session, so long builds can run as background jobs with
# their own log files instead of being hidden inside a cmd shim.
#
#   . tools\vs-env.ps1
#   cmake --preset win-amd64-release
#
# tools\vs.cmd is the same environment for one-shot commands; use this for builds.
#
# Note: this script does NOT leave $ErrorActionPreference = 'Stop' behind. With
# Stop, the first line a native tool writes to stderr (cmake and clang do this
# routinely, warnings included) becomes a terminating NativeCommandError and the
# rest of the build script never runs - the failure looks like the tool died.

$ErrorActionPreference = 'Stop'
try {

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw "vswhere not found at $vswhere" }

$vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsRoot) { throw 'no Visual Studio installation with the x64 C++ toolchain found' }

$vcvars = Join-Path $vsRoot 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars" }

# vcvars64 prints the environment it would set; capture it and apply it here.
$ignore = '^(BASH_|CMDSTART|VS_UNICODE_OUTPUT|ZONEMAX)$'
foreach ($line in (& cmd.exe /c "`"$vcvars`" >nul 2>&1 && set")) {
    if ($line -match '^([^=]+)=(.*)$') {
        $name, $value = $Matches[1], $Matches[2]
        if ($name -notmatch $ignore) { Set-Item -LiteralPath "Env:$name" -Value $value -ErrorAction SilentlyContinue }
    }
}

# The CMake + Ninja bundled with VS are not on the vcvars PATH.
foreach ($dir in @(
    (Join-Path $vsRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'),
    (Join-Path $vsRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'))) {
    if ((Test-Path $dir) -and ($env:PATH -notlike "*$dir*")) { $env:PATH = "$dir;$env:PATH" }
}

foreach ($tool in 'cmake', 'ninja', 'clang++', 'cl') {
    $found = (Get-Command $tool -ErrorAction SilentlyContinue).Source
    "{0,-8} {1}" -f $tool, ($(if ($found) { $found } else { '<not found>' }))
}
}
finally {
    # Native tools in the caller's build steps write to stderr as a matter of
    # course; leave the session in a state where that is not fatal.
    $ErrorActionPreference = 'Continue'
}
