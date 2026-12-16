#include "hwt_pure.h"

#include <string.h>

uint32_t hwt_pattern(uint32_t addr)
{
    uint32_t x = addr * 0x9E3779B1u; /* odd multiplier and xorshift: both invertible */
    x ^= x >> 15;
    return x * 0x85EBCA77u;
}

void hwt_fault_note(hwt_fault_t *f, uint32_t addr, uint32_t expected, uint32_t got)
{
    if (f->errors == 0u) {
        f->first_addr = addr;
        f->first_expected = expected;
        f->first_got = got;
    }
    if (f->errors != UINT32_MAX) f->errors++;
    f->bad_bits |= expected ^ got;
}

uint8_t hwt_fault_dq_lines(const hwt_fault_t *f)
{
    const uint32_t b = f->bad_bits;
    return (uint8_t)(b | (b >> 8) | (b >> 16) | (b >> 24));
}

uint8_t hwt_breath(uint32_t ms, uint32_t period_ms)
{
    const uint32_t half = period_ms / 2u;
    if (half == 0u) return 0u;
    const uint32_t t = ms % period_ms;
    uint32_t x = (t < half ? t : period_ms - t) * 256u / half; /* 0..256 triangle */
    if (x > 256u) x = 256u;
    return (uint8_t)(x * x * HWT_LED_FULL / 65536u);
}

static void fill(uint8_t duty[HWT_LED_COUNT], uint8_t r, uint8_t g, uint8_t b)
{
    for (unsigned i = 0; i < HWT_LED_COUNT; i += 3u) {
        duty[i] = r;
        duty[i + 1u] = g;
        duty[i + 2u] = b;
    }
}

void hwt_led_effect(hwt_led_mode_t mode, uint32_t ms, uint8_t duty[HWT_LED_COUNT])
{
    const uint8_t b = hwt_breath(ms, HWT_BREATH_MS);
    switch (mode) {
    case HWT_LED_RUNNING: fill(duty, 0u, 0u, b); break;
    case HWT_LED_PASS: fill(duty, 0u, b, 0u); break;
    case HWT_LED_FAIL: fill(duty, (ms / 125u) % 2u ? 0u : HWT_LED_FULL, 0u, 0u); break;
    case HWT_LED_INCOMPLETE: fill(duty, b, (uint8_t)(b / 3u), 0u); break;
    case HWT_LED_RGB_BREATH: {
        const uint32_t colour = (ms / HWT_BREATH_MS) % 4u;
        fill(duty, colour == 0u || colour == 3u ? b : 0u, colour == 1u || colour == 3u ? b : 0u,
             colour >= 2u ? b : 0u);
        break;
    }
    case HWT_LED_MANUAL:
    default: break;
    }
}

const char *hwt_result_name(uint8_t result)
{
    switch (result) {
    case HWT_PASS: return "PASS";
    case HWT_FAIL: return "FAIL";
    case HWT_SKIP: return "SKIP";
    case HWT_HUNG: return "FAIL (hung, watchdog reset)";
    case HWT_RUNNING: return "RUNNING";
    default: return "NOT RUN";
    }
}

const char *hwt_verdict(const uint8_t *results, size_t count)
{
    bool incomplete = count == 0u;
    for (size_t i = 0; i < count; ++i) {
        if (results[i] == HWT_FAIL || results[i] == HWT_HUNG) return "FAIL";
        if (results[i] != HWT_PASS) incomplete = true;
    }
    return incomplete ? "INCOMPLETE" : "PASS";
}
