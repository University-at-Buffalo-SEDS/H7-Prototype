#include "link_framing.h"

#include <string.h>

#include "launchcore/fast.h"

/* Example of a fast function (LaunchCore docs/fast_functions.md): the macros put
 * the code into ITCM and its table into DTCM, so it never waits for the
 * HyperFlash. It runs over every byte the host sends, updates included. */
LAUNCHCORE_FAST_CONST uint32_t k_crc32_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

LAUNCHCORE_FAST uint32_t link_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ k_crc32_nibble[crc & 15u];
        crc = (crc >> 4) ^ k_crc32_nibble[crc & 15u];
    }
    return ~crc;
}

void link_header(uint8_t out[LINK_HEADER_SIZE], link_frame_kind_t kind, uint16_t len)
{
    out[0] = kind == LINK_FRAME_TEXT ? LINK_MAGIC_TEXT0 : LINK_MAGIC_DATA0;
    out[1] = kind == LINK_FRAME_TEXT ? LINK_MAGIC_TEXT1 : LINK_MAGIC_DATA1;
    out[2] = (uint8_t)len;
    out[3] = (uint8_t)(len >> 8);
}

void link_deframer_init(link_deframer_t *d)
{
    memset(d, 0, sizeof(*d));
}

static bool is_header_at(const uint8_t *p)
{
    return (p[0] == LINK_MAGIC_DATA0 && p[1] == LINK_MAGIC_DATA1) ||
           (p[0] == LINK_MAGIC_TEXT0 && p[1] == LINK_MAGIC_TEXT1);
}

static void drop_front(link_deframer_t *d, size_t n)
{
    if (n >= d->used) {
        d->used = 0;
        return;
    }
    memmove(d->buf, d->buf + n, d->used - n);
    d->used -= n;
}

/* Process as many complete frames as the buffer holds. */
static void drain(link_deframer_t *d, link_frame_cb_t cb, void *user)
{
    for (;;) {
        /* Find a header candidate. */
        size_t start = 0;
        while (start + 1u < d->used && !is_header_at(d->buf + start)) ++start;
        if (start != 0u) {
            d->resync_bytes += (uint32_t)start;
            drop_front(d, start);
        }
        if (d->used < LINK_HEADER_SIZE) {
            /* Keep a lone trailing first-magic byte; drop anything else. */
            if (d->used == 1u && d->buf[0] != LINK_MAGIC_DATA0 && d->buf[0] != LINK_MAGIC_TEXT0) {
                d->resync_bytes++;
                d->used = 0;
            }
            return;
        }
        const bool text = d->buf[0] == LINK_MAGIC_TEXT0;
        const size_t len = (size_t)d->buf[2] | ((size_t)d->buf[3] << 8);
        if (len == 0u || len > LINK_MAX_PAYLOAD || (!text && len < 5u)) {
            d->resync_bytes++;
            drop_front(d, 1u);
            continue;
        }
        if (d->used < LINK_HEADER_SIZE + len) return; /* wait for more bytes */
        const uint8_t *payload = d->buf + LINK_HEADER_SIZE;
        if (!text) {
            const uint32_t want = (uint32_t)payload[len - 4] | ((uint32_t)payload[len - 3] << 8) |
                                  ((uint32_t)payload[len - 2] << 16) | ((uint32_t)payload[len - 1] << 24);
            if (link_crc32(payload, len - 4u) != want) {
                /* False header or corruption: rescan from the next byte. */
                d->crc_errors++;
                drop_front(d, 1u);
                continue;
            }
        }
        d->frames++;
        if (cb) cb(text ? LINK_FRAME_TEXT : LINK_FRAME_DATA, payload, len, user);
        drop_front(d, LINK_HEADER_SIZE + len);
    }
}

void link_deframer_push(link_deframer_t *d, const uint8_t *data, size_t len, link_frame_cb_t cb, void *user)
{
    while (len != 0u) {
        size_t room = sizeof(d->buf) - d->used;
        if (room == 0u) {
            /* Buffer full without a valid frame: discard one byte and retry. */
            d->resync_bytes++;
            drop_front(d, 1u);
            room = 1u;
        }
        const size_t take = len < room ? len : room;
        memcpy(d->buf + d->used, data, take);
        d->used += take;
        data += take;
        len -= take;
        drain(d, cb, user);
    }
}
