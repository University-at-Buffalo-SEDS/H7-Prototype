/* DAC waveform maths (see dac_waveform.h). Pure C, no HAL. */
#include "dac_waveform.h"

#include <math.h>
#include <string.h>

#define TWO_PI_F 6.28318530717958647692f

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float getf(const uint8_t *p)
{
    uint32_t w = get32(p);
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void putf(uint8_t *p, float f)
{
    uint32_t w;
    memcpy(&w, &f, sizeof(w));
    put32(p, w);
}

int dacwf_decode_command(const uint8_t *p, size_t len, dacwf_command_t *out)
{
    if (p == NULL || len != DACWF_COMMAND_SIZE) return DACWF_ERR_LENGTH;
    if (p[0] != DACWF_VERSION) return DACWF_ERR_VERSION;
    dacwf_command_t c;
    c.channel = p[1];
    c.waveform = p[2];
    c.amplitude_v = getf(&p[4]);
    c.offset_v = getf(&p[8]);
    c.frequency_hz = getf(&p[12]);
    c.duty = getf(&p[16]);
    if (c.channel != 1u && c.channel != 2u) return DACWF_ERR_RANGE;
    if (c.waveform > DACWF_SAWTOOTH) return DACWF_ERR_RANGE;
    if (!isfinite(c.amplitude_v) || !isfinite(c.offset_v) || !isfinite(c.frequency_hz) || !isfinite(c.duty))
        return DACWF_ERR_RANGE;
    if (c.amplitude_v < 0.0f) return DACWF_ERR_RANGE;
    if (c.waveform >= DACWF_SINE) {
        if (c.frequency_hz < DACWF_FREQ_MIN_HZ || c.frequency_hz > DACWF_FREQ_MAX_HZ) return DACWF_ERR_RANGE;
    }
    if (c.waveform == DACWF_SQUARE && (c.duty < 0.0f || c.duty > 1.0f)) return DACWF_ERR_RANGE;
    *out = c;
    return 0;
}

uint16_t dacwf_volts_to_code(float v)
{
    if (!(v > 0.0f)) return 0u; /* also NaN */
    float code = v / DACWF_FULL_SCALE_V * (float)DACWF_CODE_MAX + 0.5f;
    if (code >= (float)DACWF_CODE_MAX) return (uint16_t)DACWF_CODE_MAX;
    return (uint16_t)code;
}

float dacwf_code_to_volts(uint16_t code)
{
    return (float)code * DACWF_FULL_SCALE_V / (float)DACWF_CODE_MAX;
}

static bool split_divider(double n, uint32_t arr_max, uint32_t *psc, uint32_t *arr, double *total)
{
    if (n < 1.0) return false;
    double span = (double)arr_max + 1.0;
    double div = ceil(n / span);
    if (div < 1.0) div = 1.0;
    if (div > 65536.0) return false;
    double period = floor(n / div + 0.5);
    if (period < 1.0) period = 1.0;
    if (period > span) period = span;
    *psc = (uint32_t)div - 1u;
    *arr = (uint32_t)period - 1u;
    *total = div * period;
    return true;
}

bool dacwf_plan(float frequency_hz, uint32_t timer_clk_hz, uint32_t arr_max, uint32_t max_table,
                uint32_t max_sample_rate_hz, dacwf_plan_t *out)
{
    if (!(frequency_hz > 0.0f) || timer_clk_hz == 0u || max_table < DACWF_MIN_TABLE) return false;
    double f = frequency_hz;
    double clk = timer_clk_hz;
    double len_by_rate = floor((double)max_sample_rate_hz / f);
    uint32_t len_max = max_table;
    if (len_by_rate < (double)len_max) len_max = (uint32_t)len_by_rate;
    if (len_max < DACWF_MIN_TABLE) return false;
    uint32_t len_min = len_max / 2u;
    if (len_min < DACWF_MIN_TABLE) len_min = DACWF_MIN_TABLE;

    bool found = false;
    double best_err = 0.0;
    dacwf_plan_t best;
    memset(&best, 0, sizeof(best));
    for (uint32_t len = len_max; len >= len_min; --len) {
        uint32_t psc, arr;
        double total;
        double n = clk / (f * (double)len);
        if (!split_divider(n, arr_max, &psc, &arr, &total)) continue;
        double rate = clk / total;
        if (rate > (double)max_sample_rate_hz * 1.0001) continue;
        double actual = rate / (double)len;
        double err = fabs(actual - f);
        if (!found || err < best_err) {
            found = true;
            best_err = err;
            best.table_len = len;
            best.psc = psc;
            best.arr = arr;
            best.sample_rate_hz = (float)rate;
            best.actual_frequency_hz = (float)actual;
            if (err == 0.0) break;
        }
        if (len == 0u) break;
    }
    if (!found) return false;
    *out = best;
    return true;
}

void dacwf_fill(const dacwf_command_t *c, uint16_t *t, uint32_t len)
{
    if (len == 0u) return;
    const float lo = c->offset_v - c->amplitude_v;
    const float hi = c->offset_v + c->amplitude_v;
    switch (c->waveform) {
    case DACWF_SINE:
        for (uint32_t i = 0; i < len; ++i)
            t[i] = dacwf_volts_to_code(c->offset_v + c->amplitude_v * sinf(TWO_PI_F * (float)i / (float)len));
        break;
    case DACWF_SQUARE: {
        float d = c->duty < 0.0f ? 0.0f : (c->duty > 1.0f ? 1.0f : c->duty);
        uint32_t high = (uint32_t)(d * (float)len + 0.5f);
        if (high > len) high = len;
        uint16_t ch = dacwf_volts_to_code(hi), cl = dacwf_volts_to_code(lo);
        for (uint32_t i = 0; i < len; ++i) t[i] = i < high ? ch : cl;
        break;
    }
    case DACWF_TRIANGLE:
        for (uint32_t i = 0; i < len; ++i) {
            /* 0 at i=0, 1 at i=len/2, back to 0 */
            float x = 2.0f * (float)i / (float)len;
            float y = x <= 1.0f ? x : 2.0f - x;
            t[i] = dacwf_volts_to_code(lo + (hi - lo) * y);
        }
        break;
    case DACWF_SAWTOOTH:
        for (uint32_t i = 0; i < len; ++i) {
            float y = len > 1u ? (float)i / (float)(len - 1u) : 0.0f;
            t[i] = dacwf_volts_to_code(lo + (hi - lo) * y);
        }
        break;
    case DACWF_DC: {
        uint16_t v = dacwf_volts_to_code(c->offset_v);
        for (uint32_t i = 0; i < len; ++i) t[i] = v;
        break;
    }
    default:
        memset(t, 0, len * sizeof(uint16_t));
        break;
    }
}

void dacwf_encode_status(const dacwf_channel_status_t ch[2], uint8_t out[DACWF_STATUS_SIZE])
{
    memset(out, 0, DACWF_STATUS_SIZE);
    out[0] = DACWF_VERSION;
    for (unsigned i = 0; i < 2u; ++i) {
        uint8_t *r = &out[4u + 20u * i];
        r[0] = ch[i].waveform;
        r[1] = ch[i].running;
        r[2] = (uint8_t)ch[i].table_len;
        r[3] = (uint8_t)(ch[i].table_len >> 8);
        putf(&r[4], ch[i].amplitude_v);
        putf(&r[8], ch[i].offset_v);
        putf(&r[12], ch[i].actual_frequency_hz);
        putf(&r[16], ch[i].duty);
    }
}
