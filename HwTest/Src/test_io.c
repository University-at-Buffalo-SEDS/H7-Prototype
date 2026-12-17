/* sd, can, header, uart, usb. */
#include "hwtest.h"

#include "fdcan.h"
#include "sdmmc.h"
#include "usart.h"
#include "usb_otg.h"

#include <string.h>

/* ------------------------------------------------------------------ micro-SD */

#define SD_BLOCKS 8u

static bool sd_ready(void)
{
    const uint32_t t0 = HAL_GetTick();
    while (HAL_SD_GetCardState(&hsd1) != HAL_SD_CARD_TRANSFER)
        if (HAL_GetTick() - t0 > 1000u) return false;
    return true;
}

static bool sd_read(uint8_t *data, uint32_t block, uint32_t count)
{
    return HAL_SD_ReadBlocks(&hsd1, data, block, count, 1000u) == HAL_OK && sd_ready();
}

static bool sd_write(const uint8_t *data, uint32_t block, uint32_t count)
{
    return HAL_SD_WriteBlocks(&hsd1, data, block, count, 1000u) == HAL_OK && sd_ready();
}

void test_sd_run(void)
{
    if (HAL_GPIO_ReadPin(SD_CARD_DET_GPIO_Port, SD_CARD_DET_Pin) != GPIO_PIN_RESET) {
        hwt_skip("card detect (PG2) is high: no card in J7");
        return;
    }
    hwt_check(true, "card detected");
    if (!hwt_clock_ok()) {
        hwt_check(false, "needs the 25 MHz oscillator (SDMMC clock comes from PLL2)");
        return;
    }
    hwt_doing("initialising the card");
    MX_SDMMC1_SD_Init();
    HAL_SD_CardInfoTypeDef info = {0};
    if (!hwt_check(hwt_mx_ok() && sd_ready() && HAL_SD_GetCardInfo(&hsd1, &info) == HAL_OK,
                   "card initialises on the 4-bit bus (HAL error 0x%08lX)", (unsigned long)hsd1.ErrorCode))
        return;
    hwt_info("%lu MiB", (unsigned long)(info.LogBlockNbr / 2048u));
    const uint32_t block = info.LogBlockNbr - SD_BLOCKS; /* the last 4 KiB, put back afterwards */

    static uint8_t saved[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    static uint8_t data[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    static uint8_t back[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    if (!hwt_check(sd_read(saved, block, SD_BLOCKS), "save the last 4 KiB")) return;
    for (uint32_t i = 0; i < sizeof(data); i += 4u) {
        const uint32_t v = hwt_pattern(i);
        memcpy(&data[i], &v, 4u);
    }
    /* SDMMC clock = PLL2R (200 MHz) / (2 x div). 50 MHz (High Speed) is the most
     * without 1.8 V signalling, which this board does not have. */
    static const struct {
        uint32_t khz, div;
    } steps[] = {{5000u, 20u}, {12500u, 8u}, {25000u, 4u}, {50000u, 2u}};
    bool ok = true;
    for (unsigned s = 0; ok && s < sizeof(steps) / sizeof(steps[0]); ++s) {
        const uint32_t khz = steps[s].khz;
        hwt_doing(HWT_MHZ_FMT ": reading 1 MiB, writing 4 KiB", HWT_MHZ(khz));
        hwt_sweep_step(khz, false);
        if (khz > 25000u && HAL_SD_ConfigSpeedBusOperation(&hsd1, SDMMC_SPEED_MODE_HIGH) != HAL_OK) {
            hwt_warn("this card has no High Speed mode; the bus stays at 25 MHz");
            break;
        }
        /* Flow control: an interrupt may hold up this polled transfer. */
        MODIFY_REG(SDMMC1->CLKCR, SDMMC_CLKCR_CLKDIV, steps[s].div | SDMMC_CLKCR_HWFC_EN);
        const uint32_t t0 = HAL_GetTick();
        for (uint32_t i = 0; ok && i < 256u; ++i) {
            ok = sd_read(back, i * SD_BLOCKS, SD_BLOCKS);
            hwt_alive();
        }
        const uint32_t ms = HAL_GetTick() - t0;
        for (uint32_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)~data[i]; /* another pattern each time */
        ok = ok && sd_write(data, block, SD_BLOCKS) && sd_read(back, block, SD_BLOCKS) &&
            memcmp(data, back, sizeof(data)) == 0;
        hwt_check(ok, HWT_MHZ_FMT ": read 1 MiB at %lu kB/s, write and verify 4 KiB (HAL error 0x%08lX)", HWT_MHZ(khz),
                  (unsigned long)(1048576u / (ms + 1u)), (unsigned long)hsd1.ErrorCode);
        if (ok) hwt_sweep_passed(khz);
    }
    hwt_sweep_step(0u, false);
    if (!ok) MODIFY_REG(SDMMC1->CLKCR, SDMMC_CLKCR_CLKDIV, steps[0].div);
    hwt_doing("putting the original data back");
    const bool restored = sd_write(saved, block, SD_BLOCKS) && sd_read(back, block, SD_BLOCKS);
    hwt_check(restored && memcmp(saved, back, sizeof(saved)) == 0, "put the original data back");
}

/* ------------------------------------------------------------------ CAN */

/* Data phase rates from the 25 MHz FDCAN clock. 5 Mbit/s is the most the
 * transceiver (U10, TCAN332G) supports; the arbitration phase stays at 1 Mbit/s. */
static const struct {
    uint32_t kbit, prescaler, seg1, seg2;
} s_can_steps[] = {{500u, 2u, 19u, 5u}, {1000u, 1u, 19u, 5u}, {2500u, 1u, 7u, 2u}, {5000u, 1u, 3u, 1u}};
#define CAN_STEPS (sizeof(s_can_steps) / sizeof(s_can_steps[0]))

static bool can_start(uint32_t mode, unsigned step)
{
    if (hfdcan1.State == HAL_FDCAN_STATE_BUSY) (void)HAL_FDCAN_Stop(&hfdcan1);
    hfdcan1.Init.Mode = mode;
    hfdcan1.Init.AutoRetransmission = DISABLE;
    hfdcan1.Init.FrameFormat = FDCAN_FRAME_FD_BRS;
    hfdcan1.Init.DataPrescaler = s_can_steps[step].prescaler;
    hfdcan1.Init.DataTimeSeg1 = s_can_steps[step].seg1;
    hfdcan1.Init.DataTimeSeg2 = s_can_steps[step].seg2;
    hfdcan1.Init.DataSyncJumpWidth = hfdcan1.Init.DataTimeSeg2;
    /* Above 1 Mbit/s a bit comes back through the transceiver after its sample
     * point: compare it later, by the measured delay. */
    const bool late = s_can_steps[step].kbit > 1000u;
    return HAL_FDCAN_Init(&hfdcan1) == HAL_OK &&
           (!late || (HAL_FDCAN_ConfigTxDelayCompensation(&hfdcan1, s_can_steps[step].seg1 + 1u, 0u) == HAL_OK &&
                      HAL_FDCAN_EnableTxDelayCompensation(&hfdcan1) == HAL_OK)) &&
           HAL_FDCAN_ConfigGlobalFilter(&hfdcan1, FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_REJECT_REMOTE,
                                        FDCAN_REJECT_REMOTE) == HAL_OK &&
           HAL_FDCAN_Start(&hfdcan1) == HAL_OK;
}

static bool can_send(uint8_t data[64], bool fast)
{
    FDCAN_TxHeaderTypeDef h = {0};
    h.Identifier = 0x7F0u; /* lowest practical priority on a shared bus */
    h.IdType = FDCAN_STANDARD_ID;
    h.TxFrameType = FDCAN_DATA_FRAME;
    h.DataLength = FDCAN_DLC_BYTES_64;
    h.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    h.BitRateSwitch = fast ? FDCAN_BRS_ON : FDCAN_BRS_OFF;
    h.FDFormat = FDCAN_FD_CAN;
    h.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
    return HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &h, data) == HAL_OK;
}

/* One frame through the transceiver, all at 1 Mbit/s as the boards use it, or
 * with a faster data phase. */
static bool can_on_bus(uint8_t tx[64], unsigned step, bool fast, bool *acked)
{
    const unsigned long kbit = fast ? s_can_steps[step].kbit : 1000u;
    hwt_doing("%lu kbit/s: 64-byte frame on the bus", kbit);
    FDCAN_ProtocolStatusTypeDef ps = {0};
    bool ok = can_start(FDCAN_MODE_NORMAL, step);
    HAL_Delay(2u);
    (void)HAL_FDCAN_GetProtocolStatus(&hfdcan1, &ps); /* clears the last error */
    ok = ok && can_send(tx, fast);
    HAL_Delay(10u);
    ok = ok && HAL_FDCAN_GetProtocolStatus(&hfdcan1, &ps) == HAL_OK;
    *acked = (FDCAN1->TXBTO & 1u) != 0u;
    /* After a fast data phase the controller reports the missing acknowledge in
     * the data phase's error code. */
    const uint32_t codes[2] = {ps.LastErrorCode, ps.DataLastErrorCode};
    bool no_ack = false;
    for (unsigned i = 0; i < 2u; ++i) {
        no_ack = no_ack || codes[i] == FDCAN_PROTOCOL_ERROR_ACK;
        ok = ok && (codes[i] == FDCAN_PROTOCOL_ERROR_ACK || codes[i] == FDCAN_PROTOCOL_ERROR_NONE ||
                    codes[i] == FDCAN_PROTOCOL_ERROR_NO_CHANGE);
    }
    ok = ok && (*acked || no_ack);
    return hwt_check(ok, "%s at %lu kbit/s on the bus: %s (error codes %lu, %lu)", fast ? "data phase" : "whole frame", kbit,
                     !ok ? "corrupted" : *acked ? "acknowledged by another node" : "correct, nobody there to acknowledge",
                     (unsigned long)ps.LastErrorCode, (unsigned long)ps.DataLastErrorCode);
}

void test_can_run(void)
{
    /* The transceiver (U10, TCAN332G) returns what it drives onto the bus, so
     * RXD must follow TXD. Short pulses: it times out a long dominant level. */
    GPIO_InitTypeDef g = {0};
    HAL_GPIO_WritePin(FDCAN1_TX_GPIO_Port, FDCAN1_TX_Pin, GPIO_PIN_SET);
    g.Pin = FDCAN1_TX_Pin;
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(FDCAN1_TX_GPIO_Port, &g);
    g.Pin = FDCAN1_RX_Pin;
    g.Mode = GPIO_MODE_INPUT;
    HAL_GPIO_Init(FDCAN1_RX_GPIO_Port, &g);
    HAL_Delay(1u);
    unsigned recessive = 0, dominant = 0;
    for (unsigned i = 0; i < 20u; ++i) {
        hwt_delay_us(100u);
        recessive += HAL_GPIO_ReadPin(FDCAN1_RX_GPIO_Port, FDCAN1_RX_Pin) == GPIO_PIN_SET;
        HAL_GPIO_WritePin(FDCAN1_TX_GPIO_Port, FDCAN1_TX_Pin, GPIO_PIN_RESET);
        hwt_delay_us(5u);
        dominant += HAL_GPIO_ReadPin(FDCAN1_RX_GPIO_Port, FDCAN1_RX_Pin) == GPIO_PIN_RESET;
        HAL_GPIO_WritePin(FDCAN1_TX_GPIO_Port, FDCAN1_TX_Pin, GPIO_PIN_SET);
    }
    hwt_check(recessive == 20u, "bus idles recessive (%u/20; stuck low = shorted bus or no transceiver power)", recessive);
    hwt_check(dominant == 20u, "transceiver U10 echoes dominant bits (%u/20)", dominant);

    if (!hwt_clock_ok()) {
        hwt_check(false, "needs the 25 MHz oscillator (FDCAN clock)");
        return;
    }
    uint8_t tx[64], rx[64] = {0};
    for (unsigned i = 0; i < 64u; ++i) tx[i] = (uint8_t)(i * 37u + 5u);
    MX_FDCAN1_Init();
    bool ok = hwt_mx_ok() && can_start(FDCAN_MODE_INTERNAL_LOOPBACK, CAN_STEPS - 1u) && can_send(tx, true);
    const uint32_t t0 = HAL_GetTick();
    while (ok && HAL_FDCAN_GetRxFifoFillLevel(&hfdcan1, FDCAN_RX_FIFO0) == 0u)
        if (HAL_GetTick() - t0 > 50u) ok = false;
    FDCAN_RxHeaderTypeDef h;
    ok = ok && HAL_FDCAN_GetRxMessage(&hfdcan1, FDCAN_RX_FIFO0, &h, rx) == HAL_OK && memcmp(tx, rx, sizeof(tx)) == 0;
    hwt_check(ok, "controller loopback, 64-byte CAN FD frame at 5 Mbit/s");

    /* On the real bus. Alone, the only possible error is a missing acknowledge;
     * anything else means our own bits did not come back. */
    bool acked = false;
    if (can_on_bus(tx, 1u, false, &acked) && acked) {
        hwt_warn("other nodes are on the bus: the faster data rates are not tried, they would disturb them");
    } else {
        for (unsigned s = 0; s < CAN_STEPS && can_on_bus(tx, s, true, &acked); ++s) {
        }
    }
    (void)HAL_FDCAN_Stop(&hfdcan1);
    (void)HAL_FDCAN_DeInit(&hfdcan1);
}

/* ------------------------------------------------------------------ P3 header */

typedef struct {
    GPIO_TypeDef *port;
    uint8_t bit, position;
    char letter;
} header_pin_t;

static const header_pin_t s_header[] = {
    {GPIOE, 13, 1, 'E'},  {GPIOE, 15, 2, 'E'},  {GPIOE, 12, 3, 'E'},  {GPIOH, 8, 4, 'H'},   {GPIOB, 10, 5, 'B'},
    {GPIOH, 11, 6, 'H'},  {GPIOE, 14, 9, 'E'},  {GPIOD, 10, 10, 'D'}, {GPIOD, 9, 11, 'D'},  {GPIOD, 11, 12, 'D'},
    {GPIOD, 12, 13, 'D'}, {GPIOG, 3, 14, 'G'},  {GPIOD, 14, 17, 'D'}, {GPIOG, 8, 18, 'G'},  {GPIOG, 7, 19, 'G'},
    {GPIOG, 4, 20, 'G'},  {GPIOG, 5, 21, 'G'},  {GPIOG, 6, 22, 'G'},  {GPIOC, 6, 25, 'C'},  {GPIOC, 7, 26, 'C'},
    {GPIOA, 9, 27, 'A'},  {GPIOH, 15, 28, 'H'}, {GPIOA, 10, 29, 'A'}, {GPIOH, 13, 30, 'H'}, {GPIOA, 8, 33, 'A'},
};
#define HEADER_PINS (sizeof(s_header) / sizeof(s_header[0]))

static void header_mode(unsigned i, uint32_t mode, uint32_t pull)
{
    GPIO_InitTypeDef g = {0};
    g.Pin = 1u << s_header[i].bit;
    g.Mode = mode;
    g.Pull = pull;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(s_header[i].port, &g);
}

static bool header_high(unsigned i)
{
    return (s_header[i].port->IDR & (1u << s_header[i].bit)) != 0u;
}

void test_header_run(void)
{
    hwt_info("nothing may be plugged into P3; pins are only pulled weakly or driven low");
    unsigned stuck = 0, shorts = 0;
    hwt_doing("pulling every pin up, then down");
    for (unsigned pass = 0; pass < 2u; ++pass) {
        const bool up = pass == 0u;
        for (unsigned i = 0; i < HEADER_PINS; ++i) header_mode(i, GPIO_MODE_INPUT, up ? GPIO_PULLUP : GPIO_PULLDOWN);
        HAL_Delay(2u);
        for (unsigned i = 0; i < HEADER_PINS; ++i) {
            if (header_high(i) == up) continue;
            stuck++;
            hwt_check(false, "P3-%u (P%c%u) stays %s: shorted to %s?", s_header[i].position, s_header[i].letter,
                      s_header[i].bit, up ? "low" : "high", up ? "GND" : "3V3");
        }
    }
    hwt_doing("driving each pin low and watching the others");
    for (unsigned i = 0; i < HEADER_PINS; ++i) header_mode(i, GPIO_MODE_INPUT, GPIO_PULLUP);
    for (unsigned i = 0; i < HEADER_PINS; ++i) {
        s_header[i].port->BSRR = 1u << (s_header[i].bit + 16u);
        header_mode(i, GPIO_MODE_OUTPUT_OD, GPIO_PULLUP);
        HAL_Delay(1u);
        for (unsigned k = i + 1u; k < HEADER_PINS; ++k) {
            if (header_high(k)) continue;
            header_mode(i, GPIO_MODE_INPUT, GPIO_PULLUP);
            HAL_Delay(1u);
            const bool follows = header_high(k); /* not simply stuck low */
            header_mode(i, GPIO_MODE_OUTPUT_OD, GPIO_PULLUP);
            HAL_Delay(1u);
            if (!follows) continue;
            shorts++;
            hwt_check(false, "P3-%u (P%c%u) and P3-%u (P%c%u) are shorted together", s_header[i].position,
                      s_header[i].letter, s_header[i].bit, s_header[k].position, s_header[k].letter, s_header[k].bit);
        }
        header_mode(i, GPIO_MODE_INPUT, GPIO_PULLUP);
    }
    for (unsigned i = 0; i < HEADER_PINS; ++i) header_mode(i, GPIO_MODE_ANALOG, GPIO_NOPULL);
    hwt_check(stuck == 0u && shorts == 0u, "%u GPIOs: %u stuck, %u shorted pairs", (unsigned)HEADER_PINS, stuck, shorts);
    hwt_info("an open solder joint cannot be seen this way; probe a pin with a meter if in doubt");
}

/* ------------------------------------------------------------------ UART4 */

void test_uart_run(void)
{
    hwt_info("put a jumper across J10 pins 1 and 2 (UART4 RX and TX)");
    MX_UART4_Init();
    if (!hwt_check(hwt_mx_ok(), "UART4 initialises")) return;
    GPIO_InitTypeDef pins = {.Pin = UART4_TX_Pin, .Mode = GPIO_MODE_AF_PP, .Speed = GPIO_SPEED_FREQ_VERY_HIGH,
                             .Alternate = GPIO_AF8_UART4};
    HAL_GPIO_Init(UART4_TX_GPIO_Port, &pins);
    /* The last one is the most the UART can do: its 130 MHz clock / 8. */
    static const uint32_t bauds[] = {115200u, 460800u, 921600u, 2000000u, 4000000u, 8000000u, 12500000u, 16250000u};
    bool ok = true;
    for (unsigned s = 0; ok && s < sizeof(bauds) / sizeof(bauds[0]); ++s) {
        huart4.Init.BaudRate = bauds[s];
        huart4.Init.OverSampling = bauds[s] > 2000000u ? UART_OVERSAMPLING_8 : UART_OVERSAMPLING_16;
        hwt_doing("%lu baud: sending 256 bytes", (unsigned long)bauds[s]);
        ok = HAL_UART_Init(&huart4) == HAL_OK && HAL_UARTEx_EnableFifoMode(&huart4) == HAL_OK;
        uint8_t flush;
        while (ok && HAL_UART_Receive(&huart4, &flush, 1u, 2u) == HAL_OK) {
        }
        /* Eight at a time: back to back on the wire, and they fit the FIFO. */
        unsigned good = 0;
        for (unsigned i = 0; ok && i < 256u; i += 8u) {
            uint8_t out[8], in[8];
            for (unsigned k = 0; k < 8u; ++k) {
                out[k] = (uint8_t)((i + k) * 167u + 13u);
                in[k] = (uint8_t)~out[k];
            }
            (void)HAL_UART_Transmit(&huart4, out, 8u, 10u);
            (void)HAL_UART_Receive(&huart4, in, 8u, 10u);
            for (unsigned k = 0; k < 8u; ++k) good += in[k] == out[k];
        }
        ok = hwt_check(good == 256u, "%u of 256 bytes came back at %lu baud%s", good, (unsigned long)bauds[s],
                       good == 0u && s == 0u ? " (is the jumper fitted?)" : "");
    }
    (void)HAL_UART_DeInit(&huart4);
}

/* ------------------------------------------------------------------ USB */

/* Just enough of a device to enumerate: no class, no endpoints but 0.
 * 1209:0001 is pid.codes' ID for private testing. */
static const uint8_t s_dev_desc[18] = {18, 1, 0x00, 0x02, 0xFF, 0, 0, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 0, 1};
static const uint8_t s_cfg_desc[18] = {9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 0xFF, 0, 0, 0};
static const uint8_t s_str0[4] = {4, 3, 0x09, 0x04};
static const uint8_t s_str1[10] = {10, 3, 'S', 0, 'E', 0, 'D', 0, 'S', 0};
static const uint8_t s_str2[34] = {34, 3,
    'H', 0, '7', 0, ' ', 0, 'h', 0, 'a', 0, 'r', 0, 'd', 0, 'w', 0,
    'a', 0, 'r', 0, 'e', 0, ' ', 0, 't', 0, 'e', 0, 's', 0, 't', 0};
static uint8_t s_ep0_tx[64] __attribute__((aligned(4)));
static volatile uint32_t s_usb_resets, s_usb_setups, s_usb_address;
static volatile bool s_usb_described, s_usb_configured;

void OTG_HS_IRQHandler(void)
{
    HAL_PCD_IRQHandler(&hpcd_USB_OTG_HS);
}

void HAL_PCD_ResetCallback(PCD_HandleTypeDef *h)
{
    s_usb_resets++;
    s_usb_address = 0u;
    (void)HAL_PCD_EP_Open(h, 0x00u, 64u, EP_TYPE_CTRL);
    (void)HAL_PCD_EP_Open(h, 0x80u, 64u, EP_TYPE_CTRL);
}

static void ep0_reply(PCD_HandleTypeDef *h, const uint8_t *data, uint32_t size, uint32_t wanted)
{
    const uint32_t n = size < wanted ? size : wanted;
    memcpy(s_ep0_tx, data, n);
    (void)HAL_PCD_EP_Transmit(h, 0x80u, s_ep0_tx, n);
}

void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *h)
{
    static const uint8_t zero[2] = {0, 0};
    const uint8_t *const s = (const uint8_t *)h->Setup;
    const uint32_t request = ((uint32_t)s[0] << 8) | s[1];
    const uint32_t value = (uint32_t)s[2] | ((uint32_t)s[3] << 8);
    const uint32_t length = (uint32_t)s[6] | ((uint32_t)s[7] << 8);
    s_usb_setups++;
    switch (request) {
    case 0x8006u: /* GET_DESCRIPTOR */
        if (value == 0x0100u) {
            if (s_usb_address != 0u) s_usb_described = true; /* read at its own address: both directions work */
            ep0_reply(h, s_dev_desc, sizeof(s_dev_desc), length);
            return;
        }
        if (value == 0x0200u) { ep0_reply(h, s_cfg_desc, sizeof(s_cfg_desc), length); return; }
        if (value == 0x0300u) { ep0_reply(h, s_str0, sizeof(s_str0), length); return; }
        if (value == 0x0301u) { ep0_reply(h, s_str1, sizeof(s_str1), length); return; }
        if (value == 0x0302u) { ep0_reply(h, s_str2, sizeof(s_str2), length); return; }
        break;
    case 0x8000u: /* GET_STATUS (device) */
    case 0x8100u: ep0_reply(h, zero, 2u, length); return;
    case 0x0005u: /* SET_ADDRESS */
        s_usb_address = value & 0x7Fu;
        (void)HAL_PCD_SetAddress(h, (uint8_t)s_usb_address);
        (void)HAL_PCD_EP_Transmit(h, 0x80u, NULL, 0u);
        return;
    case 0x0009u: /* SET_CONFIGURATION */
        s_usb_configured = value != 0u;
        (void)HAL_PCD_EP_Transmit(h, 0x80u, NULL, 0u);
        return;
    default: break;
    }
    (void)HAL_PCD_EP_SetStall(h, 0x80u);
    (void)HAL_PCD_EP_SetStall(h, 0x00u);
}

void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *h, uint8_t epnum)
{
    /* After an IN data stage, accept the host's empty status packet. */
    if (epnum == 0u && (((const uint8_t *)h->Setup)[0] & 0x80u) != 0u) (void)HAL_PCD_EP_Receive(h, 0x00u, NULL, 0u);
}

/* With USB off: level of D- (PA11) and D+ (PA12) against a weak pull. A host
 * holds both low with 15 k, which beats the MCU's ~40 k pull-up. */
static void usb_lines(uint32_t pull, bool *dm, bool *dp)
{
    GPIO_InitTypeDef g = {.Pin = GPIO_PIN_11 | GPIO_PIN_12, .Mode = GPIO_MODE_INPUT, .Pull = pull};
    HAL_GPIO_Init(GPIOA, &g);
    HAL_Delay(2u);
    *dm = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_11) == GPIO_PIN_SET;
    *dp = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_12) == GPIO_PIN_SET;
}

static void usb_check_lines(void)
{
    bool dm_up, dp_up, dm_down, dp_down;
    usb_lines(GPIO_PULLUP, &dm_up, &dp_up);
    usb_lines(GPIO_PULLDOWN, &dm_down, &dp_down);
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_11 | GPIO_PIN_12); /* analog: the USB PHY's */
    hwt_info("before USB starts, pulled up: D- %u, D+ %u; pulled down: D- %u, D+ %u", dm_up, dp_up, dm_down, dp_down);
    if (dm_down || dp_down) hwt_info("something holds %s high", dm_down && dp_down ? "D- and D+" : dm_down ? "D-" : "D+");
    if (dm_up && dp_up) hwt_info("no computer felt on D- or D+: cable, port, or the connection up to J12");
    else if (dm_up != dp_up) hwt_info("only one line reaches something: suspect %s open", dm_up ? "D- (PA11)" : "D+ (PA12)");
    else hwt_info("both held low, as by a computer (or a short to GND)");
}

void test_usb_run(void)
{
    if (!hwt_clock_ok()) {
        hwt_check(false, "needs the 25 MHz oscillator (USB clock)");
        return;
    }
    hwt_info("connect J12 to a computer with a data cable");
    usb_check_lines();
    MX_USB_OTG_HS_PCD_Init();
    if (!hwt_check(hwt_mx_ok() && HAL_PCD_Start(&hpcd_USB_OTG_HS) == HAL_OK, "USB controller starts")) return;
    hwt_doing("waiting up to 20 s for the computer");
    const uint32_t t0 = HAL_GetTick();
    while (!s_usb_configured && HAL_GetTick() - t0 < 20000u) {
        if (s_usb_described && HAL_GetTick() - t0 > 5000u) break; /* some hosts never configure an unknown device */
        hwt_alive();
    }
    hwt_info("controller: GOTGCTL 0x%08lX, GCCFG 0x%08lX, DCTL 0x%08lX, DSTS 0x%08lX, PWR_CR3 0x%08lX",
             (unsigned long)USB_OTG_HS->GOTGCTL, (unsigned long)USB_OTG_HS->GCCFG,
             (unsigned long)((USB_OTG_DeviceTypeDef *)(USB_OTG_HS_PERIPH_BASE + USB_OTG_DEVICE_BASE))->DCTL,
             (unsigned long)((USB_OTG_DeviceTypeDef *)(USB_OTG_HS_PERIPH_BASE + USB_OTG_DEVICE_BASE))->DSTS,
             (unsigned long)PWR->CR3);
    hwt_check(s_usb_resets != 0u, "host seen (%lu bus resets; none = no cable, charge-only cable or D+/D- open)",
              (unsigned long)s_usb_resets);
    hwt_check(s_usb_setups != 0u, "requests received (%lu)", (unsigned long)s_usb_setups);
    hwt_check(s_usb_address != 0u && s_usb_described, "enumerated at address %lu%s", (unsigned long)s_usb_address,
              s_usb_configured ? ", configured" : "");
    hwt_info("the host lists it as 'H7 hardware test' (1209:0001). Flip the plug and press r to test the other side");
    (void)HAL_PCD_Stop(&hpcd_USB_OTG_HS);
    (void)HAL_PCD_DeInit(&hpcd_USB_OTG_HS);
}
