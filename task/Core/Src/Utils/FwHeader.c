#include "Utils/FwHeader.h"     /* 声明与定义同源，编译器会替你对签名 */
#include <string.h>
#include "board_flash_map.h"
#include "Communication/W25Q16.h"

//
// @简介：写头：内部会擦整个元数据扇区，约 45ms
// @param hdr：fw_header_t 指针
// @return HAL_StatusTypeDef
//
HAL_StatusTypeDef FwHeader_Write(const fw_header_t *hdr)
{
    fw_header_t h;
    uint8_t raw[FW_HDR_SIZE];
    HAL_StatusTypeDef st;

    if (hdr == 0)
    {
        return HAL_ERROR;
    }

    h = *hdr;                              /* 值拷贝，绝不动调用方的结构体 */
    memset(h.rsv,  0xFF, sizeof(h.rsv));   /* 保留区由本函数统一管理 */
    memset(h.rsv2, 0xFF, sizeof(h.rsv2));

    memcpy(raw, &h, sizeof(raw));          /* 32 字节无填充，可整块拷 */

    st = W25_SectorErase(W25_META_ADDR);
    if (st != HAL_OK)
    {
        return st;
    }

    return W25_PageWrite(W25_META_ADDR, raw, sizeof(raw));
}

uint8_t FwHeader_Read(fw_header_t *hdr)
{
    uint8_t raw[FW_HDR_SIZE];

    if (hdr == 0)
    {
        return 0;
    }

    if(W25_Read(W25_META_ADDR, raw, sizeof(raw)) != HAL_OK)
    {
        return 0;
    }

    memcpy(hdr, raw, sizeof(raw));

    if (hdr->magic != FW_HDR_MAGIC)         /* ① 是不是固件头 */
    {
        return 0u;
    }
    if (hdr->size == 0u)                    /* ② 空镜像，绝不能放行 */
    {
        return 0u;
    }
    if (hdr->size > W25_OTA_SIZE)           /* ③ 不能读出 W25 暂存区 */
    {
        return 0u;
    }
    if (hdr->size > MCU_APP_SIZE)           /* ④ 不能搬穿 App 分区 */
    {
        return 0u;
    }

    return 1u;
}

//
// @简介：改状态：读 -> 改 -> 擦 -> 写回（整扇区重写，约 45ms）
// @param state：FW_STATE_RECV / PENDING / DONE
// @return HAL_OK 已改；HAL_ERROR 当前没有可信的头，拒绝动手
//
HAL_StatusTypeDef FwHeader_SetState(uint8_t state)
{
    fw_header_t hdr;
    HAL_StatusTypeDef st;

    if (FwHeader_Read(&hdr) == 0u)          /* 头不可信就不许改，否则会把垃圾写成头 */
    {
        return HAL_ERROR;
    }

    if (hdr.state == state)                 /* 已经是这个值：省一次 45ms 擦写，也省寿命 */
    {
        return HAL_OK;
    }

    hdr.state = state;                      /* 其余字段原样带上，Write 会整块重写 */
    st = FwHeader_Write(&hdr);

    return st;
}