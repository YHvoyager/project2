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

/* ---------- 网络对时（SNTP） ----------
 * 前提：WiFi 已连上（AT+CWJAP 成功），且在命令模式（不是透传态）。
 * 时区固定按 UTC+8 取，返回的是本地时间，可直接灌进 RTC。 */

/* 取一次网络时间。成功返回 ESP_OK 并填满 6 个出参 */
esp_ret_t ESP_GetSntpTime(uint16_t *year, uint8_t *month, uint8_t *day,
                          uint8_t *hour, uint8_t *minute, uint8_t *second);

/* 取网络时间并写入 RTC。1 = 已写入；0 = 失败（RTC 保持原值） */
uint8_t ESP_SyncRtcTime(void);

/* ---------- 链路状态查询（给 UI 状态栏用，任意任务可调） ----------
 * 状态在 ESP_ReadLine 里按 URC 实时更新，不依赖主循环的轮询结果，
 * 所以掉线能立刻反映出来。 */
uint8_t    ESP_IsWifiConnected(void); /* 1 = 已连上热点并拿到 IP */
uint8_t    ESP_IsWifiTrying(void);    /* 1 = 正在连（CWJAP 还没结果） */

/* ---------- 屏幕串口助手用：投递一条 AT 指令 ----------
 * 非阻塞，任意任务可调。真正的发送在 ESP 任务里做，原因有三：
 *   ① 发送前可能要退出透传，那要 2.2 秒静默，不能卡在 LVGL 任务里；
 *   ② 透传态下发 AT 会被当成 TCP 数据，ESP 根本不解析；
 *   ③ ESP 任务的 ESP_Cmd 正在等应答时，别从别的任务插一脚抢串口。
 * 指令末尾不用自己带 CRLF，ESP_SendLine 会补。 */
uint8_t    ESP_PostLine(const char *line); /* 1 = 已投递；0 = 参数为空 */

/* ---------- OTA 收尾专用：复位 MCU 之前把模块拉回干净状态 ----------
 * 调用场景：ESP_OTA 收完固件、写完元数据、回完 ACK，即将 NVIC_SystemReset() 之前。
 * 做的事：退出透传 → AT+RST → 再拉一次 RST 兜底，全程不依赖返回值。
 * 为什么必须做：MCU 软复位后 usart.c 重新按 115200 初始化，而 ESP 不会断电，
 * 它还停在 OTA 时的 460800 + 透传态 —— 两边对不上，所有 AT 全部超时，
 * 现象就是"OTA 完成后一直显示 WiFi 没连上，必须关一次电源才好"。 */
void       ESP_EnsureCleanForReboot(void);

/* ---------- 串口助手用的 UI 显示通道 ----------
 * ESP_ReadLine 每读到一行就镜像一份进环冲，LVGL 任务用 ESP_UiTake() 取走显示。
 * 不让 LVGL 直接读，是因为行拼装缓冲 s_line 是全局唯一的（两个读者会抢字符），
 * 且 LVGL 非线程安全。单生产者 + 单消费者，head/tail 无锁。 */

/* 裸发送，不补 CR/LF。串口助手的 Send 按钮走这条 —— 后缀由用户自己加。 */
void ESP_SendRaw(const uint8_t *data, uint16_t len);

/* 取走待显示文本（含 TX 回显 "> xxx"），返回字节数，0 = 暂无。 */
uint16_t ESP_UiTake(char *dst, uint16_t max);

#endif
