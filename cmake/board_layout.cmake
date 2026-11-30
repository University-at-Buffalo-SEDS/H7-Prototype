# Reads the literal layout macros from Bootloader/board_config.h into CMake
# variables of the same name (e.g. BOARD_SLOT_A_BASE), so linker scripts and
# packaging use the single memory map.
file(STRINGS "${CMAKE_SOURCE_DIR}/Bootloader/board_config.h" _board_defines REGEX "^#define [A-Z0-9_]+ ")
foreach(_line IN LISTS _board_defines)
    if(_line MATCHES "^#define ([A-Z0-9_]+) (0x[0-9A-Fa-f]+|[0-9]+)u?$")
        set(${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()
foreach(_required BOARD_SLOT_A_BASE BOARD_SLOT_A_SIZE BOARD_SLOT_B_BASE BOARD_SLOT_B_SIZE
        BOARD_VECTOR_TABLE BOARD_SLOT_B_VECTOR_TABLE BOARD_IMAGE_HEADER_BYTES
        LAUNCHCORE_BOOTLOADER_SIZE BOARD_METADATA0_BASE)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "Bootloader/board_config.h must define ${_required} as a literal")
    endif()
endforeach()
