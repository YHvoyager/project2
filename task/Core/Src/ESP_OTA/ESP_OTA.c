#include "ESP_OTA/ESP_OTA.h"

/* ---- 实现依赖：只在本文件里引 ---- */
#include "Communication/W25Q16.h" /* W25_Read / W25_Write / W25_SectorErase */
#include "Utils/CRC32.h"          /* crc32_ctx_t / CRC32_Init/Update/Final */
#include "Boot/fw_header.h"       /* fw_header_t / FW_HDR_MAGIC / FW_STATE_PENDING */
#include "board_flash_map.h"      /* W25_OTA_ADDR / W25_OTA_SIZE / W25_META_ADDR */
#include "main.h"                 /* HAL_OK */
#include "Communication/ESP12S.h" /* ESP_EnsureCleanForReboot，复位前清模块用 */
#include "FreeRTOS.h"             /* vTaskDelay / pdMS_TO_TICKS */
#include "task.h"
#include <string.h> /* memset */

/* ===================== 模块状态 ===================== */

typedef enum
{
    P_SYNC1 = 0,
    P_SYNC2,
    P_CMD,     // 等待命令字
    P_SEQ,     // 等待块号
    P_LEN,     // 等待 payload 长度
    P_PAYLOAD, // 等待 payload
    P_CRC      // 等待 crc16
} parse_st_t;

/* ---- 帧解析状态 ---- */
static parse_st_t s_ps;       /* 当前解析到哪一步 */
static uint8_t s_cmd;         /* 命令字 */
static uint16_t s_seq, s_len; /* 块号、payload 长度 */
static uint16_t s_crc_rx;     /* 收到的 crc16 */
static uint16_t s_idx;        /* 多字节字段的字节计数 */

/* ★ 必须 static：1KB 放栈上会溢出（ESP 任务栈只有 4KB） */
static uint8_t s_payload[OTA_BLOCK_MAX];

/* ---- 固件升级会话状态（START 建立 / END 收尾） ---- */
static uint8_t s_recving;            /* 1 = 已收到 START，正在收固件 */
static uint32_t s_fw_size, s_fw_crc; /* START 给的：总长度、整包 CRC32 */
static uint32_t s_fw_ver, s_fw_ts;   /* 版本号、时间戳，只写进固件头 */
static uint8_t s_chk[256];           /* END 读回校验用的缓冲区 */
static uint32_t s_last_heartbeat;    /* 最近一次收到上位机心跳的 tick */

/* ===================== 内部工具 ===================== */

//
// @brief CRC-16/CCITT-FALSE，增量计算
// @param crc 上一段的结果，首次调用传 0xFFFF
// @param d   数据指针
// @param n   字节数
// @return 新的 crc
//
static uint16_t crc16_upd(uint16_t crc, const uint8_t *d, uint16_t n)
{
    uint16_t i;                   /* 外层循环变量：遍历 n 个字节 */
    uint8_t j;                    /* ★ 内层用 j，不能复用 i */
    uint8_t b;                    /* 当前待处理的字节 */
    const uint16_t poly = 0x1021; /* CRC-16/CCITT 多项式 (x^16 + x^12 + x^5 + 1) */

    /* 逐字节刷新 CRC：每个字节都参与一轮 8 位的"模2除法" */
    for (i = 0; i < n; i++)
    {
        b = d[i];                /* 取出当前字节 */
        crc ^= (uint16_t)b << 8; /* 把该字节异或进 CRC 高 8 位 */

        /* 对刚喂入的 8 位逐位做除法：左移一位，最高位溢出为 1 时异或多项式 */
        for (j = 0; j < 8u; j++)
        {
            if (crc & 0x8000u)                       /* 左移前最高位(bit15)为 1 */
                crc = (uint16_t)((crc << 1) ^ poly); /* 先移位再异或 */
            else
                crc = (uint16_t)(crc << 1); /* 最高位为 0：只左移 */
        }
    }
    return crc; /* 返回除法余数，即 CRC 值 */
}

// 从字节流中按小端序读取一个 32 位无符号整数（低字节在前）
// @param p 指向 4 字节数据缓冲的指针
// @return 拼装好的 uint32 值
static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)             /* byte0 是低 8 位 */
           | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); /* byte3 是高 8 位 */
}

/* ===================== 应答帧发送 ===================== */

// 发送 ACK 确认帧，帧格式： ACK SEQ(2)（小端序）
static void ota_send_ack(uint16_t seq)
{
    uint8_t b[3];
    b[0] = OTA_ACK;                /* 命令字：确认 */
    b[1] = (uint8_t)(seq & 0xFFu); /* 块号低字节 */
    b[2] = (uint8_t)(seq >> 8);    /* 块号高字节 */
    ESP_SendData(b, 3u);           /* 发送 3 字节回应帧 */
}

// 发送 NAK 否认帧，帧格式： NAK SEQ(2) ERR，用于回执错误原因
static void ota_send_nak(uint16_t seq, uint8_t err)
{
    uint8_t b[4];
    b[0] = OTA_NAK;                /* 命令字：否认 */
    b[1] = (uint8_t)(seq & 0xFFu); /* 块号低字节 */
    b[2] = (uint8_t)(seq >> 8);    /* 块号高字节 */
    b[3] = err;                    /* 错误码（CRC/长度/Flash 等） */
    ESP_SendData(b, 4u);           /* 发送 4 字节回应帧 */
}

static void ota_send_heartbeat_ack(void)
{
    uint8_t b[9];
    uint16_t crc = 0xFFFFu;

    b[0] = OTA_SYNC1;
    b[1] = OTA_SYNC2;
    b[2] = OTA_HEARTBEAT_ACK;
    b[3] = (uint8_t)(OTA_SEQ_CTRL & 0xFFu);
    b[4] = (uint8_t)(OTA_SEQ_CTRL >> 8);
    b[5] = 0u;
    b[6] = 0u;
    crc = crc16_upd(crc, &b[2], 5u);
    b[7] = (uint8_t)(crc & 0xFFu);
    b[8] = (uint8_t)(crc >> 8);
    ESP_SendData(b, sizeof(b));
}

/* ===================== 命令处理：START / DATA / END ===================== */

//
// @brief 处理收到的 OTA START 帧：解析固件元信息、校验长度、
//        擦除固件区与元数据扇区，然后进入"正在接收 DATA"状态
// @param p 数据指针
// @param n 数据长度（START 帧固定应为 16 字节）
// @note  顺序：长度校验 → 解析元信息 → 范围校验 → 擦 Flash → 置接收标志
//
static void ota_on_start(const uint8_t *p, uint16_t n)
{
    uint32_t need, i; // 需要的块数、当前块号
    fw_header_t h;    // 固件头结构体
    s_recving = 0u;   // 重置接收标志

    if (n != 16u)
    {
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_LEN);
        return;
    } // 长度错误
    /* START 帧 payload 固定 4 个 uint32_t = 16 字节，少或多都不能解析 */

    s_fw_size = get_u32(p); /* payload: size crc32 ver ts */
    s_fw_crc = get_u32(p + 4);
    s_fw_ver = get_u32(p + 8);
    s_fw_ts = get_u32(p + 12);
    /* 按小端序从 payload 依次取出：总长度 / 整包 CRC32 / 版本号 / 时间戳 */
    /* 这四项全部来自对端（不可信），后面每一处使用都要带边界防御 */

    if (s_fw_size == 0u || s_fw_size > W25_OTA_SIZE) // 长度错误
    {
        printf("[OTA] bad size %lu\r\n", (unsigned long)s_fw_size);
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_LEN);
        return;
    }
    /* 固件总长必须在 1 ~ 固件区容量之间；0 代表没内容，超限说明协议不对，
     * 此时不得阻塞等待后续擦除/接收，直接 NAK 拒绝 */

    if (W25_SectorErase(W25_META_ADDR) != HAL_OK)
    {
        printf("[OTA] metadata erase fail\r\n");
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_FLASH);
        return;
    }
    /* 先把存固件头的元数据扇区擦成全 1，为 END 阶段"写新头"提前腾干净地方；
     * 同时也把 Flash 操作失败尽早暴露出来——擦除都失败就别空等收数据了 */

    need = (s_fw_size + W25_SECTOR_SIZE - 1u) / W25_SECTOR_SIZE;
    /* 由总字节数向上取整到整数个扇区：(a + SIZE - 1) / SIZE 即 ceil 除法 */
    printf("[OTA] start %lu B  crc=%08lX  erase %lu sect\r\n",
           (unsigned long)s_fw_size, (unsigned long)s_fw_crc, (unsigned long)need);

    for (i = 0; i < need; i++)
    {
        if (W25_SectorErase(W25_OTA_ADDR + i * W25_SECTOR_SIZE) != HAL_OK)
        {
            printf("[OTA] erase fail @sector %lu\r\n", (unsigned long)i);
            ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_FLASH);
            return;
        }
        /* 逐扇区擦除固件区（地址 = 起始地址 + 扇区号 × 扇区大小）；
         * Flash 只能 1→0，必须整片擦干净，后续 W25_Write 才有正确写入的底板 */
        if ((i & 3u) == 3u)
            vTaskDelay(1); /* 每 4 个扇区让出一次 CPU，别饿死 LVGL */
    }

    memset(&h, 0, sizeof(h));
    h.magic = FW_HDR_MAGIC;
    h.version = s_fw_ver;
    h.size = s_fw_size;
    h.crc32 = s_fw_crc;
    h.state = (uint8_t)FW_STATE_RECV;
    h.timestamp = s_fw_ts;

    if (W25_Write(W25_META_ADDR,
                  (const uint8_t *)&h,
                  (uint32_t)sizeof(h)) != HAL_OK)
    {
        printf("[OTA] metadata write fail\r\n");
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_FLASH);
        return;
    }

    s_recving = 1u;
    printf("[OTA] ready, receiving...\r\n");
    ota_send_ack(OTA_SEQ_CTRL);
}

//
// @brief 处理收到的 OTA 数据帧
// @param p 数据指针
// @param n 数据长度
static void ota_on_data(const uint8_t *p, uint16_t n)
{
    uint32_t addr;   // 当前写入地址
    uint32_t offset; // 当前写入偏移量

    if (!s_recving) // 没收到 START 就发 DATA，说明协议用错了
    {
        ota_send_nak(s_seq, OTA_ERR_STATE);
        return;
    }

    if (n == 0u || n > OTA_BLOCK_MAX)
    {
        ota_send_nak(s_seq, OTA_ERR_LEN);
        return;
    }

    offset = (uint32_t)s_seq * OTA_BLOCK_MAX; // 当前写入偏移量

    /* 这一块必须落在 START 声明的固件范围内 */
    if (offset >= s_fw_size || n > (s_fw_size - offset))
    {
        ota_send_nak(s_seq, OTA_ERR_LEN);
        return;
    }

    addr = W25_OTA_ADDR + offset;

    /* 同时确保物理写入范围不超过 W25 OTA 分区 */
    if ((addr + n) > (W25_OTA_ADDR + W25_OTA_SIZE))
    {
        ota_send_nak(s_seq, OTA_ERR_LEN);
        return;
    }

    if (W25_Write(addr, p, n) != HAL_OK)
    {
        ota_send_nak(s_seq, OTA_ERR_FLASH);
        return;
    }

    /* 进度打印：每 32 块一行（约每 1/10 一次）。
     * 为什么不再逐块打：460800 波特率下一行 printf 要阻塞约 3ms，
     * 324 块就白扔 1 秒多；而且会把 W5500 的日志环冲灌爆，
     * 上位机会收到大段"从头再来一遍"的假重启日志。 */
    if ((s_seq % 32u) == 0u)
    {
        uint32_t total_blk = (s_fw_size + OTA_BLOCK_MAX - 1u) / OTA_BLOCK_MAX;

        printf("[OTA] %lu/%lu blk  @0x%06lX\r\n",
               (unsigned long)s_seq,
               (unsigned long)total_blk,
               (unsigned long)addr);
    }

    ota_send_ack(s_seq); /* 回应 ACK，第 5 步实现 */
}

//
// @brief 收尾：从 W25 读回全部数据重算 CRC32，通过后写固件头
// @note  ★ 必须读回重算，不能边收边累加 ——
//        累加只证明"收到的对"，读回才证明"写进去的对"。
//        写地址算错、扇区擦除失败、位翻转，只有读回能发现。
//
static void ota_on_end(void)
{
    crc32_ctx_t ctx; /* 增量 CRC32 上下文，跨多次 Update 保存中间状态 */
    fw_header_t h;   /* 待写入元数据区的固件头 */
    uint32_t left;   /* 剩余待读回的字节数 */
    uint32_t addr;   /* 当前读回地址（从固件区起始推进） */
    uint32_t calc;   /* 读回重算出的整包 CRC32 */
    uint32_t k;      /* 本次循环读回的字节数（<= sizeof(s_chk)） */

    if (!s_recving)
    {
        /* 没收到 START 就发 END，说明协议用错了 */
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_STATE);
        return;
    }

    printf("[OTA] verify %lu B ...\r\n", (unsigned long)s_fw_size);

    /* --- 把已经写进 Flash 的固件整片读回，重新算一遍 CRC32 --- */
    CRC32_Init(&ctx);    /* 1. 复位 CRC 引擎 */
    left = s_fw_size;    /* 2. 待读回字节数 = START 帧声明的总长度 */
    addr = W25_OTA_ADDR; /* 3. 从固件区起始地址开始读 */

    while (left > 0u) /* 一直读到左块长度耗完 */
    {
        k = (left < (uint32_t)sizeof(s_chk)) ? left : (uint32_t)sizeof(s_chk); /* 取 256B 与剩余长度的小者 */

        if (W25_Read(addr, s_chk, k) != HAL_OK) /* 读 Flash 出错：无法校验，回 NAK */
        {
            printf("[OTA] readback fail @offset %lu\r\n",
                   (unsigned long)(addr - W25_OTA_ADDR));
            ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_FLASH);
            s_recving = 0;
            return;
        }

        CRC32_Update(&ctx, s_chk, k); /* 把刚读回的 256B 折进 CRC 累加 */
        addr += k;                    /* 推进读地址 */
        left -= k;                    /* 剩余量减少 */
        vTaskDelay(1);                /* 读 300 多 KB，让出 CPU */
    }
    calc = CRC32_Final(&ctx); /* 全部读完后取出最终 CRC32 */

    if (calc != s_fw_crc) /* 读回重算值 ≠ START 帧声明的期望值 */
    {
        printf("[OTA] crc32 mismatch  calc=%08lX  want=%08lX\r\n",
               (unsigned long)calc, (unsigned long)s_fw_crc);
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_CRC32);
        s_recving = 0;
        return;
    }

    /* --- 校验通过：擦除并写入固件头 --- */
    /* 写固件头。先擦元数据扇区 —— Flash 只能 1→0，
     * 不擦直接写，旧头的 0 位会把新头改坏（现象：magic 对但 size 是乱值）。 */
    memset(&h, 0, sizeof(h));            /* 先清零，避免未初始化的填充字节带脏数据 */
    h.magic = FW_HDR_MAGIC;              /* 魔数，boot 靠它确认"这是有效固件头" */
    h.version = s_fw_ver;                /* 固件版本号（来自 START 帧） */
    h.size = s_fw_size;                  /* 固件总长度 */
    h.crc32 = s_fw_crc;                  /* 整包 CRC32 */
    h.state = (uint8_t)FW_STATE_PENDING; /* 标记"待确认"，防止未校验的固件被直接引导 */
    h.timestamp = s_fw_ts;               /* 时间戳 */

    if (W25_SectorErase(W25_META_ADDR) != HAL_OK ||                                  /* 先擦元数据扇区 */
        W25_Write(W25_META_ADDR, (const uint8_t *)&h, (uint32_t)sizeof(h)) != HAL_OK /* 再写头 */
    )
    {
        printf("[OTA] header write fail\r\n");
        ota_send_nak(OTA_SEQ_CTRL, OTA_ERR_FLASH);
        s_recving = 0;
        return;
    }

    printf("[OTA] OK  %lu B  crc=%08lX  state=PENDING\r\n",
           (unsigned long)s_fw_size, (unsigned long)s_fw_crc);

    ota_send_ack(OTA_SEQ_CTRL); /* 回 ACK，通报整个升级流程成功 */
    s_recving = 0;              /* 清接收标志，准备接收下一轮升级 */

    /* --- 升级完成，软复位，让 bootloader 接手搬运 ---
     * 为什么要等 200ms 再复位：
     *   ① ACK 是这一帧的唯一答复，发太早复位，ESP/上位机会以为失败并重传；
     *   ② W25Q16 最后一次写完之后，芯片内部可能还在忙（W25_Write 已等忙，但留余量）；
     *   ③ 复位后 CDC/USART 需要一点时间收尾。
     * NVIC_SystemReset() 是内核级软复位，等价于按复位键，不需要任何外部引脚。 */
    vTaskDelay(pdMS_TO_TICKS(200));

    /* ★ 复位 MCU 之前，先把 ESP 拉回干净状态（115200 + 命令模式）。
     *
     * 不做这一步会发生什么（实测踩过）：MCU 走 NVIC_SystemReset() 软复位，
     * 但 ESP 并不断电 —— 它还停在 OTA 时的 460800 波特率 + 透传态。
     * MCU 重启后 usart.c 重新按 115200 初始化，两边错位：
     *   AT / +++ / AT+RST 全部超时，一个字都收不到，
     *   屏幕一直显示 WiFi 没连上，**必须关一次电源**才恢复。
     *
     * 这里在 MCU 还活着、还能跟 ESP 说话的时候，先退透传再 AT+RST，
     * 让它自己重启回 115200。MCU 重启那几秒正好也是 ESP 启动的时间。 */
    ESP_EnsureCleanForReboot();

    printf("[OTA] reboot to bootloader ...\r\n");
    vTaskDelay(pdMS_TO_TICKS(50));
    NVIC_SystemReset();
}

/* ===================== 帧校验与分发 ===================== */

//
// @brief 整帧接收完成后调用：先重算 CRC16 校验帧内容，再按命令字分发处理
//
// 帧内 CRC16 只覆盖 CMD + SEQ(2) + LEN(2) + PAYLOAD 这几段（不含同步头）,
// 因此这里把这些字段重新拼起来、与收到的 s_crc_rx 比对，一致才信任并分发。
//
static void ota_frame_done(void)
{
    uint16_t crc = 0xFFFFu; /* CRC16/CCITT-FALSE 初值（增量计算要求） */
    uint8_t tmp[2];         /* 临时缓冲区，用于把 16 位字段按小端拼成 2 字节 */

    /* ---- 第一段：重算 CRC16 ---- */
    crc = crc16_upd(crc, &s_cmd, 1u); /* 把命令字折进 CRC */

    tmp[0] = (uint8_t)(s_seq & 0xFFu); /* 块号低字节 */
    tmp[1] = (uint8_t)(s_seq >> 8);    /* 块号高字节 */
    crc = crc16_upd(crc, tmp, 2u);     /* 把块号折进 CRC */

    tmp[0] = (uint8_t)(s_len & 0xFFu); /* 长度低字节 */
    tmp[1] = (uint8_t)(s_len >> 8);    /* 长度高字节 */
    crc = crc16_upd(crc, tmp, 2u);     /* 把长度折进 CRC */

    crc = crc16_upd(crc, s_payload, s_len); /* 最后把 payload 全部折进 CRC */

    /* ---- 第二段：校验不过就丢帧 ---- */
    if (crc != s_crc_rx) /* 重算结果与帧尾携带的 CRC 不一致 => 数据坏掉 */
    {
        printf("[OTA] crc16 bad seq=%u\r\n", s_seq);
        ota_send_nak(s_seq, OTA_ERR_CRC16); /* 回 NAK 通知发送端重发 */
        return;                             /* ← 必须 return，不能往下走 */
    }

    /* ---- 第三段：校验通过，分发 ★ 加在这里 ---- */
    switch (s_cmd) /* CRC 无误才允许命令被真正常执行 */
    {
    case OTA_CMD_HEARTBEAT:
        if (s_seq != OTA_SEQ_CTRL || s_len != 0u)
        {
            ota_send_nak(s_seq, OTA_ERR_STATE);
            break;
        }
        s_last_heartbeat = HAL_GetTick();
        ota_send_heartbeat_ack();
        break;
    case OTA_CMD_START:
        if (s_seq != OTA_SEQ_CTRL) // 非第一个 START 帧，说明协议用错了
        {
            ota_send_nak(s_seq, OTA_ERR_STATE);
            break;
        }
        ota_on_start(s_payload, s_len); // 开始升级：读元信息
        break;
    case OTA_CMD_DATA:
        ota_on_data(s_payload, s_len);
        break; /* 数据块：写 Flash */
    case OTA_CMD_END:
        if (s_seq != OTA_SEQ_CTRL) // 非最后一个 END 帧，说明协议用错了
        {
            ota_send_nak(s_seq, OTA_ERR_STATE);
            break;
        }
        ota_on_end(); // 结束：读回校验/签名
        break;
    default:
        ota_send_nak(s_seq, OTA_ERR_STATE);
        break; /* 未知命令：拒绝 */
    }
}

/* ===================== 对外接口 ===================== */

//
// @brief 初始化模块，复位解析状态与会话状态
//
void ESP_OTA_Init(void)
{
    s_ps = P_SYNC1;
    s_idx = 0u;
    s_cmd = 0u;
    s_seq = 0u;
    s_len = 0u;
    s_crc_rx = 0u;

    s_recving = 0u;
    s_fw_size = 0u;
    s_fw_crc = 0u;
    s_fw_ver = 0u;
    s_fw_ts = 0u;
    s_last_heartbeat = HAL_GetTick();
}

uint8_t ESP_OTA_HeartbeatExpired(uint32_t now, uint32_t timeout_ms)
{
    return ((uint32_t)(now - s_last_heartbeat) >= timeout_ms) ? 1u : 0u;
}

//
// @brief 喂入 ESP 串口收到的原始字节流，按状态机逐字节解析 OTA 帧
// @param data 收到的数据缓冲
// @param len  数据长度
//
// 帧格式： AA 55 CMD SEQ(2) LEN(2) [PAYLOAD(LEN)] CRC16(2)
// 该函数可被多次调用，内部通过静态状态 s_ps 记忆"上次解析到哪"
//
void ESP_OTA_Feed(const uint8_t *data, uint16_t len)
{
    uint16_t i; /* 遍历本次收到的每个字节 */
    uint8_t b;  /* 当前字节 */

    if (data == NULL) /* 空指针直接返回，防止解引用崩溃 */
        return;

    /* 逐字节驱动状态机：任何长度/边界情况都在 switch 里处理 */
    for (i = 0; i < len; i++)
    {
        b = data[i];

        switch (s_ps) /* 依据当前解析进度处理这一字节 */
        {
        case P_SYNC1: /* 等待同步字节 1 (0xAA) */
            if (b == OTA_SYNC1)
                s_ps = P_SYNC2; /* 命中则进入第二同步字节 */
            break;

        case P_SYNC2:
            /* 不是 0x55 就重新找帧头 —— 别忘了这一条，否则一个假帧头会带偏整条流 */
            s_ps = (b == OTA_SYNC2) ? P_CMD : P_SYNC1;
            break;

        case P_CMD: /* 等待命令字，收到后复位多字节计数器并进入块号 */
            s_cmd = b;
            s_idx = 0;
            s_ps = P_SEQ;
            break;

        case P_SEQ:         /* 等待块号（2 字节小端） */
            if (s_idx == 0) /* 第一字节：低字节 */
            {
                s_seq = b;
                s_idx = 1;
            }
            else /* 第二字节：作为高字节拼上，拼完进入长度段 */
            {
                s_seq |= (uint16_t)b << 8;
                s_idx = 0;
                s_ps = P_LEN;
            }
            break;

        case P_LEN:         /* 等待 payload 长度（2 字节小端） */
            if (s_idx == 0) /* 第一字节：低字节 */
            {
                s_len = b;
                s_idx = 1;
            }
            else /* 第二字节：拼高字节后对长度做合法性检查 */
            {
                s_len |= (uint16_t)b << 8;
                s_idx = 0;

                if (s_len > OTA_BLOCK_MAX)
                    s_ps = P_SYNC1; /* 长度非法，丢帧重找，别写爆 s_payload */
                else if (s_len == 0)
                    s_ps = P_CRC; /* END 帧没有 payload，直接去校验 */
                else
                    s_ps = P_PAYLOAD;
            }
            break;

        case P_PAYLOAD: /* 逐个字节收 payload，凑满 s_len 个后进入 CRC 段 */
            s_payload[s_idx++] = b;
            if (s_idx >= s_len) /* payload 收满，复位计数进入 CRC */
            {
                s_idx = 0;
                s_ps = P_CRC;
            }
            break;

        case P_CRC:         /* 等待 2 字节 CRC16（小端） */
            if (s_idx == 0) /* 第一字节：低字节 */
            {
                s_crc_rx = b;
                s_idx = 1;
            }
            else /* 第二字节：拼完即为一整帧，回 SYNC1 并触发帧完成处理 */
            {
                s_crc_rx |= (uint16_t)b << 8;
                s_idx = 0;
                s_ps = P_SYNC1;   /* 先回 SYNC1，再处理 */
                ota_frame_done(); /* 校验 + 分发，第 4 步实现 */
            }
            break;

        default: /* 状态未知时回到同步态，保证状态机可自恢复 */
            s_ps = P_SYNC1;
            break;
        }
    }
}

uint8_t ESP_OTA_Active(void)
{
    return s_recving;
}

void ESP_OTA_Abort(void)
{
    ESP_OTA_Init();
}