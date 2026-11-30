/* Host harness: prints each delivered frame as "<kind> <len> <crc-ok>". Input
 * on stdin: raw byte stream, pushed in pseudo-random chunk sizes. */
#include "link_framing.h"
#include <stdio.h>
#include <stdlib.h>

static void cb(link_frame_kind_t kind, const uint8_t *p, size_t len, void *u)
{
    (void)u;
    printf("%c %zu", kind == LINK_FRAME_DATA ? 'D' : 'T', len);
    for (size_t i = 0; i < len && i < 8; ++i) printf(" %02x", p[i]);
    printf("\n");
}

int main(int argc, char **argv)
{
    static uint8_t in[1 << 20];
    size_t n = fread(in, 1, sizeof(in), stdin);
    unsigned seed = argc > 1 ? (unsigned)atoi(argv[1]) : 1u;
    link_deframer_t d;
    link_deframer_init(&d);
    size_t off = 0;
    while (off < n) {
        seed = seed * 1103515245u + 12345u;
        size_t chunk = 1 + (seed >> 16) % 97;
        if (chunk > n - off) chunk = n - off;
        link_deframer_push(&d, in + off, chunk, cb, NULL);
        off += chunk;
    }
    printf("stats %u %u\n", d.frames, d.crc_errors);
    return 0;
}
