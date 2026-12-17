/* The 100 MHz need PLL2, which PeriphCommonClock_Config() stops and starts while
 * the application already runs from the flash. So the bootloader only tries this
 * clock, goes back to HCLK / 3, and leaves the result in a backup register. */
#include "h7_memory_speed.h"

#include "memory_bus.h"
#include "stm32h7xx_hal.h"

/* Runs while neither memory can be reached: registers and the stack (DTCM) only. */
HB_FASTCODE static void stop(OCTOSPI_TypeDef *o)
{
    o->CR |= OCTOSPI_CR_ABORT;
    while ((o->CR & OCTOSPI_CR_ABORT) != 0u || (o->SR & OCTOSPI_SR_BUSY) != 0u) {
    }
    o->CR &= ~OCTOSPI_CR_EN;
}

HB_FASTCODE static void start(OCTOSPI_TypeDef *o, uint32_t prescaler)
{
    o->DCR2 = (o->DCR2 & ~OCTOSPI_DCR2_PRESCALER) | ((prescaler - 1u) << OCTOSPI_DCR2_PRESCALER_Pos);
    while ((o->SR & OCTOSPI_SR_BUSY) != 0u) {
    }
    o->CR |= OCTOSPI_CR_EN; /* FMODE is still "memory-mapped" */
}

HB_FASTCODE static void switch_clock(uint32_t flash_dcr1, uint32_t ram_dcr4)
{
    /* Take both memories out of the MPU map: region 0 then forbids them, and
     * the processor cannot read ahead into them. */
    __DSB();
    for (uint32_t region = 1u; region <= 2u; ++region) {
        MPU->RNR = region;
        MPU->RASR &= ~MPU_RASR_ENABLE_Msk;
    }
    __DSB();
    __ISB();
    stop(OCTOSPI1);
    stop(OCTOSPI2);
    RCC->D1CCIPR = (RCC->D1CCIPR & ~RCC_D1CCIPR_OCTOSPISEL) | RCC_OSPICLKSOURCE_PLL2;
    __DSB();
    OCTOSPI1->DCR1 = flash_dcr1;
    OCTOSPI2->DCR4 = ram_dcr4;
    start(OCTOSPI1, MEMORY_BUS_MAX_PRESCALER);
    start(OCTOSPI2, MEMORY_BUS_MAX_PRESCALER);
    for (uint32_t region = 1u; region <= 2u; ++region) {
        MPU->RNR = region;
        MPU->RASR |= MPU_RASR_ENABLE_Msk;
    }
    __DSB();
    __ISB();
    /* The first read after a change can be wrong: make it here, then forget it. */
    for (uint32_t base = 0x70000000u; base <= 0x90000000u; base += 0x20000000u) {
        (void)*(volatile uint32_t *)base;
        __DSB();
        SCB->DCIMVAC = base;
        __DSB();
    }
    __ISB();
}

static bool runs_at_fast_clock(const OCTOSPI_TypeDef *o)
{
    return (o->CR & OCTOSPI_CR_FMODE) == OCTOSPI_CR_FMODE &&
           (o->DCR2 & OCTOSPI_DCR2_PRESCALER) >> OCTOSPI_DCR2_PRESCALER_Pos == MEMORY_BUS_FAST_PRESCALER - 1u;
}

void h7_memory_full_speed(void)
{
    const uint32_t source = RCC->D1CCIPR & RCC_D1CCIPR_OCTOSPISEL;
    const bool passed = memory_bus_max_result_take();
    if (!passed || source != RCC_OSPICLKSOURCE_D1HCLK || !runs_at_fast_clock(OCTOSPI1) || !runs_at_fast_clock(OCTOSPI2) ||
        !memory_bus_pll2_is_ready())
        return;
    const uint32_t flash_dcr1 = (OCTOSPI1->DCR1 & ~OCTOSPI_DCR1_CSHT) |
                                ((memory_bus_flash_csht(MEMORY_BUS_MAX_KHZ) - 1u) << OCTOSPI_DCR1_CSHT_Pos);
    const uint32_t ram_dcr4 = memory_bus_ram_refresh(MEMORY_BUS_MAX_KHZ), primask = __get_PRIMASK();
    __disable_irq();
    SCB_CleanInvalidateDCache(); /* no line may have to go back to the RAM meanwhile */
    switch_clock(flash_dcr1, ram_dcr4);
    __set_PRIMASK(primask);
}

uint32_t h7_memory_khz(const OCTOSPI_TypeDef *o)
{
    const uint32_t kernel = (RCC->D1CCIPR & RCC_D1CCIPR_OCTOSPISEL) == RCC_OSPICLKSOURCE_PLL2
                                ? MEMORY_BUS_MAX_KHZ * MEMORY_BUS_MAX_PRESCALER
                                : HAL_RCC_GetHCLKFreq() / 1000u;
    return kernel / (((o->DCR2 & OCTOSPI_DCR2_PRESCALER) >> OCTOSPI_DCR2_PRESCALER_Pos) + 1u);
}
