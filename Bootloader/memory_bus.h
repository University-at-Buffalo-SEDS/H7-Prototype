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

/* The fast clock: HCLK (260 MHz) / 3. The STM32H735 allows 100 MHz, but that
 * needs PLL2, which the application sets up again while it runs from the flash. */
#define MEMORY_BUS_FAST_KHZ 86666u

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
