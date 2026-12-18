#pragma once
/*
 * What the bootloader handed over: LaunchCore's boot-info block (first 128
 * bytes of DTCM, written just before the jump). The stm32h7_external_basic
 * template stores the HyperBus probe results as board data tagged
 * H7_BOOT_INFO_HYPERBUS_TAG.
 *
 * A missing or corrupt block (cold boot under a debugger that bypassed the
 * bootloader) reads as "nothing known": external memories not usable.
 */
#include "launchcore/drivers/hyperbus_boot_facts.h"

#include <stdbool.h>
#include <stdint.h>

bool h7_boot_info_valid(void);
bool h7_boot_hyperram_ok(void);
bool h7_boot_hyperflash_ok(void);
uint32_t h7_boot_reset_reason(void);
uint32_t h7_boot_bootloader_version(void); /* 0 when unknown */
/* 0: one bootloader in sector 0, without a first stage. Else 1 (copy A) or 2
 * (copy B) runs, +4 while it is on trial. */
uint8_t h7_boot_bootloader_copies(void);
bool h7_boot_hyperbus_facts(launchcore_hyperbus_boot_facts_t *out);
/* Bootloader thermal protection (boot-info 1.1, LaunchCore 3.3 bootloaders):
 * true when this start follows a thermal power-down the bootloader saw (it
 * clears RTC->BKP30R itself). False with older bootloaders. */
bool h7_boot_after_thermal_shutdown(void);
