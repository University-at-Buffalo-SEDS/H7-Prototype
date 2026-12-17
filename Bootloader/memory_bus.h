#pragma once
/* What the two external memories need on this board beyond the generated
 * MX_OCTOSPIx_Init(). Used by the bootloader and by the hardware tests. */
#include "stm32h7xx_hal.h"

#include <stdbool.h>
#include <stdint.h>

/* Delays the read strobe (RWDS/DS) of o so that reads are sampled in the middle
 * of the data. Both memories send data edge-aligned with the strobe; without
 * the delay about one word in 4000 to 100000 reads wrong, at any clock.
 * khz: the bus clock. Call after MX_OCTOSPIx_Init() with no access running. */
#define MEMORY_BUS_KHZ 52000u /* what MX_OCTOSPIx_Init() sets up */
void memory_bus_read_delay(OCTOSPI_TypeDef *o, uint32_t khz);

/* Clock = kernel clock / prescaler = khz, with the read delay and the times that
 * are counted in clocks to match. source: RCC_OSPICLKSOURCE_*, for both
 * controllers. Nothing may access the memory of o; leaves mapped mode. */
void memory_bus_clock(OCTOSPI_TypeDef *o, uint32_t source, uint32_t prescaler, uint32_t khz);

/* The fast clock: HCLK (260 MHz) / 3. The application starts at this one. */
#define MEMORY_BUS_FAST_KHZ 86666u
#define MEMORY_BUS_FAST_PRESCALER 3u

/* The most the STM32H735 is rated for: PLL2R (200 MHz) / 2. The bootloader works at
 * it but goes back to the fast clock for the jump: the application sets PLL2 up
 * again at its start, when it already runs from the flash, and then returns to
 * this clock (App/Src/h7_memory_speed.c). */
#define MEMORY_BUS_MAX_KHZ 100000u
#define MEMORY_BUS_MAX_PRESCALER 2u

/* Try the fast clock and keep it if the memory works with room to spare: the
 * data must also be right with the read delay one step shorter and longer.
 * Otherwise back to MEMORY_BUS_KHZ. Needs HCLK = 260 MHz. The result is the
 * clock in use. A missing strobe ends in a time-out here; in mapped mode it
 * would stall the processor.
 *   RAM:   after hb_ram_configure(); overwrites some of it, call it again after
 *   flash: after hb_flash_probe(); compares 64 KiB at each of the two offsets
 *          with what the slow clock reads, so one of them must hold data */
uint32_t memory_bus_ram_speed_up(void);
uint32_t memory_bus_flash_speed_up(uint32_t offset1, uint32_t offset2);

/* The same trial at MEMORY_BUS_MAX_KHZ, for a memory that passed the one above.
 * Always ends at the fast clock again. */
bool memory_bus_ram_try_max(void);
bool memory_bus_flash_try_max(uint32_t offset1, uint32_t offset2);

/* Both memories to the highest clock, after both passed the trial, and back to
 * the fast one. Both leave mapped mode. */
bool memory_bus_all_max(void);
void memory_bus_all_fast(void);

/* "Both memories passed the trial at the highest clock in this start", from the
 * bootloader to the application in a backup register. take: reads it once, so
 * that an older bootloader cannot pass on an old result. */
void memory_bus_max_result_set(bool passed);

static inline bool memory_bus_max_result_take(void)
{
    const uint32_t magic = 0x4D423130u;
    PWR->CR1 |= PWR_CR1_DBP;
    RCC->APB4ENR |= RCC_APB4ENR_RTCAPBEN;
    (void)RCC->APB4ENR;
    const bool passed = RTC->BKP31R == magic;
    RTC->BKP31R = 0u;
    return passed;
}

/* PLL2R runs at 200 MHz, as the application's PeriphCommonClock_Config() sets it. */
static inline bool memory_bus_pll2_is_ready(void)
{
    return (RCC->CR & RCC_CR_PLL2RDY) != 0u && (RCC->PLLCFGR & RCC_PLLCFGR_DIVR2EN) != 0u &&
           (RCC->PLLCKSELR & RCC_PLLCKSELR_DIVM2) >> RCC_PLLCKSELR_DIVM2_Pos == 5u &&
           (RCC->PLL2DIVR & RCC_PLL2DIVR_N2) >> RCC_PLL2DIVR_N2_Pos == 80u - 1u &&
           (RCC->PLL2DIVR & RCC_PLL2DIVR_R2) >> RCC_PLL2DIVR_R2_Pos == 2u - 1u;
}

/* Times counted in clocks: hospi2.Init.Refresh is 3.8 us at 52 MHz (the chip
 * allows CS# low for 4 us), hospi1.Init.ChipSelectHighTime 2 clocks at 52 MHz. */
#define RAM_REFRESH 200u
#define FLASH_CSHT 2u

static inline uint32_t memory_bus_ram_refresh(uint32_t khz)
{
    return RAM_REFRESH * khz / MEMORY_BUS_KHZ;
}

static inline uint32_t memory_bus_flash_csht(uint32_t khz)
{
    return khz <= MEMORY_BUS_KHZ ? FLASH_CSHT : (FLASH_CSHT * khz + MEMORY_BUS_KHZ - 1u) / MEMORY_BUS_KHZ;
}

/* Which read delays work at the present clock: bit n = delay UNIT n, 0 to 15.
 * ram: overwrites some of it. flash: the present delay must read right. For the
 * hardware tests; leaves the delay as it was. */
uint32_t memory_bus_ram_window(void);
/* One read delay for the RAM, for the hardware tests. Leaves mapped mode. */
void memory_bus_ram_delay(uint32_t unit);
uint32_t memory_bus_flash_window(uint32_t offset1, uint32_t offset2);

typedef enum {
    MEMORY_FLASH_SWITCHED = 0, /* was in SPI mode, now in HyperBus mode */
    MEMORY_FLASH_NO_SPI,       /* no SPI ID: a part that starts in HyperBus mode, or no answer */
    MEMORY_FLASH_SWITCH_FAILED, /* still answers as SPI */
    MEMORY_FLASH_DS_LOW,       /* DS (PC5) is stuck low: shorted to GND */
    MEMORY_FLASH_DS_HIGH,      /* DS (PC5) is stuck high: shorted to 3V3D */
} memory_flash_state_t;

/* Resets the HyperFlash and puts it into HyperBus mode. The fitted part
 * (S26HL512TFPBHM010, model 01 = "x1 default boot") starts in SPI mode after
 * every reset. The switch is volatile: nothing is written to flash cells.
 * Call after MX_OCTOSPI1_Init() with the controller idle and not memory-mapped.
 * With a stuck DS every read would stall the processor for good, so on
 * MEMORY_FLASH_DS_* the flash must not be accessed. */
memory_flash_state_t memory_flash_start(void);

static inline bool memory_flash_usable(memory_flash_state_t s)
{
    return s == MEMORY_FLASH_SWITCHED || s == MEMORY_FLASH_NO_SPI;
}
