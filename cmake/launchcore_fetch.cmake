# The LaunchCore release used by the firmware (cmake/launchcore_h7.cmake) and by
# the hardware test firmware (HwTest/CMakeLists.txt). Sets LC.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG 69fe9be82cec8ddd6e66264106b77365d0d78ae1   # v4.0.0 release: two bootloader copies on every chip family
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
set(LC "${sedslaunchcore_SOURCE_DIR}")
