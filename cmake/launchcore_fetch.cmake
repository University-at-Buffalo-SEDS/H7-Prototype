# The LaunchCore release used by the firmware (cmake/launchcore_h7.cmake) and by
# the hardware test firmware (HwTest/CMakeLists.txt). Sets LC.
include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(
    sedslaunchcore
    GIT_REPOSITORY https://github.com/University-at-Buffalo-SEDS/SEDSLaunchCore.git
    GIT_TAG ae6c7b281a79af5988c7dda25e958274aad1377d   # v4.1.0 release: flash ECC / torn-word handling in the bootloader
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(sedslaunchcore)
if(NOT sedslaunchcore_POPULATED)
    FetchContent_Populate(sedslaunchcore)
endif()
set(LC "${sedslaunchcore_SOURCE_DIR}")
