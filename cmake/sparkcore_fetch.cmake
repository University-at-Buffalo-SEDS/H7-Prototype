# SEDS SparkCore, the hardware test and benchmark framework behind HwTest/
# (from SparkCore's cmake/sparkcore_fetch.cmake.example). Included by
# HwTest/CMakeLists.txt before sparkcore_add_hwtest(). Pinned to a commit,
# never a branch. The board's tools/hwtest.py
# (tools/board_hwtest.py.example) reads SPARKCORE_REF from this line and uses
# the same cache, so the host tool and the image come from one SparkCore.
# Cached in .deps/ (outside build/): only the first build needs a network.
# -DFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE=<checkout> uses another one
# (./build.py hwtest --sparkcore <checkout>). Sets SPARKCORE_DIR.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
set(SPARKCORE_REF 5f4f1f77437800180a02a5dd99d2aa5b493f8133) # sparkcore-0.2.0 branch (0.2.0)
get_filename_component(_spk_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_spk_cache "${_spk_root}/.deps/sparkcore-${SPARKCORE_REF}")
if(NOT FETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE AND EXISTS "${_spk_cache}/cmake/sparkcore.cmake")
    set(FETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE "${_spk_cache}")
endif()
FetchContent_Declare(
    sedssparkcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSSparkCore.git
    GIT_TAG ${SPARKCORE_REF}
    SOURCE_DIR "${_spk_cache}"
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedssparkcore)
if(NOT sedssparkcore_POPULATED)
    FetchContent_Populate(sedssparkcore)
endif()
set(SPARKCORE_DIR "${sedssparkcore_SOURCE_DIR}")
include("${SPARKCORE_DIR}/cmake/sparkcore.cmake")
