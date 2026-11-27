#ifndef __BOOT_OTA_H
#define __BOOT_OTA_H

#include <stdint.h>

/* 搬运结果 */
#define OTA_NONE        0u /* 没有待升级镜像，正常启动 */
#define OTA_DONE        1u /* 搬运成功、已校验、标志已清 */
#define OTA_BAD_META    2u /* 固件头非法 / 元数据里固件 CRC 不符（App 区未动） */
#define OTA_COPY_FAIL   3u /* 擦除或写入失败（App 区可能已损坏） */
#define OTA_VERIFY_FAIL 4u /* 搬完校验不符（App 区不可信） */

/* 分区地址不在这里定义！
 * 唯一真相源是 Core/Inc/board_flash_map.h：
 *     W25_META_ADDR    0x000000   4KB     固件元数据（fw_header_t）
 *     W25_OTA_ADDR     0x001000   0xFF000 OTA 固件暂存区
 *     W25_BACKUP_ADDR  0x100000   1MB     备份区（第二阶段回滚用，现在不碰）
 *     MCU_APP_BASE     0x08004000 / MCU_APP_SIZE 496KB
 * 固件头格式见 Core/Inc/Boot/fw_header.h（magic = 'FWUP'，32 字节，带 state）。
 *
 * 状态机（App 负责写，bootloader 只认 PENDING）：
 *     RECV    接收中，镜像不完整
 *     PENDING 完整 + 校验通过，等搬运   ← 只有这个状态才会触发搬运
 *     DONE    已搬完
 *     EMPTY   擦除态 */

uint32_t ota_run(void);

/* ============================================================
 * 自搬运自测（没有 App 配合时验证搬运链路）
 *
 *   第 1 次上电：App 区 → W25Q16 暂存区 → 写固件头(state=PENDING)
 *                → 打"已自测"标记 → NVIC_SystemReset()
 *   第 2 次上电：看到 PENDING → 擦 App 区 → 搬回来 → 校验 → 擦元数据 → 跳 App
 *   第 3 次上电：看到"已自测"标记 → 跳过 → 正常启动
 *
 * ⚠️ 这个过程会真的擦掉 App 区再写回，中途断电需要 ST-Link 重烧。
 *    标记写在 W25_BACKUP_ADDR（备份区首扇区，现在没用），只跑一次。
 * ============================================================ */
#define BOOT_OTA_SELFCOPY_TEST 0

#if BOOT_OTA_SELFCOPY_TEST
void ota_selfcopy_once(void);
#endif

extern volatile uint32_t g_ota_result;
extern volatile uint32_t g_ota_length;

#endif
