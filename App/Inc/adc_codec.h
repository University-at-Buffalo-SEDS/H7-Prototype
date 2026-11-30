#pragma once
/* Pure encoders/decoders for the ADC capture path (no HAL/RTOS), unit tested
 * on the host (tests/test_app_capture.py). Wire layouts: docs/protocol.md
 * H7_ADC_SAMPLES / H7_ADC_BLOCK / H7_CAPTURE_COMMAND / H7_CAPTURE_STATUS.
 * Also: SD capture file naming and header (see adc_codec_encode_file_header). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ADC_CODEC_VERSION 1u
#define ADC_CODEC_CHANNELS 4u
#define ADC_CODEC_FULL_SCALE_V 3.0f
#define ADC_CODEC_CODE_MAX 65535u

#define ADC_BLOCK_HEADER_SIZE 16u
#define ADC_BLOCK_MAX_SIZE 496u
#define ADC_BLOCK_MAX_SAMPLES ((ADC_BLOCK_MAX_SIZE - ADC_BLOCK_HEADER_SIZE) / 2u) /* 240 */

#define ADC_STATUS_SIZE 48u
#define ADC_COMMAND_SIZE 32u

#define ADC_CAP_STATE_IDLE 0u
#define ADC_CAP_STATE_RUNNING 1u
#define ADC_CAP_STATE_STOPPING 2u
#define ADC_CAP_STATE_ERROR 3u

#define ADC_CAP_FLAG_SD 0x01u
#define ADC_CAP_FLAG_STREAM 0x02u
#define ADC_CAP_FLAG_USE_CONFIG 0x80u

#define ADC_CAP_OP_START 1u
#define ADC_CAP_OP_STOP 2u
#define ADC_CAP_OP_STATUS 3u

#define ADC_CODEC_RATE_MIN_HZ 1u
#define ADC_CODEC_RATE_MAX_HZ 50000u

/* Status/command error codes (negative returns). */
#define ADC_CODEC_ERR_LENGTH (-1)
#define ADC_CODEC_ERR_VERSION (-2)
#define ADC_CODEC_ERR_RANGE (-3)

/* volts = (code / 65535 * 3.0) * gain + offset */
float adc_codec_code_to_volts(uint16_t code, float gain, float offset_v);
unsigned adc_codec_popcount4(uint8_t mask);
/* Frames that fit one H7_ADC_BLOCK for this mask (0 for an empty mask). */
uint32_t adc_codec_block_max_frames(uint8_t mask);

/* Encodes an H7_ADC_BLOCK. samples: frame_count * popcount(mask) codes.
 * Returns the encoded length, or 0 if it does not fit cap / 496 bytes. */
size_t adc_codec_encode_block(uint8_t *out, size_t cap, uint8_t mask, uint32_t first_frame_index,
                              uint32_t sample_rate_hz, uint32_t capture_id, const uint16_t *samples,
                              uint16_t frame_count);

typedef struct {
    uint8_t state;
    uint8_t channel_mask;
    uint8_t flags;
    uint32_t capture_id;
    uint32_t sample_rate_hz;
    uint32_t frames_captured;
    uint32_t frames_dropped;
    uint32_t ring_used_kib;
    uint32_t ring_size_kib;
    uint32_t sd_written_kib;
    uint32_t frames_streamed;
    uint32_t sd_errors;
    uint32_t file_index;
    uint32_t elapsed_ms;
} adc_capture_status_t;

void adc_codec_encode_status(const adc_capture_status_t *st, uint8_t out[ADC_STATUS_SIZE]);

typedef struct {
    uint8_t op;
    uint8_t channel_mask;    /* raw (0 = config default) */
    uint8_t flags;           /* raw */
    uint32_t sample_rate_hz; /* raw (0 = config default) */
    uint32_t duration_ms;
    uint32_t stream_decimation;
    char label[17];
} adc_capture_command_t;

/* Validates length/version/op and value ranges. 0 or ADC_CODEC_ERR_*. */
int adc_codec_decode_command(const uint8_t *payload, size_t len, adc_capture_command_t *out);

typedef struct {
    uint8_t channel_mask;
    uint8_t flags; /* ADC_CAP_FLAG_SD | ADC_CAP_FLAG_STREAM */
    uint32_t sample_rate_hz;
    uint32_t duration_ms;
    uint32_t stream_decimation; /* >= 1 */
} adc_capture_params_t;

/* Resolves a START command against config defaults (config flags use the
 * H7_CFG_FLAG_* bit positions: b2 capture to SD, b3 stream). Returns 0 or
 * ADC_CODEC_ERR_RANGE (no channel enabled / rate out of range). */
int adc_codec_resolve_start(const adc_capture_command_t *cmd, uint8_t cfg_mask, uint8_t cfg_flags,
                            uint32_t cfg_rate_hz, adc_capture_params_t *out);

/* Timer plan: f_trgo = clk / ((psc+1)(arr+1)), psc <= 0xFFFF, arr <= arr_max.
 * Returns false if rate is 0 or unreachable. *actual_hz = achieved rate. */
bool adc_codec_timer_plan(uint32_t clk_hz, uint32_t rate_hz, uint32_t arr_max, uint32_t *psc, uint32_t *arr,
                          float *actual_hz);

/* DMA half-buffer length (frames) for a scan rate: about rate/target_irq_hz,
 * clamped to [1, max_frames], so half-transfer interrupts arrive at roughly
 * target_irq_hz (latest-sample freshness) without excessive interrupt load. */
uint32_t adc_codec_dma_frames_per_half(uint32_t rate_hz, uint32_t target_irq_hz, uint32_t max_frames);

/* ---- SD capture files ------------------------------------------------------
 * Name: 8.3 "Cnnnnnff.BIN" = 'C' + capture_id mod 100000 (5 digits) + file
 * index mod 100 (2 digits): CAP_<id>_<idx> -> e.g. capture 42 file 1 is
 * C0004201.BIN.
 *
 * Header (little-endian), followed by raw frames (u16 codes of the enabled
 * channels, ascending channel order, frame-interleaved) starting at
 * header_bytes:
 *   0  char[4] "H7CP"          4  u16 version (1)      6  u16 header_bytes
 *   8  u8 channel_mask         9  u8 frame_bytes       10 u16 file_index
 *   12 u32 capture_id          16 u32 sample_rate_hz   20 f32 actual_rate_hz
 *   24 u32 start_uptime_ms     28 u32 first_frame_index (capture frame index
 *                                     of the first frame in this file)
 *   32 f32 gain[4]             48 f32 offset_v[4]      64 char[16] label
 *   80 u32 flags (b0: frames may have gaps, see frames_dropped in status)
 *   84..header_bytes-1 zero
 * header_bytes is 512..1023, chosen so that file data written from
 * chunk-aligned ring positions lands on 512-byte sector boundaries. */
#define ADC_FILE_MAGIC "H7CP"
#define ADC_FILE_VERSION 1u
#define ADC_FILE_HEADER_MIN 512u
#define ADC_FILE_HEADER_MAX 1023u
#define ADC_FILE_NAME_LEN 13u /* "C0004201.BIN" + NUL */

typedef struct {
    uint16_t header_bytes;
    uint8_t channel_mask;
    uint8_t frame_bytes;
    uint16_t file_index;
    uint32_t capture_id;
    uint32_t sample_rate_hz;
    float actual_rate_hz;
    uint32_t start_uptime_ms;
    uint32_t first_frame_index;
    float gain[ADC_CODEC_CHANNELS];
    float offset_v[ADC_CODEC_CHANNELS];
    char label[16];
    uint32_t flags;
} adc_file_header_t;

/* Header size such that (header + lead_bytes) % 512 == 0, lead_bytes being
 * the bytes written before the next chunk-aligned ring position. */
uint32_t adc_codec_file_header_size(uint32_t lead_bytes);
/* Writes hdr->header_bytes bytes (must be <= cap). Returns bytes or 0. */
size_t adc_codec_encode_file_header(const adc_file_header_t *hdr, uint8_t *out, size_t cap);
void adc_codec_file_name(char out[ADC_FILE_NAME_LEN], uint32_t capture_id, uint32_t file_index);
/* Parses "Cnnnnnff.BIN" (case-insensitive). */
bool adc_codec_parse_file_name(const char *name, uint32_t *capture_id_mod, uint32_t *file_index);
/* Largest whole-frame data size that keeps header + data <= max_file_bytes. */
uint64_t adc_codec_file_data_limit(uint32_t header_bytes, uint32_t frame_bytes, uint64_t max_file_bytes);

/* ---- capture.c <-> sd_logger.c handoff --------------------------------------
 * Declared here (HAL-free types) because capture.h is a fixed interface.
 * Implemented in capture.c / sd_logger.c on the target; not host tested. */
struct capture_ring;

#define ADC_SD_SESSION_NONE 0
#define ADC_SD_SESSION_ACTIVE 1 /* capture running with the SD flag */
#define ADC_SD_SESSION_FLUSH 2  /* producer stopped: write the rest, close */

typedef struct {
    uint32_t seq; /* changes for every capture */
    uint32_t capture_id;
    uint8_t channel_mask;
    uint8_t frame_bytes;
    uint32_t sample_rate_hz;
    float actual_rate_hz;
    uint32_t start_uptime_ms;
    float gain[ADC_CODEC_CHANNELS];
    float offset_v[ADC_CODEC_CHANNELS];
    char label[16];
    uint32_t chunk_bytes;
} adc_sd_session_t;

/* capture.c: current SD session (returns ADC_SD_SESSION_*). */
int capture_sd_session(adc_sd_session_t *out);
struct capture_ring *capture_sd_ring(void);
/* capture.c: the SD logger finished (flushed + closed, or gave up) session seq. */
void capture_sd_flushed(uint32_t seq, bool ok);
/* capture.c: the SD logger found capture ids up to next_id - 1 on the card. */
void capture_sd_hint_next_id(uint32_t next_id);
/* sd_logger.c: per-session statistics (zero when seq is not the current one). */
void sd_logger_session_stats(uint32_t seq, uint32_t *written_kib, uint32_t *file_index, uint32_t *errors);
