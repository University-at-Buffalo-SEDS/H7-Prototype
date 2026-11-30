/* LED sequencing logic (see led_sequencer.h). Pure C, no HAL. */
#include "led_sequencer.h"

#include <string.h>

/* Colour planes per the LED map (LED1..3 = D2 R,G,B; LED4..6 = D11; LED7..9 = D12). */
#define RED_BITS 0x0049u   /* LED1, LED4, LED7 */
#define GREEN_BITS 0x0092u /* LED2, LED5, LED8 */
#define BLUE_BITS 0x0124u  /* LED3, LED6, LED9 */

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

int ledseq_decode_command(const uint8_t *p, size_t len, ledseq_command_t *out)
{
    if (p == NULL || len < LEDSEQ_HEADER_SIZE) return LEDSEQ_ERR_LENGTH;
    if (p[0] != LEDSEQ_VERSION) return LEDSEQ_ERR_VERSION;
    uint16_t step_count = get16(&p[8]);
    if (step_count > LEDSEQ_MAX_STEPS) return LEDSEQ_ERR_RANGE;
    if (len != LEDSEQ_HEADER_SIZE + 4u * (size_t)step_count) return LEDSEQ_ERR_LENGTH;
    ledseq_command_t c;
    memset(&c, 0, sizeof(c));
    c.op = p[1];
    c.mask = get16(&p[2]);
    c.values = get16(&p[4]);
    c.pattern_id = p[6];
    c.repeat = p[7];
    c.step_count = step_count;
    c.period_ms = get16(&p[10]);
    for (uint16_t i = 0; i < step_count; ++i) {
        c.steps[i].led_bits = (uint16_t)(get16(&p[12 + 4u * i]) & LEDSEQ_LED_MASK);
        c.steps[i].duration_ms = get16(&p[14 + 4u * i]);
    }
    switch (c.op) {
    case LEDSEQ_OP_SET:
    case LEDSEQ_OP_STOP:
        break;
    case LEDSEQ_OP_PLAY_SEQUENCE:
        if (step_count == 0u) return LEDSEQ_ERR_RANGE;
        for (uint16_t i = 0; i < step_count; ++i)
            if (c.steps[i].duration_ms == 0u) return LEDSEQ_ERR_RANGE;
        break;
    case LEDSEQ_OP_PLAY_PATTERN:
        if (c.pattern_id >= LEDSEQ_PATTERN_COUNT) return LEDSEQ_ERR_RANGE;
        if (c.period_ms == 0u) c.period_ms = LEDSEQ_DEFAULT_PERIOD_MS;
        break;
    default:
        return LEDSEQ_ERR_RANGE;
    }
    *out = c;
    return 0;
}

uint16_t ledseq_pattern_cycle(uint8_t pattern_id)
{
    switch (pattern_id) {
    case LEDSEQ_PATTERN_CHASE: return LEDSEQ_LED_COUNT;
    case LEDSEQ_PATTERN_BLINK_ALL: return 2u;
    case LEDSEQ_PATTERN_RGB_CYCLE: return 3u;
    case LEDSEQ_PATTERN_HEARTBEAT: return 8u;
    case LEDSEQ_PATTERN_BINARY_COUNTER: return (uint16_t)(LEDSEQ_LED_MASK + 1u);
    default: return 1u;
    }
}

uint16_t ledseq_pattern_frame(uint8_t pattern_id, uint32_t frame)
{
    uint32_t i = frame % ledseq_pattern_cycle(pattern_id);
    switch (pattern_id) {
    case LEDSEQ_PATTERN_CHASE: return (uint16_t)(1u << i);
    case LEDSEQ_PATTERN_BLINK_ALL: return i == 0u ? LEDSEQ_LED_MASK : 0u;
    case LEDSEQ_PATTERN_RGB_CYCLE: return i == 0u ? RED_BITS : (i == 1u ? GREEN_BITS : BLUE_BITS);
    case LEDSEQ_PATTERN_HEARTBEAT: return (i == 0u || i == 2u) ? RED_BITS : 0u; /* lub-dub, rest */
    case LEDSEQ_PATTERN_BINARY_COUNTER: return (uint16_t)(i & LEDSEQ_LED_MASK);
    default: return 0u;
    }
}

void ledseq_init(ledseq_t *s)
{
    memset(s, 0, sizeof(*s));
    s->mode = LEDSEQ_MODE_STATIC;
}

static void go_static(ledseq_t *s)
{
    s->mode = LEDSEQ_MODE_STATIC;
    s->step_index = 0u;
    s->led_bits = s->static_bits;
}

static uint16_t current_frame(const ledseq_t *s)
{
    if (s->mode == LEDSEQ_MODE_SEQUENCE) return s->steps[s->step_index].led_bits;
    if (s->mode == LEDSEQ_MODE_PATTERN) return ledseq_pattern_frame(s->pattern_id, s->step_index);
    return s->static_bits;
}

static uint32_t current_duration(const ledseq_t *s)
{
    if (s->mode == LEDSEQ_MODE_SEQUENCE) return s->steps[s->step_index].duration_ms;
    return s->period_ms ? s->period_ms : LEDSEQ_DEFAULT_PERIOD_MS;
}

void ledseq_set(ledseq_t *s, uint16_t mask, uint16_t values)
{
    mask &= LEDSEQ_LED_MASK;
    s->static_bits = (uint16_t)((s->static_bits & ~mask) | (values & mask));
    go_static(s);
}

void ledseq_apply(ledseq_t *s, const ledseq_command_t *c, uint32_t now_ms)
{
    switch (c->op) {
    case LEDSEQ_OP_SET:
        ledseq_set(s, c->mask, c->values);
        break;
    case LEDSEQ_OP_STOP:
        go_static(s);
        break;
    case LEDSEQ_OP_PLAY_SEQUENCE:
        s->mode = LEDSEQ_MODE_SEQUENCE;
        s->step_count = c->step_count;
        memcpy(s->steps, c->steps, sizeof(ledseq_step_t) * c->step_count);
        s->repeat = c->repeat;
        s->loops_done = 0u;
        s->step_index = 0u;
        s->step_start_ms = now_ms;
        s->led_bits = current_frame(s);
        break;
    case LEDSEQ_OP_PLAY_PATTERN:
        s->mode = LEDSEQ_MODE_PATTERN;
        s->pattern_id = c->pattern_id;
        s->period_ms = c->period_ms ? c->period_ms : LEDSEQ_DEFAULT_PERIOD_MS;
        s->step_count = ledseq_pattern_cycle(c->pattern_id);
        s->repeat = c->repeat;
        s->loops_done = 0u;
        s->step_index = 0u;
        s->step_start_ms = now_ms;
        s->led_bits = current_frame(s);
        break;
    default:
        break;
    }
}

uint16_t ledseq_tick(ledseq_t *s, uint32_t now_ms)
{
    if (s->mode == LEDSEQ_MODE_STATIC) {
        s->led_bits = s->static_bits;
        return s->led_bits;
    }
    /* Bounded catch-up: at most one full loop, then resynchronise to now. */
    uint32_t guard = (uint32_t)s->step_count + 1u;
    while (s->mode != LEDSEQ_MODE_STATIC) {
        uint32_t dur = current_duration(s);
        if ((uint32_t)(now_ms - s->step_start_ms) < dur) break;
        if (guard-- == 0u) {
            s->step_start_ms = now_ms;
            break;
        }
        s->step_start_ms += dur;
        s->step_index++;
        if (s->step_index >= s->step_count) {
            s->step_index = 0u;
            s->loops_done++;
            if (s->repeat != 0u && s->loops_done >= s->repeat) {
                go_static(s);
                break;
            }
        }
    }
    s->led_bits = current_frame(s);
    return s->led_bits;
}

void ledseq_encode_state(const ledseq_t *s, uint8_t out[LEDSEQ_STATE_SIZE])
{
    out[0] = LEDSEQ_VERSION;
    out[1] = s->mode;
    out[2] = s->mode == LEDSEQ_MODE_PATTERN ? s->pattern_id : 0u;
    out[3] = 0u;
    out[4] = (uint8_t)s->led_bits;
    out[5] = (uint8_t)(s->led_bits >> 8);
    out[6] = (uint8_t)s->step_index;
    out[7] = (uint8_t)(s->step_index >> 8);
    out[8] = (uint8_t)s->loops_done;
    out[9] = (uint8_t)(s->loops_done >> 8);
    out[10] = (uint8_t)(s->loops_done >> 16);
    out[11] = (uint8_t)(s->loops_done >> 24);
}
