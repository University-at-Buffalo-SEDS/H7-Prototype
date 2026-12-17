/*
 * H7 Prototype board hooks for LaunchCore's stm32h7_external_basic template.
 *
 * The bootloader's platform layer, storage, HyperBus drivers, recovery
 * protocol, boot-info hand-off and self-update all come from LaunchCore
 * (bootloader/bsp/templates/stm32h7_external_basic + bootloader/drivers/).
 * This file supplies only what depends on the board, not the part:
 *
 *   clock tree           launchcore_stm32h7_clock_init(H7_PROTOTYPE), the same
 *                        values as the IOC's SystemClock_Config()
 *                        (tests/test_board_layout.py checks them)
 *   OCTOSPI controllers  CubeMX MX_OCTOSPI1_Init()/MX_OCTOSPI2_Init()
 *                        (Core/Src/octospi.c, generated from the IOC), then the
 *                        read delay, the HyperFlash mode switch and the fastest
 *                        bus clock that works (memory_bus.h)
 *   recovery             LCRP over SWD (swd_link.h, any ST-Link) and over
 *                        USART2 (PD5/PD6 AF7), 300 ms listen window after
 *                        every reset; in recovery also over USB (usb_serial.h)
 *
 *   LED                  blue of D2 breathes while the bootloader runs
 *
 * FLASH_RESET# (PF14) / RAM_RESET# (PD13) use the template's default, which is
 * this board's wiring.
 */
#include "board_config.h"
#include "launchcore/config.h"
#include "launchcore/drivers/hyperbus.h"
#include "launchcore/drivers/stm32h7_clock.h"
#include "launchcore/platform.h"
#include "launchcore/recovery_lcrp.h"
#include "main.h"
#include "memory_bus.h"
#include "octospi.h"
#include "stm32h7xx_hal.h"
#include "swd_link.h"
#include "usb_serial.h"

#define RECOVERY_BAUD 115200u
#define HYPERRAM_MAPPED 0x70000000u

/* Generated MX_*_Init() call this on HAL failure. The bootloader counts the
 * failure and keeps going so recovery can still run. */
volatile uint32_t g_h7_mx_init_errors;
volatile uint32_t g_h7_clock_status;
volatile uint32_t g_h7_flash_state; /* memory_flash_state_t */
volatile uint32_t g_h7_flash_khz, g_h7_ram_khz; /* bus clocks in use */
volatile uint32_t g_h7_flash_max_ok, g_h7_ram_max_ok; /* also passed at 100 MHz, for the application */

void Error_Handler(void)
{
    g_h7_mx_init_errors++;
}

/* Blue of D2 (LED3, PB14) breathes between 100 % and 20 % while the bootloader
 * runs, and is never off. TIM12 drives the pin, and TIM6 makes DMA1 copy the next
 * step of one breath to it: no interrupt, and it goes on during long flash and
 * signature work. The other blue LEDs are not on timer pins. */
#define BREATHE_PERIOD_MS 5000u
#define BREATHE_STEPS 500u
#define BREATHE_LOW 20u /* % */
#define BREATHE_PWM 10000u /* PWM steps, at 1 kHz */

static uint16_t s_breath[BREATHE_STEPS]; /* AXI SRAM; the data cache is off */

static void breathe_start(void)
{
    for (uint32_t i = 0u; i < BREATHE_STEPS; ++i) {
        /* 0..1000..0, with soft turning points (3x^2 - 2x^3) */
        const uint32_t half = BREATHE_STEPS / 2u;
        const uint32_t x = (i < half ? half - i : i - half) * 1000u / half;
        const uint32_t soft = x * x / 1000u * (3000u - 2u * x) / 1000u;
        const uint32_t level = BREATHE_LOW * 10u + (100u - BREATHE_LOW) * soft / 100u; /* 200..1000 */
        s_breath[i] = (uint16_t)(level * level / 100u); /* squared: looks even, as in the application */
    }
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_TIM12_CLK_ENABLE();
    __HAL_RCC_TIM6_CLK_ENABLE();
    __HAL_RCC_DMA1_CLK_ENABLE();
    /* APB1 timers run at twice PCLK1 when APB1 is divided. */
    const uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    const uint32_t clk = (RCC->D2CFGR & RCC_D2CFGR_D2PPRE1_2) != 0u ? 2u * pclk : pclk;
    TIM12->PSC = clk / (BREATHE_PWM * 1000u) - 1u;
    TIM12->ARR = BREATHE_PWM - 1u;
    TIM12->CCR1 = s_breath[0];
    TIM12->CCMR1 = TIM_CCMR1_OC1M_2 | TIM_CCMR1_OC1M_1 | TIM_CCMR1_OC1PE; /* PWM mode 1 */
    TIM12->CCER = TIM_CCER_CC1E;
    TIM12->EGR = TIM_EGR_UG;
    TIM12->CR1 = TIM_CR1_CEN;

    DMA1_Stream0->PAR = (uint32_t)&TIM12->CCR1;
    DMA1_Stream0->M0AR = (uint32_t)s_breath;
    DMA1_Stream0->NDTR = BREATHE_STEPS;
    DMAMUX1_Channel0->CCR = DMA_REQUEST_TIM6_UP;
    /* 16 bit, memory to peripheral, round and round */
    DMA1_Stream0->CR = DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 | DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_DIR_0;
    DMA1_Stream0->CR |= DMA_SxCR_EN;
    TIM6->PSC = clk / 10000u - 1u;
    TIM6->ARR = 10u * BREATHE_PERIOD_MS / BREATHE_STEPS - 1u;
    TIM6->EGR = TIM_EGR_UG;
    TIM6->DIER = TIM_DIER_UDE;
    TIM6->CR1 = TIM_CR1_CEN;

    GPIO_InitTypeDef g = {0};
    g.Pin = LED3_Pin;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Alternate = GPIO_AF2_TIM12;
    HAL_GPIO_Init(LED3_GPIO_Port, &g);
}

static void breathe_stop(void)
{
    __HAL_RCC_TIM6_FORCE_RESET();
    __HAL_RCC_TIM6_RELEASE_RESET();
    __HAL_RCC_TIM6_CLK_DISABLE();
    DMAMUX1_Channel0->CCR = 0u;
    __HAL_RCC_DMA1_FORCE_RESET();
    __HAL_RCC_DMA1_RELEASE_RESET();
    __HAL_RCC_DMA1_CLK_DISABLE();
    HAL_GPIO_DeInit(LED3_GPIO_Port, LED3_Pin);
    __HAL_RCC_TIM12_FORCE_RESET();
    __HAL_RCC_TIM12_RELEASE_RESET();
    __HAL_RCC_TIM12_CLK_DISABLE();
}

void launchcore_board_clock_init(void)
{
    /* The bootloader runs with the data cache off, but a reset does not empty
     * the cache: it still holds what the last program left there. The jump to
     * the application writes all of that back to RAM, over the running stack,
     * so throw it away first. */
    if ((SCB->CCR & SCB_CCR_DC_Msk) == 0u) SCB_InvalidateDCache();
    static const launchcore_stm32h7_clock_config_t cfg = LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE;
    g_h7_clock_status = (uint32_t)launchcore_stm32h7_clock_init(&cfg);
    breathe_start();
}

bool launchcore_board_hyperflash_controller_init(void)
{
    const uint32_t errors = g_h7_mx_init_errors;
    MX_OCTOSPI1_Init();
    if (g_h7_mx_init_errors != errors) return false;
    memory_bus_read_delay(OCTOSPI1, MEMORY_BUS_KHZ);
    /* Without a working DS line a read never ends. Leave the flash alone then,
     * so that recovery still runs. */
    const memory_flash_state_t state = memory_flash_start();
    g_h7_flash_state = (uint32_t)state;
    if (!memory_flash_usable(state)) return false;
    /* The platform probes again after this, at the clock that is set here. */
    if (hb_flash_probe(NULL) == HB_OK) {
        hb_flash_enter_mmap(); /* sets the read command the trial uses */
        g_h7_flash_khz = memory_bus_flash_speed_up(BOARD_SLOT_A_BASE - BOARD_HYPERFLASH_BASE,
                                                   BOARD_SLOT_B_BASE - BOARD_HYPERFLASH_BASE);
        g_h7_flash_max_ok = g_h7_flash_khz == MEMORY_BUS_FAST_KHZ &&
                            memory_bus_flash_try_max(BOARD_SLOT_A_BASE - BOARD_HYPERFLASH_BASE,
                                                     BOARD_SLOT_B_BASE - BOARD_HYPERFLASH_BASE);
        /* The RAM was started first (platform_external_ram_init). */
        const bool both = g_h7_flash_max_ok != 0u && g_h7_ram_max_ok != 0u;
        memory_bus_max_result_set(both);
        if (both && memory_bus_all_max()) {
            g_h7_flash_khz = g_h7_ram_khz = MEMORY_BUS_MAX_KHZ;
            hb_ram_enter_mmap();
        }
        hb_flash_exit_mmap();
    }
    return true;
}

bool launchcore_board_hyperram_controller_init(void)
{
    memory_bus_max_result_set(false); /* until both memories have passed */
    const uint32_t errors = g_h7_mx_init_errors;
    MX_OCTOSPI2_Init();
    memory_bus_read_delay(OCTOSPI2, MEMORY_BUS_KHZ);
    if (g_h7_mx_init_errors != errors) return false;
    /* The first read after the delay block is set loses part of the data
     * (measured, every time): make it here, or the memory test fails on it. */
    hb_ram_enter_mmap();
    (void)*(volatile uint32_t *)HYPERRAM_MAPPED;
    __DSB();
    /* The platform configures and tests it again, at the clock set here. */
    if (hb_ram_configure(NULL) == HB_OK) {
        g_h7_ram_khz = memory_bus_ram_speed_up();
        g_h7_ram_max_ok = g_h7_ram_khz == MEMORY_BUS_FAST_KHZ && memory_bus_ram_try_max();
        hb_ram_enter_mmap();
        (void)*(volatile uint32_t *)HYPERRAM_MAPPED;
        __DSB();
    }
    return true;
}

/* ------------------------------------------------------------------ LCRP over USART2, SWD and USB */

#define WRITE_TIMEOUT_MS 1000u

static bool s_uart_ready;
static bool s_listening; /* the short window after reset: too short for USB to connect */
static enum { LINK_UART, LINK_SWD, LINK_USB } s_link; /* where the last byte came from; the answer goes there */

static void link_init(void)
{
    if (s_uart_ready) return;
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();
    GPIO_InitTypeDef g = {0};
    g.Pin = GPIO_PIN_5 | GPIO_PIN_6;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOD, &g);
    const uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    USART2->CR1 = 0u;
    USART2->BRR = (pclk + RECOVERY_BAUD / 2u) / RECOVERY_BAUD;
    USART2->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE;
    swd_link_init(false);
    s_uart_ready = true;
}

static bool link_read_byte(uint8_t *byte, uint32_t timeout_ms)
{
    static bool usb_tried;
    link_init();
    if (!s_listening && !usb_tried) {
        usb_tried = true;
        (void)usb_serial_start();
    }
    const uint32_t start = HAL_GetTick();
    for (;;) {
        if (swd_link_read(byte)) {
            s_link = LINK_SWD;
            return true;
        }
        if (usb_serial_read(byte)) {
            s_link = LINK_USB;
            return true;
        }
        const uint32_t isr = USART2->ISR;
        if ((isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE)) != 0u)
            USART2->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF;
        if ((isr & USART_ISR_RXNE_RXFNE) != 0u) {
            *byte = (uint8_t)USART2->RDR;
            s_link = LINK_UART;
            return true;
        }
        if (HAL_GetTick() - start >= timeout_ms) return false;
    }
}

static void link_write(const uint8_t *data, size_t len)
{
    link_init();
    if (s_link != LINK_UART) {
        const uint32_t start = HAL_GetTick();
        while (len != 0u && HAL_GetTick() - start < WRITE_TIMEOUT_MS) {
            const size_t sent = s_link == LINK_USB ? usb_serial_write(data, len) : swd_link_write(data, len, HAL_GetTick());
            data += sent;
            len -= sent;
            platform_feed_watchdog();
        }
        return;
    }
    while (len-- != 0u) {
        while ((USART2->ISR & USART_ISR_TXE_TXFNF) == 0u) platform_feed_watchdog();
        USART2->TDR = *data++;
    }
}

static void link_flush(void)
{
    if (!s_uart_ready) return;
    while ((USART2->ISR & USART_ISR_TC) == 0u) platform_feed_watchdog();
    const uint32_t start = HAL_GetTick();
    while (!usb_serial_idle() && HAL_GetTick() - start < WRITE_TIMEOUT_MS) platform_feed_watchdog();
}

static uint32_t now_ms(void)
{
    return HAL_GetTick();
}

const launchcore_lcrp_port_t *launchcore_lcrp_board_port(void)
{
    static const launchcore_lcrp_port_t port = {
        .read_byte = link_read_byte,
        .write = link_write,
        .now_ms = now_ms,
        .flush = link_flush,
        .feed_watchdog = platform_feed_watchdog,
        .system_reset = platform_system_reset,
    };
    return &port;
}

bool launchcore_board_recovery_requested(void)
{
    s_listening = true;
    const bool requested = launchcore_lcrp_listen_after_reset();
    s_listening = false;
    return requested;
}

/* Called before the jump to the application. Hand the LED timers, DMA1 and USART2 back in
 * their reset state so the application's CubeMX init starts from clean
 * peripherals, and its stack area back. */
void launchcore_board_recovery_deinit(void)
{
    breathe_stop();
    /* The application starts at the fast clock; the caller maps both memories. */
    if (g_h7_flash_khz == MEMORY_BUS_MAX_KHZ) memory_bus_all_fast();
    if (!s_uart_ready) return;
    link_flush();
    swd_link_close();
    usb_serial_stop();
    USART2->CR1 = 0u;
    __HAL_RCC_USART2_FORCE_RESET();
    __HAL_RCC_USART2_RELEASE_RESET();
    __HAL_RCC_USART2_CLK_DISABLE();
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_5 | GPIO_PIN_6);
    s_uart_ready = false;
}
