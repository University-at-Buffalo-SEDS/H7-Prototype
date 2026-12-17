# The LaunchCore release used by the firmware (cmake/launchcore_h7.cmake) and by
# the hardware test firmware (HwTest/CMakeLists.txt). Sets LC.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG e50d0ba6c3791d2ceb6a58f9f1fc5ead9fcaebcb   # v3.1.0 release: two bootloader copies, .seds packages, combined updates, fast functions
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
set(LC "${sedslaunchcore_SOURCE_DIR}")
