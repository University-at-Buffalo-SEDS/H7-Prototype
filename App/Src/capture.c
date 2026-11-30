/* ADC1 acquisition, HyperRAM capture ring, live samples and host streaming
 * (see capture.h). SD logging lives in sd_logger.c.
 *
 * Data path
 *   TIM6 TRGO -> ADC1 4-rank scan (BUFFER1..4) -> DMA1 Stream0 circular into
 *   s_adc_dma (.dma_buffer: SRAM1/2, MPU non-cacheable, so the ISR reads it
 *   without cache maintenance). Half/full callbacks (below) run in the DMA
 *   interrupt: they refresh the latest-sample snapshot and, while a capture
 *   runs, pack the enabled channels and append whole frames to the capture
 *   ring in HyperRAM (cacheable; written by the CPU only, so no maintenance
 *   is needed for CPU readers; sd_logger.c cleans before SD DMA reads).
 *   The DMA half length follows the scan rate (~200 half-transfers/s) so the
 *   live snapshot stays fresh at low rates and the interrupt load stays low
 *   at 50 kHz.
 *
 * Threads
 *   "capture" (priority 8): commands, config changes, live H7_ADC_SAMPLES,
 *   H7_ADC_BLOCK streaming (lossy ring cursor; a slow link drops blocks and
 *   never blocks acquisition), H7_CAPTURE_STATUS, duration auto-stop.
 *   The SD logger runs in the CubeMX FileX thread (sd_logger.c) and is the
 *   ring's gating cursor when the capture has the SD flag. */
#include "capture.h"

#include <math.h>
#include <string.h>

#include "adc_codec.h"
#include "board_platform.h"
#include "capture_ring.h"
#include "h7_app.h"
#include "h7_config.h"
#include "h7_telemetry.h"
#include "main.h"

extern ADC_HandleTypeDef hadc1;
extern TIM_HandleTypeDef htim6;

extern uint8_t __capture_ring_start[];
extern uint8_t __capture_ring_end[];

#define ADC_SCAN_CHANNELS 4u
#define ADC_DMA_MAX_FRAMES_HALF 512u
#define ADC_DMA_TARGET_IRQ_HZ 200u
#define CAPTURE_MAX_FRAME_BYTES (2u * ADC_SCAN_CHANNELS)

#define CAPTURE_THREAD_STACK 6144u
#define CAPTURE_THREAD_PRIO 8u
#define CAPTURE_LOOP_MS 5u
#define CAPTURE_STATUS_RUN_MS 500u
#define CAPTURE_FLUSH_TIMEOUT_MS 120000u
#define CAPTURE_CMD_QUEUE_DEPTH 8u

#define STREAM_READ_FRAMES 256u
#define STREAM_READS_PER_LOOP 16u
#define STREAM_PARTIAL_FLUSH_MS 100u
#define STREAM_RESYNC_KEEP_MS 250u

/* ---- DMA buffer (non-cacheable SRAM1/2): 2 halves x 512 frames x 4 ch x u16 = 8 KiB */
static uint16_t s_adc_dma[2u * ADC_DMA_MAX_FRAMES_HALF * ADC_SCAN_CHANNELS]
    __attribute__((section(".dma_buffer"), aligned(32)));
/* ISR packing scratch in DTCM (fast, CPU only). */
static uint16_t s_isr_stage[ADC_DMA_MAX_FRAMES_HALF * ADC_SCAN_CHANNELS]
    __attribute__((section(".dtcm_bss"), aligned(4)));

static volatile uint32_t s_dma_frames_half;
static uint32_t s_adc_rate_hz;
static float s_adc_actual_hz;
static bool s_adc_running;

/* Latest sample snapshot (ISR writer, seqlock readers). */
static volatile uint16_t s_latest[ADC_SCAN_CHANNELS];
static volatile uint32_t s_latest_seq;
static volatile bool s_have_sample;
static volatile uint32_t s_isr_halves; /* DMA progress, for the stall watchdog */

/* Capture shared with the ISR. */
static capture_ring_t s_ring;
static volatile bool s_isr_capture;
static volatile uint8_t s_isr_mask;
static bool s_hyperram_ok;

/* Capture thread state. */
static TX_THREAD s_thread;
static TX_QUEUE s_cmd_queue;
typedef struct {
    adc_capture_command_t cmd;
    uint32_t pad;
} cmd_msg_t;
#define CMD_MSG_ULONGS ((sizeof(cmd_msg_t) + sizeof(ULONG) - 1u) / sizeof(ULONG))
static ULONG s_cmd_queue_mem[CAPTURE_CMD_QUEUE_DEPTH * CMD_MSG_ULONGS];
static volatile bool s_threads_ready;
static volatile bool s_cfg_dirty;
static h7_config_t s_cfg;

static volatile uint8_t s_state = ADC_CAP_STATE_IDLE;
static adc_capture_params_t s_params;
static volatile uint32_t s_capture_id;
static uint32_t s_next_capture_id = 1u;
static volatile uint32_t s_start_ms;
static volatile uint32_t s_elapsed_frozen_ms;
static volatile uint32_t s_frames_streamed;
static uint32_t s_stream_drops;
static uint32_t s_stop_request_ms;

/* SD session handoff. */
static adc_sd_session_t s_session;
static volatile int s_session_state = ADC_SD_SESSION_NONE;
static volatile uint32_t s_session_seq;
static volatile bool s_session_flushed;
static volatile bool s_session_flush_ok;

/* Streaming. */
static capture_ring_cursor_t s_stream_cur;
static uint16_t s_stream_rd[STREAM_READ_FRAMES * ADC_SCAN_CHANNELS];
static uint16_t s_blk[ADC_BLOCK_MAX_SAMPLES];
static uint16_t s_blk_frames;
static uint32_t s_blk_first;
static uint32_t s_blk_start_ms;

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

static uint32_t ms_to_ticks(uint32_t ms)
{
    uint32_t t = (uint32_t)(((uint64_t)ms * TX_TIMER_TICKS_PER_SECOND + 999u) / 1000u);
    return t ? t : 1u;
}

static bool hyperram_ok(void)
{
    const board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    return mb->magic == BOARD_BOOT_MAILBOX_MAGIC && mb->checksum == board_boot_mailbox_checksum(mb) &&
           (mb->flags & BOARD_BOOT_FLAG_HYPERRAM_OK) != 0u;
}

static uint32_t apb1_timer_clock_hz(void)
{
    uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
    uint32_t ppre1 = (RCC->D2CFGR & RCC_D2CFGR_D2PPRE1) >> RCC_D2CFGR_D2PPRE1_Pos;
    bool divided = (ppre1 & 0x4u) != 0u;
    bool timpre = (RCC->CFGR & RCC_CFGR_TIMPRE) != 0u;
    if (!divided) return pclk1;
    if (!timpre) return pclk1 * 2u;
    uint32_t div = 1u << ((ppre1 & 0x3u) + 1u);
    return div <= 4u ? HAL_RCC_GetHCLKFreq() : pclk1 * 4u;
}

static uint32_t ring_region_bytes(void)
{
    uintptr_t n = (uintptr_t)__capture_ring_end - (uintptr_t)__capture_ring_start;
    return n > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)n;
}

/* ------------------------------------------------------------------------ */
/* DMA interrupt side                                                         */

static void process_half(const uint16_t *buf, uint32_t frames)
{
    if (frames == 0u) return;
    const uint16_t *last = &buf[(frames - 1u) * ADC_SCAN_CHANNELS];
    s_latest_seq++;
    __DMB();
    for (unsigned c = 0; c < ADC_SCAN_CHANNELS; ++c) s_latest[c] = last[c];
    __DMB();
    s_latest_seq++;
    s_have_sample = true;
    s_isr_halves++;

    if (!s_isr_capture) return;
    uint8_t mask = s_isr_mask;
    uint32_t k = 0;
    if (mask == 0x0Fu) {
        memcpy(s_isr_stage, buf, frames * ADC_SCAN_CHANNELS * sizeof(uint16_t));
    } else {
        for (uint32_t f = 0; f < frames; ++f) {
            const uint16_t *fr = &buf[f * ADC_SCAN_CHANNELS];
            if (mask & 1u) s_isr_stage[k++] = fr[0];
            if (mask & 2u) s_isr_stage[k++] = fr[1];
            if (mask & 4u) s_isr_stage[k++] = fr[2];
            if (mask & 8u) s_isr_stage[k++] = fr[3];
        }
    }
    (void)capture_ring_write(&s_ring, s_isr_stage, frames);
}

void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef *hadc)
{
    if (hadc->Instance != ADC1) return;
    process_half(&s_adc_dma[0], s_dma_frames_half);
}

void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc)
{
    if (hadc->Instance != ADC1) return;
    uint32_t n = s_dma_frames_half;
    process_half(&s_adc_dma[n * ADC_SCAN_CHANNELS], n);
}

/* ------------------------------------------------------------------------ */
/* ADC control (capture thread)                                               */

static void adc_stop(void)
{
    __HAL_TIM_DISABLE(&htim6);
    if (s_adc_running) (void)HAL_ADC_Stop_DMA(&hadc1);
    s_adc_running = false;
}

static bool adc_start(uint32_t rate_hz)
{
    uint32_t psc, arr;
    float actual;
    adc_stop();
    if (!adc_codec_timer_plan(apb1_timer_clock_hz(), rate_hz, 0xFFFFu, &psc, &arr, &actual)) {
        h7_log("capture: no timer plan for %lu Hz", (unsigned long)rate_hz);
        return false;
    }
    uint32_t frames = adc_codec_dma_frames_per_half(rate_hz, ADC_DMA_TARGET_IRQ_HZ, ADC_DMA_MAX_FRAMES_HALF);
    s_dma_frames_half = frames;
    if (HAL_ADC_Start_DMA(&hadc1, (uint32_t *)s_adc_dma, frames * 2u * ADC_SCAN_CHANNELS) != HAL_OK) {
        h7_log("capture: ADC DMA start failed (err 0x%lx)", (unsigned long)hadc1.ErrorCode);
        return false;
    }
    TIM_TypeDef *tim = htim6.Instance;
    tim->PSC = psc;
    tim->ARR = arr;
    tim->CNT = 0u;
    tim->EGR = TIM_EGR_UG;
    tim->SR = 0u;
    __HAL_TIM_ENABLE(&htim6);
    s_adc_running = true;
    s_adc_rate_hz = rate_hz;
    s_adc_actual_hz = actual;
    return true;
}

/* ------------------------------------------------------------------------ */
/* Status                                                                     */

static void fill_status(adc_capture_status_t *st)
{
    memset(st, 0, sizeof(*st));
    uint8_t state = s_state;
    st->state = state;
    st->channel_mask = s_params.channel_mask;
    st->flags = s_params.flags;
    st->capture_id = s_capture_id;
    st->sample_rate_hz = s_params.sample_rate_hz;
    uint32_t dropped = s_ring.dropped;
    st->frames_captured = s_ring.head_frame + dropped;
    st->frames_dropped = dropped;
    st->ring_used_kib = capture_ring_gate_backlog(&s_ring) / 1024u;
    st->ring_size_kib = s_ring.size / 1024u;
    st->frames_streamed = s_frames_streamed;
    uint32_t seq = s_session_seq;
    if ((s_params.flags & ADC_CAP_FLAG_SD) != 0u)
        sd_logger_session_stats(seq, &st->sd_written_kib, &st->file_index, &st->sd_errors);
    st->elapsed_ms = (state == ADC_CAP_STATE_RUNNING) ? (h7_uptime_ms() - s_start_ms) : s_elapsed_frozen_ms;
}

void capture_encode_status(uint8_t out[CAPTURE_STATUS_WIRE_SIZE])
{
    adc_capture_status_t st;
    fill_status(&st);
    adc_codec_encode_status(&st, out);
}

uint8_t capture_state(void)
{
    return s_state;
}

static void publish_status(void)
{
    uint8_t wire[CAPTURE_STATUS_WIRE_SIZE];
    capture_encode_status(wire);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_CAPTURE_STATUS, wire, sizeof(wire));
}

static void set_state(uint8_t st)
{
    if (s_state == st) return;
    s_state = st;
    publish_status();
}

/* ------------------------------------------------------------------------ */
/* Live samples                                                               */

static bool latest_codes(uint16_t out[ADC_SCAN_CHANNELS])
{
    if (!s_have_sample) return false;
    for (int tries = 0; tries < 4; ++tries) {
        uint32_t a = s_latest_seq;
        __DMB();
        for (unsigned c = 0; c < ADC_SCAN_CHANNELS; ++c) out[c] = s_latest[c];
        __DMB();
        if ((a & 1u) == 0u && a == s_latest_seq) return true;
    }
    uint32_t pm = irq_save();
    for (unsigned c = 0; c < ADC_SCAN_CHANNELS; ++c) out[c] = s_latest[c];
    irq_restore(pm);
    return true;
}

void capture_latest_volts(float out[4])
{
    uint16_t codes[ADC_SCAN_CHANNELS];
    if (!latest_codes(codes)) {
        for (unsigned c = 0; c < 4u; ++c) out[c] = NAN;
        return;
    }
    const h7_config_t *cfg = h7_config_get();
    for (unsigned c = 0; c < 4u; ++c) {
        float g = cfg ? cfg->gain[c] : 1.0f;
        float o = cfg ? cfg->offset_v[c] : 0.0f;
        out[c] = adc_codec_code_to_volts(codes[c], g, o);
    }
}

/* ------------------------------------------------------------------------ */
/* Streaming                                                                  */

static void stream_flush_block(void)
{
    if (s_blk_frames == 0u) return;
    uint8_t wire[ADC_BLOCK_MAX_SIZE];
    uint32_t d = s_params.stream_decimation ? s_params.stream_decimation : 1u;
    size_t len = adc_codec_encode_block(wire, sizeof(wire), s_params.channel_mask, s_blk_first,
                                        s_params.sample_rate_hz / d ? s_params.sample_rate_hz / d : 1u, s_capture_id,
                                        s_blk, s_blk_frames);
    if (len != 0u && h7_tel_publish_bytes(SEDS_DT_H7_ADC_BLOCK, wire, len))
        s_frames_streamed += s_blk_frames;
    else
        s_stream_drops += s_blk_frames;
    s_blk_frames = 0u;
}

static void stream_service(uint32_t now)
{
    const uint32_t nch = adc_codec_popcount4(s_params.channel_mask);
    const uint32_t max_frames = adc_codec_block_max_frames(s_params.channel_mask);
    const uint32_t d = s_params.stream_decimation ? s_params.stream_decimation : 1u;
    uint32_t keep = (uint32_t)(((uint64_t)s_params.sample_rate_hz * STREAM_RESYNC_KEEP_MS) / 1000u);
    if (keep < 1u) keep = 1u;

    for (unsigned r = 0; r < STREAM_READS_PER_LOOP; ++r) {
        uint32_t skipped = 0;
        uint32_t n = capture_ring_read_lossy(&s_ring, &s_stream_cur, s_stream_rd, STREAM_READ_FRAMES, keep, &skipped);
        if (skipped) {
            s_stream_drops += skipped;
            stream_flush_block(); /* the next block starts after a gap */
            continue;
        }
        if (n == 0u) break;
        uint32_t rf = s_stream_cur.frame;
        uint32_t contig = 0, ci = 0;
        for (uint32_t i = 0; i < n; ++i, ++rf) {
            if (i == 0u || contig == 0u) {
                ci = capture_ring_frame_index(&s_ring, rf, &contig);
            } else {
                ci++;
            }
            if (contig != UINT32_MAX) contig--;
            if (d > 1u && (ci % d) != 0u) continue;
            uint32_t di = ci / d;
            if (s_blk_frames != 0u && di != s_blk_first + s_blk_frames) stream_flush_block();
            if (s_blk_frames == 0u) {
                s_blk_first = di;
                s_blk_start_ms = now;
            }
            memcpy(&s_blk[s_blk_frames * nch], &s_stream_rd[i * nch], nch * sizeof(uint16_t));
            if (++s_blk_frames >= max_frames) stream_flush_block();
        }
        capture_ring_advance(&s_ring, &s_stream_cur, n * s_ring.frame_size, false);
    }
    if (s_blk_frames != 0u && (uint32_t)(now - s_blk_start_ms) >= STREAM_PARTIAL_FLUSH_MS) stream_flush_block();
}

/* ------------------------------------------------------------------------ */
/* Capture control (capture thread)                                           */

static void capture_start(const adc_capture_command_t *cmd)
{
    if (s_state == ADC_CAP_STATE_ERROR || !s_hyperram_ok) {
        h7_log("capture: start rejected, HyperRAM unavailable");
        set_state(ADC_CAP_STATE_ERROR);
        return;
    }
    if (s_state != ADC_CAP_STATE_IDLE) {
        h7_log("capture: start rejected, capture %lu busy", (unsigned long)s_capture_id);
        return;
    }
    adc_capture_params_t p;
    if (adc_codec_resolve_start(cmd, s_cfg.channel_mask, s_cfg.flags, s_cfg.capture_rate_hz, &p) != 0) {
        h7_log("capture: start rejected, bad parameters");
        return;
    }
    const uint32_t frame_bytes = 2u * adc_codec_popcount4(p.channel_mask);
    const uint32_t chunk = s_cfg.sd_chunk_kib * 1024u;
    uint64_t want = (uint64_t)s_cfg.ring_kib * 1024u;
    uint32_t region = ring_region_bytes();
    uint32_t bytes = want < region ? (uint32_t)want : region;

    /* Quiesce the producer before touching the ring. */
    s_isr_capture = false;
    __DMB();
    if (!capture_ring_init(&s_ring, __capture_ring_start, bytes, chunk ? chunk : 4096u, frame_bytes,
                           ADC_DMA_MAX_FRAMES_HALF * frame_bytes)) {
        h7_log("capture: ring init failed (%lu B)", (unsigned long)bytes);
        return;
    }
    if (p.sample_rate_hz != s_adc_rate_hz || !s_adc_running) {
        if (!adc_start(p.sample_rate_hz)) {
            (void)adc_start(s_cfg.capture_rate_hz);
            return;
        }
    }
    capture_ring_set_gate(&s_ring, (p.flags & ADC_CAP_FLAG_SD) != 0u);
    capture_ring_cursor_reset(&s_ring, &s_stream_cur);
    s_blk_frames = 0u;
    s_frames_streamed = 0u;
    s_stream_drops = 0u;
    s_params = p;
    s_capture_id = s_next_capture_id++;
    s_start_ms = h7_uptime_ms();
    s_elapsed_frozen_ms = 0u;

    if ((p.flags & ADC_CAP_FLAG_SD) != 0u) {
        adc_sd_session_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.seq = s_session_seq + 1u;
        ss.capture_id = s_capture_id;
        ss.channel_mask = p.channel_mask;
        ss.frame_bytes = (uint8_t)frame_bytes;
        ss.sample_rate_hz = p.sample_rate_hz;
        ss.actual_rate_hz = s_adc_actual_hz;
        ss.start_uptime_ms = s_start_ms;
        for (unsigned c = 0; c < 4u; ++c) {
            ss.gain[c] = s_cfg.gain[c];
            ss.offset_v[c] = s_cfg.offset_v[c];
        }
        memcpy(ss.label, cmd->label, sizeof(ss.label));
        ss.chunk_bytes = s_ring.size >= chunk ? chunk : s_ring.size;
        uint32_t pm = irq_save();
        s_session = ss;
        s_session_seq = ss.seq;
        s_session_flushed = false;
        s_session_state = ADC_SD_SESSION_ACTIVE;
        irq_restore(pm);
    }

    s_isr_mask = p.channel_mask;
    __DMB();
    s_isr_capture = true;
    h7_log("capture %lu: start mask 0x%x rate %lu Hz flags 0x%x ring %lu KiB dur %lu ms",
           (unsigned long)s_capture_id, p.channel_mask, (unsigned long)p.sample_rate_hz, p.flags,
           (unsigned long)(s_ring.size / 1024u), (unsigned long)p.duration_ms);
    set_state(ADC_CAP_STATE_RUNNING);
}

static void capture_finish(void)
{
    uint32_t pm = irq_save();
    s_session_state = ADC_SD_SESSION_NONE;
    irq_restore(pm);
    h7_log("capture %lu: done, %lu frames, %lu dropped, %lu streamed (%lu stream drops)",
           (unsigned long)s_capture_id, (unsigned long)(s_ring.head_frame + s_ring.dropped),
           (unsigned long)s_ring.dropped, (unsigned long)s_frames_streamed, (unsigned long)s_stream_drops);
    set_state(ADC_CAP_STATE_IDLE);
    /* Config rate may have changed while the capture held the ADC. */
    if (s_cfg.capture_rate_hz != s_adc_rate_hz) (void)adc_start(s_cfg.capture_rate_hz);
}

static void capture_stop(const char *why)
{
    if (s_state != ADC_CAP_STATE_RUNNING) return;
    s_isr_capture = false;
    __DMB();
    s_elapsed_frozen_ms = h7_uptime_ms() - s_start_ms;
    if ((s_params.flags & ADC_CAP_FLAG_STREAM) != 0u) {
        stream_service(h7_uptime_ms());
        stream_flush_block();
    }
    h7_log("capture %lu: stop (%s)", (unsigned long)s_capture_id, why);
    if ((s_params.flags & ADC_CAP_FLAG_SD) != 0u && s_session_state == ADC_SD_SESSION_ACTIVE) {
        uint32_t pm = irq_save();
        s_session_state = ADC_SD_SESSION_FLUSH;
        irq_restore(pm);
        s_stop_request_ms = h7_uptime_ms();
        set_state(ADC_CAP_STATE_STOPPING);
        return;
    }
    capture_finish();
}

static void handle_command(const adc_capture_command_t *cmd)
{
    switch (cmd->op) {
    case ADC_CAP_OP_START: capture_start(cmd); break;
    case ADC_CAP_OP_STOP: capture_stop("command"); break;
    default: break;
    }
    publish_status(); /* every command (incl. op 3) answers with a status */
}

static void config_listener(const h7_config_t *cfg)
{
    (void)cfg;
    s_cfg_dirty = true;
}

static void reload_config(void)
{
    const h7_config_t *cfg = h7_config_get();
    h7_config_t copy;
    if (cfg != NULL) {
        uint32_t pm = irq_save();
        copy = *cfg;
        irq_restore(pm);
    } else {
        h7_config_defaults(&copy);
    }
    if (h7_config_validate(&copy) != H7_CONFIG_OK) h7_config_defaults(&copy);
    s_cfg = copy;
}

static void capture_thread_entry(ULONG arg)
{
    (void)arg;
    reload_config();
    if (!adc_start(s_cfg.capture_rate_hz)) h7_log("capture: ADC start failed");
    if (!s_hyperram_ok) {
        h7_log("capture: HyperRAM not available, capture disabled (live samples only)");
        set_state(ADC_CAP_STATE_ERROR);
    } else if ((s_cfg.flags & H7_CFG_FLAG_CAPTURE_ON_BOOT) != 0u) {
        adc_capture_command_t boot;
        memset(&boot, 0, sizeof(boot));
        boot.op = ADC_CAP_OP_START;
        boot.flags = ADC_CAP_FLAG_USE_CONFIG;
        boot.stream_decimation = 1u;
        capture_start(&boot);
    }

    uint32_t next_live = h7_uptime_ms();
    uint32_t next_status = next_live;
    uint32_t wd_last_halves = s_isr_halves;
    uint32_t wd_last_ms = next_live;
    for (;;) {
        uint32_t now = h7_uptime_ms();
        if (s_cfg_dirty) {
            s_cfg_dirty = false;
            reload_config();
            if (s_state != ADC_CAP_STATE_RUNNING && s_state != ADC_CAP_STATE_STOPPING &&
                s_cfg.capture_rate_hz != s_adc_rate_hz)
                (void)adc_start(s_cfg.capture_rate_hz);
        }

        cmd_msg_t msg;
        while (tx_queue_receive(&s_cmd_queue, &msg, TX_NO_WAIT) == TX_SUCCESS) handle_command(&msg.cmd);

        if (s_state == ADC_CAP_STATE_RUNNING) {
            if (s_params.duration_ms != 0u && (uint32_t)(now - s_start_ms) >= s_params.duration_ms)
                capture_stop("duration");
            else if ((s_params.flags & ADC_CAP_FLAG_STREAM) != 0u)
                stream_service(now);
        }
        if (s_state == ADC_CAP_STATE_STOPPING) {
            bool timed_out = (uint32_t)(now - s_stop_request_ms) >= CAPTURE_FLUSH_TIMEOUT_MS;
            if (s_session_flushed || timed_out) {
                if (timed_out) h7_log("capture %lu: SD flush timed out", (unsigned long)s_capture_id);
                else if (!s_session_flush_ok) h7_log("capture %lu: SD flush incomplete", (unsigned long)s_capture_id);
                capture_finish();
            }
        }
        if ((s_state == ADC_CAP_STATE_RUNNING || s_state == ADC_CAP_STATE_STOPPING) &&
            (int32_t)(now - next_status) >= 0) {
            publish_status();
            next_status = now + CAPTURE_STATUS_RUN_MS;
        }

        if ((s_cfg.flags & H7_CFG_FLAG_LIVE_STREAM) != 0u && s_cfg.live_rate_hz > 0u) {
            uint32_t period = 1000u / s_cfg.live_rate_hz;
            if (period == 0u) period = 1u;
            if ((int32_t)(now - next_live) >= 0) {
                float v[4];
                capture_latest_volts(v);
                if (s_have_sample) (void)h7_tel_publish_f32(SEDS_DT_H7_ADC_SAMPLES, v, 4u);
                next_live += period;
                if ((int32_t)(now - next_live) >= (int32_t)period) next_live = now + period; /* resync */
            }
        } else {
            next_live = now;
        }

        /* ADC/DMA stall watchdog (DMA transfer error, lost trigger): restart. */
        if (s_adc_running) {
            uint32_t halves = s_isr_halves;
            uint32_t half_ms = (uint32_t)(((uint64_t)s_dma_frames_half * 1000u) / (s_adc_rate_hz ? s_adc_rate_hz : 1u));
            uint32_t limit = 2000u + 4u * half_ms;
            if (halves != wd_last_halves) {
                wd_last_halves = halves;
                wd_last_ms = now;
            } else if ((uint32_t)(now - wd_last_ms) > limit) {
                h7_log("capture: ADC stalled, restarting");
                (void)adc_start(s_adc_rate_hz);
                wd_last_ms = now;
            }
        }

        tx_thread_sleep(ms_to_ticks(CAPTURE_LOOP_MS));
    }
}

/* ------------------------------------------------------------------------ */
/* Public API                                                                 */

void capture_init(void)
{
    s_hyperram_ok = hyperram_ok();
    s_isr_capture = false;
    s_have_sample = false;
    memset(&s_ring, 0, sizeof(s_ring));
    s_state = s_hyperram_ok ? ADC_CAP_STATE_IDLE : ADC_CAP_STATE_ERROR;
    /* ADC must be disabled for calibration (MX_ADC1_Init leaves it so). */
    /* A failure is not fatal: config gain/offset still calibrate the volts. */
    (void)HAL_ADCEx_Calibration_Start(&hadc1, ADC_CALIB_OFFSET_LINEARITY, ADC_SINGLE_ENDED);
}

UINT capture_threadx_init(TX_BYTE_POOL *byte_pool)
{
    VOID *stack = NULL;
    UINT rc = tx_queue_create(&s_cmd_queue, "capture cmd", (UINT)CMD_MSG_ULONGS, s_cmd_queue_mem,
                              sizeof(s_cmd_queue_mem));
    if (rc != TX_SUCCESS) return rc;
    rc = tx_byte_allocate(byte_pool, &stack, CAPTURE_THREAD_STACK, TX_NO_WAIT);
    if (rc != TX_SUCCESS) return rc;
    rc = tx_thread_create(&s_thread, "capture", capture_thread_entry, 0, stack, CAPTURE_THREAD_STACK,
                          CAPTURE_THREAD_PRIO, CAPTURE_THREAD_PRIO, TX_NO_TIME_SLICE, TX_AUTO_START);
    if (rc != TX_SUCCESS) return rc;
    (void)h7_config_subscribe(config_listener);
    s_threads_ready = true;
    return TX_SUCCESS;
}

int capture_submit_command(const uint8_t *payload, size_t len)
{
    cmd_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    int rc = adc_codec_decode_command(payload, len, &msg.cmd);
    if (rc != 0) return rc;
    if (!s_threads_ready) return -5;
    if (tx_queue_send(&s_cmd_queue, &msg, TX_NO_WAIT) != TX_SUCCESS) return -6;
    return 0;
}

/* ---- SD logger handoff --------------------------------------------------- */

int capture_sd_session(adc_sd_session_t *out)
{
    uint32_t pm = irq_save();
    int st = s_session_state;
    if (st != ADC_SD_SESSION_NONE && out != NULL) *out = s_session;
    irq_restore(pm);
    return st;
}

struct capture_ring *capture_sd_ring(void)
{
    return &s_ring;
}

void capture_sd_flushed(uint32_t seq, bool ok)
{
    if (seq != s_session_seq) return;
    s_session_flush_ok = ok;
    __DMB();
    s_session_flushed = true;
}

void capture_sd_hint_next_id(uint32_t next_id)
{
    uint32_t pm = irq_save();
    if ((int32_t)(next_id - s_next_capture_id) > 0) s_next_capture_id = next_id;
    irq_restore(pm);
}
