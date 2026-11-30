/* Pure ADC capture codecs (see adc_codec.h). */
#include "adc_codec.h"

#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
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

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

float adc_codec_code_to_volts(uint16_t code, float gain, float offset_v)
{
    return ((float)code / (float)ADC_CODEC_CODE_MAX * ADC_CODEC_FULL_SCALE_V) * gain + offset_v;
}

unsigned adc_codec_popcount4(uint8_t mask)
{
    unsigned n = 0;
    for (unsigned i = 0; i < ADC_CODEC_CHANNELS; ++i) n += (mask >> i) & 1u;
    return n;
}

uint32_t adc_codec_block_max_frames(uint8_t mask)
{
    unsigned n = adc_codec_popcount4(mask);
    return n ? ADC_BLOCK_MAX_SAMPLES / n : 0u;
}

size_t adc_codec_encode_block(uint8_t *out, size_t cap, uint8_t mask, uint32_t first_frame_index,
                              uint32_t sample_rate_hz, uint32_t capture_id, const uint16_t *samples,
                              uint16_t frame_count)
{
    unsigned nch = adc_codec_popcount4(mask);
    if (nch == 0u || frame_count == 0u || (mask & 0xF0u) != 0u) return 0u;
    size_t n_samples = (size_t)frame_count * nch;
    size_t len = ADC_BLOCK_HEADER_SIZE + 2u * n_samples;
    if (len > ADC_BLOCK_MAX_SIZE || len > cap) return 0u;
    out[0] = ADC_CODEC_VERSION;
    out[1] = mask;
    put16(&out[2], frame_count);
    put32(&out[4], first_frame_index);
    put32(&out[8], sample_rate_hz);
    put32(&out[12], capture_id);
    for (size_t i = 0; i < n_samples; ++i) put16(&out[ADC_BLOCK_HEADER_SIZE + 2u * i], samples[i]);
    return len;
}

void adc_codec_encode_status(const adc_capture_status_t *st, uint8_t out[ADC_STATUS_SIZE])
{
    memset(out, 0, ADC_STATUS_SIZE);
    out[0] = ADC_CODEC_VERSION;
    out[1] = st->state;
    out[2] = st->channel_mask;
    out[3] = st->flags;
    put32(&out[4], st->capture_id);
    put32(&out[8], st->sample_rate_hz);
    put32(&out[12], st->frames_captured);
    put32(&out[16], st->frames_dropped);
    put32(&out[20], st->ring_used_kib);
    put32(&out[24], st->ring_size_kib);
    put32(&out[28], st->sd_written_kib);
    put32(&out[32], st->frames_streamed);
    put32(&out[36], st->sd_errors);
    put32(&out[40], st->file_index);
    put32(&out[44], st->elapsed_ms);
}

int adc_codec_decode_command(const uint8_t *p, size_t len, adc_capture_command_t *out)
{
    if (p == NULL || len != ADC_COMMAND_SIZE) return ADC_CODEC_ERR_LENGTH;
    if (p[0] != ADC_CODEC_VERSION) return ADC_CODEC_ERR_VERSION;
    adc_capture_command_t c;
    memset(&c, 0, sizeof(c));
    c.op = p[1];
    c.channel_mask = p[2];
    c.flags = p[3];
    c.sample_rate_hz = get32(&p[4]);
    c.duration_ms = get32(&p[8]);
    c.stream_decimation = get32(&p[12]);
    memcpy(c.label, &p[16], 16);
    c.label[16] = '\0';
    if (c.op < ADC_CAP_OP_START || c.op > ADC_CAP_OP_STATUS) return ADC_CODEC_ERR_RANGE;
    if (c.op == ADC_CAP_OP_START) {
        if ((c.channel_mask & 0xF0u) != 0u) return ADC_CODEC_ERR_RANGE;
        if ((c.flags & (uint8_t)~(ADC_CAP_FLAG_SD | ADC_CAP_FLAG_STREAM | ADC_CAP_FLAG_USE_CONFIG)) != 0u)
            return ADC_CODEC_ERR_RANGE;
        if (c.sample_rate_hz != 0u &&
            (c.sample_rate_hz < ADC_CODEC_RATE_MIN_HZ || c.sample_rate_hz > ADC_CODEC_RATE_MAX_HZ))
            return ADC_CODEC_ERR_RANGE;
    }
    *out = c;
    return 0;
}

int adc_codec_resolve_start(const adc_capture_command_t *cmd, uint8_t cfg_mask, uint8_t cfg_flags,
                            uint32_t cfg_rate_hz, adc_capture_params_t *out)
{
    adc_capture_params_t p;
    p.channel_mask = (uint8_t)((cmd->channel_mask ? cmd->channel_mask : cfg_mask) & 0x0Fu);
    if ((cmd->flags & ADC_CAP_FLAG_USE_CONFIG) != 0u) {
        p.flags = 0u;
        if (cfg_flags & 0x04u) p.flags |= ADC_CAP_FLAG_SD;
        if (cfg_flags & 0x08u) p.flags |= ADC_CAP_FLAG_STREAM;
    } else {
        p.flags = cmd->flags & (ADC_CAP_FLAG_SD | ADC_CAP_FLAG_STREAM);
    }
    p.sample_rate_hz = cmd->sample_rate_hz ? cmd->sample_rate_hz : cfg_rate_hz;
    p.duration_ms = cmd->duration_ms;
    p.stream_decimation = cmd->stream_decimation ? cmd->stream_decimation : 1u;
    if (p.channel_mask == 0u) return ADC_CODEC_ERR_RANGE;
    if (p.sample_rate_hz < ADC_CODEC_RATE_MIN_HZ || p.sample_rate_hz > ADC_CODEC_RATE_MAX_HZ)
        return ADC_CODEC_ERR_RANGE;
    *out = p;
    return 0;
}

bool adc_codec_timer_plan(uint32_t clk_hz, uint32_t rate_hz, uint32_t arr_max, uint32_t *psc, uint32_t *arr,
                          float *actual_hz)
{
    if (rate_hz == 0u || clk_hz == 0u || arr_max == 0u) return false;
    uint64_t n = ((uint64_t)clk_hz + rate_hz / 2u) / rate_hz;
    if (n < 2u) return false;
    uint64_t span = (uint64_t)arr_max + 1u;
    uint64_t div = (n + span - 1u) / span;
    if (div == 0u) div = 1u;
    if (div > 65536u) return false;
    uint64_t period = (n + div / 2u) / div;
    if (period < 1u) period = 1u;
    if (period > span) period = span;
    *psc = (uint32_t)(div - 1u);
    *arr = (uint32_t)(period - 1u);
    if (actual_hz) *actual_hz = (float)((double)clk_hz / ((double)div * (double)period));
    return true;
}

uint32_t adc_codec_dma_frames_per_half(uint32_t rate_hz, uint32_t target_irq_hz, uint32_t max_frames)
{
    if (target_irq_hz == 0u) target_irq_hz = 1u;
    uint32_t n = rate_hz / target_irq_hz;
    if (n < 1u) n = 1u;
    if (n > max_frames) n = max_frames;
    return n;
}

uint32_t adc_codec_file_header_size(uint32_t lead_bytes)
{
    uint32_t r = lead_bytes % 512u;
    return ADC_FILE_HEADER_MIN + (r ? 512u - r : 0u);
}

size_t adc_codec_encode_file_header(const adc_file_header_t *h, uint8_t *out, size_t cap)
{
    if (h->header_bytes < ADC_FILE_HEADER_MIN || h->header_bytes > ADC_FILE_HEADER_MAX || cap < h->header_bytes)
        return 0u;
    memset(out, 0, h->header_bytes);
    memcpy(out, ADC_FILE_MAGIC, 4);
    put16(&out[4], ADC_FILE_VERSION);
    put16(&out[6], h->header_bytes);
    out[8] = h->channel_mask;
    out[9] = h->frame_bytes;
    put16(&out[10], h->file_index);
    put32(&out[12], h->capture_id);
    put32(&out[16], h->sample_rate_hz);
    putf(&out[20], h->actual_rate_hz);
    put32(&out[24], h->start_uptime_ms);
    put32(&out[28], h->first_frame_index);
    for (unsigned i = 0; i < ADC_CODEC_CHANNELS; ++i) {
        putf(&out[32 + 4u * i], h->gain[i]);
        putf(&out[48 + 4u * i], h->offset_v[i]);
    }
    memcpy(&out[64], h->label, 16);
    put32(&out[80], h->flags);
    return h->header_bytes;
}

void adc_codec_file_name(char out[ADC_FILE_NAME_LEN], uint32_t capture_id, uint32_t file_index)
{
    uint32_t id = capture_id % 100000u;
    uint32_t ix = file_index % 100u;
    out[0] = 'C';
    for (int i = 5; i >= 1; --i) {
        out[i] = (char)('0' + id % 10u);
        id /= 10u;
    }
    out[6] = (char)('0' + ix / 10u);
    out[7] = (char)('0' + ix % 10u);
    memcpy(&out[8], ".BIN", 5);
}

static char up(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

bool adc_codec_parse_file_name(const char *name, uint32_t *capture_id_mod, uint32_t *file_index)
{
    if (name == NULL || strlen(name) != 12u) return false;
    if (up(name[0]) != 'C' || name[8] != '.' || up(name[9]) != 'B' || up(name[10]) != 'I' || up(name[11]) != 'N')
        return false;
    uint32_t id = 0, ix = 0;
    for (int i = 1; i <= 7; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        if (i <= 5)
            id = id * 10u + (uint32_t)(name[i] - '0');
        else
            ix = ix * 10u + (uint32_t)(name[i] - '0');
    }
    if (capture_id_mod) *capture_id_mod = id;
    if (file_index) *file_index = ix;
    return true;
}

uint64_t adc_codec_file_data_limit(uint32_t header_bytes, uint32_t frame_bytes, uint64_t max_file_bytes)
{
    if (frame_bytes == 0u || max_file_bytes <= header_bytes) return 0u;
    uint64_t room = max_file_bytes - header_bytes;
    return room - (room % frame_bytes);
}
