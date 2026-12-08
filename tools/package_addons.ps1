#Requires -Version 7.0
<#
.SYNOPSIS
    Create separate GDK, PlayFab, and GDK Editor Tools drop-in ZIPs.
.DESCRIPTION
    Builds both package presets (test hooks disabled), or consumes prebuilt
    binaries without invoking any build/configure/dependency-discovery command.
    GameInput is never packaged. Source assets come only from tracked runtime,
    editor, core and doc_classes files; DLLs use explicit per-addon allowlists.
    When the producing caches set GODOT_ADDON_TELEMETRY=ON, the allowlists also
    include the telemetry client and its VC runtime forwarders.

    Debug and Release use separate binary directories (build\addon-package and
    build\addon-package-release) because godot-cpp's GODOTCPP_TARGET is a
    configure-time cache variable.
.PARAMETER PackageOnly
    Never build. Requires PrebuiltRoot with Debug and Release subdirectories.
.PARAMETER PrebuiltRoot
    Each configuration contains CMakeCache.txt from its producing build and
    addons\<addon>\bin\<DLLs>. Shared vendor DLLs must match between configurations
    and addons. The producer must preserve cache-to-binary provenance and verify
    signatures before this step; cache validation is not signature verification.
    THIRD_PARTY_NOTICES contains vendor notice text supplied by that producer,
    unless provided with ThirdPartyNoticeFiles. Prebuilt packaging requires
    notices to be present; their presence does not establish legal approval.
.PARAMETER Version
    Filename label, default dev. Produces godot-gdk-<version>-windows-x86_64.zip,
    godot-playfab-<version>-windows-x86_64.zip and godot-gdk-editortools-<version>.zip.
.PARAMETER OutputDirectory
    Destination directory, relative to the repository root. Default build\dist.
.PARAMETER ThirdPartyNoticeFiles
    Additional vendor license/notice text files to include in every runtime ZIP.
    The build's vcpkg share\ms-gdk\copyright is also included when available.
.PARAMETER IncludeDebugSymbols
    Include matching addon PDB files when present.
.PARAMETER Clean
    Remove each package build directory before configuring and building.
.PARAMETER Reconfigure
    Force a fresh configure even when a package build directory has a cache.
.EXAMPLE
    .\tools\package_addons.ps1 -Version 1.0.0
.EXAMPLE
    .\tools\package_addons.ps1 -PackageOnly -PrebuiltRoot .\signed -Version 1.0.0
#>
[CmdletBinding(DefaultParameterSetName = 'Build')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Prebuilt')]
    [switch]$PackageOnly,

    [Parameter(Mandatory, ParameterSetName = 'Prebuilt')]
    [string]$PrebuiltRoot,

    [ValidatePattern('^[0-9A-Za-z][0-9A-Za-z._-]*$')]
    [string]$Version = 'dev',

    [string]$OutputDirectory = 'build\dist',

    [string[]]$ThirdPartyNoticeFiles = @(),

    [switch]$IncludeDebugSymbols,

    [Parameter(ParameterSetName = 'Build')]
    [switch]$Clean,

    [Parameter(ParameterSetName = 'Build')]
    [switch]$Reconfigure
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ($PSCmdlet.ParameterSetName -eq 'Prebuilt' -and -not $PackageOnly) {
    throw '-PrebuiltRoot requires -PackageOnly; it cannot be explicitly disabled.'
}
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$addons = @('godot_gdk', 'godot_playfab', 'godot_gdk_editortools')
$configurations = @('Debug', 'Release')
# Matches the imported runtime targets in GDKDependencies.cmake.
# PlayFabServices and PlayFabMultiplayer transitively import XCurl.
$runtimeDlls = @{
    godot_gdk = @('libHttpClient.dll', 'XCurl.dll', 'GameChat2.dll')
    godot_playfab = @('libHttpClient.dll', 'XCurl.dll', 'Party.dll', 'PlayFabCore.dll',
        'PlayFabGameSave.dll', 'PlayFabMultiplayer.dll', 'PlayFabServices.dll')
}
# Matches the runtime files in cmake\XboxTelemetry.cmake. Every addon that
# builds with GODOT_ADDON_TELEMETRY=ON receives these files in its bin.
$telemetryDlls = @('Microsoft.Xbox.Telemetry.dll', 'msvcp140_app.dll', 'vcruntime140_app.dll',
    'vcruntime140_1_app.dll')
$script:TelemetryEnabled = $null

function Resolve-RepoPath([string]$Path) {
    if (-not [IO.Path]::IsPathRooted($Path)) { $Path = Join-Path $repoRoot $Path }
    return [IO.Path]::GetFullPath($Path)
}

function Copy-RequiredFile([string]$Source, [string]$Destination) {
    if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) {
        throw "Required file is missing: $Source"
    }
    New-Item -ItemType Directory -Path (Split-Path $Destination -Parent) -Force | Out-Null
    Copy-Item -LiteralPath $Source -Destination $Destination -Force
}

function Read-BuildCache([string]$Path, [string]$Configuration) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Required producing build cache is missing: $Path"
    }
    $values = @{}
    foreach ($line in Get-Content -LiteralPath $Path) {
        if ($line -match '^([^#/:=]+):[^=]+=(.*)$') { $values[$Matches[1]] = $Matches[2].Trim() }
    }
    $expected = if ($Configuration -eq 'Debug') { 'template_debug' } else { 'template_release' }
    if ($values['GODOTCPP_TARGET'] -ne $expected) {
        throw "$Path must have GODOTCPP_TARGET=$expected; wrong or missing configuration."
    }
    if ($values['GODOT_PLAYFAB_TEST_HOOKS_ENABLED'] -notmatch '^(OFF|FALSE|0)$') {
        throw "$Path must explicitly disable GODOT_PLAYFAB_TEST_HOOKS_ENABLED for distribution."
    }
    foreach ($addon in @('BUILD_GODOT_GDK', 'BUILD_GODOT_PLAYFAB')) {
        if ($values[$addon] -notmatch '^(ON|TRUE|1)$') {
            throw "$Path must enable $addon."
        }
    }
    $telemetry = $values['GODOT_ADDON_TELEMETRY'] -match '^(ON|TRUE|1)$'
    if ($null -ne $script:TelemetryEnabled -and $script:TelemetryEnabled -ne $telemetry) {
        throw "$Path must use the same GODOT_ADDON_TELEMETRY value as the other configuration."
    }
    $script:TelemetryEnabled = $telemetry
    return $values
}

function Get-RuntimeDlls([string]$Addon) {
    $runtimeDlls[$Addon]
    if ($script:TelemetryEnabled) { $telemetryDlls }
}

function Get-BinaryNames([string]$Addon, [string]$Configuration) {
    $stem = "$Addon.windows.$($Configuration.ToLowerInvariant()).x86_64"
    @("$stem.dll") + @(Get-RuntimeDlls $Addon)
    if ($IncludeDebugSymbols) { "$stem.pdb" }
}

function Copy-SourcePayload([string]$Addon, [string]$Stage) {
    # Tracked assets only: stale local scripts, DLLs, caches and private config
    # cannot enter a package via a recursive directory copy.
    $paths = @(& git -C $repoRoot ls-files -- "addons/$Addon")
    if ($LASTEXITCODE -ne 0) { throw "Cannot enumerate tracked package assets for $Addon." }
    $relativePaths = @($paths | ForEach-Object { $_ -replace "^addons/$Addon/", '' } |
        Where-Object { $_ -match '^(plugin\.cfg|godot_(gdk|playfab)\.gdextension|run\.gd|gdkpkg\.(cmd|sh)|(runtime|editor|core)/[^/]+\.gd|doc_classes/[^/]+\.xml)$' })
    $required = if ($Addon -eq 'godot_gdk_editortools') {
        @('plugin.cfg', 'run.gd', 'gdkpkg.cmd', 'gdkpkg.sh')
    } else {
        @('plugin.cfg', "$Addon.gdextension")
    }
    foreach ($path in $required) {
        if ($relativePaths -notcontains $path) { throw "Required tracked package asset is missing: $Addon/$path" }
    }
    foreach ($path in $relativePaths) {
        $nativePath = $path.Replace('/', [IO.Path]::DirectorySeparatorChar)
        Copy-RequiredFile (Join-Path $repoRoot "addons\$Addon\$nativePath") (Join-Path $Stage "addons\$Addon\$nativePath")
    }
}

function Add-Notice([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Notice file is missing: $Path" }
    $name = Split-Path $Path -Leaf
    if ($name -notmatch '(^copyright$|^LICENSE(\.(txt|md))?$|^NOTICE$|\.(txt|md)$)') {
        throw "Notice must be a license/copyright or .txt/.md text file: $Path"
    }
    if ($notices.ContainsKey($name) -and
        (Get-FileHash -LiteralPath $notices[$name]).Hash -ne (Get-FileHash -LiteralPath $Path).Hash) {
        throw "Different notice files share the name '$name'; give them distinct names."
    }
    $notices[$name] = $Path
}

$outputRoot = Resolve-RepoPath $OutputDirectory
# A private per-invocation tree prevents stale files and concurrent staging races.
$workRoot = Join-Path $repoRoot "build\package-staging\$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $workRoot -Force | Out-Null
try {
    $inputRoot = if ($PackageOnly) { Resolve-RepoPath $PrebuiltRoot } else { Join-Path $workRoot 'inputs' }
    if (-not $PackageOnly) {
        if ([string]::IsNullOrWhiteSpace($env:VCPKG_ROOT)) {
            foreach ($drive in @('C:', 'D:')) {
                foreach ($year in @('2022', '2026')) {
                    foreach ($edition in @('Community', 'Enterprise', 'Professional')) {
                        $candidate = "$drive\Program Files\Microsoft Visual Studio\$year\$edition\VC\vcpkg"
                        if (Test-Path -LiteralPath $candidate -PathType Container) { $env:VCPKG_ROOT = $candidate; break }
                    }
                    if ($env:VCPKG_ROOT) { break }
                }
                if ($env:VCPKG_ROOT) { break }
            }
            if (-not $env:VCPKG_ROOT) { throw 'Set VCPKG_ROOT to your vcpkg checkout or Visual Studio VC\vcpkg directory.' }
        }
        foreach ($config in $configurations) {
            $binaryDir = 'build\addon-package'
            if ($config -eq 'Release') { $binaryDir += '-release' }
            $cacheFile = Join-Path $repoRoot "$binaryDir\CMakeCache.txt"
            # Check a reused cache before the build. Clear the telemetry state so
            # that the check after the build compares only the fresh cache.
            $telemetryBefore = $script:TelemetryEnabled
            if (-not ($Clean -or $Reconfigure) -and (Test-Path -LiteralPath $cacheFile)) {
                $null = Read-BuildCache $cacheFile $config
            }
            $script:TelemetryEnabled = $telemetryBefore
            & (Join-Path $PSScriptRoot 'build_addons.ps1') -Preset addon-package -Configuration $config `
                -Clean:$Clean -Reconfigure:$Reconfigure
            if ($LASTEXITCODE -ne 0) { throw "Package $config build failed with exit code $LASTEXITCODE." }
            $null = Read-BuildCache $cacheFile $config
            Copy-RequiredFile $cacheFile (Join-Path $inputRoot "$config\CMakeCache.txt")
            # Capture before the next build overwrites the addon's shared bin.
            foreach ($addon in $runtimeDlls.Keys) {
                foreach ($name in Get-BinaryNames $addon $config) {
                    $source = Join-Path $repoRoot "addons\$addon\bin\$name"
                    if ($name.EndsWith('.pdb') -and -not (Test-Path -LiteralPath $source)) { continue }
                    Copy-RequiredFile $source (Join-Path $inputRoot "$config\addons\$addon\bin\$name")
                }
            }
        }
    }

    $notices = @{}
    foreach ($path in $ThirdPartyNoticeFiles) { Add-Notice (Resolve-RepoPath $path) }
    foreach ($name in @('NOTICE', 'NOTICE.txt', 'ThirdPartyNotices.txt')) {
        $path = Join-Path $repoRoot $name
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            if ($name -eq 'NOTICE') { $notices[$name] = $path } else { Add-Notice $path }
        }
    }
    $inputNotices = Join-Path $inputRoot 'THIRD_PARTY_NOTICES'
    if (Test-Path -LiteralPath $inputNotices -PathType Container) {
        foreach ($file in Get-ChildItem -LiteralPath $inputNotices -File) { Add-Notice $file.FullName }
    }
    $vendorHashes = @{}
    foreach ($config in $configurations) {
        $cache = Read-BuildCache (Join-Path $inputRoot "$config\CMakeCache.txt") $config
        # Prebuilt mode reads notices only from its supplied input, never a build
        # machine's absolute cache paths (which may be stale or another machine).
        if (-not $PackageOnly -and $cache['VCPKG_INSTALLED_DIR'] -and $cache['VCPKG_TARGET_TRIPLET']) {
            $copyright = Join-Path $cache['VCPKG_INSTALLED_DIR'] "$($cache['VCPKG_TARGET_TRIPLET'])\share\ms-gdk\copyright"
            if (Test-Path -LiteralPath $copyright -PathType Leaf) { Add-Notice $copyright }
        }
        foreach ($addon in $runtimeDlls.Keys) {
            foreach ($name in Get-BinaryNames $addon $config) {
                $source = Join-Path $inputRoot "$config\addons\$addon\bin\$name"
                if ($name.EndsWith('.pdb') -and -not (Test-Path -LiteralPath $source)) { continue }
                if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "Required file is missing: $source" }
                if (@(Get-RuntimeDlls $addon) -contains $name) {
                    $hash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
                    if ($vendorHashes.ContainsKey($name) -and $vendorHashes[$name] -ne $hash) {
                        throw "Shared dependency differs between configurations or addons: $name"
                    }
                    $vendorHashes[$name] = $hash
                }
                Copy-RequiredFile $source (Join-Path $workRoot "$addon\addons\$addon\bin\$name")
            }
        }
    }
    if ($notices.Count -eq 0) {
        if ($PackageOnly) {
            throw 'Vendor notices are required for package-only runtime ZIPs. Supply THIRD_PARTY_NOTICES or -ThirdPartyNoticeFiles; legal approval remains separate.'
        }
        Write-Warning 'No vendor notices supplied/found. Obtain applicable SDK redistribution notices and license approval before publishing.'
    }
    foreach ($addon in $addons) {
        $stage = Join-Path $workRoot $addon
        Copy-SourcePayload $addon $stage
        # The Godot Asset Store requires one addons/<asset_name>/ folder per
        # plug-in. Nothing goes in the ZIP root, so packages cannot collide.
        Copy-RequiredFile (Join-Path $repoRoot 'LICENSE') (Join-Path $stage "addons\$addon\LICENSE")
        Copy-RequiredFile (Join-Path $repoRoot 'docs\addon-getting-started.md') (Join-Path $stage "addons\$addon\GETTING_STARTED.md")
        if ($runtimeDlls.ContainsKey($addon)) {
            foreach ($name in $notices.Keys) {
                Copy-RequiredFile $notices[$name] (Join-Path $stage "addons\$addon\THIRD_PARTY_NOTICES\$name")
            }
            # The Asset Store rejects a package if a library in its .gdextension is missing.
            foreach ($line in Get-Content -LiteralPath (Join-Path $stage "addons\$addon\$addon.gdextension")) {
                if ($line -match '^\s*[^#;=]+=\s*"res://([^"]+)"') {
                    $library = Join-Path $stage $Matches[1].Replace('/', [IO.Path]::DirectorySeparatorChar)
                    if (-not (Test-Path -LiteralPath $library -PathType Leaf)) {
                        throw "$addon.gdextension names a library that the package does not contain: res://$($Matches[1])"
                    }
                }
            }
        }
        $label = $addon.Replace('_', '-')
        $suffix = if ($runtimeDlls.ContainsKey($addon)) { '-windows-x86_64' } else { '' }
        $zip = Join-Path $workRoot "$label-$Version$suffix.zip"
        [IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
    }
    # Publish only after all three packages have validated and staged.
    New-Item -ItemType Directory -Path $outputRoot -Force | Out-Null
    foreach ($zip in Get-ChildItem -LiteralPath $workRoot -Filter '*.zip' -File) {
        Copy-Item -LiteralPath $zip.FullName -Destination $outputRoot -Force
        Write-Host "Created $(Join-Path $outputRoot $zip.Name)"
    }
} finally {
    if (Test-Path -LiteralPath $workRoot) { Remove-Item -LiteralPath $workRoot -Recurse -Force }
}
