/* ============================================================
 * 温湿度采集任务（应用层）
 *
 * 【当前是占位桩】
 * 只为让工程能编译通过 —— FreeRTOS_main.c 里调用了
 * TempHumi_TaskCreate()，没有定义会链接失败。
 *
 * 等 RS485 / Modbus 两层写完、调通，再回来实现任务体。
 * ============================================================ */
#include "APP/APP_TempHumiPoll.h"
#include "Communication/Modbus.h"
#include "Utils/SD.h" /* DataRecord 的原型，别靠隐式声明 */
#include "stdio.h"
#include "stdlib.h"

/* 启动温湿度传感器任务的配置 */
#define TempHumiPoll_STACK 384
#define TempHumiPoll_PRIORITY 3

/* 落盘窗口：采 2 秒一次，攒 60 秒（30 个样本）算一次平均再写卡。
 * 为什么不能每采一次就写：2 秒一条 → 一天 43200 条，
 * ① SD 卡的擦写寿命和 FAT 表被反复改写的风险都受不了；
 * ② 同一分钟内温度本来就没变化，写 30 条一样的值毫无信息量。 */
#define TH_AVG_WINDOW_MS 60000u

/* 定点四舍五入：sum / n，正负数都按"远离零"方向进位。
 * 直接整除是向零截断，-10.5 会变成 -10，平均值的偏差会一直往零偏。 */
static int16_t th_div_round(int32_t sum, uint16_t n)
{
    if (n == 0u)
        return 0;
    if (sum >= 0)
        return (int16_t)((sum + (int32_t)n / 2) / (int32_t)n);
    return (int16_t)((sum - (int32_t)n / 2) / (int32_t)n);
}

TaskHandle_t TempHumiPoll_handle;
StackType_t TempHumiPoll_stack[TempHumiPoll_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t TempHumiPoll_tcb;                      // 静态任务的TCB结构体类型
void TempHumiPoll_Task(void *pvParameters);

BaseType_t TempHumiPoll_TaskCreate(void)
{
    TempHumiPoll_handle = xTaskCreateStatic(
        (TaskFunction_t)TempHumiPoll_Task,
        (char *)"TempHumiPoll",
        (configSTACK_DEPTH_TYPE)TempHumiPoll_STACK,
        (void *)NULL,
        (UBaseType_t)TempHumiPoll_PRIORITY, // 任务优先级
        (StackType_t *)TempHumiPoll_stack,  // 任务栈的地址  我们创建的任务栈(数组存储)的地址
        (StaticTask_t *)&TempHumiPoll_tcb); // 我们创建的tcb的地址

    return (TempHumiPoll_handle != NULL) ? pdPASS : pdFAIL;
}

static TH_Value_t s_th; // 最近一次采集的温度湿度值

static void TempHumiPoll_Task(void *pvParameters)
{
    TickType_t xLastWakeTime;
    TickType_t win_start;          /* 本分钟窗口的起点 */
    uint16_t regs[2];
    int16_t t_raw;
    int ret; // 读取结果

    /* 一分钟均值累积（都是 ×10 定点整数，不用浮点，省 FPU 开销也更准） */
    int32_t  sum_t = 0;   /* 温度 ×10 累加 */
    int32_t  sum_h = 0;   /* 湿度 ×10 累加 */
    uint16_t n_avg = 0;   /* 本窗口内的有效样本数 */

    (void)pvParameters;

    /* ★ 这里不要再调 SD_Init()：本任务启动时（t≈0）卡还没 f_mount，
     *   f_stat 只会返回 FR_NOT_READY，表头永远写不上。
     *   表头的校验/重建已移到 task1 里，f_mount 成功之后立刻做（见 FreeRTOS_main.c）。
     *   本任务只负责采数据、算分钟平均、往已就绪的文件里追加。 */

    xLastWakeTime = xTaskGetTickCount();
    win_start      = xLastWakeTime;
    printf("[TH] task start, %d ms\r\n", TH_POLL_PERIOD_MS);

    while (1)
    {
        /* 从湿度寄存器起连读 2 个（湿度 + 温度相邻） */
        ret = Modbus_ReadHoldingRegs(TH_SLAVE_ADDR, TH_REG_HUMI, 2, regs);

        if (ret == MB_OK)
        {
            t_raw = (int16_t)regs[1]; /* 负温是 16 位补码 */

            taskENTER_CRITICAL();
            s_th.Humi_x10 = regs[0];
            s_th.Temp_x10 = t_raw;
            s_th.valid = 1;
            s_th.count++;
            taskEXIT_CRITICAL();

            /* 先攒着，不写卡 —— 等这一分钟走完再算平均落盘 */
            sum_t += (int32_t)t_raw;
            sum_h += (int32_t)regs[0];
            n_avg++;

            // printf("[TH] Humi: %d.%d %%RH   Temp: %d.%d C\r\n",
            //        regs[0] / 10, regs[0] % 10,   /* 559 → 55.9 */
            //        t_raw / 10, abs(t_raw % 10)); /* -101 → -10.1 */
        }
        else
        {
            printf("[TH] read fail, ret=%d\r\n", ret);

            taskENTER_CRITICAL();
            s_th.valid = 0;
            s_th.count++;
            taskEXIT_CRITICAL();
        }

        /* ---------- 一分钟到点：算平均、写一条 ---------- */
        {
            TickType_t now = xTaskGetTickCount();

            if ((TickType_t)(now - win_start) >= pdMS_TO_TICKS(TH_AVG_WINDOW_MS))
            {
                /* 窗口起点按周期累加而不是直接取 now：这样长期跑不会越漂越远。
                 * 但如果落后超过两个窗口（SD 写卡卡住、任务被饿死），
                 * 就直接对齐到当前时刻，不补写那几条漏掉的假记录。 */
                if ((TickType_t)(now - win_start) >= pdMS_TO_TICKS(TH_AVG_WINDOW_MS * 2u))
                    win_start = now;
                else
                    win_start += pdMS_TO_TICKS(TH_AVG_WINDOW_MS);

                if (n_avg > 0u)
                {
                    TH_Value_t avg = s_th; /* 复用它，带上 count / valid 字段 */

                    avg.Temp_x10 = th_div_round(sum_t, n_avg);
                    avg.Humi_x10 = th_div_round(sum_h, n_avg);
                    avg.valid    = 1u;

                    if (DataRecord(&avg) == MSD_OK)
                    {
                        printf("[TH] record %d.%d C, %d.%d %%RH (n=%u)\r\n",
                               avg.Temp_x10 / 10, abs(avg.Temp_x10 % 10),
                               avg.Humi_x10 / 10, avg.Humi_x10 % 10,
                               (unsigned)n_avg);
                    }
                    else
                    {
                        printf("[TH] record fail\r\n");
                    }
                }
                else
                {
                    /* 整分钟一个有效样本都没有（传感器掉线）：不写脏数据 */
                    printf("[TH] avg window empty, skip\r\n");
                }

                sum_t = 0;
                sum_h = 0;
                n_avg = 0;
            }
        }

        xTaskDelayUntil(&xLastWakeTime, pdMS_TO_TICKS(TH_POLL_PERIOD_MS));
    }
}

void TH_GetValue(TH_Value_t *out)
{
    taskENTER_CRITICAL();
    *out = s_th;
    taskEXIT_CRITICAL();
}