/* H7 Prototype port of SparkCore: start-up (MPU, caches, clocks, console),
 * the watchdog, the text link (SWD and USART2 together) and the board block
 * handed to spk_run(). The tests are in the other files of this directory;
 * which ones an image holds is chosen at build time (board.json, CMakeLists.txt). */
#include "board.h"

#include "launchcore/drivers/stm32h7_clock.h"
#include "sparkcore/swd_link.h"
#include "usart.h"
#include "gpio.h"

#include <string.h>

/* Survives a watchdog reset (.noinit in hwtest.ld), so a test that stalls the
 * bus is reported as hung and the remaining tests still run. */
__attribute__((section(".noinit"), aligned(32))) volatile spk_report_t g_h7_report;

static bool s_clock_ok;
static volatile uint32_t s_mx_errors;
static uint32_t s_reset_cause;
volatile uint32_t g_h7_alive_ms;

/* ------------------------------------------------------------------ text link */

/* To SWD and USART2, whichever is connected. */
static void write_text(const char *s, size_t n)
{
    const uint32_t start = HAL_GetTick();
    g_h7_alive_ms = start;
    for (size_t sent = 0; sent < n && HAL_GetTick() - start < 500u;)
        sent += spk_swd_write((const uint8_t *)s + sent, n - sent, HAL_GetTick());
    (void)HAL_UART_Transmit(&huart2, (const uint8_t *)s, (uint16_t)n, 1000u);
}

/* From a CPU fault: no interrupts, no tick. */
static void fault_write(const char *s, size_t n)
{
    (void)spk_swd_write((const uint8_t *)s, n, HAL_GetTick());
    for (size_t k = 0; k < n; ++k) {
        while ((USART2->ISR & USART_ISR_TXE_TXFNF) == 0u) {
        }
        USART2->TDR = (uint8_t)s[k];
    }
}

static int read_key(void)
{
    uint8_t key = 0u;
    if (spk_swd_read(&key)) return key;
    if (HAL_UART_Receive(&huart2, &key, 1u, 5u) == HAL_OK) return key;
    return -1;
}

static void link_init(bool keep)
{
    spk_swd_init(keep);
}

static void system_reset(void)
{
    spk_swd_close();
    HAL_Delay(50u); /* the host finishes the access it may be in */
    NVIC_SystemReset();
}

/* ------------------------------------------------------------------ small ops */

static uint32_t millis(void)
{
    return HAL_GetTick();
}

static uint32_t cycles(void)
{
    return DWT->CYCCNT;
}

static uint32_t cpu_hz(void)
{
    return SystemCoreClock;
}

static void alive(uint32_t now_ms)
{
    g_h7_alive_ms = now_ms;
}

static bool reset_by_watchdog(void)
{
    return (s_reset_cause & RCC_RSR_IWDG1RSTF) != 0u;
}

static void report_flush(volatile void *report, size_t size)
{
    SCB_CleanDCache_by_Addr((uint32_t *)report, (int32_t)size);
}

/* Generated MX_*_Init() functions report HAL failures here. */
void Error_Handler(void)
{
    s_mx_errors++;
}

bool h7_mx_ok(void)
{
    const bool ok = s_mx_errors == 0u;
    s_mx_errors = 0u;
    return ok;
}

bool h7_clock_ok(void)
{
    return s_clock_ok;
}

/* ------------------------------------------------------------------ MPU */

static void mpu_region(uint8_t number, uint32_t base, uint8_t size, uint8_t srd, uint8_t access, uint8_t tex,
                       uint8_t cacheable, uint8_t bufferable, bool exec)
{
    MPU_Region_InitTypeDef r = {0};
    r.Enable = MPU_REGION_ENABLE;
    r.Number = number;
    r.BaseAddress = base;
    r.Size = size;
    r.SubRegionDisable = srd;
    r.TypeExtField = tex;
    r.AccessPermission = access;
    r.DisableExec = exec ? MPU_INSTRUCTION_ACCESS_ENABLE : MPU_INSTRUCTION_ACCESS_DISABLE;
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
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE, false);
    /* DMA buffers in SRAM1/2. */
    mpu_region(MPU_REGION_NUMBER3, 0x30000000u, MPU_REGION_SIZE_32KB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL1,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE, false);
}

/* exec: code may run from it (only the memory benchmark asks for that). */
static void map_hyperram(bool cached, bool exec)
{
    SCB_CleanInvalidateDCache();
    mpu_region(MPU_REGION_NUMBER1, 0x70000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL1,
               cached ? MPU_ACCESS_CACHEABLE : MPU_ACCESS_NOT_CACHEABLE,
               cached ? MPU_ACCESS_BUFFERABLE : MPU_ACCESS_NOT_BUFFERABLE, exec);
}

void h7_map_hyperram(bool cached)
{
    map_hyperram(cached, false);
}

void h7_map_hyperram_exec(void)
{
    map_hyperram(true, true);
}

void h7_unmap_hyperram(void)
{
    SCB_CleanInvalidateDCache();
    mpu_region(MPU_REGION_NUMBER1, 0x70000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_NO_ACCESS, MPU_TEX_LEVEL0,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_NOT_BUFFERABLE, false);
}

void h7_map_hyperflash(void)
{
    /* Device memory: no speculative reads while the controller is in command mode. */
    mpu_region(MPU_REGION_NUMBER2, 0x90000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_FULL_ACCESS, MPU_TEX_LEVEL0,
               MPU_ACCESS_NOT_CACHEABLE, MPU_ACCESS_BUFFERABLE, false);
}

/* Normal cacheable memory with execute, as the application maps its XIP slot.
 * Only while the controller is in memory-mapped mode (the memory benchmark). */
void h7_map_hyperflash_xip(void)
{
    SCB_CleanInvalidateDCache();
    mpu_region(MPU_REGION_NUMBER2, 0x90000000u, MPU_REGION_SIZE_64MB, 0u, MPU_REGION_PRIV_RO_URO, MPU_TEX_LEVEL1,
               MPU_ACCESS_CACHEABLE, MPU_ACCESS_BUFFERABLE, true);
}

static void caches(bool on)
{
    if (on) {
        SCB_EnableICache(); /* both invalidate first */
        SCB_EnableDCache();
    } else {
        SCB_DisableDCache(); /* cleans first */
        SCB_DisableICache();
    }
}

/* ------------------------------------------------------------------ clocks, watchdog */

/* PLL2 for ADC and SDMMC: PeriphCommonClock_Config() in the generated
 * Core/Src/main.c (tests/test_h7_port.py compares the values). */
void h7_periph_clock_init(void)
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

bool h7_core_clock(uint32_t n, uint32_t p)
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
    h7_leds_start();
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
__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile("b spk_hardfault_handler\n");
}

/* ------------------------------------------------------------------ runner hooks */

static void before_tests(bool resumed)
{
    if (!resumed && !s_clock_ok)
        spk_printf("WARNING: the 25 MHz oscillator (Y1) or PLL1 did not start; running on the internal "
                   "oscillator. Run the h7 test and fix this first.\r\n");
}

static void status(spk_status_t s)
{
    static const spk_led_mode_t modes[] = {SPK_LED_RUNNING, SPK_LED_PASS, SPK_LED_FAIL, SPK_LED_INCOMPLETE};
    h7_leds_mode(modes[s]);
}

static void after_tests(const char *verdict)
{
#if HWTEST_LED_FUN
    /* A failure must stay visible; otherwise keep showing the LEDs off. */
    const bool failed = verdict[0] == 'F';
    h7_leds_mode(failed ? SPK_LED_FAIL : SPK_LED_UNICORN);
    if (!failed) spk_printf("LEDs: all three cycle through the colours. Check that they match.\r\n");
#else
    (void)verdict;
#endif
}

static const spk_port_ops_t s_ops = {
    .write = write_text,
    .fault_write = fault_write,
    .read_key = read_key,
    .millis = millis,
    .cycles = cycles,
    .cpu_hz = cpu_hz,
    .alive = alive,
    .reset_by_watchdog = reset_by_watchdog,
    .link_init = link_init,
    .watchdog_start = watchdog_start,
    .start = h7_leds_start,
    .status = status,
    .report_flush = report_flush,
    .before_tests = before_tests,
    .after_tests = after_tests,
    .system_reset = system_reset,
    .caches = caches,
};

int main(void)
{
    s_reset_cause = RCC->RSR;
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
    if (s_clock_ok) h7_periph_clock_init();
    (void)h7_mx_ok();

    const spk_board_t board = { /* on the stack: spk_run() never returns */
        .name = SPARKCORE_BOARD_NAME,
        .firmware = SPARKCORE_FIRMWARE_ID,
        .tests = g_spk_tests,
        .test_count = g_spk_test_count,
        .benches = g_spk_benches,
        .bench_count = g_spk_bench_count,
        .regions = g_h7_regions,
        .region_count = g_h7_region_count,
        .ops = &s_ops,
        .bench_port = &g_h7_bench_port,
        .report = &g_h7_report,
    };
    spk_run(&board);
}
