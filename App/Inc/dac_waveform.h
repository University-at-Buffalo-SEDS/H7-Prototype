#pragma once
/* DAC waveform maths (pure C, no HAL), unit tested on the host
 * (tests/test_app_dac.py). Wire layouts: docs/protocol.md H7_DAC_COMMAND /
 * H7_DAC_STATUS. Output range 0..3.0 V (VREF+ = REF3430) = codes 0..4095
 * (12-bit right aligned). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DACWF_VERSION 1u
#define DACWF_COMMAND_SIZE 32u
#define DACWF_STATUS_SIZE 48u
#define DACWF_FULL_SCALE_V 3.0f
#define DACWF_CODE_MAX 4095u

#define DACWF_OFF 0u
#define DACWF_DC 1u
#define DACWF_SINE 2u
#define DACWF_SQUARE 3u
#define DACWF_TRIANGLE 4u
#define DACWF_SAWTOOTH 5u

#define DACWF_MAX_TABLE 2048u
#define DACWF_MIN_TABLE 4u
#define DACWF_FREQ_MIN_HZ 0.1f
#define DACWF_FREQ_MAX_HZ 20000.0f
/* DAC update-rate ceiling (buffered output settling ~1 us). */
#define DACWF_MAX_SAMPLE_RATE_HZ 1000000u

#define DACWF_ERR_LENGTH (-1)
#define DACWF_ERR_VERSION (-2)
#define DACWF_ERR_RANGE (-3)

typedef struct {
    uint8_t channel; /* 1 or 2 */
    uint8_t waveform;
    float amplitude_v; /* peak */
    float offset_v;
    float frequency_hz;
    float duty; /* 0..1, square */
} dacwf_command_t;

/* Validates version/length/channel/waveform, finite values, amplitude >= 0,
 * duty 0..1 and (periodic waveforms) frequency in [0.1, 20000] Hz.
 * Amplitude/offset are not range limited here: samples are clamped. */
int dacwf_decode_command(const uint8_t *payload, size_t len, dacwf_command_t *out);

uint16_t dacwf_volts_to_code(float volts); /* round to nearest, clamp, NaN -> 0 */
float dacwf_code_to_volts(uint16_t code);

typedef struct {
    uint32_t table_len;
    uint32_t psc;
    uint32_t arr;
    float sample_rate_hz;
    float actual_frequency_hz;
} dacwf_plan_t;

/* Chooses a table length (<= max_table, sample rate <= max_sample_rate_hz)
 * and timer PSC/ARR (psc <= 0xFFFF, arr <= arr_max) minimising the frequency
 * error; ties keep the longer table. f = clk / ((psc+1)(arr+1) len). */
bool dacwf_plan(float frequency_hz, uint32_t timer_clk_hz, uint32_t arr_max, uint32_t max_table,
                uint32_t max_sample_rate_hz, dacwf_plan_t *out);

/* Fills len samples of one period: sine starts at offset rising; square is
 * high for round(duty*len) samples first; triangle starts at the minimum and
 * peaks at len/2; sawtooth ramps from minimum to maximum. DC/OFF fill the
 * constant level (offset / 0 V). Every sample is clamped to 0..4095. */
void dacwf_fill(const dacwf_command_t *cmd, uint16_t *table, uint32_t len);

typedef struct {
    uint8_t waveform;
    uint8_t running;
    uint16_t table_len;
    float amplitude_v;
    float offset_v;
    float actual_frequency_hz;
    float duty;
} dacwf_channel_status_t;

void dacwf_encode_status(const dacwf_channel_status_t ch[2], uint8_t out[DACWF_STATUS_SIZE]);
