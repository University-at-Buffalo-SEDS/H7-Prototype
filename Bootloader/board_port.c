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
 *                        (Core/Src/octospi.c, generated from the IOC)
 *   recovery             LCRP over SWD (swd_link.h, any ST-Link) and over
 *                        USART2 (PD5/PD6 AF7), 300 ms listen window after
 *                        every reset
 *
 * FLASH_RESET# (PF14) / RAM_RESET# (PD13) use the template's default, which is
 * this board's wiring.
 */
#include "board_config.h"
#include "launchcore/config.h"
#include "launchcore/drivers/stm32h7_clock.h"
#include "launchcore/platform.h"
#include "launchcore/recovery_lcrp.h"
#include "main.h"
#include "octospi.h"
#include "stm32h7xx_hal.h"
#include "swd_link.h"

#define RECOVERY_BAUD 115200u

/* Generated MX_*_Init() call this on HAL failure. The bootloader counts the
 * failure and keeps going so recovery can still run. */
volatile uint32_t g_h7_mx_init_errors;
volatile uint32_t g_h7_clock_status;

void Error_Handler(void)
{
    g_h7_mx_init_errors++;
}

void launchcore_board_clock_init(void)
{
    static const launchcore_stm32h7_clock_config_t cfg = LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE;
    g_h7_clock_status = (uint32_t)launchcore_stm32h7_clock_init(&cfg);
}

bool launchcore_board_hyperflash_controller_init(void)
{
    const uint32_t errors = g_h7_mx_init_errors;
    MX_OCTOSPI1_Init();
    return g_h7_mx_init_errors == errors;
}

bool launchcore_board_hyperram_controller_init(void)
{
    const uint32_t errors = g_h7_mx_init_errors;
    MX_OCTOSPI2_Init();
    return g_h7_mx_init_errors == errors;
}

/* ------------------------------------------------------------------ LCRP over USART2 and SWD */

#define SWD_WRITE_TIMEOUT_MS 1000u

static bool s_uart_ready;
static bool s_over_swd; /* the last byte came over SWD, so the answer goes there */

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
    link_init();
    const uint32_t start = HAL_GetTick();
    for (;;) {
        if (swd_link_read(byte)) {
            s_over_swd = true;
            return true;
        }
        const uint32_t isr = USART2->ISR;
        if ((isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE)) != 0u)
            USART2->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF;
        if ((isr & USART_ISR_RXNE_RXFNE) != 0u) {
            *byte = (uint8_t)USART2->RDR;
            s_over_swd = false;
            return true;
        }
        if (HAL_GetTick() - start >= timeout_ms) return false;
    }
}

static void link_write(const uint8_t *data, size_t len)
{
    link_init();
    if (s_over_swd) {
        const uint32_t start = HAL_GetTick();
        while (len != 0u && HAL_GetTick() - start < SWD_WRITE_TIMEOUT_MS) {
            const size_t sent = swd_link_write(data, len, HAL_GetTick());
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
    return launchcore_lcrp_listen_after_reset();
}

/* Hand USART2 back to its reset state so the application's CubeMX init starts
 * from a clean peripheral, and its stack area back before the jump. */
void launchcore_board_recovery_deinit(void)
{
    if (!s_uart_ready) return;
    link_flush();
    swd_link_close();
    USART2->CR1 = 0u;
    __HAL_RCC_USART2_FORCE_RESET();
    __HAL_RCC_USART2_RELEASE_RESET();
    __HAL_RCC_USART2_CLK_DISABLE();
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_5 | GPIO_PIN_6);
    s_uart_ready = false;
}
