#pragma once
#include <stdint.h>
/* Board override of LaunchCore's launchcore/config.h (this directory is placed
 * ahead of LaunchCore's include path). LaunchCore hard-codes
 * LAUNCHCORE_BOOTLOADER_VERSION to 1; bootloader updates are only applied when
 * a bundle carries a newer version, so the board build injects its own
 * (CMake: H7_BOOTLOADER_VERSION). Keep in step with upstream config.h. */
#ifndef H7_BOOTLOADER_VERSION
#error "H7_BOOTLOADER_VERSION must be defined by the build"
#endif
#define LAUNCHCORE_BOOTLOADER_VERSION ((uint32_t)H7_BOOTLOADER_VERSION)
#define LAUNCHCORE_DEFAULT_MAX_BOOT_ATTEMPTS 3u
