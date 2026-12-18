#pragma once
/* SEDSnet services for application modules (App/Src/h7_telemetry.c).
 * All functions are thread safe and never block for long; they are not
 * callable from interrupts. Types are SEDS_DT_* from sedsnet_ids.h. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sedsnet_ids.h"

/* True once the router exists (the USB host may still be absent). */
bool h7_tel_ready(void);
/* True while a USB host has the CDC port open. */
bool h7_tel_host_connected(void);
/* Host commands dispatched to the H7 endpoint since boot (boot_confirm.h). */
uint32_t h7_tel_host_packets(void);

/* Queue a byte payload / float payload for transmission. Returns false when the
 * router refuses (queue budget), the payload is dropped and counted. */
bool h7_tel_publish_bytes(uint32_t type, const void *data, size_t len);
bool h7_tel_publish_f32(uint32_t type, const float *values, size_t count);
/* Dynamic string types such as GENERIC_ERROR. */
bool h7_tel_publish_string(uint32_t type, const char *text);

/* Human-readable log: sent as an A7 7A text frame on USB and kept in a small
 * ring for the status console. printf-style, truncated at 160 bytes. */
void h7_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Network time in ms if synchronised, else uptime ms. */
uint64_t h7_tel_now_ms(void);

/* Telemetry counters shown in H7_STATUS. */
typedef struct {
    uint32_t usb_rx_frames;
    uint32_t usb_tx_frames;
    uint32_t usb_rx_errors;
    uint32_t publish_drops;
} h7_tel_stats_t;
void h7_tel_get_stats(h7_tel_stats_t *out);
