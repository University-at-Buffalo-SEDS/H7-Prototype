#pragma once
#include <stdint.h>

typedef struct {
    uint32_t sectors_erased;
    uint32_t erase_slices_max;
    uint32_t erase_timeouts;
    uint32_t pages_programmed;
    uint32_t program_errors;
} hyperflash_app_stats_t;

extern hyperflash_app_stats_t g_hyperflash_stats;

/* Adopt the bootloader's probed HyperFlash protocol (call once, before any write). */
void hyperflash_app_init(void);
