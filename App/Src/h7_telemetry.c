/*
 * SEDSnet router for the H7 Prototype: one side ("usb", USB CDC to the host
 * UI), local endpoint H7_PROTOTYPE for commands, OTA P2P service, optional
 * end-to-end encryption with the HASH-accelerated provider.
 *
 * Every router call is made with s_router_mutex held (recursive, priority
 * inheriting); the SEDSnet staticlib additionally calls telemetry_lock().
 */
#include "h7_memory_speed.h"
#include "h7_thermal.h"
#include "h7_telemetry.h"

#include "capture.h"
#include "dac_out.h"
#include "h7_app.h"
#include "h7_config.h"
#include "h7_e2e.h"
#include "leds.h"
#include "link_framing.h"
#include "ota_stream.h"
#include "rng.h"
#include "sedsnet.h"
#include "sedsnet_hw_crypto.h"
#include "stm32h7xx_hal.h"
#include "tlsf.h"
#include "tx_api.h"
#include "usb_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TELEMETRY_STACK 12288u
#define TELEMETRY_PRIORITY 6u
#define ARENA_BYTES_HYPERRAM (4u * 1024u * 1024u)
#define ARENA_BYTES_FALLBACK (32u * 1024u) /* only if HyperRAM failed */
#define H7_HOSTNAME "H7"

static SedsRouter *s_router;
static int32_t s_usb_side = -1;
static TX_MUTEX s_router_mutex;
static bool s_mutex_ready;
static TX_THREAD s_thread;
static volatile uint32_t s_publish_drops;
static volatile bool s_announce_pending;
static volatile uint32_t s_host_packets;
volatile uint32_t g_telemetry_heartbeat;

/* ------------------------------------------------------------------ allocator */

static tlsf_t s_tlsf;
static uint8_t s_fallback_arena[ARENA_BYTES_FALLBACK] __attribute__((aligned(8), section(".dtcm_bss")));
volatile uint32_t g_tlsf_failures;
volatile uint32_t g_tlsf_arena_bytes;

static void arena_init(void)
{
    if (s_tlsf) return;
    void *mem = malloc(ARENA_BYTES_HYPERRAM); /* newlib heap = HyperRAM (ext_heap.c) */
    size_t bytes = ARENA_BYTES_HYPERRAM;
    if (mem == NULL) {
        mem = s_fallback_arena;
        bytes = sizeof(s_fallback_arena);
    }
    s_tlsf = tlsf_create_with_pool(mem, bytes);
    g_tlsf_arena_bytes = (uint32_t)bytes;
}

void *telemetryMalloc(size_t size)
{
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (!s_tlsf) arena_init();
    void *p = s_tlsf ? tlsf_malloc(s_tlsf, size ? size : 1u) : NULL;
    if (!p) g_tlsf_failures++;
    __set_PRIMASK(primask);
    return p;
}

void telemetryFree(void *ptr)
{
    if (!ptr) return;
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    tlsf_free(s_tlsf, ptr);
    __set_PRIMASK(primask);
}

/* ------------------------------------------------------------------ Rust hooks */

static bool in_thread(void)
{
    return s_mutex_ready && __get_IPSR() == 0u && tx_thread_identify() != TX_NULL;
}

void telemetry_lock(void)
{
    if (in_thread()) (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
}

void telemetry_unlock(void)
{
    if (in_thread()) (void)tx_mutex_put(&s_router_mutex);
}

void seds_error_msg(const char *str, size_t len)
{
    char buf[96];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1u;
    memcpy(buf, str, len);
    buf[len] = '\0';
    h7_log("sedsnet: %s", buf);
}

void telemetry_panic_hook(const char *str, size_t len)
{
    seds_error_msg(str, len);
    HAL_Delay(50);
    NVIC_SystemReset();
}

/* ------------------------------------------------------------------ time */

static uint64_t now_ms(void *user)
{
    (void)user;
    return (uint64_t)h7_uptime_ms();
}

static uint64_t now_us(void)
{
    return (uint64_t)h7_uptime_ms() * 1000u;
}

uint64_t h7_tel_now_ms(void)
{
    uint64_t t = 0;
    if (s_router && in_thread()) {
        (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
        const SedsResult r = seds_router_get_network_time_ms(s_router, &t);
        (void)tx_mutex_put(&s_router_mutex);
        if (r == SEDS_OK && t != 0u) return t;
    }
    return h7_uptime_ms();
}

/* ------------------------------------------------------------------ command dispatch */

static void system_command(const uint8_t *p, size_t len);

static SedsResult board_endpoint(const SedsPacketView *pkt, void *user)
{
    (void)user;
    const uint8_t *p = pkt->payload;
    const size_t n = pkt->payload_len;
    int rc = 0;
    switch (pkt->ty) {
    case SEDS_DT_H7_LED_COMMAND:
        rc = leds_submit_command(p, n);
        break;
    case SEDS_DT_H7_DAC_COMMAND:
        rc = dac_out_submit_command(p, n);
        break;
    case SEDS_DT_H7_CAPTURE_COMMAND:
        rc = capture_submit_command(p, n);
        break;
    case SEDS_DT_H7_CONFIG_SET: {
        h7_config_t cfg;
        if (h7_config_decode(p, n, &cfg) == H7_CONFIG_OK && h7_config_store_set(&cfg) == H7_CONFIG_OK)
            h7_log("config updated");
        else
            h7_log("config rejected");
        uint8_t wire[H7_CONFIG_WIRE_SIZE];
        h7_config_encode(h7_config_get(), wire);
        (void)h7_tel_publish_bytes(SEDS_DT_H7_CONFIG, wire, sizeof(wire));
        break;
    }
    case SEDS_DT_H7_SYSTEM_COMMAND:
        system_command(p, n);
        break;
    default:
        return SEDS_OK;
    }
    /* A host command made it through the whole receive path (boot_confirm.h). */
    s_host_packets++;
    if (rc < 0) h7_log("command type %lu rejected (%d)", (unsigned long)pkt->ty, rc);
    return SEDS_OK;
}

/* Implemented in h7_app.c. */
void h7_app_system_command(uint8_t op);

static void system_command(const uint8_t *p, size_t len)
{
    if (len != 16u || p[0] != 1u) {
        h7_log("bad system command");
        return;
    }
    h7_app_system_command(p[1]);
}

/* ------------------------------------------------------------------ router */

static void deliver_frame(const uint8_t *frame, size_t len, void *user)
{
    (void)user;
    (void)seds_router_receive_packed_from_side(s_router, (uint32_t)s_usb_side, frame, len);
}

void usb_link_host_opened_hook(void)
{
    s_announce_pending = true;
}

static bool router_create(void)
{
    static const SedsLocalEndpointDesc locals[] = {
        {.endpoint = SEDS_EP_H7_PROTOTYPE, .packet_handler = board_endpoint, .packed_handler = NULL, .user = NULL},
    };
    /* A new restart ID every boot: with a repeated one the UI takes our frames
     * for copies of the previous run's and drops them. */
    uint32_t entropy;
    if (HAL_RNG_GenerateRandomNumber(&hrng, &entropy) == HAL_OK) seds_set_boot_entropy(entropy);
    /* SEDSnet 11 delta batching stays off: data frames leave at once, as
     * with 10.0.x. The firmware is also built without SEDSNET_BATCH_DELTA
     * (cmake/sedsnet_fetch.cmake). Start from the SDK's tuning so the other
     * fields (the struct grew in 11.0.0) keep their defaults; 0 is off. */
    SedsRuntimeTuningConfig tuning;
    if (seds_get_runtime_tuning_config(&tuning) != SEDS_OK) return false;
    tuning.batch_max_delay_ms = 0U;
    if (seds_set_runtime_tuning_config(&tuning) != SEDS_OK) return false;
#if H7_ENABLE_ENCRYPTION
    uint8_t key[32];
    uint32_t key_id;
    if (h7_e2e_load_key(key, &key_id) == H7_E2E_KEY_NONE) return false;
    (void)sedsnet_hardware_crypto_init();
    const SedsResult reg = sedsnet_hardware_crypto_register_key(key_id, key);
    memset(key, 0, sizeof(key));
    if (reg != SEDS_OK) return false;
    s_router = seds_router_new_ex(now_ms, NULL, locals, sizeof(locals) / sizeof(locals[0]),
                                  SEDS_ROUTER_E2E_FORCE_ALL, key_id);
#else
    s_router = seds_router_new(now_ms, NULL, locals, sizeof(locals) / sizeof(locals[0]));
#endif
    if (s_router == NULL) return false;
    seds_set_clock_us(now_us);
    (void)seds_router_set_sender_id(s_router, H7_HOSTNAME, sizeof(H7_HOSTNAME) - 1u);
    /* Discovery/schema frames (~5 KB) exceed the 2048-byte USB envelope: let
     * SEDSnet chunk them (each chunk carries its own CRC32). The host UI uses
     * the same max_frame_bytes on its side. */
    s_usb_side = seds_router_add_side_packed_small_packets(s_router, "usb", 3, usb_link_tx_send, NULL, true,
                                                          LINK_MAX_PAYLOAD);
    if (s_usb_side < 0) return false;
    ota_stream_init(s_router);
    return true;
}

static VOID telemetry_thread_entry(ULONG arg)
{
    (void)arg;
    (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
    while (!router_create()) {
        (void)tx_mutex_put(&s_router_mutex);
#if H7_ENABLE_ENCRYPTION
        if (g_h7_e2e_key_source == H7_E2E_KEY_NONE) {
            /* Encrypted build with no provisioned key (flight builds have no
             * fallback): never talk in the clear. Keep the watchdog fed so the
             * image is not rolled back; reflash with provisioning over LCRP
             * (./build.py flash --provision-e2e ...). */
            h7_log("no provisioned SEDSnet E2E key (provisioning status %lu): SEDSnet stays off",
                   (unsigned long)g_h7_e2e_provision_status);
            for (;;) {
                g_telemetry_heartbeat++;
                tx_thread_sleep(100);
            }
        }
#endif
        h7_log("router create failed; retrying");
        tx_thread_sleep(500);
        (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
    }
    (void)tx_mutex_put(&s_router_mutex);
    h7_log("H7 Prototype %s up (slot %c)", H7_APP_VERSION_STRING, h7_active_slot() ? 'B' : 'A');
    h7_log("clocks: CPU %lu MHz, flash %lu kHz, RAM %lu kHz", (unsigned long)(h7_cpu_hz() / 1000000u),
           (unsigned long)h7_memory_khz(OCTOSPI1), (unsigned long)h7_memory_khz(OCTOSPI2));

    for (;;) {
        g_telemetry_heartbeat++;
        (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
        (void)usb_link_poll_rx(deliver_frame, NULL, 8u);
        if (s_announce_pending) {
            s_announce_pending = false;
            (void)seds_router_announce_discovery(s_router);
        }
        bool queued = false;
        (void)seds_router_poll_discovery(s_router, &queued);
        (void)seds_router_poll_timesync(s_router, &queued);
        (void)seds_router_drain_queues_with_timeout(s_router, 1);
        ota_stream_poll();
        const bool more = seds_router_has_queued_work(s_router) > 0;
        (void)tx_mutex_put(&s_router_mutex);
        if (!more) (void)usb_link_wait_rx(1);
        else tx_thread_relinquish();
    }
}

UINT h7_telemetry_threadx_init(TX_BYTE_POOL *pool)
{
    UINT st = tx_mutex_create(&s_router_mutex, "router", TX_INHERIT);
    if (st != TX_SUCCESS) return st;
    s_mutex_ready = true;
    arena_init();
    VOID *stack;
    st = tx_byte_allocate(pool, &stack, TELEMETRY_STACK, TX_NO_WAIT);
    if (st != TX_SUCCESS) return st;
    return tx_thread_create(&s_thread, "telemetry", telemetry_thread_entry, 0, stack, TELEMETRY_STACK,
                            TELEMETRY_PRIORITY, TELEMETRY_PRIORITY, TX_NO_TIME_SLICE, TX_AUTO_START);
}

/* ------------------------------------------------------------------ public API */

bool h7_tel_ready(void)
{
    return s_router != NULL;
}

bool h7_tel_host_connected(void)
{
    return usb_link_host_connected();
}

uint32_t h7_tel_host_packets(void)
{
    return s_host_packets;
}

static bool publish(uint32_t type, const void *data, size_t count, size_t elem_size, SedsElemKind kind)
{
    if (!s_router || !in_thread() || !usb_link_host_connected()) return false;
    (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
    const SedsResult r = seds_router_log_queue_typed(s_router, type, data, count, elem_size, kind);
    (void)tx_mutex_put(&s_router_mutex);
    if (r != SEDS_OK) {
        s_publish_drops++;
        return false;
    }
    return true;
}

bool h7_tel_publish_bytes(uint32_t type, const void *data, size_t len)
{
    return publish(type, data, len, 1u, SEDS_EK_UNSIGNED);
}

bool h7_tel_publish_string(uint32_t type, const char *text)
{
    if (!s_router || !in_thread() || !usb_link_host_connected()) return false;
    (void)tx_mutex_get(&s_router_mutex, TX_WAIT_FOREVER);
    const SedsResult r = seds_router_log_string_ex(s_router, type, text, strlen(text), NULL, 1);
    (void)tx_mutex_put(&s_router_mutex);
    if (r != SEDS_OK) s_publish_drops++;
    return r == SEDS_OK;
}

bool h7_tel_publish_f32(uint32_t type, const float *values, size_t count)
{
    return publish(type, values, count, sizeof(float), SEDS_EK_FLOAT);
}

void h7_log(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    if (__get_IPSR() == 0u && tx_thread_identify() != TX_NULL) usb_link_send_text(buf, (size_t)n);
}

void h7_tel_get_stats(h7_tel_stats_t *out)
{
    usb_link_get_stats(&out->usb_rx_frames, &out->usb_tx_frames, &out->usb_rx_errors);
    out->publish_drops = s_publish_drops;
}

/* Router access for ota_stream.c (caller holds the router lock). */
SedsRouter *h7_tel_router(void)
{
    return s_router;
}
