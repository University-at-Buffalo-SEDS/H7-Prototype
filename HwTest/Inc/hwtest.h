#pragma once
/* H7 Prototype hardware test firmware (docs/hardware-tests.md): bare metal,
 * no RTOS, no SEDSnet, no bootloader. Results go to USART2 (ST-Link VCP,
 * 115200 8N1) and to the LEDs. */
#include "hwt_pure.h"
#include "main.h"

typedef struct {
    const char *name;
    const char *what;
    void (*run)(void);  /* pass/fail part, once */
    void (*live)(void); /* optional: polled for ever after all tests ran */
} hwt_test_t;

/* ---- reporting (main.c). A test fails if any hwt_check() was false; it is
 * skipped if it called hwt_skip() and nothing failed. */
void hwt_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool hwt_check(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void hwt_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void hwt_skip(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Prints address, data and suspect-bit details when f has errors. bus8: the
 * memory has an 8-bit bus, so name DQ lines. */
bool hwt_check_faults(const hwt_fault_t *f, bool bus8, const char *what);
/* Tells the watchdog the test is still making progress. Needed at least
 * every 10 s; hwt_printf() and friends call it. */
void hwt_alive(void);
/* True when no generated MX_*_Init() called Error_Handler() since last asked. */
bool hwt_mx_ok(void);
/* 520 MHz from the external oscillator (false: running on the internal HSI). */
bool hwt_clock_ok(void);
void hwt_delay_us(uint32_t us);

/* "1.234" from millivolts. */
#define HWT_V_FMT "%s%ld.%03ld V"
#define HWT_V(mv) ((mv) < 0 ? "-" : ""), (long)(((mv) < 0 ? -(mv) : (mv)) / 1000), \
                  (long)(((mv) < 0 ? -(mv) : (mv)) % 1000)

/* ---- MPU views of the external memories (no access until a test maps them) */
void hwt_map_hyperram(bool cached);
void hwt_map_hyperflash(void);

/* ---- LED engine (leds.c): software PWM from TIM7, also feeds the watchdog */
void hwt_leds_start(void);
void hwt_leds_pause(void); /* stops the PWM interrupt, LEDs off */
void hwt_leds_mode(hwt_led_mode_t mode);
void hwt_leds_set(const uint8_t duty[HWT_LED_COUNT]); /* HWT_LED_MANUAL */

/* ---- 12-bit/16-bit ADC helpers (test_analog.c), shared by adc, dac, loop */
enum { HWT_ADC_IN1, HWT_ADC_IN2, HWT_ADC_IN3, HWT_ADC_IN4, HWT_ADC_DAC1_PIN, HWT_ADC_DAC2_PIN };

/* ---- tests */
void test_h7_run(void);
void test_rtc_run(void);
void test_ram_run(void);
void test_flash_run(void);
void test_adc_run(void);
void test_adc_live(void);
void test_dac_run(void);
void test_dac_live(void);
void test_sd_run(void);
void test_can_run(void);
void test_header_run(void);
void test_leds_run(void);
void test_usb_run(void);
void test_uart_run(void);
void test_loop_run(void);
