#include "Communication/ESP12S.h"
#include "ESP_OTA/ESP_OTA.h"
#include "semphr.h"
#include "rtc.h" /* 网络对时要写 RTC：ESP_SyncRtcTime -> RTC_SetDateTime */

#define ESP_RING_SIZE 4096u
#define ESP_RING_MASK (ESP_RING_SIZE - 1u)

/* UI 显示环冲：给 TFT 上的串口助手用。
 * 生产者有两个（ESP12S_Task 收行、LVGL 任务发 TX 回显），所以写入进临界区；
 * 消费者只有 LVGL 任务。满了挤掉最旧的，不丢新数据。
 * 2026-11-29：2048 → 512。它只是屏幕上的文本镜像，满了挤旧数据完全可接受，
 * 而且 LVGL 每秒取几次，512 足够撑一次刷新。 */
#define ESP_UI_RING_SIZE 512u
#define ESP_UI_RING_MASK (ESP_UI_RING_SIZE - 1u)

#define ESP_WIFI_SSID "XIE_PC"
#define ESP_WIFI_PASS "12345678"

#define ESP_SRV_IP "192.168.137.1" /* Windows 移动热点里 PC 永远是 .1 */
#define ESP_SRV_PORT 9000
#define ESP_HEARTBEAT_TIMEOUT_MS 6000u

static uint8_t esp_ui_ring[ESP_UI_RING_SIZE];
static volatile uint16_t esp_ui_head;  /* 生产者改 */
static volatile uint16_t esp_ui_tail;  /* 消费者改 */
static volatile uint8_t s_in_passthru; // 是否进入透传 1=是 0=否
static volatile uint8_t s_tcp_ok; // 是否建连成功 1=是 0=否
static volatile uint8_t s_wifi_ok; // 热点是否已连上 1=是 0=否
static volatile uint8_t s_wifi_trying; // 正在连热点（CWJAP 已发出、还没结果）1=是 0=否

/* 屏幕串口助手投递过来的指令：单槽缓冲。
 * 同一时间只留一条 —— 手动点击发不了那么快，够用且不用建队列。 */
static char     s_cmd_buf[128];
static volatile uint8_t s_cmd_pending;

/* 屏幕串口助手的"调试窗口"。
 * 发 AT 必须先退出透传，而一退透传 OTA 就收不到帧了。为了不让
 * "调一次串口助手"把 OTA 通道永久关掉，这里给一个超时窗口：
 * 最后一次发指令之后 ESP_DBG_WINDOW_MS 内还可以继续调，
 * 超时就自动 CIPCLOSE + 重建链路 + 回到透传，OTA 恢复常驻待命。
 * 0 = 从没进过调试，不参与超时判断（否则上电就会被误判成"已到期"）。 */
#define ESP_DBG_WINDOW_MS 60000u
static volatile uint32_t s_dbg_until;
static volatile uint8_t s_block_tx;    /* 1 = 封锁上行（退出透传的 +++ 静默窗） */
static volatile uint8_t s_pt_allow = 1; /* 1 = 允许自动进透传；主动退出后清 0 */
static uint16_t s_pt_try;         // 进透传的尝试次数（调不通时看它涨了多少）

/* 网络对时（SNTP）状态：每次上电只成功对一次；失败按 30 秒间隔重试，
 * 且只在 TCP 未建立时重试（进了透传再发 AT 会把数据流搅乱）。 */
static volatile uint8_t s_time_ok;   /* 1 = 本次上电已对过时 */
static uint32_t         s_time_next_try; /* 下一次允许重试的 tick（0 = 立即可试） */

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
static StaticSemaphore_t esp_tx_mutex_buf;
static SemaphoreHandle_t esp_tx_mutex = NULL;

//
// @简介：获取发送互斥量，阻塞等待直到获取到
//
static void esp_tx_lock(void)
{
    if (esp_tx_mutex != NULL)
        xSemaphoreTake(esp_tx_mutex, portMAX_DELAY);
}

//
// @简介：释放发送互斥量
//
static void esp_tx_unlock(void)
{
    if (esp_tx_mutex != NULL)
        xSemaphoreGive(esp_tx_mutex);
}

static uint8_t esp_dma[ESP_RX_SIZE]; /* DMA 直接写的 */
static uint16_t esp_last;            /* 上次从 DMA 搬到环冲的位置 */

static uint8_t esp_ring[ESP_RING_SIZE];
static volatile uint16_t esp_head; /* 只有中断改 */
static volatile uint16_t esp_tail; /* 只有任务改 */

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

    g.Pin   = ESP12F_RST_Pin;
    g.Mode  = GPIO_MODE_OUTPUT_PP;
    g.Pull  = GPIO_PULLUP;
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
// @简介：检查是否有未读数据
// @return 1 = 有；0 = 没有
//
uint8_t ESP_RawPending(void)
{
    return (esp_head != esp_tail) ? 1u : 0u;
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
             * 主循环并不知道（它只在 !s_wifi_ok 时才去重连），
             * 现象就是状态栏一直显示"已连接"，其实早就断了。 */
            if (strncmp(s_line, "WIFI GOT IP", 11u) == 0)
            {
                s_wifi_ok = 1u;
                s_wifi_trying = 0u;
            }
            else if (strncmp(s_line, "WIFI DISCONNECT", 15u) == 0)
            {
                s_wifi_ok = 0u;
                s_tcp_ok = 0u; /* WiFi 断了，TCP 一定跟着断 */
                s_wifi_trying = 0u;
            }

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
    char buf[128]; /* 拼装缓冲：cmd + "\r\n" 放在这里一并发 */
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
#define ESP_BAUD_DEFAULT 115200u
#define ESP_BAUD_HIGH 460800u

//
// @brief 切换 USART3 波特率
// @note  只改 BRR 寄存器，不动 GPIO 和 DMA —— DMA 继续跑，环冲不断流。
// @param baud 目标波特率
// @return 无
//
static void esp_set_baud(uint32_t baud)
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

/* 主动上报前缀表 */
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
    char line[128]; /* 应答行缓冲 */
    uint32_t t0;    /* 超时计时起点（tick） */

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
            continue; // 等待 1ms
        }

        if (line[0] == '\0')
            continue; /* 空行：跳过（有些 AT 响应前后会带空行） */

        /* 主动上报前缀（ready、+IPD, 等）：不是本指令的应答，
         * 打印后跳过，不能当成 "unexpected" 打断等待。 */
        if (is_urc(line))
        {
            printf("[URC] %s\r\n", line);
            continue;
        }

        /* 标准应答判定：命中即返回，无需等满超时 */
        if (strcmp(line, "OK") == 0)
        {
            printf("<< OK\r\n");
            return ESP_OK;
        }
        if (strcmp(line, "ERROR") == 0)
        {
            printf("<< ERROR\r\n");
            return ESP_FAIL;
        }
        if (strcmp(line, "FAIL") == 0)
        {
            printf("<< FAIL\r\n");
            return ESP_FAIL;
        }

        /* 其余未识别行：调试期全部打印，便于观察异常响应 */
        printf("[RX] %s\r\n", line);
    }

    /* ③ 整个窗口期内没等到任何标准应答 */
    return ESP_TIMEOUT;
}

//
// @简介：等待 ESP 准备好，返回 1 = 已准备；0 = 超时
// @param timeout_ms 超时时间，单位毫秒
// @return 1 = 已准备；0 = 超时
//
static uint8_t ESP_WaitReady(uint32_t timeout_ms)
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

uint8_t ESP_EnterPassthru(void)
{
    uint32_t t0;
    uint8_t c = 0;
    uint8_t ok = 0;
    uint8_t b;

    // 1.清理环冲
    ESP_Flush();

    // 2.发送指令
    ESP_SendLine("AT+CIPSEND");

    // 3.等待应答
    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < 3000)
    {
        if (!ESP_GetByte(&c))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (c == '>')
        {
            ok = 1;
            break;
        }
    }
    s_in_passthru = ok;
    if (ok)
        ESP_OTA_Init();   /* 复位拆帧状态，避免上一轮的半帧残留 */

    /* 诊断：成功/失败都留痕。
     * 失败时把 ESP 剩下的回话按 HEX 打出来 —— 否则"没进透传"这件事
     * 在日志里完全不可见，只能靠猜。 */
    s_pt_try++;
    if (ok)
    {
        printf("[PT] try %u -> entered\r\n", s_pt_try);
    }
    else
    {
        printf("[PT] try %u -> no prompt, resp:", s_pt_try);
        while (ESP_GetByte(&b))
            printf(" %02X", b);
        printf("\r\n");
    }

    return ok;
}

uint8_t ESP_ExitPassthru(void)
{
    char     line[32];
    uint32_t t0;
    uint8_t  ok = 0;
    uint8_t  b;

    if (!s_in_passthru)
        return 1;                      /* 本来就不在透传里 */

    /* ① 封锁上行，等 1.1 秒静默 */
    s_block_tx = 1;

    /* 清掉软件缓冲和行拼装残留。
     * ESP_Flush 只动内存不动串口，不会破坏静默。
     * 不清的话，之前某个 URC 的半行会和新读到的 OK 拼成一行，
     * strcmp(line, "OK") 永远不成立 —— 现象就是"ESP 明明回了 OK，
     * 但函数判失败"。 */
    ESP_Flush();

    vTaskDelay(pdMS_TO_TICKS(1100));

    /* ② 发 +++ —— 三个裸字节，绕过 ESP_SendData */
    esp_tx_lock();
    /* 打印返回值：HAL_OK(0)= 真的发完了；HAL_TIMEOUT(3)/HAL_ERROR(1) = 没发出去 */
    printf("[PT] +++ st=%d\r\n",
           (int)HAL_UART_Transmit(&huart3, (uint8_t *)"+++", 3, 100));
    esp_tx_unlock();

    /* ③ 再静默 1.1 秒，让 ESP 判完 */
    vTaskDelay(pdMS_TO_TICKS(1100));

    s_block_tx = 0;

    /* ④ 等 OK。给 3 秒而不是 1.5 秒 ——
     *    实测这个固件版本的退出确认会比"1 秒静默"晚不少，
     *    1.5 秒的窗口会漏掉。 */
    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < 3000)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (strcmp(line, "OK") == 0) { ok = 1; break; }
    }

    /* ★ 兜底判定：+++ 的那个 OK 有时会迟到或被吞掉。
     *   用一条 AT 探一下——回 OK 就说明 ESP 已经是命令模式了，
     *   功能上等价于"退出成功"，不能因为没抓到那个 OK 就判失败。
     *   （实测：resp 为空但 probe AT 回 OK，就是这种情况。） */
    if (!ok)
    {
        if (ESP_Cmd("AT", 1500) == ESP_OK)
        {
            printf("[PT] +++ ack missing, AT probe ok\r\n");
            ok = 1;
        }
    }

    if (ok)
    {
        s_in_passthru = 0;
        s_pt_allow    = 0;
        ESP_OTA_Abort(); // 退出 OTA 状态

        /* ★ +++ 只退透传、【不断 TCP】。CIPMODE 还是 1，
         *   不显式关掉的话，下次 CIPSEND 的行为会不对。 */
        ESP_Cmd("AT+CIPMODE=0", 2000);
        printf("[PT] exited\r\n");
    }
    else
    {
        /* 走到这里说明连 AT 都没响应 —— ESP 真的还卡在透传态。 */
        printf("[PT] exit failed, resp:");
        while (ESP_GetByte(&b))
            printf(" %02X", b);
        printf("\r\n");
        printf("[PT] probe AT -> %d\r\n", ESP_Cmd("AT", 1000));
    }

    return ok;
}

//
// @brief  OTA 收尾：复位 MCU 之前把 ESP 拉回干净状态
// @note   全程尽力而为，任何一步失败都继续往下走 —— MCU 该复位还是要复位，
//         不能因为模块没理你就卡在升级流程里出不来。
//
void ESP_EnsureCleanForReboot(void)
{
    printf("[OTA] clean ESP before reboot\r\n");

    /* ① 先退出透传。
     *    CIPMODE=1 时串口上的 "AT+RST" 会被当成 TCP 数据转发给服务器，
     *    ESP 根本不解析 —— 这一步不能省。 */
    if (s_in_passthru)
    {
        if (!ESP_ExitPassthru())
            printf("[OTA] leave passthru failed, try AT+RST anyway\r\n");
    }

    /* ② 软复位模块：重启后波特率回到 115200、模式回到命令态。
     *    不等 OK —— 它收到 RST 立刻重启，那之后不会再有回应。 */
    ESP_SendLine("AT+RST");
    vTaskDelay(pdMS_TO_TICKS(300));

    /* ③ 硬复位兜底。只有 PB11 真的接到模块 RST 时这一步才有效，
     *    没接也没关系，② 的 AT+RST 通常已经够了。 */
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_RESET);
    vTaskDelay(pdMS_TO_TICKS(100));
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_SET);
    vTaskDelay(pdMS_TO_TICKS(100));

    printf("[OTA] ESP reset, MCU reboot next\r\n");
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

//
// @简介：把字节从环冲搬出来，交给别人处理
//
static void esp_pump_stream(void)
{
    uint8_t buf[256];
    uint16_t n;
    uint8_t i;

    for (i = 0; i < 8; i++)
    {
        n = ESP_ReadRaw(buf, sizeof(buf));
        if (n == 0u)
            break;

        /* 设备端收到心跳后会立即回 ACK。上位机每 2 秒发送一次，
         * 超过 6 秒未收到心跳时，说明 TCP 连接已经失效。 */
        /* 先喂完整数据，再由任务循环检查超时，避免在拆帧过程中重置状态。 */

        /* 现在还没有 OTA：先回环，收到什么发回去 */
        /* 交给 OTA 拆帧：合法帧（AA 55 ...）→ 收货/写 W25/回 ACK，
         * 非帧字节直接丢弃。必须走字节流，不能用 ESP_ReadLine。 */
        ESP_OTA_Feed(buf, n);
    }
}

static void esp_hard_reset(void)
{
    printf("[NET] ESP hard reset\r\n");
    s_block_tx = 1u;
    HAL_UART_DMAStop(&huart3);
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_RESET);
    vTaskDelay(pdMS_TO_TICKS(100));
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_SET);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_set_baud(ESP_BAUD_DEFAULT);
    s_block_tx = 0u;
    ESP_Init();
    ESP_Flush();
}

static void esp_handle_passthru_timeout(void)
{
    if (!ESP_OTA_HeartbeatExpired(HAL_GetTick(), ESP_HEARTBEAT_TIMEOUT_MS))
        return;

    printf("[NET] heartbeat timeout, reconnect\r\n");
    ESP_OTA_Abort();

    if (ESP_ExitPassthru())
    {
        ESP_Cmd("AT+CIPCLOSE", 2000);
    }
    else
    {
        esp_hard_reset();
        s_wifi_ok = 0u;
    }

    s_in_passthru = 0u;
    s_tcp_ok = 0u;
    s_pt_allow = 1u;
    s_dbg_until = 0u; /* 链路已经重置，串口助手的调试窗口一并作废 */
    printf("[NET] link reset, retry network\r\n");
}

//
// @brief 接入热点并拿到 IP（STA 模式）
// @return ESP_OK / ESP_FAIL
// @note  CWMODE 必须先于 CWJAP：ESP 出厂默认 AP 模式，AP 下 CWJAP 直接回 ERROR，
//        而且只回 "ERROR"，看不出是模式问题。
//
esp_ret_t ESP_ConnectWifi(void)
{
    char cmd[128]; // 指令缓冲区

    ESP_Flush();        // 清理环冲
    s_wifi_trying = 1u; // 告诉状态栏"正在连"，图标显示橙色

    // 2.切换STA
    if (ESP_Cmd("AT+CWMODE=1", 3000) != ESP_OK)
    {
        printf("[ESP] CWMODE=1 failed\r\n");
        s_wifi_trying = 0u;
        return ESP_FAIL;
    }

    // 3.接入热点
    snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", ESP_WIFI_SSID, ESP_WIFI_PASS);
    if (ESP_Cmd(cmd, 20000) != ESP_OK)
    {
        printf("[ESP] CWJAP failed\r\n");
        s_wifi_trying = 0u;
        return ESP_FAIL;
    }

    /* ④ 查 IP，只打印不判断 */
    ESP_Cmd("AT+CIPSTA?", 2000);

    /* 走到这里说明 CWJAP 回了 OK。正常情况下 "WIFI GOT IP" 那行 URC
     * 已经在 ESP_ReadLine 里把 s_wifi_ok 置 1 了，这里再置一次是兜底
     * （有些固件版本不发 GOT IP，只回 OK）。 */
    s_wifi_ok = 1u;
    s_wifi_trying = 0u;
    return ESP_OK;
}

/* ===================== 网络对时（SNTP） =====================
 * 思路：时间不自己在 MCU 上算 NTP，交给 ESP 的 SNTP 客户端去做。
 *   ① AT+CIPSNTPCFG=1,8,...   使能 SNTP + 设时区（8 = UTC+8）
 *   ② AT+CIPSNTPTIME?         取时间，回 "+CIPSNTPTIME:Sun Nov 29 14:37:00 2026"
 *   ③ 解析这行 → RTC_SetDateTime()
 * 注意：ESP 复位后 ① 的配置会丢，所以每次同步都重发 ①，不要只在上电时发一次。
 * ========================================================== */

/* 跳过前导空格 */
static const char *esp_skip_sp(const char *p)
{
    while (*p == ' ')
        p++;
    return p;
}

/* 读 1~2 位十进制数，指针随之前移 */
static uint8_t esp_read_u8(const char **pp)
{
    uint8_t v = 0;
    uint8_t n = 0;

    while ((**pp >= '0') && (**pp <= '9') && (n < 2u))
    {
        v = (uint8_t)(v * 10u + (uint8_t)(**pp - '0'));
        (*pp)++;
        n++;
    }
    return v;
}

//
// @简介：解析 "+CIPSNTPTIME:Sun Nov 29 14:37:00 2026"
// @return 1 = 解析成功且时间有效；0 = 格式不对
// @note  星期不用解析 —— RTC 的星期由 RTC_CalcWeekDay() 按日期算，
//        多写一份映射表只会多一个出错点。
//
static uint8_t esp_parse_sntp(const char *line, uint16_t *y, uint8_t *mo,
                              uint8_t *d, uint8_t *h, uint8_t *mi, uint8_t *s)
{
    static const char *const k_mon[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const char *p = line;
    uint16_t yy = 0;
    uint8_t  m = 0, i, n = 0;

    if (strncmp(p, "+CIPSNTPTIME:", 13) != 0)
        return 0;
    p += 13;

    /* 星期：一整个词跳过（Sun / Mon …） */
    p = esp_skip_sp(p);
    while ((*p != ' ') && (*p != '\0'))
        p++;
    p = esp_skip_sp(p);

    /* 月份：三字母查表 */
    for (i = 0; i < 12u; i++)
    {
        if (strncmp(p, k_mon[i], 3) == 0)
        {
            m = (uint8_t)(i + 1u);
            break;
        }
    }
    if (m == 0u)
        return 0;
    p += 3;

    p    = esp_skip_sp(p);
    *d   = esp_read_u8(&p);
    p    = esp_skip_sp(p);
    *h   = esp_read_u8(&p);
    /* 冒号逐个核对：用 (*p != ':') 而不是 (*p++ != ':')，
     * 后者遇到字符串结束符会越界读一个字节 */
    if (*p != ':')
        return 0;
    p++;
    *mi  = esp_read_u8(&p);
    if (*p != ':')
        return 0;
    p++;
    *s   = esp_read_u8(&p);
    p    = esp_skip_sp(p);

    /* 年份固定 4 位 */
    while ((*p >= '0') && (*p <= '9') && (n < 4u))
    {
        yy = (uint16_t)(yy * 10u + (uint16_t)(*p - '0'));
        p++;
        n++;
    }
    if (n != 4u)
        return 0;

    /* 合法性检查：挡掉同步完成前的 1970 占位值和乱码 */
    if ((yy < 2020u) || (yy > 2099u) || (m < 1u) || (m > 12u) ||
        (*d < 1u) || (*d > 31u) || (*h > 23u) || (*mi > 59u) || (*s > 59u))
        return 0;

    *y  = yy;
    *mo = m;
    return 1;
}

//
// @简介：发一次 AT+CIPSNTPTIME? 并把应答行抄出来
// @return ESP_OK = 拿到了 +CIPSNTPTIME: 行；ESP_FAIL/ESP_TIMEOUT = 没拿到
// @note  不能用 ESP_Cmd()：它会把 "+CIPSNTPTIME:..." 当未知行打印后丢掉，
//        而我们恰恰要的就是那一行。
//
static esp_ret_t esp_sntp_query(char *out, uint16_t max, uint32_t timeout_ms)
{
    char line[128];
    uint32_t t0;
    uint8_t got = 0;

    ESP_SendLine("AT+CIPSNTPTIME?");

    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < timeout_ms)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (line[0] == '\0')
            continue;

        if (strncmp(line, "+CIPSNTPTIME:", 13) == 0)
        {
            strncpy(out, line, (size_t)(max - 1u));
            out[max - 1u] = '\0';
            got = 1u;
            continue; /* 后面还有一行 OK，别急着返回，否则 OK 会漏给下一条指令 */
        }
        if (strcmp(line, "OK") == 0)
            return (got != 0u) ? ESP_OK : ESP_FAIL;
        if ((strcmp(line, "ERROR") == 0) || (strcmp(line, "FAIL") == 0))
            return ESP_FAIL;
        if (is_urc(line))
            continue;
    }

    return (got != 0u) ? ESP_OK : ESP_TIMEOUT;
}

esp_ret_t ESP_GetSntpTime(uint16_t *year, uint8_t *month, uint8_t *day,
                          uint8_t *hour, uint8_t *minute, uint8_t *second)
{
    char line[96];
    uint16_t y = 0;
    uint8_t mo = 0, d = 0, h = 0, mi = 0, s = 0;
    uint8_t attempt;

    if ((year == NULL) || (month == NULL) || (day == NULL) ||
        (hour == NULL) || (minute == NULL) || (second == NULL))
        return ESP_FAIL;

    /* 清掉环冲里的残行：否则上一轮遗留的 "+CIPSNTPTIME:" 可能被当成这次的应答。
     * 调用前提是 WiFi 已连（s_wifi_ok=1），所以不会误吞 WIFI GOT IP 那条 URC。 */
    ESP_Flush();

    /* ① 开 SNTP + 设时区。服务器显式给两个国内的；有些固件对参数个数敏感，
     *    失败就退回最短形式再试一次。 */
    if (ESP_Cmd("AT+CIPSNTPCFG=1,8,\"ntp.aliyun.com\",\"cn.ntp.org.cn\"", 3000) != ESP_OK)
    {
        if (ESP_Cmd("AT+CIPSNTPCFG=1,8", 3000) != ESP_OK)
        {
            printf("[SNTP] config failed\r\n");
            return ESP_FAIL;
        }
    }

    /* ② 刚开 SNTP 时缓存里还没有有效值，第一次查可能拿到 1970，
     *    所以要重试几轮（每轮约 1.6 s）。 */
    for (attempt = 0; attempt < 5u; attempt++)
    {
        if (attempt != 0u)
            vTaskDelay(pdMS_TO_TICKS(400));

        if (esp_sntp_query(line, sizeof(line), 1200) != ESP_OK)
            continue;

        if (esp_parse_sntp(line, &y, &mo, &d, &h, &mi, &s))
        {
            *year   = y;
            *month  = mo;
            *day    = d;
            *hour   = h;
            *minute = mi;
            *second = s;
            return ESP_OK;
        }
    }

    printf("[SNTP] no valid time\r\n");
    return ESP_TIMEOUT;
}

uint8_t ESP_SyncRtcTime(void)
{
    uint16_t y = 0;
    uint8_t mo = 0, d = 0, h = 0, mi = 0, s = 0;

    if (ESP_GetSntpTime(&y, &mo, &d, &h, &mi, &s) != ESP_OK)
        return 0u;

    if (RTC_SetDateTime(y, mo, d, h, mi, s) != HAL_OK)
    {
        printf("[SNTP] RTC write failed\r\n");
        return 0u;
    }

    printf("[SNTP] RTC <- %04u-%02u-%02u %02u:%02u:%02u\r\n", y, mo, d, h, mi, s);
    return 1u;
}

//
// @brief  查询 WiFi 是否已连上（UI 用，任意任务可调）
// @return 1 = 已连上并拿到 IP；0 = 没连上
//
uint8_t ESP_IsWifiConnected(void)
{
    return s_wifi_ok;
}

//
// @brief  查询是否正在连 WiFi（CWJAP 已发出、结果还没回来）
// @return 1 = 连接中；0 = 不在连
//
uint8_t ESP_IsWifiTrying(void)
{
    return s_wifi_trying;
}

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

    /* 刷新调试窗口：用户还在操作，先别急着把透传抢回去 */
    s_dbg_until = HAL_GetTick() + ESP_DBG_WINDOW_MS;

    return 1u;
}

//
// @brief 建立到 PC 的 TCP 连接
// @return ESP_OK / ESP_FAIL
//
esp_ret_t esp_open_tcp(void)
{
    char cmd[96]; // 指令缓冲区

    /* ① 单连接。多连接模式下每条 CIPSEND 都要带 link id，OTA 用不上 */
    if (ESP_Cmd("AT+CIPMUX=0", 2000) != ESP_OK) // AT+CIPMUX=0 单连接模式
    {
        printf("[ESP] CIPMUX failed\r\n");
        return ESP_FAIL;
    }

    /* ② ★ 透传模式必须在 CIPSTART 之前设。
     *    建连之后再改，固件只回一个 ERROR，看不出是顺序问题。 */
    if (ESP_Cmd("AT+CIPMODE=1", 2000) != ESP_OK) // AT+CIPMODE=1 透传模式
    {
        printf("[ESP] CIPMODE failed\r\n");
        return ESP_FAIL;
    }

    /* ③ 建连 */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=\"TCP\",\"%s\",%d", ESP_SRV_IP, ESP_SRV_PORT);
    if (ESP_Cmd(cmd, 10000) != ESP_OK)
    {
        printf("[ESP] CIPSTART failed\r\n");
        return ESP_FAIL;
    }

    return ESP_OK;
}

/* 启动ESP12S任务的配置 */
#define ESP12S_TASK_STACK 1024
#define ESP12S_TASK_PRIORITY 3
TaskHandle_t ESP12S_Task_handle;
StackType_t ESP12S_Task_task_stack[ESP12S_TASK_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t ESP12S_Task_tcb;                          // 静态任务的TCB结构体类型
void ESP12S_Task(void *pvParameters);

static void ESP12S_Task(void *pv);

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

    /* 最多收 max_lines 行，防止某轮把 CPU 全占死 */
    while (max_lines-- > 0u)
    {
        /* ESP_ReadLine 只等 5ms：有整行返回 1；5ms 没整行就收工，
         * 避免在忙碌循环里空转，把时间还给别的任务 */
        if (!ESP_ReadLine(line, sizeof(line), 5))
            break;

        /* 拿到完整行：非空就打印，空行直接丢弃。
         * （ESP_ReadLine 拿完整行时已自动镜像到 TFT UI，这里只是顺带打印） */
        if (line[0] != '\0')
            printf("[RX] %s\r\n", line);
    }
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
         * s_in_passthru 此刻是 0，ESP_ExitPassthru 会因为"本来就不在透传"
         * 直接返回，所以先置 1 强制走一遍完整流程。 */
        s_in_passthru = 1u;
        (void)ESP_ExitPassthru();
        s_in_passthru = 0u;
        s_pt_allow    = 1u; /* ★ 恢复：否则主循环永远不自动进透传，OTA 通道建不起来 */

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

            /* s_in_passthru 此刻是 0，ESP_ExitPassthru() 会因为"本来就不在透传"
             * 直接返回成功、什么都不做。先置 1 强制走完整个 +++ 流程。 */
            s_in_passthru = 1u;
            (void)ESP_ExitPassthru();
            s_in_passthru = 0u;

            /* ★ 必须清回来：ESP_ExitPassthru 成功时会把 s_pt_allow 置 0
             * （它假设是用户主动退出，不想被自动送回去）。但这里是开机流程，
             * 不清回来的话主循环最后一个分支永远不调 ESP_EnterPassthru，
             * OTA 通道就一直不会建立。 */
            s_pt_allow = 1u;

            ESP_Flush();
            printf("[CMD] AT   -> %d (after +++)\r\n", ESP_Cmd("AT", 1000));
        }
    }

    printf("[ESP] init ok\r\n");

    ESP_Cmd("ATE0", 1000); /* 关回显，之后日志里只有 ESP 的响应，干净 */

    /* 提速到 460800。失败会自动退回 115200 并打印原因，不影响后续。 */
    /* 提速到 460800。失败会自动退回 115200 并打印原因，不影响后续。 */
    ESP_TryHighBaud();

    // printf("[CMD] GMR  -> %d\r\n", ESP_Cmd("AT+GMR", 2000)); /* 打一次版本信息 */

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

            if (s_in_passthru)
            {
                printf("[AT] leaving passthru for cmd\r\n");
                ESP_ExitPassthru(); /* 2.2 秒静默 + +++，在 ESP 任务里阻塞没问题 */
            }

            /* 丢掉环冲里的残行：否则上一条指令迟到的 "OK"
             * 会被当成这条的应答，看起来像"张冠李戴" */
            ESP_Flush();
            ESP_SendLine(cmd); /* 自动补 CRLF，并回显到 TFT 接收区 */
            printf("[AT] send: %s\r\n", cmd);

            /* 给 ESP 留出开口的时间，紧接着的 esp_drain 才接得到回复 */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (s_in_passthru)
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

        /* 链路推进：WiFi → TCP → 透传，逐级递进 */
        if (!s_wifi_ok)
        {
            if (ESP_ConnectWifi() == ESP_OK)
            {
                s_wifi_ok = 1;
                printf("[NET] wifi ok\r\n");
            }
            else
            {
                printf("[NET] wifi fail, retry\r\n");
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
        }
        /* 上电对时：卡在"WiFi 已连、TCP 未建"这个窗口做。
         * 为什么放这里：SNTP 要 WiFi；发 AT 又必须在命令态（进了透传就搅乱数据流）。
         * 所以先对时，再建 TCP。失败不阻塞链路，30 秒后再试。 */
        else if ((s_time_ok == 0u) && (s_tcp_ok == 0u) &&
                 ((int32_t)(HAL_GetTick() - s_time_next_try) >= 0))
        {
            if (ESP_SyncRtcTime())
            {
                s_time_ok = 1u;
                printf("[NET] rtc synced from sntp\r\n");
            }
            else
            {
                s_time_next_try = HAL_GetTick() + 30000u;
                printf("[NET] sntp fail, retry in 30s\r\n");
            }
        }
        else if (!s_tcp_ok)
        {
            if (esp_open_tcp() == ESP_OK)
            {
                s_tcp_ok = 1;
                printf("[NET] link up\r\n");

                /* ★ 立刻进透传，不能等下一轮慢循环。
                 * CIPMODE=1 是在 CIPSTART【之前】设的，所以从连上那一刻起，
                 * ESP 就已经把 TCP 数据当裸字节往串口吐了（没有 +IPD 头）。
                 * 如果等下一轮的 3 秒 for 循环，这段时间收到的数据会被
                 * esp_drain 当成 AT 响应读走并丢弃 —— 现象是"发了没回"，
                 * 而且重发几次后又莫名其妙能收到。 */
                ESP_EnterPassthru();
            }
            else
            {
                printf("[NET] tcp fail\r\n");
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
        }
        else if (!s_in_passthru)
        {
            /* ★ s_pt_allow = 0 表示"已经主动退出过透传，停在命令模式等指令"。
             *   没有这个开关，ESP_ExitPassthru() 里把 s_in_passthru 清 0 之后，
             *   3 秒内又会被这里重新送进透传 —— 退一次进一次，无限循环。 */
            if (s_pt_allow)
            {
                ESP_EnterPassthru();   /* 内部会写 s_in_passthru */
            }
            else if ((s_dbg_until != 0u) &&
                     ((int32_t)(HAL_GetTick() - s_dbg_until) >= 0))
            {
                /* ---- 调试窗口到期，把通道还给 OTA ----
                 * 必须整条链路重建：ESP 的 AT+CIPMODE=1 只能在"尚未建连"时设置，
                 * 对已建连的 TCP 直接改 CIPMODE 会回 ERROR。所以流程是
                 * CIPCLOSE 断掉 → 清 s_tcp_ok → 让主循环走 esp_open_tcp()
                 * 重新 CIPMODE=1 + CIPSTART → 再 CIPSEND 进透传。 */
                printf("[AT] window closed, restore passthru\r\n");
                s_dbg_until = 0u;
                s_pt_allow  = 1u;
                s_tcp_ok    = 0u;                    /* 逼主循环重建 TCP */
                ESP_Cmd("AT+CIPCLOSE", 2000);        /* 没连上时回 ERROR，无害 */
            }
        }
    }
}