cmake_minimum_required(VERSION 3.22)

# Board-owned top-level build (CubeMX generates this file only once and does
# not overwrite it).  Generated sources come from cmake/stm32cubemx/, which
# CubeMX does regenerate; this file only adjusts those targets after the fact
# so regeneration cannot break the build (see tests/test_regeneration_safety.py).
#
# Targets / artifacts (build dir):
#   H7-PrototypeBootloader.elf/.bin        LaunchCore bootloader, 0x08000000
#   H7-Prototype.elf                      application linked for HyperFlash slot A
#   H7-Prototype-slotB.elf                application linked for HyperFlash slot B
#   H7-Prototype.slot{A,B}.launchcore.img  LaunchCore images (XIP)
#   H7-Prototype.bootloader.lcbundle       signed bootloader-update bundle
#   H7-Prototype.h7fw                      OTA package (both slots + bundle)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()
set(CMAKE_PROJECT_NAME H7-Prototype)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)
project(${CMAKE_PROJECT_NAME})
enable_language(C ASM)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

# ------------------------------------------------------------------ options
option(ENABLE_BOARD_WATCHDOG "Start IWDG1 with task progress gating" ON)
option(H7_FLIGHT_BUILD "Flight build: Release, signed, E2E key only from provisioning (docs/flight-keys.md)" OFF)
option(H7_ENABLE_ENCRYPTION "SEDSnet end-to-end encryption (FORCE_ALL) with the HASH-accelerated provider" OFF)
set(H7_ENCRYPTION_KEY_FILE "${CMAKE_SOURCE_DIR}/config/dev_e2e.key" CACHE FILEPATH
    "64 hex chars: development SEDSnet E2E key (key id 0x48370001), used only when the board has no provisioned key; never in flight builds")
set(LAUNCHCORE_APP_VERSION "1.0.0" CACHE STRING "Application version (M.m.p) stored in the image header")
set(H7_BOOTLOADER_VERSION "3" CACHE STRING "LaunchCore bootloader version (must increase for OTA bootloader updates)")
# LaunchCore 3.0 signing (docs/flight-keys.md). Debug builds a no-sign bench
# bootloader and unsigned images; Release and flight builds a signing bootloader
# and sign the slot images and the bootloader bundle (one passphrase prompt per
# build unless the passphrase is in the OS password store).
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_h7_signing_default OFF)
else()
    set(_h7_signing_default ON)
endif()
option(H7_SIGNING "Signing bootloader + Ed25519-signed images and bundle (OFF: no-sign bench bootloader)"
       ${_h7_signing_default})
set(H7_SIGNING_KEY_FILE "" CACHE FILEPATH
    "Encrypted LaunchCore key file (.lckey) that signs images and bundles (default: LaunchCore's team key keys/seds-signing.lckey)")
set(H7_SIGNING_PUBLIC_KEYS "" CACHE STRING
    "Public keys (.pub, newest first) the signing bootloader trusts (default: LaunchCore's keys/seds-signing.pub)")
if(NOT H7_BOOTLOADER_VERSION MATCHES "^[0-9]+$" OR H7_BOOTLOADER_VERSION LESS 3)
    message(FATAL_ERROR "H7_BOOTLOADER_VERSION must be an integer >= 3 (LaunchCore 3.0 bootloaders)")
endif()
set(H7_TEST_CRASH_AFTER_MS "0" CACHE STRING
    "Bring-up rollback test only: reset this many ms after boot, before the image can confirm (0 = off)")
if(NOT H7_TEST_CRASH_AFTER_MS MATCHES "^[0-9]+$")
    message(FATAL_ERROR "H7_TEST_CRASH_AFTER_MS must be a non-negative integer")
endif()
if(NOT H7_TEST_CRASH_AFTER_MS EQUAL 0)
    if(H7_FLIGHT_BUILD)
        message(FATAL_ERROR "H7_TEST_CRASH_AFTER_MS is a bring-up test image; never in a flight build")
    endif()
    message(WARNING "H7_TEST_CRASH_AFTER_MS=${H7_TEST_CRASH_AFTER_MS}: this application resets itself "
                    "before confirming (rollback test image, docs/bringup.md)")
endif()
if(NOT LAUNCHCORE_APP_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "LAUNCHCORE_APP_VERSION must look like 1.2.3")
endif()

if(H7_FLIGHT_BUILD)
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "H7_FLIGHT_BUILD requires CMAKE_BUILD_TYPE=Release")
    endif()
    if(NOT H7_SIGNING)
        message(FATAL_ERROR "H7_FLIGHT_BUILD requires H7_SIGNING=ON: never fly a no-sign bootloader")
    endif()
endif()
# The compiled-in development E2E key is a bench convenience only: flight images
# carry no key and use the provisioning record (App/Src/h7_e2e.c).
if(H7_ENABLE_ENCRYPTION AND NOT H7_FLIGHT_BUILD)
    set(H7_E2E_DEV_FALLBACK ON)
else()
    set(H7_E2E_DEV_FALLBACK OFF)
endif()

include(cmake/board_keys.cmake)

# ------------------------------------------------------------------ application
add_executable(${CMAKE_PROJECT_NAME})
add_subdirectory(cmake/stm32cubemx)
include(cmake/h7_application.cmake)

# ------------------------------------------------------------------ SEDSnet
set(SEDSNET_DEVICE_IDENTIFIER "H7" CACHE STRING "" FORCE)
set(SEDSNET_MAX_STACK_PAYLOAD "128" CACHE STRING "" FORCE)
set(SEDSNET_MAX_QUEUE_BUDGET "65536" CACHE STRING "" FORCE)
set(SEDSNET_MAX_RECENT_RX_IDS "16" CACHE STRING "" FORCE)
set(SEDSNET_ENV_STARTING_QUEUE_SIZE "2048" CACHE STRING "" FORCE)
set(SEDSNET_ENV_QUEUE_GROW_STEP "1.25" CACHE STRING "" FORCE)
set(SEDSNET_ENV_PAYLOAD_COMPRESS_THRESHOLD "30" CACHE STRING "" FORCE)
set(SEDSNET_TARGET "thumbv7em-none-eabihf" CACHE STRING "" FORCE)
set(SEDSNET_CRATE_TYPE "staticlib" CACHE STRING "C-only embedded SDK artifact" FORCE)
set(SEDSNET_ZSTD_LEAN ON CACHE BOOL "" FORCE)
set(SEDSNET_ZSTD_LTO ON CACHE BOOL "" FORCE)
option(SEDSNET_COMPACT_PACKET_STORE "Use bounded SEDSnet packet stores" ON)
include(cmake/packet_store.cmake)
include(cmake/sedsnet_fetch.cmake)
foreach(_slot_target IN ITEMS ${CMAKE_PROJECT_NAME} ${CMAKE_PROJECT_NAME}-slotB)
    target_link_libraries(${_slot_target} sedsnet::sedsnet)
    add_dependencies(${_slot_target} sedsnet_build)
endforeach()
target_link_libraries(h7_app PRIVATE sedsnet::sedsnet)
add_dependencies(h7_app sedsnet_build)
target_compile_definitions(h7_app PRIVATE TELEMETRY_ENABLED)

# ------------------------------------------------------------------ LaunchCore
include(cmake/launchcore_h7.cmake)
