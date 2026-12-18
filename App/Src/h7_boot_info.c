#include "h7_boot_info.h"

#include "launchcore/boot_info.h"
#include "launchcore/bootloader_copies.h"
#include "launchcore/config.h"
#include "launchcore/image.h"
#if __has_include("launchcore/thermal.h")
#include "launchcore/thermal.h" /* LaunchCore 3.3 and later */
#endif

static launchcore_boot_info_t s_info;
static bool s_read;
static bool s_valid;

/* Read once, on first use after .bss is initialised. Nothing else uses the
 * block's DTCM bytes (the slot linker scripts reserve them). */
static const launchcore_boot_info_t *info(void)
{
    if (!s_read) {
        s_valid = launchcore_boot_info_read(&s_info) == LAUNCHCORE_BOOT_INFO_OK;
        s_read = true;
    }
    return s_valid ? &s_info : 0;
}

bool h7_boot_info_valid(void)
{
    return info() != 0;
}

bool h7_boot_hyperram_ok(void)
{
    const launchcore_boot_info_t *i = info();
    return i && (i->ext_mem_flags & LAUNCHCORE_BOOT_INFO_EXT_RAM_OK) != 0u;
}

bool h7_boot_hyperflash_ok(void)
{
    const launchcore_boot_info_t *i = info();
    return i && (i->ext_mem_flags & LAUNCHCORE_BOOT_INFO_EXT_FLASH_OK) != 0u;
}

uint32_t h7_boot_reset_reason(void)
{
    const launchcore_boot_info_t *i = info();
    return i ? i->reset_reason : 0u;
}

uint32_t h7_boot_bootloader_version(void)
{
    const launchcore_boot_info_t *i = info();
    return i ? i->bootloader_version : 0u;
}

uint8_t h7_boot_bootloader_copies(void)
{
    const launchcore_bootloader_copies_t c = launchcore_bootloader_copies_from_boot_info();
    return c.running < 0 ? 0u : (uint8_t)(1 + c.running + (c.trial ? 4 : 0));
}

bool h7_boot_hyperbus_facts(launchcore_hyperbus_boot_facts_t *out)
{
    const launchcore_boot_info_t *i = info();
    return i && launchcore_boot_info_get_board_data(i, H7_BOOT_INFO_HYPERBUS_TAG, out, sizeof(*out));
}

bool h7_boot_after_thermal_shutdown(void)
{
#ifdef LAUNCHCORE_THERMAL_FLAG_AFTER_SHUTDOWN
    const launchcore_boot_info_t *i = info();
    return i && launchcore_boot_info_has_field(i, LAUNCHCORE_BOOT_INFO_SIZE_V1_1) &&
           (i->thermal_flags & LAUNCHCORE_THERMAL_FLAG_AFTER_SHUTDOWN) != 0u;
#else
    return false;
#endif
}

/* SystemInit (LaunchCore update_lib/src/system_xip.c) asks before zeroing
 * .ext_bss in HyperRAM. It runs before .data/.bss exist, so read the block
 * into a local instead of the cache above. */
bool launchcore_xip_external_ram_ready(void)
{
    launchcore_boot_info_t i;
    /* The CRC code keeps its "unit tested" state in .bss, which still holds
     * whatever was in RAM: with a value it does not know it loops forever.
     * The self-test sets that state. */
    (void)launchcore_crc32_self_test();
    return launchcore_boot_info_read(&i) == LAUNCHCORE_BOOT_INFO_OK &&
           (i.ext_mem_flags & LAUNCHCORE_BOOT_INFO_EXT_RAM_OK) != 0u;
}
