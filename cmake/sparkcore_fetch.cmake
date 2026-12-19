# SEDS SparkCore, the hardware test and benchmark framework behind HwTest/.
# Pinned to a release commit, never a branch. ./build.py hwtest --sparkcore DIR
# uses a local checkout instead (FETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE).
# Sets SPARKCORE_DIR and includes sparkcore.cmake (sparkcore_add_hwtest()).
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedssparkcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSSparkCore.git
    GIT_TAG 00c78e5e4c2aac4de0b359b570ff217d00fea274   # v0.1.0 release
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedssparkcore)
if(NOT sedssparkcore_POPULATED)
    FetchContent_Populate(sedssparkcore)
endif()
set(SPARKCORE_DIR "${sedssparkcore_SOURCE_DIR}")
include("${SPARKCORE_DIR}/cmake/sparkcore.cmake")
