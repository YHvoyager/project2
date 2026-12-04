#ifndef __APP_MQTT_H__
#define __APP_MQTT_H__

#include "Communication/ESP12S.h" /* esp_ret_t / ESP_Cmd */
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

/* 连接状态。
 * ★ 它的真实来源是 g_net.mqtt_ok —— 由两处共同维护：
 *     · MQTT_Connect() 收到 AT+MQTTCONN 的 OK（同步证据，必须置位；
 *       某些固件不回 +MQTTCONNECTED，只靠 URC 会变成每 5 秒无限重连）
 *     · ESP_ReadLine() 里的 +MQTTCONNECTED / +MQTTDISCONNECTED URC（异步掉线）
 *   不在这里另存一份 static，避免"两份状态各说各话"。 */
typedef enum
{
    MQTT_READY = 0,
    MQTT_NOT_READY = 1,
} mqtt_ready_t;

/* 发布周期。任务层的失败重试间隔也用它 —— 一个魔数，别散成两处。 */
#define MQTT_PUB_PERIOD_MS 5000

esp_ret_t MQTT_Connect(void);  /* 连 broker；成功才把 mqtt_ok 置 1 */
mqtt_ready_t MQTT_Status(void); /* 读 g_net.mqtt_ok，任意任务可调 */

/* 断开 broker 并释放 socket。
 * ★ ESP-AT 没有 AT+MQTTDISCONN —— 断开唯一的方式就是 AT+MQTTCLEAN=<LinkID>。
 *   OTA 要切透传前必须调它，否则 CIPSTART 拿不到 socket，
 *   而且透传态下 MQTT 的 +MQTTSUBRECV 文本会混进固件二进制流。 */
esp_ret_t MQTT_Disconnect(void);

esp_ret_t MQTT_Subscribe(void); /* 订阅下行命令 topic */
esp_ret_t MQTT_Publish(const char *payload); /* 发到数据 topic */
esp_ret_t MQTT_PublishTH(void);              /* 取当前温湿度拼 JSON 发布 */

#endif
