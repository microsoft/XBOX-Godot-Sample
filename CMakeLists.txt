cmake_minimum_required(VERSION 3.29)
if(POLICY CMP0162)
   cmake_policy(SET CMP0162 NEW)
endif()

project(godot_public_gdk_ext LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT EXISTS "${CMAKE_SOURCE_DIR}/godot-cpp/CMakeLists.txt")
    message(FATAL_ERROR
        "godot-cpp submodule not found. Run:\n"
        "  git submodule update --init --recursive")
endif()

if(NOT EXISTS "${CMAKE_SOURCE_DIR}/third_party/Gut/addons/gut/plugin.cfg")
    message(FATAL_ERROR
        "GUT submodule not found at third_party/Gut/. Run:\n"
        "  git submodule update --init --recursive")
endif()

if(NOT EXISTS "${CMAKE_SOURCE_DIR}/third_party/Gut-4.5/addons/gut/plugin.cfg")
    message(FATAL_ERROR
        "GUT (4.5-compatible) submodule not found at third_party/Gut-4.5/. Run:\n"
        "  git submodule update --init --recursive")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

set(GODOT_ADDONS_ROOT "${CMAKE_SOURCE_DIR}/addons")

# Per-sample directories. The tutorial samples have different addon
# ownership so they are tracked individually rather than as a single
# undifferentiated GODOT_SAMPLE_DIRS list:
#   - tutorial_gdk:         gdk, gdk_editortools       (GDK only)
#   - tutorial_playfab:     playfab                   (PlayFab only)
#   - tutorial_integrated:  gdk, playfab, gdk_editortools
#   - tutorial_gameinput:   gameinput only
# `GODOT_SAMPLE_DIRS` aggregates them all for tooling that walks every
# sample (e.g. the GodotExtensionCommon fallback path).
set(GODOT_SAMPLE_TUTORIAL_GDK_DIR         "${CMAKE_SOURCE_DIR}/sample/tutorial_gdk")
set(GODOT_SAMPLE_TUTORIAL_PLAYFAB_DIR     "${CMAKE_SOURCE_DIR}/sample/tutorial_playfab")
set(GODOT_SAMPLE_TUTORIAL_INTEGRATED_DIR  "${CMAKE_SOURCE_DIR}/sample/tutorial_integrated")
set(GODOT_SAMPLE_TUTORIAL_GAMEINPUT_DIR   "${CMAKE_SOURCE_DIR}/sample/tutorial_gameinput")

# C#/.NET tutorial samples. Each mirrors the GDScript tutorial of the same name
# scene-for-scene using the *_csharp facades, and has identical native-addon
# ownership, so it receives the same synced GDExtension binaries as its GDScript
# counterpart (the facades are thin managed wrappers over the shared native DLL,
# not a separate binding surface):
#   - tutorial_gdk_csharp:        gdk, gdk_editortools
#   - tutorial_playfab_csharp:    playfab
#   - tutorial_integrated_csharp: gdk, playfab, gdk_editortools
#   - tutorial_gameinput_csharp:  gameinput
set(GODOT_SAMPLE_TUTORIAL_GDK_CSHARP_DIR         "${CMAKE_SOURCE_DIR}/sample/tutorial_gdk_csharp")
set(GODOT_SAMPLE_TUTORIAL_PLAYFAB_CSHARP_DIR     "${CMAKE_SOURCE_DIR}/sample/tutorial_playfab_csharp")
set(GODOT_SAMPLE_TUTORIAL_INTEGRATED_CSHARP_DIR  "${CMAKE_SOURCE_DIR}/sample/tutorial_integrated_csharp")
set(GODOT_SAMPLE_TUTORIAL_GAMEINPUT_CSHARP_DIR   "${CMAKE_SOURCE_DIR}/sample/tutorial_gameinput_csharp")
set(GODOT_SAMPLE_DIRS
    ${GODOT_SAMPLE_TUTORIAL_GDK_DIR}
    ${GODOT_SAMPLE_TUTORIAL_PLAYFAB_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_DIR}
    ${GODOT_SAMPLE_TUTORIAL_GAMEINPUT_DIR}
    ${GODOT_SAMPLE_TUTORIAL_GDK_CSHARP_DIR}
    ${GODOT_SAMPLE_TUTORIAL_PLAYFAB_CSHARP_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_CSHARP_DIR}
    ${GODOT_SAMPLE_TUTORIAL_GAMEINPUT_CSHARP_DIR}
)

set(GODOT_TEST_HOST_DIRS
    "${CMAKE_SOURCE_DIR}/tests/godot/gdk"
    "${CMAKE_SOURCE_DIR}/tests/godot/playfab"
    "${CMAKE_SOURCE_DIR}/tests/godot/gameinput"
)

set(GODOT_PROJECT_DIRS
    ${GODOT_SAMPLE_DIRS}
    ${GODOT_TEST_HOST_DIRS}
)

option(GODOT_PLAYFAB_TEST_HOST_WITH_GDK
    "Mirror godot_gdk into the PlayFab test host for optional Xbox-backed compatibility tests"
    ON)

set(GODOT_GDK_PROJECT_DIRS
    ${GODOT_SAMPLE_TUTORIAL_GDK_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_DIR}
    ${GODOT_SAMPLE_TUTORIAL_GDK_CSHARP_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_CSHARP_DIR}
    "${CMAKE_SOURCE_DIR}/tests/godot/gdk"
)

if(GODOT_PLAYFAB_TEST_HOST_WITH_GDK)
    list(APPEND GODOT_GDK_PROJECT_DIRS
        "${CMAKE_SOURCE_DIR}/tests/godot/playfab"
    )
endif()

set(GODOT_PLAYFAB_PROJECT_DIRS
    ${GODOT_SAMPLE_TUTORIAL_PLAYFAB_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_DIR}
    ${GODOT_SAMPLE_TUTORIAL_PLAYFAB_CSHARP_DIR}
    ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_CSHARP_DIR}
    "${CMAKE_SOURCE_DIR}/tests/godot/playfab"
    "${CMAKE_SOURCE_DIR}/tests/godot/mp_test_client"
)

set(GODOT_GAMEINPUT_PROJECT_DIRS
    ${GODOT_SAMPLE_TUTORIAL_GAMEINPUT_DIR}
    ${GODOT_SAMPLE_TUTORIAL_GAMEINPUT_CSHARP_DIR}
    "${CMAKE_SOURCE_DIR}/tests/godot/gameinput"
)

set(GODOT_SAMPLE_GUT_HOST_DIRS)

set(GODOT_GUT_HOST_DIRS
    ${GODOT_SAMPLE_GUT_HOST_DIRS}
    ${GODOT_TEST_HOST_DIRS}
)

include(GodotExtensionCommon)

option(BUILD_GODOT_GDK "Build the godot_gdk addon" ON)
option(BUILD_GODOT_GAMEINPUT "Build the godot_gameinput addon" ON)
option(BUILD_GODOT_PLAYFAB "Build the godot_playfab addon" ON)
option(BUILD_GODOT_GDK_EDITORTOOLS "Sync the godot_gdk_editortools editor plugin into samples" ON)

if(BUILD_GODOT_GDK_EDITORTOOLS)
    set(GODOT_GDK_EDITORTOOLS_MIRROR_DIRS)
    set(GODOT_GDK_EDITORTOOLS_PROJECT_DIRS
        ${GODOT_SAMPLE_TUTORIAL_GDK_DIR}
        ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_DIR}
        ${GODOT_SAMPLE_TUTORIAL_GDK_CSHARP_DIR}
        ${GODOT_SAMPLE_TUTORIAL_INTEGRATED_CSHARP_DIR}
        "${CMAKE_SOURCE_DIR}/tests/godot/gdk"
    )

    foreach(sample_dir IN LISTS GODOT_GDK_EDITORTOOLS_PROJECT_DIRS)
        list(APPEND GODOT_GDK_EDITORTOOLS_MIRROR_DIRS
            "${sample_dir}/addons/godot_gdk_editortools"
        )
    endforeach()

    godot_addon_sync_directory(
        TARGET_NAME sync_godot_gdk_editortools
        SOURCE_DIR "${CMAKE_SOURCE_DIR}/addons/godot_gdk_editortools"
        MIRROR_DIRS ${GODOT_GDK_EDITORTOOLS_MIRROR_DIRS}
    )
endif()

option(GODOT_MSVC_HARDENING "Enable MSVC security flags and Release optimization" OFF)
option(GODOT_MSVC_ANALYSIS_DEBUG_OPTIMIZATION "Build isolated optimized Debug analysis artifacts" OFF)
set(GODOT_MSVC_SOURCELINK_FILE "" CACHE FILEPATH "SourceLink map for addon PDBs")
set(GODOT_PRIVATE_CPP_ROOT "" CACHE PATH "godot-cpp package root; empty builds the submodule")
if(GODOT_MSVC_ANALYSIS_DEBUG_OPTIMIZATION AND
   (NOT GODOT_MSVC_HARDENING OR NOT GODOTCPP_TARGET STREQUAL "template_debug" OR GODOT_PRIVATE_CPP_ROOT))
    message(FATAL_ERROR "Debug analysis requires hardened source-built template_debug.")
endif()
if(GODOT_MSVC_HARDENING)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        message(FATAL_ERROR "GODOT_MSVC_HARDENING requires MSVC.")
    endif()
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _ipo_supported OUTPUT _ipo_error LANGUAGES CXX)
    if(NOT _ipo_supported)
        message(FATAL_ERROR "MSVC hardening requires IPO: ${_ipo_error}")
    endif()
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("/guard:cast" _godot_castguard_supported)
    if(NOT _godot_castguard_supported)
        message(FATAL_ERROR "MSVC hardening requires a compiler with /guard:cast support.")
    endif()
endif()
if(GODOT_PRIVATE_CPP_ROOT)
    include(GodotCppPackage)
else()
    add_subdirectory(godot-cpp)
    if(GODOT_MSVC_HARDENING)
        godot_configure_msvc_hardening(godot-cpp)
    endif()
endif()

# godot-cpp's GODOTCPP_TARGET is a configure-time cache string, so a single
# binary directory can only ever build one configuration correctly. Each addon
# calls godot_cpp_config_guard() on its own target (add_custom_command(TARGET)
# must run in the directory that created the target).
include(GodotCppConfigGuard)

if(BUILD_GODOT_GDK)
    add_subdirectory(addons/godot_gdk)
endif()

if(BUILD_GODOT_GAMEINPUT)
    add_subdirectory(addons/godot_gameinput)
endif()

if(BUILD_GODOT_PLAYFAB)
    add_subdirectory(addons/godot_playfab)
endif()

# ── GUT mirror ───────────────────────────────────────────────────
# GUT lives as a git submodule at `third_party/Gut/` (upstream
# bitwes/Gut, pinned to v9.6.0). The GUT plugin source is at
# `third_party/Gut/addons/gut/` (the upstream repo's own addon layout).
# Mirror that single source into the coverage hosts that run headless
# GUT suites. Demo/sample projects are intentionally not coverage hosts.
godot_addon_mirror_test_support(
    SOURCE_DIR  "${CMAKE_SOURCE_DIR}/third_party/Gut/addons/gut"
    DEST_SUBDIR "gut"
    HOST_DIRS
        ${GODOT_GUT_HOST_DIRS}
)

# ── GUT (4.5-compatible) mirror ──────────────────────────────────
# GUT 9.6.0 hard-requires Godot 4.6+ (`required_godot_version = '4.6'`), so
# it cannot run on the Godot 4.5.x test leg. `third_party/Gut-4.5/` is a
# second submodule pinned to bitwes/Gut b366b70 (v9.5.0 + the #778
# `is_push_warning` fix, still `required_godot_version = '4.5'`), which runs
# on Godot 4.5.x AND matches 9.6.0's behavior of not failing tests on
# push_warning(). Mirror it into the same hosts as a sibling `addons/gut-4.5`
# directory. The default `addons/gut` stays 9.6.0; run-offline-tier swaps in
# this copy only for Godot 4.5.x legs (see .github/actions/run-offline-tier).
godot_addon_mirror_test_support(
    SOURCE_DIR  "${CMAKE_SOURCE_DIR}/third_party/Gut-4.5/addons/gut"
    DEST_SUBDIR "gut-4.5"
    HOST_DIRS
        ${GODOT_GUT_HOST_DIRS}
)

# ── Shared GUT base classes mirror (Wave 2) ──────────────────────
# `addons/godot_gdk/tests_support/bases/` is the single source of truth for
# the shared test_env + GUT base classes (gdk / playfab / gameinput). Mirror
# into the same coverage hosts as GUT itself so suites can do
# `extends "res://addons/godot_gdk_tests/<base>.gd"`. Pong is intentionally
# absent — it is not a coverage host.
godot_addon_mirror_test_support(
    SOURCE_DIR  "${CMAKE_SOURCE_DIR}/addons/godot_gdk/tests_support/bases"
    DEST_SUBDIR "godot_gdk_tests"
    HOST_DIRS
        ${GODOT_GUT_HOST_DIRS}
)

# ── C++ unit tests (doctest) + libFuzzer targets ─────────────────
# GDK_BUILD_TESTS: builds gdk_unit_tests (doctest; no GDK SDK needed).
# GDK_BUILD_FUZZ_TARGETS: builds libFuzzer targets (requires clang-cl; use
#   the 'fuzz' preset). Either flag opens tests/cpp.
option(GDK_BUILD_TESTS        "Build C++ unit tests (doctest)"                                      ON)
option(GDK_BUILD_FUZZ_TARGETS "Build libFuzzer fuzz targets (requires clang-cl; use 'fuzz' preset)" OFF)
if(GDK_BUILD_TESTS OR GDK_BUILD_FUZZ_TARGETS)
    add_subdirectory(tests/cpp)
endif()
