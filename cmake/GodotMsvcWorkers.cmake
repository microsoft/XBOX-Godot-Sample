set(GODOT_MSVC_COMPILER_WORKERS "" CACHE STRING
    "Optional MSVC /MP worker count (1-65536); empty preserves godot-cpp defaults")

if(NOT GODOT_MSVC_COMPILER_WORKERS STREQUAL "")
    if(NOT GODOT_MSVC_COMPILER_WORKERS MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "GODOT_MSVC_COMPILER_WORKERS must be empty or an integer from 1 to 65536.")
    endif()
    string(LENGTH "${GODOT_MSVC_COMPILER_WORKERS}" _worker_digits)
    if(_worker_digits GREATER 5 OR GODOT_MSVC_COMPILER_WORKERS GREATER 65536)
        message(FATAL_ERROR "GODOT_MSVC_COMPILER_WORKERS must be empty or an integer from 1 to 65536.")
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        message(FATAL_ERROR "GODOT_MSVC_COMPILER_WORKERS requires the MSVC compiler.")
    endif()
endif()

function(godot_configure_msvc_workers)
    if(GODOT_MSVC_COMPILER_WORKERS STREQUAL "")
        return()
    endif()

    # Pinned godot-cpp computes /MP internally and exports it to consumers.
    # Replace that option in both properties, rather than adding a second /MP.
    foreach(property COMPILE_OPTIONS INTERFACE_COMPILE_OPTIONS)
        get_target_property(options godot-cpp ${property})
        string(REGEX MATCHALL "/MP[0-9]+" matches "${options}")
        list(LENGTH matches count)
        if(NOT count EQUAL 1)
            message(FATAL_ERROR
                "Expected one godot-cpp /MP option in ${property}; review the upstream compiler settings.")
        endif()
        string(REGEX REPLACE "/MP[0-9]+" "/MP${GODOT_MSVC_COMPILER_WORKERS}" options "${options}")
        set_property(TARGET godot-cpp PROPERTY ${property} "${options}")
    endforeach()
    message(STATUS "MSVC compiler workers: ${GODOT_MSVC_COMPILER_WORKERS} (godot-cpp and its consumers)")
endfunction()
