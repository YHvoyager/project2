#ifndef __ESP12S_H__
#define __ESP12S_H__

#include "main.h"
#include "usart.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

/* DMA 接收缓冲。必须装得下最大的一帧 —— OTA 的 DATA 帧是
 * 2+5+1024+2 = 1033 字节，512 根本不够：
 * DMA 是循环缓冲，1033 字节会回绕两圈，IDLE 里算出的长度只剩
 * 1033 mod 512 = 9，其余 1024 字节被静默丢弃。
 * 现象是"帧永远拼不完整，ACK/NAK 都不回"。必须是 2 的幂。 */
#define ESP_RX_SIZE 4096u
#define ESP_RX_MASK (ESP_RX_SIZE - 1u)

/* 指令执行结果 */
typedef enum
{
    ESP_OK = 0, /* 收到 OK */
    ESP_FAIL,   /* 收到 ERROR / FAIL */
    ESP_TIMEOUT /* 超时未收到终结响应 */
} esp_ret_t;

/* =================== 对外接口（APP 层可用） ===================
 * 模块内部分层，各自的头文件：
 *     ESP_AT.h    串口驱动 + AT 收发（内部）
 *     ESP_LINK.h  WiFi / 透传 / TCP / OTA 协调（内部）
 *     ESP_SNTP.h  网络对时
 *     ESP12S.c    任务与门面（本文件）
 * 下面这些是唯一对外的承诺，其余都别在 APP 层直接调。
 * ============================================================== */

void       ESP_IdleIsr(void);        /* 由 USART3_IRQHandler 调用 */
BaseType_t ESP12S_TaskCreate(void);

/* 链路状态查询（状态栏用，任意任务可调） */
uint8_t ESP_IsWifiConnected(void);
uint8_t ESP_IsWifiTrying(void);

/* 串口助手：投递一条 AT 指令（非阻塞，末尾不用带 CRLF） */
uint8_t ESP_PostLine(const char *line);

/* 请求切到 OTA 模式。只置标志，建连由 ESP 任务做。
 * 串口助手发 "OTA" 会调它；以后 MQTT 收到升级命令也调它。 */
void ESP_RequestOta(void);

/* OTA 收尾：复位 MCU 之前把模块拉回干净状态（退透传 + AT+RST + 拉 RST 线）。
 * 不做的话，MCU 复位后 ESP 还停在 460800 + 透传态，之后所有 AT 全部超时。 */
void ESP_EnsureCleanForReboot(void);

/* 透传态下行通道：原样发送，不补 CRLF、不回显到 TFT（ESP_OTA.c 用） */
void ESP_SendData(const uint8_t *data, uint16_t len);

/* 取走待显示的串口文本（LVGL 任务用） */
uint16_t ESP_UiTake(char *dst, uint16_t max);

#endif
