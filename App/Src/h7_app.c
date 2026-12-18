/*
 * H7 Prototype application glue (called from CubeMX USER CODE blocks).
 */
#include "h7_app.h"

#include "board_config.h"
#include "boot_confirm.h"
#include "h7_boot_info.h"
#include "capture.h"
#include "dac_out.h"
#include "h7_config.h"
#include "h7_storage.h"
#include "h7_telemetry.h"
#include "launchcore/metadata.h"
#include "h7_memory_speed.h"
#include "h7_thermal.h"
#include "launchcore/storage.h"
#include "launchcore/update.h"
#include "leds.h"
#include "main.h"
#include "ota_stream.h"
#include "usb_link.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#if BOARD_WATCHDOG_ENABLE
#include "iwdg.h"
#endif
#include "dts.h"

#define SERVICE_STACK 4096u
#define SERVICE_PRIORITY 9u
#define SERVICE_PERIOD_MS 5u

/* Bring-up rollback test (docs/bringup.md, step f): an image built with
 * H7_TEST_CRASH_AFTER_MS resets itself before it can confirm. 0 = off. */
#ifndef H7_TEST_CRASH_AFTER_MS
#define H7_TEST_CRASH_AFTER_MS 0u
#endif
_Static_assert(H7_TEST_CRASH_AFTER_MS < BOOT_CONFIRM_LINK_MIN_MS,
               "H7_TEST_CRASH_AFTER_MS must reset before the earliest link-up confirm");

extern uint32_t __Vectors[];
extern size_t ext_heap_used(void);
extern size_t ext_heap_capacity(void);
extern volatile uint32_t g_telemetry_heartbeat;
UINT h7_telemetry_threadx_init(TX_BYTE_POOL *pool);

static TX_THREAD s_service_thread;
static TX_BYTE_POOL *s_pool;
static volatile bool s_nonfatal_window;
static volatile bool s_nonfatal_fired;
static volatile bool s_reboot_requested;
static volatile bool s_recovery_requested;
static volatile bool s_status_now;
static volatile bool s_config_now;
static volatile bool s_confirm_now;
static bool s_boot_confirmed;
static uint32_t s_reset_reason;
static bool s_hyperram_ok;
static bool s_hyperflash_ok;

/* ------------------------------------------------------------------ small helpers */

uint32_t h7_uptime_ms(void)
{
    return HAL_GetTick();
}

uint32_t h7_app_version_packed(void)
{
    unsigned maj = 0, min = 0, pat = 0;
    (void)sscanf(H7_APP_VERSION_STRING, "%u.%u.%u", &maj, &min, &pat);
    return ((maj & 0xFFu) << 24) | ((min & 0xFFu) << 16) | ((pat & 0xFFu) << 8);
}

uint8_t h7_active_slot(void)
{
    return ((uint32_t)__Vectors >= BOARD_SLOT_B_BASE) ? 1u : 0u;
}

void h7_error_nonfatal_begin(void)
{
    s_nonfatal_fired = false;
    s_nonfatal_window = true;
}

bool h7_error_nonfatal_end(void)
{
    s_nonfatal_window = false;
    return s_nonfatal_fired;
}

void h7_error_handler(void)
{
    if (s_nonfatal_window) {
        s_nonfatal_fired = true;
        return;
    }
    /* Fatal: show it on the LEDs (all red) and reset after a short delay so a
     * host can still read the log. */
    __disable_irq();
    leds_set(0x1FFu, 0x049u); /* LED1, LED4, LED7 */
    for (volatile uint32_t i = 0; i < 50000000u; ++i) {
    }
    NVIC_SystemReset();
}

/* ------------------------------------------------------------------ init */

void h7_app_early_init(void)
{
    s_reset_reason = h7_boot_reset_reason();
    s_hyperram_ok = h7_boot_hyperram_ok();
    s_hyperflash_ok = h7_boot_hyperflash_ok() && h7_storage_flash_init();
    (void)HAL_DTS_Start(&hdts);
    h7_thermal_boot_check(); /* powers down again if a thermal shutdown has not cooled off */
    leds_init();
    dac_out_init();
    capture_init();
}

UINT h7_app_threadx_init(TX_BYTE_POOL *byte_pool)
{
    s_pool = byte_pool;
    h7_storage_init();
    h7_config_store_init();
    UINT st = usb_link_threadx_init(byte_pool);
    if (st == TX_SUCCESS) st = h7_telemetry_threadx_init(byte_pool);
    if (st == TX_SUCCESS) st = capture_threadx_init(byte_pool);
    if (st == TX_SUCCESS) st = h7_thermal_threadx_init(byte_pool);
    VOID *stack = NULL;
    if (st == TX_SUCCESS) st = tx_byte_allocate(byte_pool, &stack, SERVICE_STACK, TX_NO_WAIT);
    extern VOID h7_service_thread_entry(ULONG);
    if (st == TX_SUCCESS)
        st = tx_thread_create(&s_service_thread, "service", h7_service_thread_entry, 0, stack, SERVICE_STACK,
                              SERVICE_PRIORITY, SERVICE_PRIORITY, TX_NO_TIME_SLICE, TX_AUTO_START);
#if BOARD_WATCHDOG_ENABLE
    MX_IWDG1_Init(); /* 4 s; fed by the service thread while telemetry makes progress */
#endif
    return st;
}

/* ------------------------------------------------------------------ status */

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put_f32(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    put_u32(p, v);
}

static h7_sensor_readings_t s_sensors = {NAN, NAN, NAN};

static void publish_status(void)
{
    uint8_t s[64];
    memset(s, 0, sizeof(s));
    launchcore_metadata_t md;
    h7_storage_lock();
    (void)launchcore_metadata_read_latest(&md);
    h7_storage_unlock();
    h7_tel_stats_t ts;
    h7_tel_get_stats(&ts);
    ULONG pool_free = 0;
    if (s_pool) (void)tx_byte_pool_info_get(s_pool, TX_NULL, &pool_free, TX_NULL, TX_NULL, TX_NULL, TX_NULL);

    s[0] = 1u;
    s[1] = h7_active_slot();
    uint8_t flags = 0;
    if (md.pending_slot == (uint8_t)(h7_active_slot() ? LAUNCHCORE_SLOT_B : LAUNCHCORE_SLOT_A)) flags |= 0x01u;
    if (sd_logger_card_present()) flags |= 0x02u;
    if (sd_logger_mounted()) flags |= 0x04u;
    if (h7_tel_host_connected()) flags |= 0x08u;
    if (H7_ENABLE_ENCRYPTION) flags |= 0x10u;
    if (s_hyperram_ok) flags |= 0x20u;
    if (s_hyperflash_ok) flags |= 0x40u;
    if (h7_boot_bootloader_copies() != 0u) flags |= 0x80u;
    s[2] = flags;
    s[3] = capture_state();
    put_u32(s + 4, h7_uptime_ms());
    put_u32(s + 8, h7_app_version_packed());
    put_u32(s + 12, h7_boot_bootloader_version());
    put_u32(s + 16, md.slot_a_version);
    put_u32(s + 20, md.slot_b_version);
    put_u32(s + 24, (uint32_t)(ext_heap_capacity() - ext_heap_used()));
    put_u32(s + 28, (uint32_t)pool_free);
    put_f32(s + 32, s_sensors.dts_c);
    put_f32(s + 36, s_sensors.vref_v); /* measured ADC reference, NaN until read */
    put_u32(s + 40, ts.usb_rx_frames);
    put_u32(s + 44, ts.usb_tx_frames);
    put_u32(s + 48, ts.usb_rx_errors);
    put_u32(s + 52, s_reset_reason);
    put_u32(s + 56, sd_logger_free_kib());
    s[60] = (uint8_t)((h7_memory_khz(OCTOSPI1) + 500u) / 1000u);
    s[61] = (uint8_t)((h7_memory_khz(OCTOSPI2) + 500u) / 1000u);
    s[62] = sd_logger_mounted() ? (uint8_t)(sd_logger_bus_khz() / 1000u) : 0u;
    s[63] = (uint8_t)(h7_cpu_hz() / 5000000u);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_STATUS, s, sizeof(s));
}

static void publish_module_states(void)
{
    uint8_t led[LEDS_STATE_WIRE_SIZE];
    leds_encode_state(led);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_LED_STATE, led, sizeof(led));
    uint8_t dac[DAC_OUT_STATUS_WIRE_SIZE];
    dac_out_encode_status(dac);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_DAC_STATUS, dac, sizeof(dac));
    uint8_t cap[CAPTURE_STATUS_WIRE_SIZE];
    capture_encode_status(cap);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_CAPTURE_STATUS, cap, sizeof(cap));
}

static void publish_config(void)
{
    uint8_t wire[H7_CONFIG_WIRE_SIZE];
    h7_config_encode(h7_config_get(), wire);
    (void)h7_tel_publish_bytes(SEDS_DT_H7_CONFIG, wire, sizeof(wire));
}

/* ------------------------------------------------------------------ system commands */

void h7_app_system_command(uint8_t op)
{
    switch (op) {
    case 1: s_reboot_requested = true; break;
    case 2: s_recovery_requested = true; break;
    case 3: s_status_now = true; break;
    case 4: s_config_now = true; break;
    case 5: h7_config_store_reset_defaults(); s_config_now = true; break;
    case 6: sd_logger_request_remount(); break;
    case 7: s_confirm_now = true; break;
    default: h7_log("unknown system op %u", op); break;
    }
}

static void confirm_boot_once(boot_confirm_reason_t reason)
{
    if (s_boot_confirmed) return;
    h7_storage_lock();
    const uint8_t mine = h7_active_slot() ? LAUNCHCORE_SLOT_B : LAUNCHCORE_SLOT_A;
    /* Also keeps a bootloader that is on its trial start. */
    const launchcore_status_t st = launchcore_confirm_boot();
    h7_storage_unlock();
    s_boot_confirmed = st == LAUNCHCORE_OK;
    h7_log(s_boot_confirmed ? "boot confirmed (slot %c, %s)" : "boot confirm failed (slot %c, %s)",
           mine == LAUNCHCORE_SLOT_B ? 'B' : 'A', boot_confirm_reason_name(reason));
}

VOID h7_service_thread_entry(ULONG arg)
{
    (void)arg;
    uint32_t next_status = 0, next_states = 0, next_thermal = 0, next_sensors = 0;
    h7_sensors_init();
    uint32_t last_hb = g_telemetry_heartbeat, last_hb_ms = h7_uptime_ms();
    uint32_t next_confirm_try = 0;
    bool was_connected = false;
    /* Everything is up: green shows that the application runs.
     * An LED command from the ground replaces it. */
    leds_set(0x1FFu, 0x092u); /* LED2, LED5, LED8 */
    for (;;) {
        const uint32_t now = h7_uptime_ms();
        leds_service(now);
        dac_out_service(now);

        const bool connected = h7_tel_host_connected();
        if (connected && !was_connected) {
            s_status_now = true;
            s_config_now = true;
        }
        was_connected = connected;
        if (s_status_now || (int32_t)(now - next_status) >= 0) {
            s_status_now = false;
            next_status = now + h7_config_get()->status_period_ms;
            publish_status();
        }
        if ((int32_t)(now - next_thermal) >= 0) {
            next_thermal = now + H7_THERMAL_PERIOD_MS;
            h7_sensors_read(&s_sensors);
            h7_thermal_poll(&s_sensors, now);
        }
        if ((int32_t)(now - next_sensors) >= 0) {
            next_sensors = now + 1000u;
            uint8_t wire[H7_SENSORS_WIRE_SIZE];
            h7_thermal_encode_sensors(&s_sensors, wire);
            (void)h7_tel_publish_bytes(SEDS_DT_H7_SENSORS, wire, sizeof(wire));
        }
        if ((int32_t)(now - next_states) >= 0) {
            next_states = now + 500u;
            publish_module_states();
        }
        if (s_config_now) {
            s_config_now = false;
            publish_config();
        }
#if H7_TEST_CRASH_AFTER_MS > 0
        if (!s_boot_confirmed && now >= H7_TEST_CRASH_AFTER_MS) {
            h7_log("H7_TEST_CRASH_AFTER_MS: simulated crash before confirm");
            tx_thread_sleep(20);
            NVIC_SystemReset();
        }
#endif
        if (!s_boot_confirmed && (int32_t)(now - next_confirm_try) >= 0) {
            const boot_confirm_inputs_t in = {
                .uptime_ms = now,
                .host_packets = h7_tel_host_packets(),
                .heartbeat_age_ms = now - last_hb_ms,
                .host_connected = connected,
                .requested = s_confirm_now,
            };
            const boot_confirm_reason_t reason = boot_confirm_decide(&in);
            if (reason != BOOT_CONFIRM_WAIT) {
                s_confirm_now = false;
                confirm_boot_once(reason);
                if (!s_boot_confirmed) next_confirm_try = now + BOOT_CONFIRM_RETRY_MS;
            }
        } else if (s_boot_confirmed) {
            s_confirm_now = false;
        }
        if (s_recovery_requested && !ota_stream_busy()) {
            h7_log("rebooting into bootloader recovery");
            h7_storage_lock();
            (void)launchcore_request_recovery();
            h7_storage_unlock();
            tx_thread_sleep(100);
            NVIC_SystemReset();
        }
        if (s_reboot_requested && !ota_stream_busy()) {
            h7_log("rebooting");
            tx_thread_sleep(100);
            NVIC_SystemReset();
        }

        /* Watchdog: feed only while the telemetry thread is making progress. */
        if (g_telemetry_heartbeat != last_hb) {
            last_hb = g_telemetry_heartbeat;
            last_hb_ms = now;
        }
#if BOARD_WATCHDOG_ENABLE
        if (now - last_hb_ms < 3000u) (void)HAL_IWDG_Refresh(&hiwdg1);
#else
        (void)last_hb_ms;
        IWDG1->KR = 0xAAAAu; /* a bootloader on trial starts with the watchdog on */
#endif
        tx_thread_sleep(SERVICE_PERIOD_MS);
    }
}
