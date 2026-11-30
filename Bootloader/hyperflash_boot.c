/* Blocking HyperFlash backend for the bootloader (runs from internal flash). */
#include "board_config.h"
#include "hyperbus.h"
#include "hyperflash_backend.h"
#include "launchcore/platform.h"

#include <string.h>

bool hf_available(void)
{
    return g_hb_flash.probed;
}

int hf_erase_sector(uint32_t offset)
{
    platform_feed_watchdog();
    const hb_status_t st = hb_flash_erase_sector_blocking(offset);
    platform_feed_watchdog();
    return st == HB_OK ? 0 : -1;
}

int hf_program(uint32_t offset, const void *data, uint32_t len)
{
    uint8_t buf[BOARD_HYPERFLASH_PAGE_BYTES] __attribute__((aligned(4)));
    if (len == 0u || len > sizeof(buf)) return -1;
    const uint32_t padded = (len + BOARD_HYPERFLASH_ECC_UNIT_BYTES - 1u) &
                            ~(BOARD_HYPERFLASH_ECC_UNIT_BYTES - 1u);
    memset(buf, 0xFF, padded);
    memcpy(buf, data, len);
    hb_flash_exit_mmap();
    return hb_flash_program_page(offset, buf, padded) == HB_OK ? 0 : -1;
}

int hf_read(uint32_t offset, void *data, uint32_t len)
{
    /* Memory-mapped reads are far faster than indirect ones for validation. */
    if (!hb_flash_is_mmap()) hb_flash_enter_mmap();
    memcpy(data, (const void *)(uintptr_t)(BOARD_HYPERFLASH_BASE + offset), len);
    return 0;
}

int hf_enable_mmap(void)
{
    if (!g_hb_flash.probed) return -1;
    hb_flash_enter_mmap();
    return 0;
}
