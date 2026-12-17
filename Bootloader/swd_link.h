#pragma once
/*
 * Text and bytes over the SWD pins, for a probe without a serial port (ST-Link
 * V2). The probe reads and writes two rings in RAM while the CPU runs. The
 * bootloader uses them for recovery (LCRP) and the hardware test firmware for
 * its report, both next to USART2. Host side: tools/swd_link.py.
 *
 * The control block has the SEGGER RTT layout, so other RTT tools work too. It
 * sits in DTCM, which is never cached, above the boot-info block. The bootloader
 * removes it before it starts the application, whose stack lives there.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SWD_LINK_BASE 0x2001E000u
#define SWD_LINK_RESERVED 0x2000u /* up to the end of DTCM */
#define SWD_LINK_UP_SIZE 4096u
#define SWD_LINK_DOWN_SIZE 1024u
#define SWD_LINK_HOST_TIMEOUT_MS 2000u

typedef struct {
    uint32_t name, buffer, size;
    volatile uint32_t wr, rd;
    uint32_t flags;
} swd_ring_t;

typedef struct {
    volatile uint32_t id[4]; /* "SEGGER RTT"; its first word is written last */
    uint32_t up_count, down_count;
    swd_ring_t up, down;
    volatile uint32_t host_beat; /* the host changes it at least once a second */
    uint32_t spare;
    uint8_t up_data[SWD_LINK_UP_SIZE];
    uint8_t down_data[SWD_LINK_DOWN_SIZE];
} swd_link_t;
_Static_assert(offsetof(swd_link_t, up) == 24u && offsetof(swd_link_t, down) == 48u &&
               offsetof(swd_link_t, host_beat) == 72u && offsetof(swd_link_t, up_data) == 80u, "RTT layout");
_Static_assert(sizeof(swd_link_t) <= SWD_LINK_RESERVED, "SWD link area");

/* keep: after a watchdog reset, leave text the host has not read yet. */
void swd_link_init(bool keep);
void swd_link_close(void);
bool swd_link_attached(uint32_t now_ms);
/* Returns the bytes taken. With a host attached that is what fits; without one
 * everything is taken and the oldest text is dropped. */
size_t swd_link_write(const uint8_t *data, size_t len, uint32_t now_ms);
bool swd_link_read(uint8_t *byte);
