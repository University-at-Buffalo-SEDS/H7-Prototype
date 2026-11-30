# Application targets.  CubeMX's cmake/stm32cubemx/CMakeLists.txt adds its
# application sources to ${CMAKE_PROJECT_NAME}; they are moved into one OBJECT
# library (h7_app) that is linked into two executables, one per HyperFlash slot
# (images execute in place, so each slot needs its own link).
#
# Generated files replaced by board-owned equivalents in the application:
#   Core/Src/system_stm32h7xx.c -> App/Src/system_xip.c   (keeps the bootloader's clocks)
#   Core/Src/sysmem.c           -> App/Src/ext_heap.c     (malloc from HyperRAM)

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
    "${CMAKE_SOURCE_DIR}/Bootloader/hyperbus.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/storage_board.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/storage_dispatch.c"
    "${CMAKE_SOURCE_DIR}/Bootloader/sha256_hardware.c"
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
    H7_BOOTLOADER_VERSION=${H7_BOOTLOADER_VERSION}
    BOARD_WATCHDOG_ENABLE=$<BOOL:${ENABLE_BOARD_WATCHDOG}>
    H7_ENABLE_ENCRYPTION=$<BOOL:${H7_ENABLE_ENCRYPTION}>
    TELEMETRY_USE_TLSF=1
    TX_ENABLE_WFI)
# Code that runs from ITCM while the HyperFlash is out of memory-mapped mode
# must never call into flash: stop GCC from turning loops into memcpy/memset.
set_source_files_properties(
    "${CMAKE_SOURCE_DIR}/Bootloader/hyperbus.c"
    "${CMAKE_SOURCE_DIR}/App/Src/hyperflash_app.c"
    TARGET_DIRECTORY h7_app
    PROPERTIES COMPILE_OPTIONS "-O2;-fno-tree-loop-distribute-patterns;-fno-builtin")

get_target_property(_mx_link_libs ${CMAKE_PROJECT_NAME} LINK_LIBRARIES)
add_executable(${H7_APP_SLOT_B})
foreach(_t IN ITEMS ${CMAKE_PROJECT_NAME} ${H7_APP_SLOT_B})
    target_link_libraries(${_t} h7_app)
    if(_mx_link_libs)
        target_link_libraries(${_t} ${_mx_link_libs})
    endif()
endforeach()

# Per-slot linker scripts from one template.
include("${CMAKE_SOURCE_DIR}/cmake/board_layout.cmake")
function(h7_slot_link target slot_name vector_table slot_base slot_size)
    math(EXPR _code_size "${slot_size} - (${vector_table} - ${slot_base})" OUTPUT_FORMAT HEXADECIMAL)
    set(H7_SLOT_NAME ${slot_name})
    set(H7_VECTOR_TABLE ${vector_table})
    set(H7_SLOT_CODE_SIZE ${_code_size})
    set(_ld "${CMAKE_BINARY_DIR}/linker/app_slot${slot_name}.ld")
    configure_file("${CMAKE_SOURCE_DIR}/cmake/linker/app.ld.in" "${_ld}" @ONLY)
    target_link_options(${target} PRIVATE -T "${_ld}" "-Wl,-Map=${target}.map")
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_ld}")
endfunction()
h7_slot_link(${CMAKE_PROJECT_NAME} A ${BOARD_VECTOR_TABLE} ${BOARD_SLOT_A_BASE} ${BOARD_SLOT_A_SIZE})
h7_slot_link(${H7_APP_SLOT_B} B ${BOARD_SLOT_B_VECTOR_TABLE} ${BOARD_SLOT_B_BASE} ${BOARD_SLOT_B_SIZE})
