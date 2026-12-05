/* ============================================================
 * 温湿度采集任务（应用层）
 *
 *   采：RS485 / Modbus 每 2 秒读一次（湿度、温度两个连续寄存器）
 *   算：攒满 60 秒（30 个样本）算一次算术平均，×10 定点整数，全程不碰浮点
 *   写：一分钟往 0:/record.txt 追加一条  date,time,temp_c,humi_rh
 *
 * 为什么要攒一分钟再写，而不是每采一次就写：
 *   2 秒一条 → 一天 43200 条。① SD 卡的擦写寿命和 FAT 表被反复改写的
 *   风险都受不了；② 同一分钟内温度本来没什么变化，写 30 条一样的值
 *   毫无信息量，还让 Excel 里的曲线变成一条粗线。
 * ============================================================ */
#include "APP/APP_TempHumiPoll.h"
#include "Communication/Modbus.h"
#include "Utils/SD.h" /* DataRecord 的原型，别靠隐式声明 */
#include "stdio.h"
#include "stdlib.h"

/* 启动温湿度传感器任务的配置 */
#define TempHumiPoll_STACK    384
#define TempHumiPoll_PRIORITY 3

/* ---------------- 落盘窗口 ---------------- */
#define TH_AVG_WINDOW_MS 60000u

/* 窗口至少要装 2 个样本，"平均"才有意义；而且必须是采样周期的整数倍，
 * 否则 win_start 每次 += 窗口长，窗口内的采样点数会一会儿 30 个一会儿 29 个。
 * 用编译期断言把这两条钉死：改了 TH_POLL_PERIOD_MS 忘了改窗口，
 * 直接编译报错，而不是等跑起来发现记录的全是瞬时值。 */
#if (TH_AVG_WINDOW_MS / TH_POLL_PERIOD_MS) < 2u
#error "TH_AVG_WINDOW_MS must be at least 2x TH_POLL_PERIOD_MS"
#endif
#if (TH_AVG_WINDOW_MS % TH_POLL_PERIOD_MS) != 0u
#error "TH_AVG_WINDOW_MS must be an integer multiple of TH_POLL_PERIOD_MS"
#endif

/* ---------------- 数值合法性门限（×10 定点，换传感器改这里） ----------------
 * ★ 链路正常 ≠ 数据可信：RS485 受干扰时 CRC 也可能碰巧撞对，
 *   从站自身故障时还会回 0xFFFF（65535）。这些值一旦进了累加器，
 *   30 个样本里只要有 1 个坏值，这一分钟的均值就废了。 */
#define TH_HUMI_MAX 1000 /* 100.0 %RH */
#define TH_TEMP_MIN (-400) /* -40.0 ℃ */
#define TH_TEMP_MAX 800 /*  80.0 ℃ */

/* ---------------- 写卡失败重试 ----------------
 * 第一次 + 重试 2 次。sd_diskio 那边 read/write 是 500ms 超时、ClockDiv=2，
 * FR_DISK_ERR 多半是单次时序抖动，隔 50ms 再来一次基本能过。
 * 原来是"一失败就把累加器清零"，这一分钟的数据直接没了。 */
#define TH_REC_RETRY 2u
#define TH_REC_RETRY_MS 50u

/* ---------------- 失败日志限速 ----------------
 * 原来每 2 秒打一行，传感器掉线一整夜 = 4 万多行串口输出，
 * USART1 是阻塞发送，白白拖慢采集。改成每 30 次打一行。 */
#define TH_FAIL_LOG_EVERY 30u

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
    TickType_t win_start; /* 本分钟窗口的起点 */
    uint16_t regs[2];
    int16_t t_raw;
    int ret; // 读取结果

    /* 一分钟均值累积（都是 ×10 定点整数，不用浮点，省 FPU 开销也更准）。
     * 上限核算：温度 30×800、湿度 30×1000，int32 余量极大，不会溢出。 */
    int32_t sum_t = 0;  /* 温度 ×10 累加 */
    int32_t sum_h = 0;  /* 湿度 ×10 累加 */
    uint16_t n_avg = 0; /* 本窗口内的有效样本数 */
    uint16_t n_bad = 0; /* 本窗口内被门限丢掉的不合理帧数 */
    uint32_t fail_cnt = 0u; /* 连续读失败次数，只给日志限速用（用 32 位，
                             * 掉线一整周也不会把计数器用回 0） */

    (void)pvParameters;

    /* ★ 这里不要再调 SD_Init()：本任务启动时（t≈0）卡还没 f_mount，
     *   f_stat 只会返回 FR_NOT_READY，表头永远写不上。
     *   表头的校验/重建已移到 task1 里，f_mount 成功之后立刻做（见 FreeRTOS_main.c）。
     *   本任务只负责采数据、算分钟平均、往已就绪的文件里追加。 */

    xLastWakeTime = xTaskGetTickCount();
    win_start = xLastWakeTime;
    printf("[TH] start, poll=%u ms, window=%u ms, %u samples/window\r\n",
           (unsigned)TH_POLL_PERIOD_MS, (unsigned)TH_AVG_WINDOW_MS,
           (unsigned)(TH_AVG_WINDOW_MS / TH_POLL_PERIOD_MS));

    while (1)
    {
        /* 从湿度寄存器起连读 2 个（湿度 + 温度相邻） */
        ret = Modbus_ReadHoldingRegs(TH_SLAVE_ADDR, TH_REG_HUMI, 2, regs);

        if (ret == MB_OK)
        {
            t_raw = (int16_t)regs[1]; /* 负温是 16 位补码 */

            /* ---------- 先判物理量是否合理，再决定要不要进均值 ----------
             * ★ 湿度必须用原始 uint16 的 regs[0] 判，不能先转 int16：
             *   从站回 0xFFFF 时按 int16 解释是 -1，-1 <= 1000 照样通过门限，
             *   -0.1 %RH 就被当成有效值吃进均值了。用无符号判，65535 直接挡掉。 */
            if ((regs[0] <= TH_HUMI_MAX) &&
                (t_raw >= TH_TEMP_MIN) && (t_raw <= TH_TEMP_MAX))
            {
                taskENTER_CRITICAL();
                s_th.Humi_x10 = (int16_t)regs[0]; /* 已保证 ≤1000，不会溢出 */
                s_th.Temp_x10 = t_raw;
                s_th.valid = 1u;
                s_th.count++;
                taskEXIT_CRITICAL();

                /* 先攒着，不写卡 —— 等这一分钟走完再算平均落盘 */
                sum_t += (int32_t)t_raw;
                sum_h += (int32_t)regs[0];
                n_avg++;
                fail_cnt = 0; /* 读到好数据，失败计数归零 */
            }
            else
            {
                /* 链路通、但数值不合理（0xFFFF / 0x7FFF 这类无效标志）：
                 * 不进均值、也不更新 s_th —— 屏幕上继续显示上一次的有效值，
                 * 比闪一个 6553.5 %RH 要诚实。 */
                n_bad++;
            }
        }
        else
        {
            /* ★ 日志限速：只在第 1 次和每 30 次打一行。
             *   传感器掉线是"持续性故障"，不需要每 2 秒播报一次。 */
            if ((fail_cnt % TH_FAIL_LOG_EVERY) == 0u)
            {
                printf("[TH] read fail, ret=%d (cont=%u)\r\n",
                       ret, (unsigned)fail_cnt);
            }
            fail_cnt++; /* uint32：照 2 秒一次算，连掉 272 年才回绕 */

            taskENTER_CRITICAL();
            s_th.valid = 0u;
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
                    TH_Value_t avg;
                    uint8_t ok = 0u;
                    uint8_t i;

                    avg.Temp_x10 = th_div_round(sum_t, n_avg);
                    avg.Humi_x10 = th_div_round(sum_h, n_avg);
                    avg.valid = 1u;
                    avg.count = s_th.count;

                    /* 写卡 + 重试。注意重试用的是 vTaskDelay，
                     * 它不会污染 xLastWakeTime：下面的 xTaskDelayUntil
                     * 发现唤醒时刻已过会立刻返回，不累积延迟。 */
                    for (i = 0u; i <= TH_REC_RETRY; i++)
                    {
                        if (DataRecord(&avg) == MSD_OK)
                        {
                            ok = 1u;
                            break;
                        }
                        if (i < TH_REC_RETRY)
                            vTaskDelay(pdMS_TO_TICKS(TH_REC_RETRY_MS));
                    }

                    /* 这张图的原始数据：不管卡写没写成功，这一分钟的均值
                     * 都推给 UI 历史环。卡写失败时曲线还能正常更新，
                     * 只是这条记录重启后不会从 record.txt 补回来。 */
                    SD_HistoryPush(avg.Temp_x10, avg.Humi_x10);

                    if (ok)
                    {
                        /* 日志也按 SD_Record 的规则拼：符号单独带，
                         * 否则 -0.5℃ 会显示成 "0.5"（卡里是对的，日志骗人） */
                        printf("[TH] rec %s%d.%d C, %d.%d %%RH (n=%u)\r\n",
                               (avg.Temp_x10 < 0) ? "-" : "",
                               abs(avg.Temp_x10) / 10, abs(avg.Temp_x10 % 10),
                               avg.Humi_x10 / 10, avg.Humi_x10 % 10,
                               (unsigned)n_avg);
                        if (n_bad > 0u)
                        {
                            /* 单独一行，不塞进上面的格式串：
                             * 用 "%s%u" 拼条件字段，n_bad==0 时会多输出一个 0 */
                            printf("[TH]   %u unreasonable frame(s) dropped\r\n",
                                   (unsigned)n_bad);
                        }
                    }
                    else
                    {
                        printf("[TH] record FAIL x%u, this minute dropped\r\n",
                               (unsigned)(TH_REC_RETRY + 1u));
                    }
                }
                else
                {
                    /* 整分钟一个有效样本都没有（传感器掉线 / 全是不合理值）： 
                     * 不写脏数据，也不写 "--" 占行 */
                    printf("[TH] window empty (bad=%u), skip\r\n", (unsigned)n_bad);
                }

                sum_t = 0;
                sum_h = 0;
                n_avg = 0;
                n_bad = 0;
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
