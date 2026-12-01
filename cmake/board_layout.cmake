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

# LaunchCore's stm32h7_external_basic template sources include the template's
# own board_config.h. Every value both headers define must agree.
function(h7_check_board_config_matches template_header)
    file(STRINGS "${template_header}" _tpl REGEX "^#define [A-Z0-9_]+ ")
    set(_checked 0)
    foreach(_line IN LISTS _tpl)
        if(_line MATCHES "^#define ([A-Z0-9_]+) (0x[0-9A-Fa-f]+|[0-9]+)u?$")
            set(_name "${CMAKE_MATCH_1}")
            set(_value "${CMAKE_MATCH_2}")
            if(DEFINED ${_name})
                math(EXPR _a "${_value}")
                math(EXPR _b "${${_name}}")
                if(NOT _a EQUAL _b)
                    message(FATAL_ERROR "${_name}: Bootloader/board_config.h has ${${_name}}, "
                                        "LaunchCore's template has ${_value} (${template_header})")
                endif()
                math(EXPR _checked "${_checked} + 1")
            endif()
        endif()
    endforeach()
    if(_checked LESS 20)
        message(FATAL_ERROR "Only ${_checked} board_config.h values matched the LaunchCore template")
    endif()
endfunction()
