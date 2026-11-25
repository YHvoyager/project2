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
 * 现象是"帧永远拼不完整，ACK/NAK 都不回"。
 * 必须是 2 的幂（代码用掩码取余）。 */
#define ESP_RX_SIZE 4096u
#define ESP_RX_MASK (ESP_RX_SIZE - 1u) // 接收缓冲区掩码

/* 指令执行结果 */
typedef enum
{
    ESP_OK = 0, /* 收到 OK */
    ESP_FAIL,   /* 收到 ERROR / FAIL */
    ESP_TIMEOUT /* 超时未收到终结响应 */
} esp_ret_t;

void       ESP_Init(void);                                                /* 启动 DMA + IDLE，上电后调一次 */
void       ESP_IdleIsr(void);                                             /* 由 USART3_IRQHandler 调用 */
void       ESP_SendLine(const char *cmd);                                 /* 发一行（自动补 CR LF） */
void       ESP_Flush(void);                                               /* 丢弃环冲里所有未读字节 */
uint8_t    ESP_GetByte(uint8_t *c);                                    /* 环冲取 1 字节，1=成功 */
uint8_t    ESP_ReadLine(char *out, uint16_t max, uint32_t timeout_ms); /* 取一整行，1=完整行 */
esp_ret_t  ESP_Cmd(const char *cmd, uint32_t timeout_ms);            /* 发指令并等 OK/ERROR */
uint16_t   ESP_ReadRaw(uint8_t *dst, uint16_t max);                   /* 按字节取，不拼行 */
uint8_t    ESP_RawPending(void);                                       /* 环冲里还有没有字节 */
uint8_t    ESP_EnterPassthru(void);                                    /* 进透传，1=成功（此后 AT 失效） */
uint8_t    ESP_ExitPassthru(void);
void       ESP_SendData(const uint8_t *data, uint16_t len); /* 透传态下行通道：原样发送，不补 CRLF、不回显到 TFT */
uint8_t    ESP_TryHighBaud(void);                        /* 协商提速到 460800，失败回退 115200 */
BaseType_t ESP12S_TaskCreate(void);

/* ---------- 串口助手用的 UI 显示通道 ----------
 * ESP_ReadLine 每读到一行就镜像一份进环冲，LVGL 任务用 ESP_UiTake() 取走显示。
 * 不让 LVGL 直接读，是因为行拼装缓冲 s_line 是全局唯一的（两个读者会抢字符），
 * 且 LVGL 非线程安全。单生产者 + 单消费者，head/tail 无锁。 */

/* 裸发送，不补 CR/LF。串口助手的 Send 按钮走这条 —— 后缀由用户自己加。 */
void ESP_SendRaw(const uint8_t *data, uint16_t len);

/* 取走待显示文本（含 TX 回显 "> xxx"），返回字节数，0 = 暂无。 */
uint16_t ESP_UiTake(char *dst, uint16_t max);

#endif
