# ESP-12S（ESP8266）AT 指令集速查

> 本机固件：安信可 **1112 号**（AT 2.3.0.0-dev / Bin 2.2.0，2021-06-23）
> 适用：`task/Core/Src/Communication/ESP12S.c` 走 USART3（PD8/PD9，115200）
> 标记说明：**【实测】** = 在本机这块 ESP-12S 上跑通过；**【标准】** = 按乐鑫 AT 2.x 文档，本机未逐条验证

---

## 0. 先说三条硬约束

| 项 | 值 / 说明 |
|---|---|
| 运行波特率 | **115200 8N1**（掉电默认）。460800 要用 `AT+UART_CUR` 临时改，掉电自动回 115200 |
| 默认工作模式 | **CWMODE=2（AP）**，要连路由器必须先 `AT+CWMODE=1`，否则 `CWJAP` 必失败 |
| 每条指令结尾 | **CRLF**（`\r\n`）。只发 `\n` 在某些固件上不响应 |
| 查询语法 | 这版固件很多指令执行 `AT+XXX=?` 返回 **ERROR**（如 `MQTTUSERCFG=?`），不能靠它判断指令是否存在 |

---

## 1. 基础

| 指令 | 返回 | 说明 |
|---|---|---|
| `AT` | `OK` | 握手。上电后要等模块自己打印 `ready` 再发，否则撞在启动横幅上返回 ERROR |
| `AT+RST` | `OK` + 启动日志 + `ready` | 软复位 |
| `AT+GMR` | 版本信息 | AT / SDK / Bin 三个版本号 |
| `AT+RESTORE` | `OK` | 恢复出厂（会清 WiFi 记录和波特率） |
| `ATE0` / `ATE1` | `OK` | 关/开回显。**建议开 ATE0**，否则收到的数据里混着你发出去的指令 |
| `AT+SLEEP=0` | `OK` | 关睡眠（默认就是 0，串口常连时别开） |
| `AT+CSYSWDT?` | `OK` | 硬件看门狗状态【标准】 |

---

## 2. WiFi（STA 模式）

| 指令 | 返回 | 说明 |
|---|---|---|
| `AT+CWMODE=1` | `OK` | 1=STA，2=AP，3=STA+AP。**【实测】** 不做这步 CWJAP 一定失败 |
| `AT+CWMODE?` | `+CWMODE:1` | 查当前模式 |
| `AT+CWJAP="ssid","password"` | `WIFI CONNECTED` → `WIFI GOT IP` → `OK`（约 3-8 秒） | 连路由器。带 `+CWJAP:` 前缀的是 URC，要等 `OK` 才算完成 |
| `AT+CWJAP?` | `+CWJAP:"ssid",...` | 查当前连接。未连接返回 `No AP` |
| `AT+CWQAP` | `OK` | 断开路由器 |
| `AT+CWLAP` | 列表 | 扫描周围热点，耗时 2-4 秒 |
| `AT+CWAUTOCONN=1` | `OK` | 上电自动连上次的 AP（默认 1） |
| `AT+CIPSTA?` | `+CIPSTA:ip:"..."` | 查本机 IP / 网关 / 掩码【标准】 |
| `AT+CIPSTA="192.168.1.50"` | `OK` | 设静态 IP（需先 `AT+CWDHCP=1,0` 关 DHCP）【标准】 |
| `AT+CWDHCP=1,1` | `OK` | STA 开 DHCP（1=STA，1=开） |
| `AT+CWSTATE?` | `+CWSTATE:2,"ssid"` | 连接状态：0=未初始化 1=未连 2=已连有IP 3=连接中 4=断开【标准】 |

> ⚠ `CWJAP` 返回 `+CWJAP:3` 表示**密码错**；`+CWJAP:1` 是超时找不到 AP。这两个错误码比 `FAIL` 有用。

---

## 3. TCP / UDP

| 指令 | 返回 | 说明 |
|---|---|---|
| `AT+CIPMUX=0` | `OK` | 单连接（推荐先用它跑通）。1=多连接，之后每条指令都要带 `<link ID>` |
| `AT+CIPSTART="TCP","192.168.1.100",5000` | `CONNECT` → `OK` | 建 TCP 连接 |
| `AT+CIPSTART="UDP","192.168.1.100",8888,8888,0` | `OK` | UDP 要额外给本地端口和模式 |
| `AT+CIPSEND=5` | `>` 提示符 | 单连接发定长。收到 `>` 后再发 5 字节 |
| `AT+CIPSEND` | `>` | 多连接或透传模式下的发法 |
| `AT+CIPMODE=1` | `OK` | 开透传（之后 `AT+CIPSEND` 进透传，退出要发 `+++` 且前后留 1 秒静默） |
| `AT+CIPCLOSE` | `OK` | 断开 |
| `AT+CIPSTATUS` | `STATUS:n` | 2=已拿到 IP，3=已建连接，4=已断开，5=未连 AP |
| `AT+CIPSTO=30` | `OK` | 服务端超时秒数（0-7200） |
| `AT+CIPSERVER=1,5000` | `OK` | 开 TCP Server，端口 5000（需 CIPMUX=1） |
| `AT+CIPSERVERMAXCONN=2` | `OK` | 最大客户端数【标准】 |
| `AT+CIPRECVMODE=1` | `OK` | 被动接收：数据不主动吐，自己用 `AT+CIPRECVDATA=<len>` 拉 |
| `AT+CIPRECVLEN?` | `+CIPRECVLEN:5,0,...` | 查各连接缓存里有多少字节 |
| `AT+CIPDINFO=1` | `OK` | URC 里带上对端 IP 和端口 |

**主动接收模式的 URC 格式**（`CIPRECVMODE=0`）：

```
+IPD,5:hello          ← 单连接
+IPD,0,5:hello        ← 多连接，0 是 link ID
```

---

## 4. MQTT（本机已实测，参数个数别写错）

| 指令 | 返回 | 说明 |
|---|---|---|
| `AT+MQTTUSERCFG=0,1,"client_id","user","pass",0,0,""` | `OK` | **8 个参数**：link_id, scheme(1=TCP), client_id, username, password, cert_key_ID, CA_ID, path |
| `AT+MQTTCONN=0,"broker.emqx.io",1883,0` | `+MQTTCONNECTED` → `OK`（3-5 秒） | link_id, host, port, reconnect(0/1) |
| `AT+MQTTCONN?` | `+MQTTCONN:0,4` | **查状态最有用**。4=已连，0=未连，其它值见下 |
| `AT+MQTTSUB=0,"stm32/th",1` | `OK` | link_id, topic, qos |
| `AT+MQTTPUB=0,"topic","payload",0,0` | `OK` | link_id, topic, data, qos, retain |
| `AT+MQTTPUBRAW=0,"topic",5,0,0` | `>` | 发二进制：发完这行等 `>`，再灌 5 字节 |
| `AT+MQTTCLEAN=0` | `OK` | 断开并清 session |

`AT+MQTTCONN?` 的状态码：

| 值 | 含义 |
|---|---|
| 0 | 未连接 |
| 1 | 连接中 |
| 2 | 已断开 |
| 3 | 重连中 |
| 4 | **已连接** |
| 5 | 断开中 |

> ⚠ **`AT+MQTTUSERCFG=?` 返回 ERROR**（这版固件不支持 `=?` 语法），别拿它判断指令存不存在。

---

## 5. 串口 / 系统

| 指令 | 返回 | 说明 |
|---|---|---|
| `AT+UART_CUR=460800,8,1,0,0` | `OK`（之后立刻提速） | **临时**改波特率，掉电回 115200。改完必须马上切自己这边的波特率 |
| `AT+UART_DEF=115200,8,1,0,0` | `OK` | 写进 Flash 的默认值，掉电保留 |
| `AT+UART?` | `+UART:115200,8,1,0,0` | 查当前 |
| `AT+SYSRAM?` | `+SYSRAM:xxxxx` | 剩余堆 |
| `AT+CIPDNS_CUR=1,"8.8.8.8"` | `OK` | 设 DNS【标准】 |
| `AT+CIPSNTPCFG=1,8,"ntp1.aliyun.com"` | `OK` | 开 SNTP，时区 8【标准】 |
| `AT+CIPSNTPTIME?` | `+CIPSNTPTIME:Sun Nov 22 ...` | 取网络时间【标准】 |

---

## 6. 一条能跑通的完整序列

```
AT                              → OK
ATE0                            → OK          （关回显，后面看得干净）
AT+CWMODE=1                     → OK          （★ 不做这步连不上）
AT+CWJAP="ssid","pwd"           → WIFI CONNECTED / WIFI GOT IP / OK
AT+CIPMUX=0                     → OK
AT+CIPSTART="TCP","192.168.1.100",5000
                                → CONNECT / OK
AT+CIPSEND=5                    → >
hello                           → SEND OK
AT+CIPCLOSE                     → OK
```

MQTT 版本：

```
AT+CWMODE=1                     → OK
AT+CWJAP="ssid","pwd"           → ... OK
AT+MQTTUSERCFG=0,1,"stm32_01","","",0,0,""   → OK
AT+MQTTCONN=0,"broker.emqx.io",1883,0        → +MQTTCONNECTED / OK
AT+MQTTSUB=0,"stm32/th",1                    → OK
AT+MQTTPUB=0,"stm32/th","25.3",0,0           → OK
```

---

## 7. 串口助手调试要点

1. **结尾必须 CRLF**。很多助手默认只发 `\n`，模块不响应。
2. **先等 `ready`**。上电/复位后等模块自己吐 `ready`，再延迟 200ms 清掉残留，然后发 `AT`。
3. **`AT` 第一次返回 ERROR 是正常的**，通常是撞在启动日志上，重发一次即可。
4. **波特率对不上表现为乱码**（一堆 `??` 或方块），不是没反应。看到乱码先怀疑波特率，不是接线。
5. **`busy p...`** = 上一条指令还没执行完，等它结束再发下一条。
6. **透传退出**：发 `+++`（不带 CRLF），前后各留 1 秒静默，收到 `OK` 才算退出。

---

## 8. 本机踩过的坑（别再重复）

| 现象 | 原因 |
|---|---|
| `CWJAP` 一直 FAIL | 忘了先 `AT+CWMODE=1`，模块还在 AP 模式 |
| 发的指令没回 | 结尾只有 `\n` |
| 收到的第一行是 `####` 或乱码 | 上电横幅没等，`AT` 撞上去了 |
| `MQTTUSERCFG=?` 报 ERROR | 这版固件不支持 `=?`，正常 |
| 刷固件时 115200 失败 | **esptool 必须用 9600**（芯片 efuse 配置），这是刷写口，跟运行波特率不是一回事 |
| 屏幕上看 `OK\r` 和 `OK` 一样 | `strcmp("OK\r","OK")` 不等于 0，行解析必须先剥 `\r` |
