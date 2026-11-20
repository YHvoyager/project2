/**
  ******************************************************************************
  * @file    board_flash_map.h
  * @brief   板级存储分区唯一真相源（Single Source of Truth）
  *
  *          任何人要读写 Flash，必须从这里取地址，不许在 .c 里写死 0x08xxxxxx。
  *          分账一变，全工程跟着变；写死的地方会静默失效，这是最恶心的一类 bug。
  *
  *          分区依据：
  *            · 内部 Flash  : docs/W5500-OTA远程升级设计方案.md 第 4.1 节
  *            · W25Q16      : 同上 第 4.3 节（方案乙）+ .workbuddy/memory/2026-11-20.md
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
 *  存储分工（2026-11-20 定案）：
 *    SD 卡      —— 温湿度长期历史（容量大、可换卡、但断电撕 FAT 会丢当天数据）
 *    W25Q16     —— OTA 暂存 + 字库资源 + SD 卡挂掉时的写入兜底 + 异常记录
 *    内部 Flash —— 程序本体
 *
 *  为什么异常记录一定留在 W25Q16 而不是 SD 卡：
 *    异常记录是"证据"，量小（128KB 够 800 天），丢了就还原不了现场。
 *    SD 卡会被拔、会接触不良、会写坏分区表。证据不能放可移除介质上。
 *
 *  [0x000000 .. 0x05FFFF]  384KB   OTA 固件暂存（Bootloader 的信任区）
 *  [0x060000 .. 0x0DFFFF]  512KB   资源区（中文字库 / 图标 / 图片）
 *  [0x0E0000 .. 0x1DFFFF]  1MB     温湿度缓存（SD 卡不可用时兜底，约 45 天）
 *  [0x1E0000 .. 0x1FFFFF]  128KB   异常突变记录（约 800 天，永不外移）
 */

/* --- 2.1 OTA 暂存区 ---------------------------------------------------------*/
#define W25_OTA_ADDR            0x000000u
#define W25_OTA_SIZE            (384u * 1024u)          /* 0x60000 */
/* 能装下的最大固件：留 4KB 给固件头，其余给镜像 */
#define W25_OTA_MAX_FW          (W25_OTA_SIZE - 4096u)

/* --- 2.2 资源区（字库 / 图标 / 图片） ---------------------------------------*/
#define W25_RES_ADDR            0x060000u
#define W25_RES_SIZE            (512u * 1024u)          /* 0x80000 */
/* 参考：16x16 GB2312 全字库约 261KB，24x24 约 576KB（超了就用子集） */

/* --- 2.3 温湿度缓存区 -------------------------------------------------------*/
/* 主存储是 SD 卡；这里只是"卡不可用/写失败/未插卡"时的落盘兜底。
 * 也用于上电后把 SD 卡没来得及落盘的数据补写出去。
 * ★ 若暂时还没做 SD 卡，这块可以直接当主存储用，够存约 45 天。      */
#define W25_CACHE_ADDR          0x0E0000u
#define W25_CACHE_SIZE          (1024u * 1024u)         /* 0x100000 */
#define W25_CACHE_REC_SIZE      16u
#define W25_CACHE_REC_COUNT     (W25_CACHE_SIZE / W25_CACHE_REC_SIZE)  /* 65536 条 */
/* 1 分钟一条 → 1440 条/天 → 约 45.5 天 */

/* --- 2.4 异常突变记录 -------------------------------------------------------*/
/* 起始地址保持 0x1E0000 不变（原规划就是这个值） */
#define W25_ABN_ADDR            0x1E0000u
#define W25_ABN_SIZE            (128u * 1024u)          /* 0x20000 */
#define W25_ABN_REC_SIZE        16u
#define W25_ABN_REC_COUNT       (W25_ABN_SIZE / W25_ABN_REC_SIZE)     /* 8192 条 */

/*==============================================================================
 * 3. 编译期自检：分区一旦重叠，直接编译报错，不给运行时留机会
 *============================================================================*/
#if (MCU_BOOT_BASE + MCU_BOOT_SIZE) != MCU_APP_BASE
#error "内部 Flash 分区错误：Bootloader 与 App 之间存在空洞或重叠"
#endif

#if (MCU_APP_BASE + MCU_APP_SIZE) > (MCU_FLASH_BASE + MCU_FLASH_SIZE)
#error "内部 Flash 分区错误：App 区超出 512KB"
#endif

#if (W25_OTA_ADDR + W25_OTA_SIZE) != W25_RES_ADDR
#error "W25Q16 分区重叠：OTA 暂存区与资源区"
#endif

#if (W25_RES_ADDR + W25_RES_SIZE) != W25_CACHE_ADDR
#error "W25Q16 分区重叠：资源区与温湿度缓存区"
#endif

#if (W25_CACHE_ADDR + W25_CACHE_SIZE) != W25_ABN_ADDR
#error "W25Q16 分区重叠：温湿度缓存区与异常区"
#endif

#if (W25_ABN_ADDR + W25_ABN_SIZE) > W25_CHIP_SIZE
#error "W25Q16 分区错误：超出 2MB"
#endif

#if (W25_OTA_SIZE % W25_SECTOR_SIZE) != 0
#error "OTA 暂存区必须是 4KB 扇区的整数倍"
#endif

#if (W25_RES_SIZE % W25_SECTOR_SIZE) != 0
#error "资源区必须是 4KB 扇区的整数倍"
#endif

#if (W25_CACHE_SIZE % W25_SECTOR_SIZE) != 0
#error "温湿度缓存区必须是 4KB 扇区的整数倍"
#endif

#if (W25_CACHE_REC_SIZE != 16u) || (W25_ABN_REC_SIZE != 16u)
#error "记录长度改了？请同步 docs 与上位机解析脚本"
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
