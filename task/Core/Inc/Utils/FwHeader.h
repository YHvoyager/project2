#ifndef __FWHEADER_H
#define __FWHEADER_H

#include "main.h"
#include "Boot/fw_header.h"

/* 写头：内部会擦整个元数据扇区，约 45ms */
HAL_StatusTypeDef FwHeader_Write(const fw_header_t *hdr);

/* 读头 + 四道范围检查，返回 1 = 有效 */
uint8_t FwHeader_Read(fw_header_t *hdr);

/* 改状态：读 -> 改 -> 擦 -> 写回 */
HAL_StatusTypeDef FwHeader_SetState(uint8_t state);

#endif