#ifndef __ESP_SNTP_H__
#define __ESP_SNTP_H__

/* ESP-AT 的 SNTP 对时（从 ESP12S.c 拆出，实现见 ESP_SNTP.c）
 * 前提：WiFi 已连上，且在命令模式（不是透传态）。
 * 时区固定 UTC+8，返回的是本地时间，可直接灌进 RTC。 */

#include "main.h"
#include "Communication/ESP12S.h"   /* esp_ret_t */

/* 取一次网络时间。成功返回 ESP_OK 并填满 6 个出参 */
esp_ret_t ESP_GetSntpTime(uint16_t *year, uint8_t *month, uint8_t *day,
                          uint8_t *hour, uint8_t *minute, uint8_t *second);

/* 取网络时间并写入 RTC。1 = 已写入；0 = 失败（RTC 保持原值） */
uint8_t ESP_SyncRtcTime(void);

#endif
