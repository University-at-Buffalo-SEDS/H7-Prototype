#pragma once
/* A stand-in for the HAL's USB device driver: tests/test_usb_serial.py plays the host. */
#include <stdint.h>
#include <string.h>
typedef enum { HAL_OK = 0, HAL_ERROR } HAL_StatusTypeDef;
enum { HAL_PCD_STATE_RESET = 0, HAL_PCD_STATE_READY = 1 };
enum { EP_TYPE_CTRL, EP_TYPE_ISOC, EP_TYPE_BULK, EP_TYPE_INTR };
enum { OTG_HS_IRQn = 77 };
typedef struct { uint32_t Setup[12]; int State; } PCD_HandleTypeDef;
extern PCD_HandleTypeDef hpcd_USB_OTG_HS;
void MX_USB_OTG_HS_PCD_Init(void);
HAL_StatusTypeDef HAL_PCD_Start(PCD_HandleTypeDef *h);
HAL_StatusTypeDef HAL_PCD_Stop(PCD_HandleTypeDef *h);
HAL_StatusTypeDef HAL_PCD_DeInit(PCD_HandleTypeDef *h);
HAL_StatusTypeDef HAL_PCD_EP_Open(PCD_HandleTypeDef *h, uint8_t ep, uint16_t size, uint8_t type);
HAL_StatusTypeDef HAL_PCD_EP_Transmit(PCD_HandleTypeDef *h, uint8_t ep, uint8_t *data, uint32_t len);
HAL_StatusTypeDef HAL_PCD_EP_Receive(PCD_HandleTypeDef *h, uint8_t ep, uint8_t *data, uint32_t len);
uint32_t HAL_PCD_EP_GetRxCount(PCD_HandleTypeDef const *h, uint8_t ep);
HAL_StatusTypeDef HAL_PCD_EP_SetStall(PCD_HandleTypeDef *h, uint8_t ep);
HAL_StatusTypeDef HAL_PCD_EP_ClrStall(PCD_HandleTypeDef *h, uint8_t ep);
HAL_StatusTypeDef HAL_PCD_SetAddress(PCD_HandleTypeDef *h, uint8_t address);
void HAL_PCD_IRQHandler(PCD_HandleTypeDef *h);
void HAL_NVIC_DisableIRQ(int irq);
void HAL_NVIC_ClearPendingIRQ(int irq);
static inline uint32_t __get_PRIMASK(void) { return 0u; }
static inline void __set_PRIMASK(uint32_t v) { (void)v; }
static inline void __disable_irq(void) {}
