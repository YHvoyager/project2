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
#include "stm32f4xx_hal.h"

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
#define SMOG_DO_Pin GPIO_PIN_2
#define SMOG_DO_GPIO_Port GPIOE
#define K1_Pin GPIO_PIN_3
#define K1_GPIO_Port GPIOE
#define K0_Pin GPIO_PIN_4
#define K0_GPIO_Port GPIOE
#define T_DO_Pin GPIO_PIN_6
#define T_DO_GPIO_Port GPIOE
#define FIRE_DO2_Pin GPIO_PIN_1
#define FIRE_DO2_GPIO_Port GPIOC
#define T_DIN_Pin GPIO_PIN_0
#define T_DIN_GPIO_Port GPIOA
#define FIRE_AO1_Pin GPIO_PIN_1
#define FIRE_AO1_GPIO_Port GPIOA
#define FIRE_AO2_Pin GPIO_PIN_4
#define FIRE_AO2_GPIO_Port GPIOA
#define SMOG_AO_Pin GPIO_PIN_5
#define SMOG_AO_GPIO_Port GPIOA
#define TFT_MISO_Pin GPIO_PIN_6
#define TFT_MISO_GPIO_Port GPIOA
#define D3_Pin GPIO_PIN_7
#define D3_GPIO_Port GPIOA
#define T_CLK_Pin GPIO_PIN_4
#define T_CLK_GPIO_Port GPIOC
#define W25_CS_Pin GPIO_PIN_0
#define W25_CS_GPIO_Port GPIOB
#define MAX485_EN_Pin GPIO_PIN_7
#define MAX485_EN_GPIO_Port GPIOE
#define T_CS_Pin GPIO_PIN_9
#define T_CS_GPIO_Port GPIOE
#define T_IRQ_Pin GPIO_PIN_10
#define T_IRQ_GPIO_Port GPIOE
#define W5500_SCS_Pin GPIO_PIN_13
#define W5500_SCS_GPIO_Port GPIOE
#define ESP12F_RST_Pin GPIO_PIN_11
#define ESP12F_RST_GPIO_Port GPIOB
#define TFT_RESET_Pin GPIO_PIN_12
#define TFT_RESET_GPIO_Port GPIOB
#define TFT_DC_RS_Pin GPIO_PIN_14
#define TFT_DC_RS_GPIO_Port GPIOB
#define TFT_CS_Pin GPIO_PIN_15
#define TFT_CS_GPIO_Port GPIOB
#define BUZ_Pin GPIO_PIN_12
#define BUZ_GPIO_Port GPIOD
#define TFT_SCK_Pin GPIO_PIN_3
#define TFT_SCK_GPIO_Port GPIOB
#define TFT_MOSI_Pin GPIO_PIN_5
#define TFT_MOSI_GPIO_Port GPIOB
#define FIRE_DO1_Pin GPIO_PIN_1
#define FIRE_DO1_GPIO_Port GPIOE
#define W25_MISO_Pin       GPIO_PIN_4
#define W25_MISO_GPIO_Port GPIOB

/* USER CODE BEGIN Private defines */

/* USER CODE END Private defines */

#ifdef __cplusplus
}
#endif

#endif /* __MAIN_H */
