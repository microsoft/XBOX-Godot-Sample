#Requires -Version 7.0
<#
.SYNOPSIS
    Offline packaging fixtures; runs on Windows or Linux with PowerShell and git.
    DLLs are inert text, never loaded. No SDK, compiler, services, or Pester needed.
#>
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$fixture = Join-Path $repoRoot "build\package-tests-$([guid]::NewGuid().ToString('N'))"
$inputRoot = Join-Path $fixture 'signed'
$packager = Join-Path $fixture 'tools\package_addons.ps1'
$output = Join-Path $fixture 'dist'
$configs = @('Debug', 'Release')
$dependencies = @{
    godot_gdk = @('libHttpClient.dll', 'XCurl.dll', 'GameChat2.dll')
    godot_playfab = @('libHttpClient.dll', 'XCurl.dll', 'Party.dll', 'PlayFabCore.dll',
        'PlayFabGameSave.dll', 'PlayFabMultiplayer.dll', 'PlayFabServices.dll')
}
$telemetryDlls = @('Microsoft.Xbox.Telemetry.dll', 'msvcp140_app.dll', 'vcruntime140_app.dll',
    'vcruntime140_1_app.dll')
$script:BuildCalls = 0
$originalVcpkgRoot = $env:VCPKG_ROOT
function cmake { $script:BuildCalls++; throw 'Unexpected cmake invocation in package-only mode.' }

function Assert-True([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw $Message }
}
function Write-Fixture([string]$Path, [string]$Content = 'fixture') {
    New-Item -ItemType Directory -Path (Split-Path $Path -Parent) -Force | Out-Null
    Set-Content -LiteralPath $Path -Value $Content -NoNewline
}
function Invoke-Package([string]$Destination = $output, [switch]$Symbols) {
    & $packager -PackageOnly -PrebuiltRoot $inputRoot -Version '1.2.3' `
        -OutputDirectory $Destination -IncludeDebugSymbols:$Symbols 3>$null 6>$null
}
function Assert-Failure([string]$Pattern) {
    $failureOutput = Join-Path $fixture "failed-$([guid]::NewGuid().ToString('N'))"
    $caught = ''
    try { Invoke-Package $failureOutput } catch { $caught = $_.Exception.Message }
    Assert-True ($caught -match $Pattern) "Expected '$Pattern', got '$caught'."
    Assert-True (-not (Test-Path -LiteralPath $failureOutput)) 'Failure published partial ZIPs.'
}
function Get-ZipEntries([string]$Name) {
    $archive = [IO.Compression.ZipFile]::OpenRead((Join-Path $output $Name))
    try { return @($archive.Entries.FullName | Sort-Object) } finally { $archive.Dispose() }
}
function Assert-ZipShape([string]$Name, [string[]]$Expected) {
    $actual = @(Get-ZipEntries $Name)
    $difference = @(Compare-Object @($Expected | Sort-Object) $actual)
    Assert-True ($difference.Count -eq 0) "Wrong ZIP shape for ${Name}: $($difference | Out-String)"
}

try {
    Write-Fixture $packager (Get-Content (Join-Path $repoRoot 'tools\package_addons.ps1') -Raw)
    Write-Fixture (Join-Path $fixture 'tools\build_addons.ps1') "throw 'Unexpected build helper invocation.'"
    Write-Fixture (Join-Path $fixture 'LICENSE') 'repository license'
    Write-Fixture (Join-Path $fixture 'docs\addon-getting-started.md') 'installation guidance'
    Write-Fixture (Join-Path $inputRoot 'THIRD_PARTY_NOTICES\ms-gdk.txt') 'vendor notices'
    foreach ($addon in $dependencies.Keys) {
        $source = Join-Path $fixture "addons\$addon"
        Write-Fixture (Join-Path $source 'plugin.cfg')
        Write-Fixture (Join-Path $source "$addon.gdextension") `
            (Get-Content (Join-Path $repoRoot "addons\$addon\$addon.gdextension") -Raw)
        Write-Fixture (Join-Path $source 'runtime\bootstrap.gd')
        Write-Fixture (Join-Path $source 'editor\plugin.gd')
        Write-Fixture (Join-Path $source 'doc_classes\Class.xml')
        Write-Fixture (Join-Path $source 'src\private.cpp')
        Write-Fixture (Join-Path $source 'tests_support\test.gd')
        Write-Fixture (Join-Path $source 'editor\unexpected.dll')
        foreach ($config in $configs) {
            $bin = Join-Path $inputRoot "$config\addons\$addon\bin"
            $stem = "$addon.windows.$($config.ToLowerInvariant()).x86_64"
            Write-Fixture (Join-Path $bin "$stem.dll") "$addon signed $config bytes"
            Write-Fixture (Join-Path $bin "$stem.pdb") 'optional symbols'
            foreach ($dll in $dependencies[$addon]) { Write-Fixture (Join-Path $bin $dll) "vendor $dll" }
            Write-Fixture (Join-Path $bin 'stale.dll')
            Write-Fixture (Join-Path $bin 'Microsoft.Xbox.Services.C.Thunks.dll')
            Write-Fixture (Join-Path $bin 'Microsoft.Xbox.Services.C.Thunks.Debug.dll')
            # Stale telemetry files must not ship from a build with telemetry OFF.
            foreach ($dll in $telemetryDlls) { Write-Fixture (Join-Path $bin $dll) "vendor $dll" }
            Write-Fixture (Join-Path $bin 'vcruntime140d.dll')
            Write-Fixture (Join-Path $bin 'godot_gameinput.windows.debug.x86_64.dll')
        }
    }
    foreach ($config in $configs) {
        $target = if ($config -eq 'Debug') { 'template_debug' } else { 'template_release' }
        Write-Fixture (Join-Path $inputRoot "$config\CMakeCache.txt") @"
GODOTCPP_TARGET:STRING=$target
GODOT_PLAYFAB_TEST_HOOKS_ENABLED:BOOL=OFF
BUILD_GODOT_GDK:BOOL=ON
BUILD_GODOT_PLAYFAB:BOOL=ON
"@
    }
    $editor = Join-Path $fixture 'addons\godot_gdk_editortools'
    foreach ($file in @('plugin.cfg', 'run.gd', 'gdkpkg.cmd', 'gdkpkg.sh', 'core\cli.gd', 'editor\plugin.gd')) {
        Write-Fixture (Join-Path $editor $file)
    }
    Write-Fixture (Join-Path $editor 'core\stale.dll')
    Write-Fixture (Join-Path $fixture 'addons\godot_gameinput\plugin.cfg')
    & git -C $fixture init --quiet
    if ($LASTEXITCODE -ne 0) { throw 'Fixture git init failed.' }
    & git -C $fixture -c core.autocrlf=false add -- addons
    if ($LASTEXITCODE -ne 0) { throw 'Fixture git add failed.' }
    Write-Fixture (Join-Path $editor 'core\untracked.gd') 'untracked private script'
    Write-Fixture (Join-Path $fixture 'addons\godot_gdk\editor\untracked.gd')

    Invoke-Package
    Assert-True (@(Get-ChildItem -LiteralPath $output -Filter '*.zip').Count -eq 3) 'Expected exactly three ZIPs.'
    foreach ($addon in $dependencies.Keys) {
        $name = "$($addon.Replace('_', '-'))-1.2.3-windows-x86_64.zip"
        $prefix = "addons/$addon"
        $expected = @("$prefix/LICENSE", "$prefix/GETTING_STARTED.md", "$prefix/THIRD_PARTY_NOTICES/ms-gdk.txt",
            "$prefix/plugin.cfg", "$prefix/$addon.gdextension", "$prefix/runtime/bootstrap.gd",
            "$prefix/editor/plugin.gd", "$prefix/doc_classes/Class.xml")
        $expected += @($dependencies[$addon] | ForEach-Object { "$prefix/bin/$_" })
        $expected += @($configs | ForEach-Object { "$prefix/bin/$addon.windows.$($_.ToLowerInvariant()).x86_64.dll" })
        Assert-ZipShape $name $expected
        $archive = [IO.Compression.ZipFile]::OpenRead((Join-Path $output $name))
        try {
            foreach ($config in $configs) {
                $entry = $archive.GetEntry("$prefix/bin/$addon.windows.$($config.ToLowerInvariant()).x86_64.dll")
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $bytes = $reader.ReadToEnd() } finally { $reader.Dispose() }
                Assert-True ($bytes -eq "$addon signed $config bytes") 'Packaging changed signed DLL bytes.'
            }
        } finally { $archive.Dispose() }
    }
    Assert-ZipShape 'godot-gdk-editortools-1.2.3.zip' @('addons/godot_gdk_editortools/LICENSE', 'addons/godot_gdk_editortools/GETTING_STARTED.md',
        'addons/godot_gdk_editortools/plugin.cfg', 'addons/godot_gdk_editortools/run.gd',
        'addons/godot_gdk_editortools/gdkpkg.cmd', 'addons/godot_gdk_editortools/gdkpkg.sh',
        'addons/godot_gdk_editortools/core/cli.gd', 'addons/godot_gdk_editortools/editor/plugin.gd')
    Assert-True ($script:BuildCalls -eq 0) 'Package-only invoked cmake.'

    # A second staging pass must not retain an optional symbol from a prior run.
    Invoke-Package -Symbols
    Assert-True (@(Get-ZipEntries 'godot-gdk-1.2.3-windows-x86_64.zip' | Where-Object { $_ -like '*.pdb' }).Count -eq 2) 'Requested symbols missing.'
    Invoke-Package
    Assert-True (@(Get-ZipEntries 'godot-gdk-1.2.3-windows-x86_64.zip' | Where-Object { $_ -like '*.pdb' }).Count -eq 0) 'Stale symbols leaked.'

    foreach ($relative in @('Debug\addons\godot_gdk\bin\GameChat2.dll',
        'Release\addons\godot_playfab\bin\XCurl.dll',
        'Release\addons\godot_playfab\bin\godot_playfab.windows.release.x86_64.dll',
        'Debug\CMakeCache.txt')) {
        $path = Join-Path $inputRoot $relative
        $content = Get-Content -LiteralPath $path -Raw
        Remove-Item -LiteralPath $path
        Assert-Failure 'missing'
        Write-Fixture $path $content
    }
    $debugCache = Join-Path $inputRoot 'Debug\CMakeCache.txt'
    $goodCache = Get-Content -LiteralPath $debugCache -Raw
    foreach ($bad in @(
        $goodCache.Replace('HOOKS_ENABLED:BOOL=OFF', 'HOOKS_ENABLED:BOOL=ON'),
        $goodCache.Replace('GODOT_PLAYFAB_TEST_HOOKS_ENABLED:BOOL=OFF', ''),
        $goodCache.Replace('template_debug', 'template_release'),
        $goodCache.Replace('BUILD_GODOT_PLAYFAB:BOOL=ON', 'BUILD_GODOT_PLAYFAB:BOOL=OFF'))) {
        Write-Fixture $debugCache $bad
        Assert-Failure 'must'
    }
    Write-Fixture $debugCache $goodCache
    foreach ($relative in @('Release\addons\godot_gdk\bin\GameChat2.dll',
        'Debug\addons\godot_playfab\bin\XCurl.dll')) {
        $path = Join-Path $inputRoot $relative
        $original = Get-Content -LiteralPath $path -Raw
        Write-Fixture $path 'different SDK version'
        Assert-Failure 'Shared dependency differs'
        Write-Fixture $path $original
    }
    Write-Fixture (Join-Path $inputRoot 'THIRD_PARTY_NOTICES\LICENSE.dll') 'not a notice'
    Assert-Failure 'Notice must'
    Remove-Item -LiteralPath (Join-Path $inputRoot 'THIRD_PARTY_NOTICES\LICENSE.dll')
    $vendorNotice = Join-Path $inputRoot 'THIRD_PARTY_NOTICES\ms-gdk.txt'
    Remove-Item -LiteralPath $vendorNotice
    Assert-Failure 'Vendor notices are required'
    Write-Fixture $vendorNotice 'vendor notices'
    $extension = Join-Path $fixture 'addons\godot_gdk\godot_gdk.gdextension'
    $goodExtension = Get-Content -LiteralPath $extension -Raw
    Write-Fixture $extension ($goodExtension + "`nwindows.debug.arm64 = `"res://addons/godot_gdk/bin/godot_gdk.windows.debug.arm64.dll`"")
    Assert-Failure 'names a library that the package does not contain'
    Write-Fixture $extension $goodExtension
    $errorText = ''
    try {
        & $packager -PackageOnly -PrebuiltRoot $inputRoot -Clean 3>$null 6>$null
    } catch { $errorText = $_.Exception.Message }
    Assert-True ($errorText -match 'Parameter set') 'Package-only accepted build switches.'
    $errorText = ''
    try {
        & $packager -PackageOnly:$false -PrebuiltRoot $inputRoot 3>$null 6>$null
    } catch { $errorText = $_.Exception.Message }
    Assert-True ($errorText -match 'cannot be explicitly disabled') 'A false switch allowed prebuilt inputs to trigger a build.'
    Assert-True ($script:BuildCalls -eq 0) 'Invalid inputs triggered a rebuild.'

    # Telemetry-enabled inputs add the telemetry client and forwarders to both
    # runtime ZIPs; the two configurations must agree on the telemetry setting.
    $releaseCache = Join-Path $inputRoot 'Release\CMakeCache.txt'
    $goodReleaseCache = Get-Content -LiteralPath $releaseCache -Raw
    Write-Fixture $debugCache ($goodCache + "`nGODOT_ADDON_TELEMETRY:BOOL=ON")
    Assert-Failure 'same GODOT_ADDON_TELEMETRY'
    Write-Fixture $releaseCache ($goodReleaseCache + "`nGODOT_ADDON_TELEMETRY:BOOL=ON")
    Invoke-Package
    foreach ($addon in $dependencies.Keys) {
        $name = "$($addon.Replace('_', '-'))-1.2.3-windows-x86_64.zip"
        $entries = @(Get-ZipEntries $name)
        foreach ($dll in $telemetryDlls) {
            Assert-True ($entries -contains "addons/$addon/bin/$dll") "Telemetry runtime missing: $addon/$dll"
        }
    }
    $telemetryClient = Join-Path $inputRoot 'Release\addons\godot_playfab\bin\Microsoft.Xbox.Telemetry.dll'
    Remove-Item -LiteralPath $telemetryClient
    Assert-Failure 'missing'
    Write-Fixture $telemetryClient 'different telemetry version'
    Assert-Failure 'Shared dependency differs'
    Write-Fixture $telemetryClient 'vendor Microsoft.Xbox.Telemetry.dll'
    Write-Fixture $debugCache $goodCache
    Write-Fixture $releaseCache $goodReleaseCache

    # Exercise contributor-mode orchestration without building native code. This
    # fake producer overwrites shared addon bins exactly as the real builds do.
    Write-Fixture (Join-Path $fixture 'tools\build_addons.ps1') @'
param($Preset, $Configuration, [switch]$Clean, [switch]$Reconfigure)
if ($Preset -ne 'addon-package') { throw 'Wrong distribution preset.' }
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$binaryDir = 'build\addon-package'
if ($Configuration -eq 'Release') { $binaryDir += '-release' }
$cacheDir = New-Item -ItemType Directory -Path (Join-Path $root $binaryDir) -Force
Copy-Item -LiteralPath (Join-Path $root "signed\$Configuration\CMakeCache.txt") -Destination $cacheDir.FullName -Force
foreach ($addon in @('godot_gdk', 'godot_playfab')) {
    $bin = New-Item -ItemType Directory -Path (Join-Path $root "addons\$addon\bin") -Force
    Get-ChildItem -LiteralPath (Join-Path $root "signed\$Configuration\addons\$addon\bin") -File |
        Copy-Item -Destination $bin.FullName -Force
}
Add-Content -LiteralPath (Join-Path $root 'build-calls.txt') $Configuration
$global:LASTEXITCODE = 0
'@
    $env:VCPKG_ROOT = Join-Path $fixture 'unused-vcpkg'
    $contributorOutput = Join-Path $fixture 'contributor-dist'
    & $packager -Version '1.2.3' -OutputDirectory $contributorOutput 3>$null 6>$null
    $producerCalls = @(Get-Content -LiteralPath (Join-Path $fixture 'build-calls.txt'))
    Assert-True (($producerCalls -join ',') -eq 'Debug,Release') 'Contributor build did not use both package configurations.'
    Assert-True (@(Get-ChildItem -LiteralPath $contributorOutput -Filter '*.zip').Count -eq 3) 'Contributor build did not produce three ZIPs.'
    $originalOutput = $output
    $output = $contributorOutput
    foreach ($addon in $dependencies.Keys) {
        $name = "$($addon.Replace('_', '-'))-1.2.3-windows-x86_64.zip"
        $archive = [IO.Compression.ZipFile]::OpenRead((Join-Path $output $name))
        try {
            foreach ($config in $configs) {
                $entry = $archive.GetEntry("addons/$addon/bin/$addon.windows.$($config.ToLowerInvariant()).x86_64.dll")
                Assert-True ($null -ne $entry) 'Contributor build lost a configuration snapshot.'
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $bytes = $reader.ReadToEnd() } finally { $reader.Dispose() }
                Assert-True ($bytes -eq "$addon signed $config bytes") 'Wrong contributor configuration bytes.'
            }
        } finally { $archive.Dispose() }
    }
    $output = $originalOutput
    $contributorCache = Join-Path $fixture 'build\addon-package\CMakeCache.txt'
    Write-Fixture $contributorCache ($goodCache.Replace('HOOKS_ENABLED:BOOL=OFF', 'HOOKS_ENABLED:BOOL=ON'))
    $errorText = ''
    try {
        & $packager -OutputDirectory $contributorOutput 3>$null 6>$null
    } catch { $errorText = $_.Exception.Message }
    Assert-True ($errorText -match 'disable GODOT_PLAYFAB_TEST_HOOKS_ENABLED') 'Unsafe reused build cache was accepted.'
    Assert-True (@(Get-Content -LiteralPath (Join-Path $fixture 'build-calls.txt')).Count -eq 2) 'Unsafe reused cache reached the producer.'
    Assert-True ($script:BuildCalls -eq 0) 'Fixtures invoked real CMake.'
    $staging = Join-Path $fixture 'build\package-staging'
    Assert-True (@(Get-ChildItem -LiteralPath $staging -Force).Count -eq 0) 'Isolated staging was not cleaned.'
    Write-Host 'PASS: exact three-ZIP shapes, telemetry runtime files, signed bytes, no rebuild/leakage, cache/dependency failures, contributor snapshots and staging cleanup.'
} finally {
    $env:VCPKG_ROOT = $originalVcpkgRoot
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
