#include "Communication/ESP12S.h"
#include "semphr.h"

#define ESP_RING_SIZE 1024u
#define ESP_RING_MASK (ESP_RING_SIZE - 1u)

/* UI 显示环冲：给 TFT 上的串口助手用。
 * 生产者有两个（ESP12S_Task 收行、LVGL 任务发 TX 回显），所以写入进临界区；
 * 消费者只有 LVGL 任务。满了挤掉最旧的，不丢新数据。 */
#define ESP_UI_RING_SIZE 2048u
#define ESP_UI_RING_MASK (ESP_UI_RING_SIZE - 1u)

static uint8_t esp_ui_ring[ESP_UI_RING_SIZE];
static volatile uint16_t esp_ui_head; /* 生产者改 */
static volatile uint16_t esp_ui_tail; /* 消费者改 */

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

/* 把一条发出的内容回显成 "> xxx\r\n"（串口助手惯例） */
static void esp_ui_echo_tx(const char *s, uint16_t n)
{
    esp_ui_put("> ", 2u);
    esp_ui_put(s, n);
    if (n == 0u || s[n - 1u] != '\n')
        esp_ui_put("\r\n", 2u);
}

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

static void esp_tx_lock(void)
{
    if (esp_tx_mutex != NULL)
        xSemaphoreTake(esp_tx_mutex, portMAX_DELAY);
}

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
void ESP_Init(void)
{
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
            uint16_t used = (uint16_t)(esp_head - esp_tail);
            uint16_t space = ESP_RING_SIZE - used;
            uint16_t k = (n <= space) ? n : space; /* 环冲满了就丢新 */

            for (uint16_t i = 0; i < k; i++)
            {
                esp_ring[esp_head & ESP_RING_MASK] = esp_dma[(esp_last + i) & ESP_RX_MASK];
                esp_head++;
            }

            esp_last = pos & ESP_RX_MASK; /* ★ 不管丢没丢，这一句必须执行 */
        }
    }
}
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
static char     s_line[128];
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
    uint8_t  c;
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

void ESP_SendLine(const char *cmd)
{
    char buf[128];
    uint16_t n = (uint16_t)strlen(cmd);

    if (n > sizeof(buf) - 3)
        n = sizeof(buf) - 3;
    memcpy(buf, cmd, n);
    buf[n++] = '\r';
    buf[n++] = '\n';

    esp_ui_echo_tx(cmd, (uint16_t)strlen(cmd)); /* 回显到 TFT，不受 128 截断影响 */

    esp_tx_lock();
    HAL_UART_Transmit(&huart3, (uint8_t *)buf, n, 100);
    esp_tx_unlock();
}

/* 裸发送，一个字节都不加。串口助手的 Send 按钮走这条，后缀由用户点 "\r\n" 自己加。 */
void ESP_SendRaw(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0u)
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
    esp_tail   = esp_head;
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
#define ESP_BAUD_HIGH    460800u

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

static uint8_t is_urc(const char *line)
{
    for (uint8_t i = 0; i < sizeof(k_urc) / sizeof(k_urc[0]); i++)
        if (strncmp(line, k_urc[i], strlen(k_urc[i])) == 0)
            return 1;
    return 0;
}

esp_ret_t ESP_Cmd(const char *cmd, uint32_t timeout_ms)
{
    char line[128];
    uint32_t t0;

    ESP_SendLine(cmd);
    t0 = HAL_GetTick();

    while ((HAL_GetTick() - t0) < timeout_ms)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue; // 等待 1ms
        }

        if (line[0] == '\0')
            continue; /* 空行：跳过 */
        if (is_urc(line))
        {
            printf("[URC] %s\r\n", line);
            continue;
        } // 主动上报前缀：跳过打印

        if (strcmp(line, "OK") == 0)    { printf("<< OK\r\n");    return ESP_OK; }
        if (strcmp(line, "ERROR") == 0) { printf("<< ERROR\r\n"); return ESP_FAIL; }
        if (strcmp(line, "FAIL") == 0)  { printf("<< FAIL\r\n");  return ESP_FAIL; }

        printf("[RX] %s\r\n", line); /* 调试期：其余行打出来 */
    }
    return ESP_TIMEOUT;
}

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

/* 启动ESP12S任务的配置 */
#define ESP12S_TASK_STACK 512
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
    char line[128];

    while (max_lines-- > 0u)
    {
        if (!ESP_ReadLine(line, sizeof(line), 5))
            break; /* 5ms 没整行就收工，别在这儿空转 */

        if (line[0] != '\0')
            printf("[RX] %s\r\n", line);
    }
}

static void ESP12S_Task(void *pv)
{
    ESP_Init(); /* 启动 DMA + IDLE，此时波特率是 usart.c 里的 115200 */

    /* 等 ESP 启动完成。启动横幅会由 ESP_WaitReady 边读边丢弃。
     * 如果 ready 已经过去了（比如 ESP 一直没断电），会超时 3 秒，
     * 之后靠下面的 AT 探测兜底。 */
    if (!ESP_WaitReady(3000))
        printf("[ESP] no ready banner, probing...\r\n");

    /* 再等 200ms 让横幅彻底吐完，然后把残留字节清掉。
     * 不清的话横幅末尾的 "####" 会和第一条 AT 的回显拼成一行。 */
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_Flush();

    printf("[ESP] init ok\r\n");

    /* ================= 初始化序列 ================= */
    printf("[CMD] AT   -> %d\r\n", ESP_Cmd("AT", 1000)); /* 握手探测 */

    ESP_Cmd("ATE0", 1000); /* 关回显，之后日志里只有 ESP 的响应，干净 */

    /* 提速到 460800。失败会自动退回 115200 并打印原因，不影响后续。 */
    ESP_TryHighBaud();

    printf("[CMD] GMR  -> %d\r\n", ESP_Cmd("AT+GMR", 2000)); /* 打一次版本信息 */

    /* ================= 临时测试循环 =================
     * 下一步会替换成：CWMODE → CWJAP → MQTTUSERCFG → MQTTCONN → 循环 PUB
     *
     * 心跳周期拆成 30 片 100ms，片与片之间排空接收缓冲：
     * TFT 上的 receive 区因此是实时的（最迟 100ms），
     * 而不是"每 3 秒才批量刷一次"。 */
    while (1)
    {
        for (uint8_t i = 0; i < 30u; i++)
        {
            esp_drain(8); /* 每次最多处理 8 行，防止大流量时霸占 CPU */
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        // printf("[CMD] AT   -> %d\r\n", ESP_Cmd("AT", 1000));
    }
}
