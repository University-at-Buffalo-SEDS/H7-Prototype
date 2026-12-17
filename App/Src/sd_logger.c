/* SD capture logger (see capture.h): body of the CubeMX FileX thread.
 *
 * - Card detect: SD_CARD_DET (PG2) has an external pull-up and the J7 DM3CS
 *   socket's detect switch closes to GND with a card inserted, so the line
 *   reads LOW when a card is present (SD_CARD_DET_PRESENT_LEVEL). Debounced.
 * - Mount: retried every 1 s while a card is present. The CubeMX glue's
 *   init path ends in MX_SDMMC1_SD_Init() -> Error_Handler() on failure, so
 *   every call that can reach it is bracketed by h7_error_nonfatal_begin/end.
 *   The card is first probed with MX_SDMMC1_SD_Init() directly: only a card
 *   that initialises is handed to fx_media_open(), which keeps the FileX ST
 *   driver (whose is_initialized flag is private and sticky) out of its 10 s
 *   status-poll loop on absent cards, and re-initialises HAL/SDMMC for a
 *   driver instance left "initialised" by an aborted media.
 * - Data path: capture data stays in the HyperRAM ring; the logger is the
 *   ring's gating cursor and hands chunk-aligned HyperRAM addresses straight
 *   to fx_file_write() (sd_chunk_kib per write, default 256 KiB). FileX
 *   passes whole-sector writes at sector-aligned file offsets directly to the
 *   driver, whose SDMMC IDMA (an AXI master) reads the OCTOSPI2 memory-mapped
 *   HyperRAM directly. HyperRAM is cacheable (write-back), so the chunk is
 *   cleaned from the D-cache by address first (32-byte aligned range; the ST
 *   driver cleans again). Chosen over an AXI-SRAM staging copy because a
 *   256 KiB bounce buffer does not fit next to the ThreadX/USBX pools and a
 *   small one would multiply the SD command overhead; the clean is cheap and
 *   chunk boundaries never share a cache line with data the ISR is writing.
 *   The variable-length file header (512..1023 B) keeps every chunk write
 *   sector aligned in the file, also after a file split.
 * - Files: C<id mod 1e5:5 digits><file index:2 digits>.BIN (8.3; CAP_42_1
 *   -> C0004201.BIN), split below 4 GiB on whole frames. */
#include <string.h>

#include "adc_codec.h"
#include "capture.h"
#include "capture_ring.h"
#include "fx_api.h"
#include "fx_stm32_sd_driver.h"
#include "h7_app.h"
#include "h7_telemetry.h"
#include "main.h"

#ifndef TX_SEMAPHORE_ID
#define TX_SEMAPHORE_ID ((ULONG)0x53454D41)
#endif

#ifndef SD_CARD_DET_PRESENT_LEVEL
#define SD_CARD_DET_PRESENT_LEVEL GPIO_PIN_RESET
#endif

#define SD_THREAD_PRIORITY 12u
#define SD_MOUNT_RETRY_MS 1000u
#define SD_IDLE_POLL_MS 20u
#define SD_DEBOUNCE_SAMPLES 3u
#define SD_FREE_REFRESH_MS 10000u
#define SD_FLUSH_PERIOD_MS 5000u
#define SD_CHUNKS_PER_PASS 4u
/* FAT32 file size limit is 4 GiB - 1; stay 1 MiB below it. */
#define SD_FILE_MAX_BYTES 0xFFF00000ull
#define SD_MEDIA_CACHE_BYTES (16u * 512u)

extern SD_HandleTypeDef hsd1;
extern void MX_SDMMC1_SD_Init(void);

/* The CubeMX FX_MEDIA (app_filex.c). Its generated fx_media_open() follows
 * the USER CODE hook that calls sd_logger_thread_body() and is never
 * reached, so the ~9 KiB control block is reused here instead of a second one. */
extern FX_MEDIA sdio_disk;
#define s_media sdio_disk
static FX_FILE s_file;
/* FileX sector cache and header staging: AXI SRAM, 32-byte aligned (IDMA + cache maintenance). */
static uint8_t s_media_cache[SD_MEDIA_CACHE_BYTES] __attribute__((aligned(32)));
static uint8_t s_header[1024] __attribute__((aligned(32)));

static volatile bool s_card_present;
static volatile bool s_mounted;
static volatile bool s_remount_req;
static volatile uint32_t s_free_kib;

/* Session writer state (FileX thread only, stats read elsewhere). */
static uint32_t s_cur_seq;
static adc_sd_session_t s_sess;
static capture_ring_cursor_t s_cur;
static uint64_t s_sess_bytes;  /* bytes consumed from the ring this session */
static uint64_t s_file_bytes;  /* data bytes in the open file */
static uint64_t s_file_limit;  /* data bytes allowed in the open file */
static bool s_file_open;
static bool s_sess_done;
static volatile uint32_t s_stat_seq;
static volatile uint32_t s_stat_written_kib;
static volatile uint32_t s_stat_file_index;
static volatile uint32_t s_stat_errors;
static uint64_t s_written_bytes;
static uint32_t s_last_flush_ms;

static void sleep_ms(uint32_t ms)
{
    uint32_t t = (uint32_t)(((uint64_t)ms * TX_TIMER_TICKS_PER_SECOND + 999u) / 1000u);
    tx_thread_sleep(t ? t : 1u);
}

static bool card_detect_raw(void)
{
    return HAL_GPIO_ReadPin(SD_CARD_DET_GPIO_Port, SD_CARD_DET_Pin) == SD_CARD_DET_PRESENT_LEVEL;
}

bool sd_logger_card_present(void)
{
    return s_card_present;
}

bool sd_logger_mounted(void)
{
    return s_mounted;
}

uint32_t sd_logger_free_kib(void)
{
    return s_mounted ? s_free_kib : 0u;
}

void sd_logger_request_remount(void)
{
    s_remount_req = true;
}

void sd_logger_session_stats(uint32_t seq, uint32_t *written_kib, uint32_t *file_index, uint32_t *errors)
{
    bool cur = (seq == s_stat_seq);
    if (written_kib) *written_kib = cur ? s_stat_written_kib : 0u;
    if (file_index) *file_index = cur ? s_stat_file_index : 0u;
    if (errors) *errors = cur ? s_stat_errors : 0u;
}

static void clean_dcache(const void *p, uint32_t len)
{
    uintptr_t start = (uintptr_t)p & ~(uintptr_t)31u;
    uintptr_t end = ((uintptr_t)p + len + 31u) & ~(uintptr_t)31u;
    SCB_CleanDCache_by_Addr((uint32_t *)start, (int32_t)(end - start));
}

static void refresh_free(void)
{
    ULONG64 bytes = 0;
    if (fx_media_extended_space_available(&s_media, &bytes) == FX_SUCCESS) s_free_kib = (uint32_t)(bytes / 1024u);
}

/* Drop the driver's transfer semaphores left behind by an aborted media
 * (FX_DRIVER_UNINIT never ran), otherwise the next FX_DRIVER_INIT fails. */
static void reset_driver_semaphores(void)
{
    if (sd_tx_semaphore.tx_semaphore_id == TX_SEMAPHORE_ID) (void)tx_semaphore_delete(&sd_tx_semaphore);
    if (sd_rx_semaphore.tx_semaphore_id == TX_SEMAPHORE_ID) (void)tx_semaphore_delete(&sd_rx_semaphore);
}

static void scan_capture_ids(void)
{
    CHAR name[FX_MAX_LONG_NAME_LEN];
    uint32_t max_id = 0;
    bool any = false;
    UINT st = fx_directory_first_entry_find(&s_media, name);
    while (st == FX_SUCCESS) {
        uint32_t id, ix;
        if (adc_codec_parse_file_name(name, &id, &ix)) {
            if (!any || id > max_id) max_id = id;
            any = true;
        }
        st = fx_directory_next_entry_find(&s_media, name);
    }
    if (any) capture_sd_hint_next_id(max_id + 1u);
}

static bool s_bus_slow; /* 50 MHz failed with this card: stay at 25 MHz until it is taken out */
static uint32_t s_bus_khz;

static bool card_ready(void)
{
    const uint32_t start = HAL_GetTick();
    while (HAL_SD_GetCardState(&hsd1) != HAL_SD_CARD_TRANSFER)
        if (HAL_GetTick() - start > 500u) return false;
    return true;
}

/* Called by the SD driver after every MX_SDMMC1_SD_Init(), which starts the card
 * at 25 MHz: go to High Speed (50 MHz, the most without 1.8 V signalling) if the
 * card has it and 32 KiB read without a CRC error. Otherwise start it again at 25 MHz. */
uint32_t sd_logger_bus_khz(void)
{
    return s_bus_khz;
}

void sd_logger_bus_speed_up(void)
{
    static uint8_t block[4096] __attribute__((aligned(32)));
    s_bus_khz = 25000u;
    if (s_bus_slow || hsd1.State != HAL_SD_STATE_READY || !card_ready()) return;
    bool ok = HAL_SD_ConfigSpeedBusOperation(&hsd1, SDMMC_SPEED_MODE_HIGH) == HAL_OK;
    if (ok) {
        /* Flow control, as another thread may hold up this polled read. The
         * logger's own transfers use DMA and do not need it. */
        MODIFY_REG(SDMMC1->CLKCR, SDMMC_CLKCR_CLKDIV, 2u | SDMMC_CLKCR_HWFC_EN);
        for (uint32_t i = 0; ok && i < 8u; ++i)
            ok = HAL_SD_ReadBlocks(&hsd1, block, i * 8u, 8u, 500u) == HAL_OK && card_ready();
        CLEAR_BIT(SDMMC1->CLKCR, SDMMC_CLKCR_HWFC_EN);
    }
    if (ok) {
        s_bus_khz = 50000u;
        return;
    }
    s_bus_slow = true;
    (void)HAL_SD_DeInit(&hsd1);
    MX_SDMMC1_SD_Init();
}

static bool try_mount(void)
{
    h7_error_nonfatal_begin();
    MX_SDMMC1_SD_Init();
    bool failed = h7_error_nonfatal_end();
    if (failed) {
        (void)HAL_SD_DeInit(&hsd1);
        return false;
    }
    reset_driver_semaphores();
    h7_error_nonfatal_begin();
    UINT st = fx_media_open(&s_media, "H7 SD", fx_stm32_sd_driver, FX_NULL, s_media_cache, sizeof(s_media_cache));
    failed = h7_error_nonfatal_end();
    if (st != FX_SUCCESS || failed) {
        if (st == FX_SUCCESS) (void)fx_media_close(&s_media);
        h7_log("sd: mount failed (fx 0x%02x)%s", st, failed ? ", init error" : "");
        return false;
    }
    s_mounted = true;
    refresh_free();
    scan_capture_ids();
    h7_log("sd: mounted at %lu MHz, %lu KiB free", (unsigned long)(s_bus_khz / 1000u), (unsigned long)s_free_kib);
    return true;
}

/* Card gone or I/O error: forget the media without flushing (the abort may
 * spend up to the ST driver's 10 s status timeout in its pre-check). */
static void drop_media(const char *why)
{
    if (!s_mounted) return;
    h7_log("sd: unmounted (%s)", why);
    s_bus_slow = sd_logger_card_present(); /* an error with the card in place: next time slower */
    s_file_open = false;
    (void)fx_media_abort(&s_media);
    s_mounted = false;
    s_free_kib = 0u;
}

static void close_media_clean(void)
{
    if (!s_mounted) return;
    if (s_file_open) {
        (void)fx_file_close(&s_file);
        s_file_open = false;
    }
    (void)fx_media_close(&s_media);
    s_mounted = false;
    s_free_kib = 0u;
}

static void count_error(void)
{
    s_stat_errors++;
}

static void update_stats(void)
{
    s_stat_written_kib = (uint32_t)(s_written_bytes / 1024u);
}

/* Bytes from the cursor to the next chunk-aligned ring position. */
static uint32_t lead_to_chunk(void)
{
    uint32_t c = s_sess.chunk_bytes;
    return c ? (c - (s_cur.pos % c)) % c : 0u;
}

static bool open_next_file(void)
{
    /* Files start on a frame boundary: skip a partial frame left by an error. */
    uint32_t fb = s_sess.frame_bytes;
    uint32_t partial = (uint32_t)(s_sess_bytes % fb);
    if (partial != 0u) {
        uint32_t skip = fb - partial;
        if (capture_ring_available(capture_sd_ring(), &s_cur) < skip) return false;
        capture_ring_advance(capture_sd_ring(), &s_cur, skip, true);
        s_sess_bytes += skip;
    }
    char name[ADC_FILE_NAME_LEN];
    UINT st = FX_ALREADY_CREATED;
    for (unsigned tries = 0; tries < 100u && st == FX_ALREADY_CREATED; ++tries) {
        adc_codec_file_name(name, s_sess.capture_id, s_stat_file_index);
        st = fx_file_create(&s_media, name);
        if (st == FX_ALREADY_CREATED) s_stat_file_index++; /* never overwrite an existing capture */
    }
    if (st != FX_SUCCESS) {
        h7_log("sd: create %s failed (0x%02x)", name, st);
        return false;
    }
    st = fx_file_open(&s_media, &s_file, name, FX_OPEN_FOR_WRITE);
    if (st != FX_SUCCESS) {
        h7_log("sd: open %s failed (0x%02x)", name, st);
        return false;
    }
    adc_file_header_t h;
    memset(&h, 0, sizeof(h));
    h.header_bytes = (uint16_t)adc_codec_file_header_size(lead_to_chunk());
    h.channel_mask = s_sess.channel_mask;
    h.frame_bytes = (uint8_t)fb;
    h.file_index = (uint16_t)s_stat_file_index;
    h.capture_id = s_sess.capture_id;
    h.sample_rate_hz = s_sess.sample_rate_hz;
    h.actual_rate_hz = s_sess.actual_rate_hz;
    h.start_uptime_ms = s_sess.start_uptime_ms;
    h.first_frame_index = capture_ring_frame_index(capture_sd_ring(), (uint32_t)(s_sess_bytes / fb), NULL);
    memcpy(h.gain, s_sess.gain, sizeof(h.gain));
    memcpy(h.offset_v, s_sess.offset_v, sizeof(h.offset_v));
    memcpy(h.label, s_sess.label, sizeof(h.label));
    h.flags = 1u;
    size_t n = adc_codec_encode_file_header(&h, s_header, sizeof(s_header));
    st = (n != 0u) ? fx_file_write(&s_file, s_header, (ULONG)n) : FX_IO_ERROR;
    if (st != FX_SUCCESS) {
        h7_log("sd: header write failed (0x%02x)", st);
        (void)fx_file_close(&s_file);
        return false;
    }
    s_file_open = true;
    s_file_bytes = 0u;
    s_file_limit = adc_codec_file_data_limit(h.header_bytes, fb, SD_FILE_MAX_BYTES);
    h7_log("sd: capture %lu -> %s", (unsigned long)s_sess.capture_id, name);
    return true;
}

/* advance: a split, the next file gets the next index. */
static bool close_file(bool advance)
{
    if (!s_file_open) return true;
    s_file_open = false;
    UINT st = fx_file_close(&s_file);
    if (st == FX_SUCCESS) st = fx_media_flush(&s_media);
    if (advance) s_stat_file_index++;
    if (st != FX_SUCCESS) {
        count_error();
        return false;
    }
    return true;
}

/* Write up to len ring bytes (len <= one chunk, contiguous in the ring).
 * Splits the file when the limit is reached. Returns false on I/O error. */
static bool write_bytes(uint32_t len)
{
    capture_ring_t *ring = capture_sd_ring();
    while (len > 0u) {
        if (!s_file_open && !open_next_file()) return false;
        uint64_t room = s_file_limit - s_file_bytes;
        uint32_t n = len;
        if ((uint64_t)n > room) n = (uint32_t)room;
        const uint8_t *ptr = NULL;
        n = capture_ring_peek(ring, &s_cur, &ptr, n);
        if (n == 0u) {
            if (room == 0u) {
                if (!close_file(true)) return false;
                continue;
            }
            return true;
        }
        clean_dcache(ptr, n);
        UINT st = fx_file_write(&s_file, (VOID *)ptr, n);
        if (st != FX_SUCCESS) {
            h7_log("sd: write failed (0x%02x)", st);
            return false;
        }
        capture_ring_advance(ring, &s_cur, n, true);
        s_sess_bytes += n;
        s_file_bytes += n;
        s_written_bytes += n;
        len -= n;
        if (s_file_bytes >= s_file_limit && !close_file(true)) return false;
    }
    update_stats();
    return true;
}

static void begin_session(const adc_sd_session_t *ss)
{
    s_sess = *ss;
    s_cur_seq = ss->seq;
    capture_ring_cursor_reset(capture_sd_ring(), &s_cur);
    s_sess_bytes = 0u;
    s_written_bytes = 0u;
    s_file_open = false;
    s_sess_done = false;
    s_stat_written_kib = 0u;
    s_stat_file_index = 0u;
    s_stat_errors = 0u;
    s_stat_seq = ss->seq;
    s_last_flush_ms = h7_uptime_ms();
}

/* Returns true if more data is immediately pending. */
static bool service_session(void)
{
    adc_sd_session_t ss;
    int state = capture_sd_session(&ss);
    if (state == ADC_SD_SESSION_NONE) {
        if (s_file_open) (void)close_file(false);
        return false;
    }
    if (ss.seq != s_cur_seq) begin_session(&ss);
    if (s_sess_done) return false;
    capture_ring_t *ring = capture_sd_ring();
    const uint32_t chunk = s_sess.chunk_bytes;

    if (state == ADC_SD_SESSION_ACTIVE) {
        for (unsigned i = 0; i < SD_CHUNKS_PER_PASS; ++i) {
            if (capture_ring_available(ring, &s_cur) < chunk) break;
            if (!write_bytes(chunk)) {
                count_error();
                drop_media("write error");
                return false;
            }
        }
        uint32_t now = h7_uptime_ms();
        if (s_file_open && (uint32_t)(now - s_last_flush_ms) >= SD_FLUSH_PERIOD_MS) {
            /* Persist the directory entry/FAT so a power loss keeps the data. */
            s_last_flush_ms = now;
            if (fx_media_flush(&s_media) != FX_SUCCESS) count_error();
        }
        return capture_ring_available(ring, &s_cur) >= chunk;
    }

    /* FLUSH: producer stopped; write the rest and close. */
    while (capture_ring_available(ring, &s_cur) > 0u) {
        uint32_t n = capture_ring_available(ring, &s_cur);
        adc_sd_session_t now_ss;
        if (n > ring->size || capture_sd_session(&now_ss) != ADC_SD_SESSION_FLUSH || now_ss.seq != s_cur_seq) {
            /* The capture gave up on us (flush timeout) and the ring was reused. */
            count_error();
            (void)close_file(false);
            s_sess_done = true;
            return false;
        }
        if (n > chunk) n = chunk;
        if (!write_bytes(n)) {
            count_error();
            drop_media("write error");
            return false;
        }
    }
    if (!s_file_open && s_sess_bytes == 0u) (void)open_next_file(); /* empty capture: header-only file */
    bool ok = close_file(false);
    refresh_free();
    s_sess_done = true;
    h7_log("sd: capture %lu flushed, %lu KiB", (unsigned long)s_sess.capture_id,
           (unsigned long)(s_written_bytes / 1024u));
    capture_sd_flushed(s_sess.seq, ok && s_stat_errors == 0u);
    return false;
}

void sd_logger_thread_body(void)
{
    /* The HAL busy-waits while it initialises a card, for a long time when the
     * card is faulty. Run below every other thread so that this can only delay
     * the logger: the generated priority is the USB device thread's, which has
     * no time slice and would never get to start USB. */
    UINT old_priority;
    (void)tx_thread_priority_change(tx_thread_identify(), SD_THREAD_PRIORITY, &old_priority);

    uint32_t next_mount = 0u;
    uint32_t next_free = 0u;
    unsigned stable = 0u;
    bool last_raw = card_detect_raw();
    s_card_present = last_raw;

    for (;;) {
        uint32_t now = h7_uptime_ms();
        bool raw = card_detect_raw();
        if (raw == last_raw) {
            if (stable < SD_DEBOUNCE_SAMPLES) stable++;
            if (stable >= SD_DEBOUNCE_SAMPLES && s_card_present != raw) {
                s_card_present = raw;
                h7_log("sd: card %s", raw ? "inserted" : "removed");
                if (raw) next_mount = now;
            }
        } else {
            stable = 0u;
            last_raw = raw;
        }

        if (s_remount_req) {
            s_remount_req = false;
            h7_log("sd: remount requested");
            close_media_clean();
            next_mount = now;
        }

        bool busy = false;
        if (s_mounted && !s_card_present) {
            if (s_file_open) count_error();
            drop_media("card removed");
        }
        if (!s_mounted) {
            if (s_card_present && (int32_t)(now - next_mount) >= 0) {
                next_mount = now + SD_MOUNT_RETRY_MS;
                (void)try_mount();
            }
            /* Nothing can be flushed without a card: release a stopping capture. */
            adc_sd_session_t ss;
            if (capture_sd_session(&ss) == ADC_SD_SESSION_FLUSH && !s_mounted) {
                if (ss.seq != s_cur_seq) begin_session(&ss);
                if (!s_sess_done) {
                    s_sess_done = true;
                    count_error();
                    capture_sd_flushed(ss.seq, false);
                }
            }
        } else {
            busy = service_session();
            if (!s_file_open && (int32_t)(now - next_free) >= 0) {
                next_free = now + SD_FREE_REFRESH_MS;
                refresh_free();
            }
        }

        if (busy)
            tx_thread_relinquish();
        else
            sleep_ms(SD_IDLE_POLL_MS);
    }
}
