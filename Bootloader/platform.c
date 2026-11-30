/*
 * LaunchCore platform port for the H7 Prototype bootloader.
 *
 * The bootloader brings the system to the same clock tree the application's
 * CubeMX SystemClock_Config() programs (520 MHz, direct SMPS, VOS0), so the
 * application can re-run SystemClock_Config() without changing anything that
 * the executing-in-place code depends on.  The OCTOSPI kernel clock is HCLK3
 * (260 MHz) and is never derived from a PLL the application reprograms.
 * tests/test_clock_tree.py keeps these values in sync with H7-Prototype.ioc.
 */
#include "board_config.h"
#include "board_platform.h"
#include "bootloader_signing_key.h"
#include "hyperbus.h"
#include "launchcore/config.h"
#include "launchcore/image.h"
#include "launchcore/platform.h"
#include "launchcore/storage.h"
#include "main.h"
#include "octospi.h"
#include "stm32h7xx_hal.h"

#include <string.h>

extern const launchcore_storage_driver_t launchcore_board_storage_driver;

board_boot_status_t g_board_boot_status;

/* ------------------------------------------------------------------ time base */

static uint64_t s_cycle_accum;
static uint32_t s_cycle_last;

uint32_t HAL_GetTick(void)
{
    const uint32_t now = DWT->CYCCNT;
    s_cycle_accum += (uint32_t)(now - s_cycle_last);
    s_cycle_last = now;
    const uint32_t per_ms = SystemCoreClock / 1000u;
    return (uint32_t)(s_cycle_accum / (per_ms ? per_ms : 64000u));
}

HAL_StatusTypeDef HAL_InitTick(uint32_t TickPriority)
{
    (void)TickPriority;
    return HAL_OK;
}

void Error_Handler(void)
{
    /* Generated MX_*_Init call this on HAL failure. The bootloader records the
     * failure and keeps going so recovery can still report it. */
    g_board_boot_status.mx_init_errors++;
}

/* ------------------------------------------------------------------ hooks */

void platform_early_init(void)
{
    platform_feed_watchdog();
    hb_cycle_counter_init();
    s_cycle_last = DWT->CYCCNT;
    g_board_boot_status.reset_reason = RCC->RSR;
    launchcore_storage_set_driver(&launchcore_board_storage_driver);
}

void platform_clock_init(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_ClkInitTypeDef clk = {0};

    HAL_PWREx_ConfigSupply(PWR_DIRECT_SMPS_SUPPLY);
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE0);
    while (!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {
    }

    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState = RCC_HSE_BYPASS;
    osc.PLL.PLLState = RCC_PLL_ON;
    osc.PLL.PLLSource = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM = 5;
    osc.PLL.PLLN = 104;
    osc.PLL.PLLP = 1;
    osc.PLL.PLLQ = 4;
    osc.PLL.PLLR = 2;
    osc.PLL.PLLRGE = RCC_PLL1VCIRANGE_2;
    osc.PLL.PLLVCOSEL = RCC_PLL1VCOWIDE;
    osc.PLL.PLLFRACN = 0;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
        /* Stay on HSI; HyperBus timing is in clocks, so it still works slowly. */
        g_board_boot_status.clock_errors++;
        return;
    }
    clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 |
                    RCC_CLOCKTYPE_PCLK2 | RCC_CLOCKTYPE_D3PCLK1 | RCC_CLOCKTYPE_D1PCLK1;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    clk.SYSCLKDivider = RCC_SYSCLK_DIV1;
    clk.AHBCLKDivider = RCC_HCLK_DIV2;
    clk.APB3CLKDivider = RCC_APB3_DIV2;
    clk.APB1CLKDivider = RCC_APB1_DIV2;
    clk.APB2CLKDivider = RCC_APB2_DIV2;
    clk.APB4CLKDivider = RCC_APB4_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_3) != HAL_OK) g_board_boot_status.clock_errors++;
}

static void memory_reset_lines_init(void)
{
    /* FLASH_RESET# (PF14) and RAM_RESET# (PD13) have no external pull-ups:
     * drive them high before talking to either device. */
    __HAL_RCC_GPIOF_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
    GPIO_InitTypeDef g = {0};
    HAL_GPIO_WritePin(GPIOF, GPIO_PIN_14, GPIO_PIN_SET);
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_13, GPIO_PIN_SET);
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Pull = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Pin = GPIO_PIN_14;
    HAL_GPIO_Init(GPIOF, &g);
    g.Pin = GPIO_PIN_13;
    HAL_GPIO_Init(GPIOD, &g);
    /* tRH: both parts need well under 1 ms after RESET# rises. */
    HAL_Delay(2);
}

void platform_external_ram_init(void)
{
    memory_reset_lines_init();
    MX_OCTOSPI2_Init();
    g_board_boot_status.hyperram_ok = hb_ram_configure() == HB_OK;
}

void platform_external_flash_init(void)
{
    MX_OCTOSPI1_Init();
    g_board_boot_status.hyperflash_ok = hb_flash_probe() == HB_OK;
    if (g_board_boot_status.hyperflash_ok) hb_flash_enter_mmap();
}

void platform_deinit_before_jump(void)
{
    platform_feed_watchdog();
    board_recovery_uart_deinit();
    if (g_board_boot_status.hyperram_ok) hb_ram_enter_mmap();
    hb_flash_enter_mmap();
    /* Hand the application its boot facts in the HyperRAM-independent mailbox
     * at the top of DTCM (see board_platform.h). */
    board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    mb->magic = BOARD_BOOT_MAILBOX_MAGIC;
    mb->flags = (g_board_boot_status.hyperram_ok ? BOARD_BOOT_FLAG_HYPERRAM_OK : 0u) |
                (g_board_boot_status.hyperflash_ok ? BOARD_BOOT_FLAG_HYPERFLASH_OK : 0u);
    mb->reset_reason = g_board_boot_status.reset_reason;
    mb->flash_cmd_lo_index = g_hb_flash.cmd_lo_index;
    mb->flash_read_lo_index = g_hb_flash.read_lo_index;
    mb->flash_hlcr = g_hb_flash.hlcr;
    mb->ram_hlcr = g_hb_ram.hlcr;
    mb->bootloader_version = LAUNCHCORE_BOOTLOADER_VERSION;
    mb->checksum = board_boot_mailbox_checksum(mb);
    SCB_DisableDCache();
    SCB_DisableICache();
    __DSB();
    __ISB();
}

void platform_system_reset(void)
{
    NVIC_SystemReset();
    for (;;) {
    }
}

uint32_t platform_get_reset_reason(void)
{
    return g_board_boot_status.reset_reason;
}

void platform_feed_watchdog(void)
{
    /* Harmless when IWDG1 has never been started (the application starts it). */
    IWDG1->KR = 0xAAAAu;
}

static bool in_range(uint32_t v, uint32_t base, uint32_t size)
{
    return v >= base && v - base < size;
}

bool platform_validate_app_vector(uint32_t vector, uint32_t sp, uint32_t reset)
{
    uint32_t slot_base;
    uint32_t slot_size;
    if (vector == BOARD_VECTOR_TABLE) {
        slot_base = BOARD_SLOT_A_BASE;
        slot_size = BOARD_SLOT_A_SIZE;
    } else if (vector == BOARD_SLOT_B_VECTOR_TABLE) {
        slot_base = BOARD_SLOT_B_BASE;
        slot_size = BOARD_SLOT_B_SIZE;
    } else {
        return false;
    }
    const bool sp_ok = in_range(sp - 1u, 0x20000000u, 0x00020000u) || /* DTCM */
                       in_range(sp - 1u, 0x24000000u, 0x00050000u);   /* AXI SRAM */
    return sp_ok && (sp & 7u) == 0u && (reset & 1u) != 0u &&
           in_range(reset & ~1u, vector, slot_size - (vector - slot_base));
}

bool platform_recovery_requested(void)
{
    return board_recovery_uart_window(300u);
}

/* ------------------------------------------------------------------ bootloader self-update */

static void hmac_sha256(const uint8_t key[32], const uint8_t *msg, size_t len, uint8_t out[32])
{
    uint8_t pad[64];
    uint8_t inner[32];
    launchcore_sha256_ctx_t ctx;

    memset(pad, 0x36, sizeof(pad));
    for (unsigned i = 0; i < 32u; ++i) pad[i] ^= key[i];
    launchcore_sha256_init(&ctx);
    launchcore_sha256_update(&ctx, pad, sizeof(pad));
    launchcore_sha256_update(&ctx, msg, len);
    launchcore_sha256_final(&ctx, inner);

    memset(pad, 0x5c, sizeof(pad));
    for (unsigned i = 0; i < 32u; ++i) pad[i] ^= key[i];
    launchcore_sha256_init(&ctx);
    launchcore_sha256_update(&ctx, pad, sizeof(pad));
    launchcore_sha256_update(&ctx, inner, sizeof(inner));
    launchcore_sha256_final(&ctx, out);
}

bool platform_verify_bootloader_signature(const uint8_t hash[32], const uint8_t *signature,
                                          uint32_t signature_len)
{
    if (hash == NULL || signature == NULL || signature_len != 32u) return false;
    uint8_t expected[32];
    hmac_sha256(g_bootloader_signing_key, hash, 32u, expected);
    uint8_t diff = 0u;
    for (unsigned i = 0; i < 32u; ++i) diff |= (uint8_t)(expected[i] ^ signature[i]);
    return diff == 0u;
}

/* Staging and sector 0 share the single flash bank, so the image is copied to
 * RAM first and sector 0 is rewritten by register-level code running from
 * RAM with interrupts masked. A power loss here needs an ST-Link to recover. */
static uint8_t s_new_bootloader[LAUNCHCORE_BOOTLOADER_SIZE] __attribute__((aligned(32)));

__attribute__((section(".RamFunc"), noinline)) static bool ram_rewrite_sector0(uint32_t size)
{
    FLASH_TypeDef *f = FLASH;
    if ((f->CR1 & FLASH_CR_LOCK) != 0u) {
        f->KEYR1 = 0x45670123u;
        f->KEYR1 = 0xCDEF89ABu;
    }
    while ((f->SR1 & FLASH_SR_QW) != 0u) {
        IWDG1->KR = 0xAAAAu;
    }
    f->CCR1 = 0x1FEF0000u; /* clear all error flags */
    /* Sector 0 erase, x64 parallelism. */
    f->CR1 = (f->CR1 & ~(FLASH_CR_SNB | FLASH_CR_PSIZE)) | (3u << FLASH_CR_PSIZE_Pos) | FLASH_CR_SER;
    f->CR1 |= FLASH_CR_START;
    while ((f->SR1 & FLASH_SR_QW) != 0u) {
        IWDG1->KR = 0xAAAAu;
    }
    f->CR1 &= ~FLASH_CR_SER;
    if ((f->SR1 & 0x1FEE0000u) != 0u) return false;

    f->CR1 |= FLASH_CR_PG;
    volatile uint32_t *dst = (volatile uint32_t *)LAUNCHCORE_INTERNAL_FLASH_BASE;
    const uint32_t *src = (const uint32_t *)s_new_bootloader;
    const uint32_t words = (size + 31u) / 32u * 8u;
    for (uint32_t i = 0; i < words; i += 8u) {
        for (uint32_t j = 0; j < 8u; ++j) dst[i + j] = src[i + j];
        __DSB();
        while ((f->SR1 & FLASH_SR_QW) != 0u) {
        }
        if ((f->SR1 & 0x1FEE0000u) != 0u) break;
    }
    f->CR1 &= ~FLASH_CR_PG;
    f->CR1 |= FLASH_CR_LOCK;
    return (f->SR1 & 0x1FEE0000u) == 0u;
}

bool platform_flash_bootloader_image(uint32_t source_addr, uint32_t image_size)
{
    if (image_size == 0u || image_size > sizeof(s_new_bootloader) ||
        !in_range(source_addr, BOARD_BOOTLOADER_STAGING_BASE, BOARD_BOOTLOADER_STAGING_SIZE) ||
        image_size > BOARD_BOOTLOADER_STAGING_SIZE - (source_addr - BOARD_BOOTLOADER_STAGING_BASE))
        return false;
    memset(s_new_bootloader, 0xFF, sizeof(s_new_bootloader));
    memcpy(s_new_bootloader, (const void *)source_addr, image_size);
    /* Sanity: a Cortex-M vector table for internal flash. */
    const uint32_t *vt = (const uint32_t *)s_new_bootloader;
    if (!in_range(vt[0] - 1u, 0x24000000u, 0x00050000u) ||
        !in_range(vt[1] & ~1u, LAUNCHCORE_INTERNAL_FLASH_BASE, LAUNCHCORE_BOOTLOADER_SIZE))
        return false;
    platform_feed_watchdog();
    __disable_irq();
    const bool ok = ram_rewrite_sector0(image_size);
    SCB_InvalidateICache();
    __enable_irq();
    return ok && memcmp((const void *)LAUNCHCORE_INTERNAL_FLASH_BASE, s_new_bootloader, image_size) == 0;
}
