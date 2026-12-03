#Requires -Version 7.0
<#
.SYNOPSIS
    Configure-only integration check against pinned godot-cpp. Requires MSVC,
    CMake and Python, but no SDK restore or native build.
#>
[CmdletBinding()]
param(
    [string]$PythonExecutable = (Get-Command python -ErrorAction Stop).Source,
    [string]$Generator = 'Visual Studio 17 2022'
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
# Keep MSVC's try-compile tracking paths below the Windows path limit.
$fixture = Join-Path $repoRoot "build\ci-$([guid]::NewGuid().ToString('N').Substring(0, 8))"

function Configure([string]$Workers, [switch]$ExpectFailure) {
    $arguments = @('-S', $fixture, '-B', (Join-Path $fixture 'out'), '-G', $Generator, '-A', 'x64',
        "-DREPO_ROOT:PATH=$($repoRoot.Replace('\', '/'))",
        "-DPython3_EXECUTABLE:FILEPATH=$PythonExecutable", "-DGODOT_MSVC_COMPILER_WORKERS:STRING=$Workers")
    $output = & cmake @arguments 2>&1
    if ($ExpectFailure) {
        if ($LASTEXITCODE -eq 0 -or "$output" -notlike '*integer from 1 to 65536*') {
            throw "Expected worker validation failure for '$Workers': $output"
        }
    } elseif ($LASTEXITCODE -ne 0) {
        throw "CMake configure failed: $output"
    }
}

try {
    New-Item -ItemType Directory -Path $fixture -Force | Out-Null
    @'
cmake_minimum_required(VERSION 3.29)
project(compiler_inputs LANGUAGES CXX)
include("${REPO_ROOT}/cmake/GodotMsvcWorkers.cmake")
add_subdirectory("${REPO_ROOT}/godot-cpp" godot-cpp)
godot_configure_msvc_workers()
include("${REPO_ROOT}/cmake/GodotExtensionCommon.cmake")
add_library(addon SHARED dummy.cpp)
target_link_libraries(addon PRIVATE godot-cpp)
set(godot-cpp_SOURCE_DIR "${REPO_ROOT}/godot-cpp")
godot_addon_doc_sources(TARGET addon ADDON_NAME addon
    SOURCES "${REPO_ROOT}/addons/godot_gameinput/doc_classes/GameInput.xml")
'@ | Set-Content (Join-Path $fixture 'CMakeLists.txt')
    Set-Content (Join-Path $fixture 'dummy.cpp') 'void compiler_inputs_fixture() {}'
    Configure ''
    $projectFile = Join-Path $fixture 'out\godot-cpp\godot-cpp.vcxproj'
    [xml]$baseline = Get-Content $projectFile -Raw
    $baselineWorkers = $baseline.SelectSingleNode("//*[local-name()='ClCompile']/*[local-name()='ProcessorNumber']").InnerText
    Configure '2'
    foreach ($file in @($projectFile, (Join-Path $fixture 'out\addon.vcxproj'))) {
        [xml]$project = Get-Content $file -Raw
        $options = @($project.SelectNodes("//*[local-name()='ItemDefinitionGroup']/*[local-name()='ClCompile']"))
        if ($options.Count -eq 0) { throw "No compiler options in $file" }
        foreach ($option in $options) {
            # CMake translates /MP2 into these MSBuild fields, not AdditionalOptions.
            if ($option.MultiProcessorCompilation -ne 'true' -or $option.ProcessorNumber -ne '2' -or
                $option.AdditionalOptions -match '/MP') {
                throw "Expected effective /MP2 without competing flags in $file, got: $($option.InnerXml)"
            }
        }
    }
    $pythonPath = $PythonExecutable.Replace('/', '\')
    foreach ($file in @((Join-Path $fixture 'out\godot-cpp\generate_bindings.vcxproj'),
            (Join-Path $fixture 'out\addon_generate_doc_source.vcxproj'))) {
        [xml]$project = Get-Content $file -Raw
        $commands = @($project.SelectNodes("//*[local-name()='CustomBuild']/*[local-name()='Command']"))
        if (-not @($commands | Where-Object { $_.InnerText.Replace('/', '\').Contains($pythonPath) }).Count) {
            throw "Selected Python missing from generated commands in $file."
        }
    }
    Configure ''
    [xml]$restored = Get-Content $projectFile -Raw
    $restoredWorkers = $restored.SelectSingleNode("//*[local-name()='ClCompile']/*[local-name()='ProcessorNumber']").InnerText
    if ($restoredWorkers -ne $baselineWorkers) {
        throw 'Clearing the override did not restore upstream defaults.'
    }
    foreach ($invalid in @('0', '-1', '1.5', 'abc', '65537', '999999999999999999999999')) {
        Configure $invalid -ExpectFailure
    }
    Write-Host "PASS: generated godot-cpp/addon projects use effective /MP2 without competing flags; clearing restores /MP$baselineWorkers; selected Python reaches bindings and docs; invalid counts rejected."
} finally {
    if (Test-Path $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
