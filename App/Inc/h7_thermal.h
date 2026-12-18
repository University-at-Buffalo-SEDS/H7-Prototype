#pragma once
/*
 * Thermal protection: the CPU runs as fast as the temperature allows. The
 * STM32H735xxx6 is rated for a junction temperature of 125 °C (datasheet,
 * grade 6). The digital temperature sensor (DTS) is read every
 * H7_THERMAL_PERIOD_MS and the speed moves one step at a time:
 *
 *   step 0  CPU 520 MHz
 *   step 1  CPU 260 MHz. The buses and every peripheral keep their clocks
 *           (D1CPRE /2 and HPRE /1 in place of /1 and /2), so the ADC, DAC, SD,
 *           USB, CAN, timers and the HyperBus memories run on unchanged.
 *   step 2+ CPU 260 MHz, and the CPU also sleeps (WFI) a share of every
 *           H7_THERMAL_IDLE_PERIOD_MS: 1/4, 2/4, 3/4. Interrupts and DMA go on
 *           during the sleep, so capture keeps its samples; threads get less time.
 *
 * The limit is H7_THERMAL_LIMIT_C (100 °C): hotter wears the H7 out much faster
 * and can lead to thermal runaway. Slowing starts before it:
 *   >= H7_THERMAL_HOT_C (90)    one step slower, at most every H7_THERMAL_DOWN_HOLD_MS
 *   >= H7_THERMAL_LIMIT_C (100) one step slower at every reading
 *   <= H7_THERMAL_COOL_C (85)   one step faster, at most every H7_THERMAL_UP_HOLD_MS
 *   in between                  stays
 * So it settles at the fastest step that keeps the chip below the limit.
 *
 * H7_THERMAL_CRITICAL_C (115) is an emergency: the ADC capture and the DAC stop,
 * a SEDSnet GENERIC_ERROR goes to the ground station, and the chip powers down
 * (Standby). The independent watchdog is started first if nothing started it
 * yet, and keeps running in Standby (option byte FZ_IWDG_SDBY is left alone),
 * so it restarts the board after about 4 s. A
 * backup register remembers the shutdown: the next start powers down again at
 * once while the chip is still at or above H7_THERMAL_RESTART_C, and otherwise
 * reports it in H7_SENSORS.
 *
 * The control reads the hotter of the two on-chip sensors (DTS and ADC3). If
 * neither can be read H7_THERMAL_BAD_READS_MAX times in a row, that counts as
 * hot (never as critical). Critical needs the DTS at or above the limit, or
 * two readings in a row there: one noisy ADC3 sample only slows the chip. The first reading after start is not held back: the
 * bootloader may hand over a chip that is already hot.
 */
#include <stdbool.h>
#include <stdint.h>

#define H7_THERMAL_PERIOD_MS 250u
#define H7_THERMAL_HOT_C 90.0f
#define H7_THERMAL_LIMIT_C 100.0f
#define H7_THERMAL_COOL_C 85.0f
#define H7_THERMAL_CRITICAL_C 115.0f
#define H7_THERMAL_RESTART_C 105.0f
#define H7_THERMAL_DOWN_HOLD_MS 1000u
#define H7_THERMAL_UP_HOLD_MS 3000u
#define H7_THERMAL_BAD_READS_MAX 4u
#define H7_THERMAL_STEPS 5u /* 0 = fastest, H7_THERMAL_STEPS - 1 = slowest */
#define H7_THERMAL_IDLE_PERIOD_MS 4u

typedef struct {
    uint8_t step;
    bool critical;          /* the last reading confirmed H7_THERMAL_CRITICAL_C */
    bool over_critical;     /* the reading before was at or above it */
    float max_c;            /* hottest reading since start, NaN before the first */
    uint32_t bad_reads;
    uint32_t last_change_ms;
    bool started;           /* the first reading may change the step at once */
} h7_thermal_state_t;

/* Pure policy (host-tested): the step after one reading taken at now_ms.
 * temp_c is the hotter sensor, dts_c the DTS alone; NaN = could not be read.
 * Sets state->critical when the critical limit is confirmed: by the DTS, or by
 * a second reading in a row. An unconfirmed one counts as the limit. */
uint8_t h7_thermal_decide(h7_thermal_state_t *state, float temp_c, float dts_c, uint32_t now_ms);

/* What the start-up check does (host-tested). marker: BKP30R holds "THOT";
 * dts_ok/dts_c: the DTS reading. */
typedef enum { H7_THERMAL_RESTART_NONE, H7_THERMAL_RESTART_REPORT, H7_THERMAL_RESTART_POWER_DOWN } h7_thermal_restart_t;
h7_thermal_restart_t h7_thermal_restart_action(bool marker, bool dts_ok, float dts_c);

/* The CPU clock divider (1 or 2) and the sleep share in quarters for a step. */
uint32_t h7_thermal_cpu_divider(uint8_t step);
uint32_t h7_thermal_idle_quarters(uint8_t step);

#if !defined(H7_THERMAL_HOST_TEST)
#include "tx_api.h"
#include "h7_sensors.h"
/* Before the scheduler, once the DTS runs: powers down again at once after a
 * thermal shutdown if the chip has not cooled to H7_THERMAL_RESTART_C. */
void h7_thermal_boot_check(void);
/* Firmware: the sleep thread. Once, from the ThreadX set-up. */
UINT h7_thermal_threadx_init(TX_BYTE_POOL *byte_pool);
/* From the service thread every H7_THERMAL_PERIOD_MS. Does not return when it
 * powers down. */
void h7_thermal_poll(const h7_sensor_readings_t *r, uint32_t now_ms);
uint8_t h7_thermal_step(void);
/* H7_SENSORS payload (docs/protocol.md). */
#define H7_SENSORS_WIRE_SIZE 32u
void h7_thermal_encode_sensors(const h7_sensor_readings_t *r, uint8_t out[H7_SENSORS_WIRE_SIZE]);
/* The CPU clock now, in Hz. */
uint32_t h7_cpu_hz(void);
#endif
