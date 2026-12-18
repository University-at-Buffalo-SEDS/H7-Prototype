/* stdin: "ts_cal1 ts_cal2 vrefint_cal ts_raw vrefint_raw"; stdout: "ok temp vref" or "bad". */
#include "h7_sensors.h"

#include <stdio.h>

int main(void)
{
    unsigned a, b, c, d, e;
    while (scanf("%u %u %u %u %u", &a, &b, &c, &d, &e) == 5) {
        float t = 0.0f, v = 0.0f;
        if (h7_sensors_adc_calc((uint16_t)a, (uint16_t)b, (uint16_t)c, d, e, &t, &v))
            printf("ok %.2f %.4f\n", (double)t, (double)v);
        else
            printf("bad\n");
    }
    return 0;
}
