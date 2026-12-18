/* stdin: "<ms> <temp>" per line ("nan" = unreadable); stdout: "<step> <critical>" after each. */
#include "h7_thermal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    h7_thermal_state_t s;
    memset(&s, 0, sizeof(s));
    char line[64], word[32];
    unsigned long ms = 0;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        if (sscanf(line, "%lu %31s", &ms, word) != 2) return 2;
        float t = strcmp(word, "nan") == 0 ? NAN : 0.0f;
        if (!isnan(t) && sscanf(word, "%f", &t) != 1) return 2;
        const unsigned step = h7_thermal_decide(&s, t, (uint32_t)ms);
        printf("%u %d\n", step, (int)s.critical);
    }
    for (uint8_t i = 0; i < H7_THERMAL_STEPS; ++i)
        printf("map %u %lu %lu\n", (unsigned)i, (unsigned long)h7_thermal_cpu_divider(i),
               (unsigned long)h7_thermal_idle_quarters(i));
    return 0;
}
