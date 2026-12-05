#ifndef __ESP_LINK_H__
#define __ESP_LINK_H__

#include "main.h"
#include "Communication/ESP12S.h"

/* 内部接口：由 ESP12S_Task 调度，APP 层不要直接调。
 * WiFi 接入、命令链路、透传切换、OTA 协调全在 ESP_LINK.c 里。 */

uint8_t   ESP_EnterPassthru(void);   /* 进透传，1 = 成功（此后 AT 失效） */
uint8_t   ESP_ExitPassthru(void);    /* 退透传，1 = 成功 */
esp_ret_t ESP_ConnectWifi(void);     /* CWMODE=1 + CWJAP（用记忆/默认值） */

/* 接入指定热点。空密码传 "" 表示开放网络。
 * 失败会把 g_net.wifi_ok 清掉 —— 否则主循环以为还连着，永远不重试。 */
esp_ret_t ESP_ConnectWifiEx(const char *ssid, const char *pwd);

esp_ret_t esp_open_tcp(void);        /* OTA 链路：CIPMODE=1 + CIPSTART */
esp_ret_t esp_open_cmd_link(void);   /* 命令链路：CIPMODE=0 + CIPSTART */

void      esp_pump_stream(void);             /* 透传态：把裸字节喂给 OTA 拆帧 */
void      esp_handle_passthru_timeout(void); /* 心跳超时 → 退回命令模式 */

/* 解析 "+IPD,<len>:<payload>"，命中 OTA 就切模式 */
void      esp_handle_ipd(const char *line);

/* 解析 MQTT 下行消息：payload 为 "ota" 就切 OTA 模式 */
void      esp_handle_mqtt_msg(const char *line);

/* 硬复位模块：停 DMA → 拉 PB11 → 切回 115200 → 重启 DMA → 清环冲。
 * 内部会调 ESP_Init()，所以可以在 ESP_Init() 之后再调一次，安全。
 * 启动时用它清掉「MCU 复位但 ESP 没断电」的残留会话。 */
void      esp_hard_reset(void);

#endif
