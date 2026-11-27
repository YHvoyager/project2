/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    spi.h
  * @brief   This file contains all the function prototypes for
  *          the spi.c file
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
#ifndef __SPI_H__
#define __SPI_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* USER CODE BEGIN Includes */
/* SPI1 互斥量接口用到 BaseType_t / TickType_t / SemaphoreHandle_t，
 * 在这里统一引入：凡是 include 了 spi.h 的文件(W25Q16.c / lv_port_disp.c)
 * 都能拿到 pdTRUE / pdMS_TO_TICKS / portMAX_DELAY，不用各自去补。
 * 顺序要求：FreeRTOS.h 必须出现在 task.h / semphr.h 之前。 */
#include "FreeRTOS.h"
#include "semphr.h"
/* USER CODE END Includes */

extern SPI_HandleTypeDef hspi1;

extern SPI_HandleTypeDef hspi2;

/* USER CODE BEGIN Private defines */

/* USER CODE END Private defines */

void MX_SPI1_Init(void);
void MX_SPI2_Init(void);

/* USER CODE BEGIN Prototypes */

/* ------------------------------------------------------------------
 * SPI1 总线互斥量（TFT 屏和 W25Q16 共用 SPI1，必须抢占式互斥）
 *
 * 用法：
 *   开机初始化一次  SPI1_MutexInit();        // 在 start_task 里调用
 *   占用总线        SPI1_MutexTake(timeout); // 返回 pdTRUE 才算拿到
 *   释放总线        SPI1_MutexGive();
 *
 * 实现放在 spi.c 的 USER CODE BEGIN 1 区，CubeMX 重新生成不会冲掉。
 * ------------------------------------------------------------------ */
void        SPI1_MutexInit(void);
BaseType_t  SPI1_MutexTake(TickType_t timeout);
BaseType_t  SPI1_MutexGive(void);

/* USER CODE END Prototypes */

#ifdef __cplusplus
}
#endif

#endif /* __SPI_H__ */

