/*
 * SEDSnet over USB CDC-ACM (USBX device class on OTG_HS with the internal FS PHY).
 *
 *   RX thread:  ux_device_class_cdc_acm_read -> link deframer -> frame slots ->
 *               telemetry thread (usb_link_poll_rx, under the router lock)
 *   TX:         router TX callback / h7_log -> byte ring -> TX thread ->
 *               ux_device_class_cdc_acm_write (100 ms write timeout)
 *
 * Data is only sent while the host holds DTR (every serial library asserts
 * it on open), so an unopened port never fills the router queues.
 */
#include "usb_link.h"

#include "h7_telemetry.h"
#include "link_framing.h"
#include "stm32h7xx.h"
#include "ux_api.h"
#include "ux_device_class_cdc_acm.h"

#include <string.h>

#define RX_SLOTS 8u
#define TX_RING_BYTES (32u * 1024u)
#define RX_CHUNK 512u
#define WRITE_CHUNK 2048u
#define WRITE_TIMEOUT_TICKS 100u

typedef struct {
    uint16_t len;
    uint8_t data[LINK_MAX_PAYLOAD];
} rx_slot_t;

static UX_SLAVE_CLASS_CDC_ACM *volatile s_cdc;
static volatile bool s_dtr;
/* CPU-only buffers (the OTG core runs without DMA): keep them in DTCM. */
#define DTCM __attribute__((section(".dtcm_bss")))
static DTCM link_deframer_t s_deframer;
static DTCM rx_slot_t s_rx_slots[RX_SLOTS];
static volatile uint32_t s_rx_head; /* written by RX thread */
static volatile uint32_t s_rx_tail; /* written by telemetry thread */

static DTCM uint8_t s_tx_ring[TX_RING_BYTES];
static uint32_t s_tx_head;
static uint32_t s_tx_tail;
static TX_MUTEX s_tx_mutex;
static TX_SEMAPHORE s_tx_sem;
static TX_SEMAPHORE s_rx_ready;
static TX_THREAD s_rx_thread;
static TX_THREAD s_tx_thread;

static uint32_t s_rx_frames, s_tx_frames, s_rx_errors, s_rx_overflow, s_tx_drops;

/* ------------------------------------------------------------ CDC activation */

void usb_link_on_activate(void *cdc_instance)
{
    s_cdc = (UX_SLAVE_CLASS_CDC_ACM *)cdc_instance;
    ULONG timeout = WRITE_TIMEOUT_TICKS;
    (void)ux_device_class_cdc_acm_ioctl(s_cdc, UX_SLAVE_CLASS_CDC_ACM_IOCTL_SET_WRITE_TIMEOUT, (VOID *)timeout);
}

void usb_link_on_deactivate(void *cdc_instance)
{
    (void)cdc_instance;
    s_cdc = NULL;
    s_dtr = false;
}

void usb_link_on_line_state_change(void *cdc_instance)
{
    UX_SLAVE_CLASS_CDC_ACM_LINE_STATE_PARAMETER ls = {0};
    if (cdc_instance != NULL &&
        ux_device_class_cdc_acm_ioctl((UX_SLAVE_CLASS_CDC_ACM *)cdc_instance,
                                      UX_SLAVE_CLASS_CDC_ACM_IOCTL_GET_LINE_STATE, &ls) == UX_SUCCESS) {
        const bool was = s_dtr;
        s_dtr = ls.ux_slave_class_cdc_acm_parameter_dtr != 0u;
        if (s_dtr && !was) usb_link_host_opened_hook();
    }
}

__attribute__((weak)) void usb_link_host_opened_hook(void) {}

bool usb_link_host_connected(void)
{
    return s_cdc != NULL && s_dtr;
}

/* ------------------------------------------------------------ TX ring */

static uint32_t ring_used(void)
{
    return s_tx_head - s_tx_tail;
}

static bool ring_put(const uint8_t *hdr, size_t hdr_len, const uint8_t *data, size_t len)
{
    if (tx_mutex_get(&s_tx_mutex, TX_WAIT_FOREVER) != TX_SUCCESS) return false;
    const bool fits = TX_RING_BYTES - ring_used() >= hdr_len + len;
    if (fits) {
        for (size_t i = 0; i < hdr_len; ++i) s_tx_ring[(s_tx_head + i) % TX_RING_BYTES] = hdr[i];
        s_tx_head += (uint32_t)hdr_len;
        for (size_t i = 0; i < len; ++i) s_tx_ring[(s_tx_head + i) % TX_RING_BYTES] = data[i];
        s_tx_head += (uint32_t)len;
    }
    (void)tx_mutex_put(&s_tx_mutex);
    if (fits) (void)tx_semaphore_ceiling_put(&s_tx_sem, 1);
    return fits;
}

SedsResult usb_link_tx_send(const uint8_t *bytes, size_t len, void *user)
{
    (void)user;
    if (!usb_link_host_connected()) return SEDS_OK; /* nobody listening: drop */
    if (len == 0u || len > LINK_MAX_PAYLOAD) return SEDS_BAD_ARG;
    uint8_t hdr[LINK_HEADER_SIZE];
    link_header(hdr, LINK_FRAME_DATA, (uint16_t)len);
    if (!ring_put(hdr, sizeof(hdr), bytes, len)) {
        s_tx_drops++;
        return SEDS_IO; /* router keeps the frame and retries */
    }
    s_tx_frames++;
    return SEDS_OK;
}

void usb_link_send_text(const char *text, size_t len)
{
    if (!usb_link_host_connected() || len == 0u) return;
    if (len > 255u) len = 255u;
    uint8_t hdr[LINK_HEADER_SIZE];
    link_header(hdr, LINK_FRAME_TEXT, (uint16_t)len);
    (void)ring_put(hdr, sizeof(hdr), (const uint8_t *)text, len);
}

static VOID tx_thread_entry(ULONG arg)
{
    (void)arg;
    static DTCM uint8_t chunk[WRITE_CHUNK];
    for (;;) {
        (void)tx_semaphore_get(&s_tx_sem, 10);
        for (;;) {
            UX_SLAVE_CLASS_CDC_ACM *cdc = s_cdc;
            if (tx_mutex_get(&s_tx_mutex, TX_WAIT_FOREVER) != TX_SUCCESS) break;
            uint32_t n = ring_used();
            if (n > sizeof(chunk)) n = sizeof(chunk);
            for (uint32_t i = 0; i < n; ++i) chunk[i] = s_tx_ring[(s_tx_tail + i) % TX_RING_BYTES];
            (void)tx_mutex_put(&s_tx_mutex);
            if (n == 0u) break;
            if (cdc == NULL || !s_dtr) {
                /* Host went away: discard what is queued. */
                (void)tx_mutex_get(&s_tx_mutex, TX_WAIT_FOREVER);
                s_tx_tail = s_tx_head;
                (void)tx_mutex_put(&s_tx_mutex);
                break;
            }
            ULONG actual = 0;
            const UINT st = ux_device_class_cdc_acm_write(cdc, chunk, n, &actual);
            if (actual > n) actual = n;
            (void)tx_mutex_get(&s_tx_mutex, TX_WAIT_FOREVER);
            s_tx_tail += (st == UX_SUCCESS) ? n : actual;
            (void)tx_mutex_put(&s_tx_mutex);
            if (st != UX_SUCCESS) {
                tx_thread_sleep(5);
                break;
            }
        }
    }
}

/* ------------------------------------------------------------ RX */

static void on_frame(link_frame_kind_t kind, const uint8_t *payload, size_t len, void *user)
{
    (void)user;
    if (kind != LINK_FRAME_DATA) return; /* host text is ignored */
    const uint32_t head = s_rx_head;
    if (head - s_rx_tail >= RX_SLOTS) {
        s_rx_overflow++;
        return;
    }
    rx_slot_t *slot = &s_rx_slots[head % RX_SLOTS];
    memcpy(slot->data, payload, len);
    slot->len = (uint16_t)len;
    __DMB();
    s_rx_head = head + 1u;
    s_rx_frames++;
    (void)tx_semaphore_ceiling_put(&s_rx_ready, 1);
}

static VOID rx_thread_entry(ULONG arg)
{
    (void)arg;
    static DTCM uint8_t buf[RX_CHUNK];
    link_deframer_init(&s_deframer);
    for (;;) {
        UX_SLAVE_CLASS_CDC_ACM *cdc = s_cdc;
        if (cdc == NULL) {
            tx_thread_sleep(20);
            continue;
        }
        ULONG actual = 0;
        if (ux_device_class_cdc_acm_read(cdc, buf, sizeof(buf), &actual) != UX_SUCCESS) {
            tx_thread_sleep(5);
            link_deframer_init(&s_deframer);
            continue;
        }
        const uint32_t before = s_deframer.crc_errors;
        link_deframer_push(&s_deframer, buf, actual, on_frame, NULL);
        s_rx_errors += s_deframer.crc_errors - before;
    }
}

size_t usb_link_poll_rx(void (*deliver)(const uint8_t *frame, size_t len, void *user), void *user,
                        size_t max_frames)
{
    size_t n = 0;
    while (n < max_frames && s_rx_tail != s_rx_head) {
        __DMB();
        rx_slot_t *slot = &s_rx_slots[s_rx_tail % RX_SLOTS];
        deliver(slot->data, slot->len, user);
        s_rx_tail++;
        ++n;
    }
    return n;
}

bool usb_link_wait_rx(uint32_t ticks)
{
    return tx_semaphore_get(&s_rx_ready, ticks) == TX_SUCCESS;
}

void usb_link_get_stats(uint32_t *rx_frames, uint32_t *tx_frames, uint32_t *rx_errors)
{
    if (rx_frames) *rx_frames = s_rx_frames;
    if (tx_frames) *tx_frames = s_tx_frames;
    if (rx_errors) *rx_errors = s_rx_errors + s_rx_overflow;
}

UINT usb_link_threadx_init(TX_BYTE_POOL *pool)
{
    VOID *stack;
    UINT st = tx_mutex_create(&s_tx_mutex, "usb tx", TX_INHERIT);
    if (st == TX_SUCCESS) st = tx_semaphore_create(&s_tx_sem, "usb tx", 0);
    if (st == TX_SUCCESS) st = tx_semaphore_create(&s_rx_ready, "usb rx", 0);
    if (st == TX_SUCCESS) st = tx_byte_allocate(pool, &stack, 3072, TX_NO_WAIT);
    if (st == TX_SUCCESS)
        st = tx_thread_create(&s_rx_thread, "usb rx", rx_thread_entry, 0, stack, 3072, 7, 7,
                              TX_NO_TIME_SLICE, TX_AUTO_START);
    if (st == TX_SUCCESS) st = tx_byte_allocate(pool, &stack, 4096, TX_NO_WAIT);
    if (st == TX_SUCCESS)
        st = tx_thread_create(&s_tx_thread, "usb tx", tx_thread_entry, 0, stack, 4096, 7, 7,
                              TX_NO_TIME_SLICE, TX_AUTO_START);
    return st;
}
