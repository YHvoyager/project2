/* ESP_LINK.c —— WiFi 接入、透传切换、TCP 建连、OTA 协调
 *
 * 网络层的所有"状态迁移"都在这里：
 *   · 连 WiFi（CWJAP）与掉线恢复
 *   · 命令链路（CIPMODE=0，收 +IPD）⇄ OTA 透传（CIPMODE=1）
 *   · 透传数据泵（收到裸字节喂给 ESP_OTA 拆帧）
 *   · OTA 收尾：退透传 + 复位模块
 *
 * 两条链路的互斥关系看 ESP_NET_STATE.h 里 g_net 的注释。
 */
#include "Communication/ESP_LINK.h"
#include "Communication/ESP_AT.h"
#include "Communication/ESP_NET_STATE.h"
#include "ESP_OTA/ESP_OTA.h"
#include "main.h"
#include "usart.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

/* ★ WiFi 凭证不写在这里：写进源码一 push 到公开仓库，密码就永久留在
 *   git 历史里，删文件也删不掉。
 *   真实值放在 Communication/wifi_config.h（已 .gitignore），
 *   新环境把 wifi_config.h.example 复制一份填好即可。 */
#include "Communication/wifi_config.h"

#define ESP_SRV_IP   "192.168.137.1" /* Windows 移动热点里 PC 永远是 .1 */
#define ESP_SRV_PORT 9000
#define ESP_HEARTBEAT_TIMEOUT_MS 6000u

/* ---------- 记住的热点（来自 SD 卡，开机自连带） ----------
 * 空 = 没用过，退回 wifi_config.h 里的编译期默认值。
 * 由 task1 在 f_mount 成功之后调 ESP_SetSavedWifi() 填进来。 */
static char s_saved_ssid[ESP_SSID_MAX];
static char s_saved_pwd[ESP_PWD_MAX];
static volatile uint8_t s_saved_valid;

void ESP_SetSavedWifi(const char *ssid, const char *pwd)
{
    if (ssid == NULL || ssid[0] == '\0')
    {
        s_saved_valid = 0u;
        s_saved_ssid[0] = '\0';
        s_saved_pwd[0] = '\0';
        return;
    }

    /* 用 strncpy + 手工补 NUL：SSID 长度正好 32 时 strncpy 不补 '\0'，
     * 这是字符串处理里最经典的越界源头。 */
    strncpy(s_saved_ssid, ssid, ESP_SSID_MAX - 1u);
    s_saved_ssid[ESP_SSID_MAX - 1u] = '\0';

    if (pwd != NULL)
    {
        strncpy(s_saved_pwd, pwd, ESP_PWD_MAX - 1u);
        s_saved_pwd[ESP_PWD_MAX - 1u] = '\0';
    }
    else
    {
        s_saved_pwd[0] = '\0';
    }

    s_saved_valid = 1u;
}

/* 指定 SSID/密码接入。开放网络传空串。
 * cmd 缓冲算一下：AT+CWJAP="" + 32 + ","" + 64 + "" = 111，给 160 有余量。 */
esp_ret_t ESP_ConnectWifiEx(const char *ssid, const char *pwd)
{
    char cmd[160];

    if (ssid == NULL || ssid[0] == '\0')
    {
        return ESP_FAIL;
    }
    if (pwd == NULL)
    {
        pwd = "";
    }

    /* WiFi 密码里带引号或反斜杠会破坏 AT 命令行，直接拒绝而不是发出乱码指令 */
    if (strpbrk(ssid, "\"\\") != NULL || strpbrk(pwd, "\"\\") != NULL)
    {
        printf("[ESP] ssid/pwd has quote, refused\r\n");
        return ESP_FAIL;
    }

    ESP_Flush();
    g_net.wifi_trying = 1u;

    if (ESP_Cmd("AT+CWMODE=1", 3000) != ESP_OK)
    {
        printf("[ESP] CWMODE=1 failed\r\n");
        g_net.wifi_trying = 0u;
        return ESP_FAIL;
    }

    snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", ssid, pwd);
    printf("[ESP] CWJAP %s ...\r\n", ssid);
    if (ESP_Cmd(cmd, 20000) != ESP_OK)
    {
        printf("[ESP] CWJAP failed\r\n");
        g_net.wifi_ok = 0u;
        g_net.wifi_trying = 0u;
        return ESP_FAIL;
    }

    ESP_Cmd("AT+CIPSTA?", 2000);

    g_net.wifi_ok = 1u;
    g_net.wifi_trying = 0u;
    return ESP_OK;
}

static uint16_t s_pt_try;   /* 进透传的尝试次数，调不通时看它涨了几次 */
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
    g_net.passthru = ok;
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

    if (!g_net.passthru)
        return 1;                      /* 本来就不在透传里 */

    /* ① 封锁上行，等 1.1 秒静默 */
    esp_at_block_tx(1);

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

    esp_at_block_tx(0);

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
        g_net.passthru = 0;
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
    if (g_net.passthru)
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
// @简介：把字节从环冲搬出来，交给别人处理
//
void esp_pump_stream(void)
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


void esp_hard_reset(void)
{
    printf("[NET] ESP hard reset\r\n");
    esp_at_block_tx(1);
    HAL_UART_DMAStop(&huart3);
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_RESET);
    vTaskDelay(pdMS_TO_TICKS(100));
    HAL_GPIO_WritePin(ESP12F_RST_GPIO_Port, ESP12F_RST_Pin, GPIO_PIN_SET);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_set_baud(ESP_BAUD_DEFAULT);
    esp_at_block_tx(0);
    ESP_Init();
    ESP_Flush();
}


void esp_handle_passthru_timeout(void)
{
    if (!ESP_OTA_HeartbeatExpired(HAL_GetTick(), ESP_HEARTBEAT_TIMEOUT_MS))
        return;

    /* 上位机 6 秒没心跳 = OTA 工具已走。不自动重建，回命令模式待着 */
    printf("[NET] heartbeat timeout, back to AT mode\r\n");
    ESP_OTA_Abort();

    if (ESP_ExitPassthru())
    {
        ESP_Cmd("AT+CIPCLOSE", 2000);
    }
    else
    {
        esp_hard_reset();
        g_net.wifi_ok = 0u;
    }

    g_net.passthru = 0u;
    g_net.tcp_ok = 0u;
    g_net.ota_mode = 0u;
}


//
// @brief 接入热点并拿到 IP（STA 模式）
// @return ESP_OK / ESP_FAIL
// @note  CWMODE 必须先于 CWJAP：ESP 出厂默认 AP 模式，AP 下 CWJAP 直接回 ERROR，
//        而且只回 "ERROR"，看不出是模式问题。
//
/* 上电/掉线后的默认接入：优先用 SD 卡里记住的热点（开机自连），
 * 没有记忆就退回 wifi_config.h 里的编译期默认值。 */
esp_ret_t ESP_ConnectWifi(void)
{
    if (s_saved_valid)
    {
        printf("[ESP] connect saved: %s\r\n", s_saved_ssid);
        return ESP_ConnectWifiEx(s_saved_ssid, s_saved_pwd);
    }

    printf("[ESP] connect default: %s\r\n", ESP_WIFI_SSID);
    return ESP_ConnectWifiEx(ESP_WIFI_SSID, ESP_WIFI_PASS);
}


//
// @brief  查询 WiFi 是否已连上（UI 用，任意任务可调）
// @return 1 = 已连上并拿到 IP；0 = 没连上
//
uint8_t ESP_IsWifiConnected(void)
{
    return g_net.wifi_ok;
}


//
// @brief  查询是否正在连 WiFi（CWJAP 已发出、结果还没回来）
// @return 1 = 连接中；0 = 不在连
//
uint8_t ESP_IsWifiTrying(void)
{
    return g_net.wifi_trying;
}


//
// @brief 请求切换到 OTA 模式（建 TCP + 透传）
// @note  只置标志，真正的建连在 ESP 任务主循环里做，任意任务可调。
//        串口助手发 "OTA" 会调它；以后 MQTT 收到升级命令也调它。
//
void ESP_RequestOta(void)
{
    g_net.ota_mode = 1u;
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
//
// @brief 解析 "+IPD,<len>:<payload>"，只看 payload 是不是 OTA
// @note  单连接下是 +IPD,5:OTA；多连接才有 +IPD,<id>,5:OTA。
//        本项目 CIPMODE=1 要求 CIPMUX=0，所以只会出现单连接那种。
//
void esp_handle_ipd(const char *line)
{
    const char *p = strchr(line, ':');
    uint16_t    n;

    if (p == NULL)
        return; /* 没有冒号 = 不完整，不当命令处理 */
    p++;        /* 跳过冒号，p 指向 payload 首字节 */

    n = (uint16_t)strlen(p);
    if (n == 0u)
        return;

    /* 过滤非文本数据。
     * 上位机每 2 秒发一次 OTA 心跳（9 字节二进制），命令模式下它同样走 +IPD
     * 上报，不过滤的话串口会被乱码刷屏，真正要看的那条 OTA 反而找不到。
     * 我们的命令全是 ASCII，长度也不会小于 3，所以这两条判据足够。 */
    if (n < 3u)
        return;
    for (uint16_t i = 0; i < n; i++)
    {
        if (((uint8_t)p[i] < 0x20u) || ((uint8_t)p[i] > 0x7Eu))
            return;
    }

    printf("[CMD] +IPD %u B: %.*s\r\n", (unsigned)n, (int)n, p);

    if (strncmp(p, "OTA", 3u) == 0)
    {
        printf("[CMD] OTA requested by PC\r\n");
        ESP_RequestOta();
    }
}


//
// @brief 建命令链路的普通 TCP（不进透传）
// @return ESP_OK / ESP_FAIL
// @note  CIPMODE 必须显式写 0：上一轮 OTA 结束后模块可能残留 CIPMODE=1，
//        那样 CIPSTART 直接把串口变成裸字节通道，之后所有 AT 都失效。
//
esp_ret_t esp_open_cmd_link(void)
{
    char cmd[128];

    ESP_Cmd("AT+CIPMUX=0", 2000);
    ESP_Cmd("AT+CIPMODE=0", 2000);

    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=\"TCP\",\"%s\",%d",
             ESP_SRV_IP, ESP_SRV_PORT);

    /* CIPSTART 成功会先吐一行 CONNECT（is_urc 会跳过），再回 OK */
    return (ESP_Cmd(cmd, 8000) == ESP_OK) ? ESP_OK : ESP_FAIL;
}



//
// @brief 解析 MQTT 下行消息 "+MQTTSUBRECV:0,\"stm32/th\",3,ota"
// @note  目前只有一条命令：payload == "ota" 就切到 OTA 模式。
//        用【最后一个逗号】定位 payload —— topic 里常带斜杠，很少带逗号。
//        为什么不按固定偏移切：长度字段和 topic 长度都会变，数位置太脆。
//
void esp_handle_mqtt_msg(const char *line)
{
    const char *p = strrchr(line, ',');

    if (p == NULL)
        return;
    p++; /* 跳过逗号，p 指向 payload */

    printf("[MQTT] downlink: %s\r\n", p);

    if (strncmp(p, "ota", 3u) == 0)
    {
        printf("[MQTT] >>> switch to OTA mode\r\n");
        ESP_RequestOta();
    }
}
