/*
 * Application SystemInit for execute-in-place from HyperFlash.
 *
 * CubeMX's SystemInit() resets the RCC to HSI and turns off every PLL, and
 * ExitRun0Mode() reprograms the supply configuration.  Both are wrong for an
 * application that the LaunchCore bootloader started: the bootloader already
 * owns the supply/clock tree and the OCTOSPI memory-mapped state the CPU is
 * fetching this very code through.  The generated file is compiled here with
 * those two functions renamed out of the way (everything else -- the
 * SystemCoreClock variables and SystemCoreClockUpdate() -- is reused, so
 * regenerating with CubeMX keeps working).  CMake excludes the generated
 * Core/Src/system_stm32h7xx.c from the application target.
 */
#define SystemInit cubemx_SystemInit_unused
#define ExitRun0Mode cubemx_ExitRun0Mode_unused
#include "../../Core/Src/system_stm32h7xx.c"
#undef SystemInit
#undef ExitRun0Mode

#include "board_platform.h"

extern uint32_t __Vectors[];
extern uint8_t __itcm_start[], __itcm_end[], __itcm_load[];
extern uint8_t __dtcm_bss_start[], __dtcm_bss_end[];
extern uint8_t __dma_buffer_start[], __dma_buffer_end[];
extern uint8_t __ext_bss_start[], __ext_bss_end[];

static void copy_words(uint8_t *dst, const uint8_t *src, uint8_t *end)
{
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    while ((uint8_t *)d < end) *d++ = *s++;
}

static void zero_words(uint8_t *dst, uint8_t *end)
{
    uint32_t *d = (uint32_t *)dst;
    while ((uint8_t *)d < end) *d++ = 0u;
}

void ExitRun0Mode(void)
{
    /* Supply configuration is write-once per power cycle and was set by the
     * bootloader (direct SMPS).  Nothing to do. */
}

void SystemInit(void)
{
#if (__FPU_PRESENT == 1) && (__FPU_USED == 1)
    SCB->CPACR |= ((3UL << (10 * 2)) | (3UL << (11 * 2)));
#endif
    /* Code that programs the HyperFlash must not execute from it. */
    copy_words(__itcm_start, __itcm_load, __itcm_end);
    zero_words(__dtcm_bss_start, __dtcm_bss_end);
    zero_words(__dma_buffer_start, __dma_buffer_end);

    const board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    const bool mailbox_ok = mb->magic == BOARD_BOOT_MAILBOX_MAGIC &&
                            mb->checksum == board_boot_mailbox_checksum(mb);
    if (mailbox_ok && (mb->flags & BOARD_BOOT_FLAG_HYPERRAM_OK) != 0u)
        zero_words(__ext_bss_start, __ext_bss_end);

    SCB->VTOR = (uint32_t)__Vectors;
    __DSB();
    __ISB();
}
