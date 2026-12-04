/* ESP_AT.c —— ESP-AT 的串口驱动与 AT 指令收发
 *
 * 这一层只关心"字节怎么进出 UART3"，不认识 WiFi、透传、OTA：
 *   · DMA + IDLE 中断接收，两级环冲（DMA 原始 → 消费环冲）
 *   · 按行拼装（AT 应答是文本），超时保留半行
 *   · 发送加锁（多个任务共用一个串口）
 *   · AT 指令的「发送 → 等 OK/ERROR」封装
 *   · TFT 串口助手的显示通道
 *
 * 注意：ESP_ReadRaw / ESP_GetByte / esp_set_baud 不是给 APP 层用的，
 * 之所以公开，是因为 ESP_LINK.c 要跨文件调用。
 */
#include "Communication/ESP_AT.h"
#include "Communication/ESP_NET_STATE.h"
#include "Communication/ESP_LINK.h" /* esp_handle_mqtt_msg：MQTT 下行命令解析 */
#include "main.h"
#include "usart.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdio.h>
#include <string.h>
#include <ESP_NET_STATE.h>

#define ESP_RING_SIZE 4096u
#define ESP_RING_MASK (ESP_RING_SIZE - 1u)

#define ESP_UI_RING_SIZE 512u
#define ESP_UI_RING_MASK (ESP_UI_RING_SIZE - 1u)

static StaticSemaphore_t s_at_mux_buf;
static SemaphoreHandle_t s_at_mux = NULL;

/* ---------- 接收：DMA 原始缓冲 → 消费环冲 ---------- */
static uint8_t esp_dma[ESP_RX_SIZE];
static uint16_t esp_last;
static uint8_t esp_ring[ESP_RING_SIZE];
static volatile uint16_t esp_head;
static volatile uint16_t esp_tail;

/* ---------- 行拼装：超时要把半行留到下次 ---------- */
static char s_line[128];
static uint16_t s_line_len;

/* ---------- 发送互斥 + 上行封锁 ---------- */
static StaticSemaphore_t esp_tx_mutex_buf;
static SemaphoreHandle_t esp_tx_mutex = NULL;
static volatile uint8_t s_block_tx;

/* ---------- TFT 串口助手的显示环冲 ---------- */
static uint8_t esp_ui_ring[ESP_UI_RING_SIZE];
static volatile uint16_t esp_ui_head;
static volatile uint16_t esp_ui_tail;

/* ---------- 主动上报（URC）前缀表 ---------- */
static const char *k_urc[] = {
    "WIFI CONNECTED",
    "WIFI GOT IP",
    "WIFI DISCONNECT",
    "ready",
    "+IPD,",
    "+MQTTCONNECTED:",
    "+MQTTDISCONNECTED:",
    "+MQTTSUBRECV:",
    "busy p...",
    "CLOSED",
    "CONNECT",
};

void esp_at_block_tx(uint8_t on)
{
    s_block_tx = on ? 1u : 0u;
}
//
// @简介：把字符串 s 写入 UI 显示环冲，最多 n 个字节
//
static void esp_ui_put(const char *s, uint16_t n)
{
    uint16_t i;
    uint16_t used;

    if (s == NULL || n == 0u)
        return;

    taskENTER_CRITICAL();
    used = (uint16_t)(esp_ui_head - esp_ui_tail);
    if ((uint16_t)(used + n) > ESP_UI_RING_SIZE)
    {
        /* 挤掉最旧的 (used + n - SIZE) 个字节 */
        esp_ui_tail += (uint16_t)(used + n - ESP_UI_RING_SIZE);
    }
    for (i = 0; i < n; i++)
    {
        esp_ui_ring[esp_ui_head & ESP_UI_RING_MASK] = (uint8_t)s[i];
        esp_ui_head++;
    }
    taskEXIT_CRITICAL();
}

//
// @简介：把一条发出的内容回显成 "> xxx\r\n"（串口助手惯例）
// @param s 要回显的字符串
// @param n 字符串长度
//
static void esp_ui_echo_tx(const char *s, uint16_t n)
{
    esp_ui_put("> ", 2u);
    esp_ui_put(s, n);
    if (n == 0u || s[n - 1u] != '\n')
        esp_ui_put("\r\n", 2u);
}

//
// @简介：从 UI 显示环冲取走最多 max 个字节，返回实际取走的字节数
// @param dst 目标缓冲区
// @param max 最大取走字节数
// @return 实际取走的字节数
//
uint16_t ESP_UiTake(char *dst, uint16_t max)
{
    uint16_t n = 0;

    if (dst == NULL || max == 0u)
        return 0u;

    while (n < max && esp_ui_head != esp_ui_tail)
    {
        dst[n++] = (char)esp_ui_ring[esp_ui_tail & ESP_UI_RING_MASK];
        esp_ui_tail++;
    }
    return n;
}

/* 发送互斥：ESP12S_Task 的 AT 心跳和用户点 Send 可能撞上，
 * HAL_UART_Transmit 是阻塞轮询，同时进会把字节交错成乱码。 */

//
// @简介：获取发送互斥量，阻塞等待直到获取到
//
void esp_tx_lock(void)
{
    if (esp_tx_mutex != NULL)
        xSemaphoreTake(esp_tx_mutex, portMAX_DELAY);
}

//
// @简介：释放发送互斥量
//
void esp_tx_unlock(void)
{
    if (esp_tx_mutex != NULL)
        xSemaphoreGive(esp_tx_mutex);
}

//
// @brief 初始化 ESP12S 接收 DMA + IDLE 中断
// @param 无
// @return 无
//
/* PB11 (ESP12F_RST) 的初始化。
 *
 * ★ CubeMX 里根本没配这个脚 —— gpio.c 里搜不到 GPIO_PIN_11，
 *   所以之前 esp_hard_reset() 里的 HAL_GPIO_WritePin 一直是**空操作**：
 *   引脚停在复位后的浮空输入态，根本拉不动模块的 RST。
 *
 * 放在这里自己配，不依赖 CubeMX：
 *   · 改 .ioc 或重新 Generate 不会把它冲掉
 *   · ESP_Init() 可能被任务和 esp_hard_reset() 两处调用，重复配一次 IO 无害
 */
static void esp_rst_pin_init(void)
{
    GPIO_InitTypeDef g = {0};

    __HAL_RCC_GPIOB_CLK_ENABLE();

    g.Pin = ESP12F_RST_Pin;
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(ESP12F_RST_GPIO_Port, &g);

    /* 默认释放（高电平），模块正常跑 */
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_SET);
}

void ESP_Init(void)
{
    esp_rst_pin_init(); /* 先把 RST 脚配好，否则后面拉它没用 */
    esp_last = 0;

    /* 发送互斥量：只需要创建一次 */
    if (esp_tx_mutex == NULL)
        esp_tx_mutex = xSemaphoreCreateMutexStatic(&esp_tx_mutex_buf);
    if (s_at_mux == NULL)
        s_at_mux = xSemaphoreCreateMutexStatic(&s_at_mux_buf);

    HAL_UART_Receive_DMA(&huart3, esp_dma, ESP_RX_SIZE);
    __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE); /* 少这句永远收不到事件 */
}

//
// @brief ESP12S 空闲中断服务函数
// @param 无
// @return 无
//
void ESP_IdleIsr(void)
{
    if (__HAL_UART_GET_FLAG(&huart3, UART_FLAG_IDLE))
    {
        __HAL_UART_CLEAR_IDLEFLAG(&huart3); // 清除空闲标志位

        uint16_t pos = ESP_RX_SIZE - (uint16_t)__HAL_DMA_GET_COUNTER(huart3.hdmarx); // 当前接收位置
        uint16_t n = (pos - esp_last) & ESP_RX_MASK;                                 // 新数据长度

        if (n)
        {
            /* 无脑搬 n 个字节，再把 tail 顶上来 —— 满的时候【丢旧】不丢新。
             * 丢新会让上位机看到"发出去没反应"，像卡死；
             * 丢旧只是数据缺口，OTA 的块级 CRC16 能明确发现并重传，
             * 比静默卡住好诊断得多。 */
            for (uint16_t i = 0; i < n; i++)
            {
                esp_ring[esp_head & ESP_RING_MASK] = esp_dma[(esp_last + i) & ESP_RX_MASK];
                esp_head++;
            }

            /* 覆盖后有效量超过一圈，把 tail 顶到只剩一圈 */
            if ((uint16_t)(esp_head - esp_tail) > ESP_RING_SIZE)
                esp_tail = (uint16_t)(esp_head - ESP_RING_SIZE);

            esp_last = pos & ESP_RX_MASK; /* ★ 不管丢没丢，这一句必须执行 */
        }
    }
}

//
// @brief 读取原始数据
// @param dst 目标缓冲区
// @param max 最大读取长度
// @return 读取到的长度
//
uint16_t ESP_ReadRaw(uint8_t *dst, uint16_t max)
{
    uint16_t n = 0;
    while (n < max && esp_head != esp_tail)
    {
        dst[n++] = esp_ring[esp_tail & ESP_RING_MASK];
        esp_tail++;
    }
    return n;
}

//
// @简介：从环冲取走 1 字节，返回取走的字节
// @param b 目标字节指针
// @return 取走的字节
//
uint8_t ESP_GetByte(uint8_t *b)
{
    if (esp_head == esp_tail)
        return 0;
    *b = esp_ring[esp_tail & ESP_RING_MASK];
    esp_tail++;
    return 1;
}

/* 行拼装缓冲：必须是静态的。
 * 超时时半行要保留到下次调用，否则被丢弃后，下一轮会把两条不相干的内容拼成一行
 * （现象：ESP 启动横幅的 "####" 和第一条 "AT" 粘在一起）。 */
static char s_line[128];
static uint16_t s_line_len;

//
// @brief 从环形缓冲取一整行（去掉行尾 \r）
// @param out 输出缓冲
// @param max 输出缓冲大小
// @param timeout_ms 超时时间
// @return 1 = 取到完整一行；0 = 超时（半行保留，下次继续拼）
//
uint8_t ESP_ReadLine(char *out, uint16_t max, uint32_t timeout_ms)
{
    uint32_t t0 = HAL_GetTick();
    uint8_t c;
    uint16_t k;

    if (out == NULL || max == 0)
        return 0;

    while ((HAL_GetTick() - t0) < timeout_ms)
    {
        if (!ESP_GetByte(&c))
        {
            vTaskDelay(pdMS_TO_TICKS(1)); /* 让出 CPU */
            continue;
        }

        if (c == '\n')
        {
            if (s_line_len > 0 && s_line[s_line_len - 1] == '\r')
                s_line_len--; /* ★ 去掉 \r */

            s_line[s_line_len] = '\0';

            /* 镜像到 UI 显示通道：这是 TFT 上 receive 区的数据来源。
             * 只镜像完整行，半行不显示 —— 否则会看到半截被拆开的 URC。 */
            esp_ui_put(s_line, s_line_len);
            esp_ui_put("\r\n", 2u);

            /* ★ 链路状态就地更新：所有 URC 每一行都要经过这里，是唯一的必经之路。
             * 只靠主循环里 ESP_ConnectWifi() 的返回值判断不够 —— 连上之后再掉线，
             * 主循环并不知道（它只在 !g_net.wifi_ok 时才去重连），
             * 现象就是状态栏一直显示"已连接"，其实早就断了。 */
            if (strncmp(s_line, "WIFI GOT IP", 11u) == 0)
            {
                g_net.wifi_ok = 1u;
                g_net.wifi_trying = 0u;
            }
            else if (strncmp(s_line, "WIFI DISCONNECT", 15u) == 0)
            {
                g_net.wifi_ok = 0u;
                g_net.tcp_ok = 0u;   /* WiFi 断了，TCP 一定跟着断 */
                g_net.cmd_link = 0u; /* 命令链路同理，主循环会重建 */
                g_net.mqtt_ok = 0u;  /* ★ MQTT 会话挂在 WiFi 上，同样要归零 */
                g_net.wifi_trying = 0u;
            }
            else if (strncmp(s_line, "+MQTTCONNECTED:", 15u) == 0)
                g_net.mqtt_ok = 1u;
            else if (strncmp(s_line, "+MQTTDISCONNECTED:", 18u) == 0)
                g_net.mqtt_ok = 0u;

            k = (uint16_t)(max - 1);
            if (s_line_len < k)
                k = s_line_len;
            memcpy(out, s_line, k);
            out[k] = '\0';

            s_line_len = 0; /* 只有完整一行才清零 */
            return 1;
        }

        if (s_line_len < sizeof(s_line) - 1)
            s_line[s_line_len++] = (char)c;
        else
            s_line_len = 0; /* 超长：整行丢弃，防止缓冲溢出 */
    }

    return 0; /* ★ 超时不清零，半行留给下次 */
}

//
// @简介：发送一行（自动补 CR LF）
// @param cmd 匇令字符串
// @return 无
//
void ESP_SendLine(const char *cmd)
{
    char buf[320]; /* 拼装缓冲：cmd + "\r\n" 放在这里一并发 */
    uint16_t n;

    if (cmd == NULL || s_block_tx)
        return;

    n = (uint16_t)strlen(cmd);

    /* ① 截断保护：buf 至少要留 2 字节给 \r\n，留 1 字节给结束符，
     *    防止超长指令把缓冲写爆 */
    if (n > sizeof(buf) - 3)
        n = sizeof(buf) - 3;
    memcpy(buf, cmd, n); // 复制指令到缓冲区

    /* ② 拼上 AT 指令的行结尾 CRLF（ESP 按 \r\n 判定指令结束） */
    buf[n++] = '\r';
    buf[n++] = '\n'; // 补尾行符

    /* 回显到 TFT 串口助手 —— 用的是原始 cmd 全长，不受上面 128 截断影响 */
    esp_ui_echo_tx(cmd, (uint16_t)strlen(cmd));

    /* ③ 整行加锁一次发出：防止与 ESP12S_Task 的 AT 心跳并发把字节交错成乱码。
     *    HAL_UART_Transmit 是阻塞轮询，100ms 内发不完会返回超时。 */
    esp_tx_lock();
    HAL_UART_Transmit(&huart3, (uint8_t *)buf, n, 100); // 发送指令
    esp_tx_unlock();
}

//
// @简介：裸发送，后缀由用户点 "\r\n" 自己加
// @param data 要发送的字节数据
// @param len 数据长度
// @return 无
//
void ESP_SendRaw(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0u)
        return;

    /* 退出透传的静默窗：TFT 上点一次 Send 就会打碎 +++ 的前置静默。
     * 不拦这里的话，现象是"不点 Send 能退出，点过就退不出来"。 */
    if (s_block_tx)
        return;

    esp_ui_echo_tx((const char *)data, len); /* 末尾不是 \n 时自动补换行，防止两行粘连 */

    esp_tx_lock();
    HAL_UART_Transmit(&huart3, (uint8_t *)data, len, 200);
    esp_tx_unlock();
}

/* 丢弃环冲里所有未读字节，并把半行也清掉。
 * 用在：上电等完 ready 之后（清掉启动横幅残留）、波特率切换之后、断线重连之前。 */
void ESP_Flush(void)
{
    esp_tail = esp_head;
    s_line_len = 0;
}

/* ============================================================
 * 波特率协商
 * ------------------------------------------------------------
 * 为什么不在 CubeMX / usart.c 里直接配成 460800：
 *   ESP 的 AT+UART_CUR 是「临时」设置，ESP 一旦断电或复位，
 *   波特率会自动回到 115200。而 STM32 的上电初始值是写死的，
 *   如果一上来就是 460800，两边永远握不上手 ——
 *   而且不会有任何报错，只表现为「AT 一直超时」。
 *
 * 所以：usart.c 保持 115200 作为起点，运行时协商提速。
 *       这样 ESP 无论怎么复位，下一次初始化都能自己救回来。
 * ============================================================ */

//
// @brief 切换 USART3 波特率
// @note  只改 BRR 寄存器，不动 GPIO 和 DMA —— DMA 继续跑，环冲不断流。
// @param baud 目标波特率
// @return 无
//
void esp_set_baud(uint32_t baud)
{
    __HAL_UART_DISABLE(&huart3); /* 先停 UART，避免切换瞬间发出半个字节 */
    huart3.Init.BaudRate = baud;
    huart3.Instance->BRR = UART_BRR_SAMPLING16(HAL_RCC_GetPCLK1Freq(), baud);
    __HAL_UART_ENABLE(&huart3);

    ESP_Flush(); /* 切换瞬间线上可能有乱码残留，清掉 */
}

//
// @brief 尝试把 ESP 提速到 460800，失败自动回退到 115200
// @param 无
// @return 1 = 已在 460800 运行；0 = 仍是 115200
//
uint8_t ESP_TryHighBaud(void)
{
    /* ① 用当前波特率（115200）发切换指令。
     *    关键：AT+UART_CUR 的 OK 是 ESP 用【旧】波特率回的，
     *    必须等它回完 OK，STM32 才能切 —— 顺序反了两头错位。 */
    if (ESP_Cmd("AT+UART_CUR=460800,8,1,0,0", 2000) != ESP_OK)
    {
        printf("[ESP] UART_CUR failed, stay 115200\r\n");
        return 0;
    }

    vTaskDelay(pdMS_TO_TICKS(50)); /* 等线路电平稳定 */

    /* ② STM32 侧切到 460800 */
    esp_set_baud(ESP_BAUD_HIGH);

    /* ③ 用新波特率验证一次 */
    if (ESP_Cmd("AT", 1000) == ESP_OK)
    {
        printf("[ESP] baud -> 460800 OK\r\n");
        return 1;
    }

    /* ④ 验证失败：退回 115200。
     *    注意：此时 ESP 那边可能已经切到 460800 了，靠这一次回退救不回来，
     *    需要 ESP 复位（或用 AT+RST）才会回到 115200，下一轮初始化会重试。 */
    esp_set_baud(ESP_BAUD_DEFAULT);
    printf("[ESP] 460800 verify failed, back to 115200\r\n");
    return 0;
}

//
// @简介：检查是否是主动上报前缀
// @param line 待检查的字符串
// @return 1 = 是；0 = 否
//
static uint8_t is_urc(const char *line)
{
    for (uint8_t i = 0; i < sizeof(k_urc) / sizeof(k_urc[0]); i++)
        if (strncmp(line, k_urc[i], strlen(k_urc[i])) == 0)
            return 1;
    return 0;
}

//
// @简介：发送指令并等待 OK/ERROR
// @param cmd 匇令字符串
// @param timeout_ms 超时时间，单位毫秒
// @return ESP_OK = 成功；ESP_FAIL = 失败；ESP_TIMEOUT = 超时
//
esp_ret_t ESP_Cmd(const char *cmd, uint32_t timeout_ms)
{
    char line[128];              /* 应答行缓冲 */
    uint32_t t0;                 /* 超时计时起点（tick） */
    esp_ret_t ret = ESP_TIMEOUT; /* 默认：整个窗口都没等到标准应答 */

    /* ★ 独占串口事务：从"发指令"到"拿到应答"整段互斥。
     * 不加锁的话，esp_drain 会把回到环冲里的 OK/ERROR 抢走，
     * 这边就只能等到超时 —— 现象是"模块明明回了，却报 conn fail"。 */
    if (s_at_mux != NULL)
        xSemaphoreTake(s_at_mux, portMAX_DELAY);

    /* ① 发出指令（自动补 CRLF，并回显到 TFT 串口助手） */
    ESP_SendLine(cmd);

    /* ② 在 timeout_ms 窗口内逐行读取应答，直到拿到 OK/ERROR/FAIL */
    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < timeout_ms)
    {
        /* 100ms 内没凑齐一整行：半行被保留在 ESP_ReadLine 内部，
         * 这里让出 CPU 继续等，下一轮接着拼。 */
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }

        if (line[0] == '\0')
            continue; /* 空行：跳过（有些 AT 响应前后会带空行） */

        /* 主动上报前缀（ready、+IPD, 等）：不是本指令的应答，
         * 打印后跳过，不能当成 "unexpected" 打断等待。 */
        if (is_urc(line))
        {
            /* ★ MQTT 下行命令不能当噪音扔掉 —— 它可能在等某条应答的间隙到达。
             * 交给上面那层解析，payload 是 "ota" 就切 OTA 模式。 */
            if (strncmp(line, "+MQTTSUBRECV:", 13u) == 0)
                esp_handle_mqtt_msg(line);
            else
                printf("[URC] %s\r\n", line);
            continue;
        }

        /* 标准应答判定：命中即出循环，无需等满超时。
         * 这里用 break + 统一出口，是为了保证下面的 xSemaphoreGive 一定执行到。 */
        if (strcmp(line, "OK") == 0)
        {
            ret = ESP_OK; /* 正常应答不打印：一天几百条，纯噪音 */
            break;
        }
        if (strcmp(line, "ERROR") == 0)
        {
            printf("<< ERROR\r\n"); /* 失败才留痕 */
            ret = ESP_FAIL;
            break;
        }
        if (strcmp(line, "FAIL") == 0)
        {
            printf("<< FAIL\r\n");
            ret = ESP_FAIL;
            break;
        }

        /* 其余未识别行：调试期全部打印，便于观察异常响应 */
        printf("[RX] %s\r\n", line);
    }

    if (s_at_mux != NULL)
        xSemaphoreGive(s_at_mux);

    return ret;
}

//
// @brief 尝试占用串口事务（非阻塞）
// @return 1 = 拿到了，可以用串口；0 = 有任务正在跑 ESP_Cmd
// @note  专给 esp_drain 用。必须用 0 超时 —— 阻塞等锁会把 ESP 任务卡死。
//
uint8_t ESP_AtTryLock(void)
{
    if (s_at_mux == NULL)
        return 1u; /* 锁还没建（ESP_Init 之前），放行 */
    return (xSemaphoreTake(s_at_mux, 0) == pdTRUE) ? 1u : 0u;
}

void ESP_AtUnlock(void)
{
    if (s_at_mux != NULL)
        xSemaphoreGive(s_at_mux);
}


//
// @brief 阻塞获取串口事务锁（无人持有时立即返回，否则等）
// @note  专为跨多步的 AT 流程准备：AT+MQTTPUBRAW 要"发指令 → 等 '>'
//        → 裸发数据 → 等结果"，这四步之间不能被别的任务插进来发指令，
//        否则字节会错位、应答会被抢走。
//        持锁期间【禁止】再调 ESP_Cmd —— 同一任务重复 take 会自锁。
//
void ESP_AtLock(void)
{
    if (s_at_mux != NULL)
        xSemaphoreTake(s_at_mux, portMAX_DELAY);
}

//
// @简介：等待 ESP 准备好，返回 1 = 已准备；0 = 超时
// @param timeout_ms 超时时间，单位毫秒
// @return 1 = 已准备；0 = 超时
//
uint8_t ESP_WaitReady(uint32_t timeout_ms)
{
    char line[128];
    uint32_t t0 = HAL_GetTick();

    while ((HAL_GetTick() - t0) < timeout_ms)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (strcmp(line, "ready") == 0)
            return 1;
    }
    return 0;
}

//
// @brief 透传态下行通道：原样发送，不补 CRLF、不回显到 TFT
// @param data 要发给 ESP 的字节（ESP 会原封不动塞进 TCP）
// @param len  字节数
// @note  跟 ESP_SendRaw 的区别只有"不回显"——串口助手要看见自己发了什么，
//        业务通道不需要，而且回显会把 2048 字节的 UI 环冲冲掉。
//        退出透传时靠 s_block_tx 封锁（见函数内部第一道判断）
//
void ESP_SendData(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0u)
        return;

    /* 退出透传的静默窗：一个字节上行都会让 +++ 失效 */
    if (s_block_tx)
        return;

    esp_tx_lock();
    HAL_UART_Transmit(&huart3, (uint8_t *)data, len, 200);
    esp_tx_unlock();
}
