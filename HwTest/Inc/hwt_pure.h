#pragma once
/* Hardware-independent parts of the hardware test firmware (no HAL), unit
 * tested on the host by tests/test_hwtest.py. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- memory faults */
typedef struct {
    uint32_t checked; /* words read and compared, good and bad */
    uint32_t errors;
    uint32_t bad_bits; /* OR of expected ^ got over every bad word */
    uint32_t first_addr, first_expected, first_got;
} hwt_fault_t;

/* Distinct for every word address (a bijection), so an address line that is
 * stuck, shorted or missing shows up as a mismatch. */
uint32_t hwt_pattern(uint32_t addr);
void hwt_fault_note(hwt_fault_t *f, uint32_t addr, uint32_t expected, uint32_t got);
/* Folds the bad bits of 32-bit words onto an 8-bit bus: bit n = DQn suspect. */
uint8_t hwt_fault_dq_lines(const hwt_fault_t *f);

/* ---- LEDs */
#define HWT_LED_COUNT 9u
#define HWT_LED_FULL 128u
typedef enum {
    HWT_LED_MANUAL = 0,  /* duties set by the caller */
    HWT_LED_RUNNING,     /* blue, slow breath */
    HWT_LED_PASS,        /* green, slow breath */
    HWT_LED_FAIL,        /* red, fast blink */
    HWT_LED_INCOMPLETE,  /* amber, slow breath: something was skipped */
    HWT_LED_UNICORN,     /* round the colour wheel for ever: hwt_unicorn() */
} hwt_led_mode_t;
#define HWT_BREATH_MS 2000u

/* 0..HWT_LED_FULL: up and down once per period, squared so it looks even. */
uint8_t hwt_breath(uint32_t ms, uint32_t period_ms);
/* Mixed colours, in the order the leds test shows them. */
#define HWT_COLOUR_COUNT 7u
const char *hwt_colour_name(unsigned colour);
/* All three LEDs in one colour. */
void hwt_colour(unsigned colour, uint8_t level, uint8_t duty[HWT_LED_COUNT]);
/* Unicorn vomit: all LEDs alike drift round the colour wheel, once per period,
 * without fading (one colour is always full on). */
#define HWT_UNICORN_MS 12000u
void hwt_unicorn(uint32_t ms, uint8_t duty[HWT_LED_COUNT]);
/* The colour of one RGB LED out of a random number. The strongest of red, green
 * and blue is full on and the weakest off: never dark, never pale. */
void hwt_random_colour(uint32_t random, uint8_t rgb[3]);
/* Duties for an automatic mode (leaves duty alone for HWT_LED_MANUAL).
 * Order LED1..LED9 = D2 R,G,B, D11 R,G,B, D12 R,G,B. */
void hwt_led_effect(hwt_led_mode_t mode, uint32_t ms, uint8_t duty[HWT_LED_COUNT]);

/* ---- results */
typedef enum {
    HWT_NOT_RUN = 0,
    HWT_RUNNING,
    HWT_PASS,
    HWT_FAIL,
    HWT_SKIP,
    HWT_HUNG, /* the watchdog reset the board during this test; counts as failed */
} hwt_result_t;
const char *hwt_result_name(uint8_t result);
/* FAIL if anything failed or hung, else INCOMPLETE if anything was skipped
 * or not run, else PASS. */
const char *hwt_verdict(const uint8_t *results, size_t count);

static inline bool hwt_within(int32_t value, int32_t target, int32_t tolerance)
{
    return value >= target - tolerance && value <= target + tolerance;
}
