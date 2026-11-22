#ifndef __ESP12S_H__
#define __ESP12S_H__

#include "main.h"
#include "usart.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

#define ESP_RX_SIZE 512u               // DMA 接收缓冲区大小（必须是 2 的幂）
#define ESP_RX_MASK (ESP_RX_SIZE - 1u) // 接收缓冲区掩码

/* 指令执行结果 */
typedef enum
{
    ESP_OK = 0,  /* 收到 OK */
    ESP_FAIL,    /* 收到 ERROR / FAIL */
    ESP_TIMEOUT  /* 超时未收到终结响应 */
} esp_ret_t;

void      ESP_Init(void);                                             /* 启动 DMA + IDLE，上电后调一次 */
void      ESP_IdleIsr(void);                                          /* 由 USART3_IRQHandler 调用 */
void      ESP_SendLine(const char *cmd);                              /* 发一行（自动补 CR LF） */
void      ESP_Flush(void);                                            /* 丢弃环冲里所有未读字节 */
uint8_t   ESP_GetByte(uint8_t *c);                                    /* 环冲取 1 字节，1=成功 */
uint8_t   ESP_ReadLine(char *out, uint16_t max, uint32_t timeout_ms); /* 取一整行，1=完整行 */
esp_ret_t ESP_Cmd(const char *cmd, uint32_t timeout_ms);              /* 发指令并等 OK/ERROR */
uint8_t   ESP_TryHighBaud(void);                                      /* 协商提速到 460800，失败回退 115200 */
BaseType_t ESP12S_TaskCreate(void);

#endif
