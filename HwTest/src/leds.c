/* LED engine (software PWM on all nine channels from TIM7), the leds test and led-fun. */
#include "board.h"


typedef struct {
    GPIO_TypeDef *port;
    uint16_t pin;
    const char *name;
    const char *pulldown;
} led_t;

static const led_t s_leds[H7_LED_COUNT] = {
    {LED1_GPIO_Port, LED1_Pin, "LED1 = D2 red", "R44"},
    {LED2_GPIO_Port, LED2_Pin, "LED2 = D2 green", "R50"},
    {LED3_GPIO_Port, LED3_Pin, "LED3 = D2 blue", "R56"},
    {LED4_GPIO_Port, LED4_Pin, "LED4 = D11 red", "R45"},
    {LED5_GPIO_Port, LED5_Pin, "LED5 = D11 green", "R51"},
    {LED6_GPIO_Port, LED6_Pin, "LED6 = D11 blue", "R57"},
    {LED7_GPIO_Port, LED7_Pin, "LED7 = D12 red", "R46"},
    {LED8_GPIO_Port, LED8_Pin, "LED8 = D12 green", "R52"},
    {LED9_GPIO_Port, LED9_Pin, "LED9 = D12 blue", "R58"},
};

#define PWM_STEP_HZ 25600u /* 128 steps: 200 Hz */
#define BLINK_MS 250u
#define UNICORN_LAPS 5u
#define RANDOM_STEP_MS 50u
#define RANDOM_MS 30000u
#define PWM_PERIOD_MS 5u
#define ALIVE_LIMIT_MS 10000u /* the longest silent step is a 6 s sector erase */

static volatile spk_led_mode_t s_mode;
static volatile uint8_t s_duty[H7_LED_COUNT];

void TIM7_IRQHandler(void)
{
    static uint32_t step, alive_seen, periods;
    TIM7->SR = 0u;
    const uint32_t now = HAL_GetTick();
    if (step == 0u) {
        if (s_mode != SPK_LED_MANUAL) {
            uint8_t duty[H7_LED_COUNT];
            spk_led_effect(s_mode, now, duty, H7_LED_COUNT);
            for (unsigned i = 0; i < H7_LED_COUNT; ++i) s_duty[i] = duty[i];
        }
        /* Not fed when a test stops making progress; a stalled bus stops this
         * interrupt as well. Timed in PWM periods and not with HAL_GetTick(),
         * which stands still when the processor is stuck in an interrupt. */
        const uint32_t alive = g_h7_alive_ms;
        periods = alive == alive_seen ? periods + 1u : 0u;
        alive_seen = alive;
        if (periods < ALIVE_LIMIT_MS / PWM_PERIOD_MS) IWDG1->KR = 0xAAAAu;
    }
    for (unsigned i = 0; i < H7_LED_COUNT; ++i)
        s_leds[i].port->BSRR = s_duty[i] > step ? (uint32_t)s_leds[i].pin : (uint32_t)s_leds[i].pin << 16;
    step = (step + 1u) % SPK_LED_FULL;
}

void h7_leds_start(void)
{
    __HAL_RCC_TIM7_CLK_ENABLE();
    /* APB1 timers run at twice PCLK1 when APB1 is divided. */
    const uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    const uint32_t clk = (RCC->D2CFGR & RCC_D2CFGR_D2PPRE1_2) != 0u ? 2u * pclk : pclk;
    TIM7->PSC = 0u;
    TIM7->ARR = clk / PWM_STEP_HZ - 1u;
    TIM7->DIER = TIM_DIER_UIE;
    HAL_NVIC_SetPriority(TIM7_IRQn, 1u, 0u);
    HAL_NVIC_EnableIRQ(TIM7_IRQn);
    TIM7->CR1 = TIM_CR1_CEN;
}

void h7_leds_pause(void)
{
    TIM7->CR1 = 0u;
    HAL_NVIC_DisableIRQ(TIM7_IRQn);
    for (unsigned i = 0; i < H7_LED_COUNT; ++i)
        HAL_GPIO_WritePin(s_leds[i].port, s_leds[i].pin, GPIO_PIN_RESET);
}

void h7_leds_mode(spk_led_mode_t mode)
{
    s_mode = mode;
}

void h7_leds_set(const uint8_t duty[H7_LED_COUNT])
{
    s_mode = SPK_LED_MANUAL;
    for (unsigned i = 0; i < H7_LED_COUNT; ++i) s_duty[i] = duty[i];
}

static void pin_mode(const led_t *led, uint32_t mode, uint32_t pull)
{
    GPIO_InitTypeDef g = {0};
    g.Pin = led->pin;
    g.Mode = mode;
    g.Pull = pull;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(led->port, &g);
}

void test_leds_run(void)
{
    /* Each gate has a 10 k pull-down behind 100 ohm (R44-R58). It beats the
     * MCU's ~40 k pull-up, so a pin that reads high is not connected to it. */
    h7_leds_pause();
    for (unsigned i = 0; i < H7_LED_COUNT; ++i) {
        pin_mode(&s_leds[i], GPIO_MODE_INPUT, GPIO_PULLUP);
        spk_delay_us(50u);
        const bool pulled_down = HAL_GPIO_ReadPin(s_leds[i].port, s_leds[i].pin) == GPIO_PIN_RESET;
        HAL_GPIO_WritePin(s_leds[i].port, s_leds[i].pin, GPIO_PIN_SET);
        pin_mode(&s_leds[i], GPIO_MODE_OUTPUT_PP, GPIO_NOPULL);
        spk_delay_us(50u);
        const bool drives = HAL_GPIO_ReadPin(s_leds[i].port, s_leds[i].pin) == GPIO_PIN_SET;
        HAL_GPIO_WritePin(s_leds[i].port, s_leds[i].pin, GPIO_PIN_RESET);
        if (!drives) spk_check(false, "%s: pin STUCK LOW (short?)", s_leds[i].name);
        else if (pulled_down) spk_check(true, "%s: gate pull-down %s found, pin drives high", s_leds[i].name, s_leds[i].pulldown);
        else spk_warn("%s: gate pull-down %s not felt (bad joint or wrong part); the LED works without it",
                      s_leds[i].name, s_leds[i].pulldown);
    }
    h7_leds_start();

    const char *names[H7_LED_COUNT];
    for (unsigned i = 0; i < H7_LED_COUNT; ++i) names[i] = s_leds[i].name;
    const spk_leds_t leds = {.count = H7_LED_COUNT, .names = names, .set = h7_leds_set, .random = NULL};
    spk_leds_blink(&leds, BLINK_MS);
}

void test_led_fun_run(void)
{
    static const char *const names[H7_LED_COUNT] = {"", "", "", "", "", "", "", "", ""};
    const spk_leds_t leds = {.count = H7_LED_COUNT, .names = names, .set = h7_leds_set, .random = h7_random};
    spk_leds_show(&leds, UNICORN_LAPS, RANDOM_MS, RANDOM_STEP_MS);
}
