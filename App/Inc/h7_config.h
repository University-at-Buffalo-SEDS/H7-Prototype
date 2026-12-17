#pragma once
/* H7 DAQ configuration (wire layout: docs/protocol.md, H7_CONFIG / H7_CONFIG_SET).
 * Pure C: no HAL/RTOS dependencies, unit tested on the host. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define H7_CONFIG_WIRE_SIZE 64u
#define H7_CONFIG_VERSION 1u
#define H7_ADC_CHANNELS 4u

#define H7_CFG_FLAG_LIVE_STREAM 0x01u
#define H7_CFG_FLAG_CAPTURE_ON_BOOT 0x02u
#define H7_CFG_FLAG_CAPTURE_TO_SD 0x04u
#define H7_CFG_FLAG_CAPTURE_STREAM 0x08u

#define H7_CAPTURE_RATE_MIN_HZ 1u
#define H7_CAPTURE_RATE_MAX_HZ 50000u /* four 16-bit channels: 73 clocks each at 25 MHz = 85 kHz at most */
#define H7_LIVE_RATE_MAX_HZ 200u
#define H7_STATUS_PERIOD_MIN_MS 100u
#define H7_STATUS_PERIOD_MAX_MS 10000u
#define H7_SD_CHUNK_MIN_KIB 16u
#define H7_SD_CHUNK_MAX_KIB 1024u
#define H7_RING_MIN_KIB 1024u
#define H7_RING_MAX_KIB 49152u

typedef struct {
    uint8_t channel_mask;
    uint8_t flags;
    uint32_t capture_rate_hz;
    uint32_t live_rate_hz;
    float gain[H7_ADC_CHANNELS];
    float offset_v[H7_ADC_CHANNELS];
    uint32_t status_period_ms;
    uint32_t sd_chunk_kib;
    uint32_t ring_kib;
} h7_config_t;

typedef enum {
    H7_CONFIG_OK = 0,
    H7_CONFIG_ERR_LENGTH,
    H7_CONFIG_ERR_VERSION,
    H7_CONFIG_ERR_RANGE,
} h7_config_status_t;

void h7_config_defaults(h7_config_t *cfg);
h7_config_status_t h7_config_decode(const uint8_t *wire, size_t len, h7_config_t *out);
void h7_config_encode(const h7_config_t *cfg, uint8_t wire[H7_CONFIG_WIRE_SIZE]);
h7_config_status_t h7_config_validate(const h7_config_t *cfg);

/* Runtime store (App/Src/h7_config_store.c): persisted in the LaunchCore store. */
typedef void (*h7_config_listener_t)(const h7_config_t *cfg);
void h7_config_store_init(void);
const h7_config_t *h7_config_get(void);
h7_config_status_t h7_config_store_set(const h7_config_t *cfg);
void h7_config_store_reset_defaults(void);
/* Listeners run in the caller's thread after a successful set (max 4). */
bool h7_config_subscribe(h7_config_listener_t listener);
