#Requires -Version 7.0
<#
.SYNOPSIS
    Offline build-helper and preset contract tests. No compiler or SDK required.
#>
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$presets = Get-Content (Join-Path $repoRoot 'CMakePresets.json') -Raw | ConvertFrom-Json -AsHashtable
$fixture = Join-Path ([System.IO.Path]::GetTempPath()) "godot-build-helper-$([guid]::NewGuid())"
$script:Calls = [System.Collections.Generic.List[object]]::new()

function Assert-Equal($Expected, $Actual) {
    if ($Expected -ne $Actual) { throw "Expected '$Expected', got '$Actual'." }
}

function Resolve-Preset($Collection, [string]$Name) {
    $preset = @($Collection | Where-Object { $_.name -eq $Name })
    Assert-Equal 1 $preset.Count
    $result = @{}
    if ($preset[0].ContainsKey('inherits')) {
        $parents = @($preset[0].inherits)
        for ($i = $parents.Count - 1; $i -ge 0; $i--) {
            $parent = Resolve-Preset $Collection $parents[$i]
            foreach ($key in $parent.Keys) { $result[$key] = $parent[$key] }
        }
    }
    foreach ($key in $preset[0].Keys) {
        if ($key -eq 'cacheVariables' -and $result.ContainsKey($key)) {
            $cache = $result[$key].Clone()
            foreach ($variable in $preset[0][$key].Keys) { $cache[$variable] = $preset[0][$key][$variable] }
            $result[$key] = $cache
        } else {
            $result[$key] = $preset[0][$key]
        }
    }
    return $result
}

$mockCalls = $script:Calls
$mockCmake = {
    $mockCalls.Add(@($args))
    $global:LASTEXITCODE = 0
}.GetNewClosure()
Set-Item Function:\cmake $mockCmake

try {
    $tools = New-Item -ItemType Directory -Path (Join-Path $fixture 'tools') -Force
    Copy-Item (Join-Path $repoRoot 'tools\build_addons.ps1') $tools.FullName
    $helper = Join-Path $tools.FullName 'build_addons.ps1'
    $count = 0
    foreach ($scope in @('default', 'gdk-only', 'playfab-only', 'gameinput-only', 'addon-package')) {
        foreach ($version in @('2022', '2026')) {
            foreach ($configuration in @('Debug', 'Release')) {
                $script:Calls.Clear()
                $parameters = @{ Preset = $scope; Configuration = $configuration }
                # Omit the option for 2022 to cover the unchanged default.
                if ($version -eq '2026') { $parameters.VisualStudioVersion = $version }
                & $helper @parameters 6>$null
                Assert-Equal 2 $script:Calls.Count
                Assert-Equal '--preset' $script:Calls[0][0]
                Assert-Equal '--build --preset' ($script:Calls[1][0..1] -join ' ')
                $configure = Resolve-Preset $presets.configurePresets $script:Calls[0][1]
                $build = Resolve-Preset $presets.buildPresets $script:Calls[1][2]
                Assert-Equal $configure.name $build.configurePreset
                Assert-Equal $configuration $build.configuration
                $generator = if ($version -eq '2026') { 'Visual Studio 18 2026' } else { 'Visual Studio 17 2022' }
                Assert-Equal $generator $configure.generator
                Assert-Equal 'x64' $configure.architecture
                $target = if ($configuration -eq 'Release') { 'template_release' } else { 'template_debug' }
                Assert-Equal $target $configure.cacheVariables.GODOTCPP_TARGET
                $testHooks = if ($configuration -eq 'Release' -or $scope -eq 'addon-package') { 'OFF' } else { 'ON' }
                Assert-Equal $testHooks $configure.cacheVariables.GODOT_PLAYFAB_TEST_HOOKS_ENABLED
                $expectedDir = if ($scope -eq 'default') { 'build' } else { "build/$scope" }
                if ($version -eq '2026') {
                    $expectedDir = if ($scope -eq 'default') { 'build/vs2026' } else { "$expectedDir-vs2026" }
                }
                if ($configuration -eq 'Release') {
                    $expectedDir += if ($scope -eq 'default' -and $version -eq '2022') { '/release' } else { '-release' }
                }
                Assert-Equal "`${sourceDir}/$expectedDir" $configure.binaryDir

                $binaryDir = New-Item -ItemType Directory -Path (Join-Path $fixture $expectedDir) -Force
                Set-Content (Join-Path $binaryDir.FullName 'CMakeCache.txt') '# fixture'
                $script:Calls.Clear()
                & $helper @parameters 6>$null
                Assert-Equal 1 $script:Calls.Count
                Assert-Equal "--build --preset $($build.name)" ($script:Calls[0] -join ' ')
                $script:Calls.Clear()
                & $helper @parameters -Reconfigure 6>$null
                Assert-Equal 2 $script:Calls.Count
                $count++
            }
        }
    }
    Write-Host "PASS: $count build-helper cases (configure, cache reuse, reconfigure)."
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
