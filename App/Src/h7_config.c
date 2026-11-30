#include "h7_config.h"

#include <math.h>
#include <string.h>

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put_f32(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    put_u32(p, v);
}
static float get_f32(const uint8_t *p)
{
    uint32_t v = get_u32(p);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

void h7_config_defaults(h7_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->channel_mask = 0x0Fu;
    cfg->flags = H7_CFG_FLAG_LIVE_STREAM | H7_CFG_FLAG_CAPTURE_TO_SD | H7_CFG_FLAG_CAPTURE_STREAM;
    cfg->capture_rate_hz = 1000u;
    cfg->live_rate_hz = 20u;
    for (unsigned i = 0; i < H7_ADC_CHANNELS; ++i) {
        cfg->gain[i] = 1.0f;
        cfg->offset_v[i] = 0.0f;
    }
    cfg->status_period_ms = 1000u;
    cfg->sd_chunk_kib = 256u;
    cfg->ring_kib = 32768u;
}

h7_config_status_t h7_config_validate(const h7_config_t *c)
{
    if ((c->channel_mask & 0x0Fu) == 0u || (c->channel_mask & ~0x0Fu) != 0u) return H7_CONFIG_ERR_RANGE;
    if ((c->flags & ~0x0Fu) != 0u) return H7_CONFIG_ERR_RANGE;
    if (c->capture_rate_hz < H7_CAPTURE_RATE_MIN_HZ || c->capture_rate_hz > H7_CAPTURE_RATE_MAX_HZ)
        return H7_CONFIG_ERR_RANGE;
    if (c->live_rate_hz > H7_LIVE_RATE_MAX_HZ) return H7_CONFIG_ERR_RANGE;
    for (unsigned i = 0; i < H7_ADC_CHANNELS; ++i) {
        if (!isfinite(c->gain[i]) || !isfinite(c->offset_v[i]) || fabsf(c->gain[i]) > 1000.0f ||
            fabsf(c->offset_v[i]) > 1000.0f)
            return H7_CONFIG_ERR_RANGE;
    }
    if (c->status_period_ms < H7_STATUS_PERIOD_MIN_MS || c->status_period_ms > H7_STATUS_PERIOD_MAX_MS)
        return H7_CONFIG_ERR_RANGE;
    if (c->sd_chunk_kib < H7_SD_CHUNK_MIN_KIB || c->sd_chunk_kib > H7_SD_CHUNK_MAX_KIB ||
        (c->sd_chunk_kib & (c->sd_chunk_kib - 1u)) != 0u)
        return H7_CONFIG_ERR_RANGE;
    if (c->ring_kib < H7_RING_MIN_KIB || c->ring_kib > H7_RING_MAX_KIB) return H7_CONFIG_ERR_RANGE;
    return H7_CONFIG_OK;
}

void h7_config_encode(const h7_config_t *c, uint8_t w[H7_CONFIG_WIRE_SIZE])
{
    memset(w, 0, H7_CONFIG_WIRE_SIZE);
    w[0] = H7_CONFIG_VERSION;
    w[1] = c->channel_mask;
    w[2] = c->flags;
    put_u32(w + 4, c->capture_rate_hz);
    put_u32(w + 8, c->live_rate_hz);
    for (unsigned i = 0; i < H7_ADC_CHANNELS; ++i) {
        put_f32(w + 12 + 4 * i, c->gain[i]);
        put_f32(w + 28 + 4 * i, c->offset_v[i]);
    }
    put_u32(w + 44, c->status_period_ms);
    put_u32(w + 48, c->sd_chunk_kib);
    put_u32(w + 52, c->ring_kib);
}

h7_config_status_t h7_config_decode(const uint8_t *w, size_t len, h7_config_t *out)
{
    if (w == NULL || len != H7_CONFIG_WIRE_SIZE) return H7_CONFIG_ERR_LENGTH;
    if (w[0] != H7_CONFIG_VERSION) return H7_CONFIG_ERR_VERSION;
    h7_config_t c;
    memset(&c, 0, sizeof(c));
    c.channel_mask = w[1];
    c.flags = w[2];
    c.capture_rate_hz = get_u32(w + 4);
    c.live_rate_hz = get_u32(w + 8);
    for (unsigned i = 0; i < H7_ADC_CHANNELS; ++i) {
        c.gain[i] = get_f32(w + 12 + 4 * i);
        c.offset_v[i] = get_f32(w + 28 + 4 * i);
    }
    c.status_period_ms = get_u32(w + 44);
    c.sd_chunk_kib = get_u32(w + 48);
    c.ring_kib = get_u32(w + 52);
    const h7_config_status_t st = h7_config_validate(&c);
    if (st == H7_CONFIG_OK) *out = c;
    return st;
}
