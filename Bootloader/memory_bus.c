#include "memory_bus.h"

#include "main.h"
#include "octospi.h"

/* Delay block: tap 12 (the end of the line) is the only one that always passes
 * the strobe on; with the others reads hang. UNIT sets the length. Measured on
 * the first board with the HyperRAM: UNIT 1 to 16 reads without an error at 52
 * and 65 MHz, 0 to 3 at 86.6 and 100 MHz (docs/hardware-tests.md). */
#define READ_DELAY_TAP 12u
#define READ_DELAY_UNIT 6u
#define READ_DELAY_UNIT_FAST 2u
#define READ_DELAY_FAST_KHZ 65000u /* above this */

static void set_read_delay(OCTOSPI_TypeDef *o, uint32_t unit)
{
    DLYB_TypeDef *const d = o == OCTOSPI1 ? DLYB_OCTOSPI1 : DLYB_OCTOSPI2;
    const uint32_t cfgr = READ_DELAY_TAP | (unit << DLYB_CFGR_UNIT_Pos);
    /* Already set: leave it, a change can disturb the read after it. */
    if (d->CR == DLYB_CR_DEN && (d->CFGR & (DLYB_CFGR_SEL | DLYB_CFGR_UNIT)) == cfgr) return;
    d->CR = 0u;
    d->CR = DLYB_CR_DEN | DLYB_CR_SEN; /* SEN: CFGR can be written, output off */
    d->CFGR = cfgr;
    d->CR = DLYB_CR_DEN;
    (void)d->CR;
}

void memory_bus_read_delay(OCTOSPI_TypeDef *o, uint32_t khz)
{
    set_read_delay(o, khz > READ_DELAY_FAST_KHZ ? READ_DELAY_UNIT_FAST : READ_DELAY_UNIT);
}

/* ------------------------------------------------------------------ clock */

#define BLOCK_WORDS 64u /* one transfer: 1.5 us, well within the RAM's 4 us */
#define STEP_TIMEOUT_US 200u

static bool wait_for(const volatile uint32_t *reg, uint32_t mask, bool set)
{
    const uint32_t start = DWT->CYCCNT, cycles = STEP_TIMEOUT_US * (SystemCoreClock / 1000000u);
    while (((*reg & mask) != 0u) != set)
        if (DWT->CYCCNT - start > cycles) return false;
    return true;
}

static bool bus_idle(OCTOSPI_TypeDef *o)
{
    if ((o->CR & OCTOSPI_CR_FMODE) == OCTOSPI_CR_FMODE || (o->SR & OCTOSPI_SR_BUSY) != 0u) {
        o->CR |= OCTOSPI_CR_ABORT;
        if (!wait_for(&o->CR, OCTOSPI_CR_ABORT, false)) return false;
    }
    if (!wait_for(&o->SR, OCTOSPI_SR_BUSY, false)) return false;
    o->FCR = OCTOSPI_FCR_CTEF | OCTOSPI_FCR_CTCF;
    return true;
}

void memory_bus_clock(OCTOSPI_TypeDef *o, uint32_t source, uint32_t prescaler, uint32_t khz)
{
    (void)bus_idle(o);
    o->CR &= ~OCTOSPI_CR_EN;
    __HAL_RCC_OSPI_CONFIG(source);
    if (o == OCTOSPI2) {
        o->DCR4 = memory_bus_ram_refresh(khz);
    } else {
        MODIFY_REG(o->DCR1, OCTOSPI_DCR1_CSHT, (memory_bus_flash_csht(khz) - 1u) << OCTOSPI_DCR1_CSHT_Pos);
    }
    MODIFY_REG(o->DCR2, OCTOSPI_DCR2_PRESCALER, (prescaler - 1u) << OCTOSPI_DCR2_PRESCALER_Pos);
    (void)wait_for(&o->SR, OCTOSPI_SR_BUSY, false);
    memory_bus_read_delay(o, khz);
    o->CR |= OCTOSPI_CR_EN;
}

/* One block in indirect mode, with the commands mapped mode was set up with. */
static bool transfer(OCTOSPI_TypeDef *o, bool write, uint32_t address, uint32_t *words)
{
    if (!bus_idle(o)) return false;
    MODIFY_REG(o->CR, OCTOSPI_CR_FMODE, 0u);
    CLEAR_BIT(o->DCR1, OCTOSPI_DCR1_MTYP_0); /* memory, not registers */
    o->DLR = 4u * BLOCK_WORDS - 1u;
    if (!write) MODIFY_REG(o->CR, OCTOSPI_CR_FMODE, OCTOSPI_CR_FMODE_0);
    o->AR = address;
    for (uint32_t i = 0; i < BLOCK_WORDS; ++i) {
        const uint32_t start = DWT->CYCCNT;
        for (;;) {
            const uint32_t level = (o->SR & OCTOSPI_SR_FLEVEL) >> OCTOSPI_SR_FLEVEL_Pos;
            if (write ? level <= 28u : level >= 4u) break;
            if (DWT->CYCCNT - start > STEP_TIMEOUT_US * (SystemCoreClock / 1000000u)) return false;
        }
        if (write) o->DR = words[i];
        else words[i] = o->DR;
    }
    if (!wait_for(&o->SR, OCTOSPI_SR_TCF, true)) return false;
    o->FCR = OCTOSPI_FCR_CTCF;
    return true;
}

/* The fast setting is the middle one and comes last, so that it stays. */
static const uint8_t k_trial_units[] = {READ_DELAY_UNIT_FAST - 1u, READ_DELAY_UNIT_FAST + 1u, READ_DELAY_UNIT_FAST};

static bool clock_is_260_mhz(void)
{
    return HAL_RCC_GetHCLKFreq() == 260000000u;
}

/* A transfer that never ended can leave the controller busy for good. */
static void back_to_slow(OCTOSPI_TypeDef *o)
{
    if (o == OCTOSPI1) {
        __HAL_RCC_OSPI1_FORCE_RESET();
        __HAL_RCC_OSPI1_RELEASE_RESET();
        MX_OCTOSPI1_Init();
    } else {
        __HAL_RCC_OSPI2_FORCE_RESET();
        __HAL_RCC_OSPI2_RELEASE_RESET();
        MX_OCTOSPI2_Init();
    }
    memory_bus_read_delay(o, MEMORY_BUS_KHZ);
}

#define RAM_TRIAL_BLOCKS 256u /* 64 KiB, spread over the chip */

static uint32_t ram_trial_address(uint32_t block)
{
    return block * 0x00040100u; /* 64 MiB / 256 blocks, another column each time */
}

static uint32_t mix(uint32_t x)
{
    x *= 0x9E3779B1u;
    return x ^ (x >> 15);
}

static bool ram_trial(uint32_t seed)
{
    uint32_t words[BLOCK_WORDS];
    for (uint32_t b = 0; b < RAM_TRIAL_BLOCKS; ++b) {
        for (uint32_t i = 0; i < BLOCK_WORDS; ++i) words[i] = mix(seed + b * BLOCK_WORDS + i);
        if (!transfer(OCTOSPI2, true, ram_trial_address(b), words)) return false;
    }
    for (uint32_t b = 0; b < RAM_TRIAL_BLOCKS; ++b) {
        if (!transfer(OCTOSPI2, false, ram_trial_address(b), words)) return false;
        for (uint32_t i = 0; i < BLOCK_WORDS; ++i)
            if (words[i] != mix(seed + b * BLOCK_WORDS + i)) return false;
    }
    return true;
}

static bool ram_has_margin(void)
{
    uint32_t dummy[BLOCK_WORDS];
    for (uint32_t t = 0; t < sizeof(k_trial_units); ++t) {
        if (!bus_idle(OCTOSPI2)) return false;
        set_read_delay(OCTOSPI2, k_trial_units[t]);
        (void)transfer(OCTOSPI2, false, 0u, dummy); /* the first read after a change can be wrong */
        if (!ram_trial((t + 1u) * 0x01000193u)) return false;
    }
    return true;
}

static void fast_clock(OCTOSPI_TypeDef *o)
{
    memory_bus_clock(o, RCC_OSPICLKSOURCE_D1HCLK, MEMORY_BUS_FAST_PRESCALER, MEMORY_BUS_FAST_KHZ);
}

uint32_t memory_bus_ram_speed_up(void)
{
    if (!clock_is_260_mhz()) return MEMORY_BUS_KHZ;
    fast_clock(OCTOSPI2);
    if (ram_has_margin()) return MEMORY_BUS_FAST_KHZ;
    back_to_slow(OCTOSPI2);
    return MEMORY_BUS_KHZ;
}

/* PLL2 as in the application's PeriphCommonClock_Config(), only output R. */
static bool pll2_start(void)
{
    CLEAR_BIT(RCC->CR, RCC_CR_PLL2ON);
    if (!wait_for(&RCC->CR, RCC_CR_PLL2RDY, false)) return false;
    __HAL_RCC_PLL2_CONFIG(5u, 80u, 8u, 2u, 2u);
    __HAL_RCC_PLL2_VCIRANGE(RCC_PLL2VCIRANGE_2);
    __HAL_RCC_PLL2_VCORANGE(RCC_PLL2VCOWIDE);
    __HAL_RCC_PLL2FRACN_DISABLE();
    __HAL_RCC_PLL2CLKOUT_ENABLE(RCC_PLL2_DIVR);
    SET_BIT(RCC->CR, RCC_CR_PLL2ON);
    return wait_for(&RCC->CR, RCC_CR_PLL2RDY, true);
}

static void pll2_stop(void)
{
    CLEAR_BIT(RCC->CR, RCC_CR_PLL2ON);
    (void)wait_for(&RCC->CR, RCC_CR_PLL2RDY, false);
    __HAL_RCC_PLL2CLKOUT_DISABLE(RCC_PLL2_DIVR);
}

/* The controllers share the kernel clock: the other one, which is idle, runs at
 * 200 MHz / 3 meanwhile. */
static bool max_clock(OCTOSPI_TypeDef *o)
{
    if (!pll2_start()) return false;
    memory_bus_clock(o, RCC_OSPICLKSOURCE_PLL2, MEMORY_BUS_MAX_PRESCALER, MEMORY_BUS_MAX_KHZ);
    return true;
}

static void back_to_fast(OCTOSPI_TypeDef *o, bool passed)
{
    if (!passed) {
        __HAL_RCC_OSPI_CONFIG(RCC_OSPICLKSOURCE_D1HCLK);
        back_to_slow(o);
    }
    fast_clock(o);
    uint32_t dummy[BLOCK_WORDS];
    (void)transfer(o, false, 0u, dummy);
    pll2_stop();
}

bool memory_bus_ram_try_max(void)
{
    const bool passed = max_clock(OCTOSPI2) && ram_has_margin();
    back_to_fast(OCTOSPI2, passed);
    return passed;
}

static void first_reads(void)
{
    uint32_t dummy[BLOCK_WORDS];
    (void)transfer(OCTOSPI1, false, 0u, dummy);
    (void)transfer(OCTOSPI2, false, 0u, dummy);
}

bool memory_bus_all_max(void)
{
    if (!pll2_start()) return false;
    memory_bus_clock(OCTOSPI1, RCC_OSPICLKSOURCE_PLL2, MEMORY_BUS_MAX_PRESCALER, MEMORY_BUS_MAX_KHZ);
    memory_bus_clock(OCTOSPI2, RCC_OSPICLKSOURCE_PLL2, MEMORY_BUS_MAX_PRESCALER, MEMORY_BUS_MAX_KHZ);
    first_reads();
    return true;
}

void memory_bus_all_fast(void)
{
    /* The first call moves both controllers to HCLK, and the RAM's bus is too
     * fast until the second one: nothing may use the RAM in between. */
    fast_clock(OCTOSPI1);
    fast_clock(OCTOSPI2);
    first_reads();
    pll2_stop();
}

void memory_bus_max_result_set(bool passed)
{
    (void)memory_bus_max_result_take(); /* also opens the register */
    if (passed) RTC->BKP31R = 0x4D423130u;
}

#define FLASH_TRIAL_BLOCKS 256u /* 64 KiB at each offset */

/* A checksum of both areas. *varied: not all words are the same. */
static bool flash_checksum(const uint32_t offsets[2], uint32_t *sum, bool *varied)
{
    uint32_t words[BLOCK_WORDS], h = 0x811C9DC5u, first = 0u;
    *varied = false;
    for (uint32_t b = 0; b < 2u * FLASH_TRIAL_BLOCKS; ++b) {
        const uint32_t address = offsets[b / FLASH_TRIAL_BLOCKS] + (b % FLASH_TRIAL_BLOCKS) * 4u * BLOCK_WORDS;
        if (!transfer(OCTOSPI1, false, address, words)) return false;
        if (b == 0u) first = words[0];
        for (uint32_t i = 0; i < BLOCK_WORDS; ++i) {
            if (words[i] != first) *varied = true;
            h = (h ^ words[i]) * 0x01000193u;
            h ^= h >> 13;
        }
    }
    *sum = h;
    return true;
}

static bool flash_has_margin(const uint32_t offsets[2], uint32_t want)
{
    uint32_t sum = 0u, dummy[BLOCK_WORDS];
    bool varied = false;
    for (uint32_t t = 0; t < sizeof(k_trial_units); ++t) {
        if (!bus_idle(OCTOSPI1)) return false;
        set_read_delay(OCTOSPI1, k_trial_units[t]);
        (void)transfer(OCTOSPI1, false, offsets[0], dummy);
        if (!flash_checksum(offsets, &sum, &varied) || sum != want) return false;
    }
    return true;
}

uint32_t memory_bus_flash_speed_up(uint32_t offset1, uint32_t offset2)
{
    const uint32_t offsets[2] = {offset1, offset2};
    uint32_t slow = 0u, again = 0u;
    bool varied = false;
    if (!clock_is_260_mhz()) return MEMORY_BUS_KHZ;
    /* A blank chip proves nothing: stay slow until there is something in it. */
    if (!flash_checksum(offsets, &slow, &varied) || !varied || !flash_checksum(offsets, &again, &varied) ||
        slow != again)
        return MEMORY_BUS_KHZ;
    fast_clock(OCTOSPI1);
    if (flash_has_margin(offsets, slow)) return MEMORY_BUS_FAST_KHZ;
    back_to_slow(OCTOSPI1);
    return MEMORY_BUS_KHZ;
}

bool memory_bus_flash_try_max(uint32_t offset1, uint32_t offset2)
{
    const uint32_t offsets[2] = {offset1, offset2};
    uint32_t want = 0u;
    bool varied = false;
    if (!flash_checksum(offsets, &want, &varied) || !varied) return false;
    const bool passed = max_clock(OCTOSPI1) && flash_has_margin(offsets, want);
    back_to_fast(OCTOSPI1, passed);
    return passed;
}

#define WINDOW_UNITS 16u

static uint32_t present_unit(const DLYB_TypeDef *d)
{
    return (d->CFGR & DLYB_CFGR_UNIT) >> DLYB_CFGR_UNIT_Pos;
}

uint32_t memory_bus_ram_window(void)
{
    const uint32_t before = present_unit(DLYB_OCTOSPI2);
    uint32_t good = 0u, dummy[BLOCK_WORDS];
    for (uint32_t u = 0; u < WINDOW_UNITS && bus_idle(OCTOSPI2); ++u) {
        set_read_delay(OCTOSPI2, u);
        (void)transfer(OCTOSPI2, false, 0u, dummy);
        if (ram_trial((u + 1u) * 0x01000193u)) good |= 1u << u;
    }
    (void)bus_idle(OCTOSPI2);
    set_read_delay(OCTOSPI2, before);
    (void)transfer(OCTOSPI2, false, 0u, dummy);
    return good;
}

void memory_bus_ram_delay(uint32_t unit)
{
    uint32_t dummy[BLOCK_WORDS];
    (void)bus_idle(OCTOSPI2);
    set_read_delay(OCTOSPI2, unit);
    (void)transfer(OCTOSPI2, false, 0u, dummy);
}

uint32_t memory_bus_flash_window(uint32_t offset1, uint32_t offset2)
{
    const uint32_t before = present_unit(DLYB_OCTOSPI1), offsets[2] = {offset1, offset2};
    uint32_t good = 0u, want = 0u, sum = 0u, dummy[BLOCK_WORDS];
    bool varied = false;
    if (!flash_checksum(offsets, &want, &varied) || !varied) return 0u;
    for (uint32_t u = 0; u < WINDOW_UNITS && bus_idle(OCTOSPI1); ++u) {
        set_read_delay(OCTOSPI1, u);
        (void)transfer(OCTOSPI1, false, offset1, dummy);
        if (flash_checksum(offsets, &sum, &varied) && sum == want) good |= 1u << u;
    }
    (void)bus_idle(OCTOSPI1);
    set_read_delay(OCTOSPI1, before);
    (void)transfer(OCTOSPI1, false, offset1, dummy);
    return good;
}

/* ------------------------------------------------------------------ HyperFlash in SPI mode */

/* SPI transactions and registers: Infineon 002-12337, tables 98 and 122. */
#define SPI_READ_ID 0x9Fu
#define SPI_WRITE_ENABLE 0x06u
#define SPI_4_BYTE_ADDRESSES 0xB7u
#define SPI_READ_REGISTER 0x65u
#define SPI_WRITE_REGISTER 0x71u
#define CFR3V_ADDRESS 0x00u, 0x80u, 0x00u, 0x04u
#define CFR3V_HYPERBUS 0x02u

#define AS_INPUT 0u
#define AS_OUTPUT 1u
#define AS_ALTERNATE 2u
#define PULLED_NONE 0u
#define PULLED_UP 1u
#define PULLED_DOWN 2u

static void wait_us(uint32_t us)
{
    const uint32_t start = DWT->CYCCNT, cycles = us * (SystemCoreClock / 1000000u);
    while (DWT->CYCCNT - start < cycles) {
    }
}

static void set_field(volatile uint32_t *reg, uint32_t pin, uint32_t value)
{
    const uint32_t pos = 2u * (uint32_t)__builtin_ctz(pin);
    *reg = (*reg & ~(3u << pos)) | (value << pos);
}

#define PIN_MODE(name, mode) set_field(&name##_GPIO_Port->MODER, name##_Pin, mode)
#define PIN_PULL(name, pull) set_field(&name##_GPIO_Port->PUPDR, name##_Pin, pull)
#define PIN_WRITE(name, on) (name##_GPIO_Port->BSRR = (on) ? (uint32_t)name##_Pin : (uint32_t)name##_Pin << 16)
#define PIN_READ(name) ((name##_GPIO_Port->IDR & name##_Pin) != 0u)

/* Bit-banged (about 300 kHz), so that a silent chip cannot stall the processor. */
static void spi(const uint8_t *out, unsigned out_len, uint8_t *in, unsigned in_len)
{
    PIN_WRITE(FLASH_CSn, false);
    wait_us(1u);
    for (unsigned i = 0; i < out_len + in_len; ++i) {
        uint32_t tx = i < out_len ? out[i] : 0u, rx = 0u;
        for (unsigned bit = 0; bit < 8u; ++bit, tx <<= 1) {
            PIN_WRITE(FLASH_DQ0, (tx & 0x80u) != 0u);
            wait_us(1u);
            PIN_WRITE(FLASH_CK, true);
            rx = rx << 1 | (PIN_READ(FLASH_DQ1) ? 1u : 0u);
            wait_us(1u);
            PIN_WRITE(FLASH_CK, false);
            wait_us(1u);
        }
        if (i >= out_len) in[i - out_len] = (uint8_t)rx;
    }
    PIN_WRITE(FLASH_CSn, true);
    wait_us(1u);
}

static bool spi_id_ok(void)
{
    /* x1 mode sends the HyperBus ID words low byte first: 0034 006A. */
    static const uint8_t cmd = SPI_READ_ID;
    uint8_t id[4] = {0};
    spi(&cmd, 1u, id, sizeof(id));
    return id[0] == 0x34u && id[1] == 0x00u && id[2] == 0x6Au && id[3] == 0x00u;
}

static void spi_command(uint8_t cmd)
{
    spi(&cmd, 1u, NULL, 0u);
}

static memory_flash_state_t spi_to_hyperbus(void)
{
    static const uint8_t read_cfr3v[] = {SPI_READ_REGISTER, CFR3V_ADDRESS};
    if (!spi_id_ok()) return MEMORY_FLASH_NO_SPI;
    uint8_t cfr3 = 0;
    spi_command(SPI_4_BYTE_ADDRESSES);
    spi(read_cfr3v, sizeof(read_cfr3v), &cfr3, 1u);
    const uint8_t write_cfr3v[] = {SPI_WRITE_REGISTER, CFR3V_ADDRESS, (uint8_t)(cfr3 | CFR3V_HYPERBUS)};
    spi_command(SPI_WRITE_ENABLE);
    spi(write_cfr3v, sizeof(write_cfr3v), NULL, 0u);
    wait_us(10u);
    return spi_id_ok() ? MEMORY_FLASH_SWITCH_FAILED : MEMORY_FLASH_SWITCHED;
}

memory_flash_state_t memory_flash_start(void)
{
    PIN_WRITE(FLASH_CSn, true);
    PIN_WRITE(FLASH_CK, false);
    PIN_WRITE(FLASH_DQ0, false);
    PIN_MODE(FLASH_CSn, AS_OUTPUT);
    PIN_MODE(FLASH_CK, AS_OUTPUT);
    PIN_MODE(FLASH_DQ0, AS_OUTPUT);
    PIN_MODE(FLASH_DQ1, AS_INPUT);
    PIN_MODE(FLASH_DS, AS_INPUT);

    /* Held in reset the chip lets go of DS, so it must follow the pull. */
    PIN_WRITE(FLASH_RESETn, false);
    PIN_PULL(FLASH_DS, PULLED_UP);
    wait_us(100u);
    const bool high = PIN_READ(FLASH_DS);
    PIN_PULL(FLASH_DS, PULLED_DOWN);
    wait_us(100u);
    const bool low = !PIN_READ(FLASH_DS);
    PIN_PULL(FLASH_DS, PULLED_NONE);
    PIN_WRITE(FLASH_RESETn, true);
    wait_us(5000u);

    const memory_flash_state_t mode = spi_to_hyperbus();

    PIN_MODE(FLASH_CSn, AS_ALTERNATE);
    PIN_MODE(FLASH_CK, AS_ALTERNATE);
    PIN_MODE(FLASH_DQ0, AS_ALTERNATE);
    PIN_MODE(FLASH_DQ1, AS_ALTERNATE);
    PIN_MODE(FLASH_DS, AS_ALTERNATE);
    return !high ? MEMORY_FLASH_DS_LOW : !low ? MEMORY_FLASH_DS_HIGH : mode;
}
