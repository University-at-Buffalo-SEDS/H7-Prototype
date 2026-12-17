/* h7: the MCU itself. rtc: the 32.768 kHz crystal. */
#include "hwtest.h"
#include "swd_link.h"

#include "crc.h"
#include "cryp.h"
#include "dts.h"
#include "hash.h"
#include "rng.h"
#include "rtc.h"

#include <string.h>

/* March over a RAM block; every bit is written and read as 0 and as 1. */
static void march(hwt_fault_t *f, uintptr_t base, uint32_t bytes)
{
    volatile uint32_t *const w = (volatile uint32_t *)base;
    const uint32_t n = bytes / 4u;
    f->checked += 2u * n;
    for (uint32_t i = 0; i < n; ++i) w[i] = hwt_pattern((uint32_t)base + 4u * i);
    __DSB();
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t addr = (uint32_t)base + 4u * i, expected = hwt_pattern(addr), got = w[i];
        if (got != expected) hwt_fault_note(f, addr, expected, got);
        w[i] = ~expected;
    }
    __DSB();
    for (uint32_t i = n; i-- != 0u;) {
        const uint32_t addr = (uint32_t)base + 4u * i, expected = ~hwt_pattern(addr), got = w[i];
        if (got != expected) hwt_fault_note(f, addr, expected, got);
        w[i] = 0u;
    }
}

static bool test_internal_ram(bool report)
{
    extern uint32_t __hwt_free_ram, _estack;
    __HAL_RCC_BKPRAM_CLKAM_ENABLE();
    __HAL_RCC_BKPRAM_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
    /* AXI SRAM: the part this firmware does not use (its data and heap are
     * below, its stack in the top 16 KiB). */
    const uint32_t axi = (uint32_t)&__hwt_free_ram;
    const struct {
        const char *name;
        uint32_t base, bytes;
    } blocks[] = {
        {"ITCM", 0x00000000u, 64u * 1024u},
        {"DTCM (all but the SWD link)", 0x20000000u, SWD_LINK_BASE - 0x20000000u},
        {"AXI SRAM (unused part)", axi, ((uint32_t)&_estack - 16u * 1024u - axi) & ~31u},
        {"SRAM1/2", 0x30000000u, 32u * 1024u},
        {"SRAM4", 0x38000000u, 16u * 1024u},
        {"backup SRAM", 0x38800000u, 4u * 1024u},
    };
    bool ok = true;
    SCB_DisableDCache(); /* test the cells, not the cache */
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); ++i) {
        hwt_fault_t f = {0};
        if (report) hwt_doing("%s: writing and reading every bit as 0 and as 1", blocks[i].name);
        march(&f, blocks[i].base, blocks[i].bytes);
        ok = ok && f.errors == 0u;
        if (!report && f.errors == 0u) continue;
        hwt_check_faults(&f, false, blocks[i].name);
        hwt_info("%lu KiB at 0x%08lX", (unsigned long)(blocks[i].bytes / 1024u), (unsigned long)blocks[i].base);
    }
    SCB_EnableDCache();
    return ok;
}

static bool test_crypto(bool report)
{
    MX_CRC_Init();
    static uint8_t digits[] = "123456789";
    const uint32_t crc = HAL_CRC_Calculate(&hcrc, (uint32_t *)digits, 9u);
    const bool crc_good = hwt_mx_ok() && crc == 0x0376E6E7u;
    if (report || !crc_good)
        hwt_check(crc_good, "CRC unit: 0x%08lX (expected 0x0376E6E7)", (unsigned long)crc);

    MX_HASH_Init();
    hhash.Init.DataType = HASH_DATATYPE_8B;
    static const uint8_t abc_sha256[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                           0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                           0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    static const uint8_t abc[4] __attribute__((aligned(4))) = {'a', 'b', 'c', 0};
    uint8_t digest[32] __attribute__((aligned(4))) = {0};
    const bool hash_ok = HAL_HASH_Init(&hhash) == HAL_OK &&
                         HAL_HASHEx_SHA256_Start(&hhash, abc, 3u, digest, 100u) == HAL_OK;
    const bool hash_good = hwt_mx_ok() && hash_ok && memcmp(digest, abc_sha256, sizeof(digest)) == 0;
    if (report || !hash_good) hwt_check(hash_good, "HASH unit: SHA-256 test vector");

    /* FIPS-197 appendix C.1 (AES-128). */
    static uint32_t key[4] = {0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu};
    static uint32_t plain[4] = {0x00112233u, 0x44556677u, 0x8899AABBu, 0xCCDDEEFFu};
    static const uint32_t expected[4] = {0x69C4E0D8u, 0x6A7B0430u, 0xD8CDB780u, 0x70B4C55Au};
    uint32_t cipher[4] = {0};
    MX_CRYP_Init();
    CRYP_ConfigTypeDef c = {0};
    const bool cfg_ok = HAL_CRYP_GetConfig(&hcryp, &c) == HAL_OK;
    c.Algorithm = CRYP_AES_ECB;
    c.KeySize = CRYP_KEYSIZE_128B;
    c.DataType = CRYP_DATATYPE_32B;
    c.pKey = key;
    const bool aes_ok = cfg_ok && HAL_CRYP_SetConfig(&hcryp, &c) == HAL_OK &&
                        HAL_CRYP_Encrypt(&hcryp, plain, 4u, cipher, 100u) == HAL_OK;
    const bool cryp_good = hwt_mx_ok() && aes_ok && memcmp(cipher, expected, sizeof(cipher)) == 0;
    if (report || !cryp_good) hwt_check(cryp_good, "CRYP unit: AES-128 test vector");
    return crc_good && hash_good && cryp_good;
}

bool hwt_random(uint32_t *value)
{
    RCC_OscInitTypeDef osc = {0};
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSI48;
    osc.HSI48State = RCC_HSI48_ON;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) return false;
    MX_RNG_Init();
    return hwt_mx_ok() && HAL_RNG_GenerateRandomNumber(&hrng, value) == HAL_OK;
}

static void test_rng(void)
{
    uint32_t a = 0, b = 0;
    const bool ok = hwt_random(&a) && hwt_random(&b);
    hwt_check(ok && a != b, "RNG: 0x%08lX, 0x%08lX", (unsigned long)a, (unsigned long)b);
}

/* This image, read from internal flash past the caches. */
static uint32_t image_sum(void)
{
    uint32_t sum = 0;
    SCB_CleanInvalidateDCache();
    for (uint32_t a = 0x08000000u; a < 0x08020000u; a += 4u) sum = (sum << 1 | sum >> 31) ^ *(const volatile uint32_t *)a;
    return sum;
}

/* Same checks at each core clock, slowest first, up to the firmware's 520 MHz
 * (the bus clocks follow at their usual ratios). */
static void clock_sweep(void)
{
    static const struct {
        uint16_t n, p;
    } steps[] = {{40, 4}, {40, 2}, {40, 1}, {60, 1}, {80, 1}, {96, 1}, {104, 1}, {110, 1}};
    /* Above 520 MHz the chip needs its option bit CPUFREQ_BOOST, which also
     * turns off the error correction of the RAMs. Nothing here sets it. */
    const bool boost = (FLASH->OPTSR2_CUR & FLASH_OPTSR2_CPUFREQ_BOOST) != 0u;
    const unsigned count = sizeof(steps) / sizeof(steps[0]) - (boost ? 0u : 1u);
    if (!boost) hwt_info("550 MHz is not tried: the option bit CPUFREQ_BOOST is off, so 520 MHz is the most this chip allows");
    uint32_t sum = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < count; ++i) {
        const uint32_t khz = 5000u * steps[i].n / steps[i].p;
        hwt_doing(HWT_MHZ_FMT ": changing the core clock", HWT_MHZ(khz));
        hwt_sweep_step(khz, khz > 520000u);
        ok = hwt_core_clock(steps[i].n, steps[i].p);
        if (!ok) {
            hwt_check(false, HWT_MHZ_FMT ": PLL1 does not start", HWT_MHZ(khz));
            break;
        }
        hwt_doing(HWT_MHZ_FMT ": internal flash, internal RAM, CRC/HASH/AES", HWT_MHZ(khz));
        const uint32_t now = image_sum();
        if (i == 0u) sum = now;
        const bool flash = now == sum, ram = test_internal_ram(false), units = test_crypto(false);
        ok = hwt_check(flash && ram && units, HWT_MHZ_FMT ": internal flash %s, internal RAM %s, CRC/HASH/AES %s",
                       HWT_MHZ(khz), flash ? "ok" : "BAD", ram ? "ok" : "BAD", units ? "ok" : "BAD");
        if (ok) hwt_sweep_passed(khz);
    }
    hwt_sweep_step(0u, false);
    if (!ok || boost) (void)hwt_check(hwt_core_clock(104u, 1u), "back to 520 MHz");
}

void test_h7_run(void)
{
    const uint32_t id = DBGMCU->IDCODE;
    hwt_check((id & 0xFFFu) == 0x483u, "device ID 0x%03lX (STM32H73x = 0x483), revision 0x%04lX",
              (unsigned long)(id & 0xFFFu), (unsigned long)(id >> 16));
    hwt_info("unique ID %08lX %08lX %08lX", (unsigned long)HAL_GetUIDw2(), (unsigned long)HAL_GetUIDw1(),
             (unsigned long)HAL_GetUIDw0());
    const uint32_t flash_kib = *(const volatile uint16_t *)FLASHSIZE_BASE;
    hwt_check(flash_kib == 1024u, "internal flash size %lu KiB (STM32H735IGK6 = 1024)", (unsigned long)flash_kib);

    hwt_check(hwt_clock_ok() && HAL_RCC_GetSysClockFreq() == 520000000u,
              "core clock %lu MHz from the 25 MHz oscillator (expected 520)",
              (unsigned long)(HAL_RCC_GetSysClockFreq() / 1000000u));
    hwt_check((HAL_PWREx_GetSupplyConfig() & (PWR_CR3_SMPSEN | PWR_CR3_LDOEN)) == PWR_CR3_SMPSEN,
              "core supply: SMPS on, LDO off (PWR_CR3 0x%08lX)", (unsigned long)PWR->CR3);
    hwt_check(__HAL_PWR_GET_FLAG(PWR_FLAG_ACTVOSRDY) != 0u, "core voltage ready");

    if (hwt_clock_ok()) clock_sweep();
    else hwt_skip("clock sweep not run: the 25 MHz oscillator is not running");
    (void)test_internal_ram(true);
    (void)test_crypto(true);
    test_rng();

    MX_DTS_Init();
    int32_t temperature = 0;
    const bool dts = hwt_mx_ok() && HAL_DTS_Start(&hdts) == HAL_OK &&
                     HAL_DTS_GetTemperature(&hdts, &temperature) == HAL_OK;
    hwt_check(dts && temperature > 0 && temperature < 95, "die temperature %ld C (expected 1..94)", (long)temperature);
}

void test_rtc_run(void)
{
    HAL_PWR_EnableBkUpAccess();
    __HAL_RCC_LSEDRIVE_CONFIG(RCC_LSEDRIVE_HIGH);
    RCC_OscInitTypeDef osc = {0};
    osc.OscillatorType = RCC_OSCILLATORTYPE_LSE;
    osc.LSEState = RCC_LSE_ON;
    hwt_doing("starting the crystal (up to 5 s)");
    const uint32_t start = HAL_GetTick();
    if (!hwt_check(HAL_RCC_OscConfig(&osc) == HAL_OK, "32.768 kHz crystal (Y2) starts")) return;
    hwt_info("started in %lu ms", (unsigned long)(HAL_GetTick() - start));
    MX_RTC_Init();
    if (!hwt_check(hwt_mx_ok(), "RTC initialises on the crystal")) return;

    hwt_doing("timing 2 s of the crystal with the 25 MHz oscillator");
    /* Core cycles (25 MHz oscillator) between RTC second edges (crystal). */
    uint32_t edge[2] = {0}, seen = 0, last = 0xFFu;
    const uint32_t t0 = HAL_GetTick();
    while (seen < 4u && HAL_GetTick() - t0 < 6000u) {
        RTC_TimeTypeDef t;
        RTC_DateTypeDef d;
        (void)HAL_RTC_GetTime(&hrtc, &t, RTC_FORMAT_BIN);
        (void)HAL_RTC_GetDate(&hrtc, &d, RTC_FORMAT_BIN); /* unlocks the shadow registers */
        const uint32_t now = DWT->CYCCNT;
        if (last != 0xFFu && t.Seconds != last) {
            if (seen == 1u) edge[0] = now;
            if (seen == 3u) edge[1] = now;
            seen++;
        }
        last = t.Seconds;
    }
    if (!hwt_check(seen == 4u, "RTC counts seconds")) return;
    if (!hwt_clock_ok()) {
        hwt_skip("frequency not checked: the 25 MHz oscillator is not running");
        return;
    }
    const int64_t expected = 2ll * (int64_t)SystemCoreClock;
    const int32_t ppm = (int32_t)(((int64_t)(edge[1] - edge[0]) - expected) * 1000000ll / expected);
    hwt_check(hwt_within(ppm, 0, 200), "crystal against the 25 MHz oscillator: %ld ppm apart (limit 200)", (long)ppm);
}
