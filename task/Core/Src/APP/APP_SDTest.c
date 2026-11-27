/* ============================================================
 * SD 卡自检任务（应用层）
 *
 * 用 FATFS 把 SDIO 整条链路跑一遍：
 *   卡识别 -> 挂载 -> 读 FAT 表 -> 写文件 -> 读回比对
 *
 * 每一步失败都打印 FRESULT 的翻译，直接告诉你该查哪一层，
 * 不用再去翻 ff.h 的返回值表。
 *
 * 依赖 CubeMX 生成的这些符号（都是现成的，不用你写）：
 *   hsd      —— Core/Src/sdio.c 里的 SD_HandleTypeDef
 *   SDPath   —— FATFS/App/fatfs.c 里的盘符字符串，由 FATFS_LinkDriver 填成 "0:/"
 *   SDFatFS  —— FATFS/App/fatfs.c 里的文件系统对象
 *   SDFile   —— FATFS/App/fatfs.c 里的文件对象
 * ============================================================ */
#include "APP/APP_SDTest.h"
#include "fatfs.h"
#include "sdio.h"

#include <stdio.h>
#include <string.h>

/* ---------------- 静态任务的栈与 TCB ---------------- */
TaskHandle_t sdtest_handle;
static StackType_t  sdtest_stack[SDTEST_TASK_STACK];
static StaticTask_t sdtest_tcb;

static void SDTest_Task(void *pvParameters);
static void SDTest_Run(void);
static void SDTest_Hint(FRESULT fr);

/* ---------------- 对外：创建任务 ---------------- */
BaseType_t SDTest_TaskCreate(void)
{
    sdtest_handle = xTaskCreateStatic(
        (TaskFunction_t)SDTest_Task,
        (char *)SDTEST_TASK_NAME,
        (configSTACK_DEPTH_TYPE)SDTEST_TASK_STACK,
        (void *)NULL,
        (UBaseType_t)SDTEST_TASK_PRIORITY,
        (StackType_t *)sdtest_stack,
        (StaticTask_t *)&sdtest_tcb);

    return (sdtest_handle != NULL) ? pdPASS : pdFAIL;
}

/* ---------------- FRESULT 翻译成人话 ---------------- */
static void SDTest_Hint(FRESULT fr)
{
    switch (fr)
    {
    case FR_OK:
        printf("   -> OK\r\n");
        break;
    case FR_DISK_ERR:
        printf("   -> 底层读写错: 先查缓冲区是否 4 字节对齐, 再查接线/排线\r\n");
        break;
    case FR_NOT_READY:
        printf("   -> 卡没就绪: 4bit 的 D1~D3 没接好, 或 SDIO 时钟不对\r\n");
        break;
    case FR_NO_FILESYSTEM:
        printf("   -> 无文件系统: 卡不是 FAT32, 或被格成了 exFAT\r\n");
        break;
    case FR_NO_FILE:
        printf("   -> 文件不存在\r\n");
        break;
    case FR_WRITE_PROTECTED:
        printf("   -> 写保护\r\n");
        break;
    case FR_NOT_ENOUGH_CORE:
        printf("   -> 内存不够: 看 _MAX_LFN / _FS_LOCK 设置\r\n");
        break;
    case FR_TOO_MANY_OPEN_FILES:
        printf("   -> 打开文件数超了: 加大 _FS_LOCK\r\n");
        break;
    default:
        printf("   -> 其他错误, 查 ff.h 里的 FRESULT 枚举\r\n");
        break;
    }
}

/* ---------------- 自检主流程 ---------------- */
static void SDTest_Run(void)
{
    FRESULT fr;
    UINT    bw = 0, br = 0;
    DWORD   fre_clust = 0;
    FATFS  *pfs = NULL;
    DWORD   tot_kb = 0, free_kb = 0;
    char    path[32];
    char    wr[80];
    char    rd[96];
    uint8_t i;

    printf("\r\n===== SD 自检开始 =====\r\n");

    /* --- 第 1 步：先挂载。这一步才会真正跑 HAL_SD_Init ---
     *
     * ★ 顺序不能反：
     *     f_mount -> disk_initialize -> BSP_SD_Init -> HAL_SD_Init
     *   卡的信息（LogBlockNbr / LogBlockSize / CardType）是 HAL_SD_Init
     *   填进 hsd.SdCard 的。原来这里先查 hsd.SdCard.LogBlockNbr 再挂载，
     *   那时它恒为 0（hsd 在 .bss 里，HAL_SD_Init 还没跑过），必然直接
     *   return —— f_mount 一次都没执行，自检形同虚设，却打印"SDIO 没识别到卡"。
     *   2026-11-27 修正。 */
    for (i = 0U; i < SDTEST_RETRY_MAX; i++)
    {
        printf("[0] f_mount 第 %u 次尝试...\r\n", (unsigned)(i + 1U));
        fr = f_mount(&SDFatFS, (TCHAR const *)SDPath, 1);
        if (fr == FR_OK)
        {
            break;
        }
        printf("[!] f_mount 失败(%d), SDIO ErrorCode=0x%08lX\r\n",
               fr, (unsigned long)hsd.ErrorCode);

        /* ★ 每次失败都必须把 SDIO 反初始化，让下一次 HAL_SD_Init
         * 从 HAL_SD_STATE_RESET 重新走一遍 HAL_SD_MspInit。
         *
         * 不这么做的话：第一次失败后 hsd.State 已经不是 RESET，第二次
         * HAL_SD_Init 不会重新配置外设，但 SDIO 里还挂着上一次没清干净的命令
         * 标志，它会死等 CMDREND/CTIMEOUT —— 这段 HAL 里是纯硬件等标志，
         * 没有 tick 超时。
         * 2026-11-27 实测：第 2 次尝试卡了 60 秒以上，串口只剩 ESP 的日志，
         * 看起来像整机卡死，实际只有本任务困在里面（LVGL/ESP 都在正常跑）。 */
        (void)HAL_SD_DeInit(&hsd);

        vTaskDelay(pdMS_TO_TICKS(SDTEST_RETRY_MS));
    }

    if (fr != FR_OK)
    {
        printf("[x] f_mount 最终失败: %d\r\n", fr);
        /* 只有挂载失败时才打底层诊断，用来区分两种失败：
         *   卡压根没被识别(SDIO 层错) vs 卡识别了但文件系统不对(FAT 层错) */
        printf("    SDIO: LogBlockNbr=%lu, LogBlockSize=%lu, ErrorCode=0x%08lX\r\n",
               (unsigned long)hsd.SdCard.LogBlockNbr,
               (unsigned long)hsd.SdCard.LogBlockSize,
               (unsigned long)hsd.ErrorCode);
        printf("    CardState=%d (卡已被识别就查文件系统, 没识别就查接线/供电)\r\n",
               (int)HAL_SD_GetCardState(&hsd));
        SDTest_Hint(fr);
        return;
    }
    printf("[1] f_mount OK, 盘符 = %s\r\n", SDPath);

    /* --- 第 2 步：卡信息（此时 hsd.SdCard 已经被 HAL_SD_Init 填好） --- */
    if ((hsd.SdCard.LogBlockNbr == 0U) || (hsd.SdCard.LogBlockSize == 0U))
    {
        printf("[!] f_mount 成功但卡信息为 0，SDIO 层数据不可信，请核对 HAL 版本\r\n");
    }
    else
    {
        printf("[2] 卡信息: %lu MB (%lu blocks x %lu B), 位宽=%s\r\n",
               (unsigned long)((hsd.SdCard.LogBlockNbr / 2048U) * (hsd.SdCard.LogBlockSize / 512U)),
               (unsigned long)hsd.SdCard.LogBlockNbr,
               (unsigned long)hsd.SdCard.LogBlockSize,
               (hsd.Init.BusWide == SDIO_BUS_WIDE_4B) ? "4bit" : "1bit");
    }

    /* --- 第 3 步：读 FAT 表算容量（算出来说明 FAT 区读对了） --- */
    fr = f_getfree((TCHAR const *)SDPath, &fre_clust, &pfs);
    if (fr != FR_OK || pfs == NULL)
    {
        printf("[x] f_getfree 失败: %d\r\n", fr);
        SDTest_Hint(fr);
        return;
    }
    tot_kb  = (DWORD)(((pfs->n_fatent - 2U) * pfs->csize) / 2U);
    free_kb = (DWORD)((fre_clust * pfs->csize) / 2U);
    printf("[3] 总容量 %lu KB, 剩余 %lu KB, 簇大小 %lu B\r\n",
           (unsigned long)tot_kb, (unsigned long)free_kb,
           (unsigned long)pfs->csize * 512UL);

    /* --- 第 4 步：写文件 --- */
    sprintf(path, "%ssdtest.txt", SDPath);   /* SDPath 是 "0:/" */
    sprintf(wr, "STM32F407 SDIO+FATFS ok, tick=%lu", (unsigned long)xTaskGetTickCount());

    fr = f_open(&SDFile, path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK)
    {
        printf("[x] f_open(写) 失败: %d  path=%s\r\n", fr, path);
        SDTest_Hint(fr);
        return;
    }
    fr = f_write(&SDFile, wr, (UINT)strlen(wr), &bw);

    if ((fr != FR_OK) || (bw != (UINT)strlen(wr)))
    {
        printf("[x] f_write 失败: fr=%d, 写入 %u/%u 字节\r\n",
               fr, (unsigned)bw, (unsigned)strlen(wr));
        SDTest_Hint(fr);
        (void)f_close(&SDFile);
        return;
    }

    /* ★ f_close 才是真正落盘的那一刻。
     *   f_write 只是把数据写进 FatFs 的 512B 窗口缓冲，f_close -> f_sync
     *   才会把数据簇、FAT 表、目录项一起刷进卡。
     *   原来这里写的是 (void)f_close(&SDFile)，把返回值丢了 ——
     *   所以"写入 34 字节"打印成功、数据其实可能根本没落盘，后面读不到。 */
    fr = f_close(&SDFile);
    if (fr != FR_OK)
    {
        printf("[x] f_close(写) 失败: %d —— 数据没落盘\r\n", fr);
        SDTest_Hint(fr);
        return;
    }
    printf("[4] 写入 %u 字节并已落盘: %s\r\n", (unsigned)bw, wr);

    /* --- 第 5 步：读回比对 ---
     * 刚写完立刻读，有些卡内部 programming 还没完全结束，第一次读可能失败。
     * 给一次短延时 + 一次重试，把这种偶发情况挡掉（真坏了第二次照样失败）。 */
    fr = f_open(&SDFile, path, FA_READ);
    if (fr != FR_OK)
    {
        printf("[!] f_open(读) 第 1 次失败: %d, 100ms 后重试\r\n", fr);
        vTaskDelay(pdMS_TO_TICKS(100));
        fr = f_open(&SDFile, path, FA_READ);
    }
    if (fr != FR_OK)
    {
        printf("[x] f_open(读) 失败: %d (SDIO ErrorCode=0x%08lX)\r\n",
               fr, (unsigned long)hsd.ErrorCode);
        SDTest_Hint(fr);
        return;
    }
    fr = f_read(&SDFile, rd, sizeof(rd) - 1U, &br);
    (void)f_close(&SDFile);
    if (fr != FR_OK)
    {
        printf("[x] f_read 失败: %d\r\n", fr);
        return;
    }
    rd[br] = '\0';   /* f_read 不会自动加结束符 */

    if (strcmp(rd, wr) == 0)
    {
        printf("[5] 读回一致 (%u 字节)  ***** SD 全部 PASS *****\r\n", (unsigned)br);
    }
    else
    {
        printf("[x] 读回不一致!\r\n     写: %s\r\n     读: %s\r\n", wr, rd);
    }
}

/* ---------------- 任务体 ---------------- */
static void SDTest_Task(void *pvParameters)
{
    (void)pvParameters;

    /* 等 SDIO 上电稳定 + 其他任务先起来，避免日志打架 */
    vTaskDelay(pdMS_TO_TICKS(1000));

    printf("[SDTest] task start\r\n");
    SDTest_Run();
    printf("[SDTest] task end\r\n");

    vTaskDelete(NULL);   /* 一次性任务，跑完自杀 */
}
