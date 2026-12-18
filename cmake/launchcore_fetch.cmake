# The LaunchCore release used by the firmware (cmake/launchcore_h7.cmake) and by
# the hardware test firmware (HwTest/CMakeLists.txt). Sets LC.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG f2a8d996bc06a310be73345d77cb6c2a12acccad   # v3.2.0 release: fast functions by name (HAL interrupts in ITCM)
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
set(LC "${sedslaunchcore_SOURCE_DIR}")
