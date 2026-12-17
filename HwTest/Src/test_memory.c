/* ram: HyperRAM IC2 on OCTOSPI2. flash: HyperFlash IC1 on OCTOSPI1. Both use
 * the bootloader's controller set-up (CubeMX) and HyperBus driver (LaunchCore). */
#include "hwtest.h"

#include "launchcore/drivers/hyperbus.h"
#include "octospi.h"

#include <stdio.h>

#define RAM_BASE 0x70000000u
#define RAM_BYTES (64u * 1024u * 1024u)
#define FLASH_MAP 0x90000000u

/* ------------------------------------------------------------------ bus clock */

/* Slowest first. 100 MHz is the most the STM32H735 allows on HyperBus (DS13312
 * table 82); the bootloader and the application use 52 MHz (CubeMX). Both
 * controllers share the kernel clock: HCLK (260 MHz) or PLL2R (200 MHz). */
static const struct {
    uint32_t khz;
    uint32_t source;
    uint32_t prescaler;
} s_steps[] = {
    {13000u, RCC_OSPICLKSOURCE_D1HCLK, 20u}, {26000u, RCC_OSPICLKSOURCE_D1HCLK, 10u},
    {37142u, RCC_OSPICLKSOURCE_D1HCLK, 7u},  {52000u, RCC_OSPICLKSOURCE_D1HCLK, 5u},
    {65000u, RCC_OSPICLKSOURCE_D1HCLK, 4u},  {86666u, RCC_OSPICLKSOURCE_D1HCLK, 3u},
    {100000u, RCC_OSPICLKSOURCE_PLL2, 2u},
};
#define STEP_COUNT (sizeof(s_steps) / sizeof(s_steps[0]))
#define FIRMWARE_KHZ 52000u
#define FIRMWARE_STEP 3u
#define RAM_REFRESH 200u /* hospi2.Init.Refresh: 3.8 us at 52 MHz (the chip allows CS# low for 4 us) */
#define FLASH_CSHT 2u    /* hospi1.Init.ChipSelectHighTime at 52 MHz */

/* Only the clock and the times that are counted in it change; latency, sampling
 * and drive stay as the firmware has them. Nothing may access the memory. */
static void bus_clock(OCTOSPI_TypeDef *o, unsigned step)
{
    const uint32_t khz = s_steps[step].khz;
    if ((o->CR & OCTOSPI_CR_FMODE) == OCTOSPI_CR_FMODE || (o->SR & OCTOSPI_SR_BUSY) != 0u) {
        o->CR |= OCTOSPI_CR_ABORT;
        while ((o->CR & OCTOSPI_CR_ABORT) != 0u) {
        }
    }
    while ((o->SR & OCTOSPI_SR_BUSY) != 0u) {
    }
    o->CR &= ~OCTOSPI_CR_EN;
    __HAL_RCC_OSPI_CONFIG(s_steps[step].source);
    if (o == OCTOSPI2) {
        o->DCR4 = RAM_REFRESH * khz / FIRMWARE_KHZ;
    } else {
        const uint32_t csht = khz <= FIRMWARE_KHZ ? FLASH_CSHT : (FLASH_CSHT * khz + FIRMWARE_KHZ - 1u) / FIRMWARE_KHZ;
        MODIFY_REG(o->DCR1, OCTOSPI_DCR1_CSHT, (csht - 1u) << OCTOSPI_DCR1_CSHT_Pos);
    }
    MODIFY_REG(o->DCR2, OCTOSPI_DCR2_PRESCALER, (s_steps[step].prescaler - 1u) << OCTOSPI_DCR2_PRESCALER_Pos);
    while ((o->SR & OCTOSPI_SR_BUSY) != 0u) {
    }
    o->CR |= OCTOSPI_CR_EN;
}

/* One line per step. Up to the firmware's clock a failure fails the test;
 * above it, it only marks the limit. */
static bool step_result(unsigned step, bool ok, const char *detail)
{
    const uint32_t khz = s_steps[step].khz;
    if (ok || step <= FIRMWARE_STEP)
        hwt_check(ok, HWT_MHZ_FMT "%s: %s", HWT_MHZ(khz), step == FIRMWARE_STEP ? " (firmware)" : "", detail);
    else
        hwt_info("LIMIT: " HWT_MHZ_FMT " does not work: %s", HWT_MHZ(khz), detail);
    if (ok) hwt_sweep_passed(khz);
    hwt_sweep_step(0u, false);
    return ok;
}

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

static void ram_fill(bool invert, uint32_t from, uint32_t bytes)
{
    volatile uint32_t *const w = (volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    for (uint32_t i = from / 4u; i < (from + bytes) / 4u; ++i) {
        w[i] = hwt_pattern(4u * i) ^ x;
        if ((i & 0xFFFFFu) == 0u) hwt_alive();
    }
    SCB_CleanInvalidateDCache(); /* everything read next comes from the chip */
}

static void ram_verify(hwt_fault_t *f, bool invert, uint32_t from, uint32_t bytes)
{
    const volatile uint32_t *const w = (const volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    for (uint32_t i = from / 4u; i < (from + bytes) / 4u; ++i) {
        const uint32_t expected = hwt_pattern(4u * i) ^ x, got = w[i];
        if (got != expected) hwt_fault_note(f, RAM_BASE + 4u * i, expected, got);
        if ((i & 0xFFFFFu) == 0u) hwt_alive();
    }
}

static unsigned long mb_per_s(uint32_t bytes, uint32_t ms)
{
    return (unsigned long)(bytes / 1000u / (ms + 1u));
}

/* Chip reset, new clock, configuration register, quick memory test. */
static hb_status_t ram_start(unsigned step)
{
    hwt_unmap_hyperram();
    bus_clock(OCTOSPI2, step);
    ram_reset();
    hwt_map_hyperram(false);
    return hb_ram_configure(NULL);
}

static bool ram_step(unsigned step)
{
    char detail[96];
    const bool headroom = step > FIRMWARE_STEP, invert = (step & 1u) != 0u;
    const uint32_t khz = s_steps[step].khz;
    hwt_doing(HWT_MHZ_FMT ": chip reset, configuration, quick memory test", HWT_MHZ(khz));
    hwt_sweep_step(khz, headroom);
    const hb_status_t st = ram_start(step);
    if (st != HB_OK) {
        (void)snprintf(detail, sizeof(detail), "configuration or quick memory test failed (status %d)", (int)st);
        const bool ok = step_result(step, false, detail);
        if (!headroom) ram_buses(); /* names the bad lines */
        return ok;
    }
    /* Up to the firmware's clock the first and last 4 MiB (all of it follows);
     * above it, everything. */
    const uint32_t part = headroom ? RAM_BYTES : 4u * 1024u * 1024u;
    hwt_fault_t f = {0};
    hwt_map_hyperram(true);
    hwt_doing(HWT_MHZ_FMT ": writing %lu MiB", HWT_MHZ(khz), headroom ? 64ul : 8ul);
    const uint32_t t0 = HAL_GetTick();
    ram_fill(invert, 0u, part);
    if (!headroom) ram_fill(invert, RAM_BYTES - part, part);
    const uint32_t write_ms = HAL_GetTick() - t0;
    hwt_doing(HWT_MHZ_FMT ": reading it back", HWT_MHZ(khz));
    const uint32_t t1 = HAL_GetTick();
    ram_verify(&f, invert, 0u, part);
    if (!headroom) ram_verify(&f, invert, RAM_BYTES - part, part);
    const uint32_t t2 = HAL_GetTick(), bytes = headroom ? part : 2u * part;
    (void)snprintf(detail, sizeof(detail), "%lu MiB, %lu bad words, write %lu MB/s, read %lu MB/s",
                   (unsigned long)(bytes >> 20), (unsigned long)f.errors, mb_per_s(bytes, write_ms),
                   mb_per_s(bytes, t2 - t1));
    const bool ok = step_result(step, f.errors == 0u, detail);
    hwt_fault_details(&f, true);
    return ok;
}

/* All 64 MiB with a pattern and its inverse, at the firmware's clock. */
static bool ram_full(void)
{
    bool ok = true;
    for (unsigned pass = 0; pass < 2u; ++pass) {
        hwt_fault_t f = {0};
        hwt_doing("all 64 MiB: writing %s", pass == 0u ? "the address pattern" : "its inverse");
        const uint32_t t0 = HAL_GetTick();
        ram_fill(pass == 1u, 0u, RAM_BYTES);
        const uint32_t t1 = HAL_GetTick();
        if (pass == 1u) {
            hwt_doing("all 64 MiB: holding the data for 3 s (refresh)");
            HAL_Delay(3000u);
        }
        hwt_doing("all 64 MiB: reading it back");
        const uint32_t t2 = HAL_GetTick();
        ram_verify(&f, pass == 1u, 0u, RAM_BYTES);
        const uint32_t t3 = HAL_GetTick();
        ok = hwt_check_faults(&f, true, pass == 0u ? "all 64 MiB, address pattern" : "all 64 MiB, inverted, after 3 s") && ok;
        hwt_info("write %lu MB/s, read %lu MB/s", mb_per_s(RAM_BYTES, t1 - t0), mb_per_s(RAM_BYTES, t3 - t2));
    }
    return ok;
}

void test_ram_run(void)
{
    ram_reset();
    hwt_unmap_hyperram();
    hb_cycle_counter_init();
    MX_OCTOSPI2_Init();
    if (!hwt_check(hwt_mx_ok(), "OCTOSPI2 controller initialises")) return;
    hwt_info("if the board resets here, the RAM does not answer at all (no RWDS strobe)");
    if (!hwt_clock_ok()) {
        /* The steps assume 520 MHz. Still test it, at whatever HCLK / 5 is. */
        hwt_skip("clock sweep not run: the 25 MHz oscillator is not running");
        hwt_map_hyperram(false);
        hwt_check(hb_ram_configure(NULL) == HB_OK, "configuration register and quick memory test");
        ram_buses();
        hwt_unmap_hyperram();
        return;
    }
    bool ok = true;
    for (unsigned step = 0; ok && step <= FIRMWARE_STEP; ++step) ok = ram_step(step);
    if (ok) {
        hwt_map_hyperram(false);
        ram_buses();
        hwt_map_hyperram(true);
        ok = ram_full();
        hwt_info("faster than the firmware, to find the limit (a watchdog reset here is not a fault):");
        for (unsigned step = FIRMWARE_STEP + 1u; ok && step < STEP_COUNT; ++step) ok = ram_step(step);
    }
    hwt_unmap_hyperram();
    bus_clock(OCTOSPI2, FIRMWARE_STEP);
}

/* ------------------------------------------------------------------ HyperFlash */

/* 48 MiB into the chip: past both application slots (they end at 0x92040000),
 * in space the firmware never uses. */
#define FLASH_TEST_OFFSET 0x03000000u
#define FLASH_SECTOR 0x00040000u
#define FLASH_PAGE 512u

static uint32_t flash_word(uint32_t offset)
{
    return *(const volatile uint32_t *)(FLASH_MAP + offset);
}

/* Compares the test sector with the pattern (or with blank). */
static hwt_fault_t flash_compare(bool blank, uint32_t x)
{
    hwt_fault_t f = {0};
    hb_flash_enter_mmap();
    for (uint32_t off = FLASH_TEST_OFFSET; off < FLASH_TEST_OFFSET + FLASH_SECTOR; off += 4u) {
        const uint32_t expected = blank ? 0xFFFFFFFFu : hwt_pattern(off) ^ x, got = flash_word(off);
        if (got != expected) hwt_fault_note(&f, FLASH_MAP + off, expected, got);
    }
    hb_flash_exit_mmap();
    return f;
}

static hb_status_t flash_program(uint32_t x)
{
    static uint32_t page[FLASH_PAGE / 4u];
    for (uint32_t off = FLASH_TEST_OFFSET; off < FLASH_TEST_OFFSET + FLASH_SECTOR; off += FLASH_PAGE) {
        for (uint32_t i = 0; i < FLASH_PAGE / 4u; ++i) page[i] = hwt_pattern(off + 4u * i) ^ x;
        const hb_status_t st = hb_flash_program_page(off, (const uint8_t *)page, FLASH_PAGE);
        if (st != HB_OK) return st;
        hwt_alive();
    }
    return HB_OK;
}

/* Address bits above the sector must select something else. x: as programmed. */
static void flash_aliases(uint32_t x)
{
    uint32_t aliased = 0;
    hb_flash_enter_mmap();
    for (uint32_t bit = FLASH_SECTOR; bit < 0x04000000u; bit <<= 1) {
        bool same = true;
        for (uint32_t off = 0; off < 32u; off += 4u)
            same = same && flash_word((FLASH_TEST_OFFSET ^ bit) + off) == (hwt_pattern(FLASH_TEST_OFFSET + off) ^ x);
        if (same) aliased |= bit;
    }
    hb_flash_exit_mmap();
    hwt_check(aliased == 0u, "high address bits are distinct (aliased: 0x%08lX)", (unsigned long)aliased);
}

static void flash_reset(void)
{
    HAL_GPIO_WritePin(FLASH_RESETn_GPIO_Port, FLASH_RESETn_Pin, GPIO_PIN_RESET);
    HAL_Delay(1u);
    HAL_GPIO_WritePin(FLASH_RESETn_GPIO_Port, FLASH_RESETn_Pin, GPIO_PIN_SET);
    HAL_Delay(5u);
}

static uint32_t flash_step_xor(unsigned step)
{
    return (step & 1u) != 0u ? 0xFFFFFFFFu : 0u; /* every bit is programmed both ways */
}

static bool flash_step(unsigned step)
{
    char detail[96];
    const uint32_t x = flash_step_xor(step), khz = s_steps[step].khz;
    hwt_doing(HWT_MHZ_FMT ": chip reset, ID%s", HWT_MHZ(khz), step > 0u ? ", reading what the slower step wrote" : "");
    hwt_sweep_step(khz, step > FIRMWARE_STEP);
    hb_flash_exit_mmap();
    bus_clock(OCTOSPI1, step);
    flash_reset();
    if (hb_flash_probe(NULL) != HB_OK) return step_result(step, false, "the chip does not answer with its ID");
    if (step == 0u)
        hwt_info("ID 0x%04X 0x%04X 0x%04X, %s latency, status 0x%04X", g_hb_flash.id[0], g_hb_flash.id[1],
                 g_hb_flash.id[2], g_hb_flash.variable_latency ? "variable" : "fixed", hb_flash_read_status());
    /* Read what the slower step wrote before erasing anything, so that no erase
     * or program command goes out on a clock that garbles addresses. */
    hwt_fault_t f = {0};
    if (step > 0u) f = flash_compare(false, flash_step_xor(step - 1u));
    if (f.errors != 0u) {
        (void)snprintf(detail, sizeof(detail), "reading the previous data: %lu bad words", (unsigned long)f.errors);
        const bool ok = step_result(step, false, detail);
        hwt_fault_details(&f, true);
        return ok;
    }
    hwt_doing(HWT_MHZ_FMT ": erasing 256 KiB", HWT_MHZ(khz));
    const uint32_t t0 = HAL_GetTick();
    hb_status_t st = hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET);
    const uint32_t t1 = HAL_GetTick();
    hwt_alive();
    if (st != HB_OK) {
        (void)snprintf(detail, sizeof(detail), "erase failed (status %d, %lu ms)", (int)st, (unsigned long)(t1 - t0));
        return step_result(step, false, detail);
    }
    f = flash_compare(true, 0u);
    const bool blank = f.errors == 0u;
    if (blank) hwt_doing(HWT_MHZ_FMT ": blank; programming 256 KiB", HWT_MHZ(khz));
    const uint32_t t2 = HAL_GetTick();
    if (blank) st = flash_program(x);
    const uint32_t t3 = HAL_GetTick();
    if (blank && st == HB_OK) {
        hwt_doing(HWT_MHZ_FMT ": reading it back", HWT_MHZ(khz));
        f = flash_compare(false, x);
    }
    (void)snprintf(detail, sizeof(detail), "erase %lu ms%s, program %lu ms (status %d), %lu bad words",
                   (unsigned long)(t1 - t0), blank ? "" : " but NOT BLANK", (unsigned long)(t3 - t2), (int)st,
                   (unsigned long)f.errors);
    const bool ok = step_result(step, blank && st == HB_OK && f.errors == 0u, detail);
    hwt_fault_details(&f, true);
    return ok;
}

void test_flash_run(void)
{
    flash_reset();
    hwt_check(HAL_GPIO_ReadPin(FLASH_RSTOn_GPIO_Port, FLASH_RSTOn_Pin) == GPIO_PIN_SET, "RSTO# is high (chip out of reset)");
    hwt_check(HAL_GPIO_ReadPin(FLASH_INTn_GPIO_Port, FLASH_INTn_Pin) == GPIO_PIN_SET, "INT# is high (idle)");

    hwt_map_hyperflash();
    hb_cycle_counter_init();
    MX_OCTOSPI1_Init();
    if (!hwt_check(hwt_mx_ok(), "OCTOSPI1 controller initialises")) return;
    hwt_info("if the board resets here, the flash does not answer at all (no DS strobe)");
    if (!hwt_clock_ok()) {
        hwt_skip("only the ID is checked: the 25 MHz oscillator is not running");
        hwt_check(hb_flash_probe(NULL) == HB_OK, "S26HL512T answers with its ID");
        return;
    }
    hwt_info("testing the sector at 0x%08lX; the firmware slots are not touched",
             (unsigned long)(FLASH_MAP + FLASH_TEST_OFFSET));
    bool ok = true;
    for (unsigned step = 0; ok && step <= FIRMWARE_STEP; ++step) ok = flash_step(step);
    if (!ok) return;
    flash_aliases(flash_step_xor(FIRMWARE_STEP));
    hwt_info("faster than the firmware, to find the limit (a watchdog reset here is not a fault):");
    for (unsigned step = FIRMWARE_STEP + 1u; ok && step < STEP_COUNT; ++step) ok = flash_step(step);

    /* Leave it blank, at the firmware's clock. */
    hwt_doing("back to the firmware's clock, erasing the test sector");
    hb_flash_exit_mmap();
    bus_clock(OCTOSPI1, FIRMWARE_STEP);
    flash_reset();
    hwt_check(hb_flash_probe(NULL) == HB_OK && hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET) == HB_OK,
              "back at the firmware's clock, test sector erased");
}
