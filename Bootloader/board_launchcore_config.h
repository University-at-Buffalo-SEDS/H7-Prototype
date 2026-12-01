#pragma once
/*
 * LaunchCore build configuration for the H7 Prototype, included first by
 * launchcore/config.h (LAUNCHCORE_CONFIG_FILE). Used by the bootloader and by
 * the LaunchCore sources compiled into the application, so both agree.
 * LAUNCHCORE_BOOTLOADER_VERSION comes from CMake (H7_BOOTLOADER_VERSION).
 */

/* LCRP recovery over USART2 / ST-Link VCP (Bootloader/board_port.c). DATA
 * offsets are multiples of the HyperFlash ECC unit. */
#define LAUNCHCORE_RECOVERY_LCRP 1
#define LAUNCHCORE_LCRP_WRITE_ALIGN 16u

/* Bootloader updates carry HMAC-SHA256(key, SHA-256(image)); the key is
 * generated into the build from H7_BOOTLOADER_SIGNING_KEY_FILE. */
#define LAUNCHCORE_BOOTLOADER_SIGNATURE_HMAC 1

/* Boot-info block in the first 128 bytes of DTCM. The bootloader never uses
 * DTCM; the application linker scripts reserve it (BOOT_INFO_REGION DTCM). */
#define LAUNCHCORE_BOOT_INFO_ENABLE 1
#define LAUNCHCORE_BOOT_INFO_PLATFORM_HOOK 1
#define LAUNCHCORE_BOOT_INFO_ADDR 0x20000000u

/* board_data tag the stm32h7_external_basic template uses for the HyperBus
 * probe results (launchcore_hyperbus_boot_facts_t), "H7HB". */
#define H7_BOOT_INFO_HYPERBUS_TAG 0x42483748u
