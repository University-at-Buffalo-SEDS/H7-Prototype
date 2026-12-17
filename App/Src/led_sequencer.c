/* LED sequencing logic (see led_sequencer.h). Pure C, no HAL. */
#include "led_sequencer.h"

#include <string.h>

/* Colour planes per the LED map (LED1..3 = D2 R,G,B; LED4..6 = D11; LED7..9 = D12). */
#define RED_BITS 0x0049u   /* LED1, LED4, LED7 */
#define GREEN_BITS 0x0092u /* LED2, LED5, LED8 */
#define BLUE_BITS 0x0124u  /* LED3, LED6, LED9 */

/* Step colours of the fading patterns; UNICORN stops before white. */
static const uint16_t k_colours[7] = {RED_BITS, RED_BITS | GREEN_BITS, GREEN_BITS, GREEN_BITS | BLUE_BITS,
                                      BLUE_BITS, BLUE_BITS | RED_BITS, LEDSEQ_LED_MASK};

static uint16_t default_period(uint8_t pattern_id)
{
    return pattern_id == LEDSEQ_PATTERN_BREATHE || pattern_id == LEDSEQ_PATTERN_UNICORN ? LEDSEQ_DEFAULT_FADE_MS
                                                                                        : LEDSEQ_DEFAULT_PERIOD_MS;
}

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
    case LEDSEQ_OP_COLOUR:
        memcpy(c.rgb, &p[4], sizeof(c.rgb));
        break;
    case LEDSEQ_OP_BRIGHTNESS:
        if (c.values > 100u) return LEDSEQ_ERR_RANGE;
        break;
    case LEDSEQ_OP_PLAY_SEQUENCE:
        if (step_count == 0u) return LEDSEQ_ERR_RANGE;
        for (uint16_t i = 0; i < step_count; ++i)
            if (c.steps[i].duration_ms == 0u) return LEDSEQ_ERR_RANGE;
        break;
    case LEDSEQ_OP_PLAY_PATTERN:
        if (c.pattern_id >= LEDSEQ_PATTERN_COUNT) return LEDSEQ_ERR_RANGE;
        if (c.period_ms == 0u) c.period_ms = default_period(c.pattern_id);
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
    case LEDSEQ_PATTERN_BREATHE: return 7u;
    case LEDSEQ_PATTERN_UNICORN: return 6u;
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
    case LEDSEQ_PATTERN_BREATHE:
    case LEDSEQ_PATTERN_UNICORN: return k_colours[i];
    default: return 0u;
    }
}

void ledseq_init(ledseq_t *s)
{
    memset(s, 0, sizeof(*s));
    s->mode = LEDSEQ_MODE_STATIC;
    s->brightness = 100u;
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
    return s->period_ms ? s->period_ms : default_period(s->pattern_id);
}

void ledseq_set(ledseq_t *s, uint16_t mask, uint16_t values)
{
    mask &= LEDSEQ_LED_MASK;
    s->static_bits = (uint16_t)((s->static_bits & ~mask) | (values & mask));
    for (unsigned i = 0; i < LEDSEQ_LED_COUNT; ++i)
        if ((mask >> i) & 1u) s->level[i] = (values >> i) & 1u ? 255u : 0u;
    go_static(s);
}

static void set_colour(ledseq_t *s, uint16_t mask, const uint8_t rgb[3])
{
    uint16_t on = 0u;
    for (unsigned i = 0; i < LEDSEQ_LED_COUNT; ++i)
        if (rgb[i % 3u] != 0u) on |= (uint16_t)(1u << i);
    ledseq_set(s, mask, on);
    for (unsigned i = 0; i < LEDSEQ_LED_COUNT; ++i)
        if ((mask >> i) & 1u) s->level[i] = rgb[i % 3u];
}

static bool mixed_colour(const ledseq_t *s)
{
    if (s->mode != LEDSEQ_MODE_STATIC) return false;
    for (unsigned i = 0; i < LEDSEQ_LED_COUNT; ++i)
        if (s->level[i] != 0u && s->level[i] != 255u) return true;
    return false;
}

void ledseq_apply(ledseq_t *s, const ledseq_command_t *c, uint32_t now_ms)
{
    switch (c->op) {
    case LEDSEQ_OP_SET:
        ledseq_set(s, c->mask, c->values);
        break;
    case LEDSEQ_OP_COLOUR:
        set_colour(s, c->mask, c->rgb);
        break;
    case LEDSEQ_OP_STOP:
        go_static(s);
        break;
    case LEDSEQ_OP_BRIGHTNESS:
        s->brightness = (uint8_t)c->values;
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
        s->period_ms = c->period_ms ? c->period_ms : default_period(c->pattern_id);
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

bool ledseq_duty(const ledseq_t *s, uint32_t now_ms, uint8_t duty[LEDSEQ_LED_COUNT])
{
    const uint8_t pattern = s->mode == LEDSEQ_MODE_PATTERN ? s->pattern_id : LEDSEQ_PATTERN_COUNT;
    const bool fades = pattern == LEDSEQ_PATTERN_BREATHE || pattern == LEDSEQ_PATTERN_UNICORN;
    if (!fades && s->brightness >= 100u && !mixed_colour(s)) return false;
    const uint32_t dur = fades ? current_duration(s) : 1u;
    uint32_t t = now_ms - s->step_start_ms;
    if (t > dur) t = dur;
    const uint32_t x = t * 256u / dur; /* 0..256 through the step */
    uint32_t from, to;                 /* levels of the LEDs that are only in this colour or the next */
    uint16_t next = 0u;
    if (pattern == LEDSEQ_PATTERN_BREATHE) {
        from = x < 128u ? 2u * x : 512u - 2u * x;
        to = 0u;
    } else if (pattern == LEDSEQ_PATTERN_UNICORN) {
        next = k_colours[(s->step_index + 1u) % 6u];
        from = 256u - x;
        to = x;
    } else {
        from = 256u;
        to = 0u;
    }
    for (unsigned i = 0; i < LEDSEQ_LED_COUNT; ++i) {
        const bool here = (s->led_bits >> i) & 1u, there = (next >> i) & 1u;
        uint32_t level = here && there ? 256u : here ? from : there ? to : 0u;
        if (s->mode == LEDSEQ_MODE_STATIC) level = s->level[i] + (s->level[i] >> 7); /* 255 -> 256 */
        level = level * s->brightness / 100u;
        const uint32_t d = level * level * LEDSEQ_DUTY_FULL / 65536u; /* squared: looks even */
        duty[i] = (uint8_t)(d == 0u && level != 0u && !fades ? 1u : d); /* 1 % is dim, not off */
    }
    return true;
}

void ledseq_encode_state(const ledseq_t *s, uint8_t out[LEDSEQ_STATE_SIZE])
{
    out[0] = LEDSEQ_VERSION;
    out[1] = s->mode;
    out[2] = s->mode == LEDSEQ_MODE_PATTERN ? s->pattern_id : 0u;
    out[3] = (uint8_t)(s->brightness + 1u); /* 0: firmware that cannot dim */
    out[4] = (uint8_t)s->led_bits;
    out[5] = (uint8_t)(s->led_bits >> 8);
    out[6] = (uint8_t)s->step_index;
    out[7] = (uint8_t)(s->step_index >> 8);
    out[8] = (uint8_t)s->loops_done;
    out[9] = (uint8_t)(s->loops_done >> 8);
    out[10] = (uint8_t)(s->loops_done >> 16);
    out[11] = (uint8_t)(s->loops_done >> 24);
}
