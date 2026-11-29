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

#endif