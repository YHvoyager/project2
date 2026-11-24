#ifndef __FW_HEADER_H
#define __FW_HEADER_H

#include <stdint.h>
#include <stddef.h>

#define FW_HDR_MAGIC   0x50555746u      /* "FWUP"；uint32 小端存储 → Flash 里是 46 57 55 50（正读即 FWUP） */
#define FW_HDR_SIZE    32u

typedef enum
{
    FW_STATE_EMPTY   = 0xFFu,   /* 擦除态 / 无效 */
    FW_STATE_RECV    = 0x00u,   /* 接收中，镜像不完整 */
    FW_STATE_PENDING = 0x01u,   /* 完整 + 校验通过，等搬 */
    FW_STATE_DONE    = 0x02u    /* 已搬完 + 二次校验通过 */
} fw_state_t;

typedef struct
{
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t crc32;
    uint8_t  state;
    uint8_t  rsv[3];
    uint32_t timestamp;
    uint8_t  rsv2[8];
} fw_header_t;

typedef char fw_header_size_must_be_32[(sizeof(fw_header_t) == FW_HDR_SIZE) ? 1 : -1];
typedef char fw_header_timestamp_at_20[(offsetof(fw_header_t, timestamp) == 20u) ? 1 : -1];

#endif