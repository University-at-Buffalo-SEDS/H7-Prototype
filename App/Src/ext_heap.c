/*
 * newlib heap in HyperRAM (replaces CubeMX Core/Src/sysmem.c in the app).
 * The region is __ext_heap_start..__ext_heap_end from the app linker script.
 * Large/long-lived buffers (SEDSnet TLSF arena, SD staging) come from here;
 * the capture ring has its own dedicated region.
 */
#include "h7_boot_info.h"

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
    return h7_boot_hyperram_ok();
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
