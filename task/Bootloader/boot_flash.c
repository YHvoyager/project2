#include "stm32f4xx.h"

/* ============================================================
 * 内部 Flash 擦写 —— OTA 搬运固件的基础能力
 *
 * ★ STM32F407VET6 = 512KB Flash，扇区只到 sector 7 为止：
 *     sector 0~3   16KB  (0x08000000 ~ 0x0800FFFF)   4 × 16K =  64KB
 *     sector 4     64KB  (0x08010000 ~ 0x0801FFFF)          =  64KB
 *     sector 5~7  128KB  (0x08020000 ~ 0x0807FFFF)   3 × 128K = 384KB
 *                                                   合计 = 512KB → 末地址 0x0807FFFF
 *   sector 8~11 只存在于 1MB 型号（F407VG/VZ），这颗芯片上没有，
 *   往那里写属于未定义行为（擦除会失败或静默无效）。
 *
 * 两条硬规则（写错就报废，不是"报错"）：
 *   1. 擦除只能按【整个扇区】擦，不能只擦 4 个字节
 *   2. 写入只能按【字】写（4 字节对齐），而且必须先擦成 0xFFFFFFFF 才能写
 *      ——F4 不支持"不清零直接覆盖"，往非 FFFFFFFF 的位置写会返回错误
 * ============================================================ */

/* 自测用的扇区：sector 7 = 0x08060000 ~ 0x0807FFFF（最后一个 128KB）
 * App 当前只用到 0x08054E7C（落在 sector 6），所以这一整个扇区是空的，擦掉不心疼。
 * ⚠️ 这只能是【临时自测】：将来 App 变大或 OTA 往里写满 496KB 时会占用 sector 7，
 *    验完请把 boot_main.c 里的 BOOT_FLASH_TEST 改回 0，否则每次上电都会擦掉它。 */
#define TEST_SECTOR FLASH_SECTOR_7
#define TEST_ADDR   0x08060000U

#define FAIL_ERASE  1u
#define FAIL_WRITE  2u
#define FAIL_VERIFY 3u

volatile uint32_t g_flash_selftest_result; /* 0=通过，1/2/3=失败在哪一步 */
volatile uint32_t g_flash_rd0;             /* 读回来的第 1 个字 */
volatile uint32_t g_flash_rd1;             /* 读回来的第 2 个字 */

/* 擦除一个扇区。返回值：0 = 成功 */
//
// @param sector 要擦除的扇区，范围：0~11
// @return 0 = 成功，1 = 失败
//
uint32_t boot_flash_erase_sector(uint32_t sector)
{
    FLASH_EraseInitTypeDef er = {0}; // 擦除结构体
    uint32_t bad_sector = 0u;  // 擦除失败的扇区
    HAL_StatusTypeDef st; // HAL 状态

    er.TypeErase    = FLASH_TYPEERASE_SECTORS; // 擦除类型：按扇区擦
    er.VoltageRange = FLASH_VOLTAGE_RANGE_3; /* 2.7~3.6V，x32 并行位宽 */
    er.Sector       = sector; // 要擦除的扇区
    er.NbSectors    = 1u;

    HAL_FLASH_Unlock(); // 解锁 Flash
    st = HAL_FLASHEx_Erase(&er, &bad_sector); // 擦除扇区
    HAL_FLASH_Lock();

    return (st == HAL_OK) ? 0u : 1u;
}

/* 写一个 32 位字。返回值：0 = 成功 */
//
// @param addr 要写入的地址，必须是 4 字节对齐
// @param word 要写入的 32 位字
// @return 0 = 成功，1 = 失败
//
uint32_t boot_flash_write_word(uint32_t addr, uint32_t word)
{
    HAL_StatusTypeDef st;

    HAL_FLASH_Unlock();
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, addr, word);
    HAL_FLASH_Lock();

    return (st == HAL_OK) ? 0u : 1u;
}

/* 自测：擦掉 TEST_SECTOR → 写两个字 → 读回比对
 * 返回 0 表示通过；否则看 g_flash_selftest_result 知道卡在哪步 */
uint32_t boot_flash_selftest(void)
{
    const uint32_t w0 = 0xA5A5C3C3u;
    const uint32_t w1 = 0x5A5A3C3Cu;
    uint32_t result = 0u;

    /* 擦写期间 CPU 去读 Flash 会被硬件挂起等待；bootloader 里没有实时性要求，
     * 干脆关中断做完再开，避免 SysTick 中断在擦写中途进来添乱。 */
    __disable_irq();

    do
    {
        result = FAIL_ERASE;
        if (boot_flash_erase_sector(TEST_SECTOR) != 0u)
        {
            break;
        }

        result = FAIL_WRITE;
        if (boot_flash_write_word(TEST_ADDR + 0u, w0) != 0u)
        {
            break;
        }
        if (boot_flash_write_word(TEST_ADDR + 4u, w1) != 0u)
        {
            break;
        }

        result = FAIL_VERIFY;
        g_flash_rd0 = *(volatile uint32_t *)(TEST_ADDR + 0u);
        g_flash_rd1 = *(volatile uint32_t *)(TEST_ADDR + 4u);
        if ((g_flash_rd0 != w0) || (g_flash_rd1 != w1))
        {
            break;
        }

        result = 0u;   /* 全部通过 */
    } while (0);

    g_flash_selftest_result = result;
    __enable_irq();
    return result;
}
