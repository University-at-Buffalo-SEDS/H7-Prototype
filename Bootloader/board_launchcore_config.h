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

/* LAUNCHCORE_SIGNING (Ed25519 images, bundles and provisioning records) comes
 * from CMake: 1 for Release/Flight (H7_SIGNING=ON, keys from
 * launchcore_enable_signing), 0 for the Debug no-sign bench bootloader. It must
 * be the same in the bootloader and the application. LAUNCHCORE_VERIFY_AT_BOOT
 * follows it (full CRC-32 + SHA-256 + signature check of the slot on every
 * boot, on the CRC unit and HASH peripheral). */

/* Boot-info block in the first 128 bytes of DTCM. The bootloader never uses
 * DTCM; the application linker scripts reserve it (BOOT_INFO_REGION DTCM). */
#define LAUNCHCORE_BOOT_INFO_ENABLE 1
#define LAUNCHCORE_BOOT_INFO_PLATFORM_HOOK 1
#define LAUNCHCORE_BOOT_INFO_ADDR 0x20000000u

/* Two bootloader copies behind a first stage. The hand-off lies in DTCM behind
 * the boot-info block; the bootloader runs from AXI SRAM
 * (linker_bootloader_ram.ld). cmake/launchcore_h7.cmake gives the first stage
 * the same numbers. FROZEN: the first stage is never updated. */
#define LAUNCHCORE_BOOTLOADER_COPIES 1
#define LAUNCHCORE_FIRST_STAGE_HANDOFF 0x20000080u
#define LAUNCHCORE_BOOTLOADER_RAM_BASE 0x24000000u

/* board_data tag the stm32h7_external_basic template uses for the HyperBus
 * probe results (launchcore_hyperbus_boot_facts_t), "H7HB". */
#define H7_BOOT_INFO_HYPERBUS_TAG 0x42483748u
