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

/* 追加一条记录。
 * ★ 参数是 ×10 定点整数，不是 float —— 本工程勾了 MicroLIB，
 *   microlib 的 printf 家族不支持 %f，"%.1f" 会静默输出空/乱码，
 *   写进卡里的数值列就是坏的，还不报错。整数拼接绕开这个坑。
 *   例：Temp=264 / Humi=392 → 写 "26.4,39.2"；Temp=-101 → "-10.1" */
uint8_t SD_Record(const char *date_str, const char *time_str,
                  int16_t Temp_x10, int16_t Humi_x10);

/* 从 TH_Value_t 取时间戳并落盘，内部转调 SD_Record() */
uint8_t DataRecord(TH_Value_t *value);

/* ---------------- 最近记录（内存环，供 UI 折线图） ----------------
 * TH 任务每分钟把均值推进环里；上电时 SD_HistoryLoad() 从 record.txt
 * 尾部补最近 30 条，所以重新烧录后不用等一分钟就能看到历史趋势。
 * 文件读写在 SD/采集任务一侧完成，LVGL 任务只读快照，
 * 避免两个任务同时操作 FatFs。
 */
#define SD_HISTORY_CAP 30u

typedef struct
{
    int16_t Temp_x10; /* 温度 ×10 */
    int16_t Humi_x10; /* 湿度 ×10 */
    uint8_t hh;       /* 0~23，time_valid=0 时无意义 */
    uint8_t mm;       /* 0~59 */
    uint8_t time_valid; /* 1=RTC 时间可用 */
    uint8_t rsv;
} SD_HistoryItem_t;

/* 追加一条到内存环（读 RTC 填时间）。每分钟调用一次。 */
void SD_HistoryPush(int16_t Temp_x10, int16_t Humi_x10);

/* 上电挂载 + SD_Init 成功后调用：从 record.txt 尾部读最近 max_points 条，
 * 覆盖内存环。返回实际读到的条数（0 = 没历史/读取失败）。 */
uint32_t SD_HistoryLoad(uint32_t max_points);

/* 每次环内容变化 +1，UI 轮询它判断是否需要重画 */
uint32_t SD_HistoryVersion(void);

/* 取最新 max_points 条（从旧到新）。返回条数，可跨任务调用。 */
uint32_t SD_HistorySnapshot(SD_HistoryItem_t *out, uint32_t max_points);

/* ---------------- SD 访问互斥 ----------------
 * ★ ffconf.h 里 _FS_REENTRANT = 0，FatFs 不是线程安全的：
 *   两个任务同时 f_open/f_write 会把 FAT 表和目录项写坏，
 *   事后表现为"文件名变成乱码"或"卡插电脑要扫描修复"。
 *
 * 现在碰文件系统的有三个任务：
 *   · task1     —— f_mount + SD_Init + SD_HistoryLoad（一次性）
 *   · TH 任务   —— 每分钟一条 record.txt
 *   · ESP 任务  —— 记住 WiFi 时写 wifi.txt
 * 所以所有访问都要先 SD_Take()、用完 SD_Give()。
 * 拿不到锁（超时）就当这次操作失败，别硬闯。
 *
 * 锁在 SD_Init() 里创建；在那之前返回"直接放行"，
 * 因为 task1 挂载前本来就不该有别的任务碰文件。 */
uint8_t SD_Take(uint32_t timeout_ms);
void SD_Give(void);

#endif
