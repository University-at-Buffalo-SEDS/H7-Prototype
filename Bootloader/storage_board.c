/*
 * LaunchCore storage driver for the H7 Prototype (shared by bootloader and app).
 *
 *   internal flash: metadata x2, persistent store, bootloader staging
 *   HyperFlash:     slot A, slot B (execute in place)
 *
 * HyperFlash slot erases are lazy: erase() only marks 256 KiB sectors as
 * needing an erase, and the first write into a marked sector erases it.
 * LaunchCore erases a whole 16 MiB slot before streaming an image; doing that
 * eagerly would cost ~50 s, most of it for sectors the image never uses.
 * Validation reads only the image range, so unerased tail sectors are inert.
 *
 * The HyperFlash backend (hf_*) is provided by Bootloader/hyperflash_boot.c
 * (blocking) or App/Src/hyperflash_app.c (ITCM, sliced, interrupt friendly).
 */
#include "board_config.h"
#include "hyperflash_backend.h"
#include "launchcore/storage.h"
#include "stm32h7xx_hal.h"

#include <string.h>

static const launchcore_storage_layout_t layout = {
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
};

#define HF_SECTORS (BOARD_HYPERFLASH_BYTES / BOARD_HYPERFLASH_SECTOR_BYTES)
static uint32_t s_erase_pending[HF_SECTORS / 32u];

static bool within(uint32_t a, uint32_t n, uint32_t base, uint32_t size)
{
    return n <= size && a >= base && a - base <= size - n;
}

static bool internal_writable(uint32_t a, uint32_t n)
{
    return within(a, n, BOARD_METADATA0_BASE, BOARD_METADATA_BYTES) ||
           within(a, n, BOARD_METADATA1_BASE, BOARD_METADATA_BYTES) ||
           within(a, n, BOARD_PERSIST_BASE, BOARD_PERSIST_SIZE) ||
           within(a, n, BOARD_BOOTLOADER_STAGING_BASE, BOARD_BOOTLOADER_STAGING_SIZE);
}

static bool external_writable(uint32_t a, uint32_t n)
{
    return within(a, n, BOARD_SLOT_A_BASE, BOARD_SLOT_A_SIZE) ||
           within(a, n, BOARD_SLOT_B_BASE, BOARD_SLOT_B_SIZE);
}

static bool is_internal(uint32_t a)
{
    return a >= LAUNCHCORE_INTERNAL_FLASH_BASE &&
           a - LAUNCHCORE_INTERNAL_FLASH_BASE < LAUNCHCORE_INTERNAL_FLASH_SIZE;
}

static void dcache_invalidate(uint32_t addr, uint32_t len)
{
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
    if ((SCB->CCR & SCB_CCR_DC_Msk) != 0u) {
        const uint32_t start = addr & ~31u;
        const uint32_t end = (addr + len + 31u) & ~31u;
        SCB_InvalidateDCache_by_Addr((void *)start, (int32_t)(end - start));
    }
#else
    (void)addr;
    (void)len;
#endif
}

/* ------------------------------------------------------------ internal flash */

static launchcore_storage_status_t internal_erase(uint32_t a, uint32_t n)
{
    if (n == 0u || (a - LAUNCHCORE_INTERNAL_FLASH_BASE) % BOARD_INTERNAL_SECTOR_BYTES != 0u ||
        n % BOARD_INTERNAL_SECTOR_BYTES != 0u || !internal_writable(a, n))
        return LAUNCHCORE_STORAGE_ERR_RANGE;
    if (HAL_FLASH_Unlock() != HAL_OK) return LAUNCHCORE_STORAGE_ERR_ERASE;
    FLASH_EraseInitTypeDef e = {
        .TypeErase = FLASH_TYPEERASE_SECTORS,
        .Banks = FLASH_BANK_1,
        .Sector = (a - LAUNCHCORE_INTERNAL_FLASH_BASE) / BOARD_INTERNAL_SECTOR_BYTES,
        .NbSectors = n / BOARD_INTERNAL_SECTOR_BYTES,
        .VoltageRange = FLASH_VOLTAGE_RANGE_3,
    };
    uint32_t err = 0u;
    const HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&e, &err);
    (void)HAL_FLASH_Lock();
    dcache_invalidate(a, n);
    return st == HAL_OK ? LAUNCHCORE_STORAGE_OK : LAUNCHCORE_STORAGE_ERR_ERASE;
}

static launchcore_storage_status_t internal_write(uint32_t a, const void *data, uint32_t n)
{
    if (data == NULL || n == 0u || (a % BOARD_INTERNAL_WRITE_BYTES) != 0u || !internal_writable(a, n))
        return LAUNCHCORE_STORAGE_ERR_RANGE;
    if (HAL_FLASH_Unlock() != HAL_OK) return LAUNCHCORE_STORAGE_ERR_WRITE;
    const uint8_t *src = data;
    launchcore_storage_status_t s = LAUNCHCORE_STORAGE_OK;
    for (uint32_t o = 0; o < n; o += BOARD_INTERNAL_WRITE_BYTES) {
        uint32_t words[BOARD_INTERNAL_WRITE_BYTES / 4u] __attribute__((aligned(32)));
        memset(words, 0xFF, sizeof(words));
        const uint32_t take = n - o > BOARD_INTERNAL_WRITE_BYTES ? BOARD_INTERNAL_WRITE_BYTES : n - o;
        memcpy(words, src + o, take);
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_FLASHWORD, a + o, (uint32_t)(uintptr_t)words) != HAL_OK) {
            s = LAUNCHCORE_STORAGE_ERR_WRITE;
            break;
        }
    }
    (void)HAL_FLASH_Lock();
    dcache_invalidate(a, n);
    if (s == LAUNCHCORE_STORAGE_OK && memcmp((const void *)(uintptr_t)a, data, n) != 0)
        s = LAUNCHCORE_STORAGE_ERR_VERIFY;
    return s;
}

/* ------------------------------------------------------------ HyperFlash */

static void mark_erase(uint32_t a, uint32_t n)
{
    const uint32_t first = (a - BOARD_HYPERFLASH_BASE) / BOARD_HYPERFLASH_SECTOR_BYTES;
    const uint32_t last = (a + n - 1u - BOARD_HYPERFLASH_BASE) / BOARD_HYPERFLASH_SECTOR_BYTES;
    for (uint32_t s = first; s <= last && s < HF_SECTORS; ++s) s_erase_pending[s / 32u] |= 1u << (s % 32u);
}

static launchcore_storage_status_t external_erase(uint32_t a, uint32_t n)
{
    if (n == 0u || (a - BOARD_HYPERFLASH_BASE) % BOARD_HYPERFLASH_SECTOR_BYTES != 0u ||
        n % BOARD_HYPERFLASH_SECTOR_BYTES != 0u || !external_writable(a, n))
        return LAUNCHCORE_STORAGE_ERR_RANGE;
    if (!hf_available()) return LAUNCHCORE_STORAGE_ERR_INIT;
    mark_erase(a, n);
    /* Erase the first sector now so the header write that follows is quick
     * and an interrupted update can never leave a stale valid header. */
    const uint32_t s = (a - BOARD_HYPERFLASH_BASE) / BOARD_HYPERFLASH_SECTOR_BYTES;
    if (hf_erase_sector(a - BOARD_HYPERFLASH_BASE) != 0) return LAUNCHCORE_STORAGE_ERR_ERASE;
    s_erase_pending[s / 32u] &= ~(1u << (s % 32u));
    dcache_invalidate(a, BOARD_HYPERFLASH_SECTOR_BYTES);
    return LAUNCHCORE_STORAGE_OK;
}

static launchcore_storage_status_t external_write(uint32_t a, const void *data, uint32_t n)
{
    if (data == NULL || n == 0u || (a % BOARD_HYPERFLASH_ECC_UNIT_BYTES) != 0u ||
        !external_writable(a, n))
        return LAUNCHCORE_STORAGE_ERR_RANGE;
    if (!hf_available()) return LAUNCHCORE_STORAGE_ERR_INIT;
    const uint8_t *src = data;
    uint32_t off = a - BOARD_HYPERFLASH_BASE;
    uint32_t left = n;
    while (left != 0u) {
        const uint32_t sector = off / BOARD_HYPERFLASH_SECTOR_BYTES;
        if ((s_erase_pending[sector / 32u] & (1u << (sector % 32u))) != 0u) {
            if (hf_erase_sector(sector * BOARD_HYPERFLASH_SECTOR_BYTES) != 0)
                return LAUNCHCORE_STORAGE_ERR_ERASE;
            s_erase_pending[sector / 32u] &= ~(1u << (sector % 32u));
            dcache_invalidate(BOARD_HYPERFLASH_BASE + sector * BOARD_HYPERFLASH_SECTOR_BYTES,
                              BOARD_HYPERFLASH_SECTOR_BYTES);
        }
        const uint32_t page_left = BOARD_HYPERFLASH_PAGE_BYTES - (off % BOARD_HYPERFLASH_PAGE_BYTES);
        const uint32_t take = left < page_left ? left : page_left;
        if (hf_program(off, src, take) != 0) return LAUNCHCORE_STORAGE_ERR_WRITE;
        off += take;
        src += take;
        left -= take;
    }
    dcache_invalidate(a, n);
    uint8_t check[64];
    for (uint32_t o = 0; o < n; o += sizeof(check)) {
        const uint32_t take = n - o > sizeof(check) ? sizeof(check) : n - o;
        if (hf_read(a - BOARD_HYPERFLASH_BASE + o, check, take) != 0) return LAUNCHCORE_STORAGE_ERR_READ;
        if (memcmp(check, (const uint8_t *)data + o, take) != 0) return LAUNCHCORE_STORAGE_ERR_VERIFY;
    }
    return LAUNCHCORE_STORAGE_OK;
}

/* ------------------------------------------------------------ driver */

static launchcore_storage_status_t init(void)
{
    return LAUNCHCORE_STORAGE_OK;
}

static launchcore_storage_status_t erase(uint32_t a, uint32_t n)
{
    return is_internal(a) ? internal_erase(a, n) : external_erase(a, n);
}

static launchcore_storage_status_t write_data(uint32_t a, const void *data, uint32_t n)
{
    return is_internal(a) ? internal_write(a, data, n) : external_write(a, data, n);
}

static launchcore_storage_status_t read_data(uint32_t a, void *data, uint32_t n)
{
    if (data == NULL) return LAUNCHCORE_STORAGE_ERR_RANGE;
    if (within(a, n, LAUNCHCORE_INTERNAL_FLASH_BASE, LAUNCHCORE_INTERNAL_FLASH_SIZE)) {
        memcpy(data, (const void *)(uintptr_t)a, n);
        return LAUNCHCORE_STORAGE_OK;
    }
    if (within(a, n, BOARD_HYPERFLASH_BASE, BOARD_HYPERFLASH_BYTES)) {
        if (!hf_available()) return LAUNCHCORE_STORAGE_ERR_INIT;
        return hf_read(a - BOARD_HYPERFLASH_BASE, data, n) == 0 ? LAUNCHCORE_STORAGE_OK
                                                                 : LAUNCHCORE_STORAGE_ERR_READ;
    }
    return LAUNCHCORE_STORAGE_ERR_RANGE;
}

static launchcore_storage_status_t mapped(void)
{
    return hf_enable_mmap() == 0 ? LAUNCHCORE_STORAGE_OK : LAUNCHCORE_STORAGE_ERR_INIT;
}

static bool executable(uint32_t a)
{
    return within(a, 4u, BOARD_VECTOR_TABLE, BOARD_SLOT_A_SIZE - BOARD_IMAGE_HEADER_BYTES) ||
           within(a, 4u, BOARD_SLOT_B_VECTOR_TABLE, BOARD_SLOT_B_SIZE - BOARD_IMAGE_HEADER_BYTES);
}

static const launchcore_storage_layout_t *get_layout(void)
{
    return &layout;
}

const launchcore_storage_driver_t launchcore_board_storage_driver = {
    .init = init,
    .erase = erase,
    .write = write_data,
    .read = read_data,
    .enable_memory_mapped = mapped,
    .is_executable_addr = executable,
    .layout = get_layout,
};
