/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    rtc.c
  * @brief   This file provides code for the configuration
  *          of the RTC instances.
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
/* Includes ------------------------------------------------------------------*/
#include "rtc.h"

/* USER CODE BEGIN 0 */
#include <stdio.h>

/* ============================ 时间基准 ============================
 * RTC 由 LSE（32.768kHz）+ VBAT 一直走，所以「时间只在第一次设一次」。
 * 判断依据是备份寄存器 RTC_BKP_DR0 里的一枚魔数：
 *   - 没有魔数（首次上电 / 掉过 VBAT / 手动复位过备份域）→ 写入下面的默认时间
 *   - 有魔数（正常重启、复位键、重新烧录）              → 保持走时，绝不覆盖
 * 为什么不能像 CubeMX 默认那样每次上电都 SetTime：
 *   那样每次重启时间都会跳回同一个点，永远走不准，也无法做历史记录的时间戳。
 *
 * 想重新对时，两种办法：
 *   1) RTC_FORCE_SET 改成 1 烧一次，再改回 0（临时用）
 *   2) 运行中调 RTC_SetDateTime(...)
 * 实际运行时的主路径是 2：ESP12S 任务在上电后 WiFi 一连上就发 SNTP 请求，
 * 解析出时间后调 RTC_SetDateTime() 覆盖这里的默认值（见 ESP_SyncRtcTime）。
 * 所以上面的默认值只是"没网时的兜底"，正常联网不需要改它。
 * ================================================================ */
#define RTC_FORCE_SET       0           /* 1 = 每次上电都按下面默认值重设 */
#define RTC_BKP_MAGIC       0x5A5AU     /* "时间已设置"标记 */
#define RTC_BKP_MAGIC_REG   RTC_BKP_DR0 /* 用备份寄存器 DR0 存标记 */

#define RTC_DEF_YEAR        2026
#define RTC_DEF_MONTH       11
#define RTC_DEF_DAY         29
#define RTC_DEF_HOUR        14
#define RTC_DEF_MIN         0
#define RTC_DEF_SEC         0

/* 坂本（Zeller 变体）公式算星期：返回 0=周日 … 6=周六。
 * 不需要查表，也不用 1970 年时间戳，2000~2099 全区间有效。 */
static uint8_t RTC_CalcWeekDay(uint16_t year, uint8_t month, uint8_t day)
{
    static const uint8_t t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    uint16_t y = year;
    uint8_t  w;

    if (month < 3U)
    {
        y -= 1U;                      /* 1、2 月按上一年的 13、14 月算 */
    }
    w = (uint8_t)((y + y / 4U - y / 100U + y / 400U + t[month - 1U] + day) % 7U);

    /* HAL 的定义是 1=MONDAY … 7=SUNDAY，公式给的是 0=SUNDAY */
    return (w == 0U) ? (uint8_t)RTC_WEEKDAY_SUNDAY : w;
}

/* USER CODE END 0 */

RTC_HandleTypeDef hrtc;

/* RTC init function */
void MX_RTC_Init(void)
{

  /* USER CODE BEGIN RTC_Init 0 */

  /* USER CODE END RTC_Init 0 */

  /* 2026-11-29 手工删除 CubeMX 生成的 sTime/sDate 局部变量与下面那两段
   * 无条件的 SetTime/SetDate（它们每次上电都写 BCD 0x00，即 2000-01-01）。
   * 日期时间统一由 Check_RTC_BKUP 里的受控设置负责。重新 Generate 会把
   * 这两段塞回来，看到就再删一次。 */

  /* USER CODE BEGIN RTC_Init 1 */
  /* 备份寄存器（BKP_DRx）默认是写保护的，必须先把 DBP 置位才能读/写。
   * PWR 时钟已在 SystemClock_Config 里开过，这里只补 DBP 这一位。
   * 少了这句：BKUPRead 恒读 0（时间会被反复重设），BKUPWrite 静默失败。 */
  HAL_PWR_EnableBkUpAccess();
  /* USER CODE END RTC_Init 1 */

  /** Initialize RTC Only
  */
  hrtc.Instance = RTC;
  hrtc.Init.HourFormat = RTC_HOURFORMAT_24;
  hrtc.Init.AsynchPrediv = 127;
  hrtc.Init.SynchPrediv = 255;
  hrtc.Init.OutPut = RTC_OUTPUT_DISABLE;
  hrtc.Init.OutPutPolarity = RTC_OUTPUT_POLARITY_HIGH;
  hrtc.Init.OutPutType = RTC_OUTPUT_TYPE_OPENDRAIN;
  if (HAL_RTC_Init(&hrtc) != HAL_OK)
  {
    /* 2026-11-29 改：原来 Error_Handler() 熔断整机。
     * 这里失败通常是 RTC 时钟没进来（进入 INIT 模式等不到 INITF），
     * 属于可选外设故障，打日志退出即可，不能连带屏幕/串口一起停。 */
    printf("[RTC] HAL_RTC_Init 失败，RTC 不可用\r\n");
    return;
  }

  /* USER CODE BEGIN Check_RTC_BKUP */
  /* ★ 只在"备份域里没有标记"时写一次时间。
   *   正常重启/按复位键/重新烧录，备份域不掉电，标记还在，时间保持连续；
   *   只有掉过 VBAT 或手动复位备份域，才会走一次默认值。 */
  if ((RTC_FORCE_SET != 0) ||
      (HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_MAGIC_REG) != RTC_BKP_MAGIC))
  {
    if (RTC_SetDateTime(RTC_DEF_YEAR, RTC_DEF_MONTH, RTC_DEF_DAY,
                        RTC_DEF_HOUR, RTC_DEF_MIN, RTC_DEF_SEC) == HAL_OK)
    {
      printf("[RTC] 备份域无标记，已写入默认时间 %04u-%02u-%02u %02u:%02u:%02u\r\n",
             RTC_DEF_YEAR, RTC_DEF_MONTH, RTC_DEF_DAY,
             RTC_DEF_HOUR, RTC_DEF_MIN, RTC_DEF_SEC);
    }
    else
    {
      printf("[RTC] 默认时间写入失败\r\n");
    }
  }
  /* USER CODE END Check_RTC_BKUP */

  /* 2026-11-29 手工删除：CubeMX 在这里无条件写 2000-01-01 00:00:00，
   * 会把上面设好的时间立刻覆盖掉，所以整段去掉（见 Check_RTC_BKUP）。 */
  /* USER CODE BEGIN RTC_Init 2 */
  /* USER CODE END RTC_Init 2 */

}

void HAL_RTC_MspInit(RTC_HandleTypeDef* rtcHandle)
{

  RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = {0};
  if(rtcHandle->Instance==RTC)
  {
  /* USER CODE BEGIN RTC_MspInit 0 */

  /* USER CODE END RTC_MspInit 0 */

  /** Initializes the peripherals clock
  */
    PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_RTC;
    PeriphClkInitStruct.RTCClockSelection = RCC_RTCCLKSOURCE_LSE;
    if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK)
    {
      /* 2026-11-29 改：原来是 Error_Handler() 熔断整机。
       * RTC 是可选外设，时钟源配不上只该让 RTC 不工作，
       * 不能让屏幕、串口、RS485 一起停摆（这项目的既定规则）。 */
      printf("[RTC] 时钟源配置失败，RTC 不可用\r\n");
      return;
    }

    /* RTC clock enable */
    __HAL_RCC_RTC_ENABLE();
  /* USER CODE BEGIN RTC_MspInit 1 */

  /* USER CODE END RTC_MspInit 1 */
  }
}

void HAL_RTC_MspDeInit(RTC_HandleTypeDef* rtcHandle)
{

  if(rtcHandle->Instance==RTC)
  {
  /* USER CODE BEGIN RTC_MspDeInit 0 */

  /* USER CODE END RTC_MspDeInit 0 */
    /* Peripheral clock disable */
    __HAL_RCC_RTC_DISABLE();
  /* USER CODE BEGIN RTC_MspDeInit 1 */

  /* USER CODE END RTC_MspDeInit 1 */
  }
}

/* USER CODE BEGIN 1 */
/**
  * @brief  设置 RTC 日期时间（RTC_FORMAT_BIN，直接给十进制数）
  * @param  year   2000~2099（RTC 内部只存两位，超出范围直接拒绝）
  * @retval HAL_OK / HAL_ERROR
  * @note   星期几不用传，内部按日期算。字段用 RTC_FORMAT_BIN 填十进制数，
  *         由 HAL 负责转 BCD；之前那份代码用 RTC_FORMAT_BCD 却填十进制值，
  *         这是"设完时间不对"的经典原因。
  */
HAL_StatusTypeDef RTC_SetDateTime(uint16_t year, uint8_t month, uint8_t day,
                                  uint8_t hour, uint8_t minute, uint8_t second)
{
    RTC_TimeTypeDef t = {0};
    RTC_DateTypeDef d = {0};

    if ((year < 2000U) || (year > 2099U) || (month < 1U) || (month > 12U) ||
        (day < 1U) || (day > 31U) || (hour > 23U) || (minute > 59U) || (second > 59U))
    {
        return HAL_ERROR;
    }

    /* 时间先写：HAL_RTC_SetTime 会顺带清掉 SSR（亚秒），再写日期最稳 */
    t.Hours          = hour;
    t.Minutes        = minute;
    t.Seconds        = second;
    t.DayLightSaving = RTC_DAYLIGHTSAVING_NONE;
    t.StoreOperation = RTC_STOREOPERATION_RESET;
    if (HAL_RTC_SetTime(&hrtc, &t, RTC_FORMAT_BIN) != HAL_OK)
    {
        return HAL_ERROR;
    }

    d.Year    = (uint8_t)(year - 2000U);
    d.Month   = month;
    d.Date    = day;
    d.WeekDay = RTC_CalcWeekDay(year, month, day);
    if (HAL_RTC_SetDate(&hrtc, &d, RTC_FORMAT_BIN) != HAL_OK)
    {
        return HAL_ERROR;
    }

    /* 打标记：告诉下一次上电"时间已经设过了，别再覆盖" */
    HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_MAGIC_REG, RTC_BKP_MAGIC);

    return HAL_OK;
}

/**
  * @brief  读 RTC 日期时间
  * @note   ★ 顺序不能反：HAL_RTC_GetTime 会锁住影子寄存器（RSF），
  *         HAL_RTC_GetDate 才把它解开。先 GetDate 再 GetTime 会读到
  *         未锁存的值，跨秒瞬间可能拿到"昨天的 23:59:60"这类脏数据。
  *         任何指针传 NULL 表示这项不要。
  */
HAL_StatusTypeDef RTC_GetDateTime(uint16_t *year, uint8_t *month, uint8_t *day,
                                  uint8_t *hour, uint8_t *minute, uint8_t *second,
                                  uint8_t *weekday)
{
    RTC_TimeTypeDef t = {0};
    RTC_DateTypeDef d = {0};

    if (HAL_RTC_GetTime(&hrtc, &t, RTC_FORMAT_BIN) != HAL_OK)
    {
        return HAL_ERROR;
    }
    if (HAL_RTC_GetDate(&hrtc, &d, RTC_FORMAT_BIN) != HAL_OK)
    {
        return HAL_ERROR;
    }

    if (year    != NULL) { *year    = (uint16_t)(2000U + d.Year); }
    if (month   != NULL) { *month   = d.Month; }
    if (day     != NULL) { *day     = d.Date; }
    if (hour    != NULL) { *hour    = t.Hours; }
    if (minute  != NULL) { *minute  = t.Minutes; }
    if (second  != NULL) { *second  = t.Seconds; }
    if (weekday != NULL) { *weekday = d.WeekDay; }

    return HAL_OK;
}

/* USER CODE END 1 */

