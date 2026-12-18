/* stdin, one per line:
 *   "<ms> <temp> [<dts>]"  ("nan" = unreadable; dts defaults to temp) -> "<step> <critical>"
 *   "restart <marker> <dts_ok> <dts>"                                 -> "restart <action>"
 * After the input: "map <step> <cpu divider> <idle quarters>" for every step. */
#include "h7_thermal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int parse_temp(const char *word, float *out)
{
    if (strcmp(word, "nan") == 0) {
        *out = NAN;
        return 1;
    }
    return sscanf(word, "%f", out);
}

int main(void)
{
    h7_thermal_state_t s;
    memset(&s, 0, sizeof(s));
    char line[96], a[32], b[32];
    unsigned long ms = 0;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        int marker = 0, ok = 0;
        if (sscanf(line, "restart %d %d %31s", &marker, &ok, a) == 3) {
            float t = 0.0f;
            if (parse_temp(a, &t) != 1) return 2;
            printf("restart %d\n", (int)h7_thermal_restart_action(marker != 0, ok != 0, t));
            continue;
        }
        const int n = sscanf(line, "%lu %31s %31s", &ms, a, b);
        if (n < 2) return 2;
        float t = 0.0f, dts = 0.0f;
        if (parse_temp(a, &t) != 1) return 2;
        if (n == 3) {
            if (parse_temp(b, &dts) != 1) return 2;
        } else {
            dts = t;
        }
        const unsigned step = h7_thermal_decide(&s, t, dts, (uint32_t)ms);
        printf("%u %d\n", step, (int)s.critical);
    }
    for (uint8_t i = 0; i < H7_THERMAL_STEPS; ++i)
        printf("map %u %lu %lu\n", (unsigned)i, (unsigned long)h7_thermal_cpu_divider(i),
               (unsigned long)h7_thermal_idle_quarters(i));
    return 0;
}
