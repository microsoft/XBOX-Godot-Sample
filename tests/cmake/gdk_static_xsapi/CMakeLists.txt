cmake_minimum_required(VERSION 3.29)
project(gdk_static_xsapi NONE)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(GDK_DEPENDENCIES_MODULE "${REPO_ROOT}/cmake/GDKDependencies.cmake" CACHE FILEPATH "")

include("${GDK_DEPENDENCIES_MODULE}")
set(BUILD_GODOT_PLAYFAB OFF)
set(_sdk "${CMAKE_CURRENT_BINARY_DIR}/sdk/windows")
foreach(_file IN ITEMS
        include/XGameRuntime.h
        lib/x64/xgameruntime.lib
        "lib/x64/Microsoft.Xbox.Services.142.C.lib"
        lib/x64/libHttpClient.lib bin/x64/libHttpClient.dll
        lib/x64/XCurl.lib bin/x64/XCurl.dll
        lib/x64/GameChat2.lib bin/x64/GameChat2.dll)
    get_filename_component(_directory "${_sdk}/${_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${_directory}")
    file(WRITE "${_sdk}/${_file}" "")
endforeach()

# The October 2025 GDK ships only the v142 XSAPI library. This static SDK
# surface must configure without either Thunks DLL
# or its import library.
_gdk_define_installed_targets("${_sdk}")
get_target_property(_type Xbox::XSAPI TYPE)
get_target_property(_library Xbox::XSAPI IMPORTED_LOCATION)
if(NOT _type STREQUAL "STATIC_LIBRARY" OR
        NOT _library STREQUAL "${_sdk}/lib/x64/Microsoft.Xbox.Services.142.C.lib")
    message(FATAL_ERROR "Expected static XSAPI 142; got ${_type}: ${_library}")
endif()
