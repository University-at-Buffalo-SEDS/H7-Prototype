/* LED1..LED9 driver + command handoff (see leds.h). Sequencing logic lives in
 * led_sequencer.c (pure, host tested); this file owns the GPIOs and the
 * thread-safe handoff from command producers to leds_service(). */
#include "leds.h"

#include <string.h>

#include "led_sequencer.h"
#include "main.h"

typedef struct {
    GPIO_TypeDef *port;
    uint16_t pin;
} led_pin_t;

static const led_pin_t k_led_pins[LEDS_COUNT] = {
    {LED1_GPIO_Port, LED1_Pin}, {LED2_GPIO_Port, LED2_Pin}, {LED3_GPIO_Port, LED3_Pin},
    {LED4_GPIO_Port, LED4_Pin}, {LED5_GPIO_Port, LED5_Pin}, {LED6_GPIO_Port, LED6_Pin},
    {LED7_GPIO_Port, LED7_Pin}, {LED8_GPIO_Port, LED8_Pin}, {LED9_GPIO_Port, LED9_Pin},
};

/* Owned by the service thread. */
static ledseq_t s_seq;
static uint16_t s_shown_bits;

/* Handoff (guarded by short PRIMASK critical sections: a few hundred bytes
 * copied at most, no blocking, callable from any thread). Latest command wins. */
static ledseq_command_t s_pending_cmd;
static volatile bool s_pending_valid;
static volatile uint16_t s_pending_set_mask;
static volatile uint16_t s_pending_set_values;
static uint8_t s_state_wire[LEDS_STATE_WIRE_SIZE];

static inline uint32_t irq_save(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    return primask;
}

static inline void irq_restore(uint32_t primask)
{
    __set_PRIMASK(primask);
}

/* Active-high (2N7002 low-side switches). BSRR writes are atomic. */
static void write_leds(uint16_t bits, uint16_t changed)
{
    for (unsigned i = 0; i < LEDS_COUNT; ++i) {
        if ((changed & (1u << i)) == 0u) continue;
        HAL_GPIO_WritePin(k_led_pins[i].port, k_led_pins[i].pin, (bits & (1u << i)) ? GPIO_PIN_SET : GPIO_PIN_RESET);
    }
}

static void publish_state(void)
{
    uint8_t wire[LEDS_STATE_WIRE_SIZE];
    ledseq_encode_state(&s_seq, wire);
    uint32_t pm = irq_save();
    memcpy(s_state_wire, wire, sizeof(wire));
    irq_restore(pm);
}

void leds_init(void)
{
    ledseq_init(&s_seq);
    s_shown_bits = 0u;
    write_leds(0u, LEDSEQ_LED_MASK);
    s_pending_valid = false;
    s_pending_set_mask = 0u;
    publish_state();
}

int leds_submit_command(const uint8_t *payload, size_t len)
{
    ledseq_command_t decoded; /* ~270 B on the caller's stack */
    int rc = ledseq_decode_command(payload, len, &decoded);
    if (rc != 0) return rc;
    uint32_t pm = irq_save();
    s_pending_cmd = decoded;
    s_pending_valid = true;
    /* A command supersedes any earlier immediate set still pending. */
    s_pending_set_mask = 0u;
    irq_restore(pm);
    return 0;
}

void leds_set(uint16_t mask, uint16_t values)
{
    mask &= LEDSEQ_LED_MASK;
    uint32_t pm = irq_save();
    s_pending_set_mask |= mask;
    s_pending_set_values = (uint16_t)((s_pending_set_values & ~mask) | (values & mask));
    irq_restore(pm);
    /* Immediate effect; the service makes it the static state next tick. */
    write_leds(values, mask);
}

void leds_service(uint32_t now_ms)
{
    static ledseq_command_t cmd;
    bool have_cmd = false;
    uint16_t set_mask, set_values;
    uint32_t pm = irq_save();
    if (s_pending_valid) {
        cmd = s_pending_cmd;
        s_pending_valid = false;
        have_cmd = true;
    }
    set_mask = s_pending_set_mask;
    set_values = s_pending_set_values;
    s_pending_set_mask = 0u;
    irq_restore(pm);

    if (have_cmd) ledseq_apply(&s_seq, &cmd, now_ms);
    if (set_mask) ledseq_set(&s_seq, set_mask, set_values);

    uint16_t bits = ledseq_tick(&s_seq, now_ms);
    /* leds_set may have driven pins directly: re-assert everything it touched. */
    uint16_t changed = (uint16_t)((bits ^ s_shown_bits) | set_mask);
    if (changed) write_leds(bits, changed);
    s_shown_bits = bits;
    publish_state();
}

void leds_encode_state(uint8_t out[LEDS_STATE_WIRE_SIZE])
{
    uint32_t pm = irq_save();
    memcpy(out, s_state_wire, LEDS_STATE_WIRE_SIZE);
    irq_restore(pm);
}
