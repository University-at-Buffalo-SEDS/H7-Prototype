#pragma once
/*
 * Temperatures and voltages the board can measure about itself.
 *
 *   DTS        the STM32's digital temperature sensor (the hottest spot it has).
 *   ADC3       the STM32's analog temperature sensor and its internal voltage
 *              reference (VREFINT), both with their factory calibration. VREFINT
 *              gives the real ADC reference voltage: VREF+ comes from the 3.0 V
 *              REF3430. The MCU's own reference buffer stays off: it would
 *              fight the REF3430 and damage the chip.
 *
 * Not readable on this board, and why (checked in the datasheets):
 *   HyperFlash S26HL512T   no temperature register; only ECC status and counts.
 *   HyperRAM IS66WVH64M8   only ID0/ID1/CR0/CR1, no temperature field.
 *   SD card                the SD standard has no temperature register; some
 *                          industrial cards report one through vendor commands
 *                          (CMD56), which differ per maker.
 */
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float dts_c;  /* NaN: not readable */
    float adc_c;  /* NaN: not readable */
    float vref_v; /* ADC reference (VREF+), NaN: not readable */
} h7_sensor_readings_t;

/* Pure (host-tested): ADC3 temperature and VREF+ from 12-bit readings and the
 * factory values. The calibration words may be 12- or 16-bit; the larger of
 * them tells. Returns false when the values make no sense. */
bool h7_sensors_adc_calc(uint16_t ts_cal1, uint16_t ts_cal2, uint16_t vrefint_cal, uint32_t ts_raw12,
                         uint32_t vrefint_raw12, float *temp_c, float *vref_v);

#if !defined(H7_SENSORS_HOST_TEST)
/* After the scheduler started (uses HAL_Delay). */
void h7_sensors_init(void);
void h7_sensors_read(h7_sensor_readings_t *out);
#endif
