# LaunchCore integration for the H7 Prototype: bootloader target, application
# update library, image/bundle/package generation.
include("${CMAKE_SOURCE_DIR}/cmake/launchcore_fetch.cmake")  # pins the release, sets LC
include("${CMAKE_SOURCE_DIR}/cmake/launchcore_strict_api.cmake")
launchcore_require_strict_api("${LC}")

set(H7_LC_TEMPLATE "${LC}/bootloader/bsp/templates/stm32h7_external_basic")
if(NOT EXISTS "${LC}/bootloader/include/launchcore/first_stage.h")
    message(FATAL_ERROR "This firmware needs a LaunchCore with launchcore/first_stage.h, 3.1.0 or newer: "
        "update GIT_TAG in cmake/launchcore_fetch.cmake, or use ./build.py build --launchcore <checkout>")
endif()
set(H7_LC_DRIVERS "${LC}/bootloader/drivers")
include("${LC}/cmake/launchcore_crypto.cmake")
include("${LC}/cmake/launchcore_stm32.cmake")
include("${LC}/cmake/launchcore_xip.cmake")

# The template's sources include their own board_config.h; it must describe the
# same memory map as ours.
h7_check_board_config_matches("${H7_LC_TEMPLATE}/board_config.h")

# ---------------------------------------------------------------- signing (3.0)
# Release/flight: a signing bootloader that trusts H7_SIGNING_PUBLIC_KEYS, and
# images + bundle signed with H7_SIGNING_KEY_FILE. Debug: a no-sign bench
# bootloader (runs signed and unsigned images alike). The application compiles
# the same LAUNCHCORE_SIGNING so it refuses early what the bootloader would.
if(H7_SIGNING_KEY_FILE STREQUAL "")
    set(H7_SIGNING_KEY_FILE_EFFECTIVE "${LC}/keys/seds-signing.lckey")
else()
    get_filename_component(H7_SIGNING_KEY_FILE_EFFECTIVE "${H7_SIGNING_KEY_FILE}" ABSOLUTE)
endif()
if(H7_SIGNING_PUBLIC_KEYS STREQUAL "")
    set(H7_SIGNING_PUBLIC_KEYS_EFFECTIVE "${LC}/keys/seds-signing.pub")
else()
    set(H7_SIGNING_PUBLIC_KEYS_EFFECTIVE ${H7_SIGNING_PUBLIC_KEYS})
endif()
if(H7_SIGNING)
    set(H7_LC_SIGNING 1)
    if(NOT EXISTS "${H7_SIGNING_KEY_FILE_EFFECTIVE}")
        message(FATAL_ERROR "H7_SIGNING_KEY_FILE ${H7_SIGNING_KEY_FILE_EFFECTIVE} does not exist")
    endif()
    message(STATUS "H7 signing: images and bundle signed with ${H7_SIGNING_KEY_FILE_EFFECTIVE}; "
                   "bootloader trusts ${H7_SIGNING_PUBLIC_KEYS_EFFECTIVE}")
else()
    set(H7_LC_SIGNING 0)
endif()

# Hardware CRC-32 (CRC unit) in both images; SHA-256 is already the HASH
# peripheral (sha256_stm32_hal.c).
launchcore_select_crc32_backend(OUT H7_CRC32_BACKEND FAMILY STM32H7 SOURCE_VAR H7_CRC32_SOURCE
    INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Device/ST/STM32H7xx/Include"
                 "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Include"
    DEFINITIONS STM32H735xx)
if(NOT H7_CRC32_BACKEND STREQUAL "stm32")
    message(FATAL_ERROR "Expected the STM32H735 CRC unit for LaunchCore's CRC-32 (got ${H7_CRC32_BACKEND})")
endif()

set(H7_LC_INCLUDES
    "${LC}/bootloader/include"
    "${LC}/update_lib/include"
    "${LC}/update_lib/src")
# Shared by both images so they agree on the metadata, boot-info and recovery
# configuration (Bootloader/board_launchcore_config.h).
set(H7_LC_DEFINITIONS
    "LAUNCHCORE_CONFIG_FILE=\"board_launchcore_config.h\""
    LAUNCHCORE_BOOTLOADER_VERSION=${H7_BOOTLOADER_VERSION}u
    LAUNCHCORE_SIGNING=${H7_LC_SIGNING}
    "LAUNCHCORE_STM32_HAL_HEADER=\"stm32h7xx_hal.h\"")

# ---------------------------------------------------------------- application side
target_sources(h7_app PRIVATE
    "${H7_CRC32_SOURCE}"
    "${LC}/bootloader/src/signing_policy.c"
    "${LC}/bootloader/src/provision.c"
    "${LC}/bootloader/src/metadata.c"
    "${LC}/bootloader/src/persist.c"
    "${LC}/bootloader/src/image_validate.c"
    "${LC}/bootloader/src/bundle.c"
    "${LC}/bootloader/src/bootloader_copies.c"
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

# Interrupts that must be on time run from ITCM, down to the HAL: ADC and DAC DMA,
# SD card, system tick. Needs LaunchCore 3.2.0 or newer.
set(_h7_fast_functions)
file(STRINGS "${LC}/cmake/launchcore_stm32.cmake" _h7_can_name_functions REGEX "FAST_FUNCTIONS" LIMIT_COUNT 1)
if(_h7_can_name_functions)
    set(_h7_fast_functions FAST_FUNCTIONS
        DMA1_Stream0_IRQHandler DMA1_Stream1_IRQHandler DMA1_Stream2_IRQHandler HAL_DMA_IRQHandler
        ADC_DMAHalfConvCplt ADC_DMAConvCplt HAL_ADC_ConvHalfCpltCallback HAL_ADC_ConvCpltCallback
        DAC_DMAHalfConvCpltCh1 DAC_DMAConvCpltCh1 DAC_DMAHalfConvCpltCh2 DAC_DMAConvCpltCh2
        SDMMC1_IRQHandler HAL_SD_IRQHandler HAL_SD_TxCpltCallback HAL_SD_RxCpltCallback
        TIM7_IRQHandler HAL_TIM_IRQHandler HAL_TIM_PeriodElapsedCallback HAL_IncTick)
else()
    message(STATUS "HAL interrupts stay in the slot: this LaunchCore has no FAST_FUNCTIONS")
endif()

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
    # Fast functions (LaunchCore docs/fast_functions.md). memcpy fills the
    # capture ring in the ADC interrupt; it comes from SEDSnet's Rust runtime.
    # No FLASH_CODE_REGION: internal flash is full (Bootloader/board_config.h).
    FAST_OBJECTS "*libsedsnet.a:compiler_builtins*"
    ${_h7_fast_functions}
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
# only Bootloader/board_port.c (clock, OCTOSPI init, LCRP over SWD, USART2 and USB).
set(H7_BOOTLOADER ${CMAKE_PROJECT_NAME}Bootloader)
set(_lc_core app_install boot_info boot_select bootloader_copies bootloader_update bundle delta image_validate
    metadata persist recovery recovery_install recovery_lcrp storage storage_route main boot_jump
    signing_policy signing_auth provision provision_install)
list(TRANSFORM _lc_core PREPEND "${LC}/bootloader/src/")
list(TRANSFORM _lc_core APPEND ".c")
# Bootloader thermal protection, LaunchCore 3.3 and later (LAUNCHCORE_THERMAL
# in Bootloader/board_launchcore_config.h; older checkouts ignore the switch).
if(EXISTS "${LC}/bootloader/src/thermal_boot.c")
    list(APPEND _lc_core "${LC}/bootloader/src/thermal.c" "${LC}/bootloader/src/thermal_boot.c"
        "${H7_LC_DRIVERS}/stm32h7/stm32h7_thermal.c")
endif()
set(_hal "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Src")
add_executable(${H7_BOOTLOADER}
    ${_lc_core}
    "${H7_CRC32_SOURCE}"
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
    "${H7_LC_DRIVERS}/stm32h7/stm32h7_clock.c"
    "${H7_LC_DRIVERS}/cortex_m/dwt_tick.c"
    "${H7_LC_DRIVERS}/cortex_m/cortex_m7_cache.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/board_port.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/memory_bus.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/swd_link.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/usb_serial.c"
    "${CMAKE_SOURCE_DIR}/Core/Src/usb_otg.c"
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
    "${_hal}/stm32h7xx_hal_mdma.c"
    "${_hal}/stm32h7xx_hal_pcd.c"
    "${_hal}/stm32h7xx_hal_pcd_ex.c"
    "${_hal}/stm32h7xx_ll_usb.c")
if(H7_SIGNING)
    # Monocypher backend (~11 KiB, milliseconds per check): the 128 KiB
    # bootloader sector has room.
    launchcore_enable_signing(TARGET ${H7_BOOTLOADER} KEYS ${H7_SIGNING_PUBLIC_KEYS_EFFECTIVE})
else()
    launchcore_report_no_sign("${H7_BOOTLOADER} (Debug bench build; H7_SIGNING=OFF)")
endif()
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
    -T "${H7_LC_TEMPLATE}/linker_bootloader_ram.ld"
    "-Wl,-Map=${H7_BOOTLOADER}.map")
set_property(TARGET ${H7_BOOTLOADER} APPEND PROPERTY LINK_DEPENDS "${H7_LC_TEMPLATE}/linker_bootloader_ram.ld")
target_link_libraries(${H7_BOOTLOADER} m)
# The first stage in sector 0: never updated, so nothing here may change once
# boards carry it (Bootloader/board_launchcore_config.h has the same numbers).
set(H7_FIRST_STAGE ${CMAKE_PROJECT_NAME}FirstStage)
launchcore_add_first_stage(${H7_FIRST_STAGE}
    COPY_A ${BOARD_BOOTLOADER_COPY_A_BASE} COPY_B ${BOARD_BOOTLOADER_COPY_B_BASE}
    COPY_SIZE ${BOARD_BOOTLOADER_STAGING_SIZE}
    RAM_BASE 0x24000000 HANDOFF 0x20000080 STACK 0x20001000)

# ---------------------------------------------------------------- artifacts
set(_bootloader_bin "${CMAKE_BINARY_DIR}/${H7_BOOTLOADER}.bin")
set(_bundle "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bootloader.lcbundle")
set(_package "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.seds")
add_custom_command(TARGET ${H7_BOOTLOADER} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${H7_BOOTLOADER}> "${_bootloader_bin}"
    VERBATIM)

# Slot images: Debug labels them NO-SIGN (bench bootloader); signing builds
# leave them unsigned here and sign them below together with the bundle.
if(H7_SIGNING)
    set(_h7_image_sign_args)
    set(_h7_bundle_sign_args --no-sign)  # signed in place by tools/sign_release.py
else()
    set(_h7_image_sign_args --no-sign)
    set(_h7_bundle_sign_args --no-sign)
endif()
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
                --version "${LAUNCHCORE_APP_VERSION}" --xip ${_h7_image_sign_args}
        VERBATIM)
endfunction()
h7_make_image(${CMAKE_PROJECT_NAME} A ${BOARD_VECTOR_TABLE} ${BOARD_SLOT_A_BASE})
h7_make_image(${H7_APP_SLOT_B} B ${BOARD_SLOT_B_VECTOR_TABLE} ${BOARD_SLOT_B_BASE})
set(_slot_a_img "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slotA.launchcore.img")
set(_slot_b_img "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.slotB.launchcore.img")

add_custom_command(OUTPUT "${_bundle}"
    COMMAND "${Python3_EXECUTABLE}" "${LC}/tools/mkbundle.py"
            --bootloader "${_bootloader_bin}" --bootloader-version "${H7_BOOTLOADER_VERSION}"
            ${_h7_bundle_sign_args} --output "${_bundle}"
    DEPENDS ${H7_BOOTLOADER} "${LC}/tools/mkbundle.py"
    VERBATIM)

set(_package_inputs ${CMAKE_PROJECT_NAME} ${H7_APP_SLOT_B} "${_bundle}")
set(_bootloader_hex_inputs "${_bundle}")
if(H7_SIGNING)
    # One passphrase prompt (or the OS password store) for both images and the
    # bundle; then every signature is checked against the trusted public keys.
    set(_signed_stamp "${CMAKE_BINARY_DIR}/h7-signed.stamp")
    set(_pub_args)
    foreach(_pub IN LISTS H7_SIGNING_PUBLIC_KEYS_EFFECTIVE)
        list(APPEND _pub_args --pub "${_pub}")
    endforeach()
    add_custom_command(OUTPUT "${_signed_stamp}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/sign_release.py"
                --launchcore "${LC}" --key-file "${H7_SIGNING_KEY_FILE_EFFECTIVE}" ${_pub_args}
                --image "${_slot_a_img}" --image "${_slot_b_img}" --bundle "${_bundle}"
                --stamp "${_signed_stamp}"
        DEPENDS ${CMAKE_PROJECT_NAME} ${H7_APP_SLOT_B} "${_bundle}"
                "${CMAKE_SOURCE_DIR}/tools/sign_release.py" "${H7_SIGNING_KEY_FILE_EFFECTIVE}"
        COMMENT "Signing slot images and bootloader bundle (Ed25519)"
        USES_TERMINAL
        VERBATIM)
    list(APPEND _package_inputs "${_signed_stamp}")
    list(APPEND _bootloader_hex_inputs "${_signed_stamp}")
endif()
add_custom_command(OUTPUT "${_package}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/mkpackage.py"
            --slot-a "${_slot_a_img}" --slot-b "${_slot_b_img}"
            --bootloader-bundle "${_bundle}"
            --app-version "${LAUNCHCORE_APP_VERSION}" --bootloader-version "${H7_BOOTLOADER_VERSION}"
            --output "${_package}"
    DEPENDS ${_package_inputs} "${CMAKE_SOURCE_DIR}/tools/mkpackage.py"
    VERBATIM)
# For SWD: the first stage and the bootloader in both copies.
set(_bootloader_hex "${CMAKE_BINARY_DIR}/${H7_BOOTLOADER}.hex")
add_custom_command(OUTPUT "${_bootloader_hex}"
    COMMAND "${Python3_EXECUTABLE}" "${LC}/tools/mkbootfactory.py"
            --first-stage "$<TARGET_FILE_DIR:${H7_FIRST_STAGE}>/${H7_FIRST_STAGE}.bin" --bundle "${_bundle}"
            --copy ${BOARD_BOOTLOADER_COPY_A_BASE} --copy ${BOARD_BOOTLOADER_COPY_B_BASE}
            --copy-size ${BOARD_BOOTLOADER_STAGING_SIZE} --output "${_bootloader_hex}"
    DEPENDS ${H7_FIRST_STAGE} ${_bootloader_hex_inputs} "${LC}/tools/mkbootfactory.py"
    VERBATIM)
add_custom_target(h7-package ALL DEPENDS "${_package}" "${_bootloader_hex}")
