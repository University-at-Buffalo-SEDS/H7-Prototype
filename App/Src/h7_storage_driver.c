/*
 * Application LaunchCore storage: the same memory map as the bootloader
 * (Bootloader/board_config.h), composed by LaunchCore's routing driver.
 *
 *   internal flash  metadata x2, persistent store, the bootloader copy that
 *                   does not run, provisioning record (read only here)
 *                   launchcore_stm32h7_flash_storage_driver (a different
 *                   device from the one we execute from: plain code is fine)
 *   HyperFlash      slot A/B, written while executing in place from the other
 *                   slot: launchcore_xip_flash_storage_driver, whose command
 *                   sequences run from ITCM with interrupts masked and erase
 *                   in suspend/resume slices (docs/xip_applications.md in
 *                   LaunchCore). Lazy erase: an update arms the 16 MiB slot
 *                   and each 256 KiB sector is erased right before its first
 *                   write.
 *
 * The bootloader's HyperBus probe results come from the boot-info block, so
 * the application never probes the device it is executing from.
 */
#include "board_config.h"
#include "h7_boot_info.h"
#include "h7_storage.h"
#include "launchcore/bootloader_copies.h"
#include "launchcore/drivers/hyperbus.h"
#include "launchcore/first_stage.h"
#include "launchcore/drivers/stm32h7_flash.h"
#include "launchcore/storage.h"
#include "launchcore/storage_route.h"
#include "launchcore/xip_flash_writer.h"
#include "stm32h7xx_hal.h"
#include "tx_api.h"

#include <stddef.h>

/* The bootloader staging area depends on which copy runs: set in
 * h7_storage_driver_register(). */
static launchcore_storage_layout_t layout = {
    .slot_a_base = BOARD_SLOT_A_BASE,
    .slot_a_size = BOARD_SLOT_A_SIZE,
    .slot_b_base = BOARD_SLOT_B_BASE,
    .slot_b_size = BOARD_SLOT_B_SIZE,
    .metadata0_base = BOARD_METADATA0_BASE,
    .metadata1_base = BOARD_METADATA1_BASE,
    .metadata_size = BOARD_METADATA_BYTES,
    .bootloader_base = LAUNCHCORE_INTERNAL_FLASH_BASE,
    .bootloader_size = LAUNCHCORE_BOOTLOADER_SIZE,
    .bootloader_staging_base = BOARD_BOOTLOADER_STAGING_BASE,
    .bootloader_staging_size = BOARD_BOOTLOADER_STAGING_SIZE,
    .app_staging_base = 0u,
    .app_staging_size = 0u,
    .persistent_data_base = BOARD_PERSIST_BASE,
    .persistent_data_size = BOARD_PERSIST_SIZE,
    .persistent_data_erase_size = BOARD_INTERNAL_SECTOR_BYTES,
    .persistent_data_write_size = BOARD_INTERNAL_WRITE_BYTES,
    .slot_erase_size = BOARD_HYPERFLASH_SECTOR_BYTES,
    .slot_b_is_delta = false,
    .supports_xip = true,
    /* Readable (launchcore_provision_get); never in internal_writable below:
     * only the bootloader stores provisioning records. */
    .provision_base = BOARD_PROVISION_BASE,
    .provision_size = BOARD_PROVISION_SIZE,
};

/* ------------------------------------------------------------------ HyperFlash (XIP writer) */

/* Between erase slices: let the other threads run for a tick. */
void launchcore_xip_yield(void)
{
    if (tx_thread_identify() != TX_NULL) tx_thread_sleep(1);
}

uint32_t launchcore_xip_millis(void)
{
    return HAL_GetTick();
}

bool h7_storage_flash_init(void)
{
    launchcore_hyperbus_boot_facts_t facts;
    if (!h7_boot_hyperbus_facts(&facts) || (facts.flags & LAUNCHCORE_BOOT_FACT_HYPERFLASH_OK) == 0u)
        return false;
    /* Reuse what the bootloader probed (command/read byte order, latency mode,
     * HLCR); never re-probe the device the CPU is fetching from. */
    hb_flash_adopt(NULL, facts.flash_cmd_lo_index, facts.flash_read_lo_index,
                   facts.flash_variable_latency != 0u, facts.flash_hlcr);
    static const launchcore_xip_writer_config_t xip = {
        .flash_base = BOARD_HYPERFLASH_BASE,
        .flash_size = BOARD_HYPERFLASH_BYTES,
        .sector_bytes = BOARD_HYPERFLASH_SECTOR_BYTES,
        .page_bytes = BOARD_HYPERFLASH_PAGE_BYTES,
        .ecc_unit_bytes = BOARD_HYPERFLASH_ECC_UNIT_BYTES,
        .layout = &layout, /* only slot A/B are writable */
    };
    return launchcore_xip_writer_init(&xip);
}

/* The XIP backend reports ERR_INIT from init() while the writer is disarmed,
 * which would fail every routed operation, persistent store included. Report
 * init OK and let each HyperFlash access fail on its own instead. */
static launchcore_storage_status_t hf_init(void) { return LAUNCHCORE_STORAGE_OK; }
static launchcore_storage_status_t hf_erase(uint32_t a, uint32_t n)
{
    return launchcore_xip_flash_storage_driver.erase(a, n);
}
static launchcore_storage_status_t hf_write(uint32_t a, const void *d, uint32_t n)
{
    return launchcore_xip_flash_storage_driver.write(a, d, n);
}
static launchcore_storage_status_t hf_read(uint32_t a, void *d, uint32_t n)
{
    return launchcore_xip_flash_storage_driver.read(a, d, n);
}
static launchcore_storage_status_t hf_mapped(void)
{
    return launchcore_xip_flash_storage_driver.enable_memory_mapped();
}
static bool hf_executable(uint32_t a)
{
    return (a >= BOARD_VECTOR_TABLE && a < BOARD_SLOT_A_BASE + BOARD_SLOT_A_SIZE) ||
           (a >= BOARD_SLOT_B_VECTOR_TABLE && a < BOARD_SLOT_B_BASE + BOARD_SLOT_B_SIZE);
}
static const launchcore_storage_layout_t *hf_layout(void) { return &layout; }

static const launchcore_storage_driver_t hyperflash_driver = {
    .init = hf_init,
    .erase = hf_erase,
    .write = hf_write,
    .read = hf_read,
    .enable_memory_mapped = hf_mapped,
    .is_executable_addr = hf_executable,
    .layout = hf_layout,
};

/* ------------------------------------------------------------------ internal flash */

/* A 128 KiB sector erase takes on the order of a second, so feed IWDG1 (4 s)
 * before each one, as the bootloader does. Harmless while IWDG1 is off. */
static void feed_watchdog(void)
{
    IWDG1->KR = 0xAAAAu;
}

static launchcore_region_t internal_writable[] = {
    {BOARD_BOOTLOADER_STAGING_BASE, 0u}, /* the copy that does not run */
    {BOARD_BOOTLOADER_STAGING_BASE, 0u}, /* the running copy: only its CONFIRMED mark */
    {BOARD_METADATA0_BASE, BOARD_METADATA_BYTES},
    {BOARD_METADATA1_BASE, BOARD_METADATA_BYTES},
    {BOARD_PERSIST_BASE, BOARD_PERSIST_SIZE},
};

static const launchcore_stm32h7_flash_config_t internal_cfg = {
    .base = LAUNCHCORE_INTERNAL_FLASH_BASE,
    .size = LAUNCHCORE_INTERNAL_FLASH_SIZE,
    .sector_bytes = BOARD_INTERNAL_SECTOR_BYTES,
    .write_bytes = BOARD_INTERNAL_WRITE_BYTES,
    .writable = internal_writable,
    .writable_count = sizeof(internal_writable) / sizeof(internal_writable[0]),
    .executable = NULL,
    .executable_count = 0u,
    .layout = &layout,
    .feed_watchdog = feed_watchdog,
    .invalidate_dcache = launchcore_stm32h7_dcache_invalidate,
};

/* ------------------------------------------------------------------ routing */

static const launchcore_storage_route_t routes[] = {
    {
        .base = LAUNCHCORE_INTERNAL_FLASH_BASE,
        .size = LAUNCHCORE_INTERNAL_FLASH_SIZE,
        .driver = &launchcore_stm32h7_flash_storage_driver,
        .geometry = {BOARD_INTERNAL_SECTOR_BYTES, BOARD_INTERNAL_WRITE_BYTES},
        .flags = LAUNCHCORE_STORAGE_ROUTE_NO_REPROGRAM | LAUNCHCORE_STORAGE_ROUTE_PARTIAL_UNIT,
    },
    {
        .base = BOARD_HYPERFLASH_BASE,
        .size = BOARD_HYPERFLASH_BYTES,
        .driver = &hyperflash_driver,
        .geometry = {BOARD_HYPERFLASH_SECTOR_BYTES, BOARD_HYPERFLASH_ECC_UNIT_BYTES},
        .flags = LAUNCHCORE_STORAGE_ROUTE_LAZY_ERASE | LAUNCHCORE_STORAGE_ROUTE_PARTIAL_UNIT |
                 LAUNCHCORE_STORAGE_ROUTE_MEMORY_MAPPED,
    },
};

static const launchcore_storage_route_table_t route_table = {
    .layout = &layout,
    .routes = routes,
    .route_count = sizeof(routes) / sizeof(routes[0]),
};

bool h7_storage_driver_register(void)
{
    const int running = launchcore_bootloader_copies_from_boot_info().running;
    launchcore_bootloader_copies_layout(&layout, BOARD_BOOTLOADER_COPY_A_BASE, BOARD_BOOTLOADER_COPY_B_BASE,
                                        BOARD_BOOTLOADER_STAGING_SIZE, running);
    if (running >= 0) {
        internal_writable[0] = (launchcore_region_t){layout.bootloader_staging_base, BOARD_BOOTLOADER_STAGING_SIZE};
        internal_writable[1] = (launchcore_region_t){
            layout.bootloader_copy_base[running] + LAUNCHCORE_COPY_CONFIRMED_AT(BOARD_BOOTLOADER_STAGING_SIZE),
            LAUNCHCORE_COPY_MARK_BYTES};
    }
    launchcore_stm32h7_flash_configure(&internal_cfg);
    if (launchcore_storage_route_configure(&route_table) != LAUNCHCORE_STORAGE_OK) return false;
    launchcore_storage_set_driver(&launchcore_storage_route_driver);
    return true;
}
