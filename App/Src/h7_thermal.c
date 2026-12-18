/* Thermal protection: see h7_thermal.h. */
#include "h7_thermal.h"

#include <math.h>

uint32_t h7_thermal_cpu_divider(uint8_t step)
{
    return step == 0u ? 1u : 2u;
}

uint32_t h7_thermal_idle_quarters(uint8_t step)
{
    return step <= 1u ? 0u : (uint32_t)step - 1u;
}

h7_thermal_restart_t h7_thermal_restart_action(bool marker, bool dts_ok, float dts_c)
{
    if (!marker) return H7_THERMAL_RESTART_NONE;
    return dts_ok && dts_c >= H7_THERMAL_RESTART_C ? H7_THERMAL_RESTART_POWER_DOWN : H7_THERMAL_RESTART_REPORT;
}

uint8_t h7_thermal_decide(h7_thermal_state_t *s, float t, float dts, uint32_t now)
{
    const uint8_t slowest = H7_THERMAL_STEPS - 1u;
    const bool first = !s->started;
    const uint32_t since = first ? UINT32_MAX : now - s->last_change_ms;
    s->started = true;
    s->critical = false;
    bool hot = false, limit = false, cool = false;
    const bool was_over = s->over_critical;
    s->over_critical = false;
    if (isnan(t)) {
        if (s->bad_reads < H7_THERMAL_BAD_READS_MAX) s->bad_reads++;
        hot = s->bad_reads >= H7_THERMAL_BAD_READS_MAX;
    } else {
        s->bad_reads = 0u;
        if (first || isnan(s->max_c) || t > s->max_c) s->max_c = t;
        s->over_critical = t >= H7_THERMAL_CRITICAL_C;
        if (s->over_critical && (was_over || (!isnan(dts) && dts >= H7_THERMAL_CRITICAL_C))) {
            s->critical = true;
            if (s->step != slowest) {
                s->step = slowest;
                s->last_change_ms = now;
            }
            return s->step;
        }
        hot = t >= H7_THERMAL_HOT_C;
        limit = t >= H7_THERMAL_LIMIT_C;
        cool = t <= H7_THERMAL_COOL_C;
    }
    if (hot && s->step < slowest && (limit || since >= H7_THERMAL_DOWN_HOLD_MS)) {
        s->step++;
        s->last_change_ms = now;
    } else if (cool && s->step > 0u && since >= H7_THERMAL_UP_HOLD_MS) {
        s->step--;
        s->last_change_ms = now;
    }
    return s->step;
}

#if !defined(H7_THERMAL_HOST_TEST)
#include "adc_codec.h"
#include "capture.h"
#include "dac_out.h"
#include "dts.h"
#include "h7_boot_info.h"
#include "h7_telemetry.h"
#include "sedsnet_ids.h"
#include "stm32h7xx_hal.h"

#include <stdio.h>
#include <string.h>

#define IDLE_STACK 1024u
#define IDLE_PRIORITY 1u /* above every other thread: while it sleeps, none of them runs */
/* RTC backup register 30: "the last power-down was thermal" (BKP31R belongs to
 * the memory clock trial). */
#define SHUTDOWN_MAGIC 0x54484F54u /* "THOT" */
/* Longest wait for the capture to close its SD file before powering down. */
#define EMERGENCY_WAIT_MS 2000u

static h7_thermal_state_t s_state = {.max_c = NAN};
static volatile uint32_t s_idle_quarters;
static bool s_after_shutdown;
static TX_THREAD s_idle_thread;

uint32_t h7_cpu_hz(void)
{
    return SystemCoreClock;
}

uint8_t h7_thermal_step(void)
{
    return s_state.step;
}

/* CPU at sys_ck / cpu_div with the AHB kept at sys_ck / 2. The two prescalers
 * are written one at a time, in the order that only ever lowers the AHB clock
 * on the way (slower: D1CPRE then HPRE; faster: HPRE then D1CPRE), so the
 * buses never run above their maximum. SysTick counts CPU cycles (the ThreadX
 * tick), so its reload follows. */
static void write_d1cfgr(uint32_t mask, uint32_t value)
{
    RCC->D1CFGR = (RCC->D1CFGR & ~mask) | value;
    while ((RCC->D1CFGR & mask) != value) {
    }
}

static void set_cpu_divider(uint32_t cpu_div)
{
    const uint32_t want = cpu_div == 2u ? (RCC_SYSCLK_DIV2 | RCC_HCLK_DIV1) : (RCC_SYSCLK_DIV1 | RCC_HCLK_DIV2);
    const uint32_t mask = RCC_D1CFGR_D1CPRE | RCC_D1CFGR_HPRE;
    if ((RCC->D1CFGR & mask) == want) return;
    const uint32_t old_mhz = SystemCoreClock / 1000000u, primask = __get_PRIMASK();
    __disable_irq();
    if (cpu_div == 2u) {
        write_d1cfgr(RCC_D1CFGR_D1CPRE, RCC_SYSCLK_DIV2);
        write_d1cfgr(RCC_D1CFGR_HPRE, RCC_HCLK_DIV1);
    } else {
        write_d1cfgr(RCC_D1CFGR_HPRE, RCC_HCLK_DIV2);
        write_d1cfgr(RCC_D1CFGR_D1CPRE, RCC_SYSCLK_DIV1);
    }
    (void)HAL_RCC_GetHCLKFreq(); /* recomputes SystemCoreClock from the registers */
    SysTick->LOAD = (SysTick->LOAD + 1u) / old_mhz * (SystemCoreClock / 1000000u) - 1u;
    SysTick->VAL = 0u;
    __set_PRIMASK(primask);
}

/* Sleeps the CPU for the configured share of every H7_THERMAL_IDLE_PERIOD_MS.
 * WFI wakes for each interrupt (DMA, USB, the 1 ms tick); the handler runs and
 * the CPU sleeps again until the share is over. */
static VOID idle_thread_entry(ULONG arg)
{
    (void)arg;
    for (;;) {
        const uint32_t quarters = s_idle_quarters;
        if (quarters == 0u) {
            tx_thread_sleep(H7_THERMAL_PERIOD_MS);
            continue;
        }
        const uint32_t sleep_ms = H7_THERMAL_IDLE_PERIOD_MS * quarters / 4u;
        const ULONG end = tx_time_get() + sleep_ms;
        while ((LONG)(end - tx_time_get()) > 0) __WFI();
        tx_thread_sleep(H7_THERMAL_IDLE_PERIOD_MS - sleep_ms);
    }
}

UINT h7_thermal_threadx_init(TX_BYTE_POOL *byte_pool)
{
    VOID *stack = NULL;
    UINT st = tx_byte_allocate(byte_pool, &stack, IDLE_STACK, TX_NO_WAIT);
    if (st != TX_SUCCESS) return st;
    return tx_thread_create(&s_idle_thread, "thermal", idle_thread_entry, 0, stack, IDLE_STACK, IDLE_PRIORITY,
                            IDLE_PRIORITY, TX_NO_TIME_SLICE, TX_AUTO_START);
}

/* Starts IWDG1, or re-arms it if it runs: 32 kHz LSI / 64 (PR 4) x 2000 =
 * 4 s, the same as MX_IWDG1_Init and the LaunchCore bootloader. The reset that
 * ends Standby stops a watchdog started by software, so a power-down from the
 * start-up check would otherwise never wake up. No option bytes. */
static void arm_watchdog(void)
{
    IWDG1->KR = 0xCCCCu; /* start (no effect if it runs) */
    IWDG1->KR = 0x5555u; /* unlock PR/RLR */
    IWDG1->PR = 4u;
    IWDG1->RLR = 2000u;
    for (uint32_t i = 0; i < 1000000u && (IWDG1->SR & (IWDG_SR_PVU | IWDG_SR_RVU)) != 0u; ++i) {
    }
    IWDG1->KR = 0xAAAAu; /* reload with the new values */
}

/* Standby: the lowest power the chip has. Only a reset (the watchdog, NRST or
 * power) wakes it, so every interrupt source is switched off first. */
/* RTC->BKP30R = "THOT", with the backup domain made writable here. */
static void set_marker(void)
{
    __HAL_RCC_RTC_CLK_ENABLE();
    SET_BIT(PWR->CR1, PWR_CR1_DBP); /* backup domain writable */
    for (uint32_t i = 0; i < 100000u && (PWR->CR1 & PWR_CR1_DBP) == 0u; ++i) {
    }
    RTC->BKP30R = SHUTDOWN_MAGIC;
}

static void power_down(void)
{
    __disable_irq();
    set_marker();
    arm_watchdog();
    SysTick->CTRL = 0u;
    SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk | SCB_ICSR_PENDSVCLR_Msk; /* or WFI returns at once */
    for (uint32_t i = 0; i < sizeof(NVIC->ICER) / sizeof(NVIC->ICER[0]); ++i) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }
    (void)HAL_PWREx_ClearWakeupFlag(PWR_WAKEUP_FLAG_ALL);
    SET_BIT(PWR->CPUCR, PWR_CPUCR_CSSF);
    for (;;) HAL_PWR_EnterSTANDBYMode();
}

static float hottest(const h7_sensor_readings_t *r)
{
    if (isnan(r->dts_c)) return r->adc_c;
    if (isnan(r->adc_c)) return r->dts_c;
    return r->dts_c > r->adc_c ? r->dts_c : r->adc_c;
}

void h7_thermal_boot_check(void)
{
    /* A LaunchCore 3.3 bootloader checks first, clears the marker and says so
     * in boot-info; an older one leaves the marker for this check. */
    if (h7_boot_after_thermal_shutdown()) s_after_shutdown = true;
    const bool marker = RTC->BKP30R == SHUTDOWN_MAGIC;
    if (!marker) return;
    int32_t t = 0;
    /* The DTS needs a moment after HAL_DTS_Start() for its first value. */
    for (int i = 0; i < 20 && HAL_DTS_GetTemperature(&hdts, &t) != HAL_OK; ++i) HAL_Delay(1);
    const bool dts_ok = HAL_DTS_GetTemperature(&hdts, &t) == HAL_OK;
    if (h7_thermal_restart_action(marker, dts_ok, (float)t) == H7_THERMAL_RESTART_POWER_DOWN) power_down();
    RTC->BKP30R = 0u;
    s_after_shutdown = true;
}

static void stop_outputs(void)
{
    uint8_t cmd[ADC_COMMAND_SIZE];
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = ADC_CODEC_VERSION;
    cmd[1] = ADC_CAP_OP_STOP;
    if (capture_state() != ADC_CAP_STATE_IDLE) (void)capture_submit_command(cmd, sizeof(cmd));
    dac_out_all_off();
}

static void emergency(float t)
{
    const int tenths = (int)lroundf(t * 10.0f);
    char text[96];
    (void)snprintf(text, sizeof(text), "H7 CRITICAL: chip at %d.%d C (limit %d C), powering down", tenths / 10,
                   tenths % 10, (int)H7_THERMAL_CRITICAL_C);
    set_marker(); /* first: a watchdog reset during the wait below still restarts as a thermal shutdown */
    stop_outputs();
    set_cpu_divider(2u);
    s_idle_quarters = 0u; /* the other threads get all of the 260 MHz CPU to finish */
    h7_log("thermal: %s", text);
    (void)h7_tel_publish_string(SEDS_DT_GENERIC_ERROR, text); /* only goes out with a USB host */
    /* Let the capture close its SD file (STOPPING -> IDLE) and the telemetry
     * thread send the message, at most EMERGENCY_WAIT_MS. */
    for (uint32_t waited = 0; waited < EMERGENCY_WAIT_MS && capture_state() != ADC_CAP_STATE_IDLE; waited += 10u)
        tx_thread_sleep(10);
    tx_thread_sleep(300);
    power_down();
}

void h7_thermal_poll(const h7_sensor_readings_t *r, uint32_t now)
{
    const float t = hottest(r);
    const uint8_t was = s_state.step;
    const uint8_t step = h7_thermal_decide(&s_state, t, r->dts_c, now);
    if (s_state.critical) emergency(t);
    const int tenths = isnan(t) ? 0 : (int)lroundf(t * 10.0f);
    if (step == was) return;
    /* Slower: sleep first, then the clock. Faster: the other way round. */
    if (step > was) s_idle_quarters = h7_thermal_idle_quarters(step);
    set_cpu_divider(h7_thermal_cpu_divider(step));
    if (step < was) s_idle_quarters = h7_thermal_idle_quarters(step);
    const unsigned awake = 100u - 25u * (unsigned)h7_thermal_idle_quarters(step);
    if (isnan(t))
        h7_log("thermal: temperature unreadable: step %u, CPU %lu MHz, %u%% awake", (unsigned)step,
               (unsigned long)(SystemCoreClock / 1000000u), awake);
    else
        h7_log("thermal: %d.%d C: step %u, CPU %lu MHz, %u%% awake", tenths / 10, tenths % 10, (unsigned)step,
               (unsigned long)(SystemCoreClock / 1000000u), awake);
}

static void put_c(uint8_t *p, float c)
{
    const int32_t v = isnan(c) ? INT16_MIN : (int32_t)lroundf(c * 10.0f);
    const int16_t x = (int16_t)(v < INT16_MIN ? INT16_MIN : v > INT16_MAX ? INT16_MAX : v);
    p[0] = (uint8_t)x;
    p[1] = (uint8_t)((uint16_t)x >> 8);
}

void h7_thermal_encode_sensors(const h7_sensor_readings_t *r, uint8_t out[H7_SENSORS_WIRE_SIZE])
{
    memset(out, 0, H7_SENSORS_WIRE_SIZE);
    const float t = hottest(r);
    out[0] = 1u;
    out[1] = s_state.step;
    uint8_t flags = 0u;
    if (!isnan(r->dts_c)) flags |= 0x01u;
    if (!isnan(r->adc_c)) flags |= 0x02u;
    if (!isnan(t) && t >= H7_THERMAL_HOT_C) flags |= 0x04u;
    if (!isnan(t) && t >= H7_THERMAL_LIMIT_C) flags |= 0x08u;
    if (s_after_shutdown) flags |= 0x10u;
    if (!isnan(r->vref_v)) flags |= 0x20u;
    out[2] = flags;
    out[3] = (uint8_t)(100u - 25u * h7_thermal_idle_quarters(s_state.step));
    put_c(out + 4, r->dts_c);
    put_c(out + 6, r->adc_c);
    put_c(out + 8, s_state.max_c);
    const uint32_t mv = isnan(r->vref_v) ? 0u : (uint32_t)lroundf(r->vref_v * 1000.0f);
    out[10] = (uint8_t)mv;
    out[11] = (uint8_t)(mv >> 8);
    const uint32_t hz = SystemCoreClock;
    for (int i = 0; i < 4; ++i) out[12 + i] = (uint8_t)(hz >> (8 * i));
    put_c(out + 16, H7_THERMAL_HOT_C);
    put_c(out + 18, H7_THERMAL_LIMIT_C);
    put_c(out + 20, H7_THERMAL_CRITICAL_C);
}
#endif
