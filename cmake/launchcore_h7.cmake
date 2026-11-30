# LaunchCore integration for the H7 Prototype: bootloader target, application
# update library, image/bundle/package generation.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG e2eea7d94245168dc63d31e160f4cb7bdc7688c3
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
include("${CMAKE_SOURCE_DIR}/cmake/launchcore_strict_api.cmake")
launchcore_require_strict_api("${sedslaunchcore_SOURCE_DIR}")
set(LC "${sedslaunchcore_SOURCE_DIR}")

set(H7_LC_INCLUDES
    "${CMAKE_SOURCE_DIR}/Bootloader/include_override"   # must precede LaunchCore's include dir
    "${LC}/bootloader/include"
    "${LC}/update_lib/include"
    "${LC}/update_lib/src")

# ---------------------------------------------------------------- application side
target_sources(h7_app PRIVATE
    "${LC}/bootloader/src/crc32.c"
    "${LC}/bootloader/src/metadata.c"
    "${LC}/bootloader/src/persist.c"
    "${LC}/bootloader/src/image_validate.c"
    "${LC}/bootloader/src/bundle.c"
    "${LC}/update_lib/src/update_begin.c"
    "${LC}/update_lib/src/update_write.c"
    "${LC}/update_lib/src/update_finish.c"
    "${LC}/update_lib/src/update_abort.c"
    "${LC}/update_lib/src/bundle_update.c"
    "${LC}/update_lib/src/confirm_boot.c"
    "${LC}/update_lib/src/update_status.c")
target_include_directories(h7_app BEFORE PRIVATE ${H7_LC_INCLUDES})

# ---------------------------------------------------------------- bootloader
set(H7_BOOTLOADER ${CMAKE_PROJECT_NAME}Bootloader)
set(_lc_core app_install boot_select bootloader_update bundle delta crc32 image_validate
    metadata persist recovery_install main boot_jump)
list(TRANSFORM _lc_core PREPEND "${LC}/bootloader/src/")
list(TRANSFORM _lc_core APPEND ".c")
set(_hal "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Src")
add_executable(${H7_BOOTLOADER}
    ${_lc_core}
    "${CMAKE_SOURCE_DIR}/Bootloader/platform.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/recovery_transport.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/storage_board.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/storage_dispatch.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/hyperbus.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/hyperflash_boot.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/sha256_hardware.c"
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
    "${_hal}/stm32h7xx_hal_flash.c"
    "${_hal}/stm32h7xx_hal_flash_ex.c"
    "${_hal}/stm32h7xx_hal_ospi.c"
    "${_hal}/stm32h7xx_hal_hash.c"
    "${_hal}/stm32h7xx_hal_hash_ex.c"
    "${_hal}/stm32h7xx_hal_mdma.c")
target_include_directories(${H7_BOOTLOADER} BEFORE PRIVATE ${H7_LC_INCLUDES})
target_include_directories(${H7_BOOTLOADER} PRIVATE
    "${CMAKE_SOURCE_DIR}/Bootloader"
    "${CMAKE_SOURCE_DIR}/Core/Inc"
    "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Inc"
    "${CMAKE_SOURCE_DIR}/Drivers/STM32H7xx_HAL_Driver/Inc/Legacy"
    "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Device/ST/STM32H7xx/Include"
    "${CMAKE_SOURCE_DIR}/Drivers/CMSIS/Include"
    "${H7_GENERATED_DIR}")
target_compile_definitions(${H7_BOOTLOADER} PRIVATE
    USE_HAL_DRIVER STM32H735xx USE_PWR_DIRECT_SMPS_SUPPLY
    H7_BOOTLOADER_VERSION=${H7_BOOTLOADER_VERSION}
    H7_IS_BOOTLOADER=1)
target_compile_options(${H7_BOOTLOADER} PRIVATE -Os)
target_link_options(${H7_BOOTLOADER} PRIVATE
    -T "${CMAKE_SOURCE_DIR}/cmake/linker/bootloader.ld"
    "-Wl,-Map=${H7_BOOTLOADER}.map")
set_property(TARGET ${H7_BOOTLOADER} APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_SOURCE_DIR}/cmake/linker/bootloader.ld")
target_link_libraries(${H7_BOOTLOADER} m)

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
                --header-size "${BOARD_IMAGE_HEADER_BYTES}" --vector-alignment "${BOARD_IMAGE_HEADER_BYTES}"
                --version "${LAUNCHCORE_APP_VERSION}" --xip
        VERBATIM)
endfunction()
h7_make_image(${CMAKE_PROJECT_NAME} A ${BOARD_VECTOR_TABLE} ${BOARD_SLOT_A_BASE})
h7_make_image(${H7_APP_SLOT_B} B ${BOARD_SLOT_B_VECTOR_TABLE} ${BOARD_SLOT_B_BASE})

add_custom_command(OUTPUT "${_bundle}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/sign_bootloader.py"
            --launchcore-dir "${LC}" --bootloader "${_bootloader_bin}"
            --version "${H7_BOOTLOADER_VERSION}" --key-file "${H7_BOOTLOADER_SIGNING_KEY_FILE}"
            --output "${_bundle}"
    DEPENDS ${H7_BOOTLOADER} "${CMAKE_SOURCE_DIR}/tools/sign_bootloader.py"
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
