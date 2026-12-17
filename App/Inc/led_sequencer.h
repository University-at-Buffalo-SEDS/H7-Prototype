#pragma once
/* LED sequencing logic (pure C, no HAL), unit tested on the host
 * (tests/test_app_leds.py). Wire layouts: docs/protocol.md H7_LED_COMMAND /
 * H7_LED_STATE.
 *
 * Semantics:
 *  - SET: leaves sequence/pattern playback, changes the masked LEDs of the
 *    static state (bits outside LED1..9 are ignored).
 *  - PLAY_SEQUENCE: shows steps[i].led_bits for steps[i].duration_ms each;
 *    one pass over all steps is one loop; repeat = number of loops (0 = forever).
 *  - PLAY_PATTERN: built-in patterns, one frame per period_ms (0 -> 200 ms);
 *    one loop = one full pattern cycle; repeat as above.
 *  - STOP, or a finished sequence/pattern: back to static mode, LEDs show the
 *    static state (the last SET), loops_done keeps the final count.
 *  - COLOUR: like SET, but with a level 0..255 for the red, green and blue LEDs
 *    in the mask.
 *  - BRIGHTNESS: values = 0..100 percent for everything that is shown; fading
 *    patterns stay at or below it. Playback goes on. 100 after a reset.
 * Timing is drift free (each step starts exactly where the previous ended);
 * if the service falls more than one step behind it resynchronises. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LEDSEQ_VERSION 1u
#define LEDSEQ_LED_COUNT 9u
#define LEDSEQ_LED_MASK 0x01FFu
#define LEDSEQ_MAX_STEPS 64u
#define LEDSEQ_HEADER_SIZE 12u
#define LEDSEQ_STATE_SIZE 12u
#define LEDSEQ_DEFAULT_PERIOD_MS 200u
#define LEDSEQ_DEFAULT_FADE_MS 2000u /* the patterns that fade */

#define LEDSEQ_OP_SET 0u
#define LEDSEQ_OP_PLAY_SEQUENCE 1u
#define LEDSEQ_OP_PLAY_PATTERN 2u
#define LEDSEQ_OP_STOP 3u
#define LEDSEQ_OP_BRIGHTNESS 4u
#define LEDSEQ_OP_COLOUR 5u

#define LEDSEQ_MODE_STATIC 0u
#define LEDSEQ_MODE_SEQUENCE 1u
#define LEDSEQ_MODE_PATTERN 2u

#define LEDSEQ_PATTERN_CHASE 0u
#define LEDSEQ_PATTERN_BLINK_ALL 1u
#define LEDSEQ_PATTERN_RGB_CYCLE 2u
#define LEDSEQ_PATTERN_HEARTBEAT 3u
#define LEDSEQ_PATTERN_BINARY_COUNTER 4u
#define LEDSEQ_PATTERN_BREATHE 5u /* one step = one colour fading up and down */
#define LEDSEQ_PATTERN_UNICORN 6u /* "unicorn vomit": one step = a sixth of the colour wheel */
#define LEDSEQ_PATTERN_COUNT 7u
#define LEDSEQ_DUTY_FULL 255u

#define LEDSEQ_ERR_LENGTH (-1)
#define LEDSEQ_ERR_VERSION (-2)
#define LEDSEQ_ERR_RANGE (-3)

typedef struct {
    uint16_t led_bits;
    uint16_t duration_ms;
} ledseq_step_t;

typedef struct {
    uint8_t op;
    uint16_t mask;
    uint16_t values;
    uint8_t pattern_id;
    uint8_t repeat;
    uint8_t rgb[3];
    uint16_t step_count;
    uint16_t period_ms;
    ledseq_step_t steps[LEDSEQ_MAX_STEPS];
} ledseq_command_t;

typedef struct {
    uint8_t mode;
    uint8_t pattern_id;
    uint8_t brightness;   /* percent */
    uint16_t led_bits;    /* currently displayed */
    uint16_t static_bits; /* static state (SET, COLOUR) */
    uint8_t level[LEDSEQ_LED_COUNT]; /* static state: 0..255 per LED */
    uint16_t step_index;
    uint32_t loops_done;
    uint8_t repeat;
    uint16_t step_count;
    uint16_t period_ms;
    uint32_t step_start_ms;
    ledseq_step_t steps[LEDSEQ_MAX_STEPS];
} ledseq_t;

/* 0 or LEDSEQ_ERR_*. Length must be exactly 12 + 4 * step_count. */
int ledseq_decode_command(const uint8_t *payload, size_t len, ledseq_command_t *out);

void ledseq_init(ledseq_t *s);
void ledseq_apply(ledseq_t *s, const ledseq_command_t *cmd, uint32_t now_ms);
/* Static set from the application (same as a SET command). */
void ledseq_set(ledseq_t *s, uint16_t mask, uint16_t values);
/* Advance playback; returns the bits to display. */
uint16_t ledseq_tick(ledseq_t *s, uint32_t now_ms);
/* True while a pattern that fades plays, the LEDs are dimmed or show a mixed colour: then duty[] (0..LEDSEQ_DUTY_FULL per
 * LED) is what to show instead of the bits. Call after ledseq_tick(). */
bool ledseq_duty(const ledseq_t *s, uint32_t now_ms, uint8_t duty[LEDSEQ_LED_COUNT]);
void ledseq_encode_state(const ledseq_t *s, uint8_t out[LEDSEQ_STATE_SIZE]);

/* Built-in pattern frame i (mod cycle) and frames per cycle. */
uint16_t ledseq_pattern_frame(uint8_t pattern_id, uint32_t frame);
uint16_t ledseq_pattern_cycle(uint8_t pattern_id);
