/* Temperatures and voltages: see h7_sensors.h. */
#include "h7_sensors.h"

#include <math.h>

#define CAL_TEMP1_C 30.0f   /* TS_CAL1 (RM0468, datasheet: 30 C) */
#define CAL_TEMP2_C 130.0f  /* TS_CAL2 on the STM32H72x/73x: 130 C */
#define CAL_VREF_MV 3300.0f /* both calibrated with VREF+ = 3.3 V */

bool h7_sensors_adc_calc(uint16_t ts_cal1, uint16_t ts_cal2, uint16_t vrefint_cal, uint32_t ts_raw12,
                         uint32_t vrefint_raw12, float *temp_c, float *vref_v)
{
    if (ts_cal2 <= ts_cal1 || vrefint_cal == 0u || vrefint_raw12 == 0u || ts_raw12 > 4095u || vrefint_raw12 > 4095u)
        return false;
    const bool cal16 = ts_cal2 > 4095u || vrefint_cal > 4095u;
    const float scale = cal16 ? 16.0f : 1.0f; /* readings to the calibration's resolution */
    const float vref_mv = CAL_VREF_MV * (float)vrefint_cal / ((float)vrefint_raw12 * scale);
    const float ts = (float)ts_raw12 * scale * vref_mv / CAL_VREF_MV;
    const float t = CAL_TEMP1_C + (ts - (float)ts_cal1) * (CAL_TEMP2_C - CAL_TEMP1_C) / (float)(ts_cal2 - ts_cal1);
    if (vref_mv < 1000.0f || vref_mv > 3600.0f || t < -60.0f || t > 160.0f) return false;
    *temp_c = t;
    *vref_v = vref_mv / 1000.0f;
    return true;
}

#if !defined(H7_SENSORS_HOST_TEST)
#include "dts.h"
#include "stm32h7xx_hal.h"

static ADC_HandleTypeDef s_adc3;
static bool s_adc_ok;

void h7_sensors_init(void)
{
    __HAL_RCC_ADC3_CLK_ENABLE(); /* kernel clock: the ADC mux, PLL2P, as ADC1 */
    s_adc3.Instance = ADC3;
    ADC_InitTypeDef *i = &s_adc3.Init;
    i->ClockPrescaler = ADC_CLOCK_ASYNC_DIV4;
    i->Resolution = ADC_RESOLUTION_12B;
    i->DataAlign = ADC3_DATAALIGN_RIGHT;
    i->ScanConvMode = ADC_SCAN_DISABLE;
    i->EOCSelection = ADC_EOC_SINGLE_CONV;
    i->LowPowerAutoWait = DISABLE;
    i->ContinuousConvMode = DISABLE;
    i->NbrOfConversion = 1;
    i->DiscontinuousConvMode = DISABLE;
    i->ExternalTrigConv = ADC_SOFTWARE_START;
    i->ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    i->SamplingMode = ADC_SAMPLING_MODE_NORMAL;
    i->DMAContinuousRequests = DISABLE;
    i->Overrun = ADC_OVR_DATA_OVERWRITTEN;
    i->OversamplingMode = DISABLE;
    s_adc_ok = HAL_ADC_Init(&s_adc3) == HAL_OK &&
               HAL_ADCEx_Calibration_Start(&s_adc3, ADC_CALIB_OFFSET, ADC_SINGLE_ENDED) == HAL_OK;
}

static bool convert(uint32_t channel, uint32_t *raw)
{
    ADC_ChannelConfTypeDef c = {0};
    c.Channel = channel;
    c.Rank = ADC_REGULAR_RANK_1;
    c.SamplingTime = ADC3_SAMPLETIME_640CYCLES_5; /* the sensor needs at least 9 us */
    c.SingleDiff = ADC_SINGLE_ENDED;
    c.OffsetNumber = ADC_OFFSET_NONE;
    c.OffsetSign = ADC3_OFFSET_SIGN_NEGATIVE;
    if (HAL_ADC_ConfigChannel(&s_adc3, &c) != HAL_OK || HAL_ADC_Start(&s_adc3) != HAL_OK) return false;
    const bool ok = HAL_ADC_PollForConversion(&s_adc3, 5u) == HAL_OK;
    if (ok) *raw = HAL_ADC_GetValue(&s_adc3);
    (void)HAL_ADC_Stop(&s_adc3);
    return ok;
}

void h7_sensors_read(h7_sensor_readings_t *out)
{
    int32_t t = 0;
    out->dts_c = HAL_DTS_GetTemperature(&hdts, &t) == HAL_OK ? (float)t : NAN;
    out->adc_c = NAN;
    out->vref_v = NAN;
    uint32_t ts = 0u, vrefint = 0u;
    if (s_adc_ok && convert(ADC_CHANNEL_VREFINT, &vrefint) && convert(ADC_CHANNEL_TEMPSENSOR, &ts)) {
        float c = NAN, v = NAN;
        if (h7_sensors_adc_calc(*TEMPSENSOR_CAL1_ADDR, *TEMPSENSOR_CAL2_ADDR, *VREFINT_CAL_ADDR, ts, vrefint, &c, &v)) {
            out->adc_c = c;
            out->vref_v = v;
        }
    }
}
#endif
