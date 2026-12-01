# LaunchCore integration for the H7 Prototype: bootloader target, application
# update library, image/bundle/package generation.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG 940508294074f3cecf4efa684fc8e38a7e73d19d   # dev: STM32H7/HyperBus drivers, XIP writer, boot-info, mkimage vector checks
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
include("${CMAKE_SOURCE_DIR}/cmake/launchcore_strict_api.cmake")
launchcore_require_strict_api("${sedslaunchcore_SOURCE_DIR}")
set(LC "${sedslaunchcore_SOURCE_DIR}")

set(H7_LC_TEMPLATE "${LC}/bootloader/bsp/templates/stm32h7_external_basic")
set(H7_LC_DRIVERS "${LC}/bootloader/drivers")
include("${LC}/cmake/launchcore_crypto.cmake")
include("${LC}/cmake/launchcore_stm32.cmake")
include("${LC}/cmake/launchcore_xip.cmake")

# The template's sources include their own board_config.h; it must describe the
# same memory map as ours.
h7_check_board_config_matches("${H7_LC_TEMPLATE}/board_config.h")

set(H7_LC_INCLUDES
    "${LC}/bootloader/include"
    "${LC}/update_lib/include"
    "${LC}/update_lib/src")
# Shared by both images so they agree on the metadata, boot-info and recovery
# configuration (Bootloader/board_launchcore_config.h).
set(H7_LC_DEFINITIONS
    "LAUNCHCORE_CONFIG_FILE=\"board_launchcore_config.h\""
    LAUNCHCORE_BOOTLOADER_VERSION=${H7_BOOTLOADER_VERSION}u
    "LAUNCHCORE_STM32_HAL_HEADER=\"stm32h7xx_hal.h\"")

# ---------------------------------------------------------------- application side
target_sources(h7_app PRIVATE
    "${LC}/bootloader/src/crc32.c"
    "${LC}/bootloader/src/metadata.c"
    "${LC}/bootloader/src/persist.c"
    "${LC}/bootloader/src/image_validate.c"
    "${LC}/bootloader/src/bundle.c"
    "${LC}/bootloader/src/storage.c"
    "${LC}/bootloader/src/storage_route.c"
    "${LAUNCHCORE_SHA256_STM32_HAL_SOURCE}"
    "${LC}/update_lib/src/update_begin.c"
    "${LC}/update_lib/src/update_write.c"
    "${LC}/update_lib/src/update_finish.c"
    "${LC}/update_lib/src/update_abort.c"
    "${LC}/update_lib/src/bundle_update.c"
    "${LC}/update_lib/src/confirm_boot.c"
    "${LC}/update_lib/src/update_status.c"
    "${LC}/update_lib/src/boot_info_read.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_flash_storage.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_flash_hw.c")
target_include_directories(h7_app BEFORE PRIVATE ${H7_LC_INCLUDES})
target_compile_definitions(h7_app PRIVATE ${H7_LC_DEFINITIONS}
    # SystemInit for XIP: compiles the generated system file with SystemInit/
    # ExitRun0Mode renamed, keeps SystemCoreClock(Update).
    "LAUNCHCORE_XIP_CMSIS_SYSTEM_FILE=\"${CMAKE_SOURCE_DIR}/Core/Src/system_stm32h7xx.c\"")
launchcore_add_system_xip(h7_app)
# Writing the inactive HyperFlash slot while executing in place from the other:
# the HyperBus driver and port run from ITCM (HB_FASTCODE = .itcm_text).
launchcore_add_xip_flash_writer(h7_app CORTEXM HYPERBUS)
set(_h7_itcm_sources
    "${H7_LC_DRIVERS}/hyperbus/hyperbus_flash.c"
    "${H7_LC_DRIVERS}/stm32h7/hyperbus_stm32h7.c")
target_sources(h7_app PRIVATE ${_h7_itcm_sources})
set_source_files_properties(${_h7_itcm_sources} TARGET_DIRECTORY h7_app
    PROPERTIES COMPILE_OPTIONS "-O2;-fno-builtin;-fno-tree-loop-distribute-patterns")

# Per-slot application linker scripts (images execute in place, so each slot
# has its own link). The boot-info block takes the first 128 bytes of DTCM.
launchcore_generate_slot_linker_scripts(
    BSP_CONFIG "${CMAKE_SOURCE_DIR}/Bootloader/board_config.h"
    LAYOUT_PREFIX BOARD
    OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/linker"
    SLOTS A B
    CPU cortex-m7
    REGIONS "ITCM:rwx:0x00000000:64K" "DTCM:rw:0x20000000:128K"
            "AXI:rw:0x24000000:320K" "SRAM12:rw:0x30000000:32K"
            "HYPERRAM:rw:0x70000000:64M"
    DATA_REGION AXI STACK_REGION DTCM
    ITCM_REGION ITCM ITCM_RESERVE 0x100 DTCM_REGION DTCM
    DMA_REGION SRAM12 EXT_RAM_REGION HYPERRAM
    BOOT_INFO_REGION DTCM
    HEAP_SIZE 0 STACK_SIZE 0x4000
    SECTIONS_INCLUDE "${CMAKE_SOURCE_DIR}/cmake/linker/h7_extra_sections.ld"
    OUT_APPLICATION_SCRIPTS H7_APP_LINKER
    OUT_HEADER_SIZE H7_IMAGE_HEADER_SIZE
    OUT_VECTOR_TABLES H7_VECTOR_TABLES)
foreach(_pair IN ITEMS "${CMAKE_PROJECT_NAME}|A" "${H7_APP_SLOT_B}|B")
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _t)
    list(GET _pair 1 _slot)
    target_link_options(${_t} PRIVATE -T "${H7_APP_LINKER_${_slot}}" "-Wl,-Map=${_t}.map")
    set_property(TARGET ${_t} APPEND PROPERTY LINK_DEPENDS
        "${H7_APP_LINKER_${_slot}}" "${CMAKE_SOURCE_DIR}/cmake/linker/h7_extra_sections.ld")
    # Fails the build if anything in ITCM can reach the HyperFlash, which is
    # unmapped while those routines run.
    launchcore_check_section_isolation(${_t}
        SECTIONS .itcm_text
        FORBID 0x90000000-0x9FFFFFFF
        REQUIRE_SYMBOLS hb_flash_program_page launchcore_xip_dev_program_page)
endforeach()

# ---------------------------------------------------------------- bootloader
# LaunchCore core + the stm32h7_external_basic template (platform, storage
# routing, HyperRAM bring-up) + the STM32H7/HyperBus drivers. The board adds
# only Bootloader/board_port.c (clock, OCTOSPI init, LCRP over USART2).
set(H7_BOOTLOADER ${CMAKE_PROJECT_NAME}Bootloader)
set(_lc_core app_install boot_info boot_select bootloader_update bundle delta crc32 image_validate
    metadata persist recovery recovery_install recovery_lcrp storage storage_route main boot_jump
    hmac_sha256 bootloader_signature_hmac)
list(TRANSFORM _lc_core PREPEND "${LC}/bootloader/src/")
list(TRANSFORM _lc_core APPEND ".c")
set(_hal "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Src")
add_executable(${H7_BOOTLOADER}
    ${_lc_core}
    "${LAUNCHCORE_SHA256_STM32_HAL_SOURCE}"
    "${H7_LC_TEMPLATE}/platform.c"
    "${H7_LC_TEMPLATE}/storage_external_flash.c"
    "${H7_LC_TEMPLATE}/external_ram.c"
    "${H7_LC_DRIVERS}/hyperbus/hyperbus_flash.c"
    "${H7_LC_DRIVERS}/hyperbus/hyperbus_ram.c"
    "${H7_LC_DRIVERS}/hyperbus/hyperflash_storage.c"
    "${H7_LC_DRIVERS}/stm32h7/hyperbus_stm32h7.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_flash_storage.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_flash_hw.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_selfupdate.c"
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_clock.c"
    "${H7_LC_DRIVERS}/common/selfupdate.c"
    "${H7_LC_DRIVERS}/cortex_m/dwt_tick.c"
    "${H7_LC_DRIVERS}/cortex_m/cortex_m7_cache.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/board_port.c"
    "${CMAKE_SOURCE_DIR}/Core/Src/octospi.c"
    "${CMAKE_SOURCE_DIR}/Core/Src/system_stm32h7xx.c"
    "${CMAKE_SOURCE_DIR}/startup_stm32h735xx.s"
    "${_hal}/stm32h7xx_hal.c"
    "${_hal}/stm32h7xx_hal_cortex.c"
    "${_hal}/stm32h7xx_hal_rcc.c"
    "${_hal}/stm32h7xx_hal_rcc_ex.c"
    "${_hal}/stm32h7xx_hal_pwr.c"
    "${_hal}/stm32h7xx_hal_pwr_ex.c"
    "${_hal}/stm32h7xx_hal_gpio.c"
    "${_hal}/stm32h7xx_hal_ospi.c"
    "${_hal}/stm32h7xx_hal_hash.c"
    "${_hal}/stm32h7xx_hal_hash_ex.c"
    "${_hal}/stm32h7xx_hal_mdma.c")
launchcore_add_bootloader_signing_key(TARGET ${H7_BOOTLOADER} KEY_FILE "${H7_BOOTLOADER_SIGNING_KEY_FILE}")
target_include_directories(${H7_BOOTLOADER} BEFORE PRIVATE ${H7_LC_INCLUDES})
target_include_directories(${H7_BOOTLOADER} PRIVATE
    "${CMAKE_SOURCE_DIR}/Bootloader"
    "${CMAKE_SOURCE_DIR}/Core/Inc"
    "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Inc"
    "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Inc/Legacy"
    "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Device/ST/STM32H7xx/Include"
    "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Include")
target_compile_definitions(${H7_BOOTLOADER} PRIVATE ${H7_LC_DEFINITIONS}
    USE_HAL_DRIVER STM32H735xx USE_PWR_DIRECT_SMPS_SUPPLY
    LAUNCHCORE_STM32H7_HW=1
    "LAUNCHCORE_DWT_HAL_HEADER=\"stm32h7xx_hal.h\""
    H7_IS_BOOTLOADER=1)
target_compile_options(${H7_BOOTLOADER} PRIVATE -Os)
target_link_options(${H7_BOOTLOADER} PRIVATE
    -T "${H7_LC_TEMPLATE}/linker_bootloader.ld"
    "-Wl,-Map=${H7_BOOTLOADER}.map")
set_property(TARGET ${H7_BOOTLOADER} APPEND PROPERTY LINK_DEPENDS "${H7_LC_TEMPLATE}/linker_bootloader.ld")
target_link_libraries(${H7_BOOTLOADER} m)
# The single-bank self-update erases sector 0 and keeps running from RAM
# (.RamFunc, placed in .data): nothing there may branch to or load an address
# in internal flash. Its op table is a RAM static filled before the erase, so
# the indirect calls through it are allowed.
launchcore_check_section_isolation(${H7_BOOTLOADER}
    SECTIONS .data
    FORBID 0x08000000-0x080FFFFF
    ALLOW_REGISTER_BRANCHES
    REQUIRE_SYMBOLS launchcore_selfupdate_commit)

# ---------------------------------------------------------------- artifacts
set(_bootloader_bin "${CMAKE_BINARY_DIR}/${H7_BOOTLOADER}.bin")
set(_bundle "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bootloader.lcbundle")
set(_package "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.h7fw")
add_custom_command(TARGET ${H7_BOOTLOADER} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${H7_BOOTLOADER}> "${_bootloader_bin}"
    VERBATIM)

function(h7_make_image target slot vector slot_base)
    set(_bin "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slot${slot}.bin")
    set(_img "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slot${slot}.launchcore.img")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${target}> "${_bin}"
        COMMAND "${Python3_EXECUTABLE}" "${LC}/tools/mkimage.py"
                --input "${_bin}" --output "${_img}"
                --slot-base "${slot_base}" --vector-table "${vector}"
                --header-size "${H7_IMAGE_HEADER_SIZE}" --cpu cortex-m7
                --elf $<TARGET_FILE:${target}> --check-vectors error
                --version "${LAUNCHCORE_APP_VERSION}" --xip
        VERBATIM)
endfunction()
h7_make_image(${CMAKE_PROJECT_NAME} A ${BOARD_VECTOR_TABLE} ${BOARD_SLOT_A_BASE})
h7_make_image(${H7_APP_SLOT_B} B ${BOARD_SLOT_B_VECTOR_TABLE} ${BOARD_SLOT_B_BASE})

add_custom_command(OUTPUT "${_bundle}"
    COMMAND "${Python3_EXECUTABLE}" "${LC}/tools/sign_bootloader.py" sign
            --bootloader "${_bootloader_bin}" --key-file "${H7_BOOTLOADER_SIGNING_KEY_FILE}"
            --max-size "${LAUNCHCORE_BOOTLOADER_SIZE}" --output "${_bootloader_bin}.sig"
    COMMAND "${Python3_EXECUTABLE}" "${LC}/tools/mkbundle.py"
            --bootloader "${_bootloader_bin}" --bootloader-version "${H7_BOOTLOADER_VERSION}"
            --bootloader-signature "${_bootloader_bin}.sig" --output "${_bundle}"
    DEPENDS ${H7_BOOTLOADER} "${LC}/tools/sign_bootloader.py" "${LC}/tools/mkbundle.py"
    VERBATIM)
add_custom_command(OUTPUT "${_package}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/mkpackage.py"
            --slot-a "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slotA.launchcore.img"
            --slot-b "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slotB.launchcore.img"
            --bootloader-bundle "${_bundle}"
            --app-version "${LAUNCHCORE_APP_VERSION}" --bootloader-version "${H7_BOOTLOADER_VERSION}"
            --output "${_package}"
    DEPENDS ${CMAKE_PROJECT_NAME} ${H7_APP_SLOT_B} "${_bundle}" "${CMAKE_SOURCE_DIR}/tools/mkpackage.py"
    VERBATIM)
add_custom_target(h7-package ALL DEPENDS "${_package}")
