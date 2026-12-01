# Application targets.  CubeMX's cmake/stm32cubemx/CMakeLists.txt adds its
# application sources to ${CMAKE_PROJECT_NAME}; they are moved into one OBJECT
# library (h7_app) that is linked into two executables, one per HyperFlash slot
# (images execute in place, so each slot needs its own link).
#
# Generated files replaced in the application:
#   Core/Src/system_stm32h7xx.c -> LaunchCore update_lib/src/system_xip.c, which
#                                  compiles the generated file with SystemInit/
#                                  ExitRun0Mode renamed (keeps the bootloader's
#                                  clocks; cmake/launchcore_h7.cmake)
#   Core/Src/sysmem.c           -> App/Src/ext_heap.c (malloc from HyperRAM)
#
# LaunchCore sources, the HyperBus/XIP flash writer, the per-slot linker
# scripts and the ITCM isolation check are added by cmake/launchcore_h7.cmake.

set(H7_APP_SLOT_B ${CMAKE_PROJECT_NAME}-slotB)

get_target_property(_mx_sources ${CMAKE_PROJECT_NAME} SOURCES)
list(FILTER _mx_sources EXCLUDE REGEX "/Core/Src/sysmem\\.c$")
set_property(TARGET ${CMAKE_PROJECT_NAME} PROPERTY SOURCES "")

get_target_property(_drv_sources STM32_Drivers SOURCES)
list(FILTER _drv_sources EXCLUDE REGEX "/system_stm32h7xx\\.c$")
set_property(TARGET STM32_Drivers PROPERTY SOURCES ${_drv_sources})

file(GLOB H7_APP_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/App/Src/*.c")
add_library(h7_app OBJECT
    ${_mx_sources}
    ${H7_APP_SOURCES}
    "${CMAKE_SOURCE_DIR}/third_party/tlsf/tlsf.c")
target_link_libraries(h7_app PUBLIC stm32cubemx)
target_include_directories(h7_app PRIVATE
    "${CMAKE_SOURCE_DIR}/App/Inc"
    "${CMAKE_SOURCE_DIR}/Bootloader"
    "${CMAKE_SOURCE_DIR}/third_party/tlsf"
    "${H7_GENERATED_DIR}")
target_compile_definitions(h7_app PRIVATE
    "$<TARGET_PROPERTY:${CMAKE_PROJECT_NAME},COMPILE_DEFINITIONS>"
    "HB_FASTCODE=__attribute__((section(\".itcm_text\"),noinline))"
    H7_APP_VERSION_STRING="${LAUNCHCORE_APP_VERSION}"
    BOARD_WATCHDOG_ENABLE=$<BOOL:${ENABLE_BOARD_WATCHDOG}>
    H7_ENABLE_ENCRYPTION=$<BOOL:${H7_ENABLE_ENCRYPTION}>
    H7_E2E_DEV_FALLBACK=$<BOOL:${H7_E2E_DEV_FALLBACK}>
    H7_TEST_CRASH_AFTER_MS=${H7_TEST_CRASH_AFTER_MS}u
    TELEMETRY_USE_TLSF=1
    TX_ENABLE_WFI)
get_target_property(_mx_link_libs ${CMAKE_PROJECT_NAME} LINK_LIBRARIES)
add_executable(${H7_APP_SLOT_B})
foreach(_t IN ITEMS ${CMAKE_PROJECT_NAME} ${H7_APP_SLOT_B})
    target_link_libraries(${_t} h7_app)
    if(_mx_link_libs)
        target_link_libraries(${_t} ${_mx_link_libs})
    endif()
endforeach()

include("${CMAKE_SOURCE_DIR}/cmake/board_layout.cmake")
