/* adc, dac and loop. VREF+ is the 3.000 V REF3430 (U2); VDDA is 3V3A.
 *
 * DAC1_OUT1 (PA4) -> unity buffer U8 -> SMA J8.
 * DAC1_OUT2 (PA5) -> inverting stage U9 around 1.5 V, gain -13k / R(DAC,
 * 13k typ.) -> unity buffer U8 -> SMA J6. U9 holds PA5 at 1.5 V whatever the
 * code is, so PA5 says whether that loop works, without any wiring. Both need
 * the DAC output buffers off, as CubeMX sets them. */
#include "board.h"

#include "adc.h"
#include "dac.h"
#include "dma.h"
#include "tim.h"

#include <string.h>

extern DMA_HandleTypeDef hdma_adc1;

#define VREF_MV 3000
#define DMA_RAM 0x30000000u /* SRAM1, not cached */

static const char *const s_in_names[4] = {"BUF_IN1 (P1-3)", "BUF_IN2 (P1-4)", "BUF_IN3 (P2-3)", "BUF_IN4 (P2-4)"};

/* MX_DMA_Init() enables the stream interrupts; the tests poll and have no
 * handlers for them. Stopping a stream leaves its interrupt pending, so it would
 * run as soon as it is enabled, and the default handler never returns. */
static void dma_setup(void)
{
    static const IRQn_Type irqs[] = {DMA1_Stream0_IRQn, DMA1_Stream1_IRQn, DMA1_Stream2_IRQn};
    __disable_irq();
    MX_DMA_Init();
    for (unsigned i = 0; i < sizeof(irqs) / sizeof(irqs[0]); ++i) {
        HAL_NVIC_DisableIRQ(irqs[i]);
        HAL_NVIC_ClearPendingIRQ(irqs[i]);
    }
    __enable_irq();
}

/* ------------------------------------------------------------------ ADC helpers */

static bool adc1_setup(void)
{
    hadc1.Instance = ADC1;
    (void)HAL_ADC_DeInit(&hadc1);
    hadc1.Init = (ADC_InitTypeDef){0};
    hadc1.Init.ClockPrescaler = ADC_CLOCK_ASYNC_DIV2;
    hadc1.Init.Resolution = ADC_RESOLUTION_16B;
    hadc1.Init.ScanConvMode = ADC_SCAN_DISABLE;
    hadc1.Init.EOCSelection = ADC_EOC_SINGLE_CONV;
    hadc1.Init.NbrOfConversion = 1;
    hadc1.Init.ExternalTrigConv = ADC_SOFTWARE_START;
    hadc1.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    hadc1.Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    hadc1.Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;
    hadc1.Init.LeftBitShift = ADC_LEFTBITSHIFT_NONE;
    hadc1.Init.Oversampling.Ratio = 1;
    return HAL_ADC_Init(&hadc1) == HAL_OK && h7_mx_ok() &&
           HAL_ADCEx_Calibration_Start(&hadc1, ADC_CALIB_OFFSET_LINEARITY, ADC_SINGLE_ENDED) == HAL_OK;
}

/* Average of `samples` conversions in millivolts; -1 on an ADC error. */
static int32_t adc1_mv(unsigned input, unsigned samples)
{
    static const uint32_t channels[] = {ADC_CHANNEL_0,  ADC_CHANNEL_1,  ADC_CHANNEL_12,
                                        ADC_CHANNEL_13, ADC_CHANNEL_18, ADC_CHANNEL_19};
    ADC_ChannelConfTypeDef c = {0};
    c.Channel = channels[input];
    c.Rank = ADC_REGULAR_RANK_1;
    c.SamplingTime = ADC_SAMPLETIME_810CYCLES_5; /* the bare DAC pins are 13 k sources */
    c.SingleDiff = ADC_SINGLE_ENDED;
    c.OffsetNumber = ADC_OFFSET_NONE;
    c.OffsetSignedSaturation = DISABLE;
    if (HAL_ADC_ConfigChannel(&hadc1, &c) != HAL_OK) return -1;
    uint32_t sum = 0;
    for (unsigned i = 0; i < samples; ++i) {
        if (HAL_ADC_Start(&hadc1) != HAL_OK || HAL_ADC_PollForConversion(&hadc1, 10u) != HAL_OK) return -1;
        sum += HAL_ADC_GetValue(&hadc1);
    }
    return (int32_t)((uint64_t)sum * VREF_MV / samples / 65535u);
}

/* ------------------------------------------------------------------ adc */

static bool adc3_raw(ADC_HandleTypeDef *h, uint32_t channel, uint32_t *raw)
{
    ADC_ChannelConfTypeDef c = {0};
    c.Channel = channel;
    c.Rank = ADC_REGULAR_RANK_1;
    c.SamplingTime = ADC3_SAMPLETIME_640CYCLES_5;
    c.SingleDiff = ADC_SINGLE_ENDED;
    c.OffsetNumber = ADC_OFFSET_NONE;
    c.OffsetSign = ADC3_OFFSET_SIGN_NEGATIVE;
    if (HAL_ADC_ConfigChannel(h, &c) != HAL_OK) return false;
    HAL_Delay(2u);
    uint32_t sum = 0;
    for (unsigned i = 0; i < 16u; ++i) {
        if (HAL_ADC_Start(h) != HAL_OK || HAL_ADC_PollForConversion(h, 10u) != HAL_OK) return false;
        sum += HAL_ADC_GetValue(h);
    }
    *raw = sum / 16u;
    return HAL_ADC_Stop(h) == HAL_OK; /* the HAL switches internal channels only while the ADC is off */
}

/* The factory-measured internal reference tells what VREF+ really is. */
static void check_supplies(void)
{
    static ADC_HandleTypeDef h;
    __HAL_RCC_ADC3_CLK_ENABLE();
    h.Instance = ADC3;
    h.Init.ClockPrescaler = ADC_CLOCK_ASYNC_DIV2;
    h.Init.Resolution = ADC_RESOLUTION_12B;
    h.Init.DataAlign = ADC3_DATAALIGN_RIGHT;
    h.Init.ScanConvMode = ADC_SCAN_DISABLE;
    h.Init.EOCSelection = ADC_EOC_SINGLE_CONV;
    h.Init.NbrOfConversion = 1;
    h.Init.ExternalTrigConv = ADC_SOFTWARE_START;
    h.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    h.Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    h.Init.SamplingMode = ADC_SAMPLING_MODE_NORMAL;
    h.Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;
    h.Init.Oversampling.Ratio = ADC3_OVERSAMPLING_RATIO_2;
    uint32_t vrefint = 0, vbat = 0;
    const bool ok = HAL_ADC_Init(&h) == HAL_OK &&
                    HAL_ADCEx_Calibration_Start(&h, ADC_CALIB_OFFSET, ADC_SINGLE_ENDED) == HAL_OK &&
                    adc3_raw(&h, ADC_CHANNEL_VREFINT, &vrefint) && adc3_raw(&h, ADC_CHANNEL_VBAT, &vbat);
    (void)HAL_ADC_DeInit(&h);
    if (!spk_check(ok && vrefint != 0u, "ADC3 converts")) return;
    uint32_t cal = *VREFINT_CAL_ADDR; /* taken at 3.3 V; 12 or 16 bits depending on the part */
    if (cal > 4095u) cal >>= 4;
    const int32_t vref = (int32_t)(cal * 3300u / vrefint);
    spk_check(spk_within(vref, VREF_MV, 75), "VREF+ (U2, REF3430) " SPK_V_FMT " (expected 3.000 +/- 0.075)", SPK_V(vref));
    const int32_t rail = (int32_t)(vbat * 4u * VREF_MV / 4095u);
    spk_check(spk_within(rail, 3300, 165), "3V3D rail (VBAT pin) " SPK_V_FMT " (expected 3.300 +/- 0.165)", SPK_V(rail));
}

/* Charge the 10 nF output capacitor through the MCU's weak pull resistors,
 * then convert at once. A working buffer amplifier (47 ohm) overrides the
 * pull; without one the reading follows it. IN1/IN2 are on the analog-only
 * pads PA0_C/PA1_C and are reached through the PA0/PA1 switches. */
static int32_t pulled_mv(unsigned input, uint32_t pull)
{
    static GPIO_TypeDef *const ports[4] = {GPIOA, GPIOA, GPIOC, GPIOC};
    static const uint16_t pins[4] = {GPIO_PIN_0, GPIO_PIN_1, GPIO_PIN_2, GPIO_PIN_3};
    GPIO_InitTypeDef g = {0};
    g.Pin = pins[input];
    g.Mode = GPIO_MODE_INPUT;
    g.Pull = pull;
    if (input == 0u) HAL_SYSCFG_AnalogSwitchConfig(SYSCFG_SWITCH_PA0, SYSCFG_SWITCH_PA0_CLOSE);
    if (input == 1u) HAL_SYSCFG_AnalogSwitchConfig(SYSCFG_SWITCH_PA1, SYSCFG_SWITCH_PA1_CLOSE);
    HAL_GPIO_Init(ports[input], &g);
    HAL_Delay(5u);
    g.Mode = GPIO_MODE_ANALOG;
    g.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(ports[input], &g);
    const int32_t mv = adc1_mv(input, 1u);
    HAL_SYSCFG_AnalogSwitchConfig(SYSCFG_SWITCH_PA0, SYSCFG_SWITCH_PA0_OPEN);
    HAL_SYSCFG_AnalogSwitchConfig(SYSCFG_SWITCH_PA1, SYSCFG_SWITCH_PA1_OPEN);
    return mv;
}

/* The application's path: TIM6 at 1 kHz triggers a 4-channel scan into a DMA ring. */
static void check_dma_scan(void)
{
    dma_setup();
    (void)HAL_ADC_DeInit(&hadc1);
    MX_ADC1_Init();
    MX_TIM6_Init();
    const uint32_t length = 4096u;
    const bool ok = h7_mx_ok() && HAL_ADC_Start_DMA(&hadc1, (uint32_t *)DMA_RAM, length) == HAL_OK &&
                    HAL_TIM_Base_Start(&htim6) == HAL_OK;
    HAL_Delay(200u);
    const uint32_t done = length - __HAL_DMA_GET_COUNTER(&hdma_adc1);
    (void)HAL_TIM_Base_Stop(&htim6);
    (void)HAL_ADC_Stop_DMA(&hadc1);
    spk_check(ok && spk_within((int32_t)done, 800, 16), "TIM6 -> ADC1 -> DMA: %lu samples in 200 ms (expected 800)",
              (unsigned long)done);
}

/* The same path, faster and faster up to what the application allows
 * (H7_CAPTURE_RATE_MAX_HZ), and then to the limit of a 4-channel scan: a trigger
 * that comes before the scan is done is lost, so the ring fills too slowly. */
/* One timed run of that path: `length` samples (length / 4 scans) at `rate`
 * scans per second into SRAM1. us: how long until the DMA was done. */
static bool adc_scan_at(uint32_t rate, uint32_t length, uint32_t expected_us, uint32_t *us)
{
    (void)HAL_ADC_DeInit(&hadc1);
    MX_ADC1_Init();
    MX_TIM6_Init();
    const uint32_t clk = 2u * HAL_RCC_GetPCLK1Freq() / rate, psc = clk / 65536u + 1u;
    __HAL_TIM_SET_PRESCALER(&htim6, psc - 1u);
    __HAL_TIM_SET_AUTORELOAD(&htim6, clk / psc - 1u);
    htim6.Instance->EGR = TIM_EGR_UG;
    bool ok = h7_mx_ok() && HAL_ADC_Start_DMA(&hadc1, (uint32_t *)DMA_RAM, length) == HAL_OK;
    __HAL_DMA_CLEAR_FLAG(&hdma_adc1, __HAL_DMA_GET_TC_FLAG_INDEX(&hdma_adc1));
    const uint32_t start = DWT->CYCCNT, limit = expected_us * 2u + 1000u, mhz = SystemCoreClock / 1000000u;
    ok = ok && HAL_TIM_Base_Start(&htim6) == HAL_OK;
    *us = 0;
    while (ok && __HAL_DMA_GET_FLAG(&hdma_adc1, __HAL_DMA_GET_TC_FLAG_INDEX(&hdma_adc1)) == 0u &&
           (*us = (DWT->CYCCNT - start) / mhz) < limit) {
    }
    (void)HAL_TIM_Base_Stop(&htim6);
    (void)HAL_ADC_Stop_DMA(&hadc1);
    return ok;
}

/* The same path, faster and faster up to what the application allows
 * (H7_CAPTURE_RATE_MAX_HZ), and then to the limit of a 4-channel scan: a trigger
 * that comes before the scan is done is lost, so the ring fills too slowly. */
static const uint32_t s_adc_rates[] = {1000u, 5000u, 10000u, 20000u, 50000u, 80000u};
#define ADC_MAX_HZ 80000u
#define ADC_LENGTH 4096u /* 1024 scans */

static spk_step_t adc_rate_step(void *ctx, unsigned s)
{
    (void)ctx;
    const uint32_t rate = s_adc_rates[s];
    const uint32_t expected_us = (uint32_t)(1000000ull * (ADC_LENGTH / 4u) / rate);
    spk_doing("%lu Hz: sampling all four inputs", (unsigned long)rate);
    uint32_t us = 0;
    const bool ok = adc_scan_at(rate, ADC_LENGTH, expected_us, &us);
    return spk_check(ok && spk_within((int32_t)us, (int32_t)expected_us, (int32_t)(expected_us / 100u + 20u)),
                     "%lu Hz x 4 inputs: 1024 scans in %lu us (expected %lu)", (unsigned long)rate, (unsigned long)us,
                     (unsigned long)expected_us)
               ? SPK_STEP_PASS
               : SPK_STEP_FAIL;
}

static void adc_rate_sweep(void)
{
    const spk_sweep_t sweep = {.what = "ADC scan rate", .rates = s_adc_rates,
                               .count = sizeof(s_adc_rates) / sizeof(s_adc_rates[0]), .max_rate = ADC_MAX_HZ,
                               .must_pass = sizeof(s_adc_rates) / sizeof(s_adc_rates[0]), .khz = false,
                               .step = adc_rate_step, .ctx = NULL};
    (void)spk_sweep(&sweep);
}

/* For the adc benchmark: samples (4 per scan) at rate_hz samples per second. */
uint32_t h7_adc_capture(uint16_t *buf, uint32_t samples, uint32_t rate_hz)
{
    if (samples > ADC_LENGTH) samples = ADC_LENGTH;
    const uint32_t scans = rate_hz / 4u;
    const uint32_t expected_us = (uint32_t)(1000000ull * (samples / 4u) / scans);
    uint32_t us = 0;
    if (!adc_scan_at(scans, samples, expected_us, &us) || us >= expected_us * 2u + 1000u) return 0u;
    SCB_InvalidateDCache_by_Addr((uint32_t *)DMA_RAM, (int32_t)(samples * 2u));
    memcpy(buf, (const void *)DMA_RAM, samples * 2u);
    return samples;
}

void test_adc_run(void)
{
    if (!h7_clock_ok()) {
        spk_check(false, "needs the 25 MHz oscillator (ADC clock comes from PLL2)");
        return;
    }
    spk_doing("measuring VREF+ and the 3V3D rail");
    check_supplies();
    spk_doing("sampling all inputs for 200 ms");
    check_dma_scan();
    adc_rate_sweep();
    if (!spk_check(adc1_setup(), "ADC1 initialises and calibrates")) return;
    for (unsigned i = 0; i < 4u; ++i) {
        const int32_t up = pulled_mv(i, GPIO_PULLUP), down = pulled_mv(i, GPIO_PULLDOWN);
        const int32_t delta = up > down ? up - down : down - up;
        spk_check(up >= 0 && down >= 0 && delta < 400, "%s buffer amplifier drives the ADC (moves %ld mV, limit 400)",
                  s_in_names[i], (long)delta);
    }
    spk_info("the voltages follow below; apply known ones to P1/P2 (0 to 3 V) to check accuracy");
}

void test_adc_live(void)
{
    static uint32_t last;
    if (HAL_GetTick() - last < 1000u) return;
    last = HAL_GetTick();
    int32_t v[4];
    for (unsigned i = 0; i < 4u; ++i) v[i] = adc1_mv(i, 64u);
    spk_printf("adc: IN1 " SPK_V_FMT "  IN2 " SPK_V_FMT "  IN3 " SPK_V_FMT "  IN4 " SPK_V_FMT "\r\n", SPK_V(v[0]),
               SPK_V(v[1]), SPK_V(v[2]), SPK_V(v[3]));
}

/* ------------------------------------------------------------------ dac */

static bool dac_setup(void)
{
    dma_setup();
    MX_DAC1_Init();
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_1); /* the mode may only change while a channel is off */
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_2);
    DAC_ChannelConfTypeDef c = {0};
    c.DAC_SampleAndHold = DAC_SAMPLEANDHOLD_DISABLE;
    c.DAC_Trigger = DAC_TRIGGER_NONE;
    c.DAC_OutputBuffer = DAC_OUTPUTBUFFER_DISABLE;
    c.DAC_ConnectOnChipPeripheral = DAC_CHIPCONNECT_DISABLE;
    c.DAC_UserTrimming = DAC_TRIMMING_FACTORY;
    return h7_mx_ok() && HAL_DAC_ConfigChannel(&hdac1, &c, DAC_CHANNEL_1) == HAL_OK &&
           HAL_DAC_ConfigChannel(&hdac1, &c, DAC_CHANNEL_2) == HAL_OK && HAL_DAC_Start(&hdac1, DAC_CHANNEL_1) == HAL_OK &&
           HAL_DAC_Start(&hdac1, DAC_CHANNEL_2) == HAL_OK;
}

static void dac_mv(uint32_t channel, int32_t mv)
{
    (void)HAL_DAC_SetValue(&hdac1, channel, DAC_ALIGN_12B_R, (uint32_t)(mv * 4095 / VREF_MV));
}

static bool analog_ready(void)
{
    if (!h7_clock_ok()) return spk_check(false, "needs the 25 MHz oscillator (ADC clock comes from PLL2)");
    return spk_check(adc1_setup() && dac_setup(), "ADC1 and DAC1 initialise");
}

static bool s_dac_live;

/* Both DACs from DMA, up to the 1 MS/s the application uses at most. The DAC
 * reports an underrun when the next value comes too late. */
static const uint32_t s_dac_rates[] = {10000u, 100000u, 250000u, 500000u, 1000000u};
#define DAC_MAX_RATE 1000000u

static spk_step_t dac_rate_step(void *ctx, unsigned s)
{
    uint16_t *const table = ctx;
    const uint32_t rate = s_dac_rates[s];
    const uint32_t period = 2u * HAL_RCC_GetPCLK1Freq() / rate;
    spk_doing("%lu samples/s on both DACs", (unsigned long)rate);
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_1);
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_2);
    MX_DAC1_Init();
    MX_TIM2_Init();
    MX_TIM4_Init();
    __HAL_TIM_SET_AUTORELOAD(&htim2, period - 1u);
    __HAL_TIM_SET_AUTORELOAD(&htim4, period - 1u);
    DAC1->SR = DAC_SR_DMAUDR1 | DAC_SR_DMAUDR2;
    const bool ok = HAL_DAC_Start_DMA(&hdac1, DAC_CHANNEL_1, (uint32_t *)table, 100u, DAC_ALIGN_12B_R) == HAL_OK &&
                    HAL_DAC_Start_DMA(&hdac1, DAC_CHANNEL_2, (uint32_t *)table, 100u, DAC_ALIGN_12B_R) == HAL_OK &&
                    HAL_TIM_Base_Start(&htim2) == HAL_OK && HAL_TIM_Base_Start(&htim4) == HAL_OK && h7_mx_ok();
    uint32_t seen1 = 0, seen2 = 0; /* both must move */
    const uint32_t first1 = DAC1->DOR1, first2 = DAC1->DOR2, t0 = HAL_GetTick();
    while (HAL_GetTick() - t0 < 50u) {
        seen1 |= DAC1->DOR1 ^ first1;
        seen2 |= DAC1->DOR2 ^ first2;
    }
    const uint32_t late = DAC1->SR & (DAC_SR_DMAUDR1 | DAC_SR_DMAUDR2);
    (void)HAL_TIM_Base_Stop(&htim2);
    (void)HAL_TIM_Base_Stop(&htim4);
    (void)HAL_DAC_Stop_DMA(&hdac1, DAC_CHANNEL_1);
    (void)HAL_DAC_Stop_DMA(&hdac1, DAC_CHANNEL_2);
    return spk_check(ok && late == 0u && seen1 != 0u && seen2 != 0u, "%lu samples/s on both DACs: %s", (unsigned long)rate,
                     late != 0u ? "a value came too late" : seen1 == 0u || seen2 == 0u ? "the output does not change" : "ok")
               ? SPK_STEP_PASS
               : SPK_STEP_FAIL;
}

/* Both DACs from DMA, up to the 1 MS/s the application uses at most. The DAC
 * reports an underrun when the next value comes too late. */
static void dac_rate_sweep(void)
{
    uint16_t *const table = (uint16_t *)(DMA_RAM + 0x4000u);
    for (unsigned i = 0; i < 100u; ++i) table[i] = (uint16_t)(1024u + 20u * (i < 50u ? i : 100u - i));
    const spk_sweep_t sweep = {.what = "DAC rate", .rates = s_dac_rates, .count = sizeof(s_dac_rates) / sizeof(s_dac_rates[0]),
                               .max_rate = DAC_MAX_RATE, .must_pass = sizeof(s_dac_rates) / sizeof(s_dac_rates[0]),
                               .khz = false, .step = dac_rate_step, .ctx = table};
    (void)spk_sweep(&sweep);
}

void test_dac_run(void)
{
    if (!analog_ready()) return;
    static const int32_t levels[] = {750, 1500, 2250};
    for (unsigned i = 0; i < 3u; ++i) {
        dac_mv(DAC_CHANNEL_1, levels[i]);
        HAL_Delay(5u);
        const int32_t got = adc1_mv(H7_ADC_DAC1_PIN, 16u);
        spk_check(spk_within(got, levels[i], 60), "DAC1 pin set to " SPK_V_FMT ", reads " SPK_V_FMT, SPK_V(levels[i]),
                  SPK_V(got));
    }
    for (unsigned i = 0; i < 3u; ++i) {
        dac_mv(DAC_CHANNEL_2, levels[i]);
        HAL_Delay(5u);
        const int32_t got = adc1_mv(H7_ADC_DAC2_PIN, 16u);
        spk_check(spk_within(got, 1500, 150), "DAC2 amplifier (U9) holds its input at " SPK_V_FMT " (expected 1.500) for "
                  SPK_V_FMT, SPK_V(got), SPK_V(levels[i]));
    }
    dac_rate_sweep();
    s_dac_live = true;
    spk_info("the output buffers (U8) are only checked by the loop test or on a scope:");
    spk_info("J8: 1 kHz sine, 0.5 to 2.5 V. J6: 1 kHz triangle around 1.5 V (inverted, about 2 V p-p)");
}

void test_dac_live(void)
{
    if (!s_dac_live) return;
    s_dac_live = false;
    /* 100 points at 100 kHz, through TIM2/TIM4 and DMA as in the application. */
    static const uint16_t quarter[26] = {0,   63,  125, 187, 249, 309, 368, 426, 482, 536, 588, 637, 685,
                                         729, 771, 809, 844, 876, 905, 930, 951, 969, 982, 992, 998, 1000};
    uint16_t *const sine = (uint16_t *)(DMA_RAM + 0x4000u), *const triangle = sine + 100;
    for (unsigned i = 0; i < 100u; ++i) {
        const unsigned k = i % 50u, q = quarter[k <= 25u ? k : 50u - k];
        const int32_t s = 1500 + (i < 50u ? (int32_t)q : -(int32_t)q);
        const int32_t t = 500 + (int32_t)(i < 50u ? i : 100u - i) * 40;
        sine[i] = (uint16_t)(s * 4095 / VREF_MV);
        triangle[i] = (uint16_t)(t * 4095 / VREF_MV);
    }
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_1);
    (void)HAL_DAC_Stop(&hdac1, DAC_CHANNEL_2);
    MX_DAC1_Init();
    MX_TIM2_Init();
    MX_TIM4_Init();
    const bool ok = HAL_DAC_Start_DMA(&hdac1, DAC_CHANNEL_1, (uint32_t *)sine, 100u, DAC_ALIGN_12B_R) == HAL_OK &&
                    HAL_DAC_Start_DMA(&hdac1, DAC_CHANNEL_2, (uint32_t *)triangle, 100u, DAC_ALIGN_12B_R) == HAL_OK &&
                    HAL_TIM_Base_Start(&htim2) == HAL_OK && HAL_TIM_Base_Start(&htim4) == HAL_OK && h7_mx_ok();
    spk_printf("dac: waveforms %s on J8 and J6\r\n", ok ? "running" : "FAILED TO START");
}

/* ------------------------------------------------------------------ loop */

void test_loop_run(void)
{
    spk_info("wire J8 (DAC1) to P1-3 and P2-3, and J6 (DAC2) to P1-4 and P2-4; nothing else on P1/P2");
    if (!analog_ready()) return;
    static const int32_t levels[] = {600, 1050, 1500, 1950, 2400};
    enum { N = sizeof(levels) / sizeof(levels[0]) };
    int32_t v[4][N];
    spk_doing("setting five levels and reading them back");
    for (unsigned k = 0; k < N; ++k) {
        dac_mv(DAC_CHANNEL_1, levels[k]);
        dac_mv(DAC_CHANNEL_2, levels[k]);
        HAL_Delay(10u);
        for (unsigned i = 0; i < 4u; ++i) v[i][k] = adc1_mv(i, 32u);
    }
    for (unsigned i = 0; i < 4u; ++i) {
        const bool inverted = i % 2u == 1u; /* IN2 and IN4 are on DAC2 */
        bool ok = true;
        for (unsigned k = 0; k < N; ++k) {
            if (!inverted) {
                ok = ok && spk_within(v[i][k], levels[k], 60);
            } else {
                /* The gain depends on the DAC's output resistance (10.3k to 16k). */
                const int32_t in = 1500 - levels[k], out = v[i][k] - 1500;
                ok = ok && (in == 0 ? spk_within(out, 0, 150)
                                    : (in > 0) == (out > 0) && spk_within(out, in, (in > 0 ? in : -in) * 35 / 100 + 100));
            }
        }
        spk_check(ok, "%s follows %s", s_in_names[i], inverted ? "J6 (inverted)" : "J8");
        spk_info("set 0.600 1.050 1.500 1.950 2.400, read %ld %ld %ld %ld %ld mV", (long)v[i][0], (long)v[i][1],
                 (long)v[i][2], (long)v[i][3], (long)v[i][4]);
    }
}
