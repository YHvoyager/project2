#ifndef __CRC32_H
#define __CRC32_H

#include <stdint.h>

typedef struct
{
    uint32_t crc;      /* 中间值，初值 0xFFFFFFFF，保存的是"未异或"形态 */
    uint32_t total;    /* 累计字节数，用来和 fw_header.size 对账 */
} crc32_ctx_t;

void     CRC32_Init  (crc32_ctx_t *ctx);
void     CRC32_Update(crc32_ctx_t *ctx, const void *data, uint32_t len);
uint32_t CRC32_Final (const crc32_ctx_t *ctx);
uint32_t CRC32_Calc  (const void *data, uint32_t len);

#endif