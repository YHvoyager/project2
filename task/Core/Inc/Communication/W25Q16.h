#ifndef __W25Q16_H
#define __W25Q16_H

#include "main.h"

#define W25Q16_JEDEC_ID 0xEF4015u             // W25Q16 JEDEC ID
#define W25Q16_PAGE_SIZE 256u                 // W25Q16 页面大小
#define W25Q16_SECTOR_SIZE 4096u              // W25Q16 扇区大小
#define W25Q16_CHIP_SIZE (2u * 1024u * 1024u) // W25Q16 芯片大小

HAL_StatusTypeDef W25_ReadID(uint32_t *id);

HAL_StatusTypeDef W25_Read(uint32_t address,
                           uint8_t *buffer,
                           uint32_t length);

HAL_StatusTypeDef W25_PageWrite(uint32_t address,
                                const uint8_t *buffer,
                                uint32_t length);

HAL_StatusTypeDef W25_SectorErase(uint32_t address);

HAL_StatusTypeDef W25_WaitBusy(uint32_t timeout);

HAL_StatusTypeDef W25_Write(uint32_t address,
                            const uint8_t *buffer,
                            uint32_t length);

#endif