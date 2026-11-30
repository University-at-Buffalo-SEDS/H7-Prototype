#include "h7_config.h"
#include <stdio.h>
#include <string.h>
int main(void)
{
    h7_config_t c, d;
    h7_config_defaults(&c);
    uint8_t w[H7_CONFIG_WIRE_SIZE];
    h7_config_encode(&c, w);
    for (unsigned i = 0; i < sizeof(w); ++i) printf("%02x", w[i]);
    printf("\n%d\n", (int)h7_config_decode(w, sizeof(w), &d));
    printf("%d\n", memcmp(&c, &d, sizeof(c)) == 0);
    w[0] = 2; printf("%d\n", (int)h7_config_decode(w, sizeof(w), &d)); w[0] = 1;
    printf("%d\n", (int)h7_config_decode(w, 63, &d));
    c.capture_rate_hz = 50001; printf("%d\n", (int)h7_config_validate(&c)); c.capture_rate_hz = 1000;
    c.sd_chunk_kib = 48; printf("%d\n", (int)h7_config_validate(&c)); c.sd_chunk_kib = 64;
    c.channel_mask = 0; printf("%d\n", (int)h7_config_validate(&c));
    return 0;
}
