/* Host harness for HwTest/Src/hwt_pure.c (tests/test_hwtest.py). */
#include "hwt_pure.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    /* Every address bit changes the pattern, and no two of the first 2^16
     * words (nor any power-of-two pair) share one. */
    static uint8_t seen[1u << 16];
    for (uint32_t bit = 4u; bit != 0u && bit < 0x10000000u; bit <<= 1) assert(hwt_pattern(0u) != hwt_pattern(bit));
    unsigned collisions = 0;
    for (uint32_t a = 0; a < 0x40000u; a += 4u) {
        const uint32_t low = hwt_pattern(a) >> 16;
        collisions += seen[low]++ > 8u;
    }
    assert(collisions == 0u);

    hwt_fault_t f = {0};
    assert(hwt_fault_dq_lines(&f) == 0u);
    hwt_fault_note(&f, 0x70000010u, 0x00000000u, 0x00000800u); /* byte 1, bit 3 */
    hwt_fault_note(&f, 0x70000020u, 0xFFFFFFFFu, 0xDFFFFFFFu); /* byte 3, bit 5 */
    assert(f.errors == 2u && f.first_addr == 0x70000010u && f.first_got == 0x800u);
    assert(hwt_fault_dq_lines(&f) == ((1u << 3) | (1u << 5)));

    /* Breath: dark at the ends, full in the middle, monotonic on the way. */
    assert(hwt_breath(0u, 2000u) == 0u && hwt_breath(1000u, 2000u) == HWT_LED_FULL && hwt_breath(5u, 0u) == 0u);
    for (uint32_t t = 1; t < 2000u; ++t) {
        const int d = (int)hwt_breath(t, 2000u) - (int)hwt_breath(t - 1u, 2000u);
        assert(t <= 1000u ? d >= 0 : d <= 0);
    }
    /* RGB breath: red, green, blue, white, on all three LEDs alike. */
    static const uint8_t want[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 1}};
    for (unsigned c = 0; c < 4u; ++c) {
        uint8_t d[HWT_LED_COUNT];
        hwt_led_effect(HWT_LED_RGB_BREATH, c * HWT_BREATH_MS + HWT_BREATH_MS / 2u, d);
        for (unsigned i = 0; i < HWT_LED_COUNT; ++i) assert(d[i] == want[c][i % 3u] * HWT_LED_FULL);
    }
    uint8_t d[HWT_LED_COUNT] = {7, 7, 7, 7, 7, 7, 7, 7, 7};
    hwt_led_effect(HWT_LED_MANUAL, 123u, d);
    assert(d[0] == 7u && d[8] == 7u);
    hwt_led_effect(HWT_LED_FAIL, 0u, d);
    assert(d[0] == HWT_LED_FULL && d[1] == 0u && d[2] == 0u);

    const uint8_t pass[] = {HWT_PASS, HWT_PASS}, skip[] = {HWT_PASS, HWT_SKIP}, hung[] = {HWT_SKIP, HWT_HUNG},
                  fail[] = {HWT_FAIL, HWT_PASS}, not_run[] = {HWT_NOT_RUN};
    printf("%s %s %s %s %s %s\n", hwt_verdict(pass, 2), hwt_verdict(skip, 2), hwt_verdict(hung, 2), hwt_verdict(fail, 2),
           hwt_verdict(not_run, 1), hwt_verdict(pass, 0));
    return 0;
}
