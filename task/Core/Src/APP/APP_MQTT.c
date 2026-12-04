#include "APP/APP_MQTT.h"
#include "APP/APP_TempHumiPoll.h"
#include "Communication/ESP_AT.h"       /* ESP_SendLine / ESP_ReadLine / 事务锁 */
#include "Communication/ESP_NET_STATE.h"

#define MQTT_BROKER_HOST   "broker.emqx.io"
#define MQTT_BROKER_PORT   1883
#define MQTT_TOPIC_DATA    "stm32/th"  /* 上行：设备发数据 */
#define MQTT_TOPIC_CMD     "stm32/cmd" /* 下行：PC 发命令（"ota" 切升级） */

#define MQTT_CLIENT_ID_LEN 32


//
// @简介：用芯片唯一 ID 生成 client_id
// @note  必须唯一：同一个 client_id 在 EMQX 上重复登录会互相踢线，
//        现象是"刚连上就断"，然后两边来回抢。
//
static void mqtt_build_client_id(char *out, size_t n)
{
    uint32_t uid = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2();

    snprintf(out, n, "f407_%08lX", (unsigned long)uid);
}


//
// @简介：连接 broker（USERCFG → CONN）
// @return ESP_OK = 已连上（此时 g_net.mqtt_ok 已置 1）
//
esp_ret_t MQTT_Connect(void)
{
    char cmd[160];
    char client_id[MQTT_CLIENT_ID_LEN];
    int  len;

    // ★ 先假设失败。状态只在最后一步成功时才置 1 ——
    g_net.mqtt_ok = 0u;

    if (ESP_Cmd("AT+MQTTCLEAN=0", 3000) != ESP_OK)
        printf("[MQTT] clean -> not OK (continue)\r\n");

    mqtt_build_client_id(client_id, sizeof(client_id));

    /* AT+MQTTUSERCFG=<LinkID>,<scheme>,<"client_id">,<"username">,<"password">,<cert_key_ID>,<CA_ID>,<"path">
     * scheme=1 是 TCP（非 TLS）。broker.emqx.io 是公开测试服务器，不做认证。 */
    len = snprintf(cmd, sizeof(cmd),
                   "AT+MQTTUSERCFG=0,1,\"%s\",\"\",\"\",0,0,\"\"",
                   client_id);
    if (len < 0 || (size_t)len >= sizeof(cmd))
    {
        printf("[MQTT] usercfg cmd truncated\r\n");
        return ESP_FAIL;
    }
    if (ESP_Cmd(cmd, 3000) != ESP_OK)
    {
        printf("[MQTT] usercfg fail\r\n");
        return ESP_FAIL;
    }

    /* AT+MQTTCONN=<LinkID>,<"host">,<port>,<reconnect>
     * reconnect=0：掉线不自动重连，交给 MQTT_Task 判断 —— 我们要的是
     * "知道它断了"，而不是让模块在背后偷偷重连、本地状态永远对不上。 */
    len = snprintf(cmd, sizeof(cmd),
                   "AT+MQTTCONN=0,\"%s\",%d,0",
                   MQTT_BROKER_HOST, MQTT_BROKER_PORT);
    if (len < 0 || (size_t)len >= sizeof(cmd))
    {
        printf("[MQTT] conn cmd truncated\r\n");
        return ESP_FAIL;
    }
    if (ESP_Cmd(cmd, 15000) != ESP_OK)
    {
        printf("[MQTT] conn fail\r\n");
        return ESP_FAIL;
    }

    /* ★ 收到 OK 就是连接成立的证据，必须自己置位。
     *   不能指望 +MQTTCONNECTED 一定到达（不同固件版本行为不一致），
     *   只靠 URC 的话，不回 URC 的固件会让任务每 5 秒重连一次、数据永远发不出去。 */
    g_net.mqtt_ok = 1u;
    printf("[MQTT] connected as %s\r\n", client_id);
    return ESP_OK;
}


mqtt_ready_t MQTT_Status(void)
{
    return g_net.mqtt_ok ? MQTT_READY : MQTT_NOT_READY;
}


//
// @简介：断开 MQTT，释放 socket
// @note  ★ ESP-AT 根本没有 AT+MQTTDISCONN 这条指令（官方 13 条 MQTT 指令里没有）。
//        断开唯一的方式就是 AT+MQTTCLEAN=<LinkID>，名字叫"清理"，
//        实际动作是关闭连接 + 释放资源。
//
//        OTA 前必须断开，两个理由：
//          ① CIPMUX=0 / CIPSTART 需要一个空闲 socket，MQTT 占着会让建连失败
//          ② 透传态下串口是纯数据管道，MQTT 的 "+MQTTSUBRECV:..." 文本
//             会混进固件二进制流，被 ESP_OTA_Feed 当成固件数据 —— 帧结构直接崩
//
//        文档补充：MQTTCLEAN 返回 OK 后资源可能还在释放，这期间其它 MQTT
//        指令会回 ERROR（0x6058）。我们之后做的是 CIP 相关操作，不受影响，
//        但重连时（MQTT_Connect 第一步也是 CLEAN）要留出时间。
//
esp_ret_t MQTT_Disconnect(void)
{
    esp_ret_t r = ESP_Cmd("AT+MQTTCLEAN=0", 3000);

    if (r != ESP_OK)
        printf("[MQTT] clean -> not OK (still marking offline)\r\n");

    /* 不管 CLEAN 成没成，本地一律当已断开：
     * 它的目的就是把链路让出来，继续挂着 mqtt_ok=1 只会让任务不去重连。 */
    g_net.mqtt_ok = 0u;
    printf("[MQTT] offline (released for OTA)\r\n");
    return r;
}


//
// @简介：订阅下行命令 topic
// @note  订阅失败不回滚 mqtt_ok —— 连接本身是好的，回滚会触发
//        "连上 → 订阅失败 → 重连 → CLEAN 又把会话踢掉"的死循环。
//        这里只报错，让上行数据照发。
//
esp_ret_t MQTT_Subscribe(void)
{
    char cmd[96];
    int  len;

    len = snprintf(cmd, sizeof(cmd), "AT+MQTTSUB=0,\"%s\",1", MQTT_TOPIC_CMD);
    if (len < 0 || (size_t)len >= sizeof(cmd))
    {
        printf("[MQTT] sub cmd truncated\r\n");
        return ESP_FAIL;
    }
    if (ESP_Cmd(cmd, 5000) != ESP_OK)
    {
        printf("[MQTT] sub fail (uplink still ok)\r\n");
        return ESP_FAIL;
    }
    printf("[MQTT] subscribed %s\r\n", MQTT_TOPIC_CMD);
    return ESP_OK;
}


//
// @简介：发布一条 payload 到数据 topic
// @note  ★ 必须用 AT+MQTTPUBRAW，不能用 AT+MQTTPUB。
//        AT+MQTTPUB 把 payload 塞在指令字符串里（"<data>" 参数），
//        payload 自带的双引号会提前终结这个参数 —— 我们的 JSON 全是
//        {"t":..,"h":..}，等于每次都被撕裂，ESP 一律回 ERROR。
//        现象就是"订阅成功、发布全失败"。
//        MQTTPUBRAW 的长度是单独参数，payload 在 '>' 之后裸发，
//        不经过任何 AT 解析，引号/逗号/二进制全都安全。
//
esp_ret_t MQTT_Publish(const char *payload)
{
    char     cmd[128];
    char     line[96];
    uint16_t plen;
    uint32_t t0;
    int      n;
    esp_ret_t ret = ESP_FAIL;

    if (payload == NULL)
    {
        printf("[MQTT] pub null payload\r\n");
        return ESP_FAIL;
    }

    plen = (uint16_t)strlen(payload);
    if (plen == 0u)
    {
        printf("[MQTT] pub empty payload\r\n");
        return ESP_FAIL;
    }

    n = snprintf(cmd, sizeof(cmd),
                 "AT+MQTTPUBRAW=0,\"%s\",%u,1,0",
                 MQTT_TOPIC_DATA, (unsigned)plen);
    if (n < 0 || (size_t)n >= sizeof(cmd))
    {
        printf("[MQTT] pub cmd truncated\r\n");
        return ESP_FAIL;
    }

    /* 从"发指令"到"数据发完、拿到结果"整段独占串口。
     * 中间任何别的任务插进来发一条 AT，字节就会错位、应答就会被抢走。 */
    ESP_AtLock();

    ESP_SendLine(cmd);

    /* ① 等 OK：指令被接受。 */
    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < 3000u)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (strcmp(line, "OK") == 0)
            break;
        if (strcmp(line, "ERROR") == 0)
        {
            printf("[MQTT] pubraw rejected\r\n");
            ESP_AtUnlock();
            return ESP_FAIL;
        }
    }

    /* ② 等 '>' 提示符。
     *    ★ 这个字符【不带 CRLF】，所以不能用 ESP_ReadLine ——
     *      那要等到 '\n' 才算一行，永远等不到，只会白白超时。
     *      必须逐字节取。此时 '>' 还在环冲里没被上一行吃掉，安全。 */
    {
        uint8_t got = 0u;

        t0 = HAL_GetTick();
        while ((HAL_GetTick() - t0) < 2000u)
        {
            uint8_t c;

            if (ESP_GetByte(&c))
            {
                if (c == '>')
                {
                    got = 1u;
                    break;
                }
                /* 其它字节（OK 之后的残留）丢弃 */
            }
            else
            {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        if (!got)
        {
            printf("[MQTT] no '>' prompt\r\n");
            ESP_AtUnlock();
            return ESP_FAIL;
        }
    }

    /* ③ 裸发 payload —— 这一层不经过 AT 解析，双引号/逗号/换行都安全 */
    ESP_SendData((const uint8_t *)payload, plen);

    /* ④ 等发布结果：+MQTTPUB:OK / +MQTTPUB:FAIL */
    t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < 5000u)
    {
        if (!ESP_ReadLine(line, sizeof(line), 100))
        {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (strncmp(line, "+MQTTPUB:OK", 11u) == 0)
        {
            ret = ESP_OK;
            break;
        }
        if (strncmp(line, "+MQTTPUB:FAIL", 13u) == 0)
        {
            printf("[MQTT] pubraw FAIL\r\n");
            break;
        }
    }

    ESP_AtUnlock();
    return ret;
}


//
// @简介：取最近一次温湿度，拼成 JSON 发布
// @return ESP_OK = 已发出；ESP_FAIL = 数据无效或发布失败
//
esp_ret_t MQTT_PublishTH(void)
{
    TH_Value_t v;
    char payload[96];
    int  len;

    TH_GetValue(&v);
    if (!v.valid)
    {
        printf("[MQTT] TH invalid, skip publish\r\n");
        return ESP_FAIL;
    }

    /* 定点格式化，不用 %f：
     *   · AC5 下浮点 printf 体积大、还得链库
     *   · 负温必须单独处理符号 —— -5（即 -0.5℃）直接 -5/10 得 0、
     *     -5%10 得 -5，会拼出 "0.-5" 这种废 JSON */
    {
        int t_neg = (v.Temp_x10 < 0) ? 1 : 0;
        int t_abs = t_neg ? -(int)v.Temp_x10 : (int)v.Temp_x10;
        int h_abs = (v.Humi_x10 < 0) ? 0 : (int)v.Humi_x10; /* 湿度不会负，异常值钳 0 */

        len = snprintf(payload, sizeof(payload),
                       "{\"t\":%s%d.%d,\"h\":%d.%d}",
                       t_neg ? "-" : "", t_abs / 10, t_abs % 10,
                       h_abs / 10, h_abs % 10);
        if (len < 0 || (size_t)len >= sizeof(payload))
        {
            printf("[MQTT] payload truncated\r\n");
            return ESP_FAIL;
        }
    }

    return MQTT_Publish(payload);
}
