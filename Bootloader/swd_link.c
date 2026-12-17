#include "swd_link.h"

#ifdef SWD_LINK_HOST_TEST
swd_link_t g_swd_link_test;
#define L (&g_swd_link_test)
#define BARRIER() __sync_synchronize()
#define ADDRESS(member) (SWD_LINK_BASE + (uint32_t)offsetof(swd_link_t, member))
#else
#define L ((swd_link_t *)SWD_LINK_BASE)
#define BARRIER() __asm volatile("dmb" ::: "memory")
#define ADDRESS(member) (SWD_LINK_BASE + (uint32_t)offsetof(swd_link_t, member))
#endif

/* "SEGGER RTT" as little-endian words. */
#define ID0 0x47474553u
#define ID1 0x52205245u
#define ID2 0x00005454u

static uint32_t s_beat, s_beat_ms;
static bool s_attached;

static bool intact(void)
{
    return L->id[0] == ID0 && L->id[1] == ID1 && L->id[2] == ID2 && L->up.buffer == ADDRESS(up_data) &&
           L->up.size == SWD_LINK_UP_SIZE && L->up.wr < SWD_LINK_UP_SIZE && L->up.rd < SWD_LINK_UP_SIZE &&
           L->down.buffer == ADDRESS(down_data) && L->down.size == SWD_LINK_DOWN_SIZE &&
           L->down.wr < SWD_LINK_DOWN_SIZE && L->down.rd < SWD_LINK_DOWN_SIZE;
}

void swd_link_init(bool keep)
{
    if (!(keep && intact())) {
        /* Whole words: the first write after power-on must also set the ECC. */
        volatile uint32_t *const words = (volatile uint32_t *)L;
        for (size_t i = 0; i < sizeof(*L) / 4u; ++i) words[i] = 0u;
        L->up_count = 1u;
        L->down_count = 1u;
        L->up.buffer = ADDRESS(up_data);
        L->up.size = SWD_LINK_UP_SIZE;
        L->down.buffer = ADDRESS(down_data);
        L->down.size = SWD_LINK_DOWN_SIZE;
        BARRIER();
        L->id[2] = ID2;
        L->id[1] = ID1;
        BARRIER();
        L->id[0] = ID0;
        BARRIER();
    }
    s_beat = L->host_beat;
    s_attached = false;
}

void swd_link_close(void)
{
    L->id[0] = 0u;
    L->id[1] = 0u;
    L->id[2] = 0u;
    BARRIER();
    s_attached = false;
}

bool swd_link_attached(uint32_t now_ms)
{
    const uint32_t beat = L->host_beat;
    if (beat != s_beat) {
        s_beat = beat;
        s_beat_ms = now_ms;
        s_attached = true;
    } else if (now_ms - s_beat_ms > SWD_LINK_HOST_TIMEOUT_MS) {
        s_attached = false;
    }
    return s_attached;
}

size_t swd_link_write(const uint8_t *data, size_t len, uint32_t now_ms)
{
    const bool attached = swd_link_attached(now_ms);
    uint32_t wr = L->up.wr, rd = L->up.rd;
    if (wr >= SWD_LINK_UP_SIZE) return 0u; /* not initialised */
    if (rd >= SWD_LINK_UP_SIZE) rd = wr;   /* the host writes rd: never trust it */
    size_t room = (rd + SWD_LINK_UP_SIZE - 1u - wr) % SWD_LINK_UP_SIZE;
    if (attached) {
        if (len > room) len = room;
    } else if (len > room) {
        if (len >= SWD_LINK_UP_SIZE) return 0u;
        L->up.rd = (wr + (uint32_t)len + 1u) % SWD_LINK_UP_SIZE;
        BARRIER();
    }
    for (size_t i = 0; i < len; ++i) {
        L->up_data[wr] = data[i];
        wr = (wr + 1u) % SWD_LINK_UP_SIZE;
    }
    BARRIER();
    L->up.wr = wr;
    return len;
}

bool swd_link_read(uint8_t *byte)
{
    const uint32_t wr = L->down.wr, rd = L->down.rd;
    if (wr >= SWD_LINK_DOWN_SIZE || rd >= SWD_LINK_DOWN_SIZE || wr == rd) return false;
    BARRIER();
    *byte = L->down_data[rd];
    BARRIER();
    L->down.rd = (rd + 1u) % SWD_LINK_DOWN_SIZE;
    return true;
}
