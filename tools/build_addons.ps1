<#
.SYNOPSIS
    Configure (when needed) and build the XBOX Godot Sample addon DLLs.

.DESCRIPTION
    Convenience wrapper around the canonical two-step build:

        cmake --preset <configure-preset>
        cmake --build --preset <build-preset>

    Selects the right configure-preset / build-preset / binary-dir trio from a
    single `-Preset` argument, runs `cmake --preset` only when the binary dir
    is missing or `-Reconfigure` / `-Clean` is set, then invokes the matching
    build preset.

    Raw cmake commands stay supported; this script just removes the manual
    step. See docs\getting-started.md for the canonical commands.

.PARAMETER Preset
    Configure preset:
      - `default`        (all addons; binary dir `build`)
      - `gdk-only`       (godot_gdk only; binary dir `build/gdk-only`)
      - `playfab-only`   (godot_playfab only; binary dir `build/playfab-only`)
      - `gameinput-only` (godot_gameinput only; binary dir `build/gameinput-only`)
      - `addon-package`  (all addons for drop-in zip staging; binary dir `build/addon-package`)

.PARAMETER Configuration
    `Debug` (default) or `Release`. Maps to the matching build preset for the
    selected configure preset.

.PARAMETER VisualStudioVersion
    `2022` (default) or `2026`. VS2026 requires CMake 4.2 or newer and uses
    separate build directories so it cannot reuse a VS2022 CMake cache.

.PARAMETER Clean
    `Remove-Item -Recurse -Force` the binary dir before configure. Implies
    `-Reconfigure`.

.PARAMETER Reconfigure
    Force `cmake --preset <configure-preset>` even when the binary dir's
    `CMakeCache.txt` already exists.

.PARAMETER PythonExecutable
    Optional path to a Python 3.4+ executable for binding and addon doc generation.
    Reconfigures automatically when the selected interpreter differs from the cache.

.OUTPUTS
    Exits 0 on success; otherwise the non-zero exit code from cmake.

.EXAMPLE
    .\tools\build_addons.ps1
    Debug build of every addon (the most common case).

.EXAMPLE
    .\tools\build_addons.ps1 -Configuration Release
    Release build of every addon.

.EXAMPLE
    .\tools\build_addons.ps1 -Preset gdk-only -Clean
    Wipe `build/gdk-only`, reconfigure, then build only godot_gdk in Debug.

.EXAMPLE
    .\tools\build_addons.ps1 -VisualStudioVersion 2026 -Configuration Release
    Build Release with VS2026 in `build\vs2026-release`.
#>
[CmdletBinding()]
param(
    [ValidateSet('default', 'gdk-only', 'playfab-only', 'gameinput-only', 'addon-package')]
    [string]$Preset = 'default',

    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Debug',

    [switch]$Clean,

    [switch]$Reconfigure,

    [ValidateSet('2022', '2026')]
    [string]$VisualStudioVersion = '2022',

    [ValidateNotNullOrEmpty()]
    [string]$PythonExecutable
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$script:RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

$selectedPython = $null
if ($PSBoundParameters.ContainsKey('PythonExecutable')) {
    if (-not (Test-Path -LiteralPath $PythonExecutable -PathType Leaf)) {
        throw "PythonExecutable must name an existing Python executable: $PythonExecutable"
    }
    $selectedPython = (Resolve-Path -LiteralPath $PythonExecutable).ProviderPath
    try {
        $probe = & $selectedPython -c 'import sys; sys.exit("Python 3.4+ required") if sys.version_info < (3, 4) else print("godot-build-python-ok")' 2>&1
        if ($LASTEXITCODE -ne 0 -or @($probe) -notcontains 'godot-build-python-ok') {
            throw 'Not a supported Python interpreter.'
        }
    } catch {
        throw "PythonExecutable must run Python 3.4+: $selectedPython. $_"
    }
}

# Configure preset -> (build-preset prefix, per-configuration configure presets and
# binary dirs relative to repo root). godot-cpp's GODOTCPP_TARGET is a
# configure-time cache variable, so Debug and Release each need their own
# configure preset and binary directory. Mirrors CMakePresets.json - update both
# files together if presets change.
$script:PresetMap = @{
    'default'        = @{ BuildPrefix = '';               Debug = @{ ConfigurePreset = 'default';                BinaryDir = 'build' };                Release = @{ ConfigurePreset = 'default-release';        BinaryDir = 'build/release' } }
    'gdk-only'       = @{ BuildPrefix = '-gdk';           Debug = @{ ConfigurePreset = 'gdk-only';               BinaryDir = 'build/gdk-only' };       Release = @{ ConfigurePreset = 'gdk-only-release';       BinaryDir = 'build/gdk-only-release' } }
    'playfab-only'   = @{ BuildPrefix = '-playfab';       Debug = @{ ConfigurePreset = 'playfab-only';           BinaryDir = 'build/playfab-only' };   Release = @{ ConfigurePreset = 'playfab-only-release';   BinaryDir = 'build/playfab-only-release' } }
    'gameinput-only' = @{ BuildPrefix = '-gameinput';     Debug = @{ ConfigurePreset = 'gameinput-only';         BinaryDir = 'build/gameinput-only' }; Release = @{ ConfigurePreset = 'gameinput-only-release'; BinaryDir = 'build/gameinput-only-release' } }
    'addon-package'  = @{ BuildPrefix = '-addon-package'; Debug = @{ ConfigurePreset = 'addon-package';          BinaryDir = 'build/addon-package' };  Release = @{ ConfigurePreset = 'addon-package-release';  BinaryDir = 'build/addon-package-release' } }
}

function Invoke-Cmake {
    param([string[]]$Arguments)

    Push-Location $script:RepoRoot
    try {
        & cmake @Arguments
        $exit = $LASTEXITCODE
        if ($exit -ne 0) {
            throw "cmake $($Arguments -join ' ') exited with code $exit"
        }
    } finally {
        Pop-Location
    }
}

$entry = $script:PresetMap[$Preset]
$configEntry = $entry[$Configuration]
$configurePreset = $configEntry.ConfigurePreset
$binaryDirAbs = Join-Path $script:RepoRoot $configEntry.BinaryDir
$buildPreset  = $Configuration.ToLowerInvariant() + $entry.BuildPrefix

$binaryDirRel = $configEntry.BinaryDir
if ($VisualStudioVersion -eq '2026') {
    $configurePreset = "$Preset-vs2026"
    $binaryDirRel = if ($Preset -eq 'default') { 'build\vs2026' } else { "build\$Preset-vs2026" }
    if ($Configuration -eq 'Release') {
        $configurePreset += '-release'
        $binaryDirRel += '-release'
    }
    $binaryDirAbs = Join-Path $script:RepoRoot $binaryDirRel
    $buildPreset += '-vs2026'
}

Write-Host "build_addons.ps1: Preset=$Preset VisualStudioVersion=$VisualStudioVersion Configuration=$Configuration ConfigurePreset=$configurePreset BuildPreset=$buildPreset BinaryDir=$binaryDirRel"

if ($Clean -and (Test-Path $binaryDirAbs)) {
    Write-Host "  Cleaning $binaryDirAbs"
    Remove-Item -Recurse -Force $binaryDirAbs
}

$cacheFile = Join-Path $binaryDirAbs 'CMakeCache.txt'
$needConfigure = $Clean.IsPresent -or $Reconfigure.IsPresent -or -not (Test-Path $cacheFile)
$configureArguments = @('--preset', $configurePreset)
if ($selectedPython) {
    # Both godot-cpp and godot_addon_doc_sources use FindPython3.
    $configureArguments += "-DPython3_EXECUTABLE:FILEPATH=$selectedPython"
    if (-not $needConfigure) {
        $cachedPython = @(Select-String -LiteralPath $cacheFile -Pattern '^_?Python3_EXECUTABLE:[^=]+=(.*)$')
        $mismatches = @($cachedPython | Where-Object {
            $_.Matches[0].Groups[1].Value.Replace('/', '\') -ine $selectedPython.Replace('/', '\')
        })
        if ($cachedPython.Count -eq 0 -or $mismatches.Count -gt 0) {
            Write-Host "  Python selection changed or absent in cache; reconfiguring for $selectedPython"
            $needConfigure = $true
        }
    }
}

if ($needConfigure) {
    Write-Host "  Configuring (cmake --preset $configurePreset)"
    Invoke-Cmake $configureArguments
} else {
    Write-Host "  Reusing existing $binaryDirRel (use -Reconfigure to force)"
}

Write-Host "  Building (cmake --build --preset $buildPreset)"
Invoke-Cmake @('--build', '--preset', $buildPreset)

Write-Host "build_addons.ps1: OK"
