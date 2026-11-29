#ifndef __SD_H__
#define __SD_H__

#include "bsp_driver_sd.h"
#include "sdio.h"
#include "APP_TempHumiPoll.h"
#include "fatfs.h"
#include "main.h"

uint8_t BSP_SD_ReadBlocks(uint32_t *pData, uint32_t ReadAddr,
                          uint32_t NumOfBlocks, uint32_t Timeout);

uint8_t BSP_SD_WriteBlocks(uint32_t *pData, uint32_t WriteAddr,
                           uint32_t NumOfBlocks, uint32_t Timeout);

/* ---------------- 温湿度记录（CSV, ver 2） ----------------
 * 文件    ：0:/record.txt（纯 ASCII，任何编辑器/Excel 直接开）
 * 列      ：date,time,temp_c,humi_rh
 * 示例    ：2026-11-29,15:31:07,26.4,39.2
 *
 * 为什么拆成 date / time 两列，而不是一列 "2026-11-29 15:31"：
 *   ① Excel 打开就是真正的日期列 + 时间列，能排序、能画图、能做透视；
 *   ② 逗号是分隔符，时间里的冒号不会和它冲突，脚本 split(',') 固定 4 段。
 * 为什么精确到秒：
 *   现在一分钟一条，分钟够用；但以后采样率一改，同分钟内多条就分不出先后。
 *   多写两个字符成本为零，换来格式不用再改一次。
 * 读不到 RTC 时两列都写 "--" —— 不写 2000-01-01 这种假时间，
 * 否则以后回看数据时分不清哪段是真的、哪段是没对时的。
 *
 * ★ 表头就是格式版本号：SD_Init() 会把文件开头和 SD_RECORD_COLS 逐字节比对，
 *   对不上（旧版 CSV / 空文件 / 被别的工具改过）就把旧文件改名成
 *   record_old.txt 归档，再新建 —— 绝不把两种格式混写进同一个文件。
 */
#define SD_RECORD_COLS "date,time,temp_c,humi_rh"

/* 校验/重建表头。必须在 f_mount 成功之后调用（由 task1 负责），
 * 太早调 f_stat 会返回 FR_NOT_READY，表头就永远写不上。 */
HAL_StatusTypeDef SD_Init(void);

uint8_t SD_Record(const char *date_str, const char *time_str,
                  float Temp, float Humi);
uint8_t DataRecord(TH_Value_t *value);

#endif
