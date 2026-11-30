#pragma once
/* SEDSnet over USB CDC-ACM (App/Src/usb_link.c). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sedsnet.h"
#include "tx_api.h"

/* Called from USBX/App/ux_device_cdc_acm.c USER CODE blocks. */
void usb_link_on_activate(void *cdc_instance);
void usb_link_on_deactivate(void *cdc_instance);
void usb_link_on_line_state_change(void *cdc_instance);
/* Weak hook: host just opened the port (DTR rose). */
void usb_link_host_opened_hook(void);

UINT usb_link_threadx_init(TX_BYTE_POOL *pool);
bool usb_link_host_connected(void);
SedsResult usb_link_tx_send(const uint8_t *bytes, size_t len, void *user);
void usb_link_send_text(const char *text, size_t len);
/* Hand up to max_frames received SEDSnet frames to deliver() (telemetry thread). */
size_t usb_link_poll_rx(void (*deliver)(const uint8_t *frame, size_t len, void *user), void *user,
                        size_t max_frames);
bool usb_link_wait_rx(uint32_t ticks);
void usb_link_get_stats(uint32_t *rx_frames, uint32_t *tx_frames, uint32_t *rx_errors);
