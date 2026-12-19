#pragma once
/* H7 Prototype board port of SparkCore (README.md): the hardware details the
 * tests share. Reporting, sweeps, the runner and the result protocol come
 * from SparkCore (sparkcore/sparkcore.h); the tests and their order from
 * board.json. Bare metal, no RTOS, no SEDSnet, no bootloader. Results go over
 * SWD (default, any ST-Link) and USART2 (115200 8N1), and to the LEDs. */
#include "main.h"
#include "sparkcore/modules.h"

#define H7_LED_COUNT 9u /* D2, D11, D12: R, G, B each */

/* True when no generated MX_*_Init() called Error_Handler() since last asked. */
bool h7_mx_ok(void);
/* 520 MHz from the external oscillator (false: running on the internal HSI). */
bool h7_clock_ok(void);
/* Runs the core from PLL1 at 5 MHz * n / p (buses at the firmware's ratios) and
 * re-times the console and the LEDs. 104, 1 is the firmware's 520 MHz. */
bool h7_core_clock(uint32_t n, uint32_t p);
void h7_periph_clock_init(void); /* PLL2, for ADC, SDMMC and the memories at 100 MHz */

/* ---- MPU views of the external memories (no access until a test maps them) */
void h7_map_hyperram(bool cached);
void h7_unmap_hyperram(void); /* before the controller leaves memory-mapped mode */
void h7_map_hyperflash(void);
void h7_map_hyperram_exec(void);   /* cached, code may run (memory benchmark) */
void h7_map_hyperflash_xip(void);  /* read-only, cached, code may run (memory benchmark) */
/* Memory benchmark regions (test_memory.c). */
bool h7_ram_bench_prepare(void);
void h7_ram_bench_finish(void);
bool h7_flash_bench_prepare(void);
uintptr_t h7_flash_bench_place(const void *code, uint32_t len);
void h7_flash_bench_finish(void);

/* SD card blocks for the storage benchmark (test_io.c). */
uint32_t h7_sd_scratch(uint32_t count);
bool h7_sd_read(uint32_t block, uint8_t *data, uint32_t count);
bool h7_sd_write(uint32_t block, const uint8_t *data, uint32_t count);

/* From the RNG unit (test_h7.c); false if it does not work. */
bool h7_random(uint32_t *value);

/* ---- LED engine (leds.c): software PWM from TIM7, also feeds the watchdog */
void h7_leds_start(void);
void h7_leds_pause(void); /* stops the PWM interrupt, LEDs off */
void h7_leds_mode(spk_led_mode_t mode);
void h7_leds_set(const uint8_t duty[H7_LED_COUNT]); /* SPK_LED_MANUAL */
extern volatile uint32_t g_h7_alive_ms; /* leds.c feeds the watchdog while this is recent */

/* ---- 12-bit/16-bit ADC helpers (test_analog.c), shared by adc, dac, loop */
enum { H7_ADC_IN1, H7_ADC_IN2, H7_ADC_IN3, H7_ADC_IN4, H7_ADC_DAC1_PIN, H7_ADC_DAC2_PIN };

/* ---- benchmark hooks (bench_port.c) and memory regions (port.c) */
extern const spk_bench_port_t g_h7_bench_port;
extern spk_mem_region_t g_h7_regions[];
void h7_regions_init(void);
extern const unsigned g_h7_region_count;
