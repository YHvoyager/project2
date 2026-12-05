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
#include "Communication/ESP_NET_STATE.h" /* g_net：WiFi/TCP/MQTT/OTA 状态 */
#include "Communication/WifiStore.h"   /* 卡上记住的热点，开机自连 */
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
#include "APP/APP_MQTT.h"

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

#define MQTT_STACK 768
#define MQTT_PRIORITY 1
TaskHandle_t mqtt_handle;
StackType_t mqtt_stack[MQTT_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t mqtt_tcb;              // 静态任务的TCB结构体类型
static void MQTT_Task(void *pvParameters);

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
    if (TempumiPoll_status != pdPASS)
        printf("[TH] task create fail\r\n");

    W5500_Task_status = W5500_TaskCreate();
    if (W5500_Task_status != pdPASS)
        printf("[W5500_Task] task create fail\r\n");

    if (APP_LVGL_TaskCreate() != pdPASS)
        printf("[LVGL] task create fail\r\n");

    if (ESP12S_TaskCreate() != pdPASS)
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

    mqtt_handle = xTaskCreateStatic(
        (TaskFunction_t)MQTT_Task,
        (char *)"mqtt",
        (configSTACK_DEPTH_TYPE)MQTT_STACK,
        (void *)NULL,
        (UBaseType_t)MQTT_PRIORITY, // 任务优先级
        (StackType_t *)mqtt_stack,  // 任务栈的地址  我们创建的任务栈(数组存储)的地址
        (StaticTask_t *)&mqtt_tcb); // 我们创建的tcb的地址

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
        /* 校验表头：格式对就继续追加；不对（旧版 CSV / 没表头）就归档旧文件重建 */
        if (SD_Init() == HAL_OK)
        {
            /* 把最近 30 条分钟记录读进内存环：重新烧录后不用等，
             * 折线图一启动就能显示最近半小时的历史。 */
            uint32_t n = SD_HistoryLoad(SD_HISTORY_CAP);

            printf("[SD] record.txt ready, history=%u\r\n", (unsigned)n);

            /* ---------- WiFi 记忆：开机自连 ----------
             * 必须放在 f_mount + SD_Init 之后：挂载前 f_open 一律 FR_NOT_READY。
             * 读到就把 SSID/密码交给 ESP 任务，它连 WiFi 时优先用这份；
             * 读不到（第一次开机 / 卡没插）就什么都不做，
             * ESP 任务退回 wifi_config.h 里的编译期默认值。
             *
             * 用 static 局部变量：task1 栈不大，这两个缓冲共 98 字节，
             * 而且只需要在这一段里活着。 */
            {
                static char s_wifi_ssid[ESP_SSID_MAX];
                static char s_wifi_pwd[ESP_PWD_MAX];

                if (WifiStore_Load(s_wifi_ssid, ESP_SSID_MAX,
                                   s_wifi_pwd, ESP_PWD_MAX))
                {
                    ESP_SetSavedWifi(s_wifi_ssid, s_wifi_pwd);
                    printf("[WIFI] saved net \"%s\", will auto-connect\r\n",
                           s_wifi_ssid);
                }
                else
                {
                    printf("[WIFI] no saved net, use wifi_config.h default\r\n");
                }
            }
        }
        else
        {
            printf("[SD] record.txt init failed（记录会写不进去）\r\n");
        }
    }

    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

//
// @简介：可中断的长等待
// @note  把总时长切成 200 ms 的小片，每片开头检查一次 OTA 请求。
//        直接用 vTaskDelay(5000) 的话，MQTT 收到 "ota" 之后最坏要白等
//        5 秒才轮到本任务去断 MQTT —— 而这段时间 ESP 任务已经在那边
//        CIPSTART 撞墙、失败、再退避 5 秒，OTA 光等就废掉十秒。
//
static void mqtt_wait_interruptible(uint32_t total_ms)
{
    while (total_ms > 0u)
    {
        uint32_t step;

        if (g_net.ota_mode)
            return; /* OTA 来了，立刻让出循环去处理 */

        step = (total_ms > 200u) ? 200u : total_ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        total_ms -= step;
    }
}

//
// @简介：MQTT 业务任务
// @note  只做四件事：让路、断链、连接、发布。
//        连接状态一律以 g_net.mqtt_ok 为准 —— 它由两处维护：
//          · MQTT_Connect() 收到 AT+MQTTCONN 的 OK 时置 1
//          · ESP_ReadLine() 收到 +MQTTDISCONNECTED / WIFI DISCONNECT 时清 0
//        这里不再另存 s_mqtt_ready，避免"两份状态各说各话"。
//
static void MQTT_Task(void *pvParameters)
{
    uint8_t pub_fail = 0u;

    (void)pvParameters;

    for (;;)
    {
        /* ① OTA 请求：必须【主动】断开 MQTT，不能只是停手。
         *    只把 mqtt_ok 清零、一条指令都不发的话，ESP 那边的 MQTT 会话
         *    还占着 socket 不放，紧接着 ESP 任务 CIPMUX/CIPSTART 就失败；
         *    就算连上了，透传态下 MQTT 的 "+MQTTSUBRECV:..." 文本也会混进
         *    固件二进制流，把 OTA 帧结构冲烂。 */
        if (g_net.ota_mode)
        {
            if (g_net.mqtt_ok)
            {
                printf("[MQTT] OTA mode: releasing broker link\r\n");
                (void)MQTT_Disconnect();
            }
            g_net.mqtt_ok = 0u;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* ② WiFi 没通：什么也做不了，歇一秒再看。 */
        if (!ESP_IsWifiConnected())
        {
            g_net.mqtt_ok = 0u;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /* ② 没连上就去连。失败路径【必须】有 vTaskDelay ——
         *    同优先级的任务在失败时若直接 continue，会把 CPU 转圈吃光，
         *    别的任务永远轮不到（ESP 任务当初就栽在这条上）。 */
        if (!g_net.mqtt_ok)
        {
            if (MQTT_Connect() == ESP_OK)
            {
                (void)MQTT_Subscribe();
            }
            else
            {
                printf("[MQTT] retry in %u ms\r\n", (unsigned)MQTT_PUB_PERIOD_MS);
            }
            mqtt_wait_interruptible(MQTT_PUB_PERIOD_MS);
            continue;
        }

        /* ③ 链路有效：发一轮温湿度。 */
        if (MQTT_PublishTH() == ESP_OK)
        {
            pub_fail = 0u;
        }
        else if (++pub_fail >= 3u)
        {
            /* 连续 3 次发不出去，说明这条链路实际已经废了（broker 静默丢弃、
             * 或者模块内部状态乱了），但 mqtt_ok 还挂着 1 —— 那种状态下
             * 任务会永远停在"看着已连接、实际发不出去"。
             * 清标志，让下一轮走重连。 */
            printf("[MQTT] 3x pub fail, force reconnect\r\n");
            g_net.mqtt_ok = 0u;
            pub_fail = 0u;
        }
        mqtt_wait_interruptible(MQTT_PUB_PERIOD_MS);
    }
}