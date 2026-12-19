/* H7 Prototype benchmark hooks: the memory regions it lists and the hardware
 * units SparkCore's benchmarks compare against software. */
#include "board.h"
#include "sparkcore/bench.h"

#include "crc.h"
#include "cryp.h"
#include "hash.h"

#include <string.h>

#if SPARKCORE_BENCH_CRYPTO
#include "launchcore/signing.h"
#endif

/* ------------------------------------------------------------------ memory regions */

extern uint32_t __hwt_free_ram, _estack;                  /* hwtest.ld */
extern const uint32_t __spk_flash_start[], __spk_flash_end[]; /* the image's sectors */

static bool axi_prepare(void);
static bool iflash_prepare(void);

/* ITCM, DTCM (up to the SWD link), the free part of AXI SRAM (set below),
 * SRAM1/2 (DMA buffers, not cached, no exec by the MPU), internal flash (this
 * image), HyperRAM and HyperFlash (after their tests set them up). */
spk_mem_region_t g_h7_regions[] = {
    {"ITCM", 0x00000000u, 32u * 1024u, SPK_MEM_READ | SPK_MEM_WRITE | SPK_MEM_EXEC, NULL, NULL, NULL, NULL},
    {"DTCM", 0x20000000u, 64u * 1024u, SPK_MEM_READ | SPK_MEM_WRITE, NULL, NULL, NULL, NULL},
    {"AXI SRAM", 0x24000000u, 0u, SPK_MEM_READ | SPK_MEM_WRITE | SPK_MEM_EXEC, NULL, axi_prepare, NULL, NULL},
    {"SRAM1/2", 0x30000000u, 32u * 1024u, SPK_MEM_READ | SPK_MEM_WRITE, NULL, NULL, NULL, NULL},
    {"internal flash", 0x08000000u, 0u, SPK_MEM_READ | SPK_MEM_EXEC, NULL, iflash_prepare, NULL, NULL},
    {"HyperRAM", 0x70000000u, 1024u * 1024u, SPK_MEM_READ | SPK_MEM_WRITE | SPK_MEM_EXEC, "ram", h7_ram_bench_prepare,
     h7_ram_bench_finish, NULL},
    {"HyperFlash", 0x90000000u, 1024u * 1024u, SPK_MEM_READ | SPK_MEM_EXEC, "flash", h7_flash_bench_prepare,
     h7_flash_bench_finish, h7_flash_bench_place},
};
const unsigned g_h7_region_count = sizeof(g_h7_regions) / sizeof(g_h7_regions[0]);

/* The part of AXI SRAM this firmware does not use: above its heap, below its
 * 16 KiB stack, at most 64 KiB. */
static bool axi_prepare(void)
{
    const uint32_t base = ((uint32_t)&__hwt_free_ram + 31u) & ~31u;
    const uint32_t top = (uint32_t)&_estack - 16u * 1024u;
    if (top <= base + 4096u) return false;
    g_h7_regions[2].base = base;
    g_h7_regions[2].size = (top - base > 64u * 1024u ? 64u * 1024u : top - base) & ~31u;
    return true;
}

/* This image's own flash sectors (read only; the exec kernel is in them). */
static bool iflash_prepare(void)
{
    g_h7_regions[4].base = (uint32_t)__spk_flash_start;
    g_h7_regions[4].size = (uint32_t)__spk_flash_end - (uint32_t)__spk_flash_start;
    return true;
}

/* ------------------------------------------------------------------ hardware units */

#if SPARKCORE_BENCH_CRYPTO
static bool sha256_hw(const uint8_t *data, size_t len, uint8_t digest[32])
{
    static bool ready;
    if (!ready) {
        MX_HASH_Init();
        hhash.Init.DataType = HASH_DATATYPE_8B;
        ready = HAL_HASH_Init(&hhash) == HAL_OK && h7_mx_ok();
        if (!ready) return false;
    }
    return HAL_HASHEx_SHA256_Start(&hhash, (uint8_t *)data, (uint32_t)len, digest, 100u) == HAL_OK;
}

static bool aes128_hw(const uint8_t key[16], const uint8_t *in, uint8_t *out, size_t len)
{
    static uint32_t words[4];
    for (unsigned i = 0; i < 4u; ++i)
        words[i] = (uint32_t)key[4u * i] << 24 | (uint32_t)key[4u * i + 1u] << 16 | (uint32_t)key[4u * i + 2u] << 8 |
                   key[4u * i + 3u];
    static bool ready;
    if (!ready) {
        MX_CRYP_Init();
        ready = h7_mx_ok();
        if (!ready) return false;
    }
    CRYP_ConfigTypeDef c = {0};
    if (HAL_CRYP_GetConfig(&hcryp, &c) != HAL_OK) return false;
    c.Algorithm = CRYP_AES_ECB;
    c.KeySize = CRYP_KEYSIZE_128B;
    c.DataType = CRYP_DATATYPE_8B;
    c.DataWidthUnit = CRYP_DATAWIDTHUNIT_BYTE;
    c.pKey = words;
    return HAL_CRYP_SetConfig(&hcryp, &c) == HAL_OK &&
           HAL_CRYP_Encrypt(&hcryp, (uint32_t *)in, (uint16_t)len, (uint32_t *)out, 100u) == HAL_OK;
}

/* The CRC unit set up as CRC-32/IEEE (reflected in and out); the inversion at
 * the end is done here. */
static bool crc32_hw(const uint8_t *data, size_t len, uint32_t *crc)
{
    static bool ready;
    if (!ready) {
        MX_CRC_Init();
        hcrc.Init.DefaultPolynomialUse = DEFAULT_POLYNOMIAL_ENABLE;
        hcrc.Init.DefaultInitValueUse = DEFAULT_INIT_VALUE_ENABLE;
        hcrc.Init.InputDataInversionMode = CRC_INPUTDATA_INVERSION_BYTE;
        hcrc.Init.OutputDataInversionMode = CRC_OUTPUTDATA_INVERSION_ENABLE;
        hcrc.InputDataFormat = CRC_INPUTDATA_FORMAT_BYTES;
        ready = HAL_CRC_Init(&hcrc) == HAL_OK && h7_mx_ok();
        if (!ready) return false;
    }
    *crc = HAL_CRC_Calculate(&hcrc, (uint32_t *)data, (uint32_t)len) ^ 0xFFFFFFFFu;
    return true;
}

/* The check LaunchCore's signing bootloader makes (Monocypher backend). */
static bool sig_verify(const uint8_t sig[64], const uint8_t key[32], const uint8_t *msg, size_t len)
{
    return launchcore_ed25519_check_one(sig, key, msg, len);
}
#endif

/* ------------------------------------------------------------------ DMA, ADC, SD, IRQ */

#define DMA_SRC 0x30006000u /* SRAM1/2: not cached, reachable by DMA1 */
#define DMA_DST 0x30007000u
#define DMA_LEN 4096u

#if SPARKCORE_BENCH_DMA
static DMA_HandleTypeDef s_dma;

static bool dma_copy(void *dst, const void *src, size_t len)
{
    static bool ready;
    if (!ready) {
        __HAL_RCC_DMA1_CLK_ENABLE();
        s_dma.Instance = DMA1_Stream7;
        s_dma.Init.Request = DMA_REQUEST_MEM2MEM;
        s_dma.Init.Direction = DMA_MEMORY_TO_MEMORY;
        s_dma.Init.PeriphInc = DMA_PINC_ENABLE;
        s_dma.Init.MemInc = DMA_MINC_ENABLE;
        s_dma.Init.PeriphDataAlignment = DMA_PDATAALIGN_WORD;
        s_dma.Init.MemDataAlignment = DMA_MDATAALIGN_WORD;
        s_dma.Init.Mode = DMA_NORMAL;
        s_dma.Init.Priority = DMA_PRIORITY_HIGH;
        s_dma.Init.FIFOMode = DMA_FIFOMODE_ENABLE;
        s_dma.Init.FIFOThreshold = DMA_FIFO_THRESHOLD_FULL;
        s_dma.Init.MemBurst = DMA_MBURST_INC4;
        s_dma.Init.PeriphBurst = DMA_PBURST_INC4;
        HAL_NVIC_DisableIRQ(DMA1_Stream7_IRQn); /* polled */
        ready = HAL_DMA_Init(&s_dma) == HAL_OK;
        if (!ready) return false;
    }
    return HAL_DMA_Start(&s_dma, (uint32_t)src, (uint32_t)dst, (uint32_t)(len / 4u)) == HAL_OK &&
           HAL_DMA_PollForTransfer(&s_dma, HAL_DMA_FULL_TRANSFER, 100u) == HAL_OK;
}
#endif

uint32_t h7_adc_capture(uint16_t *buf, uint32_t samples, uint32_t rate_hz); /* test_analog.c */

/* A vector the hardware test leaves unused: SAI4 (the board has no SAI). */
#define BENCH_IRQ SAI4_IRQn
#if SPARKCORE_BENCH_IRQ
void SAI4_IRQHandler(void)
{
    spk_bench_irq_handler();
}
#endif

const spk_bench_port_t g_h7_bench_port = {
#if SPARKCORE_BENCH_CRYPTO
    .sha256_hw = sha256_hw,
    .aes128_hw = aes128_hw,
    .crc32_hw = crc32_hw,
    .sig_verify = sig_verify,
    .sig_name = "Ed25519 (LaunchCore, Monocypher)",
#endif
    .block_read = h7_sd_read,
    .block_write = h7_sd_write,
    .block_scratch = h7_sd_scratch,
    .adc_capture = h7_adc_capture,
    .adc_max_rate_hz = 4u * 80000u, /* four inputs per scan at the sweep's top rate */
#if SPARKCORE_BENCH_DMA
    .dma_copy = dma_copy,
    .dma_dst = (void *)DMA_DST,
    .dma_src = (void *)DMA_SRC,
    .dma_len = DMA_LEN,
#endif
    .irq_number = (int)BENCH_IRQ,
    .irq_priority_bits = 4u,
};
