#ifndef __W25Q16_H
#define __W25Q16_H

#include "main.h"

/* ------------------------------------------------------------------
 * W25Q16 的 MISO 脚（PB4 / SPI1_MISO 的第二组复用脚）
 *
 * 为什么自己定义而不是用 CubeMX 的宏：
 *   SPI1_MISO 在 F407 上可以走 PA6 或 PB4 两个脚。
 *   CubeMX 一个信号只能分配给一个脚，PA6 已经被 TFT 占用（TFT_MISO），
 *   所以 PB4 无法在 CubeMX 里再选成 SPI1_MISO，只能当普通输入脚配，
 *   驱动在 W25_SPI_Select / Deselect 里手动在 AF5(SPI1) 与 GPIO 输入之间切换。
 *
 * 如果你以后在 CubeMX 里给 PB4 加了 User Label = W25_MISO
 * （Mode 选 GPIO_Input），把下面两行删掉即可，宏值完全相同。
 * ------------------------------------------------------------------ */
#ifndef W25_MISO_Pin
#define W25_MISO_Pin       GPIO_PIN_4
#define W25_MISO_GPIO_Port GPIOB
#endif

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