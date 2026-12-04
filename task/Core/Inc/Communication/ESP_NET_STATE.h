#ifndef __ESP_NET_STATE_H__
#define __ESP_NET_STATE_H__

#include <stdint.h>

/* ===================== 全局网络状态 =====================
 *
 * 为什么集中：原来 8 个 s_xxx 散在 ESP12S.c 各处，谁在改、谁在读
 * 只能靠翻代码。现在它们是一个结构体的字段，g_net.passthru 一眼能看出
 * "这是全局链路状态"，不再是某个孤立的 static。
 *
 * ★ 两条链路互斥（CIPMUX=0 时模块只有一条 TCP）：
 *     命令模式：cmd_link=1, ota_mode=0, passthru=0
 *               CIPMODE=0，收到的数据带 +IPD 头
 *     OTA  模式：ota_mode=1, passthru=1
 *               CIPMODE=1，收到的数据是裸字节
 *
 * 定义在 ESP12S.c，其余文件通过下面的 extern 访问。
 * ======================================================= */
typedef struct
{
    volatile uint8_t wifi_ok;     /* 已连上热点并拿到 IP */
    volatile uint8_t wifi_trying; /* CWJAP 已发出、结果还没回 */
    volatile uint8_t time_ok;     /* 本次上电已对过时 */
    uint32_t time_next_try;       /* 下次允许重试的 tick */

    volatile uint8_t cmd_link; /* 命令链路（普通 TCP）已建立 */
    volatile uint8_t tcp_ok;   /* OTA 链路（进透传前）已建立 */
    volatile uint8_t passthru; /* 已经在透传态 */
    volatile uint8_t ota_mode; /* 用户请求了 OTA */
    volatile uint8_t mqtt_ok;  /* broker 侧连接有效（MQTTCONN 成功 / +MQTTCONNECTED） */
} esp_net_state_t;

extern esp_net_state_t g_net;

#endif
