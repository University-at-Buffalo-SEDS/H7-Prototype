#pragma once
#include "stm32h7xx_hal.h"

#include <stdint.h>

/* Takes HyperFlash and HyperRAM from the bootloader's 86.6 MHz to 100 MHz, the
 * most the STM32H735 is rated for, if both passed the bootloader's trial at that
 * clock in this start. Call once, from main(), after PeriphCommonClock_Config()
 * (PLL2 must be running) and before anything uses DMA. */
void h7_memory_full_speed(void);

/* Bus clock now, in kHz: OCTOSPI1 = HyperFlash, OCTOSPI2 = HyperRAM. */
uint32_t h7_memory_khz(const OCTOSPI_TypeDef *o);
