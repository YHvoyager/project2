// freeRTOS相关头文件
#include <stdio.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "usart.h"
#include "APP/APP_TempHumiPoll.h"
#include "Communication/Modbus.h"
#include "Communication/W5500.h"
#include "APP/APP_LVGL.h"
#include "Communication/ESP12S.h"
#include "Communication/W25Q16.h"
#include "spi.h"
#include "Utils/CRC32.h"
#include "Boot/fw_header.h"
#include "Utils/FwHeader.h"
#include "board_flash_map.h"
#include "APP/APP_SDTest.h"
#include "fatfs.h"
#include "sdio.h"
#include "Utils/SD.h"
#include "rtc.h"

/* 启动任务的配置 */
#define START_TASK_STACK 256
#define START_TASK_PRIORITY 1
TaskHandle_t start_task_handle;
StackType_t start_task_stack[START_TASK_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t start_task_tcb;                    // 静态任务的TCB结构体类型
static void start_task(void *pvParameters);

#define TASK1_STACK 768
#define TASK1_PRIORITY 1
TaskHandle_t task1_handle;
StackType_t task1_stack[TASK1_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t task1_tcb;               // 静态任务的TCB结构体类型
static void task1(void *pvParameters);

// 静态创建方式,需要手动指定两个特殊任务的资源
/* 空闲任务的配置 */
StackType_t idle_task_stack[configMINIMAL_STACK_SIZE]; // 静态任务的任务栈以数组存储
StaticTask_t idle_task_tcb;                            // 静态任务的TCB结构体类型

/* 软件定时器任务配置 */
StackType_t timer_task_stack[configTIMER_TASK_STACK_DEPTH]; // 静态任务的任务栈以数组存储
StaticTask_t timer_task_tcb;                                // 静态任务的TCB结构体类型

//@ 简介：分配空闲任务的内存资源
//
void vApplicationGetIdleTaskMemory(StaticTask_t **ppxIdleTaskTCBBuffer,
                                   StackType_t **ppxIdleTaskStackBuffer,
                                   uint32_t *pulIdleTaskStackSize)
{
    *ppxIdleTaskTCBBuffer = &idle_task_tcb;
    *ppxIdleTaskStackBuffer = idle_task_stack;
    *pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}
//
//@ 简介：分配软件定时器任务的内存资源
//
void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTimerTaskTCBBuffer,
                                    StackType_t **ppxTimerTaskStackBuffer,
                                    uint32_t *pulTimerTaskStackSize)
{
    *ppxTimerTaskTCBBuffer = &timer_task_tcb;
    *ppxTimerTaskStackBuffer = timer_task_stack;
    *pulTimerTaskStackSize = configTIMER_TASK_STACK_DEPTH;
}
//
// @ 简介：启动FreeRTOS
//
void freertos_start(void)
{
    /* 所有 HAL 外设初始化完成后再创建 RTOS 对象。
     * 调度器启动前创建对象可能屏蔽 HAL 时基中断。
     */
    SPI1_MutexInit();

    // # 1.创建启动任务
    start_task_handle = xTaskCreateStatic((TaskFunction_t)start_task,       // 任务函数地址
                                          (char *)"start_task",             // 任务名称字符串
                                          (uint32_t)START_TASK_STACK,       // 任务堆栈大小，默认最小128，单位4字节
                                          (void *)NULL,                     // 传递给任务函数的参数
                                          (UBaseType_t)START_TASK_PRIORITY, // 任务优先级
                                          (StackType_t *)start_task_stack,  // 任务栈的地址  我们创建的任务栈(数组存储)的地址
                                          (StaticTask_t *)&start_task_tcb); // 我们创建的tcb的地址

    // # 2.启动调度器：会自动创建空闲任务和软件定时器(如果开启)，
    // 静态创建的方式需要去实现两个分配资源的接口函数
    vTaskStartScheduler();
}

//
// @ 简介：启动任务用来创建其他task
// @ 参数：
uint8_t TempumiPoll_status = 0;
uint8_t W5500_Task_status = 0;
void start_task(void *pvParameters)
{
    /* 进入临界区代码:保护临界区里的代码不会被打断 */
    taskENTER_CRITICAL();
    /* 创建任务 */

    TempumiPoll_status = TempHumiPoll_TaskCreate();
    if (TempumiPoll_status == pdPASS)
    {
        printf("[TH] task create success\r\n");
    }
    else
    {
        printf("[TH] task create fail\r\n");
    }

    W5500_Task_status = W5500_TaskCreate();
    if (W5500_Task_status == pdPASS)
    {
        printf("[W5500_Task] task create success\r\n");
    }
    else
    {
        printf("[W5500_Task] task create fail\r\n");
    }

    if (APP_LVGL_TaskCreate() == pdPASS)
        printf("[LVGL] task create success\r\n");
    else
        printf("[LVGL] task create fail\r\n");

    if (ESP12S_TaskCreate() == pdPASS)
        printf("[ESP] task create success\r\n");
    else
        printf("[ESP] task create fail\r\n");
#if 0
    // if (SDTest_TaskCreate() == pdPASS)
    //     printf("[SD] task create success\r\n");
    // else
    //     printf("[SD] task create fail\r\n");
#endif

    task1_handle = xTaskCreateStatic(
        (TaskFunction_t)task1,
        (char *)"task1",
        (configSTACK_DEPTH_TYPE)TASK1_STACK,
        (void *)NULL,
        (UBaseType_t)TASK1_PRIORITY, // 任务优先级
        (StackType_t *)task1_stack,  // 任务栈的地址  我们创建的任务栈(数组存储)的地址
        (StaticTask_t *)&task1_tcb); // 我们创建的tcb的地址

    /* 完成任务创建后，先恢复中断和调度，再删除启动任务。 */
    taskEXIT_CRITICAL();
    vTaskDelete(NULL);
}

/*==============================================================================
 * 注意：2026-11-24 加的固件头 / CRC32 验证代码已删除。
 * 原因：它每次上电都会重写 0x000000 元数据扇区，留着会踩掉真实升级的头。
 * 结论留档：C1~C4 共 22 项全部 PASS，CRC32 与 zlib 完全一致
 *           ("123456789" -> 0xCBF43926，分段 1+3+5 与一次算完相同)。
 *============================================================================*/

//
// @简介：任务1：常驻占位（真正的业务都在 APP/ 里各自的任务中）
//
void task1(void *pvParameters)
{
    FRESULT fr;

    (void)pvParameters;
    vTaskDelay(pdMS_TO_TICKS(1000)); /* 等系统和卡上电稳定 */

    /* ★ 挂载 + 表头一次性做完。
     *   顺序不能反：f_mount 之前碰文件，FatFs 一律返回 FR_NOT_READY(3)，
     *   TH 任务原来在 t=0 就调 SD_Init，结果表头从来没建成过。 */
    fr = f_mount(&SDFatFS, (TCHAR const *)SDPath, 1);
    if (fr != FR_OK)
    {
        printf("[SD] mount failed: fr=%d\r\n", (int)fr);
    }
    else
    {
        printf("[SD] mount ok, TH 任务可以开始记录\r\n");

        /* 校验表头：格式对就继续追加；不对（旧版 CSV / 没表头）就归档旧文件重建 */
        if (SD_Init() == HAL_OK)
        {
            printf("[SD] record.txt ready: %s\r\n", SD_RECORD_COLS);
        }
        else
        {
            printf("[SD] record.txt init failed（记录会写不进去）\r\n");
        }
    }

    /* RTC 走时观察：每 5 秒打一行。RTC 由 LSE 独立计时，和 168MHz 主频、
     * FreeRTOS tick 都无关，所以它走不走能反过来验证 LSE 是否真的起振。
     * 统一走 RTC_GetDateTime()，顺序（GetTime→GetDate）在函数内部保证。 */
    for (;;)
    {
        static const char *const wd_name[] = {
            "?", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"
        };
        uint16_t y = 0;
        uint8_t  mo = 0, da = 0, hh = 0, mi = 0, ss = 0, wd = 0;

        if (RTC_GetDateTime(&y, &mo, &da, &hh, &mi, &ss, &wd) == HAL_OK)
        {
            printf("[RTC] %04u-%02u-%02u %02u:%02u:%02u %s\r\n",
                   y, mo, da, hh, mi, ss,
                   (wd <= 7u) ? wd_name[wd] : "?");
        }
        else
        {
            printf("[RTC] read fail\r\n");
        }

        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}