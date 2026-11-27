#include <stdint.h>
#include "stm32f4xx.h"
#include "board_flash_map.h" /* MCU_APP_BASE / MCU_APP_SIZE：分区唯一真相源 */
#include "boot_ota.h"        /* OTA 结果码 + 自测开关 */

/* 内部 Flash 擦写自测开关（已验过，关掉，免得每次上电白擦 1.4 秒） */
#define BOOT_FLASH_TEST 0

/* W25Q16 写能力自测（已验过，建议关掉）：
 * 它擦的是 0x1FF000（备份区里，现在没用），误开也不会毁东西，
 * 但没必要每次上电都擦一遍 W25Q16。 */
#define BOOT_W25Q_WR_TEST 0

/* 分区地址从 board_flash_map.h 取，不在本文件写死（改分区时全工程跟着变） */
#define APP_BASE      MCU_APP_BASE                     /* 0x08004000 */
#define APP_FLASH_END (MCU_APP_BASE + MCU_APP_SIZE)    /* 0x08080000，开区间 */
#define SRAM_BASE     0x20000000U                      /* SRAM 起点（与 CMSIS 同名，值相同） */
#define SRAM_END      0x20020000U                      /* 128KB RAM 末尾 */

extern volatile uint32_t g_w25q_id;
void boot_w25q_init(void);
uint32_t boot_flash_selftest(void);
uint32_t w25_write_selftest(void);

/* HAL_Init() 会打开 SysTick，而 startup 里 SysTick_Handler 的默认实现是 `B .` 死循环。
 * 不给它一个真实现的话，bootloader 只要跑过 1ms 就会卡在那里。
 * 这里只需要让 HAL 的时基继续走（HAL_GetTick / 超时判断都依赖它）。 */
void SysTick_Handler(void)
{
    HAL_IncTick();
}

/* Bootloader 主函数：校验 App 向量表合法性，合法则跳转到用户应用程序 */
int main(void)
{
    SCB->VTOR = 0x08000000U; /* 显式声明"我用的是自己的向量表"。
                              * 复位后 VTOR 本来就是 0，在这里等价；
                              * 写出来是为了以后有人改了 system_stm32f4xx.c 里的
                              * USER_VECT_TAB_ADDRESS 也不会把 bootloader 带歪。 */
    HAL_Init();
    boot_w25q_init();

#if BOOT_W25Q_WR_TEST
    /* W25Q16 能写不了，直接决定 OTA 能不能落地——不通就停住 */
    if (w25_write_selftest() != 0u)
    {
        while (1)
        {
        }
    }
#endif

#if BOOT_FLASH_TEST
    /* 自测失败就停在这里，不往下走——Flash 擦写出问题的 bootloader 绝不能放行。 */
    if (boot_flash_selftest() != 0u)
    {
        while (1)
        {
        }
    }
#endif

    /* ============================================================
     * 自搬运自测（只跑一次，见 boot_ota.h 里的说明）
     * 第一次上电：抄 App 区到 W25Q16 + 置标志 + 软复位
     * 之后上电：看到"已自测"标记就什么都不做
     * ============================================================ */
#if BOOT_OTA_SELFCOPY_TEST
    ota_selfcopy_once();
#endif

    /* ============================================================
     * OTA：如果 W25Q16 里有"待升级"标志，先把固件搬进 App 区
     * 返回 OTA_NONE / OTA_DONE / OTA_BAD_META → 继续正常启动
     * 返回 OTA_COPY_FAIL / OTA_VERIFY_FAIL → App 区已不可信，绝不能跳
     * ============================================================ */
    g_ota_result = ota_run();

    if ((g_ota_result == OTA_COPY_FAIL) || (g_ota_result == OTA_VERIFY_FAIL))
    {
        while (1)
        {
            /* 升级失败，App 区可能被擦了一半。
             * 标志没有清掉，下次上电会再试一次；实在不行就用 ST-Link 重烧。 */
        }
    }

    /* 1. 读取 App 向量表前两项 */
    uint32_t app_msp;                   /* App 初始主栈指针（向量表偏移 0x00 处） */
    uint32_t app_reset;                 /* App 复位向量（向量表偏移 0x04 处） */
    uint32_t reset_address;             /* 复位向量抹掉 Thumb 位后的真实跳转地址 */
    volatile uint32_t app_vector_valid; /* 向量表校验结果标志：1=有效，0=无效 */

    /* 从 Flash 的 App 区起始地址读取初始 MSP 与复位向量 */
    app_msp = *(volatile uint32_t *)(APP_BASE + 0u);   /* 读取向量表第 1 项：初始 MSP */
    app_reset = *(volatile uint32_t *)(APP_BASE + 4u); /* 读取向量表第 2 项：复位向量 */
    reset_address = app_reset & ~1u;                   /* bit0 为 Thumb 标志位，指令地址需此位为 1，这里先去掉占位位获取对齐后的地址 */

    /* 1. 向量表合法性校验（任一环节失败即置 app_vector_valid = 0） */
    app_vector_valid = 1u; /* 先默认校验通过 */

    /* 1.1 校验：初始 MSP 必须落在片内 SRAM 范围内，防止野指针/越界访问 */
    if ((app_msp < SRAM_BASE) || (app_msp > SRAM_END))
    {
        app_vector_valid = 0u;
    }

    /* 1.2 校验：初始 MSP 必须 8 字节对齐（Cortex-M 的 AAPCS 要求），即低 3 位必须为 0 */
    if ((app_msp & 7u) != 0u) // 检查低 3 位是否非 0（对齐检查）
    {
        app_vector_valid = 0u;
    }

    /* 1.3 校验：复位向量 bit0 必须为 1（Thumb 模式标志位，Cortex-M 不支持 ARM 态） */
    if ((app_reset & 1u) == 0u) // 检查LSB是否为1
    {
        app_vector_valid = 0u;
    }

    /* 1.4 校验：跳转地址必须位于 App 所在的 Flash 地址区间内 */
    if ((reset_address < APP_BASE) || (reset_address >= APP_FLASH_END)) // 检查重置地址是否在应用程序Flash范围内
    {
        app_vector_valid = 0u;
    }

    while (1) /* 校验通过前死循环等待，不进入 App */
    {
        if (app_vector_valid == 1u)
        {
            /* 2.2 关中断 + 停 SysTick */
            __disable_irq();    /* 关闭全局中断，确保跳转过程不被中断打扰 */
            SysTick->CTRL = 0u; /* 停止 SysTick 定时器 */
            SysTick->LOAD = 0;  // 不属于 NVIC 的 ISER，必须单独关
            SysTick->VAL = 0;   /* 清零当前计数值，避免残留计数 */

            /* 2.3 清 NVIC            */
            for (uint8_t i = 0; i < 8; i++)
            {                               // 8 个 ISER/ICER、ISPR/ICPR 寄存器
                NVIC->ICER[i] = 0xFFFFFFFF; // 使能位清零
                NVIC->ICPR[i] = 0xFFFFFFFF; // pending 位清零
            }
            SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk | SCB_ICSR_PENDSVCLR_Msk;
            SCB->VTOR = APP_BASE; /* 向量表交给 App */
            __DSB();
            __ISB();
            // 必要时：SCB->SHCSR = 0; SCB->AIRCR 恢复默认分组; 关 MPU
            /* 2.4 设 VTOR + 换栈 + 跳 */
            __set_MSP(app_msp); /* 用校验过的值，别再读 Flash */
            __enable_irq();
            ((void (*)(void))app_reset)(); /* 跳；app_reset 是包含 Thumb 位的原始值 */

            while (1)
            {
            } /* 万一 return，停这儿 */
        }
        while (1)
        {
        } /* App 不合法：停这儿，以后在这里做 DFU / OTA */
    }
}