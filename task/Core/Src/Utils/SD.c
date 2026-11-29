#include "SD.h"
#include "rtc.h"
#include <stdio.h>
#include <string.h> /* memcmp / strlen：之前缺这两个头，靠隐式声明过的 */

#define SD_FILE     "0:/record.txt"
#define SD_FILE_OLD "0:/record_old.txt"

/* 表头结尾必须带 CRLF，比对时是逐字节比 —— 少一个 \r 就算格式不符。
 * 表头 = 格式版本：改列名或列顺序，这里跟着改，旧文件会被自动归档。 */
static const char k_sd_header[] = SD_RECORD_COLS "\r\n";
#define SD_HEADER_LEN ((UINT)(sizeof(k_sd_header) - 1u))

static FIL file;

uint8_t BSP_SD_ReadBlocks(uint32_t *pData, uint32_t ReadAddr,
                          uint32_t NumOfBlocks, uint32_t Timeout)
{
    uint32_t tickstart = HAL_GetTick();

    if (HAL_SD_ReadBlocks_DMA(&hsd, (uint8_t *)pData, ReadAddr, NumOfBlocks) != HAL_OK)
    {
        return MSD_ERROR;
    }
    while (HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY)
    {
        if (HAL_GetTick() - tickstart > Timeout)
        {
            (void)HAL_SD_Abort(&hsd); // 超时，取消读取
            return MSD_ERROR;
        }
    }
    if ((HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY) ||
        (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE))
    {
        return MSD_ERROR;
    }
    return MSD_OK;
}

uint8_t BSP_SD_WriteBlocks(uint32_t *pData, uint32_t WriteAddr,
                           uint32_t NumOfBlocks, uint32_t Timeout)
{
    uint32_t tickstart = HAL_GetTick();

    if (HAL_SD_WriteBlocks_DMA(&hsd, (uint8_t *)pData, WriteAddr, NumOfBlocks) != HAL_OK)
    {
        return MSD_ERROR;
    }

    while (HAL_SD_GetState(&hsd) == HAL_SD_STATE_BUSY)
    {
        if ((HAL_GetTick() - tickstart) > Timeout)
        {
            (void)HAL_SD_Abort(&hsd);
            return MSD_ERROR;
        }
    }

    if ((HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY) ||
        (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE))
    {
        return MSD_ERROR;
    }

    return MSD_OK;
}

/**
  * @brief  检查 record.txt 的表头，必要时归档旧文件并重建
  * @retval HAL_OK / HAL_ERROR
  * @note   ★ 必须在 f_mount 成功之后调用。之前放在 TH 任务开头（t=0），
  *         那时卡还没挂载，f_stat 返回 FR_NOT_READY，表头一次都没写成过 ——
  *         这正是"文件里第一行是旧格式数据、没有列名"的原因。
  */
HAL_StatusTypeDef SD_Init(void)
{
    FILINFO fno;
    UINT    br = 0, bw = 0;
    char    line[SD_HEADER_LEN + 4u];
    FRESULT r;

    r = f_stat(SD_FILE, &fno);
    if (r == FR_OK)
    {
        /* 文件已存在：只读开头那几个字节，和当前表头比 */
        if (f_open(&file, SD_FILE, FA_READ) != FR_OK)
        {
            return HAL_ERROR;
        }
        r = f_read(&file, line, SD_HEADER_LEN, &br);
        (void)f_close(&file);

        if ((r == FR_OK) && (br == SD_HEADER_LEN) &&
            (memcmp(line, k_sd_header, SD_HEADER_LEN) == 0))
        {
            return HAL_OK; /* 格式一致，继续往里追加 */
        }

        /* 格式不一致（旧版 CSV / 空文件 / 被别的工具改过）：
         * 不删数据，改名归档。只保留上一代，免得把卡塞满。 */
        (void)f_unlink(SD_FILE_OLD);
        if (f_rename(SD_FILE, SD_FILE_OLD) != FR_OK)
        {
            return HAL_ERROR;
        }
    }
    else if (r != FR_NO_FILE)
    {
        return HAL_ERROR; /* 没挂载 / 文件系统异常，别在这儿瞎建文件 */
    }

    /* 走到这里：要么本来没文件，要么旧文件已归档 → 新建 + 写表头 */
    if (f_open(&file, SD_FILE, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
    {
        return HAL_ERROR;
    }
    if ((f_write(&file, k_sd_header, SD_HEADER_LEN, &bw) != FR_OK) ||
        (bw != SD_HEADER_LEN))
    {
        (void)f_close(&file);
        return HAL_ERROR;
    }

    return (f_close(&file) == FR_OK) ? HAL_OK : HAL_ERROR;
}

/**
  * @brief  往 record.txt 追加一条：date,time,temp,humi
  * @note   每次 open→write→close：close 会顺手把 FAT 表和目录项刷盘，
  *         掉电最多丢当前这一条，不会把文件系统搞坏。
  *         一分钟一条，这个开销可以接受。
  */
uint8_t SD_Record(const char *date_str, const char *time_str,
                  float Temp, float Humi)
{
    UINT bw;
    FRESULT res;
    int n;
    char line[48];

    if (date_str == NULL)
    {
        date_str = "--";
    }
    if (time_str == NULL)
    {
        time_str = "--";
    }

    /* 用 snprintf 而不是 sprintf：格式改长（比如以后加一列）也不会越界 */
    n = snprintf(line, sizeof(line), "%s,%s,%.1f,%.1f\r\n",
                 date_str, time_str, Temp, Humi);
    if ((n <= 0) || (n >= (int)sizeof(line)))
    {
        return MSD_ERROR;
    }

    /* FA_OPEN_APPEND 内部已定位到末尾，省掉 f_lseek */
    res = f_open(&file, SD_FILE, FA_OPEN_APPEND | FA_WRITE | FA_READ);
    if (res != FR_OK)
    {
        return MSD_ERROR;
    }

    res = f_write(&file, line, (UINT)n, &bw); /* ← 必须接返回值 */
    if (res != FR_OK || bw != (UINT)n)        /* 两个都要查 */
    {
        (void)f_close(&file);
        return MSD_ERROR;
    }

    return (f_close(&file) == FR_OK) ? MSD_OK : MSD_ERROR;
}


uint8_t DataRecord(TH_Value_t *value)
{
    uint16_t year = 0;
    uint8_t  mon = 0, day = 0, hh = 0, mi = 0, ss = 0;
    char     dstr[12]; /* "2026-11-29" + NUL */
    char     tstr[10]; /* "15:31:07"  + NUL */

    if (value == NULL)
    {
        return MSD_ERROR;
    }

    /* 时间取 RTC，日期/时间分两列。读不到就两列都写 "--"。 */
    if (RTC_GetDateTime(&year, &mon, &day, &hh, &mi, &ss, NULL) == HAL_OK)
    {
        (void)snprintf(dstr, sizeof(dstr), "%04u-%02u-%02u",
                       (unsigned)year, (unsigned)mon, (unsigned)day);
        (void)snprintf(tstr, sizeof(tstr), "%02u:%02u:%02u",
                       (unsigned)hh, (unsigned)mi, (unsigned)ss);
    }
    else
    {
        (void)snprintf(dstr, sizeof(dstr), "--");
        (void)snprintf(tstr, sizeof(tstr), "--");
    }

    return SD_Record(dstr, tstr,
                     value->Temp_x10 / 10.0f,
                     value->Humi_x10 / 10.0f);
}
