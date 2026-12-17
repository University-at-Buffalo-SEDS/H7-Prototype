cmake_minimum_required(VERSION 3.22)

# Hardware test firmware (docs/hardware-tests.md): a separate bare-metal
# project, so it needs neither SEDSnet, Rust, ThreadX nor the bootloader.
# ./build.py hwtest configures it in build/HwTest. By hand:
#   cmake -S HwTest -B build/HwTest -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/gcc-arm-none-eabi.cmake "-DH7_HWTEST=ram;flash"

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_PROJECT_NAME H7-HwTest)
project(${CMAKE_PROJECT_NAME} C ASM)

# Same names and order as tools/hwtest.py and s_tests[] in Src/main.c.
set(H7_HWTEST_NAMES h7 rtc ram flash adc dac sd can header leds led-fun usb uart loop)
set(H7_HWTEST "" CACHE STRING "Tests to build in (list of: ${H7_HWTEST_NAMES})")
if(NOT H7_HWTEST)
    message(FATAL_ERROR "Set H7_HWTEST to one or more of: ${H7_HWTEST_NAMES}")
endif()
foreach(_name IN LISTS H7_HWTEST)
    if(NOT _name IN_LIST H7_HWTEST_NAMES)
        message(FATAL_ERROR "Unknown hardware test '${_name}'. Known: ${H7_HWTEST_NAMES}")
    endif()
endforeach()
set(_defs)
foreach(_name IN LISTS H7_HWTEST_NAMES)
    string(TOUPPER "${_name}" _upper)
    string(REPLACE "-" "_" _upper "${_upper}")
    if(_name IN_LIST H7_HWTEST)
        list(APPEND _defs HWTEST_${_upper}=1)
    else()
        list(APPEND _defs HWTEST_${_upper}=0)
    endif()
endforeach()

get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
include("${ROOT}/cmake/launchcore_fetch.cmake")

# The generated peripheral set-up is the application's own (Core/Src), and the
# HyperBus and clock drivers are the bootloader's (LaunchCore).
set(_core gpio dma adc dac tim crc cryp hash rng rtc dts fdcan sdmmc octospi usart usb_otg
    stm32h7xx_hal_msp system_stm32h7xx syscalls sysmem)
list(TRANSFORM _core PREPEND "${ROOT}/Core/Src/")
list(TRANSFORM _core APPEND ".c")
file(GLOB _hal "${ROOT}/Drivers/STM32H7xx_HAL_Driver/Src/*.c")
add_library(h7_hal OBJECT ${_hal} ${_core}
    "${LC}/bootloader/drivers/hyperbus/hyperbus_flash.c"
    "${LC}/bootloader/drivers/hyperbus/hyperbus_ram.c"
    "${LC}/bootloader/drivers/stm32h7/hyperbus_stm32h7.c"
    "${LC}/bootloader/drivers/stm32h7/stm32h7_clock.c")
add_executable(${CMAKE_PROJECT_NAME}
    Src/main.c Src/hwt_pure.c Src/leds.c Src/test_h7.c Src/test_memory.c Src/test_analog.c Src/test_io.c
    "${ROOT}/Bootloader/memory_bus.c" "${ROOT}/Bootloader/swd_link.c" "${ROOT}/startup_stm32h735xx.s")
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE h7_hal)
foreach(_t IN ITEMS h7_hal ${CMAKE_PROJECT_NAME})
    target_include_directories(${_t} PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/Inc"
        "${ROOT}/Core/Inc"
        "${ROOT}/Bootloader"
        "${LC}/bootloader/include"
        "${ROOT}/Drivers/STM32H7xx_HAL_Driver/Inc"
        "${ROOT}/Drivers/STM32H7xx_HAL_Driver/Inc/Legacy"
        "${ROOT}/Drivers/CMSIS/Device/ST/STM32H7xx/Include"
        "${ROOT}/Drivers/CMSIS/Include")
    target_compile_definitions(${_t} PRIVATE USE_HAL_DRIVER STM32H735xx USE_PWR_DIRECT_SMPS_SUPPLY)
    target_compile_options(${_t} PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2>)
endforeach()
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE ${_defs})
# The h7 test reads and writes ITCM, which starts at address 0.
target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-Wextra -Werror -fno-delete-null-pointer-checks>)
target_link_options(${CMAKE_PROJECT_NAME} PRIVATE -T "${CMAKE_CURRENT_LIST_DIR}/hwtest.ld")
set_property(TARGET ${CMAKE_PROJECT_NAME} APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/hwtest.ld")
add_custom_command(TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${CMAKE_PROJECT_NAME}> "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
    VERBATIM)
