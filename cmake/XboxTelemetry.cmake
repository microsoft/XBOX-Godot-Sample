# Initialization telemetry wiring shared by godot_gdk and godot_playfab.
#
# GODOT_ADDON_TELEMETRY (default OFF)
#   OFF: the addons compile no-op telemetry hooks. Public and contributor builds use this.
#   ON:  the addons collect the Microsoft.Gaming.GDKMiddleware.SdkComponentInitialized 1.0.0
#        event in eligible development sessions and ship the Microsoft.Xbox.Telemetry client
#        beside each addon. Configure fails if the package is missing; it never falls back.
# GODOT_ADDON_TELEMETRY_UPLOAD (default OFF, requires GODOT_ADDON_TELEMETRY)
#   OFF: the event is only written to the verbose log as a local preview.
#   ON:  the event is sent through Microsoft.Xbox.Telemetry. No preset sets this.
#
# The Microsoft.Xbox.Telemetry package comes from an internal feed. tools/fetch_xbox_telemetry.ps1
# extracts it (and Microsoft.VCRTForwarders.140) into GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR.

option(GODOT_ADDON_TELEMETRY "Build initialization telemetry into godot_gdk and godot_playfab (requires Microsoft.Xbox.Telemetry)" OFF)
option(GODOT_ADDON_TELEMETRY_UPLOAD "Send initialization telemetry through Microsoft.Xbox.Telemetry (requires GODOT_ADDON_TELEMETRY)" OFF)
set(GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR "${CMAKE_SOURCE_DIR}/build/packages" CACHE PATH
    "Directory holding extracted Microsoft.Xbox.Telemetry and Microsoft.VCRTForwarders.140 packages")

if(GODOT_ADDON_TELEMETRY_UPLOAD AND NOT GODOT_ADDON_TELEMETRY)
    message(FATAL_ERROR "GODOT_ADDON_TELEMETRY_UPLOAD=ON requires GODOT_ADDON_TELEMETRY=ON.")
endif()

set(_xbox_telemetry_lib "${GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR}/Microsoft.Xbox.Telemetry/build/native/lib/x64")
set(_xbox_telemetry_forwarders "${GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR}/Microsoft.VCRTForwarders.140/runtimes/win10-x64/native/release")
set(_xbox_telemetry_runtime_files
    "${_xbox_telemetry_lib}/Microsoft.Xbox.Telemetry.dll"
    "${_xbox_telemetry_forwarders}/msvcp140_app.dll"
    "${_xbox_telemetry_forwarders}/vcruntime140_app.dll"
    "${_xbox_telemetry_forwarders}/vcruntime140_1_app.dll")

if(GODOT_ADDON_TELEMETRY)
    foreach(_file IN LISTS _xbox_telemetry_runtime_files)
        if(NOT EXISTS "${_file}")
            message(FATAL_ERROR
                "GODOT_ADDON_TELEMETRY=ON requires the Microsoft.Xbox.Telemetry and Microsoft.VCRTForwarders.140 "
                "packages, but ${_file} is missing.\n"
                "Run tools/fetch_xbox_telemetry.ps1 (internal feed access required) or set "
                "GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR, or configure with GODOT_ADDON_TELEMETRY=OFF.")
        endif()
    endforeach()
endif()

# initialization_telemetry_configure(
#     TARGET <addon target> ADDON_NAME <addon and component identifier>
#     PROJECT_DIRS <dirs...>)
function(initialization_telemetry_configure)
    cmake_parse_arguments(ARG "" "TARGET;ADDON_NAME" "PROJECT_DIRS" ${ARGN})
    set(root "${CMAKE_SOURCE_DIR}/addons/initialization_telemetry")

    target_sources(${ARG_TARGET} PRIVATE "${root}/godot_telemetry.cpp")
    if(NOT GODOT_ADDON_TELEMETRY)
        target_compile_definitions(${ARG_TARGET} PRIVATE GODOT_ADDON_TELEMETRY=0 GODOT_ADDON_TELEMETRY_UPLOAD=0)
        return()
    endif()

    target_sources(${ARG_TARGET} PRIVATE "${root}/telemetry_event.cpp")
    target_include_directories(${ARG_TARGET} PRIVATE "${root}")

    set(plugin_cfg "${CMAKE_CURRENT_SOURCE_DIR}/plugin.cfg")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${plugin_cfg}")
    file(STRINGS "${plugin_cfg}" version REGEX "^version=\"[^\"]+\"$")
    string(REGEX REPLACE "^version=\"([^\"]+)\"$" "\\1" version "${version}")
    if(NOT version MATCHES "^[0-9]+(\\.[0-9]+)?(\\.[0-9]+)?(\\.[0-9]+)?$")
        message(FATAL_ERROR "${ARG_ADDON_NAME}/plugin.cfg version must be numeric (major[.minor[.patch[.revision]]]) for telemetry")
    endif()
    target_compile_definitions(${ARG_TARGET} PRIVATE
        GODOT_ADDON_TELEMETRY=1
        "SDK_COMPONENT_ID=\"${ARG_ADDON_NAME}\""
        "SDK_COMPONENT_VERSION=\"${version}\"")

    if(GODOT_ADDON_TELEMETRY_UPLOAD)
        target_sources(${ARG_TARGET} PRIVATE "${root}/telemetry_transport.cpp")
        target_compile_definitions(${ARG_TARGET} PRIVATE GODOT_ADDON_TELEMETRY_UPLOAD=1)
        message(STATUS "${ARG_ADDON_NAME}: initialization telemetry sends through Microsoft.Xbox.Telemetry")
    else()
        target_compile_definitions(${ARG_TARGET} PRIVATE GODOT_ADDON_TELEMETRY_UPLOAD=0)
        message(STATUS "${ARG_ADDON_NAME}: initialization telemetry builds a local preview only (upload OFF)")
    endif()

    # The addon never links the client: the transport loads it at run time, so the addon DLL
    # still loads where the client is absent.
    godot_addon_copy_runtime_files(
        TARGET ${ARG_TARGET}
        ADDON_NAME ${ARG_ADDON_NAME}
        PROJECT_DIRS ${ARG_PROJECT_DIRS}
        FILES ${_xbox_telemetry_runtime_files})
endfunction()
