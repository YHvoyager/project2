#ifndef __ESP_AT_H__
#define __ESP_AT_H__

#include "main.h"
#include "Communication/ESP12S.h" /* esp_ret_t */

/* æ³¢ç¹çï¼ä¸çµä¸æ¨¡åå¤ä½åä¸å®æ¯ 115200ï¼ååæåæç¨ 460800 */
#define ESP_BAUD_DEFAULT 115200u
#define ESP_BAUD_HIGH    460800u



/* ============ ESP 子模块内部接口 ============
 * 这些不是给 APP 层用的。之所以公开，只因为 ESP_LINK.c / ESP_SNTP.c
 * 要跨文件调用。APP 层请只用 ESP12S.h 里的那几个接口。
 * ============================================ */

void     ESP_Init(void);        /* 启动 DMA + IDLE，上电后调一次 */
void     ESP_Flush(void);       /* 丢弃环冲里所有未读字节 */

uint16_t ESP_ReadRaw(uint8_t *dst, uint16_t max);   /* 批量取原始字节（收固件用） */
uint8_t  ESP_GetByte(uint8_t *c);                   /* 取 1 字节，1 = 成功 */
uint8_t  ESP_ReadLine(char *out, uint16_t max, uint32_t timeout_ms);

void     ESP_SendLine(const char *cmd);                  /* 发一行，自动补 CR LF */
void     ESP_SendRaw(const uint8_t *data, uint16_t len); /* 裸发送，不补 CRLF */
esp_ret_t ESP_Cmd(const char *cmd, uint32_t timeout_ms); /* 发指令并等 OK/ERROR */

uint8_t  ESP_TryHighBaud(void);        /* 协商 460800，失败退回 115200 */
void     esp_set_baud(uint32_t baud);  /* 切换 UART 波特率（复位后必须回 115200） */
uint8_t  ESP_WaitReady(uint32_t timeout_ms); /* 等模块吐 "ready"（启动/复位后） */

void     esp_tx_lock(void);   /* 发送互斥：多任务共用一个串口 */
void     esp_tx_unlock(void);

/* 封锁/放开上行。退透传的 +++ 需要 1 秒静默，期间不许有任何字节出去 */
void     esp_at_block_tx(uint8_t on);

/* 串口事务锁：ESP_Cmd 执行期间独占，"发指令 + 等应答"不许被别人插进来读。
 * esp_drain 用 TryLock（非阻塞）让路 —— 用阻塞版会把 ESP 任务卡死。 */
uint8_t  ESP_AtTryLock(void);   /* 1 = 拿到了；0 = 有人在跑 ESP_Cmd */
void     ESP_AtUnlock(void);

/* 阻塞版事务锁：给"发指令 → 等提示符 → 裸发数据 → 等结果"这类
 * 跨多步的流程用（AT+MQTTPUBRAW）。持锁期间不许再调 ESP_Cmd，
 * 那会重复 take 同一把锁而死锁。 */
void     ESP_AtLock(void);

#endif
