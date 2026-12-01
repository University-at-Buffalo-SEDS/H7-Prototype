/* Reads "uptime packets heartbeat_age connected requested" lines and prints
 * boot_confirm_decide()'s reason code for each. */
#include "boot_confirm.h"
#include <stdio.h>
int main(void)
{
    unsigned long up, pk, age;
    int conn, req;
    while (scanf("%lu %lu %lu %d %d", &up, &pk, &age, &conn, &req) == 5) {
        const boot_confirm_inputs_t in = {
            .uptime_ms = (uint32_t)up,
            .host_packets = (uint32_t)pk,
            .heartbeat_age_ms = (uint32_t)age,
            .host_connected = conn != 0,
            .requested = req != 0,
        };
        printf("%d\n", (int)boot_confirm_decide(&in));
    }
    printf("null %d\n", (int)boot_confirm_decide(NULL));
    return 0;
}
