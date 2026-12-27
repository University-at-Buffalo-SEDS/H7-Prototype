# The LaunchCore release used by the firmware (cmake/launchcore_h7.cmake) and by
# the hardware test firmware (HwTest/CMakeLists.txt). Sets LC.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG 543945e794f554992fa5fc14d618431e30c3a11c   # v4.2.0 release: store free space and reserve, one-scan strict history
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
set(LC "${sedslaunchcore_SOURCE_DIR}")
