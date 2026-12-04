/* ESP_SNTP.c —— ESP-AT 的 SNTP 对时（从 ESP12S.c 拆出）
 *
 * 只做一件事：让 ESP 用 SNTP 拿网络时间，解析后灌进 RTC。
 * 为什么单独成文件：185 行全是日期解析，和 ESP 的调度、透传、OTA
 * 毫无关系。原来混在 ESP12S.c 里，把主流程挤到看不见。
 *
 * 依赖面很窄，只用 ESP12S 的 4 个公开函数：
 *   ESP_SendLine / ESP_ReadLine / ESP_Cmd / ESP_Flush
 * 不碰任何 static 变量、不碰链路状态 —— 这是它能干净切走的原因。
 */
#include "Communication/ESP_SNTP.h"
#include "Communication/ESP12S.h"
#include "Communication/ESP_AT.h" /* ESP_Cmd / ESP_ReadLine / ESP_SendLine / ESP_Flush */
#include "rtc.h"
#include <stdio.h>
#include <string.h>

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
        /* URC（WIFI GOT IP 等）不匹配上面任何分支，自然回到循环顶部，
         * 不需要显式判断 —— 原来那句 is_urc() 是多余的。 */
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
