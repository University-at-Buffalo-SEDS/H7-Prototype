#pragma once
/*
 * H7 Prototype memory map (STM32H735IGK6 + S26HL512T HyperFlash + IS66WVH64M8 HyperRAM).
 *
 * Literal values only: build.py and LaunchCore's CMake parse these with simple
 * regexes (suffix matches must stay unique -- see tests/test_board_config.py).
 *
 * Internal flash (1 MiB, single bank, 8 x 128 KiB sectors, 32-byte flash word):
 *   0x08000000  first stage               128 KiB  sector 0 (starts a bootloader copy; never updated)
 *   0x08020000  LaunchCore metadata copy 0 128 KiB  sector 1
 *   0x08040000  LaunchCore metadata copy 1 128 KiB  sector 2
 *   0x08060000  persistent store          256 KiB  sectors 3-4 (two banks)
 *   0x080A0000  bootloader copy A         128 KiB  sector 5 (an update goes to the copy that does not run)
 *   0x080C0000  provisioning record       128 KiB  sector 6 (per-vehicle secrets)
 *   0x080E0000  bootloader copy B         128 KiB  sector 7
 *
 * HyperFlash (64 MiB, memory mapped at 0x90000000 by OCTOSPI1, 256 KiB sectors):
 *   0x90000000  guard (never written; hybrid 4 KiB parameter sectors if reconfigured)
 *   0x90040000  slot A  16 MiB  (vector table at +0x400)
 *   0x91040000  slot B  16 MiB  (vector table at +0x400)
 *   0x92040000  free    ~31.7 MiB
 *
 * Both application slots execute in place. Images are linked per slot.
 * Metadata and the persistent store live in internal flash, so the running
 * application never has to program the HyperFlash bank it executes from,
 * except for the inactive A/B slot, which it does from ITCM in short
 * critical sections (LaunchCore XIP flash writer, App/Src/h7_storage_driver.c).
 */
#define LAUNCHCORE_STM32_FAMILY "STM32H7"
#define LAUNCHCORE_INTERNAL_FLASH_BASE 0x08000000u
#define LAUNCHCORE_INTERNAL_FLASH_SIZE 0x00100000u
#define LAUNCHCORE_INTERNAL_SRAM_BASE 0x24000000u
#define LAUNCHCORE_INTERNAL_SRAM_SIZE 0x00050000u
/* The region at 0x08000000: the first stage. */
#define LAUNCHCORE_BOOTLOADER_SIZE 0x00020000u

/* Internal flash geometry (128 KiB sectors, 256-bit flash word). */
#define BOARD_INTERNAL_SECTOR_BYTES 0x00020000u
#define BOARD_INTERNAL_WRITE_BYTES 32u

#define BOARD_METADATA0_BASE 0x08020000u
#define BOARD_METADATA1_BASE 0x08040000u
#define BOARD_METADATA_BYTES 0x00020000u
#define BOARD_PERSIST_BASE 0x08060000u
#define BOARD_PERSIST_SIZE 0x00040000u
/* Two bootloader copies (LaunchCore docs/two_bootloader_copies.md). The staging
 * area is whichever does not run; A is only the default. */
#define BOARD_BOOTLOADER_COPY_A_BASE 0x080A0000u
#define BOARD_BOOTLOADER_COPY_B_BASE 0x080E0000u
#define BOARD_BOOTLOADER_STAGING_BASE 0x080A0000u
#define BOARD_BOOTLOADER_STAGING_SIZE 0x00020000u
/* Provisioning record (LaunchCore launchcore/provision.h): the SEDSnet E2E key
 * and other per-vehicle entries, written by the bootloader over LCRP. Internal
 * flash, so an RDP regression erases it. The application only reads it. */
#define BOARD_PROVISION_BASE 0x080C0000u
#define BOARD_PROVISION_SIZE 0x00020000u

/* HyperFlash geometry. */
#define BOARD_HYPERFLASH_BASE 0x90000000u
#define BOARD_HYPERFLASH_BYTES 0x04000000u
#define BOARD_HYPERFLASH_SECTOR_BYTES 0x00040000u
#define BOARD_HYPERFLASH_PAGE_BYTES 512u
#define BOARD_HYPERFLASH_ECC_UNIT_BYTES 16u

#define BOARD_SLOT_A_BASE 0x90040000u
#define BOARD_SLOT_A_SIZE 0x01000000u
#define BOARD_SLOT_B_BASE 0x91040000u
#define BOARD_SLOT_B_SIZE 0x01000000u
#define BOARD_IMAGE_HEADER_BYTES 0x00000400u
#define BOARD_VECTOR_TABLE 0x90040400u
#define BOARD_SLOT_B_VECTOR_TABLE 0x91040400u

/* HyperRAM (64 MiB, memory mapped at 0x70000000 by OCTOSPI2). */
#define BOARD_HYPERRAM_BASE 0x70000000u
#define BOARD_HYPERRAM_BYTES 0x04000000u

/* Every application write is a whole number of these, except an image's
 * final chunk (padded with 0xFF). Covers the 16-byte HyperFlash ECC unit and
 * the 32-byte internal flash word. */
#define BOARD_FLASH_WRITE_ALIGNMENT 32u
