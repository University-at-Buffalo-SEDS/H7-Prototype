# Turns the SEDSnet E2E key file into a C header in the build tree.
# The dev keys in config/ are for bench testing only; supply your own with
# -DH7_BOOTLOADER_SIGNING_KEY_FILE=... / -DH7_ENCRYPTION_KEY_FILE=...
set(H7_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${H7_GENERATED_DIR}")

function(h7_key_header key_file symbol header)
    if(NOT EXISTS "${key_file}")
        message(FATAL_ERROR "Key file not found: ${key_file}")
    endif()
    file(READ "${key_file}" _hex)
    string(STRIP "${_hex}" _hex)
    string(TOLOWER "${_hex}" _hex)
    if(NOT _hex MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "${key_file} must contain exactly 64 hex characters")
    endif()
    string(LENGTH "${_hex}" _len)
    if(NOT _len EQUAL 64)
        message(FATAL_ERROR "${key_file} must contain exactly 64 hex characters (got ${_len})")
    endif()
    set(_bytes "")
    foreach(_i RANGE 0 62 2)
        string(SUBSTRING "${_hex}" ${_i} 2 _b)
        string(APPEND _bytes "0x${_b}u,")
    endforeach()
    set(_text "/* Generated from ${key_file} by cmake/board_keys.cmake. */\n#pragma once\n#include <stdint.h>\nstatic const uint8_t ${symbol}[32] = {${_bytes}};\n")
    file(CONFIGURE OUTPUT "${H7_GENERATED_DIR}/${header}" CONTENT "${_text}" @ONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${key_file}")
endfunction()

h7_key_header("${H7_ENCRYPTION_KEY_FILE}" g_h7_e2e_key h7_e2e_key.h)
# The bootloader signing key is compiled in by LaunchCore's
# launchcore_add_bootloader_signing_key() (cmake/launchcore_h7.cmake), which
# also warns while it is the in-repo dev key.
