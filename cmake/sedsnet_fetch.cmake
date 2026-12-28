include(FetchContent)

set(SEDSNET_SCHEMA_FILE "${CMAKE_SOURCE_DIR}/config/sedsnet.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${SEDSNET_SCHEMA_FILE}"
             "${CMAKE_SOURCE_DIR}/third_party/embedded-crc32fast/Cargo.toml"
             "${CMAKE_SOURCE_DIR}/third_party/embedded-crc32fast/src/lib.rs")

set(SEDSNET_FORCE_RELEASE ON CACHE BOOL
    "Build SEDSNet in release mode for embedded firmware" FORCE)
set(SEDSNET_EMBEDDED_BUILD ON CACHE BOOL "Build SEDSNet for an embedded target" FORCE)
# The U585 has room to optimize the router for throughput instead of code size.
set(SEDSNET_ENV_CARGO_PROFILE_RELEASE_EMBEDDED_OPT_LEVEL "3" CACHE STRING "" FORCE)
set(SEDSNET_ENABLE_CRYPTOGRAPHY ON CACHE BOOL
    "Enable the board HASH-backed SEDSNet cryptography provider" FORCE)

# SEDSnet 11 delta batching and the zstd workspace stay out of this board's
# build; h7_telemetry.c also sets batch_max_delay_ms = 0 (off). Without
# honest-codec-caps (implied only by those features) the link capability
# bits are those of SEDSnet 10.0.x.
set(SEDSNET_BATCH_DELTA OFF CACHE BOOL "" FORCE)
set(SEDSNET_BATCH_ZSTD OFF CACHE BOOL "" FORCE)
set(SEDSNET_ZSTD_WORKSPACE OFF CACHE BOOL "" FORCE)

include("${CMAKE_SOURCE_DIR}/cmake/sedsnet_source.cmake")

if(SEDSNET_COMPACT_PACKET_STORE AND NOT EXISTS "${SEDSNET_DIR}/src/packet_store.rs")
    message(FATAL_ERROR "Selected SEDSnet lacks the packet arena; fetch dev or supply a current dev checkout")
endif()

FetchContent_Declare(
    sedsnet
    GIT_REPOSITORY https://github.com/Rylan-Meilutis/SEDSnet.git
    GIT_TAG ${SEDSNET_GIT_REF}
    GIT_SHALLOW FALSE
    PATCH_COMMAND ${CMAKE_COMMAND}
                  -DSEDSNET_SOURCE_DIR=<SOURCE_DIR>
                  -DSEDSNET_SCHEMA_FILE=${SEDSNET_SCHEMA_FILE}
                  -DSEDSNET_CRC32_DIR=${CMAKE_SOURCE_DIR}/third_party/embedded-crc32fast
                  -P ${CMAKE_SOURCE_DIR}/cmake/prepare_sedsnet.cmake
)
FetchContent_MakeAvailable(sedsnet)

# Copy the board schema during configure, before Ninja calculates whether the
# Rust archive is stale. Deleting/touching files from a build-time dependency
# races Ninja's initial dirty check and can remove the archive immediately
# before the firmware link step.
configure_file("${SEDSNET_SCHEMA_FILE}"
               "${sedsnet_SOURCE_DIR}/telemetry_config.json" COPYONLY)
file(TOUCH "${sedsnet_SOURCE_DIR}/build.rs")
target_link_libraries(${CMAKE_PROJECT_NAME} sedsnet::sedsnet)
add_dependencies(${CMAKE_PROJECT_NAME} sedsnet_build)
