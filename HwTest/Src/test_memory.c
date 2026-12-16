/* ram: HyperRAM IC2 on OCTOSPI2. flash: HyperFlash IC1 on OCTOSPI1. Both use
 * the bootloader's controller set-up (CubeMX) and HyperBus driver (LaunchCore). */
#include "hwtest.h"

#include "launchcore/drivers/hyperbus.h"
#include "octospi.h"

#define RAM_BASE 0x70000000u
#define RAM_BYTES (64u * 1024u * 1024u)
#define FLASH_MAP 0x90000000u

/* ------------------------------------------------------------------ HyperRAM */

static void ram_reset(void)
{
    HAL_GPIO_WritePin(RAM_RESETn_GPIO_Port, RAM_RESETn_Pin, GPIO_PIN_RESET);
    HAL_Delay(1u);
    HAL_GPIO_WritePin(RAM_RESETn_GPIO_Port, RAM_RESETn_Pin, GPIO_PIN_SET);
    HAL_Delay(2u);
}

/* Uncached single accesses: data lines, address lines, byte strobes. */
static void ram_buses(void)
{
    hwt_fault_t data = {0}, addr = {0}, bytes = {0};
    volatile uint32_t *const w = (volatile uint32_t *)RAM_BASE;
    for (unsigned bit = 0; bit < 32u; ++bit) {
        for (unsigned inv = 0; inv < 2u; ++inv) {
            const uint32_t v = inv ? ~(1u << bit) : 1u << bit;
            w[0] = v;
            w[1] = ~v; /* so a floating bus cannot echo the value back */
            __DSB();
            const uint32_t got = w[0];
            if (got != v) hwt_fault_note(&data, RAM_BASE, v, got);
        }
    }
    hwt_check_faults(&data, true, "data lines (walking 1 and 0)");

    for (uint32_t off = 4u; off < RAM_BYTES; off <<= 1) w[off / 4u] = hwt_pattern(off);
    w[0] = hwt_pattern(0u);
    __DSB();
    for (uint32_t off = 4u; off < RAM_BYTES; off <<= 1)
        if (w[off / 4u] != hwt_pattern(off)) hwt_fault_note(&addr, RAM_BASE + off, hwt_pattern(off), w[off / 4u]);
    if (w[0] != hwt_pattern(0u)) hwt_fault_note(&addr, RAM_BASE, hwt_pattern(0u), w[0]);
    hwt_check_faults(&addr, true, "address bits (one cell per bit)");

    volatile uint8_t *const b = (volatile uint8_t *)RAM_BASE;
    for (unsigned lane = 0; lane < 4u; ++lane) {
        w[0] = 0xFFFFFFFFu;
        __DSB();
        b[lane] = 0x00u;
        __DSB();
        const uint32_t expected = ~(0xFFu << (8u * lane)), got = w[0];
        if (got != expected) hwt_fault_note(&bytes, RAM_BASE, expected, got);
    }
    hwt_check_faults(&bytes, true, "byte writes (RWDS masking)");
}

static void ram_fill(bool invert)
{
    volatile uint32_t *const w = (volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    for (uint32_t i = 0; i < RAM_BYTES / 4u; ++i) {
        w[i] = hwt_pattern(4u * i) ^ x;
        if ((i & 0xFFFFFu) == 0u) hwt_alive();
    }
    SCB_CleanInvalidateDCache(); /* everything read next comes from the chip */
}

static void ram_verify(hwt_fault_t *f, bool invert)
{
    const volatile uint32_t *const w = (const volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    for (uint32_t i = 0; i < RAM_BYTES / 4u; ++i) {
        const uint32_t expected = hwt_pattern(4u * i) ^ x, got = w[i];
        if (got != expected) hwt_fault_note(f, RAM_BASE + 4u * i, expected, got);
        if ((i & 0xFFFFFu) == 0u) hwt_alive();
    }
}

void test_ram_run(void)
{
    ram_reset();
    hwt_map_hyperram(false);
    hb_cycle_counter_init();
    MX_OCTOSPI2_Init();
    if (!hwt_check(hwt_mx_ok(), "OCTOSPI2 controller initialises")) return;
    hwt_info("if the board resets here, the RAM does not answer at all (no RWDS strobe)");
    const hb_status_t st = hb_ram_configure(NULL);
    hwt_check(st == HB_OK, "configuration register and quick memory test (CR0 0x%04X, status %d)", g_hb_ram.cr0, (int)st);
    ram_buses(); /* also after a failure: it names the bad lines */
    if (st != HB_OK) return;

    hwt_map_hyperram(true);
    for (unsigned pass = 0; pass < 2u; ++pass) {
        hwt_fault_t f = {0};
        uint32_t t0 = HAL_GetTick();
        ram_fill(pass == 1u);
        const uint32_t t1 = HAL_GetTick();
        if (pass == 1u) {
            hwt_info("holding the data for 3 s (refresh)");
            HAL_Delay(3000u);
        }
        const uint32_t t2 = HAL_GetTick();
        ram_verify(&f, pass == 1u);
        const uint32_t t3 = HAL_GetTick();
        hwt_check_faults(&f, true, pass == 0u ? "all 64 MiB, address pattern" : "all 64 MiB, inverted, after 3 s");
        hwt_info("write %lu MB/s, read %lu MB/s", (unsigned long)(RAM_BYTES / 1000u / (t1 - t0 + 1u)),
                 (unsigned long)(RAM_BYTES / 1000u / (t3 - t2 + 1u)));
    }
    SCB_CleanInvalidateDCache();
    hwt_map_hyperram(false);
}

/* ------------------------------------------------------------------ HyperFlash */

/* 48 MiB into the chip: past both application slots (they end at 0x92040000),
 * in space the firmware never uses. */
#define FLASH_TEST_OFFSET 0x03000000u
#define FLASH_SECTOR 0x00040000u
#define FLASH_PAGE 512u

static bool flash_erase(void)
{
    const uint32_t t0 = HAL_GetTick();
    const hb_status_t st = hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET);
    hwt_check(st == HB_OK, "erase 256 KiB sector: status %d, %lu ms (typically under 1000)", (int)st,
              (unsigned long)(HAL_GetTick() - t0));
    if (st != HB_OK) return false;
    hwt_fault_t f = {0};
    hb_flash_enter_mmap();
    for (uint32_t off = 0; off < FLASH_SECTOR; off += 4u) {
        const uint32_t got = *(const volatile uint32_t *)(FLASH_MAP + FLASH_TEST_OFFSET + off);
        if (got != 0xFFFFFFFFu) hwt_fault_note(&f, FLASH_MAP + FLASH_TEST_OFFSET + off, 0xFFFFFFFFu, got);
    }
    hb_flash_exit_mmap();
    return hwt_check_faults(&f, true, "sector reads blank");
}

static bool flash_program_verify(uint32_t x, const char *what)
{
    static uint32_t page[FLASH_PAGE / 4u];
    const uint32_t t0 = HAL_GetTick();
    for (uint32_t off = 0; off < FLASH_SECTOR; off += FLASH_PAGE) {
        for (uint32_t i = 0; i < FLASH_PAGE / 4u; ++i) page[i] = hwt_pattern(FLASH_TEST_OFFSET + off + 4u * i) ^ x;
        const hb_status_t st = hb_flash_program_page(FLASH_TEST_OFFSET + off, (const uint8_t *)page, FLASH_PAGE);
        if (st != HB_OK)
            return hwt_check(false, "program page at 0x%08lX: status %d", (unsigned long)(FLASH_MAP + FLASH_TEST_OFFSET + off),
                             (int)st);
    }
    const uint32_t t1 = HAL_GetTick();
    hwt_fault_t f = {0};
    hb_flash_enter_mmap();
    for (uint32_t off = 0; off < FLASH_SECTOR; off += 4u) {
        const uint32_t expected = hwt_pattern(FLASH_TEST_OFFSET + off) ^ x;
        const uint32_t got = *(const volatile uint32_t *)(FLASH_MAP + FLASH_TEST_OFFSET + off);
        if (got != expected) hwt_fault_note(&f, FLASH_MAP + FLASH_TEST_OFFSET + off, expected, got);
    }
    hb_flash_exit_mmap();
    const bool ok = hwt_check_faults(&f, true, what);
    hwt_info("programmed in %lu ms", (unsigned long)(t1 - t0));
    return ok;
}

/* Address bits above the sector must select something else. */
static void flash_aliases(void)
{
    uint32_t aliased = 0;
    hb_flash_enter_mmap();
    for (uint32_t bit = FLASH_SECTOR; bit < 0x04000000u; bit <<= 1) {
        bool same = true;
        for (uint32_t off = 0; off < 32u; off += 4u)
            same = same && *(const volatile uint32_t *)(FLASH_MAP + (FLASH_TEST_OFFSET ^ bit) + off) ==
                               hwt_pattern(FLASH_TEST_OFFSET + off);
        if (same) aliased |= bit;
    }
    hb_flash_exit_mmap();
    hwt_check(aliased == 0u, "high address bits are distinct (aliased: 0x%08lX)", (unsigned long)aliased);
}

void test_flash_run(void)
{
    HAL_GPIO_WritePin(FLASH_RESETn_GPIO_Port, FLASH_RESETn_Pin, GPIO_PIN_RESET);
    HAL_Delay(1u);
    HAL_GPIO_WritePin(FLASH_RESETn_GPIO_Port, FLASH_RESETn_Pin, GPIO_PIN_SET);
    HAL_Delay(5u);
    hwt_check(HAL_GPIO_ReadPin(FLASH_RSTOn_GPIO_Port, FLASH_RSTOn_Pin) == GPIO_PIN_SET, "RSTO# is high (chip out of reset)");
    hwt_check(HAL_GPIO_ReadPin(FLASH_INTn_GPIO_Port, FLASH_INTn_Pin) == GPIO_PIN_SET, "INT# is high (idle)");

    hwt_map_hyperflash();
    hb_cycle_counter_init();
    MX_OCTOSPI1_Init();
    if (!hwt_check(hwt_mx_ok(), "OCTOSPI1 controller initialises")) return;
    hwt_info("if the board resets here, the flash does not answer at all (no DS strobe)");
    if (!hwt_check(hb_flash_probe(NULL) == HB_OK, "S26HL512T answers with its ID")) return;
    hwt_info("ID 0x%04X 0x%04X 0x%04X, %s latency, status 0x%04X", g_hb_flash.id[0], g_hb_flash.id[1],
             g_hb_flash.id[2], g_hb_flash.variable_latency ? "variable" : "fixed", hb_flash_read_status());
    hwt_info("testing the sector at 0x%08lX; the firmware slots are not touched",
             (unsigned long)(FLASH_MAP + FLASH_TEST_OFFSET));
    if (!flash_erase() || !flash_program_verify(0u, "address pattern, 256 KiB")) return;
    flash_aliases();
    if (!flash_erase() || !flash_program_verify(0xFFFFFFFFu, "inverted pattern, 256 KiB")) return;
    (void)flash_erase(); /* leave it blank */
}
