#ifndef __LOG_H__
#define __LOG_H__

#include <stdint.h>
#include "main.h"                  /* ← 加这一行，带进 core_cm4.h */
#include <stddef.h>                /* NULL 的正规来源 */
#include "FreeRTOS.h"
#include "task.h"

void     LOG_Put(const uint8_t *p, uint16_t len);  /* fputc 调；满了丢新 + 置溢出标志 */
uint16_t LOG_Get(uint8_t *dst, uint16_t max);      /* 日志泵调；返回实际取到的字节数 */
void     LOG_Flush(void);                          /* 断线/reconnect 时清空 */
uint8_t  LOG_TakeOverflow(void);                   /* 读并清除溢出标志，供泵补提示行 */

#endif
