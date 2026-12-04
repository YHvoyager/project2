/* ESP12S.c —— ESP-12S 模块的门面：任务与对外接口
 *
 * 这里只剩两件事：
 *   1. ESP12S_Task —— 上电初始化 + 链路状态机（调度谁去干活）
 *   2. 串口助手的收与发（ESP_PostLine / esp_drain）
 *
 * 具体怎么发 AT 看 ESP_AT.c；WiFi / 透传 / OTA 怎么切看 ESP_LINK.c；
 * 对时看 ESP_SNTP.c。这个文件不应该再出现任何 AT 指令字符串。
 */
#include "Communication/ESP12S.h"
#include "Communication/ESP_AT.h"
#include "Communication/ESP_LINK.h"
#include "Communication/ESP_SNTP.h"
#include "Communication/ESP_NET_STATE.h"
#include "ESP_OTA/ESP_OTA.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdio.h>
#include <string.h>

#define ESP12S_TASK_STACK    1024
#define ESP12S_TASK_PRIORITY 3

/* 屏幕串口助手投递过来的指令：单槽缓冲。
 * 同一时间只留一条 —— 手动点击发不了那么快，够用且不用建队列。 */
static char     s_cmd_buf[128];
static volatile uint8_t s_cmd_pending;

/* ---- 任务本体：静态创建，所以栈和 TCB 都是数组 ---- */
TaskHandle_t ESP12S_Task_handle;
StackType_t  ESP12S_Task_task_stack[ESP12S_TASK_STACK];
StaticTask_t ESP12S_Task_tcb;

static void ESP12S_Task(void *pv);

/* 全局网络状态的唯一定义处（其余文件通过 ESP_NET_STATE.h 的 extern 访问） */
esp_net_state_t g_net;
//
// @brief  投递一条 AT 指令给 ESP 任务（屏幕串口助手的 Send 按钮走这条）
// @param  line 指令内容，末尾不用带 CRLF
// @return 1 = 已投递；0 = 参数为空
// @note   只做内存拷贝，立刻返回，不碰串口 —— 所以 LVGL 任务里调它不会卡界面。
//         真正的发送 + 必要的"退出透传"都在 ESP 任务里做。
//         加临界区是因为拷贝 128 字节要几十微秒，期间被 ESP 任务切走会拿到半条。
//
uint8_t ESP_PostLine(const char *line)
{
    if (line == NULL || line[0] == '\0')
        return 0u;

    taskENTER_CRITICAL();
    strncpy(s_cmd_buf, line, sizeof(s_cmd_buf) - 1u);
    s_cmd_buf[sizeof(s_cmd_buf) - 1u] = '\0';
    s_cmd_pending = 1u;
    taskEXIT_CRITICAL();

    return 1u;
}


BaseType_t ESP12S_TaskCreate(void)
{
    ESP12S_Task_handle = xTaskCreateStatic(
        (TaskFunction_t)ESP12S_Task,
        (char *)"ESP12S_Task",
        (configSTACK_DEPTH_TYPE)ESP12S_TASK_STACK,
        (void *)NULL,
        (UBaseType_t)ESP12S_TASK_PRIORITY,     // 任务优先级
        (StackType_t *)ESP12S_Task_task_stack, // 任务栈的地址  我们创建的任务栈(数组存储)的地址
        (StaticTask_t *)&ESP12S_Task_tcb);     // 我们创建的tcb的地址

    return (ESP12S_Task_handle != NULL) ? pdPASS : pdFAIL;
}


/* 空闲时持续收。ESP_ReadLine 拿完整行时已自动镜像到 UI，这里只负责"别停读"，
 * 否则手动发的指令若在 ESP_Cmd 的 1 秒窗口外回来，TFT 上就一直不显示。 */
static void esp_drain(uint16_t max_lines)
{
    char line[128]; /* 行缓冲，用于取出并丢弃/打印 */

    /* ★ 有人在跑 ESP_Cmd 就先让路。
     * 两个任务同时调 ESP_ReadLine 会互相抢环冲里的字节，
     * 而且共用 s_line 这个唯一的行拼装缓冲，会把两条内容拼成一条乱码。
     * 非阻塞拿锁：拿不到直接返回，绝不在这里等 —— 那会把 ESP 任务卡死。 */
    if (!ESP_AtTryLock())
        return;

    /* 最多收 max_lines 行，防止某轮把 CPU 全占死 */
    while (max_lines-- > 0u)
    {
        /* ESP_ReadLine 只等 5ms：有整行返回 1；5ms 没整行就收工，
         * 避免在忙碌循环里空转，把时间还给别的任务 */
        if (!ESP_ReadLine(line, sizeof(line), 5))
            break;

        /* 拿到完整行：非空就打印，空行直接丢弃。
         * （ESP_ReadLine 拿完整行时已自动镜像到 TFT UI，这里只是顺带打印） */
        if (line[0] == '\0')
            continue;

        /* ★ 命令链路上 PC 发来的数据：+IPD,5:OTA
         * 必须在打印之前截下来解析，否则它只会被当成普通 URC 刷屏。 */
        if (strncmp(line, "+IPD,", 5u) == 0)
        {
            esp_handle_ipd(line);
            continue;
        }

        /* ★ MQTT 下行命令：+MQTTSUBRECV:0,"stm32/th",3,ota
         * 空闲时收到的消息走这条路（等应答期间收到的那条由 ESP_Cmd 处理）。 */
        if (strncmp(line, "+MQTTSUBRECV:", 13u) == 0)
        {
            esp_handle_mqtt_msg(line);
            continue;
        }

        printf("[RX] %s\r\n", line);
    }

    ESP_AtUnlock(); /* 放锁：一定要在所有出口都执行到（这里只有一个出口） */
}


static void ESP12S_Task(void *pv)
{
    uint8_t   at_ok = 0;    /* 1 = 收到过应答（OK 或 ERROR 都算） */
    uint8_t   at_err = 0;   /* 1 = 应答是 ERROR：链路通，但模块状态不对 */
    esp_ret_t r;

    (void)pv;

    ESP_Init(); /* 启动 DMA + IDLE，此时波特率是 usart.c 里的 115200 */

    /* 先清一下环冲：软复位后 ESP 可能还在往外吐数据，
     * 不清会把残留和第一条 AT 的应答拼成一行。 */
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_Flush();

    /* ================= 第零步：先把模块复位一次 =================
     * 为什么必须有这一步：用 ST-Link 烧录只复位 MCU，ESP 那边的 RST 根本没动 ——
     * 它还挂着上一次的 WiFi 会话和 MQTT 会话，波特率也停在 460800。
     * 两边状态不一致时 broker 会认为旧 client 还在，新连接一来互相踢，
     * 现象就是"刚连上就不稳、发条指令回 ERROR"。
     * 主动拉一次 PB11，让两侧从同一个干净状态起步。
     * 代价：启动多花约 1.5 秒。 */
    esp_hard_reset();
    (void)ESP_WaitReady(5000); /* 等它把启动横幅吐完 */
    ESP_Flush();

    /* ================= 第一步：找模块的波特率 + 判断它是否健康 =================
     *
     * ★ 判"通"的标准是「有没有回话」，不是「回的是不是 OK」。
     *   ESP_TIMEOUT 才是真不通（一个字节都没回来）；
     *   ESP_FAIL（收到 ERROR）说明**模块听懂了这条指令**，只是当前状态拒绝执行 ——
     *   典型就是卡在上一轮的透传态里（TCP 已经断了，它退出半截）。
     *   上一版把 ERROR 也当"不通"处理，于是接着硬复位，
     *   把本来能救的链路又折腾掉一次。
     *
     * 波特率错位的成因：上一轮 ESP_TryHighBaud() 用 AT+UART_CUR 把模块提到 460800，
     * 那是"掉电才恢复"的临时设置；OTA 走 NVIC_SystemReset() 时 ESP 不断电，
     * 而 MCU 重新跑 usart.c 又回到 115200。 */
    r = ESP_Cmd("AT", 1000);

    if (r == ESP_TIMEOUT)
    {
        printf("[ESP] no resp @115200, try 460800\r\n");

        esp_set_baud(ESP_BAUD_HIGH);
        vTaskDelay(pdMS_TO_TICKS(200)); /* 等线路稳定，也让 ESP 那边 RX FIFO 排空 */
        ESP_Flush();                    /* 清掉切换瞬间进 MCU 环冲的乱码 */

        r = ESP_Cmd("AT", 1000);
    }

    /* 不是 OK 就再试一次。
     * 刚切完波特率时，ESP 的 RX FIFO 里可能还卡着上一档速率下发过去的半条指令，
     * 会让第一条 AT 回 ERROR（实测就是这么回事）。隔 100ms 再发一次，
     * 这次的结果才可信 —— 不能拿一次 ERROR 就断定模块坏了。 */
    if (r != ESP_OK)
    {
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_Flush();
        r = ESP_Cmd("AT", 1000);
    }

    if (r != ESP_TIMEOUT)
    {
        at_ok = 1;
        if (r != ESP_OK)
        {
            at_err = 1; /* 收到了 ERROR：能通信，但模块不在正常命令模式 */
            printf("[ESP] link OK but module busy (ERROR), will recover\r\n");
        }
    }

    /* ================= 第二步：模块状态不对 → 主动恢复 ================= */
    if (at_ok && at_err)
    {
        /* 卡在透传态时 AT 和 AT+RST 都会被当 TCP 数据发走，所以先 +++ 退透传。
         * g_net.passthru 此刻是 0，ESP_ExitPassthru 会因为"本来就不在透传"
         * 直接返回，所以先置 1 强制走一遍完整流程。 */
        g_net.passthru = 1u;
        (void)ESP_ExitPassthru();
        g_net.passthru = 0u;

        /* 再硬复位一次，把模块彻底拉回出厂态（115200 + 命令模式）。
         * 这一步不依赖 RST 线：AT+RST 走的是指令通道。 */
        ESP_Flush();
        ESP_SendLine("AT+RST");
        vTaskDelay(pdMS_TO_TICKS(3000)); /* 等它重启完 */
        ESP_Flush();

        esp_set_baud(ESP_BAUD_DEFAULT); /* 重启后一定是 115200 */
        (void)ESP_WaitReady(5000);
        ESP_Flush();

        printf("[ESP] module restarted by AT+RST\r\n");
    }

    /* ================= 第三步：两档都没回话，才动硬的 ================= */
    if (!at_ok)
    {
        /* 走到这里说明真联系不上模块了。硬复位让它重启 ——
         * ESP 重启后波特率一定回到 115200。
         * 前提是 PB11 真的接到了模块的 RST（见 esp_rst_pin_init 的说明）。 */
        printf("[ESP] AT no resp -> hard reset module\r\n");

        esp_set_baud(ESP_BAUD_DEFAULT);
        vTaskDelay(pdMS_TO_TICKS(20));

        HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_RESET);
        vTaskDelay(pdMS_TO_TICKS(100));
        HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_SET);

        /* 5 秒够 bootloader 跑完并吐出启动横幅，横幅由 ESP_WaitReady 边读边丢 */
        if (!ESP_WaitReady(5000))
            printf("[ESP] no ready banner after hard reset\r\n");

        /* 横幅末尾的 "####" 会和第一条 AT 的回显拼成一行，必须清 */
        vTaskDelay(pdMS_TO_TICKS(200));
        ESP_Flush();

        if (ESP_Cmd("AT", 1000) != ESP_OK)
        {
            /* ---- 兜底：RST 线没接 / 接触不良时硬复位是空的，改用 +++ 退透传 ---- */
            printf("[ESP] still no resp, forcing +++ exit\r\n");

            /* g_net.passthru 此刻是 0，ESP_ExitPassthru() 会因为"本来就不在透传"
             * 直接返回成功、什么都不做。先置 1 强制走完整个 +++ 流程。 */
            g_net.passthru = 1u;
            (void)ESP_ExitPassthru();
            g_net.passthru = 0u;

            ESP_Flush();
            printf("[CMD] AT   -> %d (after +++)\r\n", ESP_Cmd("AT", 1000));
        }
    }

    printf("[ESP] init ok, AT mode (send \"OTA\" to upgrade)\r\n");

    ESP_Cmd("ATE0", 1000); /* 关回显，之后日志里只有 ESP 的响应，干净 */

    /* 提速到 460800。失败会自动退回 115200 并打印原因，不影响后续。 */
    ESP_TryHighBaud();

    /* ================= 链路主循环 =================
     * 两条路：
     *   透传态 → 10ms 快循环，只搬数据，不碰 AT
     *   其他   → 30×100ms 慢循环，排空 AT 响应 + 推进链路状态
     *
     * 慢循环为什么要切 30 片：TFT 的串口助手靠 esp_drain 喂数据，
     * 一睡 3 秒会让 receive 区整段空白。 */
    while (1)
    {
        /* ★ 屏幕串口助手投递的指令，优先级最高。
         * 透传态下必须先退出透传：CIPMODE=1 时 ESP 把串口收到的每个字节
         * 原样塞进 TCP，根本不看内容是不是 AT 指令 ——
         * "发了 AT 一点反应都没有"就是这么来的，不是模块坏了。 */
        if (s_cmd_pending)
        {
            char cmd[128];

            taskENTER_CRITICAL();
            memcpy(cmd, s_cmd_buf, sizeof(cmd));
            s_cmd_pending = 0u;
            taskEXIT_CRITICAL();

            /* "OTA" 不是 AT 指令，是模式切换命令：进 OTA 模式 */
            if (strcmp(cmd, "OTA") == 0)
            {
                ESP_RequestOta();
                printf("[NET] OTA requested\r\n");
                continue;
            }

            if (g_net.passthru)
            {
                /* 透传中手动发 AT = 放弃本次 OTA：退透传、断 TCP、回命令模式。
                 * CIPMODE=1 时 ESP 把串口收到的每个字节原样塞进 TCP，
                 * 根本不看内容是不是 AT 指令，所以必须先退出来。 */
                printf("[AT] leaving passthru for cmd\r\n");
                ESP_ExitPassthru(); /* 2.2 秒静默 + +++，在 ESP 任务里阻塞没问题 */
                ESP_Cmd("AT+CIPCLOSE", 2000);
                g_net.tcp_ok   = 0u;
                g_net.ota_mode = 0u;
            }

            /* 丢掉环冲里的残行：否则上一条指令迟到的 "OK"
             * 会被当成这条的应答，看起来像"张冠李戴" */
            ESP_Flush();
            ESP_SendLine(cmd); /* 自动补 CRLF，并回显到 TFT 接收区（不必再打串口） */

            /* 给 ESP 留出开口的时间，紧接着的 esp_drain 才接得到回复 */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (g_net.passthru)
        {
            esp_pump_stream();
            esp_handle_passthru_timeout();
            vTaskDelay(pdMS_TO_TICKS(10)); /* ★ 透传态快节奏 */
            continue;
        }

        for (uint8_t i = 0; i < 30u; i++)
        {
            esp_drain(8);
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        /* 链路推进：WiFi → SNTP 是常态；TCP + 透传只在 OTA 模式才建 */
        if (!g_net.wifi_ok)
        {
            if (ESP_ConnectWifi() == ESP_OK)
            {
                g_net.wifi_ok = 1;
                printf("[NET] wifi ok\r\n");
            }
            else
            {
                printf("[NET] wifi fail, retry\r\n");
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
        }
        /* 上电对时：只在命令模式做（SNTP 要 WiFi；发 AT 不能在透传态）。
         * 失败不阻塞链路，30 秒后再试。OTA 请求来了就先让路。 */
        else if ((g_net.ota_mode == 0u) && (g_net.time_ok == 0u) && (g_net.tcp_ok == 0u) &&
                 ((int32_t)(HAL_GetTick() - g_net.time_next_try) >= 0))
        {
            if (ESP_SyncRtcTime())
            {
                g_net.time_ok = 1u;
                printf("[NET] rtc synced from sntp\r\n");
            }
            else
            {
                g_net.time_next_try = HAL_GetTick() + 30000u;
                printf("[NET] sntp fail, retry in 30s\r\n");
            }
        }
        else if (g_net.ota_mode)
        {
            /* ★ 第一步：等 MQTT 先下线。
             *   MQTT_Task 看到 ota_mode 会自己发 AT+MQTTCLEAN=0 断链，
             *   但它是个独立任务，到达时机不确定 —— 这里主动等它把
             *   g_net.mqtt_ok 清掉，最多等 3 秒。
             *   不等会怎样：MQTT 会话占着 socket，CIPMUX=0 / CIPSTART 直接失败；
             *   而失败后又退避 5 秒，OTA 光在门口就要耗掉十几秒。
             *   串口助手那条路没有 MQTT，mqtt_ok 本来就是 0，立即通过。 */
            if (g_net.mqtt_ok)
            {
                uint8_t waited = 0u;

                printf("[NET] waiting MQTT offline before OTA\r\n");
                while (g_net.mqtt_ok && waited < 30u) /* 30 × 100ms = 3s */
                {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    waited++;
                }
                if (g_net.mqtt_ok)
                    printf("[NET] MQTT still online, go anyway\r\n");
            }

            /* ★ 进透传之前必须先断开命令链路。
             *   CIPMODE=1 只能在"没有连接"时设置；带着一条已建连的 TCP 去改，
             *   直接回 ERROR。而 ERROR 在日志里只有一句 << ERROR，
             *   看起来像"模块坏了"，其实只是顺序错了。 */
            if (g_net.cmd_link)
            {
                printf("[NET] drop cmd link for OTA\r\n");
                ESP_Cmd("AT+CIPCLOSE", 2000);
                g_net.cmd_link = 0u;
                g_net.tcp_ok   = 0u;
            }

            if (!g_net.tcp_ok)
            {
                if (esp_open_tcp() == ESP_OK)
                {
                    g_net.tcp_ok = 1;
                    printf("[NET] link up (OTA)\r\n");
                }
                else
                {
                    printf("[NET] tcp fail\r\n");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                }
            }

            /* ★ 建连成功立刻进透传，不能等下一轮慢循环。
             * CIPMODE=1 是在 CIPSTART【之前】设的，所以从连上那一刻起，
             * ESP 就已经把 TCP 数据当裸字节往串口吐了（没有 +IPD 头）。
             * 如果等下一轮的 3 秒 for 循环，这段时间收到的数据会被
             * esp_drain 当成 AT 响应读走并丢弃 —— 现象是"发了没回"。 */
            if (g_net.tcp_ok && !g_net.passthru)
                ESP_EnterPassthru();
        }
        /* ---- 主动连 PC 的命令链路：已停用 ----
         * 原来这里 CIPSTART 到 192.168.137.1:9000 收 +IPD 指令。
         * 现在命令改走 MQTT（PC 发 "ota" 到 stm32/th，收到 +MQTTSUBRECV 再切模式），
         * 所以这条链路完全没必要：
         *   · CIPMUX/CIPMODE 会和已连上的 MQTT 抢资源，ESP 一直回 busy p...
         *   · 一轮三条指令各等超时，要占串口 12 秒，把 MQTT 的收发全挡住
         * 要做局域网 PC 直连 OTA 时，把 0 改回 1 即可恢复。 */
#if 0
        else if (!g_net.cmd_link)
        {
            if (esp_open_cmd_link() == ESP_OK)
            {
                g_net.cmd_link = 1u;
                printf("[NET] cmd link up, waiting for +IPD\r\n");
            }
            else
            {
                vTaskDelay(pdMS_TO_TICKS(30000));
            }
        }
#endif
    }
}

