/* Runner: clocks, MPU, console, watchdog, the list of compiled-in tests and
 * the final superloop. Which tests exist in an image is chosen at build time
 * (H7_HWTEST in HwTest/CMakeLists.txt, ./build.py hwtest -h). */
#include "hwtest.h"

#include "launchcore/drivers/stm32h7_clock.h"
#include "swd_link.h"
#include "usart.h"
#include "gpio.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const hwt_test_t s_tests[] = {
#if HWTEST_H7
    {"h7", "MCU, 50 MHz to its maximum, internal RAM, CRC/HASH/AES/RNG, temperature", test_h7_run, NULL},
#endif
#if HWTEST_RTC
    {"rtc", "32.768 kHz crystal against the 25 MHz oscillator", test_rtc_run, NULL},
#endif
#if HWTEST_RAM
    {"ram", "HyperRAM, 13 to 166 MHz (rated 100), all 64 MiB", test_ram_run, NULL},
#endif
#if HWTEST_FLASH
    {"flash", "HyperFlash, 13 to 166 MHz (rated 100): ID, erase, program, verify", test_flash_run, NULL},
#endif
#if HWTEST_ADC
    {"adc", "reference, 3V3 rail, input buffers, ADC DMA", test_adc_run, test_adc_live},
#endif
#if HWTEST_DAC
    {"dac", "DAC outputs and their amplifiers", test_dac_run, test_dac_live},
#endif
#if HWTEST_SD
    {"sd", "micro-SD card, 5 to 50 MHz", test_sd_run, NULL},
#endif
#if HWTEST_CAN
    {"can", "CAN transceiver and controller, 500 kbit/s to 5 Mbit/s", test_can_run, NULL},
#endif
#if HWTEST_HEADER
    {"header", "P3 GPIO header: opens to rails and shorts", test_header_run, NULL},
#endif
#if HWTEST_LEDS
    {"leds", "LED gate nets, then each colour blinks once", test_leds_run, NULL},
#endif
#if HWTEST_LED_FUN
    {"led-fun", "breathing, unicorn vomit and random colours", test_led_fun_run, NULL},
#endif
#if HWTEST_USB
    {"usb", "USB-C enumeration by a host", test_usb_run, NULL},
#endif
#if HWTEST_UART
    {"uart", "UART4 loopback on J10", test_uart_run, NULL},
#endif
#if HWTEST_LOOP
    {"loop", "DAC outputs wired to the ADC inputs", test_loop_run, NULL},
#endif
};
#define TEST_COUNT (sizeof(s_tests) / sizeof(s_tests[0]))
#define MAX_TESTS 16u
_Static_assert(TEST_COUNT >= 1u && TEST_COUNT <= MAX_TESTS, "select 1..16 tests");

/* Survives a watchdog reset (.noinit), so a test that stalls the bus is
 * reported as hung and the remaining tests still run. Also readable over SWD. */
typedef struct {
    uint32_t magic;
    uint32_t count;
    uint32_t current;
    uint32_t done;
    uint32_t sweep_khz;       /* clock being tried by the current test, 0 = no sweep */
    uint32_t headroom_result; /* not 0: above the firmware's clock; result if it stalls */
    uint32_t passed_khz[MAX_TESTS]; /* fastest clock that passed, 0 = no sweep */
    uint8_t results[MAX_TESTS];
} hwt_report_t;
#define REPORT_MAGIC (0x48575432u ^ (uint32_t)TEST_COUNT) /* "HWT2" */
__attribute__((section(".noinit"), aligned(32))) volatile hwt_report_t g_hwtest_report;

static bool s_clock_ok;
static bool s_failed, s_skipped;
static volatile uint32_t s_mx_errors;
volatile uint32_t g_hwt_alive_ms; /* leds.c feeds the watchdog while this is recent */

/* ------------------------------------------------------------------ reporting */

/* To USART2 and to SWD, whichever is connected. */
static void write_text(const char *s, size_t n)
{
    const uint32_t start = HAL_GetTick();
    g_hwt_alive_ms = start;
    for (size_t sent = 0; sent < n && HAL_GetTick() - start < 500u;)
        sent += swd_link_write((const uint8_t *)s + sent, n - sent, HAL_GetTick());
    (void)HAL_UART_Transmit(&huart2, (const uint8_t *)s, (uint16_t)n, 1000u);
}

static void vprint(const char *prefix, const char *fmt, va_list ap)
{
    char line[200];
    size_t n = strlen(prefix);
    memcpy(line, prefix, n);
    const int m = vsnprintf(line + n, sizeof(line) - n - 2u, fmt, ap);
    if (m > 0) {
        n += (size_t)m;
        if (n > sizeof(line) - 3u) n = sizeof(line) - 3u;
    }
    if (prefix[0] != '\0') {
        line[n++] = '\r';
        line[n++] = '\n';
    }
    write_text(line, n);
}

void hwt_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint("", fmt, ap);
    va_end(ap);
}

bool hwt_check(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint(ok ? "  ok    " : "  FAIL  ", fmt, ap);
    va_end(ap);
    if (!ok) s_failed = true;
    return ok;
}

void hwt_doing(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint("  ..    ", fmt, ap);
    va_end(ap);
}

void hwt_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint("  --    ", fmt, ap);
    va_end(ap);
}

void hwt_warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint("  warn  ", fmt, ap);
    va_end(ap);
}

void hwt_skip(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprint("  skip  ", fmt, ap);
    va_end(ap);
    s_skipped = true;
}

void hwt_fault_details(const hwt_fault_t *f, bool bus8)
{
    if (f->errors == 0u) return;
    hwt_info("first at 0x%08lX: expected 0x%08lX, read 0x%08lX; bad bits 0x%08lX", (unsigned long)f->first_addr,
             (unsigned long)f->first_expected, (unsigned long)f->first_got, (unsigned long)f->bad_bits);
    const uint8_t dq = hwt_fault_dq_lines(f);
    if (bus8 && dq == 0xFFu) {
        hwt_info("every data line is affected: suspect power, reset, clock, chip select or strobe");
    } else if (bus8) {
        char list[8 * 4 + 1];
        size_t n = 0;
        for (unsigned i = 0; i < 8u; ++i)
            if (dq & (1u << i)) n += (size_t)snprintf(list + n, sizeof(list) - n, " DQ%u", i);
        hwt_info("suspect data lines:%s", list);
    }
}

bool hwt_check_faults(const hwt_fault_t *f, bool bus8, const char *what)
{
    const bool ok = hwt_check(f->errors == 0u, "%s: " HWT_WORDS_FMT, what, HWT_WORDS(f));
    hwt_fault_details(f, bus8);
    return ok;
}

void hwt_alive(void)
{
    g_hwt_alive_ms = HAL_GetTick();
}

/* Generated MX_*_Init() functions report HAL failures here. */
void Error_Handler(void)
{
    s_mx_errors++;
}

bool hwt_mx_ok(void)
{
    const bool ok = s_mx_errors == 0u;
    s_mx_errors = 0u;
    return ok;
}

bool hwt_clock_ok(void)
{
    return s_clock_ok;
}

void hwt_delay_us(uint32_t us)
{
    const uint32_t start = DWT->CYCCNT;
    const uint32_t cycles = us * (SystemCoreClock / 1000000u);
    while (DWT->CYCCNT - start < cycles) {
    }
}

/* ------------------------------------------------------------------ MPU */

static void mpu_region(uint8_t number, uint32_t base, uint8_t size, uint8_t srd, uint8_t access, uint8_t tex,
                       uint8_t cacheable, uint8_t bufferable)
{
    MPU_Region_InitTypeDef r = {0};
    r.Enable = MPU_REGION_ENABLE;
    r.Number = number;
    r.BaseAddress = base;
    r.Size = size;
    r.SubRegionDisable = srd;
    r.TypeExtField = tex;
    r.AccessPermission = access;
    r.DisableExec = MPU_INSTRUCTION_ACCESS_DISABLE;
    r.IsShareable = MPU_ACCESS_NOT_SHAREABLE;
    r.IsCacheable = cacheable;
    r.IsBufferable = bufferable;
    HAL_MPU_Disable();
    HAL_MPU_ConfigRegion(&r);
    HAL_MPU_Enable(MPU_PRIVILEGED_DEFAULT);
    __DSB();
    __ISB();
}

static void mpu_init(void)
{
    /* As in the application: no access to the external memory space, so the
     * core cannot speculate into a controller that is not set up. */
    mpu_region(MPU_REGION_NUMBER0, 0x0u, MPU_REGION_SIZE_4GB, 0x87u, MPU_REGION_NO_ACCESS, MPU_TEX_LEVEL0,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE);
    /* DMA buffers in SRAM1/2. */
    mpu_region(MPU_REGION_NUMBER3, 0x30000000u, MPU_REGION_SIZE_32KB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL1,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE);
}

void hwt_map_hyperram(bool cached)
{
    SCB_CleanInvalidateDCache();
    mpu_region(MPU_REGION_NUMBER1, 0x70000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL1,
               cached ? MPU_ACCESS_CACHEABLE : MPU_ACCESS_NOT_CACHEABLE,
               cached ? MPU_ACCESS_BUFFERABLE : MPU_ACCESS_NOT_BUFFERABLE);
}

void hwt_unmap_hyperram(void)
{
    SCB_CleanInvalidateDCache();
    mpu_region(MPU_REGION_NUMBER1, 0x70000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_NO_ACCESS, MPU_TEX_LEVEL0,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE);
}

void hwt_map_hyperflash(void)
{
    /* Device memory: no speculative reads while the controller is in command mode. */
    mpu_region(MPU_REGION_NUMBER2, 0x90000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL0,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_BUFFERABLE);
}

/* ------------------------------------------------------------------ clocks, watchdog, faults */

/* PLL2 for ADC and SDMMC: PeriphCommonClock_Config() in the generated
 * Core/Src/main.c (tests/test_hwtest.py compares the values). */
void hwt_periph_clock_init(void)
{
    RCC_PeriphCLKInitTypeDef c = {0};
    c.PeriphClockSelection = RCC_PERIPHCLK_ADC | RCC_PERIPHCLK_SDMMC;
    c.PLL2.PLL2M = 5;
    c.PLL2.PLL2N = 80;
    c.PLL2.PLL2P = 8;
    c.PLL2.PLL2Q = 2;
    c.PLL2.PLL2R = 2;
    c.PLL2.PLL2RGE = RCC_PLL2VCIRANGE_2;
    c.PLL2.PLL2VCOSEL = RCC_PLL2VCOWIDE;
    c.PLL2.PLL2FRACN = 0;
    c.SdmmcClockSelection = RCC_SDMMCCLKSOURCE_PLL2;
    c.AdcClockSelection = RCC_ADCCLKSOURCE_PLL2;
    if (HAL_RCCEx_PeriphCLKConfig(&c) != HAL_OK) Error_Handler();
}

bool hwt_core_clock(uint32_t n, uint32_t p)
{
    /* PLL1 cannot change while it drives the core: step over the HSI. */
    RCC_ClkInitTypeDef hsi = {0};
    hsi.ClockType = RCC_CLOCKTYPE_SYSCLK;
    hsi.SYSCLKSource = RCC_SYSCLKSOURCE_HSI;
    bool ok = HAL_RCC_ClockConfig(&hsi, FLASH_LATENCY_3) == HAL_OK;
    launchcore_stm32h7_clock_config_t clock = LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE;
    clock.plln = n;
    clock.pllp = p;
    ok = ok && launchcore_stm32h7_clock_init(&clock) == LAUNCHCORE_STM32H7_CLOCK_OK;
    SystemCoreClockUpdate();
    MX_USART2_UART_Init();
    hwt_leds_start();
    return ok;
}

static void watchdog_start(void)
{
    DBGMCU->APB4FZ1 |= DBGMCU_APB4FZ1_DBG_IWDG1; /* stop while a debugger halts the core */
    IWDG1->KR = 0xCCCCu;
    IWDG1->KR = 0x5555u;
    IWDG1->PR = 6u;    /* LSI / 256 = 125 Hz */
    IWDG1->RLR = 500u; /* 4 s */
    IWDG1->KR = 0xAAAAu;
}

void SysTick_Handler(void)
{
    HAL_IncTick();
}

/* HardFault, and BusFault/MemManage/UsageFault escalated to it. The watchdog
 * then resets the board and the runner marks the test as hung. */
__attribute__((used)) void hwt_fault_report(const uint32_t *frame)
{
    char line[160];
    const uint32_t i = g_hwtest_report.current;
    const int n = snprintf(line, sizeof(line),
                           "\r\n  FAIL  CPU fault in test '%s': PC 0x%08lX, CFSR 0x%08lX, BFAR 0x%08lX; resetting\r\n",
                           i < TEST_COUNT ? s_tests[i].name : "?", (unsigned long)frame[6], (unsigned long)SCB->CFSR,
                           (unsigned long)SCB->BFAR);
    (void)swd_link_write((const uint8_t *)line, (size_t)n, HAL_GetTick());
    for (int k = 0; k < n; ++k) {
        while ((USART2->ISR & USART_ISR_TXE_TXFNF) == 0u) {
        }
        USART2->TDR = (uint8_t)line[k];
    }
    for (;;) {
    }
}

__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile("tst lr, #4\n ite eq\n mrseq r0, msp\n mrsne r0, psp\n b hwt_fault_report\n");
}

/* ------------------------------------------------------------------ runner */

static void report_set(uint32_t index, uint8_t result)
{
    g_hwtest_report.current = index;
    if (index < MAX_TESTS) g_hwtest_report.results[index] = result;
    SCB_CleanDCache_by_Addr((uint32_t *)&g_hwtest_report, (int32_t)sizeof(g_hwtest_report));
}

void hwt_sweep_step(uint32_t khz, bool headroom)
{
    g_hwtest_report.sweep_khz = khz;
    g_hwtest_report.headroom_result = headroom ? (s_failed ? HWT_FAIL : s_skipped ? HWT_SKIP : HWT_PASS) : 0u;
    SCB_CleanDCache_by_Addr((uint32_t *)&g_hwtest_report, (int32_t)sizeof(g_hwtest_report));
}

void hwt_sweep_passed(uint32_t khz)
{
    const uint32_t i = g_hwtest_report.current;
    if (i < MAX_TESTS && khz > g_hwtest_report.passed_khz[i]) g_hwtest_report.passed_khz[i] = khz;
    hwt_sweep_step(0u, false);
}

static void report_reset(void)
{
    memset((void *)&g_hwtest_report, 0, sizeof(g_hwtest_report));
    g_hwtest_report.magic = REPORT_MAGIC;
    g_hwtest_report.count = TEST_COUNT;
}

static const char *verdict(void)
{
    return hwt_verdict((const uint8_t *)g_hwtest_report.results, TEST_COUNT);
}

static void print_result(void)
{
    unsigned pass = 0, fail = 0, skip = 0;
    for (unsigned i = 0; i < TEST_COUNT; ++i) {
        const uint8_t r = g_hwtest_report.results[i];
        if (r == HWT_PASS) pass++;
        else if (r == HWT_SKIP) skip++;
        else fail++;
    }
    hwt_printf("HWTEST RESULT: %s (%u passed, %u failed, %u skipped)\r\n", verdict(), pass, fail, skip);
}

int main(void)
{
    const uint32_t reset_cause = RCC->RSR;
    __HAL_RCC_CLEAR_RESET_FLAGS();
    mpu_init();
    SCB_EnableICache();
    SCB_EnableDCache();
    HAL_Init();
    MX_GPIO_Init();
    /* D2 red as soon as code runs, before anything that can fail. */
    HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, GPIO_PIN_SET);

    static const launchcore_stm32h7_clock_config_t clock = LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE;
    s_clock_ok = launchcore_stm32h7_clock_init(&clock) == LAUNCHCORE_STM32H7_CLOCK_OK;
    SystemCoreClockUpdate();
    __HAL_RCC_D2SRAM1_CLK_ENABLE();
    __HAL_RCC_D2SRAM2_CLK_ENABLE();
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55u;
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    MX_USART2_UART_Init(); /* works on HSI too, so a dead oscillator still gets reported */
    if (s_clock_ok) hwt_periph_clock_init();
    (void)hwt_mx_ok();

    const bool resumed = (reset_cause & RCC_RSR_IWDG1RSTF) != 0u && g_hwtest_report.magic == REPORT_MAGIC &&
                         g_hwtest_report.count == TEST_COUNT && g_hwtest_report.done == 0u &&
                         g_hwtest_report.current < TEST_COUNT;
    unsigned first = 0u;
    swd_link_init(resumed);
    if (resumed) {
        first = g_hwtest_report.current + 1u;
        const uint32_t khz = g_hwtest_report.sweep_khz, headroom = g_hwtest_report.headroom_result;
        hwt_printf("\r\nHWTEST RESUME: test '%s' hung and the watchdog reset the board\r\n", s_tests[first - 1u].name);
        if (khz != 0u) hwt_info("it was trying " HWT_MHZ_FMT, HWT_MHZ(khz));
        if (headroom != 0u)
            hwt_info("the firmware can run it slower, so this is its limit and not a fault; "
                     "the steps after it were not run");
        report_set(g_hwtest_report.current, headroom != 0u ? (uint8_t)headroom : (uint8_t)HWT_HUNG);
        hwt_sweep_step(0u, false);
    } else {
        report_reset();
        hwt_printf("\r\n\r\nHWTEST START: H7 Prototype hardware test, %u test(s):", (unsigned)TEST_COUNT);
        for (unsigned i = 0; i < TEST_COUNT; ++i) hwt_printf(" %s", s_tests[i].name);
        hwt_printf("\r\n");
        if (!s_clock_ok)
            hwt_printf("WARNING: the 25 MHz oscillator (Y1) or PLL1 did not start; running on the internal "
                       "oscillator. Run the h7 test and fix this first.\r\n");
    }
    watchdog_start();
    hwt_leds_start();

    for (unsigned i = first; i < TEST_COUNT; ++i) {
        report_set(i, HWT_RUNNING);
        s_failed = false;
        s_skipped = false;
        hwt_sweep_step(0u, false);
        hwt_leds_mode(HWT_LED_RUNNING);
        hwt_printf("\r\n[%s] %s\r\n", s_tests[i].name, s_tests[i].what);
        const uint32_t start = HAL_GetTick();
        s_tests[i].run();
        const uint8_t result = s_failed ? HWT_FAIL : s_skipped ? HWT_SKIP : HWT_PASS;
        report_set(i, result);
        hwt_printf("[%s] %s (%lu ms)\r\n", s_tests[i].name, hwt_result_name(result),
                   (unsigned long)(HAL_GetTick() - start));
    }

    g_hwtest_report.done = 1u;
    report_set(TEST_COUNT, HWT_NOT_RUN);
    hwt_printf("\r\n");
    for (unsigned i = 0; i < TEST_COUNT; ++i) {
        hwt_printf("  %-8s %s", s_tests[i].name, hwt_result_name(g_hwtest_report.results[i]));
        const uint32_t khz = g_hwtest_report.passed_khz[i];
        if (khz != 0u) hwt_printf(", passed up to " HWT_MHZ_FMT, HWT_MHZ(khz));
        hwt_printf("\r\n");
    }
    print_result();

    const char *v = verdict();
    const bool failed = v[0] == 'F';
#if HWTEST_LED_FUN
    /* A failure must stay visible; otherwise keep showing the LEDs off. */
    hwt_leds_mode(failed ? HWT_LED_FAIL : HWT_LED_UNICORN);
    if (!failed) hwt_printf("LEDs: all three cycle through the colours. Check that they match.\r\n");
#else
    hwt_leds_mode(failed ? HWT_LED_FAIL : v[0] == 'P' ? HWT_LED_PASS : HWT_LED_INCOMPLETE);
#endif
    hwt_printf("Press r to run again.\r\n");

    /* Superloop: live tests, the result every 10 s for late terminals. */
    uint32_t last = HAL_GetTick();
    for (;;) {
        hwt_alive();
        for (unsigned i = 0; i < TEST_COUNT; ++i)
            if (s_tests[i].live != NULL && g_hwtest_report.results[i] != HWT_HUNG) s_tests[i].live();
        if (HAL_GetTick() - last >= 10000u) {
            last += 10000u;
            print_result();
        }
        uint8_t key = 0u;
        if (!swd_link_read(&key)) (void)HAL_UART_Receive(&huart2, &key, 1u, 5u);
        if (key == 'r' || key == 'R') {
            swd_link_close();
            HAL_Delay(50u); /* the host finishes the access it may be in */
            NVIC_SystemReset();
        }
    }
}
