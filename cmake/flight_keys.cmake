# Flight-build key guard (H7_FLIGHT_BUILD=ON; docs/flight-keys.md).
#
# Refuses a key file that is inside the source tree or whose fingerprint is a
# development key's. A fingerprint is the SHA-256 of the normalised key text
# (lowercase hex, no 0x, no whitespace), as in tools/flight_keys.py. Messages
# never contain key material. build.py --flight runs the same checks (plus
# file permissions and ownership) before configuring; this guard covers a
# direct `cmake -DH7_FLIGHT_BUILD=ON ...`.
#
# Also usable in script mode for the host tests:
#   cmake -DH7_SOURCE_ROOT=<repo> -DH7_CHECK_KEY_FILE=<file> -DH7_CHECK_KEY_LABEL=<label>
#         -P cmake/flight_keys.cmake

set(H7_DEV_KEY_FINGERPRINTS
    45b70d3165e7612e18442a0c7fc296ce0a3a44ec5ebbb156e2af3d15560828aa   # config/dev_bootloader_signing.key
    369bfbe65f991f3c7e70d91dea344fd23795fcdd16dd41be460e20ddd7637927)  # config/dev_e2e.key

function(h7_key_fingerprint key_file out_var)
    file(READ "${key_file}" _hex)
    string(REGEX REPLACE "[ \t\r\n]" "" _hex "${_hex}")
    string(TOLOWER "${_hex}" _hex)
    string(REGEX REPLACE "^0x" "" _hex "${_hex}")
    string(LENGTH "${_hex}" _len)
    if(NOT _hex MATCHES "^[0-9a-f]+$" OR NOT _len EQUAL 64)
        set(${out_var} "" PARENT_SCOPE)
        return()
    endif()
    string(SHA256 _fp "${_hex}")
    set(${out_var} "${_fp}" PARENT_SCOPE)
endfunction()

function(h7_check_flight_key key_file label source_root)
    get_filename_component(_abs "${key_file}" REALPATH)
    get_filename_component(_root "${source_root}" REALPATH)
    if(NOT EXISTS "${_abs}" OR IS_DIRECTORY "${_abs}")
        message(FATAL_ERROR "Flight build: ${label} ${key_file} does not exist")
    endif()
    file(RELATIVE_PATH _rel "${_root}" "${_abs}")
    if(NOT _rel MATCHES "^\\.\\./" AND NOT IS_ABSOLUTE "${_rel}")
        message(FATAL_ERROR "Flight build: ${label} ${key_file} is inside the source tree ${_root}. "
                            "Flight keys must live outside the repository (docs/flight-keys.md).")
    endif()
    h7_key_fingerprint("${_abs}" _fp)
    if(_fp STREQUAL "")
        message(FATAL_ERROR "Flight build: ${label} ${key_file} must contain exactly 64 hex digits")
    endif()
    set(_dev ${H7_DEV_KEY_FINGERPRINTS})
    foreach(_name dev_bootloader_signing.key dev_e2e.key)
        if(EXISTS "${_root}/config/${_name}")
            h7_key_fingerprint("${_root}/config/${_name}" _dev_fp)
            if(NOT _dev_fp STREQUAL "")
                list(APPEND _dev "${_dev_fp}")
            endif()
        endif()
    endforeach()
    if(_fp IN_LIST _dev)
        string(SUBSTRING "${_fp}" 0 16 _short)
        message(FATAL_ERROR "Flight build: ${label} ${key_file} is a development key "
                            "(fingerprint ${_short}). Flight builds refuse development keys.")
    endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    h7_check_flight_key("${H7_CHECK_KEY_FILE}" "${H7_CHECK_KEY_LABEL}" "${H7_SOURCE_ROOT}")
    message(STATUS "flight key OK")
endif()
