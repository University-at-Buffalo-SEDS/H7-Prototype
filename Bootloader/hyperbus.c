#include "hyperbus.h"

#include "board_config.h"
#include "stm32h7xx.h"

/*
 * Everything reachable from an HB_FASTCODE function must itself be
 * HB_FASTCODE or a static inline register access: the application runs these
 * routines from ITCM with OCTOSPI1 out of memory-mapped mode, so a call into
 * code stored in HyperFlash would fault.  No libc, no HAL in those paths.
 */

hb_flash_info_t g_hb_flash;
hb_ram_info_t g_hb_ram;

#define FLASH_OSPI OCTOSPI1
#define RAM_OSPI OCTOSPI2

#define WORD(x) ((uint32_t)(x) * 2u) /* HyperBus word address -> OCTOSPI byte address */
#define FLASH_ID_WORD 0x800u

#define CCR_HYPERBUS (OCTOSPI_CCR_DQSE | OCTOSPI_CCR_DDTR | OCTOSPI_CCR_DMODE_2 | \
                      OCTOSPI_CCR_ADSIZE_1 | OCTOSPI_CCR_ADSIZE_0 | OCTOSPI_CCR_ADDTR | \
                      OCTOSPI_CCR_ADMODE_2)
#define WCCR_HYPERBUS (OCTOSPI_WCCR_DQSE | OCTOSPI_WCCR_DDTR | OCTOSPI_WCCR_DMODE_2 | \
                       OCTOSPI_WCCR_ADSIZE_1 | OCTOSPI_WCCR_ADSIZE_0 | OCTOSPI_WCCR_ADDTR | \
                       OCTOSPI_WCCR_ADMODE_2)
#define FMODE_WRITE 0u
#define FMODE_READ (1u << OCTOSPI_CR_FMODE_Pos)
#define FMODE_MMAP (3u << OCTOSPI_CR_FMODE_Pos)

/* HyperFlash latency (MEMLAT default 1011b = 16 clocks), tRWR 3 clocks. */
#define FLASH_TACC 16u
#define FLASH_TRWR 3u
/* HyperRAM: CR0 latency code 0001b = 6 clocks, fixed (2x) latency, tRWR >= 35 ns. */
#define RAM_TACC 6u
#define RAM_TRWR 3u
#define RAM_CR0_VALUE 0x8F1Fu /* normal op, default drive, 6 clk, fixed, legacy wrap, 32 B */
#define RAM_CR0_WORD 0x800u   /* register space */

/* Read SystemCoreClock (a RAM variable) rather than calling anything. */
#define CYCLES_PER_US (SystemCoreClock / 1000000u)

HB_FASTCODE static uint32_t cycles(void) { return DWT->CYCCNT; }

void hb_cycle_counter_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55u; /* unlock on parts that require it; ignored otherwise */
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

/* ---------------------------------------------------------------- low level */

HB_FASTCODE static void ospi_wait_idle(OCTOSPI_TypeDef *o)
{
    while ((o->SR & OCTOSPI_SR_BUSY) != 0u) {
    }
}

HB_FASTCODE static void ospi_abort(OCTOSPI_TypeDef *o)
{
    if ((o->SR & OCTOSPI_SR_BUSY) != 0u || (o->CR & OCTOSPI_CR_FMODE) == FMODE_MMAP) {
        o->CR |= OCTOSPI_CR_ABORT;
        while ((o->CR & OCTOSPI_CR_ABORT) != 0u) {
        }
    }
    ospi_wait_idle(o);
    o->FCR = OCTOSPI_FCR_CTEF | OCTOSPI_FCR_CTCF | OCTOSPI_FCR_CSMF | OCTOSPI_FCR_CTOF;
}

HB_FASTCODE static void ospi_select_space(OCTOSPI_TypeDef *o, bool register_space)
{
    uint32_t dcr1 = o->DCR1 & ~OCTOSPI_DCR1_MTYP_0;
    if (register_space) dcr1 |= OCTOSPI_DCR1_MTYP_0;
    o->DCR1 = dcr1;
}

/* One indirect write transaction of `len` bytes at byte address `addr`. */
HB_FASTCODE static void ospi_write(OCTOSPI_TypeDef *o, bool register_space, uint32_t addr,
                                   const uint8_t *data, uint32_t len)
{
    ospi_wait_idle(o);
    o->CR = (o->CR & ~OCTOSPI_CR_FMODE) | FMODE_WRITE;
    ospi_select_space(o, register_space);
    o->CCR = CCR_HYPERBUS;
    o->WCCR = WCCR_HYPERBUS;
    o->DLR = len - 1u;
    o->AR = addr;
    volatile uint8_t *dr = (volatile uint8_t *)&o->DR;
    for (uint32_t i = 0; i < len; ++i) {
        while (((o->SR & OCTOSPI_SR_FLEVEL) >> OCTOSPI_SR_FLEVEL_Pos) >= 32u) {
        }
        *dr = data[i];
    }
    while ((o->SR & OCTOSPI_SR_TCF) == 0u) {
    }
    o->FCR = OCTOSPI_FCR_CTCF;
}

HB_FASTCODE static void ospi_read(OCTOSPI_TypeDef *o, bool register_space, uint32_t addr,
                                  uint8_t *data, uint32_t len)
{
    ospi_wait_idle(o);
    o->CR = (o->CR & ~OCTOSPI_CR_FMODE) | FMODE_WRITE;
    ospi_select_space(o, register_space);
    o->CCR = CCR_HYPERBUS;
    o->WCCR = WCCR_HYPERBUS;
    o->DLR = len - 1u;
    o->CR = (o->CR & ~OCTOSPI_CR_FMODE) | FMODE_READ;
    o->AR = addr; /* starts the read */
    volatile uint8_t *dr = (volatile uint8_t *)&o->DR;
    for (uint32_t i = 0; i < len; ++i) {
        while (((o->SR & OCTOSPI_SR_FLEVEL) >> OCTOSPI_SR_FLEVEL_Pos) == 0u &&
               (o->SR & OCTOSPI_SR_TCF) == 0u) {
        }
        data[i] = *dr;
    }
    while ((o->SR & OCTOSPI_SR_TCF) == 0u) {
    }
    o->FCR = OCTOSPI_FCR_CTCF;
}

/* ---------------------------------------------------------------- HyperFlash */

HB_FASTCODE static void flash_cmd_word(uint32_t word_addr, uint16_t value)
{
    uint8_t bytes[2];
    if (g_hb_flash.cmd_lo_index == 0u) {
        bytes[0] = (uint8_t)value;
        bytes[1] = (uint8_t)(value >> 8);
    } else {
        bytes[0] = (uint8_t)(value >> 8);
        bytes[1] = (uint8_t)value;
    }
    ospi_write(FLASH_OSPI, false, WORD(word_addr), bytes, 2u);
}

HB_FASTCODE static void flash_unlock(void)
{
    flash_cmd_word(0x555u, 0x00AAu);
    flash_cmd_word(0x2AAu, 0x0055u);
}

HB_FASTCODE static uint16_t flash_read_word(uint32_t word_addr)
{
    uint8_t b[2];
    ospi_read(FLASH_OSPI, false, WORD(word_addr), b, 2u);
    return g_hb_flash.read_lo_index == 0u ? (uint16_t)(b[0] | (b[1] << 8))
                                          : (uint16_t)(b[1] | (b[0] << 8));
}

HB_FASTCODE bool hb_flash_is_mmap(void)
{
    return (FLASH_OSPI->CR & OCTOSPI_CR_FMODE) == FMODE_MMAP;
}

HB_FASTCODE void hb_flash_exit_mmap(void)
{
    ospi_abort(FLASH_OSPI);
}

HB_FASTCODE void hb_flash_enter_mmap(void)
{
    OCTOSPI_TypeDef *o = FLASH_OSPI;
    ospi_abort(o);
    ospi_select_space(o, false);
    o->CCR = CCR_HYPERBUS;
    o->WCCR = WCCR_HYPERBUS;
    o->CR = (o->CR & ~(OCTOSPI_CR_FMODE | OCTOSPI_CR_TCEN)) | FMODE_MMAP;
    __DSB();
    __ISB();
}

HB_FASTCODE uint16_t hb_flash_read_status(void)
{
    flash_cmd_word(0x555u, 0x0070u);
    return flash_read_word(0u);
}

HB_FASTCODE void hb_flash_clear_status(void)
{
    flash_cmd_word(0x555u, 0x0071u);
}

HB_FASTCODE void hb_flash_reset_asm(void)
{
    /* Exit any address-space overlay / reset a write-buffer abort. */
    flash_unlock();
    flash_cmd_word(0u, 0x00F0u);
    flash_cmd_word(0u, 0x00F0u);
}

HB_FASTCODE hb_status_t hb_flash_wait_ready(uint32_t timeout_cycles, uint16_t *status_out)
{
    const uint32_t start = cycles();
    uint16_t sr;
    for (;;) {
        sr = hb_flash_read_status();
        if ((sr & HB_SR_DRB) != 0u) break;
        if (timeout_cycles != 0u && cycles() - start > timeout_cycles) {
            if (status_out) *status_out = sr;
            return HB_ERR_TIMEOUT;
        }
    }
    if (status_out) *status_out = sr;
    if ((sr & HB_SR_SLSB) != 0u) return HB_ERR_LOCKED;
    if ((sr & HB_SR_ESB) != 0u) return HB_ERR_ERASE;
    if ((sr & (HB_SR_PSB | HB_SR_WBASB)) != 0u) return HB_ERR_PROGRAM;
    return HB_OK;
}

HB_FASTCODE void hb_flash_erase_start(uint32_t byte_offset)
{
    flash_unlock();
    flash_cmd_word(0x555u, 0x0080u);
    flash_unlock();
    flash_cmd_word(byte_offset / 2u, 0x0030u);
}

HB_FASTCODE void hb_flash_erase_suspend(void)
{
    flash_cmd_word(0u, 0x00B0u);
}

HB_FASTCODE void hb_flash_erase_resume(void)
{
    flash_cmd_word(0u, 0x0030u);
}

HB_FASTCODE hb_status_t hb_flash_program_page(uint32_t byte_offset, const uint8_t *data,
                                              uint32_t len)
{
    if (len == 0u || (len & 1u) != 0u || (byte_offset & 1u) != 0u ||
        (byte_offset / BOARD_HYPERFLASH_PAGE_BYTES) !=
            ((byte_offset + len - 1u) / BOARD_HYPERFLASH_PAGE_BYTES))
        return HB_ERR_ARG;
    const uint32_t words = len / 2u;
    const uint32_t sector_word = byte_offset / 2u;
    flash_unlock();
    flash_cmd_word(sector_word, 0x0025u);
    flash_cmd_word(sector_word, (uint16_t)(words - 1u));
    for (uint32_t w = 0; w < words; ++w) {
        /* Array data keeps memory byte order (matches memory-mapped reads). */
        ospi_write(FLASH_OSPI, false, byte_offset + 2u * w, &data[2u * w], 2u);
    }
    flash_cmd_word(sector_word, 0x0029u);
    uint16_t sr = 0;
    /* 512 B buffer program is ~0.6 ms typical; allow 10 ms. */
    hb_status_t st = hb_flash_wait_ready(10000u * CYCLES_PER_US, &sr);
    if (st != HB_OK) {
        if ((sr & HB_SR_WBASB) != 0u) hb_flash_reset_asm();
        hb_flash_clear_status();
    }
    return st;
}

HB_FASTCODE void hb_flash_read_indirect(uint32_t byte_offset, uint8_t *data, uint32_t len)
{
    while (len != 0u) {
        uint32_t take = len > 256u ? 256u : len;
        ospi_read(FLASH_OSPI, false, byte_offset, data, take);
        byte_offset += take;
        data += take;
        len -= take;
    }
}

hb_status_t hb_flash_erase_sector_blocking(uint32_t byte_offset)
{
    hb_flash_exit_mmap();
    hb_flash_erase_start(byte_offset);
    uint16_t sr = 0;
    /* 256 KB sector erase is ~0.8 s typical; allow 6 s. */
    hb_status_t st = hb_flash_wait_ready(6000000u * CYCLES_PER_US, &sr);
    if (st != HB_OK) hb_flash_clear_status();
    return st;
}

static bool flash_try_id(uint8_t cmd_lo, bool variable)
{
    g_hb_flash.cmd_lo_index = cmd_lo;
    g_hb_flash.variable_latency = variable;
    g_hb_flash.hlcr = (FLASH_TRWR << OCTOSPI_HLCR_TRWR_Pos) | (FLASH_TACC << OCTOSPI_HLCR_TACC_Pos) |
                      OCTOSPI_HLCR_WZL | (variable ? 0u : OCTOSPI_HLCR_LM);
    ospi_abort(FLASH_OSPI);
    FLASH_OSPI->HLCR = g_hb_flash.hlcr;

    hb_flash_reset_asm();
    flash_unlock();
    flash_cmd_word(0x555u, 0x0090u);
    uint8_t raw[6];
    ospi_read(FLASH_OSPI, false, WORD(FLASH_ID_WORD), raw, sizeof(raw));
    hb_flash_reset_asm();

    for (uint8_t lo = 0; lo < 2u; ++lo) {
        uint16_t w[3];
        for (unsigned i = 0; i < 3u; ++i)
            w[i] = lo == 0u ? (uint16_t)(raw[2 * i] | (raw[2 * i + 1] << 8))
                            : (uint16_t)(raw[2 * i + 1] | (raw[2 * i] << 8));
        if (w[0] == 0x0034u && w[1] == 0x006Au && w[2] == 0x001Au) {
            g_hb_flash.read_lo_index = lo;
            g_hb_flash.id[0] = w[0];
            g_hb_flash.id[1] = w[1];
            g_hb_flash.id[2] = w[2];
            return true;
        }
    }
    return false;
}

hb_status_t hb_flash_probe(void)
{
    static const struct { uint8_t lo; bool variable; } tries[] = {
        {1u, true}, {0u, true}, {1u, false}, {0u, false},
    };
    g_hb_flash.probed = false;
    for (unsigned i = 0; i < sizeof(tries) / sizeof(tries[0]); ++i) {
        if (flash_try_id(tries[i].lo, tries[i].variable)) {
            g_hb_flash.probed = true;
            hb_flash_clear_status();
            return HB_OK;
        }
    }
    return HB_ERR_PROBE;
}

/* ---------------------------------------------------------------- HyperRAM */

void hb_ram_enter_mmap(void)
{
    OCTOSPI_TypeDef *o = RAM_OSPI;
    ospi_abort(o);
    ospi_select_space(o, false);
    o->CCR = CCR_HYPERBUS;
    o->WCCR = WCCR_HYPERBUS;
    o->CR = (o->CR & ~(OCTOSPI_CR_FMODE | OCTOSPI_CR_TCEN)) | FMODE_MMAP;
    __DSB();
    __ISB();
}

static bool ram_memtest(void)
{
    static const uint32_t probes[] = {
        0x00000000u, 0x00000400u, 0x00100000u, 0x01000000u,
        0x02000000u, 0x03FFF000u, 0x00012340u, 0x02ABCDE0u,
    };
    volatile uint32_t *const base = (volatile uint32_t *)BOARD_HYPERRAM_BASE;
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        volatile uint32_t *p = base + probes[i] / 4u;
        p[0] = 0xA5A55A5Au ^ probes[i];
        p[1] = ~(0xA5A55A5Au ^ probes[i]);
        p[2] = probes[i];
        p[3] = 0x01234567u;
    }
    __DSB();
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        volatile uint32_t *p = base + probes[i] / 4u;
        if (p[0] != (0xA5A55A5Au ^ probes[i]) || p[1] != ~(0xA5A55A5Au ^ probes[i]) ||
            p[2] != probes[i] || p[3] != 0x01234567u)
            return false;
    }
    /* Byte/halfword lanes. */
    volatile uint8_t *b = (volatile uint8_t *)(BOARD_HYPERRAM_BASE + 0x200u);
    for (unsigned i = 0; i < 64u; ++i) b[i] = (uint8_t)(i * 37u + 11u);
    for (unsigned i = 0; i < 64u; ++i)
        if (b[i] != (uint8_t)(i * 37u + 11u)) return false;
    return true;
}

hb_status_t hb_ram_configure(void)
{
    OCTOSPI_TypeDef *o = RAM_OSPI;
    const uint32_t hlcr = (RAM_TRWR << OCTOSPI_HLCR_TRWR_Pos) | (RAM_TACC << OCTOSPI_HLCR_TACC_Pos) |
                          OCTOSPI_HLCR_LM;
    g_hb_ram.ok = false;
    for (uint8_t lo = 0; lo < 2u; ++lo) {
        ospi_abort(o);
        /* Register writes are zero-latency on HyperRAM. */
        o->HLCR = hlcr | OCTOSPI_HLCR_WZL;
        uint8_t bytes[2];
        if (lo == 0u) {
            bytes[0] = (uint8_t)RAM_CR0_VALUE;
            bytes[1] = (uint8_t)(RAM_CR0_VALUE >> 8);
        } else {
            bytes[0] = (uint8_t)(RAM_CR0_VALUE >> 8);
            bytes[1] = (uint8_t)RAM_CR0_VALUE;
        }
        ospi_write(o, true, WORD(RAM_CR0_WORD), bytes, 2u);
        ospi_abort(o);
        o->HLCR = hlcr;
        hb_ram_enter_mmap();
        if (ram_memtest()) {
            g_hb_ram.ok = true;
            g_hb_ram.cmd_lo_index = lo;
            g_hb_ram.cr0 = RAM_CR0_VALUE;
            g_hb_ram.hlcr = hlcr;
            return HB_OK;
        }
    }
    return HB_ERR_VERIFY;
}
