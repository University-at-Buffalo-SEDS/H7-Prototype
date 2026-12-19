/* ram: HyperRAM IC2 on OCTOSPI2. flash: HyperFlash IC1 on OCTOSPI1. Both use
 * the bootloader's controller set-up (CubeMX) and HyperBus driver (LaunchCore). */
#include "board.h"

#include "launchcore/drivers/hyperbus.h"
#include "memory_bus.h"
#include "octospi.h"

#include <stdio.h>
#include <string.h>

#define RAM_BASE 0x70000000u
#define RAM_BYTES (64u * 1024u * 1024u)
#define FLASH_MAP 0x90000000u

/* ------------------------------------------------------------------ bus clock */

/* Slowest first. 100 MHz is the most the STM32H735 allows on HyperBus (DS13312
 * table 82). The firmware starts at 52 MHz (CubeMX) and goes to 86.6 MHz if the
 * memory passes a trial (memory_bus.h). Both controllers share the kernel clock: HCLK (260 MHz) or PLL2R (200 MHz). */
#define PLL2N 80u /* h7_periph_clock_init(): PLL2R = 200 MHz */

static const struct {
    uint32_t khz;
    uint32_t source;
    uint32_t prescaler;
    uint32_t pll2n; /* PLL2R = 5 MHz x n / 2 */
} s_steps[] = {
    {13000u, RCC_OSPICLKSOURCE_D1HCLK, 20u, PLL2N}, {26000u, RCC_OSPICLKSOURCE_D1HCLK, 10u, PLL2N},
    {37142u, RCC_OSPICLKSOURCE_D1HCLK, 7u, PLL2N},  {52000u, RCC_OSPICLKSOURCE_D1HCLK, 5u, PLL2N},
    {65000u, RCC_OSPICLKSOURCE_D1HCLK, 4u, PLL2N},  {86666u, RCC_OSPICLKSOURCE_D1HCLK, 3u, PLL2N},
    {100000u, RCC_OSPICLKSOURCE_PLL2, 2u, PLL2N},
    /* Faster than the STM32H735 is rated for, to see how much room is left. */
    {110000u, RCC_OSPICLKSOURCE_PLL2, 2u, 88u},     {120000u, RCC_OSPICLKSOURCE_PLL2, 2u, 96u},
    {130000u, RCC_OSPICLKSOURCE_PLL2, 2u, 104u},    {140000u, RCC_OSPICLKSOURCE_PLL2, 2u, 112u},
    {150000u, RCC_OSPICLKSOURCE_PLL2, 2u, 120u},    {166250u, RCC_OSPICLKSOURCE_PLL2, 2u, 133u},
};
#define STEP_COUNT (sizeof(s_steps) / sizeof(s_steps[0]))
#define FIRMWARE_KHZ MEMORY_BUS_KHZ
#define FIRMWARE_STEP 3u
#define FAST_STEP 5u /* MEMORY_BUS_FAST_KHZ */
#define SWEEP_MAX_KHZ 166250u /* the top of the search above the rated 100 MHz */

/* Every step rises, and the last is the most this board's sweep goes to
 * (board.json "buses"); a wrong table fails the test before any access. */
static bool steps_ok(void)
{
    uint32_t khz[STEP_COUNT];
    for (unsigned i = 0; i < STEP_COUNT; ++i) khz[i] = s_steps[i].khz;
    if (spk_rates_rising(khz, STEP_COUNT, SWEEP_MAX_KHZ)) return true;
    return spk_check(false, "the clock steps must rise from the slowest to " SPK_MHZ_FMT, SPK_MHZ(SWEEP_MAX_KHZ));
}

/* Latency and drive stay as the firmware has them. Nothing may access the memory. */
static void bus_clock(OCTOSPI_TypeDef *o, unsigned step)
{
    if (((RCC->PLL2DIVR & RCC_PLL2DIVR_N2) >> RCC_PLL2DIVR_N2_Pos) + 1u != s_steps[step].pll2n) {
        /* Nothing may run from PLL2 while it changes. */
        memory_bus_clock(o, RCC_OSPICLKSOURCE_D1HCLK, 5u, FIRMWARE_KHZ);
        __HAL_RCC_PLL2_DISABLE();
        while (__HAL_RCC_GET_FLAG(RCC_FLAG_PLL2RDY) != 0u) {
        }
        MODIFY_REG(RCC->PLL2DIVR, RCC_PLL2DIVR_N2, (s_steps[step].pll2n - 1u) << RCC_PLL2DIVR_N2_Pos);
        __HAL_RCC_PLL2_ENABLE();
        while (__HAL_RCC_GET_FLAG(RCC_FLAG_PLL2RDY) == 0u) {
        }
    }
    memory_bus_clock(o, s_steps[step].source, s_steps[step].prescaler, s_steps[step].khz);
}

/* The read delays that work, as "0-3" or "none"; a wide range means room to spare. */
static void delay_window(uint32_t khz, uint32_t good)
{
    char text[60] = "none";
    int at = 0;
    for (unsigned u = 0; u < 16u && at >= 0 && (size_t)at < sizeof(text); ++u) {
        if ((good & 1u << u) == 0u) continue;
        unsigned last = u;
        while (last < 15u && (good & 2u << last) != 0u) ++last;
        at += snprintf(text + at, sizeof(text) - (size_t)at, last > u ? "%s%u-%u" : "%s%u", at > 0 ? ", " : "", u, last);
        u = last;
    }
    spk_info(SPK_MHZ_FMT ": read delays that work: %s", SPK_MHZ(khz), text);
}

static bool s_more_tries; /* a failure is not the limit yet */

/* One line per step. Up to the firmware's clock a failure fails the test;
 * above it, it only marks the limit. */
static bool step_result(unsigned step, bool ok, const char *detail)
{
    const uint32_t khz = s_steps[step].khz;
    if (ok || step <= FIRMWARE_STEP)
        spk_check(ok, SPK_MHZ_FMT "%s: %s", SPK_MHZ(khz),
                  step == FIRMWARE_STEP ? " (firmware, safe)" : step == FAST_STEP ? " (firmware, fast)" : "", detail);
    else
        spk_info("%s" SPK_MHZ_FMT " does not work: %s", s_more_tries ? "" : "LIMIT: ", SPK_MHZ(khz), detail);
    if (ok) spk_sweep_passed(khz);
    spk_sweep_step(0u, false);
    return ok;
}

/* The trial the bootloader runs at every start. */
static void firmware_clock(uint32_t khz, bool (*try_max)(void))
{
    if (khz != MEMORY_BUS_FAST_KHZ)
        spk_warn("the firmware will stay at " SPK_MHZ_FMT ": the fast clock did not pass its trial", SPK_MHZ(khz));
    else if (try_max())
        spk_check(true, "the firmware will use " SPK_MHZ_FMT " if both memories pass", SPK_MHZ(MEMORY_BUS_MAX_KHZ));
    else
        spk_warn("the firmware will use " SPK_MHZ_FMT ": " SPK_MHZ_FMT " did not pass its trial", SPK_MHZ(khz),
                 SPK_MHZ(MEMORY_BUS_MAX_KHZ));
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
    spk_mem_buses(RAM_BASE, RAM_BYTES, true);
}

static void ram_fill(bool invert, uint32_t from, uint32_t bytes)
{
    volatile uint32_t *const w = (volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    for (uint32_t i = from / 4u; i < (from + bytes) / 4u; ++i) {
        w[i] = spk_pattern(4u * i) ^ x;
        if ((i & 0xFFFFFu) == 0u) spk_alive();
    }
    SCB_CleanInvalidateDCache(); /* everything read next comes from the chip */
}

static void ram_verify(spk_fault_t *f, bool invert, uint32_t from, uint32_t bytes)
{
    const volatile uint32_t *const w = (const volatile uint32_t *)RAM_BASE;
    const uint32_t x = invert ? 0xFFFFFFFFu : 0u;
    f->checked += bytes / 4u;
    for (uint32_t i = from / 4u; i < (from + bytes) / 4u; ++i) {
        const uint32_t expected = spk_pattern(4u * i) ^ x, got = w[i];
        if (got != expected) spk_fault_note(f, RAM_BASE + 4u * i, expected, got);
        if ((i & 0xFFFFFu) == 0u) spk_alive();
    }
}

static unsigned long mb_per_s(uint32_t bytes, uint32_t ms)
{
    return (unsigned long)(bytes / 1000u / (ms + 1u));
}

/* What the firmware uses comes first. A step above the rated 100 MHz that fails
 * is tried again with the others. Latency 7 is for up to 166 MHz. */
static const struct {
    uint8_t unit, latency;
} s_ram_tunes[] = {{2u, 6u}, {1u, 6u}, {0u, 6u}, {1u, 7u}, {0u, 7u}, {2u, 7u}};
#define RAM_TUNES (sizeof(s_ram_tunes) / sizeof(s_ram_tunes[0]))
static unsigned s_ram_tune;

/* Chip reset, new clock, configuration register, quick memory test. */
static hb_status_t ram_start(unsigned step)
{
    h7_unmap_hyperram();
    bus_clock(OCTOSPI2, step);
    ram_reset();
    h7_map_hyperram(false);
    hb_ram_params_t params = HB_RAM_PARAMS_IS66WVH64M8;
    if (s_ram_tunes[s_ram_tune].latency == 7u) {
        params.cr0_value = 0x8F2Fu;
        params.tacc = 7u;
    }
    if (s_ram_tune != 0u) {
        memory_bus_ram_delay(s_ram_tunes[s_ram_tune].unit);
        hb_ram_enter_mmap();
        (void)*(volatile uint32_t *)RAM_BASE; /* the first read after a change can be wrong */
        __DSB();
    }
    return hb_ram_configure(&params);
}

/* The STM32 can tune its output drivers to temperature and supply. ST recommends
 * it for fast pins; the firmware leaves it off. */
static bool io_compensation(bool on)
{
    __HAL_RCC_SYSCFG_CLK_ENABLE();
    if (!on) {
        HAL_DisableCompensationCell();
        return true;
    }
    __HAL_RCC_CSI_ENABLE(); /* its clock */
    HAL_EnableCompensationCell();
    const uint32_t start = HAL_GetTick();
    while ((SYSCFG->CCCSR & SYSCFG_CCCSR_READY) == 0u)
        if (HAL_GetTick() - start > 10u) return false;
    return true;
}

/* After a failed step, while its data is still in the RAM: reads all of it again
 * with other read delays. Errors that go away were made by reading with a wrong
 * delay. Errors that stay the same were already made by the write. */
static void ram_diagnose(unsigned step)
{
    const bool invert = (step & 1u) != 0u;
    for (uint32_t unit = 0u; unit <= 4u; ++unit) {
        spk_fault_t f = {0};
        spk_doing("reading the same data with read delay %lu", (unsigned long)unit);
        SCB_CleanInvalidateDCache();
        memory_bus_ram_delay(unit);
        hb_ram_enter_mmap();
        ram_verify(&f, invert, 0u, RAM_BYTES);
        spk_info("read delay %lu%s: " SPK_WORDS_FMT ", first at 0x%08lX, bad bits 0x%08lX", (unsigned long)unit,
                 unit == 2u ? " (firmware)" : "", SPK_WORDS(&f), (unsigned long)f.first_addr, (unsigned long)f.bad_bits);
    }
}

static bool ram_step(unsigned step)
{
    char detail[120];
    const bool headroom = step > FIRMWARE_STEP, invert = (step & 1u) != 0u;
    const uint32_t khz = s_steps[step].khz;
    spk_doing(SPK_MHZ_FMT ": chip reset, configuration, quick memory test", SPK_MHZ(khz));
    spk_sweep_step(khz, headroom);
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
    spk_fault_t f = {0};
    h7_map_hyperram(true);
    spk_doing(SPK_MHZ_FMT ": writing %lu MiB", SPK_MHZ(khz), headroom ? 64ul : 8ul);
    const uint32_t t0 = HAL_GetTick();
    ram_fill(invert, 0u, part);
    if (!headroom) ram_fill(invert, RAM_BYTES - part, part);
    const uint32_t write_ms = HAL_GetTick() - t0;
    spk_doing(SPK_MHZ_FMT ": reading it back", SPK_MHZ(khz));
    const uint32_t t1 = HAL_GetTick();
    ram_verify(&f, invert, 0u, part);
    if (!headroom) ram_verify(&f, invert, RAM_BYTES - part, part);
    const uint32_t t2 = HAL_GetTick(), bytes = headroom ? part : 2u * part;
    (void)snprintf(detail, sizeof(detail), "%lu MiB, " SPK_WORDS_FMT ", write %lu MB/s, read %lu MB/s",
                   (unsigned long)(bytes >> 20), SPK_WORDS(&f), mb_per_s(bytes, write_ms),
                   mb_per_s(bytes, t2 - t1));
    const bool ok = step_result(step, f.errors == 0u, detail);
    spk_fault_details(&f, true);
    if (!ok && headroom) ram_diagnose(step);
    if (headroom) delay_window(khz, memory_bus_ram_window());
    return ok;
}

/* All 64 MiB with a pattern and its inverse, at the firmware's clock. */
static bool ram_full(void)
{
    bool ok = true;
    for (unsigned pass = 0; pass < 2u; ++pass) {
        spk_fault_t f = {0};
        spk_doing("all 64 MiB: writing %s", pass == 0u ? "the address pattern" : "its inverse");
        const uint32_t t0 = HAL_GetTick();
        ram_fill(pass == 1u, 0u, RAM_BYTES);
        const uint32_t t1 = HAL_GetTick();
        if (pass == 1u) {
            spk_doing("all 64 MiB: holding the data for 3 s (refresh)");
            HAL_Delay(3000u);
        }
        spk_doing("all 64 MiB: reading it back");
        const uint32_t t2 = HAL_GetTick();
        ram_verify(&f, pass == 1u, 0u, RAM_BYTES);
        const uint32_t t3 = HAL_GetTick();
        ok = spk_check_faults(&f, true, pass == 0u ? "all 64 MiB, address pattern" : "all 64 MiB, inverted, after 3 s") && ok;
        spk_info("write %lu MB/s, read %lu MB/s", mb_per_s(RAM_BYTES, t1 - t0), mb_per_s(RAM_BYTES, t3 - t2));
    }
    return ok;
}

void test_ram_run(void)
{
    if (!steps_ok()) return;
    ram_reset();
    h7_unmap_hyperram();
    hb_cycle_counter_init();
    MX_OCTOSPI2_Init();
    if (!spk_check(h7_mx_ok(), "OCTOSPI2 controller initialises")) return;
    memory_bus_read_delay(OCTOSPI2, FIRMWARE_KHZ);
    spk_info("if the board resets here, the RAM does not answer at all (no RWDS strobe)");
    if (!h7_clock_ok()) {
        /* The steps assume 520 MHz. Still test it, at whatever HCLK / 5 is. */
        spk_skip("clock sweep not run: the 25 MHz oscillator is not running");
        h7_map_hyperram(false);
        spk_check(hb_ram_configure(NULL) == HB_OK, "configuration register and quick memory test");
        ram_buses();
        h7_unmap_hyperram();
        return;
    }
    bool ok = true;
    for (unsigned step = 0; ok && step <= FIRMWARE_STEP; ++step) ok = ram_step(step);
    if (ok) {
        h7_map_hyperram(false);
        ram_buses();
        h7_map_hyperram(true);
        ok = ram_full();
        spk_info("faster, to find the limit (a watchdog reset here is not a fault):");
        bool compensated = false;
        for (unsigned step = FIRMWARE_STEP + 1u; ok && step < STEP_COUNT; ++step) {
            const bool tunable = s_steps[step].khz > MEMORY_BUS_MAX_KHZ;
            for (;;) {
                s_more_tries = tunable && !(compensated && s_ram_tune + 1u == RAM_TUNES);
                ok = ram_step(step);
                if (ok || !s_more_tries) break;
                if (++s_ram_tune == RAM_TUNES) {
                    s_ram_tune = 0u;
                    compensated = true;
                    spk_info("I/O compensation on: %s", io_compensation(true) ? "ready" : "NOT READY");
                }
                spk_info("next: read delay %u, latency %u", s_ram_tunes[s_ram_tune].unit, s_ram_tunes[s_ram_tune].latency);
            }
        }
        s_more_tries = false;
        s_ram_tune = 0u;
        (void)io_compensation(false);
        if (ram_start(FIRMWARE_STEP) == HB_OK)
            firmware_clock(memory_bus_ram_speed_up(), memory_bus_ram_try_max);
    }
    h7_unmap_hyperram();
    bus_clock(OCTOSPI2, FIRMWARE_STEP);
    h7_periph_clock_init(); /* the trial at 100 MHz stopped PLL2; ADC and SD need it */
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
static spk_fault_t flash_compare(bool blank, uint32_t x)
{
    spk_fault_t f = {.checked = FLASH_SECTOR / 4u};
    hb_flash_enter_mmap();
    for (uint32_t off = FLASH_TEST_OFFSET; off < FLASH_TEST_OFFSET + FLASH_SECTOR; off += 4u) {
        const uint32_t expected = blank ? 0xFFFFFFFFu : spk_pattern(off) ^ x, got = flash_word(off);
        if (got != expected) spk_fault_note(&f, FLASH_MAP + off, expected, got);
    }
    hb_flash_exit_mmap();
    return f;
}

static hb_status_t flash_program(uint32_t x)
{
    static uint32_t page[FLASH_PAGE / 4u];
    for (uint32_t off = FLASH_TEST_OFFSET; off < FLASH_TEST_OFFSET + FLASH_SECTOR; off += FLASH_PAGE) {
        for (uint32_t i = 0; i < FLASH_PAGE / 4u; ++i) page[i] = spk_pattern(off + 4u * i) ^ x;
        const hb_status_t st = hb_flash_program_page(off, (const uint8_t *)page, FLASH_PAGE);
        if (st != HB_OK) return st;
        spk_alive();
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
            same = same && flash_word((FLASH_TEST_OFFSET ^ bit) + off) == (spk_pattern(FLASH_TEST_OFFSET + off) ^ x);
        if (same) aliased |= bit;
    }
    hb_flash_exit_mmap();
    spk_check(aliased == 0u, "high address bits are distinct (aliased: 0x%08lX)", (unsigned long)aliased);
}

static uint32_t flash_step_xor(unsigned step)
{
    return (step & 1u) != 0u ? 0xFFFFFFFFu : 0u; /* every bit is programmed both ways */
}

static bool flash_step(unsigned step)
{
    char detail[120];
    const uint32_t x = flash_step_xor(step), khz = s_steps[step].khz;
    spk_doing(SPK_MHZ_FMT ": chip reset, ID%s", SPK_MHZ(khz), step > 0u ? ", reading what the slower step wrote" : "");
    spk_sweep_step(khz, step > FIRMWARE_STEP);
    hb_flash_exit_mmap();
    bus_clock(OCTOSPI1, step);
    (void)memory_flash_start();
    if (hb_flash_probe(NULL) != HB_OK) return step_result(step, false, "the chip does not answer with its ID");
    if (step == 0u)
        spk_info("ID 0x%04X 0x%04X 0x%04X, %s latency, status 0x%04X", g_hb_flash.id[0], g_hb_flash.id[1],
                 g_hb_flash.id[2], g_hb_flash.variable_latency ? "variable" : "fixed", hb_flash_read_status());
    /* Read what the slower step wrote before erasing anything, so that no erase
     * or program command goes out on a clock that garbles addresses. */
    spk_fault_t f = {0};
    if (step > 0u) f = flash_compare(false, flash_step_xor(step - 1u));
    if (f.errors != 0u) {
        (void)snprintf(detail, sizeof(detail), "reading the previous data: " SPK_WORDS_FMT, SPK_WORDS(&f));
        const bool ok = step_result(step, false, detail);
        spk_fault_details(&f, true);
        return ok;
    }
    spk_doing(SPK_MHZ_FMT ": erasing 256 KiB", SPK_MHZ(khz));
    const uint32_t t0 = HAL_GetTick();
    hb_status_t st = hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET);
    const uint32_t t1 = HAL_GetTick();
    spk_alive();
    if (st != HB_OK) {
        (void)snprintf(detail, sizeof(detail), "erase failed (status %d, %lu ms)", (int)st, (unsigned long)(t1 - t0));
        return step_result(step, false, detail);
    }
    f = flash_compare(true, 0u);
    const bool blank = f.errors == 0u;
    if (blank) spk_doing(SPK_MHZ_FMT ": blank; programming 256 KiB", SPK_MHZ(khz));
    const uint32_t t2 = HAL_GetTick();
    if (blank) st = flash_program(x);
    const uint32_t t3 = HAL_GetTick();
    if (blank && st == HB_OK) {
        spk_doing(SPK_MHZ_FMT ": reading it back", SPK_MHZ(khz));
        f = flash_compare(false, x);
    }
    (void)snprintf(detail, sizeof(detail), "erase %lu ms%s, program %lu ms (status %d), " SPK_WORDS_FMT,
                   (unsigned long)(t1 - t0), blank ? "" : " but NOT BLANK", (unsigned long)(t3 - t2), (int)st,
                   SPK_WORDS(&f));
    const bool ok = step_result(step, blank && st == HB_OK && f.errors == 0u, detail);
    spk_fault_details(&f, true);
    if (ok && step > FIRMWARE_STEP) {
        hb_flash_enter_mmap();
        delay_window(khz, memory_bus_flash_window(FLASH_TEST_OFFSET, FLASH_TEST_OFFSET + FLASH_SECTOR / 2u));
        hb_flash_exit_mmap();
    }
    return ok;
}

/* An open-drain output of the flash with a 10 k pull-up on the board. With that
 * it stays high against the MCU's ~40 k pull-down. */
static void flash_open_drain(GPIO_TypeDef *port, uint32_t pin, const char *name, const char *no_pull_up, bool needed)
{
    GPIO_InitTypeDef g = {.Pin = pin, .Mode = GPIO_MODE_INPUT, .Pull = GPIO_PULLUP, .Speed = GPIO_SPEED_FREQ_LOW};
    HAL_GPIO_Init(port, &g);
    spk_delay_us(100u);
    const bool up = HAL_GPIO_ReadPin(port, pin) == GPIO_PIN_SET;
    g.Pull = GPIO_PULLDOWN;
    HAL_GPIO_Init(port, &g);
    spk_delay_us(100u);
    const bool held = HAL_GPIO_ReadPin(port, pin) == GPIO_PIN_SET;
    g.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(port, &g);
    const char *const level = !up ? "LOW (held by the chip, or a short to GND)" : held ? "high (idle)"
                                                                               : "pull-up not felt at the pin";
    if (needed || (up && held)) spk_check(up && held, "%s: %s", name, level);
    else spk_warn("%s: %s; the flash works without it", name, level);
    if (up && !held) spk_info("%s", no_pull_up);
}

static bool flash_try_max(void)
{
    return memory_bus_flash_try_max(FLASH_TEST_OFFSET, FLASH_TEST_OFFSET + FLASH_SECTOR / 2u);
}

void test_flash_run(void)
{
    if (!steps_ok()) return;
    h7_map_hyperflash();
    hb_cycle_counter_init();
    MX_OCTOSPI1_Init();
    if (!spk_check(h7_mx_ok(), "OCTOSPI1 controller initialises")) return;
    memory_bus_read_delay(OCTOSPI1, FIRMWARE_KHZ);
    const memory_flash_state_t state = memory_flash_start();
    flash_open_drain(FLASH_RSTOn_GPIO_Port, FLASH_RSTOn_Pin, "RSTO#",
                     "bad joint at R32 or under U1, or a wrong part", true);
    flash_open_drain(FLASH_INTn_GPIO_Port, FLASH_INTn_Pin, "INT#",
                     "expected on rev A: FLASH_INT# is not routed to the STM32 (PD15)", false);
    if (state == MEMORY_FLASH_NO_SPI) spk_info("no answer in SPI mode: a part that starts in HyperBus mode, or a dead chip");
    if (state == MEMORY_FLASH_SWITCHED || state == MEMORY_FLASH_SWITCH_FAILED)
        spk_check(state == MEMORY_FLASH_SWITCHED, "chip answers in SPI mode and switches to HyperBus");
    const bool strobe = memory_flash_usable(state) || state == MEMORY_FLASH_SWITCH_FAILED;
    if (!spk_check(strobe, "data strobe DS (PC5) %s", strobe ? "is free" : state == MEMORY_FLASH_DS_LOW
                   ? "is STUCK LOW" : "is STUCK HIGH")) {
        spk_info("short to %s: look under U1 (ball M7) and under IC1 (ball C3)", state == MEMORY_FLASH_DS_LOW ? "GND" : "3V3D");
        spk_info("nothing else is tested: every read waits for DS and would hang");
        return;
    }
    if (state == MEMORY_FLASH_SWITCH_FAILED) return;
    spk_info("if the board resets here, the flash does not answer at all (no DS strobe)");
    if (!h7_clock_ok()) {
        spk_skip("only the ID is checked: the 25 MHz oscillator is not running");
        spk_check(hb_flash_probe(NULL) == HB_OK, "S26HL512T answers with its ID");
        return;
    }
    spk_info("testing the sector at 0x%08lX; the firmware slots are not touched",
             (unsigned long)(FLASH_MAP + FLASH_TEST_OFFSET));
    bool ok = true;
    for (unsigned step = 0; ok && step <= FIRMWARE_STEP; ++step) ok = flash_step(step);
    if (!ok) return;
    flash_aliases(flash_step_xor(FIRMWARE_STEP));
    spk_info("faster, to find the limit (a watchdog reset here is not a fault):");
    for (unsigned step = FIRMWARE_STEP + 1u; ok && step < STEP_COUNT; ++step) ok = flash_step(step);

    /* On the sector that still holds the pattern of the last step. */
    bus_clock(OCTOSPI1, FIRMWARE_STEP);
    (void)memory_flash_start();
    if (hb_flash_probe(NULL) == HB_OK) {
        hb_flash_enter_mmap();
        firmware_clock(memory_bus_flash_speed_up(FLASH_TEST_OFFSET, FLASH_TEST_OFFSET + FLASH_SECTOR / 2u), flash_try_max);
        hb_flash_exit_mmap();
    }

    /* Leave it blank, at the firmware's clock. */
    spk_doing("back to the firmware's clock, erasing the test sector");
    hb_flash_exit_mmap();
    bus_clock(OCTOSPI1, FIRMWARE_STEP);
    (void)memory_flash_start();
    spk_check(hb_flash_probe(NULL) == HB_OK && hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET) == HB_OK,
              "back at the firmware's clock, test sector erased");
    h7_periph_clock_init(); /* as in test_ram_run() */
}

/* ------------------------------------------------------------------ memory benchmark */

/* For the "memory" benchmark, after the ram/flash tests passed: both memories at
 * the firmware's start clock, mapped as the application maps them. */
bool h7_ram_bench_prepare(void)
{
    s_ram_tune = 0u;
    if (ram_start(FIRMWARE_STEP) != HB_OK) return false;
    h7_map_hyperram_exec();
    spk_info("HyperRAM at " SPK_MHZ_FMT " (the firmware's start clock), cached", SPK_MHZ(FIRMWARE_KHZ));
    return true;
}

void h7_ram_bench_finish(void)
{
    h7_unmap_hyperram();
    bus_clock(OCTOSPI2, FIRMWARE_STEP);
    h7_periph_clock_init();
}

static bool s_flash_placed;

bool h7_flash_bench_prepare(void)
{
    s_flash_placed = false;
    h7_map_hyperflash();
    hb_flash_exit_mmap();
    bus_clock(OCTOSPI1, FIRMWARE_STEP);
    (void)memory_flash_start();
    if (hb_flash_probe(NULL) != HB_OK) return false;
    hb_flash_enter_mmap();
    h7_map_hyperflash_xip();
    spk_info("HyperFlash at " SPK_MHZ_FMT " (the firmware's start clock), XIP mapping as the application uses",
             SPK_MHZ(FIRMWARE_KHZ));
    return true;
}

/* The exec kernel goes into the test sector (past both firmware slots), which
 * the flash test left blank; finish erases it again. */
uintptr_t h7_flash_bench_place(const void *code, uint32_t len)
{
    static uint32_t page[FLASH_PAGE / 4u];
    h7_map_hyperflash();
    hb_flash_exit_mmap();
    if (len > FLASH_SECTOR || hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET) != HB_OK) return 0u;
    s_flash_placed = true;
    spk_alive();
    for (uint32_t off = 0; off < len; off += FLASH_PAGE) {
        memset(page, 0xFF, sizeof(page));
        memcpy(page, (const uint8_t *)code + off, len - off < FLASH_PAGE ? len - off : FLASH_PAGE);
        if (hb_flash_program_page(FLASH_TEST_OFFSET + off, (const uint8_t *)page, FLASH_PAGE) != HB_OK) return 0u;
    }
    hb_flash_enter_mmap();
    h7_map_hyperflash_xip();
    SCB_InvalidateICache();
    return FLASH_MAP + FLASH_TEST_OFFSET;
}

void h7_flash_bench_finish(void)
{
    h7_map_hyperflash();
    hb_flash_exit_mmap();
    if (s_flash_placed) {
        spk_doing("erasing the test sector again");
        spk_check(hb_flash_erase_sector_blocking(FLASH_TEST_OFFSET) == HB_OK, "test sector erased after the exec run");
    }
    s_flash_placed = false;
}
