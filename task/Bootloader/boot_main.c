#include <stdint.h>
#include "stm32f4xx.h"

#define APP_BASE 0x08004000U      // 应用程序基地址
#define APP_FLASH_END 0x08080000U // 应用程序Flash结束地址
#define SRAM_BASE 0x20000000U     // SRAM基地址
#define SRAM_END 0x20020000U      // SRAM结束地址

/* Bootloader 主函数：校验 App 向量表合法性，合法则跳转到用户应用程序 */
int main(void)
{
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