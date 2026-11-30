#pragma once
/* Application entry points called from CubeMX USER CODE blocks (the only
 * edits inside generated files; tests/test_regeneration_safety.py checks them). */
#include <stdbool.h>
#include <stdint.h>
#include "tx_api.h"

/* main.c USER CODE 2: after MX_*_Init, before the ThreadX kernel starts. */
void h7_app_early_init(void);
/* app_threadx.c App_ThreadX_Init: create every application thread/queue. */
UINT h7_app_threadx_init(TX_BYTE_POOL *byte_pool);
/* main.c Error_Handler: fatal unless a non-fatal window is open. */
void h7_error_handler(void);
/* Bracket HAL init calls whose failure is expected and handled (SD card
 * absent/unformatted): Error_Handler records the failure and returns. */
void h7_error_nonfatal_begin(void);
bool h7_error_nonfatal_end(void); /* true if Error_Handler fired in the window */

/* Uptime in ms (HAL tick). */
uint32_t h7_uptime_ms(void);
/* Packed versions (major<<24|minor<<16|patch<<8|build). */
uint32_t h7_app_version_packed(void);
/* 0 = slot A, 1 = slot B (from the running vector table address). */
uint8_t h7_active_slot(void);
