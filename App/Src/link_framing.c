#include "link_framing.h"

#include <string.h>

uint32_t link_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; ++b) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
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
