#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'Native build-policy tests require Windows and MSVC.' }
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$fixture = Join-Path $root "build\bp-$([guid]::NewGuid().ToString('N').Substring(0, 8))"
New-Item -ItemType Directory -Path $fixture -Force | Out-Null
function Invoke-CMake([string[]]$Arguments, [string]$ExpectedError = '') {
    $output = & cmake @Arguments 2>&1
    $code = $LASTEXITCODE
    if ($ExpectedError) {
        if ($code -eq 0 -or ($output -join "`n") -notlike "*$ExpectedError*") {
            throw "Expected CMake rejection '$ExpectedError': $output"
        }
    } elseif ($code -ne 0) { throw "CMake failed: $output" }
    $global:LASTEXITCODE = 0
}
try {
    $cmakeRoot = (Join-Path $root 'cmake').Replace('\', '/')
    $package = Join-Path $fixture 'package'
    New-Item -ItemType Directory -Path (Join-Path $fixture 'tools\ci') -Force | Out-Null
    Copy-Item "$root\tools\ci\merge_sourcelink.ps1" (Join-Path $fixture 'tools\ci')
    $producer = Join-Path $fixture 'producer'
    New-Item -ItemType Directory -Path $producer -Force | Out-Null
    'int fixture_value() { return 42; }' | Set-Content (Join-Path $producer 'value.cpp')
    @'
cmake_minimum_required(VERSION 3.29)
project(package_fixture LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
add_library(fixture STATIC value.cpp)
'@ | Set-Content (Join-Path $producer 'CMakeLists.txt')
    Invoke-CMake @('-S', $producer, '-B', "$producer\build", '-G', 'Visual Studio 17 2022', '-A', 'x64')
    foreach ($config in @('Debug', 'Release')) {
        Invoke-CMake @('--build', "$producer\build", '--config', $config)
        $configDir = Join-Path $package "$config\lib\cmake\GodotCpp"
        New-Item -ItemType Directory -Path $configDir -Force | Out-Null
        Copy-Item "$producer\build\$config\fixture.lib" (Join-Path $package "$config\lib\fixture.lib")
        $target = if ($config -eq 'Debug') { 'template_debug' } else { 'template_release' }
        $template = @'
foreach(identity SOURCE API INTERFACE MITIGATION)
    if(NOT DEFINED GODOTCPP_EXPECTED_${identity})
        message(FATAL_ERROR "Missing expected identity")
    endif()
endforeach()
if(NOT GODOTCPP_EXPECTED_SOURCE STREQUAL "1111111111111111111111111111111111111111" OR
   NOT GODOTCPP_EXPECTED_API STREQUAL "2222222222222222222222222222222222222222222222222222222222222222" OR
   NOT GODOTCPP_EXPECTED_INTERFACE STREQUAL "3333333333333333333333333333333333333333333333333333333333333333")
    message(FATAL_ERROR "godot-cpp source/API identity mismatch.")
endif()
if(NOT GODOTCPP_EXPECTED_MITIGATION STREQUAL "sdl-cfg-spectre-castguard-ltcg-cet-sourcelink-v2")
    message(FATAL_ERROR "godot-cpp mitigation policy mismatch.")
endif()
if(NOT CMAKE_MSVC_RUNTIME_LIBRARY STREQUAL "MultiThreadedDLL" OR
   NOT GODOTCPP_PRECISION STREQUAL "single" OR NOT GODOTCPP_TARGET STREQUAL "@TARGET@")
    message(FATAL_ERROR "godot-cpp ABI mismatch.")
endif()
if(NOT CMAKE_CONFIGURATION_TYPES STREQUAL "@CONFIG@")
    message(FATAL_ERROR "Package configuration mismatch.")
endif()
add_library(godot::cpp STATIC IMPORTED GLOBAL)
set_target_properties(godot::cpp PROPERTIES
    IMPORTED_CONFIGURATIONS "@CONFIG@"
    IMPORTED_LOCATION_@UPPER@ "${CMAKE_CURRENT_LIST_DIR}/../../fixture.lib"
    GODOTCPP_PLATFORM windows GODOTCPP_TARGET "@TARGET@"
    GODOTCPP_ARCH x86_64 GODOTCPP_PRECISION single
    GODOTCPP_SUFFIX ".windows.@TARGET@.x86_64"
    GODOTCPP_SUFFIX_GENEX "windows.@TARGET@.x86_64")
add_library(godot-cpp ALIAS godot::cpp)
function(godot_cpp_apply_link_policy target)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "godot_cpp_apply_link_policy requires an existing consumer target.")
    endif()
    target_compile_options(${target} PRIVATE /sdl /guard:cf /Zi)
    target_link_options(${target} PRIVATE /guard:cf /CETCOMPAT /DEBUG:FULL)
    if("@CONFIG@" STREQUAL "Release")
        target_compile_options(${target} PRIVATE /guard:cast)
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${target}-godot-cpp-sourcelink.json"
        CONTENT "{\"documents\":{\"producer/*\":\"https://example.test/source/*\"}}")
    target_link_options(${target} PRIVATE "/SOURCELINK:${CMAKE_CURRENT_BINARY_DIR}/${target}-godot-cpp-sourcelink.json")
endfunction()
'@
        $template.Replace('@CONFIG@', $config).Replace('@UPPER@', $config.ToUpperInvariant()).Replace('@TARGET@', $target) |
            Set-Content (Join-Path $configDir 'GodotCppConfig.cmake')
    }
    Get-ChildItem $package -File -Recurse | ForEach-Object {
        "$((Get-FileHash $_.FullName).Hash.ToLowerInvariant())  $([IO.Path]::GetRelativePath($package, $_.FullName))"
    } | Set-Content (Join-Path $package 'SHA256SUMS.txt')
    $consumerMap = Join-Path $fixture 'consumer.json'
    '{"documents":{"consumer/*":"https://example.test/consumer/*"}}' | Set-Content $consumerMap
    $scidSource = Get-Content "$root\addons\godot_gdk\src\xbox_leaderboards.cpp" -Raw
    $copy = [regex]::Match($scidSource, 'const size_t scid_length = [^\r\n]+;\s*std::memcpy\([^\r\n]+;').Value
    if (-not $copy) { throw 'Production bounded SCID copy not found.' }
    $nativeSource = @'
#include <algorithm>
#include <cstring>
#include <cassert>
constexpr size_t XBL_SCID_LENGTH = 37;
void check(const char *input) {
    struct { char scid[XBL_SCID_LENGTH]; } m_query{};
    struct { const char *value; const char *get_data() const { return value; } } scid_utf8{input};
    @COPY@
    m_query.scid[XBL_SCID_LENGTH - 1] = '\0';
    const size_t length = std::min(std::strlen(input), XBL_SCID_LENGTH - 1);
    assert(std::memcmp(m_query.scid, input, length) == 0);
    for (size_t i = length; i < XBL_SCID_LENGTH; ++i) assert(m_query.scid[i] == '\0');
}
extern int fixture_value();
int main() {
    check(""); check("a"); check("01234567890123456789012345678901234");
    check("012345678901234567890123456789012345");
    check("0123456789012345678901234567890123456");
    check("01234567890123456789012345678901234567890123456789");
    return fixture_value() == 42 ? 0 : 1;
}
'@
    $nativeSource.Replace('@COPY@', $copy) | Set-Content (Join-Path $fixture 'main.cpp')
    'extern "C" __declspec(dllexport) int callback() { return 12; }' | Set-Content (Join-Path $fixture 'addon.cpp')
    @'
cmake_minimum_required(VERSION 3.29)
project(consumer_fixture LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG "Release;")
set(GODOT_ADDONS_ROOT "${CMAKE_BINARY_DIR}/addons")
set(GODOT_PROJECT_DIRS "${CMAKE_BINARY_DIR}/host")
list(APPEND CMAKE_MODULE_PATH "@CMAKE_ROOT@")
include(GodotExtensionCommon)
if(GODOT_PRIVATE_CPP_ROOT)
    include(GodotCppPackage)
    get_target_property(mapping godot::cpp MAP_IMPORTED_CONFIG_DEBUG)
    if(NOT mapping STREQUAL "Debug")
        message(FATAL_ERROR "Debug mapping not exact.")
    endif()
    add_executable(copy_check main.cpp)
    target_compile_options(copy_check PRIVATE /sdl /W4 /WX /UNDEBUG)
    target_link_libraries(copy_check PRIVATE godot::cpp)
endif()
add_library(addon SHARED addon.cpp)
godot_addon_configure_target(TARGET addon ADDON_NAME fixture)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/artifact-$<CONFIG>.txt" CONTENT "$<TARGET_FILE:addon>")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/flags-$<CONFIG>.txt"
    CONTENT "$<TARGET_GENEX_EVAL:addon,$<TARGET_PROPERTY:addon,COMPILE_OPTIONS>>")
'@.Replace('@CMAKE_ROOT@', $cmakeRoot) | Set-Content (Join-Path $fixture 'CMakeLists.txt')
    $argsBase = @('-S', $fixture, '-G', 'Visual Studio 17 2022', '-A', 'x64',
        "-DGODOT_PRIVATE_CPP_ROOT=$package", "-DGODOT_MSVC_SOURCELINK_FILE=$consumerMap",
        '-DGODOTCPP_EXPECTED_SOURCE=1111111111111111111111111111111111111111',
        '-DGODOTCPP_EXPECTED_API=2222222222222222222222222222222222222222222222222222222222222222',
        '-DGODOTCPP_EXPECTED_INTERFACE=3333333333333333333333333333333333333333333333333333333333333333',
        '-DGODOTCPP_EXPECTED_MITIGATION=sdl-cfg-spectre-castguard-ltcg-cet-sourcelink-v2')
    foreach ($config in @('Debug', 'Release')) {
        '{"documents":{"consumer/*":"https://example.test/consumer/*"}}' | Set-Content $consumerMap
        $target = if ($config -eq 'Debug') { 'template_debug' } else { 'template_release' }
        $build = Join-Path $fixture "consumer-$config"
        Invoke-CMake ($argsBase + @('-B', $build, "-DGODOTCPP_TARGET=$target"))
        Invoke-CMake @('--build', $build, '--config', $config)
        & "$build\$config\copy_check.exe"
        if ($LASTEXITCODE -ne 0) { throw "SCID copy/native package check failed: $config" }
        $addonArtifact = (Get-Content "$build\artifact-$config.txt" -Raw).Trim()
        $map = Get-Content "$build\addon-merged-sourcelink.json" -Raw | ConvertFrom-Json -AsHashtable
        if ($map.documents.Count -ne 2) { throw 'Package SourceLink merge lost sources.' }
        Start-Sleep -Milliseconds 1100
        '{"documents":{"consumer/updated.cpp":"https://example.test/updated.cpp"}}' | Set-Content $consumerMap
        Invoke-CMake @('--build', $build, '--config', $config)
        $map = Get-Content "$build\addon-merged-sourcelink.json" -Raw | ConvertFrom-Json -AsHashtable
        if (-not $map.documents.Contains('consumer/updated.cpp')) {
            throw "Consumer SourceLink changes did not regenerate and relink: $config"
        }
        $producerMap = Join-Path $build 'addon-godot-cpp-sourcelink.json'
        Start-Sleep -Milliseconds 1100
        '{"documents":{"producer/updated.cpp":"https://example.test/producer-updated.cpp"}}' |
            Set-Content $producerMap
        Invoke-CMake @('--build', $build, '--config', $config)
        $map = Get-Content "$build\addon-merged-sourcelink.json" -Raw | ConvertFrom-Json -AsHashtable
        if (-not $map.documents.Contains('producer/updated.cpp')) {
            throw "Producer SourceLink changes did not regenerate and relink: $config"
        }
        $mergeScript = Join-Path $fixture 'tools\ci\merge_sourcelink.ps1'
        $linkTime = (Get-Item -LiteralPath $addonArtifact).LastWriteTimeUtc
        Start-Sleep -Milliseconds 1100
        Add-Content -LiteralPath $mergeScript -Value '# Modified to test the link dependency.'
        Invoke-CMake @('--build', $build, '--config', $config)
        if ((Get-Item -LiteralPath $addonArtifact).LastWriteTimeUtc -le $linkTime) {
            throw "Merge-script changes did not relink the addon: $config"
        }
        Start-Sleep -Milliseconds 1100
        '{"documents":{"producer/updated.cpp":"https://example.test/conflicting.cpp"}}' |
            Set-Content $consumerMap
        Invoke-CMake @('--build', $build, '--config', $config) 'Conflicting SourceLink'
    }
    Invoke-CMake ($argsBase + @('-B', "$fixture\bad-source", '-DGODOTCPP_TARGET=template_debug',
        '-DGODOTCPP_EXPECTED_SOURCE=wrong')) 'identity mismatch'
    Invoke-CMake ($argsBase + @('-B', "$fixture\bad-mitigation", '-DGODOTCPP_TARGET=template_debug',
        '-DGODOTCPP_EXPECTED_MITIGATION=wrong')) 'mitigation policy mismatch'
    Invoke-CMake ($argsBase + @('-B', "$fixture\bad-api", '-DGODOTCPP_TARGET=template_debug',
        '-DGODOTCPP_EXPECTED_API=wrong')) 'identity mismatch'
    Invoke-CMake ($argsBase + @('-B', "$fixture\bad-interface", '-DGODOTCPP_TARGET=template_debug',
        '-DGODOTCPP_EXPECTED_INTERFACE=wrong')) 'identity mismatch'
    Invoke-CMake ($argsBase + @('-B', "$fixture\missing-api", '-DGODOTCPP_TARGET=template_debug',
        '-DGODOTCPP_EXPECTED_API=')) 'requires GODOTCPP_EXPECTED_API'
    Invoke-CMake ($argsBase + @('-B', "$fixture\bad-target", '-DGODOTCPP_TARGET=editor')) 'supports only'
    Invoke-CMake @('--build', "$fixture\consumer-Debug", '--config', 'Release') 'Release'
    foreach ($mode in @('normal', 'hardened', 'analysis')) {
        $build = Join-Path $fixture $mode
        $flags = @()
        if ($mode -ne 'normal') { $flags += '-DGODOT_MSVC_HARDENING=ON' }
        if ($mode -eq 'analysis') { $flags += '-DGODOT_MSVC_ANALYSIS_DEBUG_OPTIMIZATION=ON' }
        Invoke-CMake (@('-S', $fixture, '-B', $build, '-G', 'Visual Studio 17 2022', '-A', 'x64') + $flags)
        foreach ($config in @('Debug', 'Release')) {
            Invoke-CMake @('--build', $build, '--config', $config)
            $artifact = (Get-Content "$build\artifact-$config.txt" -Raw).Trim()
            if (-not (Test-Path -LiteralPath $artifact)) { throw "Missing $mode artifact." }
            if ($mode -eq 'analysis' -and (Test-Path "$build\host\addons\fixture\bin")) {
                throw 'Analysis artifacts overwrote normal host output.'
            }
        }
        $flags = Get-Content "$build\flags-Release.txt" -Raw
        if ($mode -eq 'normal' -and $flags -match '/guard:cast') { throw 'Hardening leaked into normal builds.' }
        if ($mode -ne 'normal' -and ($flags -notmatch '/guard:cast' -or $flags -notmatch '/Qspectre')) {
            throw 'Release hardening flags missing.'
        }
    }
    Write-Host 'Build policy tests passed: package builds, exact mapping, identity rejection, SCID boundaries, hardening and analysis isolation.'
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
