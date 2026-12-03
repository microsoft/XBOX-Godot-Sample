#Requires -Version 7.0
<#
.SYNOPSIS
    Offline build-helper and preset contract tests. No compiler or SDK required.
#>
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$presets = Get-Content (Join-Path $repoRoot 'CMakePresets.json') -Raw | ConvertFrom-Json -AsHashtable
$fixture = Join-Path $repoRoot "build\test-fixtures\godot-build-helper-$([guid]::NewGuid())"
$script:Calls = [System.Collections.Generic.List[object]]::new()

function Assert-Equal($Expected, $Actual) {
    if ($Expected -ne $Actual) { throw "Expected '$Expected', got '$Actual'." }
}

function Assert-Throws([scriptblock]$Action, [string]$Message) {
    try { & $Action } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        return
    }
    throw "Expected an error containing '$Message'."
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

    $python = Join-Path $fixture 'selected python.cmd'
    Set-Content $python "@echo off`r`necho godot-build-python-ok`r`nexit /b 0"
    $badPython = Join-Path $fixture 'not-python.cmd'
    Set-Content $badPython "@echo off`r`nexit /b 1"
    $cacheFile = Join-Path $fixture 'build\CMakeCache.txt'
    foreach ($cache in @(
        '# no interpreter cached',
        'Python3_EXECUTABLE:FILEPATH=C:/other/python.exe',
        "Python3_EXECUTABLE:FILEPATH=$python`n_Python3_EXECUTABLE:INTERNAL=C:/other/python.exe",
        "_Python3_EXECUTABLE:INTERNAL=$($python.Replace('\', '/'))",
        "Python3_EXECUTABLE:FILEPATH=$python"
    )) {
        Set-Content $cacheFile $cache
        $script:Calls.Clear()
        & $helper -PythonExecutable $python 6>$null
        $same = $cache -like '*selected python.cmd'
        Assert-Equal $(if ($same) { 1 } else { 2 }) $script:Calls.Count
        if (-not $same) {
            Assert-Equal "-DPython3_EXECUTABLE:FILEPATH=$python" $script:Calls[0][2]
        }
    }
    $script:Calls.Clear()
    & $helper -Preset addon-package -Configuration Release -Reconfigure -PythonExecutable $python 6>$null
    Assert-Equal '--preset addon-package-release' ($script:Calls[0][0..1] -join ' ')
    Assert-Equal "-DPython3_EXECUTABLE:FILEPATH=$python" $script:Calls[0][2]
    foreach ($invalid in @((Join-Path $fixture 'missing.exe'), $fixture, $badPython)) {
        $script:Calls.Clear()
        Assert-Throws { & $helper -PythonExecutable $invalid -Clean 6>$null } 'PythonExecutable must'
        Assert-Equal 0 $script:Calls.Count
        Assert-Equal $true (Test-Path $cacheFile)
    }
    Write-Host 'PASS: Python input validation, cache reuse/mismatch, and package configure propagation.'
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
