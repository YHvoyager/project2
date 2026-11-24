/**
  ******************************************************************************
  * @file    board_flash_map.h
  * @brief   板级存储分区唯一真相源（Single Source of Truth）
  *
  *          任何人要读写 Flash，必须从这里取地址，不许在 .c 里写死 0x08xxxxxx。
  *          分账一变，全工程跟着变；写死的地方会静默失效，这是最恶心的一类 bug。
  *
  *          分区依据：
  *            · 内部 Flash  : 本文件第 1 节（Bootloader 32KB + App 480KB）
  *            · W25Q16      : docs/ESP12S-WiFi-OTA实现路线.md（2026-11-23 定案，整片 2MB 给 OTA）
  *
  * @note    本文件只有宏和常量，没有代码逻辑。
  *          驱动仍要自己写：W25_ReadID / W25_PageWrite / W25_SectorErase / W25_Read
  ******************************************************************************
  */

#ifndef __BOARD_FLASH_MAP_H
#define __BOARD_FLASH_MAP_H

#ifdef __cplusplus
extern "C" {
#endif

/*==============================================================================
 * 0. 芯片容量
 *============================================================================*/
#define MCU_FLASH_BASE          0x08000000u      /* STM32F407VE 512KB */
#define MCU_FLASH_SIZE          (512u * 1024u)

#define W25_CHIP_SIZE           (2u * 1024u * 1024u)   /* W25Q16 = 16Mbit = 2MB */
#define W25_SECTOR_SIZE         4096u                  /* 最小擦除单位 4KB */
#define W25_PAGE_SIZE           256u                   /* 最大单次编程 256B */
#define W25_JEDEC_ID            0xEF4015u              /* 读 ID 自检用；读到这个才算通 */

/*==============================================================================
 * 1. 内部 Flash 分区（512KB，扇区大小不均匀，切法受硬约束）
 *============================================================================*/
/*
 *  Sector 起始        大小    归属
 *  S0  0x08000000     16K     Bootloader
 *  S1  0x08004000     16K     Bootloader
 *  S2  0x08008000     16K     App
 *  S3  0x0800C000     16K     App
 *  S4  0x08010000     64K     App
 *  S5  0x08020000    128K     App
 *  S6  0x08030000    128K     App
 *  S7  0x08040000    128K     App
 */
#define MCU_BOOT_BASE           0x08000000u
#define MCU_BOOT_SIZE           (32u  * 1024u)          /* S0+S1 */

#define MCU_APP_BASE            0x08008000u             /* S2 起点，正好扇区边界 */
#define MCU_APP_SIZE            (480u * 1024u)          /* S2..S7 */

/* App 侧要同步改的两处（漏了就是"烧进去不跑"）：
 *   ① Keil → Options → Target → IROM1 Start = MCU_APP_BASE，Size = MCU_APP_SIZE
 *   ② system_stm32f4xx.c → VECT_TAB_OFFSET = 0x8000
 */
#define MCU_APP_VECT_OFFSET     (MCU_APP_BASE - MCU_FLASH_BASE)

/*==============================================================================
 * 2. W25Q16 分区（2MB）
 *============================================================================*/
/*
 *  存储分工（2026-11-23 定案，取代 11-20 的四块方案）：
 *    SD 卡      —— 温湿度长期历史（容量大、可换卡、但断电撕 FAT 会丢当天数据）
 *    W25Q16     —— 整片 2MB 全部让给 OTA：元数据 + 暂存 + 备份
 *    内部 Flash —— 程序本体（Bootloader 32KB + App 480KB）
 *
 *  为什么整片都给 OTA：OTA 走 ESP-12S 透传，固件 316KB，主暂存需要 ≥ App 分区
 *  才装得下；再往后还要留一份"升级前镜像"做回滚，1MB 备份刚够。
 *
 *  2026-11-24 用户拍板：W25 不再留给温湿度缓存 / 异常记录，整片只放 OTA。
 *  这两块的去向：温湿度历史走 SD 卡；异常记录也走 SD 卡，SD 不可用时该条
 *  记录直接丢（可接受——异常记录丢了不影响升级安全，也不影响实时报警）。
 *
 *  [0x000000 .. 0x000FFF]    4KB   固件元数据（fw_header_t 独占一个扇区，见第 2.1 节）
 *  [0x001000 .. 0x0FFFFF]   0xFF000 (1,044,480 B)  OTA 固件暂存（Bootloader 的信任区）
 *  [0x100000 .. 0x1FFFFF]    1MB   备份区（第二阶段回滚用，现在不碰）
 *
 *  注意：暂存区实际是 0xFF000 字节，不是 1016KB（1,040,384）。差 4KB，
 *  所以代码里一律用 W25_OTA_SIZE 宏，不许手写数字（见第 2.2 节）。
 */

/* --- 2.1 固件元数据（独占一个扇区） -----------------------------------------*/
/* 为什么必须独占：改 state 需要 0x00 -> 0x01，位只能 1->0，必须整扇区擦除。
 * 若头和镜像同扇区，改一次状态就把镜像擦了。                             */
#define W25_META_ADDR           0x000000u
#define W25_META_SIZE           4096u            /* 正好 = W25_SECTOR_SIZE */

/* --- 2.2 OTA 主暂存区 -------------------------------------------------------*/
#define W25_OTA_ADDR            0x001000u        /* 紧接元数据扇区 */
#define W25_OTA_SIZE            (W25_BACKUP_ADDR - W25_OTA_ADDR)   /* 0xFF000 */

/* --- 2.3 备份区（第二阶段回滚用，先留着不碰） -------------------------------*/
#define W25_BACKUP_ADDR         0x100000u
#define W25_BACKUP_SIZE         (W25_CHIP_SIZE - W25_BACKUP_ADDR)  /* 1MB */

/* 能装下的最大固件 = 主暂存区全部容量（头不在镜像里） */
#define W25_OTA_MAX_FW          (W25_OTA_SIZE)

/*==============================================================================
 * 3. 编译期自检：分区一旦重叠，直接编译报错，不给运行时留机会
 *============================================================================*/
/* 元数据扇区不与其他区重叠：META 尾必须正好接上 OTA 头 */
#if (W25_META_ADDR + W25_META_SIZE) != W25_OTA_ADDR
#error "W25Q16 分区错误：元数据扇区与 OTA 暂存区不连续（改状态会擦到镜像）"
#endif

#if (W25_META_SIZE % W25_SECTOR_SIZE) != 0
#error "W25Q16 分区错误：元数据区必须是 4KB 扇区的整数倍"
#endif

/* 暂存区不能吃进备份区 */
#if (W25_OTA_ADDR + W25_OTA_SIZE) > W25_BACKUP_ADDR
#error "W25Q16 分区错误：OTA 暂存区压到备份区了"
#endif

#if (W25_BACKUP_ADDR + W25_BACKUP_SIZE) > W25_CHIP_SIZE
#error "W25Q16 分区错误：备份区超出 2MB"
#endif

#if (W25_OTA_SIZE % W25_SECTOR_SIZE) != 0
#error "W25Q16 分区错误：OTA 暂存区必须是 4KB 扇区的整数倍"
#endif

/* 最关键的一条：暂存区装不下 App，OTA 就永远不可能成功 */
#if W25_OTA_SIZE < MCU_APP_SIZE
#error "OTA 暂存区小于 App 区，装不下固件"
#endif

/*==============================================================================
 * 4. 固件标识
 *============================================================================*/
#define FW_MAGIC                0x50555746u    /* "FWUP" 小端，OTA 暂存区首 4 字节 */
#define FW_HDR_SIZE             32u            /* fw_header_t 长度，4 字节对齐 */

/* 版本号：上位机比对用。改版本时只改这里，别到处写死字符串。 */
#define FW_VERSION_MAJOR        0
#define FW_VERSION_MINOR        1
#define FW_VERSION_PATCH        0

#define FW_VERSION_STR          "v0.1.0"

#ifdef __cplusplus
}
#endif

#endif /* __BOARD_FLASH_MAP_H */
