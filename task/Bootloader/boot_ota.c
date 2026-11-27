#include "stm32f4xx.h"
#include "Utils/CRC32.h"        /* 与 App 同一份 CRC32 实现，算法天然一致 */
#include "board_flash_map.h"    /* 分区地址唯一真相源：W25_* / MCU_APP_* */
#include "Boot/fw_header.h"     /* fw_header_t / FW_HDR_MAGIC / FW_STATE_* */
#include "boot_ota.h"           /* 结果码 + 自测开关 */

/* ============================================================
 * OTA：读固件头 → 校验 → 按扇区搬运 → 二次校验 → 清标志
 *
 * 全部地址/格式都来自 board_flash_map.h 与 fw_header.h，
 * 本文件不写死任何 0x08xxxxxx / 0x0xxxxx 数字（那是"分账一变就静默失效"的根源）。
 *
 * 【流程】
 *   1. 读 W25_META_ADDR 的 fw_header_t
 *      magic != 'FWUP' 或 state != PENDING  → 没有待搬镜像，正常启动
 *   2. size 越界                          → 擦元数据、不碰 App 区、正常启动
 *   3. 先算 W25Q16 暂存区里固件的 CRC32   → 不符就擦元数据、不碰 App 区（关键！）
 *   4. 按扇区表逐扇区"擦 → 读 → 写"       → 扇区大小 16K/64K/128K 不统一
 *   5. 搬完再算内部 Flash 的 CRC32        → 不符就停住不跳（保留标志，下次重试）
 *   6. 全通过 → 擦元数据扇区（清标志）    → 正常启动
 * ============================================================ */

volatile uint32_t g_ota_result;  /* 调试看这个就知道走到了哪一步 */
volatile uint32_t g_ota_length;  /* 本次搬运长度 */

/* App 区扇区大小表：sector 1~3 = 16KB，sector 4 = 64KB，sector 5~7 = 128KB
 * ★ 绝不能写死 128KB —— F4 扇区大小不统一，写死就会"搬一半错位" */
static const uint32_t k_sector_size[8] = {
    0u,                                     /* sector 0 = bootloader，不动 */
    0x00004000u, 0x00004000u, 0x00004000u,  /* 1~3  16KB */
    0x00010000u,                            /* 4    64KB */
    0x00020000u, 0x00020000u, 0x00020000u   /* 5~7  128KB */
};

/* 外部依赖（boot_w25q.c / boot_flash.c） */
extern void     w25_read(uint32_t addr, uint8_t *buf, uint16_t len);
extern void     w25_erase_sector(uint32_t addr);
extern void     w25_write(uint32_t addr, const uint8_t *buf, uint32_t len);
extern uint32_t boot_flash_erase_sector(uint32_t sector);
extern uint32_t boot_flash_write_word(uint32_t addr, uint32_t word);

/* W25Q16 里一段数据的 CRC32：分块读（一次 256B），增量喂给 CRC32_Update */
static uint32_t ota_crc_w25(uint32_t addr, uint32_t len)
{
    crc32_ctx_t ctx;
    uint8_t buf[256];
    uint32_t left = len;

    CRC32_Init(&ctx);

    while (left > 0u)
    {
        uint32_t n = (left < sizeof(buf)) ? left : (uint32_t)sizeof(buf);

        w25_read(addr, buf, (uint16_t)n);
        CRC32_Update(&ctx, buf, n);

        addr += n;
        left -= n;
    }

    return CRC32_Final(&ctx);
}

/* 内部 Flash 里的 CRC32：内存映射，直接把地址当数组读，不用拷 */
static uint32_t ota_crc_flash(uint32_t addr, uint32_t len)
{
    crc32_ctx_t ctx;

    CRC32_Init(&ctx);
    CRC32_Update(&ctx, (const void *)addr, len);

    return CRC32_Final(&ctx);
}

/* 搬运：按扇区表"擦一个扇区 → 从 W25Q16 读 → 写进 Flash"，一个扇区一个扇区来 */
static uint32_t ota_copy(uint32_t len)
{
    uint8_t  buf[256];
    uint32_t src  = W25_OTA_ADDR;
    uint32_t dst  = MCU_APP_BASE;
    uint32_t left = len;
    uint32_t sec;

    for (sec = 1u; (sec <= 7u) && (left > 0u); sec++)
    {
        uint32_t room = k_sector_size[sec];

        if (boot_flash_erase_sector(sec) != 0u)
        {
            return 1u;                          /* 擦除失败 */
        }

        while ((room > 0u) && (left > 0u))
        {
            uint32_t n = (left < sizeof(buf)) ? left : (uint32_t)sizeof(buf);
            uint32_t pad;
            uint32_t i;

            if (n > room)
            {
                n = room;
            }

            w25_read(src, buf, (uint16_t)n);

            /* Flash 只能按字写，末尾不足 4 字节补 0xFF（等于不写） */
            pad = (4u - (n & 3u)) & 3u;
            for (i = n; i < (n + pad); i++)
            {
                buf[i] = 0xFFu;
            }

            for (i = 0u; i < (n + pad); i += 4u)
            {
                uint32_t w = ((uint32_t)buf[i + 0u]) |
                             ((uint32_t)buf[i + 1u] << 8) |
                             ((uint32_t)buf[i + 2u] << 16) |
                             ((uint32_t)buf[i + 3u] << 24);

                if (boot_flash_write_word(dst + i, w) != 0u)
                {
                    return 1u;                  /* 写入失败 */
                }
            }

            src  += n;
            dst  += (n + pad);
            left -= n;
            room -= (n + pad);
        }
    }

    return (left == 0u) ? 0u : 1u;
}

/* 入口：返回 OTA_xxx */
uint32_t ota_run(void)
{
    fw_header_t h;
    uint32_t crc_fw;

    w25_read(W25_META_ADDR, (uint8_t *)&h, (uint16_t)sizeof(h));

    /* 只有"魔数对 + 状态是 PENDING"才算待搬运，其余一律当没有升级 */
    if ((h.magic != FW_HDR_MAGIC) || (h.state != (uint8_t)FW_STATE_PENDING))
    {
        return OTA_NONE;
    }

    g_ota_length = h.size;

    /* 长度不合法：清标志，不碰 App 区，正常启动 */
    if ((h.size == 0u) || (h.size > W25_OTA_MAX_FW) || (h.size > MCU_APP_SIZE))
    {
        w25_erase_sector(W25_META_ADDR);
        return OTA_BAD_META;
    }

    /* ★ 先验 W25Q16 里的固件，坏的一个字节都不碰 App 区 */
    crc_fw = ota_crc_w25(W25_OTA_ADDR, h.size);
    if (crc_fw != h.crc32)
    {
        w25_erase_sector(W25_META_ADDR);
        return OTA_BAD_META;
    }

    /* 搬运期间关中断：擦写要好几秒，不希望 SysTick 在中间插进来 */
    __disable_irq();
    {
        if (ota_copy(h.size) != 0u)
        {
            __enable_irq();
            return OTA_COPY_FAIL;               /* 保留标志，下次上电重试 */
        }

        if (ota_crc_flash(MCU_APP_BASE, h.size) != h.crc32)
        {
            __enable_irq();
            return OTA_VERIFY_FAIL;             /* 保留标志，下次上电重试 */
        }
    }
    __enable_irq();

    /* 全部成功：擦元数据扇区（清标志），下次上电就是正常启动 */
    w25_erase_sector(W25_META_ADDR);
    return OTA_DONE;
}

#if BOOT_OTA_SELFCOPY_TEST
/* ============================================================
 * 自搬运自测：不需要 App 配合，验证"抄出去 → 搬回来 → 校验"整条链路
 *
 * 长度取 0x51000（324KB）：App 当前 ROM 是 0x50E7C，向上取整到 4KB。
 * 这个长度跨越 sector1~3(16K) → sector4(64K) → sector5、6(128K)，
 * 正好覆盖"扇区大小不统一"这个坑。
 * ⚠️ App 若长过 0x08055000，要同步改这个长度，否则会擦掉它的尾巴。
 * ============================================================ */
#define SELFCOPY_LEN        0x00051000u
#define SELFCOPY_FLAG_MAGIC 0x54535431u  /* 'TST1'，写在备份区首扇区，只跑一次 */

void ota_selfcopy_once(void)
{
    fw_header_t h;
    uint32_t flag = 0u;
    uint32_t addr;

    w25_read(W25_BACKUP_ADDR, (uint8_t *)&flag, 4u);
    if (flag == SELFCOPY_FLAG_MAGIC)
    {
        return;                          /* 已经做过了 */
    }

    __disable_irq();

    /* 1. 暂存区先擦干净（4KB 一个扇区，逐扇区擦） */
    for (addr = W25_OTA_ADDR; addr < (W25_OTA_ADDR + SELFCOPY_LEN); addr += W25_SECTOR_SIZE)
    {
        w25_erase_sector(addr);
    }

    /* 2. App 区 → W25Q16 暂存区
     *    内部 Flash 是内存映射的，可以把 Flash 地址直接当数据源交给 SPI 发送，
     *    不用先拷到 RAM（省 256 字节栈，也少一次拷贝） */
    for (addr = 0u; addr < SELFCOPY_LEN; addr += W25_PAGE_SIZE)
    {
        w25_write(W25_OTA_ADDR + addr,
                  (const uint8_t *)(MCU_APP_BASE + addr),
                  W25_PAGE_SIZE);
    }

    /* 3. 从 W25Q16 读回来算 CRC —— 验的是"真正写进去的东西" */
    h.magic     = FW_HDR_MAGIC;
    h.version   = 0x00010000u;                        /* v1.0.0，只给人看 */
    h.size      = SELFCOPY_LEN;
    h.crc32     = ota_crc_w25(W25_OTA_ADDR, SELFCOPY_LEN);
    h.state     = (uint8_t)FW_STATE_PENDING;
    h.rsv[0]    = 0u; h.rsv[1] = 0u; h.rsv[2] = 0u;
    h.timestamp = 0u;
    for (addr = 0u; addr < 8u; addr++)
    {
        h.rsv2[addr] = 0u;
    }

    /* 4. 写固件头（先擦扇区：Flash 只能 1→0） */
    w25_erase_sector(W25_META_ADDR);
    w25_write(W25_META_ADDR, (const uint8_t *)&h, (uint32_t)sizeof(h));

    /* 5. 打"已自测"标记，保证只跑一次
     *    宏是常量，不能直接取地址，先落到变量 */
    {
        uint32_t flag_magic = SELFCOPY_FLAG_MAGIC;

        w25_erase_sector(W25_BACKUP_ADDR);
        w25_write(W25_BACKUP_ADDR, (const uint8_t *)&flag_magic, 4u);
    }

    __enable_irq();

    /* 6. 软复位：下一次启动走真正的 OTA 流程 */
    NVIC_SystemReset();
    while (1)
    {
    }
}
#endif /* BOOT_OTA_SELFCOPY_TEST */
