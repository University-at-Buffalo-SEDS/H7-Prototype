/*
 * newlib heap in HyperRAM (replaces CubeMX Core/Src/sysmem.c in the app).
 * The region is __ext_heap_start..__ext_heap_end from the app linker script.
 * Large/long-lived buffers (SEDSnet TLSF arena, SD staging) come from here;
 * the capture ring has its own dedicated region.
 */
#include "board_platform.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t __ext_heap_start[];
extern uint8_t __ext_heap_end[];

static uint8_t *s_brk;

size_t ext_heap_capacity(void)
{
    return (size_t)(__ext_heap_end - __ext_heap_start);
}

size_t ext_heap_used(void)
{
    return s_brk ? (size_t)(s_brk - __ext_heap_start) : 0u;
}

static int hyperram_available(void)
{
    const board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    return mb->magic == BOARD_BOOT_MAILBOX_MAGIC && mb->checksum == board_boot_mailbox_checksum(mb) &&
           (mb->flags & BOARD_BOOT_FLAG_HYPERRAM_OK) != 0u;
}

void *_sbrk(ptrdiff_t incr)
{
    if (s_brk == NULL) {
        if (!hyperram_available()) {
            errno = ENOMEM;
            return (void *)-1;
        }
        s_brk = __ext_heap_start;
    }
    if (incr > 0 && (size_t)incr > (size_t)(__ext_heap_end - s_brk)) {
        errno = ENOMEM;
        return (void *)-1;
    }
    if (incr < 0 && (size_t)(-incr) > (size_t)(s_brk - __ext_heap_start)) {
        errno = EINVAL;
        return (void *)-1;
    }
    uint8_t *prev = s_brk;
    s_brk += incr;
    return prev;
}
