/* A USB host in software against Bootloader/usb_serial.c: enumerates it as a
 * computer does, then moves data both ways. */
#include "usb_serial.h"
#include "usb_otg.h"
#include <assert.h>
#include <stdio.h>

PCD_HandleTypeDef hpcd_USB_OTG_HS;
static struct { const uint8_t *data; uint32_t len; int full, stalled; } in[3];
static struct { uint8_t *data; uint32_t room, got; int armed; } out[3];
static int irq_off, opened[256];
void HAL_PCD_ResetCallback(PCD_HandleTypeDef *);
void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *);
void HAL_PCD_DataOutStageCallback(PCD_HandleTypeDef *, uint8_t);
void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *, uint8_t);
void MX_USB_OTG_HS_PCD_Init(void) { hpcd_USB_OTG_HS.State = HAL_PCD_STATE_READY; irq_off = 0; }
HAL_StatusTypeDef HAL_PCD_Start(PCD_HandleTypeDef *h) { (void)h; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_Stop(PCD_HandleTypeDef *h) { (void)h; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_DeInit(PCD_HandleTypeDef *h) { h->State = 0; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_EP_Open(PCD_HandleTypeDef *h, uint8_t ep, uint16_t size, uint8_t type) { (void)h; (void)size; opened[ep] = type + 1; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_EP_Transmit(PCD_HandleTypeDef *h, uint8_t ep, uint8_t *d, uint32_t n) { (void)h; assert(n <= 64 && !in[ep & 15].full); in[ep & 15].data = d; in[ep & 15].len = n; in[ep & 15].full = 1; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_EP_Receive(PCD_HandleTypeDef *h, uint8_t ep, uint8_t *d, uint32_t n) { (void)h; out[ep & 15].data = d; out[ep & 15].room = n; out[ep & 15].armed = 1; return HAL_OK; }
uint32_t HAL_PCD_EP_GetRxCount(PCD_HandleTypeDef const *h, uint8_t ep) { (void)h; return out[ep & 15].got; }
HAL_StatusTypeDef HAL_PCD_EP_SetStall(PCD_HandleTypeDef *h, uint8_t ep) { (void)h; in[ep & 15].stalled = 1; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_EP_ClrStall(PCD_HandleTypeDef *h, uint8_t ep) { (void)h; in[ep & 15].stalled = 0; return HAL_OK; }
HAL_StatusTypeDef HAL_PCD_SetAddress(PCD_HandleTypeDef *h, uint8_t a) { (void)h; (void)a; return HAL_OK; }
void HAL_PCD_IRQHandler(PCD_HandleTypeDef *h) { (void)h; assert(irq_off); }
void HAL_NVIC_DisableIRQ(int irq) { (void)irq; irq_off = 1; }
void HAL_NVIC_ClearPendingIRQ(int irq) { (void)irq; }

static uint32_t take(unsigned ep, uint8_t *to)
{
    assert(in[ep].full);
    const uint32_t n = in[ep].len;
    if (n != 0u) memcpy(to, in[ep].data, n);
    in[ep].full = 0;
    HAL_PCD_DataInStageCallback(&hpcd_USB_OTG_HS, (uint8_t)ep);
    return n;
}

/* Returns the bytes read, or -1 for a stall. */
static int control(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len, uint8_t *data)
{
    const uint8_t s[8] = {type, request, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8), (uint8_t)len, (uint8_t)(len >> 8)};
    memcpy(hpcd_USB_OTG_HS.Setup, s, 8);
    in[0].stalled = 0;
    out[0].armed = 0;
    HAL_PCD_SetupStageCallback(&hpcd_USB_OTG_HS);
    if (in[0].stalled) return -1;
    uint8_t packet[64];
    if ((type & 0x80u) != 0u) {
        uint32_t got = 0, n;
        do {
            n = take(0, packet);
            memcpy(data + got, packet, n);
            got += n;
        } while (n == 64u && got < len);
        assert(out[0].armed && out[0].room == 0u); /* ready for the status packet */
        return (int)got;
    }
    if (len != 0u) {
        assert(out[0].armed && out[0].room == len);
        memcpy(out[0].data, data, len);
        HAL_PCD_DataOutStageCallback(&hpcd_USB_OTG_HS, 0u);
    }
    assert(take(0, packet) == 0u);
    return 0;
}

static void send(const uint8_t *data, uint32_t n)
{
    assert(out[1].armed && n <= out[1].room);
    memcpy(out[1].data, data, n);
    out[1].armed = 0;
    out[1].got = n;
    HAL_PCD_DataOutStageCallback(&hpcd_USB_OTG_HS, 1u);
}

int main(void)
{
    uint8_t d[512], byte;
    assert(!usb_serial_read(&byte) && usb_serial_write(d, 4) == 0u);
    assert(usb_serial_start() && irq_off);
    for (int round = 0; round < 2; ++round) { /* also after unplugging in the middle of things */
        HAL_PCD_ResetCallback(&hpcd_USB_OTG_HS);
        in[1].full = 0;
        assert(usb_serial_write(d, 4) == 0u && usb_serial_idle());
        assert(control(0x80, 6, 0x0100, 0, 64, d) == 18 && d[0] == 18 && d[4] == 2 && d[8] == 0x09 && d[9] == 0x12 && d[10] == 2);
        control(0, 5, 7, 0, 0, NULL);
        assert(control(0x80, 6, 0x0200, 0, 9, d) == 9 && d[2] == 67 && d[3] == 0);
        assert(control(0x80, 6, 0x0200, 0, 255, d) == 67);
        unsigned at = 0, interfaces = 0, endpoints = 0;
        for (; at < 67u; at += d[at]) { assert(d[at] >= 2); interfaces += d[at + 1] == 4; endpoints += d[at + 1] == 5; }
        assert(at == 67u && interfaces == 2 && endpoints == 3);
        assert(control(0x80, 6, 0x0300, 0, 255, d) == 4);
        assert(control(0x80, 6, 0x0302, 0x0409, 255, d) == 2 + 2 * 21 && d[2] == 'H');
        assert(control(0x80, 6, 0x0303, 0x0409, 255, d) == -1 && control(0x80, 6, 0x0600, 0, 10, d) == -1);
        control(0, 9, 1, 0, 0, NULL);
        assert(opened[0x81] == EP_TYPE_BULK + 1 && opened[0x01] == EP_TYPE_BULK + 1 && opened[0x82] == EP_TYPE_INTR + 1);
        assert(control(0x80, 8, 0, 0, 1, d) == 1 && d[0] == 1);
        uint8_t coding[7] = {0, 0x10, 0x0E, 0, 0, 0, 8}, back[7];
        assert(control(0x21, 0x20, 0, 0, 7, coding) == 0 && control(0xA1, 0x21, 0, 0, 7, back) == 7 && !memcmp(coding, back, 7));
        assert(control(0x21, 0x22, 3, 0, 0, NULL) == 0);
        /* Host to board: the next packet is only taken after the last byte was read. */
        uint8_t next = 0, want = 0;
        for (uint32_t n = 1; n <= 64; ++n) {
            uint8_t p[64];
            for (uint32_t i = 0; i < n; ++i) p[i] = next++;
            send(p, n);
            for (uint32_t i = 0; i < n; ++i) { assert(!out[1].armed); assert(usb_serial_read(&byte) && byte == want++); }
            assert(out[1].armed && !usb_serial_read(&byte));
        }
        send(d, 0);
        assert(out[1].armed);
        /* Board to host, in short packets. */
        uint8_t big[300], got[300];
        for (unsigned i = 0; i < sizeof(big); ++i) big[i] = (uint8_t)(i * 7u);
        for (size_t sent = 0, seen = 0; seen < sizeof(big);) {
            sent += usb_serial_write(big + sent, sizeof(big) - sent);
            assert(!usb_serial_idle() && usb_serial_write(big, 1) == 0u);
            const uint32_t n = take(1, got + seen);
            assert(n > 0u && n < 64u);
            seen += n;
            assert(seen == sent);
        }
        assert(!memcmp(big, got, sizeof(big)) && usb_serial_idle());
        assert(usb_serial_write(big, 10) == 10u); /* never fetched: pulled out */
        send(big, 5);
    }
    usb_serial_stop();
    assert(!usb_serial_read(&byte) && usb_serial_idle());
    puts("ok");
    return 0;
}
