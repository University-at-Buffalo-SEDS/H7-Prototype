if(NOT DEFINED SEDSNET_SOURCE_DIR OR NOT DEFINED SEDSNET_SCHEMA_FILE OR
   NOT DEFINED SEDSNET_CRC32_DIR)
    message(FATAL_ERROR
        "SEDSNET_SOURCE_DIR, SEDSNET_SCHEMA_FILE, and SEDSNET_CRC32_DIR are required")
endif()

# Source selection remains main with offline fallback, but an older fallback
# cannot decode the canonical IDs used by this firmware. Fail before building
# an image that would boot successfully while silently losing all application data.
file(READ "${SEDSNET_SOURCE_DIR}/C-Headers/sedsnet.h" _sedsnet_identity_header)
foreach(_identity_api IN ITEMS seds_endpoint_identity seds_dtype_identity
        seds_router_sender_matches_hostname)
    string(FIND "${_sedsnet_identity_header}" "${_identity_api}(" _identity_found)
    if(_identity_found EQUAL -1)
        message(FATAL_ERROR
            "Selected SEDSnet lacks required API ${_identity_api}. This firmware requires "
            "SEDSnet 4.3.7 or a reviewed compatible source with canonical schema identities "
            "and seds_router_sender_matches_hostname. Refresh selected main online or "
            "provide a compatible on-disk source; stale 4.3.6 offline caches/overrides "
            "are unsupported. Selected source: ${SEDSNET_SOURCE_DIR}")
    endif()
endforeach()

# h7_telemetry.c sets SedsRuntimeTuningConfig.batch_max_delay_ms, which
# SEDSnet 11.0.0 added (the C struct grew by four fields). A stale 10.x cache
# or override would not compile against it; say why before the build does.
string(FIND "${_sedsnet_identity_header}" "batch_max_delay_ms" _batch_field_found)
if(_batch_field_found EQUAL -1)
    message(FATAL_ERROR
        "Selected SEDSnet predates 11.0.0 (SedsRuntimeTuningConfig has no batch_max_delay_ms). "
        "This firmware requires SEDSnet 11.0.0 or later main. Refresh main online or "
        "provide a current on-disk source. Selected source: ${SEDSNET_SOURCE_DIR}")
endif()

file(COPY_FILE "${SEDSNET_SCHEMA_FILE}"
     "${SEDSNET_SOURCE_DIR}/telemetry_config.json" ONLY_IF_DIFFERENT)

# Build SEDSnet's full upstream `embedded` feature set, compression and
# cryptography included.
set(_cargo_toml "${SEDSNET_SOURCE_DIR}/Cargo.toml")
file(READ "${_cargo_toml}" _cargo)

# crc32fast's default slicing-by-16 table consumes 16 KiB of flash. Use the
# board-owned, wire-compatible 1 KiB table implementation on constrained targets.
file(TO_CMAKE_PATH "${SEDSNET_CRC32_DIR}" _crc32_path)

# A patch is only a version candidate: Cargo can prefer a newer registry CRC
# and silently bypass this board's small/hardware-backed implementation. Bind
# the SDK's direct dependency to the board path while preserving its version
# requirement. An incompatible SDK must fail rather than select another CRC.
string(REGEX MATCH "crc32fast = \\{ version = \"[^\"]+\", default-features = false(, path = \"[^\"]+\")? \\}" _crc32_dependency "${_cargo}")
if(NOT _crc32_dependency)
    message(FATAL_ERROR "SEDSnet crc32fast dependency changed; review the embedded CRC preparation")
endif()
string(REGEX REPLACE ", path = \"[^\"]+\"" "" _crc32_direct "${_crc32_dependency}")
string(REPLACE " }" ", path = \"${_crc32_path}\" }" _crc32_direct "${_crc32_direct}")
string(REPLACE "${_crc32_dependency}" "${_crc32_direct}" _cargo "${_cargo}")
# Repair an already prepared/moved checkout's old patch path as well.
string(REGEX REPLACE "crc32fast = \\{ path = \"[^\"]+\" \\}"
    "crc32fast = { path = \"${_crc32_path}\" }" _cargo "${_cargo}")
file(WRITE "${_cargo_toml}" "${_cargo}")
set(_crc32_patch
    "[patch.crates-io]\ncrc32fast = { path = \"${_crc32_path}\" }\n")
string(FIND "${_cargo}" "[patch.crates-io]" _crc32_already_patched)
if(_crc32_already_patched EQUAL -1)
    string(APPEND _cargo "\n${_crc32_patch}")
    file(WRITE "${_cargo_toml}" "${_cargo}")
endif()
