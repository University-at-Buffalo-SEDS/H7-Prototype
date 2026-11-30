/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.h
  * @brief          : Header for main.c file.
  *                   This file contains the common defines of the application.
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Define to prevent recursive inclusion -------------------------------------*/
#ifndef __MAIN_H
#define __MAIN_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "stm32h7xx_hal.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */

/* USER CODE END Includes */

/* Exported types ------------------------------------------------------------*/
/* USER CODE BEGIN ET */

/* USER CODE END ET */

/* Exported constants --------------------------------------------------------*/
/* USER CODE BEGIN EC */

/* USER CODE END EC */

/* Exported macro ------------------------------------------------------------*/
/* USER CODE BEGIN EM */

/* USER CODE END EM */

/* Exported functions prototypes ---------------------------------------------*/
void Error_Handler(void);

/* USER CODE BEGIN EFP */

/* USER CODE END EFP */

/* Private defines -----------------------------------------------------------*/
#define FDCAN1_RX_Pin GPIO_PIN_8
#define FDCAN1_RX_GPIO_Port GPIOB
#define RAM_DQ7_Pin GPIO_PIN_11
#define RAM_DQ7_GPIO_Port GPIOG
#define DEBUG_SWCLK_Pin GPIO_PIN_14
#define DEBUG_SWCLK_GPIO_Port GPIOA
#define FDCAN1_TX_Pin GPIO_PIN_9
#define FDCAN1_TX_GPIO_Port GPIOB
#define USART2_TX_Pin GPIO_PIN_5
#define USART2_TX_GPIO_Port GPIOD
#define SD_CMD_Pin GPIO_PIN_2
#define SD_CMD_GPIO_Port GPIOD
#define SD_CK_Pin GPIO_PIN_12
#define SD_CK_GPIO_Port GPIOC
#define DEBUG_SWDIO_Pin GPIO_PIN_13
#define DEBUG_SWDIO_GPIO_Port GPIOA
#define USB_D_P_Pin GPIO_PIN_12
#define USB_D_P_GPIO_Port GPIOA
#define RAM_DQ6_Pin GPIO_PIN_10
#define RAM_DQ6_GPIO_Port GPIOG
#define SD_D3_Pin GPIO_PIN_11
#define SD_D3_GPIO_Port GPIOC
#define SD_D2_Pin GPIO_PIN_10
#define SD_D2_GPIO_Port GPIOC
#define USB_D_N_Pin GPIO_PIN_11
#define USB_D_N_GPIO_Port GPIOA
#define RAM_RWDS_Pin GPIO_PIN_15
#define RAM_RWDS_GPIO_Port GPIOG
#define RAM_CSn_Pin GPIO_PIN_12
#define RAM_CSn_GPIO_Port GPIOG
#define USART2_RX_Pin GPIO_PIN_6
#define USART2_RX_GPIO_Port GPIOD
#define SD_D0_Pin GPIO_PIN_8
#define SD_D0_GPIO_Port GPIOC
#define SD_D1_Pin GPIO_PIN_9
#define SD_D1_GPIO_Port GPIOC
#define RAM_DQ1_Pin GPIO_PIN_1
#define RAM_DQ1_GPIO_Port GPIOF
#define RAM_DQ0_Pin GPIO_PIN_0
#define RAM_DQ0_GPIO_Port GPIOF
#define RAM_DQ2_Pin GPIO_PIN_2
#define RAM_DQ2_GPIO_Port GPIOF
#define SD_CARD_DET_Pin GPIO_PIN_2
#define SD_CARD_DET_GPIO_Port GPIOG
#define RAM_CK_Pin GPIO_PIN_4
#define RAM_CK_GPIO_Port GPIOF
#define RAM_DQ3_Pin GPIO_PIN_3
#define RAM_DQ3_GPIO_Port GPIOF
#define RAM_RESETn_Pin GPIO_PIN_13
#define RAM_RESETn_GPIO_Port GPIOD
#define OSC_IN_Pin GPIO_PIN_0
#define OSC_IN_GPIO_Port GPIOH
#define FLASH_INTn_Pin GPIO_PIN_15
#define FLASH_INTn_GPIO_Port GPIOD
#define FLASH_INTn_EXTI_IRQn EXTI15_10_IRQn
#define LED8_Pin GPIO_PIN_15
#define LED8_GPIO_Port GPIOB
#define LED3_Pin GPIO_PIN_14
#define LED3_GPIO_Port GPIOB
#define LED9_Pin GPIO_PIN_8
#define LED9_GPIO_Port GPIOD
#define LED2_Pin GPIO_PIN_13
#define LED2_GPIO_Port GPIOB
#define BUFFER3_Pin GPIO_PIN_2
#define BUFFER3_GPIO_Port GPIOC
#define BUFFER4_Pin GPIO_PIN_3
#define BUFFER4_GPIO_Port GPIOC
#define FLASH_DS_Pin GPIO_PIN_5
#define FLASH_DS_GPIO_Port GPIOC
#define LED4_Pin GPIO_PIN_9
#define LED4_GPIO_Port GPIOH
#define LED6_Pin GPIO_PIN_12
#define LED6_GPIO_Port GPIOB
#define FLASH_DQ2_Pin GPIO_PIN_7
#define FLASH_DQ2_GPIO_Port GPIOA
#define FLASH_CKn_Pin GPIO_PIN_11
#define FLASH_CKn_GPIO_Port GPIOF
#define RAM_DQ5_Pin GPIO_PIN_1
#define RAM_DQ5_GPIO_Port GPIOG
#define LED5_Pin GPIO_PIN_10
#define LED5_GPIO_Port GPIOH
#define LED7_Pin GPIO_PIN_12
#define LED7_GPIO_Port GPIOH
#define UART4_TX_Pin GPIO_PIN_0
#define UART4_TX_GPIO_Port GPIOA
#define UART4_RX_Pin GPIO_PIN_1
#define UART4_RX_GPIO_Port GPIOA
#define BUFFER2_Pin GPIO_PIN_1
#define BUFFER2_GPIO_Port GPIOA
#define DAC1_OUT1_Pin GPIO_PIN_4
#define DAC1_OUT1_GPIO_Port GPIOA
#define DAC1_OUT2_Pin GPIO_PIN_5
#define DAC1_OUT2_GPIO_Port GPIOA
#define FLASH_CK_Pin GPIO_PIN_2
#define FLASH_CK_GPIO_Port GPIOB
#define RAM_DQ4_Pin GPIO_PIN_0
#define RAM_DQ4_GPIO_Port GPIOG
#define FLASH_DQ4_Pin GPIO_PIN_7
#define FLASH_DQ4_GPIO_Port GPIOE
#define FLASH_RSTOn_Pin GPIO_PIN_11
#define FLASH_RSTOn_GPIO_Port GPIOB
#define LED1_Pin GPIO_PIN_6
#define LED1_GPIO_Port GPIOH
#define FLASH_DQ0_Pin GPIO_PIN_2
#define FLASH_DQ0_GPIO_Port GPIOA
#define BUFFER1_Pin GPIO_PIN_0
#define BUFFER1_GPIO_Port GPIOA
#define FLASH_DQ5_Pin GPIO_PIN_3
#define FLASH_DQ5_GPIO_Port GPIOH
#define FLASH_DQ3_Pin GPIO_PIN_6
#define FLASH_DQ3_GPIO_Port GPIOA
#define FLASH_DQ1_Pin GPIO_PIN_0
#define FLASH_DQ1_GPIO_Port GPIOB
#define FLASH_DQ7_Pin GPIO_PIN_10
#define FLASH_DQ7_GPIO_Port GPIOE
#define FLASH_RESETn_Pin GPIO_PIN_14
#define FLASH_RESETn_GPIO_Port GPIOF
#define FLASH_DQ6_Pin GPIO_PIN_9
#define FLASH_DQ6_GPIO_Port GPIOE
#define FLASH_CSn_Pin GPIO_PIN_11
#define FLASH_CSn_GPIO_Port GPIOE

/* USER CODE BEGIN Private defines */

/* USER CODE END Private defines */

#ifdef __cplusplus
}
#endif

#endif /* __MAIN_H */
