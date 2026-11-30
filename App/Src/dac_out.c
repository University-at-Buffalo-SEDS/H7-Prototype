/* DAC1 OUT1/OUT2 waveform generator (see dac_out.h).
 *
 * Periodic waveforms: one period in a table in .dma_buffer (SRAM1/2, MPU
 * non-cacheable, so no cache maintenance), DMA1 Stream1/2 circular halfword
 * -> DHR12Rx, one sample per TIM2 (ch1) / TIM4 (ch2) TRGO update. The DMA is
 * started without interrupts (HAL_DMA_Start): a 20 kHz waveform would
 * otherwise cost two interrupts per period.
 * DC / OFF: trigger disabled (TENx = 0) and the level written straight to
 * DHR12Rx, so the output follows immediately without a timer.
 *
 * Commands are decoded in the caller's thread, handed over under a short
 * PRIMASK critical section and applied by dac_out_service() (service thread).
 * dac_out_all_off() works on registers only, from any thread. */
#include "dac_out.h"

#include <string.h>

#include "dac_waveform.h"
#include "main.h"

extern DAC_HandleTypeDef hdac1;
extern DMA_HandleTypeDef hdma_dac1_ch1;
extern DMA_HandleTypeDef hdma_dac1_ch2;
extern TIM_HandleTypeDef htim2;
extern TIM_HandleTypeDef htim4;

#define DAC_CHANNELS 2u

/* 2 x 4 KiB of the 32 KiB non-cacheable SRAM1/2 window. */
static uint16_t s_table_ch1[DACWF_MAX_TABLE] __attribute__((section(".dma_buffer"), aligned(32)));
static uint16_t s_table_ch2[DACWF_MAX_TABLE] __attribute__((section(".dma_buffer"), aligned(32)));

typedef struct {
    uint32_t hal_channel;
    uint32_t cr_en, cr_ten, cr_dmaen;
    volatile uint32_t *dhr12r;
    DMA_HandleTypeDef *hdma;
    TIM_HandleTypeDef *htim;
    uint32_t arr_max;
    uint16_t *table;
} dac_hw_t;

static dac_hw_t s_hw[DAC_CHANNELS];

static dacwf_command_t s_pending[DAC_CHANNELS];
static volatile bool s_pending_valid[DAC_CHANNELS];
static dacwf_channel_status_t s_status[DAC_CHANNELS];
static volatile uint32_t s_off_epoch;

static inline uint32_t irq_save(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    return primask;
}

static inline void irq_restore(uint32_t primask)
{
    __set_PRIMASK(primask);
}

/* Timer kernel clock of APB1 timers (TIM2/TIM4): RM0468 "timer clock". */
static uint32_t apb1_timer_clock_hz(void)
{
    uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
    uint32_t ppre1 = (RCC->D2CFGR & RCC_D2CFGR_D2PPRE1) >> RCC_D2CFGR_D2PPRE1_Pos; /* 0xx = /1 */
    bool divided = (ppre1 & 0x4u) != 0u;
    bool timpre = (RCC->CFGR & RCC_CFGR_TIMPRE) != 0u;
    if (!divided) return pclk1;
    if (!timpre) return pclk1 * 2u;
    uint32_t div = 1u << ((ppre1 & 0x3u) + 1u); /* 2,4,8,16 */
    return div <= 4u ? HAL_RCC_GetHCLKFreq() : pclk1 * 4u;
}

static void set_status(unsigned ch, const dacwf_command_t *c, uint8_t running, uint16_t len, float actual_hz)
{
    dacwf_channel_status_t st;
    st.waveform = c ? c->waveform : DACWF_OFF;
    st.running = running;
    st.table_len = len;
    st.amplitude_v = c ? c->amplitude_v : 0.0f;
    st.offset_v = c ? c->offset_v : 0.0f;
    st.actual_frequency_hz = actual_hz;
    st.duty = c ? c->duty : 0.0f;
    uint32_t pm = irq_save();
    s_status[ch] = st;
    irq_restore(pm);
}

/* Stop the timer and the DMA of one channel (thread context, HAL state kept
 * consistent). Leaves the channel disabled (EN = 0). */
static void hw_stop(const dac_hw_t *hw)
{
    __HAL_TIM_DISABLE(hw->htim);
    CLEAR_BIT(DAC1->CR, hw->cr_dmaen);
    CLEAR_BIT(DAC1->CR, hw->cr_en);
    if (HAL_DMA_GetState(hw->hdma) == HAL_DMA_STATE_BUSY) (void)HAL_DMA_Abort(hw->hdma);
}

/* Static level: trigger off, DHR written directly, channel enabled. */
static void hw_level(const dac_hw_t *hw, uint16_t code)
{
    hw_stop(hw);
    CLEAR_BIT(DAC1->CR, hw->cr_ten);
    *hw->dhr12r = code;
    SET_BIT(DAC1->CR, hw->cr_en);
}

static bool hw_wave(const dac_hw_t *hw, const dacwf_plan_t *plan)
{
    hw_stop(hw);
    TIM_TypeDef *tim = hw->htim->Instance;
    tim->PSC = plan->psc;
    tim->ARR = plan->arr;
    tim->CNT = 0u;
    tim->EGR = TIM_EGR_UG; /* load PSC (TRGO from UG happens while TENx/EN are off) */
    tim->SR = 0u;
    /* Preload the first sample so the output starts on-waveform. */
    CLEAR_BIT(DAC1->CR, hw->cr_ten);
    *hw->dhr12r = hw->table[0];
    SET_BIT(DAC1->CR, hw->cr_ten);
    if (HAL_DMA_Start(hw->hdma, (uint32_t)hw->table, (uint32_t)hw->dhr12r, plan->table_len) != HAL_OK) return false;
    SET_BIT(DAC1->CR, hw->cr_dmaen);
    SET_BIT(DAC1->CR, hw->cr_en);
    __HAL_TIM_ENABLE(hw->htim);
    return true;
}

void dac_out_init(void)
{
    s_hw[0] = (dac_hw_t){DAC_CHANNEL_1, DAC_CR_EN1, DAC_CR_TEN1, DAC_CR_DMAEN1, &DAC1->DHR12R1, &hdma_dac1_ch1,
                         &htim2, 0xFFFFFFFFu, s_table_ch1};
    s_hw[1] = (dac_hw_t){DAC_CHANNEL_2, DAC_CR_EN2, DAC_CR_TEN2, DAC_CR_DMAEN2, &DAC1->DHR12R2, &hdma_dac1_ch2,
                         &htim4, 0xFFFFu, s_table_ch2};
    memset(s_table_ch1, 0, sizeof(s_table_ch1));
    memset(s_table_ch2, 0, sizeof(s_table_ch2));
    for (unsigned ch = 0; ch < DAC_CHANNELS; ++ch) {
        s_pending_valid[ch] = false;
        hw_level(&s_hw[ch], 0u);
        set_status(ch, NULL, 0u, 0u, 0.0f);
    }
}

int dac_out_submit_command(const uint8_t *payload, size_t len)
{
    dacwf_command_t c;
    int rc = dacwf_decode_command(payload, len, &c);
    if (rc != 0) return rc;
    unsigned ch = c.channel - 1u;
    uint32_t pm = irq_save();
    s_pending[ch] = c;
    s_pending_valid[ch] = true;
    irq_restore(pm);
    return 0;
}

static void apply(unsigned ch, const dacwf_command_t *c)
{
    const dac_hw_t *hw = &s_hw[ch];
    switch (c->waveform) {
    case DACWF_OFF:
        hw_level(hw, 0u);
        set_status(ch, c, 0u, 0u, 0.0f);
        return;
    case DACWF_DC:
        hw_level(hw, dacwf_volts_to_code(c->offset_v));
        set_status(ch, c, 1u, 1u, 0.0f);
        return;
    default:
        break;
    }
    dacwf_plan_t plan;
    if (!dacwf_plan(c->frequency_hz, apb1_timer_clock_hz(), hw->arr_max, DACWF_MAX_TABLE, DACWF_MAX_SAMPLE_RATE_HZ,
                    &plan)) {
        hw_level(hw, 0u);
        set_status(ch, NULL, 0u, 0u, 0.0f);
        return;
    }
    hw_stop(hw); /* DMA must not read the table while it is rewritten */
    dacwf_fill(c, hw->table, plan.table_len);
    if (!hw_wave(hw, &plan)) {
        hw_level(hw, 0u);
        set_status(ch, NULL, 0u, 0u, 0.0f);
        return;
    }
    set_status(ch, c, 1u, (uint16_t)plan.table_len, plan.actual_frequency_hz);
}

void dac_out_service(uint32_t now_ms)
{
    (void)now_ms;
    for (unsigned ch = 0; ch < DAC_CHANNELS; ++ch) {
        if (!s_pending_valid[ch]) continue;
        dacwf_command_t c;
        uint32_t pm = irq_save();
        c = s_pending[ch];
        s_pending_valid[ch] = false;
        uint32_t epoch = s_off_epoch;
        irq_restore(pm);
        apply(ch, &c);
        /* dac_out_all_off() ran while we were reconfiguring: it wins. */
        if (epoch != s_off_epoch) {
            hw_level(&s_hw[ch], 0u);
            set_status(ch, NULL, 0u, 0u, 0.0f);
        }
    }
}

void dac_out_encode_status(uint8_t out[DAC_OUT_STATUS_WIRE_SIZE])
{
    dacwf_channel_status_t st[DAC_CHANNELS];
    uint32_t pm = irq_save();
    memcpy(st, s_status, sizeof(st));
    irq_restore(pm);
    dacwf_encode_status(st, out);
}

void dac_out_all_off(void)
{
    uint32_t pm = irq_save();
    s_off_epoch++;
    TIM2->CR1 &= ~TIM_CR1_CEN;
    TIM4->CR1 &= ~TIM_CR1_CEN;
    DAC1->CR &= ~(DAC_CR_DMAEN1 | DAC_CR_DMAEN2);
    if (hdma_dac1_ch1.Instance != NULL) ((DMA_Stream_TypeDef *)hdma_dac1_ch1.Instance)->CR &= ~DMA_SxCR_EN;
    if (hdma_dac1_ch2.Instance != NULL) ((DMA_Stream_TypeDef *)hdma_dac1_ch2.Instance)->CR &= ~DMA_SxCR_EN;
    DAC1->CR &= ~(DAC_CR_EN1 | DAC_CR_EN2 | DAC_CR_TEN1 | DAC_CR_TEN2);
    DAC1->DHR12R1 = 0u;
    DAC1->DHR12R2 = 0u;
    DAC1->CR |= DAC_CR_EN1 | DAC_CR_EN2;
    s_pending_valid[0] = false;
    s_pending_valid[1] = false;
    memset(s_status, 0, sizeof(s_status));
    irq_restore(pm);
}
