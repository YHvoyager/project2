#ifndef __APP_SDTEST_H__
#define __APP_SDTEST_H__

#include "FreeRTOS.h"
#include "task.h"

/* ============================================================
 * SD 卡自检任务（应用层）
 *
 * 目的：一次性把 SDIO + FATFS 整条链路跑通，确认硬件没问题。
 * 步骤：
 *   0) 读 SDIO 层卡信息    —— 不经过文件系统，先证明"卡被识别了"
 *   1) f_mount             —— 挂载，失败会自动重试 5 次方便插卡
 *   2) f_getfree           —— 读 FAT 表算容量，证明 FAT 区读对了
 *   3) f_open + f_write    —— 建 sdtest.txt 并写入一段带 tick 的文字
 *   4) f_open + f_read     —— 读回并 strcmp 逐字节比对
 *
 * 跑完一次就 vTaskDelete 自杀，不会长期占 CPU。
 *
 * 注意：本任务假设 SD 卡由它独占访问。
 *       以后别的任务也要读写 SD 卡时，务必共用同一把互斥量。
 * ============================================================ */

/* ============================================================
 * ★ SD 卡功能总开关（2026-11-27）
 *
 * 0 = 完全隔离：不调用 MX_SDIO_SD_Init / MX_FATFS_Init，不创建自检任务。
 *     启动路径上不留任何 SD 相关代码，用来确认"系统本身"是好的。
 * 1 = 全开：初始化 SDIO + FATFS，并跑一次上电自检。
 *
 * 排障原则：先 0 烧一次，确认屏幕/温湿度/ESP 都正常（基线）；
 *           再把这里改 1 烧一次，看是不是 SD 把它拖死的。
 *           一次只动这一个开关，别同时改别的。
 * ============================================================ */
#define SD_FEATURE_ENABLE     1

/* ---------------- 任务配置 ---------------- */
/* 栈：512 字(2KB) → 768 字(3KB)。
 * 原因：本任务要在栈上跑 printf + FATFS 的 f_mount/f_getfree/f_open 调用链，
 *       _MAX_LFN=64 还会在栈上开长文件名缓冲。
 *       2026-11-27 用 2KB 时上电 1 秒后整个系统静默卡死，
 *       表现是屏幕定格、串口无输出 —— 栈溢出钩子关中断死循环。
 *       对比参考：LVGL 任务 1536 字(6KB)，温湿度任务 384 字(1.5KB，不跑 FATFS)。
 * ⚠ 加大之前先看 RAM：map 里 RW_IRAM1 只剩约 2.6KB 余量，一次别加太多。 */
#define SDTEST_TASK_STACK     768          /* 单位：字（1 字 = 4 字节，共 3KB） */
#define SDTEST_TASK_PRIORITY  2            /* 低于温湿度(3)：一次性任务不抢 CPU */
#define SDTEST_TASK_NAME      "SDTest"     /* 最长 9 字符（configMAX_TASK_NAME_LEN=10） */

#define SDTEST_RETRY_MAX      3            /* 挂载失败重试次数 */
#define SDTEST_RETRY_MS       1000         /* 重试间隔（毫秒） */

/* ---------------- 接口 ---------------- */
extern TaskHandle_t sdtest_handle;

/* 静态创建自检任务，在 start_task 里调用一次
 * 返回 pdPASS 成功，pdFAIL 失败 */
BaseType_t SDTest_TaskCreate(void);

#endif /* __APP_SDTEST_H__ */
