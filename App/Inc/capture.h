#pragma once
/* ADC1 acquisition (BUFFER1..4 = PA0_C, PA1_C, PC2, PC3), TIM6-triggered scan
 * into circular DMA (buffer in .dma_buffer), HyperRAM capture ring, live
 * samples, host streaming, and large-chunk SD logging (FileX).
 * Wire layouts: docs/protocol.md H7_ADC_SAMPLES / H7_ADC_BLOCK /
 * H7_CAPTURE_COMMAND / H7_CAPTURE_STATUS. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tx_api.h"

#define CAPTURE_STATUS_WIRE_SIZE 48u

/* Before the scheduler: ADC calibration, ring setup (does not start DMA). */
void capture_init(void);
/* Create the capture/streaming threads. */
UINT capture_threadx_init(TX_BYTE_POOL *byte_pool);
int capture_submit_command(const uint8_t *payload, size_t len);
void capture_encode_status(uint8_t out[CAPTURE_STATUS_WIRE_SIZE]);
uint8_t capture_state(void);
/* Latest calibrated volts for H7_STATUS/UI (NaN before the first sample). */
void capture_latest_volts(float out[4]);

/* SD logger: body of the CubeMX FileX thread (never returns). */
void sd_logger_thread_body(void);
bool sd_logger_card_present(void);
bool sd_logger_mounted(void);
uint32_t sd_logger_free_kib(void);
uint32_t sd_logger_bus_khz(void);
/* Ask the SD thread to unmount + remount (system command 6). */
void sd_logger_request_remount(void);
