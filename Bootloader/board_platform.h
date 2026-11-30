#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Facts the bootloader learned, handed to the application through a small
 * mailbox at the start of DTCM (the application linker script reserves
 * 0x20000000..0x2000003F as NOLOAD; the bootloader itself never uses DTCM). */
#define BOARD_BOOT_MAILBOX_MAGIC 0x48374250u /* "H7BP" */
#define BOARD_BOOT_FLAG_HYPERRAM_OK 0x1u
#define BOARD_BOOT_FLAG_HYPERFLASH_OK 0x2u

typedef struct {
    uint32_t magic;
    uint32_t flags;
    uint32_t reset_reason;
    uint32_t flash_hlcr;
    uint32_t ram_hlcr;
    uint32_t bootloader_version;
    uint8_t flash_cmd_lo_index;
    uint8_t flash_read_lo_index;
    uint8_t reserved[2];
    uint32_t checksum;
} board_boot_mailbox_t;

#define BOARD_BOOT_MAILBOX ((board_boot_mailbox_t *)0x20000000u)

static inline uint32_t board_boot_mailbox_checksum(const board_boot_mailbox_t *mb)
{
    const uint32_t *w = (const uint32_t *)mb;
    uint32_t sum = 0x5A5AA5A5u;
    for (unsigned i = 0; i < (sizeof(*mb) / 4u) - 1u; ++i) sum = (sum << 5 | sum >> 27) ^ w[i];
    return sum;
}

typedef struct {
    uint32_t reset_reason;
    uint32_t mx_init_errors;
    uint32_t clock_errors;
    bool hyperram_ok;
    bool hyperflash_ok;
} board_boot_status_t;

extern board_boot_status_t g_board_boot_status;

/* Bootloader recovery transport (USART2 on the ST-Link VCP). */
bool board_recovery_uart_window(uint32_t window_ms);
void board_recovery_uart_deinit(void);
