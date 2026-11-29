#include "SD.h"

static FIL file;
static FRESULT fr;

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

HAL_StatusTypeDef SD_Init(void)
{
    FILINFO fno;
    UINT bw;
    const char *hdr = "count,temp_c,humi_rh\r\n";

    fr = f_stat("0:/record.txt", &fno);
    if (fr == FR_OK)
    {
        return HAL_OK; /* 文件已存在，什么都不做 */
    }
    if (fr != FR_NO_FILE)
    {
        return HAL_ERROR;
    }

    fr = f_open(&file, "0:/record.txt", FA_CREATE_NEW | FA_WRITE);
    if (fr != FR_OK)
    {
        return HAL_ERROR;
    }
    fr = f_write(&file, hdr, (UINT)strlen(hdr), &bw);
    if (fr != FR_OK || bw != strlen(hdr))
    {
        (void)f_close(&file);
        return HAL_ERROR;
    }
    return (f_close(&file) == FR_OK) ? HAL_OK : HAL_ERROR;
}

uint8_t SD_Record(uint32_t time, float Temp, float Humi)
{
    UINT bw;
    FRESULT res;
    int n;
    char line[64];

    n = sprintf(line, "%lu,%.1f,%.1f\r\n",
                (unsigned long)time, Temp, Humi);

    /* FA_OPEN_APPEND 内部已定位到末尾，省掉 f_lseek */
    res = f_open(&file, "0:/record.txt", FA_OPEN_APPEND | FA_WRITE | FA_READ);
    if (res != FR_OK) {
        return MSD_ERROR;
    }

    res = f_write(&file, line, (UINT)n, &bw);   /* ← 必须接返回值 */
    if (res != FR_OK || bw != (UINT)n) {        /* 两个都要查 */
        (void)f_close(&file);
        return MSD_ERROR;
    }

    return (f_close(&file) == FR_OK) ? MSD_OK : MSD_ERROR;
}


uint8_t DataRecord(TH_Value_t *value)
{
    return SD_Record(value->count,
                     value->Temp_x10 / 10.0f,
                     value->Humi_x10 / 10.0f);
}
