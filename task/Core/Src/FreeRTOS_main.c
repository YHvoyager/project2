// freeRTOS相关头文件
#include <stdio.h>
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

/* 启动任务的配置 */
#define START_TASK_STACK 256
#define START_TASK_PRIORITY 1
TaskHandle_t start_task_handle;
StackType_t start_task_stack[START_TASK_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t start_task_tcb;                    // 静态任务的TCB结构体类型
static void start_task(void *pvParameters);

#define TASK1_STACK 256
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

//
// @简介：任务1：LED1 500ms闪烁一次
//
/* 调试器可直接观察这些变量，测试结果也会输出到网口日志。 */
volatile uint32_t w25_test_id;
volatile HAL_StatusTypeDef w25_test_result;
volatile uint32_t w25_test_count;

void task1(void *pvParameters)
{
    static uint8_t expected[W25Q16_SECTOR_SIZE];
    static uint8_t readback[W25Q16_SECTOR_SIZE];
    HAL_StatusTypeDef status;
    uint32_t i;

    (void)pvParameters;

    for (i = 0u; i < sizeof(expected); i++)
    {
        expected[i] = (uint8_t)i;
    }

    printf("[W25 TEST] power-cycle verify at 0x000000\r\n");
    status = W25_Read(0x000000u, readback, sizeof(readback));
    w25_test_result = status;

    if (status != HAL_OK)
    {
        printf("[W25 TEST] read failed, status=%d\r\n", (int)status);
    }
    else
    {
        for (i = 0u; i < sizeof(readback); i++)
        {
            if (readback[i] != expected[i])
            {
                printf("[W25 TEST] power-cycle verify failed at 0x%06lX, expected=0x%02X read=0x%02X\r\n",
                       (unsigned long)i,
                       expected[i],
                       readback[i]);
                break;
            }
        }

        if (i == sizeof(readback))
        {
            printf("[W25 TEST] power-cycle verify passed, %lu bytes match\r\n",
                   (unsigned long)sizeof(readback));
        }
    }

    w25_test_count++;

    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(1000u));
    }
}