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
/* A flash word torn by a power loss reads as a bus fault on the STM32H7
 * (LaunchCore 4 requires saying so with two copies; launchcore/read_guard.h).
 * Since 4.1.0 every bootloader storage read runs in that guard (FAULTMASK,
 * BFHFNMIGN): a bus fault there, internal flash or HyperFlash, zeroes the
 * read, so the other metadata page or slot is used (docs/flash_ecc.md). */
#define LAUNCHCORE_FLASH_TORN_BUS_FAULT 1
#define LAUNCHCORE_BOOTLOADER_RAM_BASE 0x24000000u

/* Thermal protection in the bootloader (LaunchCore 3.3, docs/thermal.md there):
 * the template's STM32H7 hooks read the DTS, run the CPU at 260 MHz with the
 * buses unchanged and then pause it when hot, and power down into Standby at
 * 115 C with RTC->BKP30R = "THOT", the application's own marker. Limits are
 * LaunchCore's defaults, the same as App/Inc/h7_thermal.h: 90 / 100 / 85 /
 * 115 C, back to Standby at 105 C after a thermal power-down. */
#define LAUNCHCORE_THERMAL 1
/* Power down at 115 C instead of only slowing down (off by default in
 * LaunchCore). The H7 prototype is not a flight board, so it always may. */
#define LAUNCHCORE_THERMAL_POWER_DOWN 1

/* board_data tag the stm32h7_external_basic template uses for the HyperBus
 * probe results (launchcore_hyperbus_boot_facts_t), "H7HB". */
#define H7_BOOT_INFO_HYPERBUS_TAG 0x42483748u
