# OTA 全链路技术文档

> 适用：`task/`（STM32F407VET6 + FreeRTOS + LVGL + W5500 + ESP-12S + W25Q16）
> 状态：**全链路已跑通并上板验证**（2026-11-27）
> 合并自：`ESP12S-WiFi-OTA实现路线` / `ESP12S-透传链路与OTA接收段` / `CRC32与固件头技术文档` /
> `CRC32与固件头-实现与验收记录` / `W25Q16-驱动与SPI1互斥` / `ESP12S-AT指令集`
>
> ⚠️ 早期路线文档写的是「Bootloader 32KB + App 480KB @0x08008000」，**已作废**。
> 现行为「Bootloader 16KB @0x08000000 + App 496KB @0x08004000」，以 `board_flash_map.h` 为准。

---

## 0. 一句话

新固件从 PC 经 WiFi 进 ESP-12S → 串口到 STM32 → 落 W25Q16 暂存并校验 → 软复位 →
Bootloader 从 W25 搬进内部 Flash 再校验一遍 → 跳转新 App。全程无需人手。

---

## 1. 存储分区（唯一真相源：`Core/Inc/board_flash_map.h`）

### 1.1 内部 Flash（512 KB）

| 区域 | 起始 | 大小 | 说明 |
|---|---|---|---|
| Bootloader | `0x08000000` | 16 KB | **sector 0**，与 App 分界线正好落在扇区边界 |
| App | `0x08004000` | 496 KB | sector 1~7，`MCU_APP_SIZE` |

**F407VET6 只有 sector 0~7**（sector 8~11 是 1MB 型号 F407VG/VZ 才有）。扇区大小不均匀：

| sector | 0 | 1~3 | 4 | 5~7 |
|---|---|---|---|---|
| 大小 | 16 KB | 16 KB ×3 | 64 KB | 128 KB ×3 |

### 1.2 W25Q16（2 MB，整片给 OTA）

| 区域 | 起始 | 大小 | 用途 |
|---|---|---|---|
| 元数据 | `0x000000` | 4 KB | `fw_header_t`，**独占一个扇区** |
| 主暂存 | `0x001000` | 0xFF000（1,044,480 B） | 待搬镜像 |
| 备份 | `0x100000` | 1 MB | 回滚用，暂未启用 |

**为什么元数据独占扇区**：W25 最小擦除单位 4 KB，改 `state` 要整扇区擦；和数据同扇区就会把镜像擦掉。
**为什么 `state` 不放内部 Flash**：最后一页在 App 区里，搬运会擦掉自己，导致无限重搬。

`board_flash_map.h` 末尾有 9 条 `#error` 断言守住这些关系。**断言报错时改分区，不要删断言。**

---

## 2. 数据通路

### 2.1 两条独立的链路（排障最易混）

| 链路 | Server 是谁 | 方向 | 端口 | 用途 |
|---|---|---|---|---|
| W5500 日志 | **板子** `192.168.1.200` | 上位机 → 板子 | 5000 | 看 printf |
| ESP 透传 | **PC** `192.168.137.1` | 板子 → PC | 9000 | 传 OTA 数据 |

**方向相反**。网络调试助手只是看日志的窗口，它不会替你在 9000 监听。

### 2.2 分级缓冲（每级都不能省）

```
USART3 DMA(4096) → IDLE 中断 → esp_ring(4096, 满了丢旧)
   → ESP_ReadRaw(每 10ms 最多 8×256B) → buf[256]
   → ESP_OTA_Feed() 拆帧 → 校验 → 写 W25Q16
```

### 2.3 W25Q16 硬件与驱动

| 项 | 值 |
|---|---|
| 引脚 | CS=PB0、SCK=PB3、MISO=PB4、MOSI=PB5（SPI1 AF5） |
| 与 TFT 共用 | SCK/MOSI 共用；**MISO 分时切换**：TFT 用 PA6、W25 用 PB4 |
| 切换方式 | `W25_SPI_Select`：关 SPI → PA6 转普通输入 + PB4 转 AF5 → 开 SPI |
| 互斥 | `SPI1_MutexTake/Give`（FreeRTOS **递归**互斥量，支持嵌套与优先级继承） |
| SPI 参数 | Mode 0、8 bit、MSB、NSS 软、`/4` = 21 MHz |
| 指令 | `0x9F` 读 ID / `0x03` 读 / `0x02` 页编程 / `0x20` 扇区擦 / `0x06` 写使能 / `0x05` 读 SR1 |

**三条铁律**：① 每次擦/写前必须 `0x06`；② 擦写后轮询 SR1 bit0 等 BUSY 清零（页写 0.7 ms、4K 擦 45 ms，最大 400 ms）；③ 一次页编程 ≤256 B 且不跨页。

> Bootloader 里不用做 MISO 切换——它不初始化 LCD，PB4 可以一劳永逸当 MISO。

---

## 3. OTA 分块协议

### 3.1 帧格式（全小端）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 2 | `AA 55` | 帧头 |
| 2 | 1 | `cmd` | `01` START / `02` DATA / `03` END / `7F` 心跳 / `7E` 心跳应答 |
| 3 | 2 | `seq` | 块号；START/END/心跳固定 `0xFFFF` |
| 5 | 2 | `len` | payload 长度 |
| 7 | len | payload | 数据 |
| 7+len | 2 | `crc16` | **覆盖 cmd..payload**，不含帧头与自身 |

CRC16 = **CCITT-FALSE**（poly `0x1021`、init `0xFFFF`、不反转、无 xorout）。
CRC 不含 `AA 55`：帧头用于找起点，算进去会让"多认一个假帧头"整帧作废。

### 3.2 三种帧

| cmd | payload | 帧长 | 作用 |
|---|---|---|---|
| START | 16 B：`size(4) crc32(4) ver(4) ts(4)` | 25 B | 声明总长与整包 CRC，板上擦 81 个扇区 |
| DATA | ≤1024 B（末块可短） | 1033 B | 一块固件 |
| END | 0 | 9 B | 触发读回重算 CRC32 + 写固件头 |

### 3.3 应答

- **ACK** = `06 seq_lo seq_hi`（3 B）—— 必须带 seq，重传时分得清是哪一块
- **NAK** = `15 seq_lo seq_hi errcode`（4 B）

| 码 | 含义 | PC 处置 |
|---|---|---|
| 1 | CRC16 错 | 重发该块 |
| 2 | 长度非法 | 别重发，帧本身有 bug |
| 3 | 写 Flash 失败 | 重发一次，再失败是硬件 |
| 4 | CRC32 不符 | 整包作废 |
| 5 | 状态错 | 协议用错（没 START 就 DATA） |

### 3.4 为什么 1 KB 一块

| 块大小 | 块数 | 备注 |
|---|---|---|
| 256 B | 1234 | 往返开销占主导 |
| **1 KB** | **324** | 往返与写入最平衡，1 KB 正好 4 个 W25 页 |
| 4 KB | 81 | 要 4 KB 收缓冲，RAM 吃紧 |

**块级 CRC16、整体 CRC32**：前者查"这一千字节有没有传错"，后者防"每块都对但拼起来错"。

---

## 4. App 侧接收（`Core/Src/ESP_OTA/ESP_OTA.c`）

### 4.1 拆帧状态机（7 态）

`等 SYNC1 → 等 SYNC2 → 读 cmd → 读 seq(2) → 读 len(2) → 累 payload + CRC16 → 校验后分发`

### 4.2 三次写/擦的时机

| 时机 | 动作 |
|---|---|
| START | 校验长度 → **擦元数据扇区**（腾出位置，顺便早暴露 Flash 故障）→ 擦 81 个暂存扇区 → 回 ACK |
| DATA | 每块直接 `W25_Write` 到 `0x001000 + offset` → 回 ACK |
| END | 从 W25 **读回整包重算 CRC32** → 与 START 声明比对 → 写 `fw_header_t(state=PENDING)` → ACK → **200 ms → `NVIC_SystemReset()`** |

**为什么 END 要读回重算，而不是边收边累加**：边收边算只能证明"收到的字节对"，读回重算才能证明"写进 Flash 的字节对"（写地址算错、扇区没擦干净、位翻转都能查出来）。

### 4.3 两个必须记住的限制

- **OTA 期间不要刷屏**：TFT 与 W25 共用 SPI1，全屏 176 ms 会把写页拖到不可接受；只在 0/25/50/75/100% 各刷一次进度。
- **进度打印别逐块打**：一行 printf 在 460800 下阻塞约 3 ms，324 块白扔 1 秒，还会把 W5500 日志环冲灌爆（上位机会收到大段"从头再来一遍"的假重启日志）。现为**每 32 块一行**。

---

## 5. Bootloader 侧搬运（`task/Bootloader/`）

### 5.1 启动顺序

```
SCB->VTOR = 0x08000000      ← 显式声明用自己的表
HAL_Init()                  ← 开 SysTick，所以必须自带 SysTick_Handler
boot_w25q_init()            ← 读 JEDEC ID，自检 SPI 通路
ota_run()                   ← 见下
校验 App 向量表（四道闸）→ 跳转
```

### 5.2 `ota_run()` 六步与退出码

| 步 | 判断 | 返回 |
|---|---|---|
| 1 | 读 `fw_header_t`，`magic != 'FWUP'` 或 `state != PENDING` | `OTA_NONE`，正常启动 |
| 2 | `size` 为 0 或 > 496 KB | 擦头 → `OTA_BAD_META`，正常启动 |
| 3 | **先算 W25 里固件的 CRC32**，不符 | 擦头 → `OTA_BAD_META`，正常启动（**不碰 App 区**） |
| 4 | 按扇区表逐扇区"擦 → 读 → 写" | 失败 → `OTA_COPY_FAIL`，**停住不跳** |
| 5 | 搬完算内部 Flash 的 CRC32 | 不符 → `OTA_VERIFY_FAIL`，**停住不跳** |
| 6 | 全通过 → 擦元数据扇区 | `OTA_DONE`，继续正常启动 |

**第 3 步"先验后搬"是安全底线**：坏固件一个字节都不碰 App 区，否则搬一半失败连能跑的旧 App 也没了。
**第 4、5 步失败要停住**：App 区可能已被擦一半，跳过去必崩；`state` 保留，下次上电自动重试。

### 5.3 搬运要点

- **按扇区表擦**（16K/16K/16K/64K/128K×3），绝不能"从起始地址每次加 128 KB"
- **页读 256 B → 按字写 4 B**（F4 的 `HAL_FLASH_Program` 只支持 Byte/HalfWord/Word）
- 末尾不足 4 B 用 `0xFF` 补齐（等价于不写）
- 搬运期间 `__disable_irq()`，几秒内不响应中断（bootloader 无实时性要求）

### 5.4 跳转序列（顺序不能变）

```c
__disable_irq();
SysTick->CTRL = 0; LOAD = 0; VAL = 0;              /* 不光停计数，还要清 pending */
for (i = 0; i < 8; i++) { NVIC->ICER[i] = -1; NVIC->ICPR[i] = -1; }
SCB->ICSR = PENDSTCLR | PENDSVCLR;                 /* 系统异常不归 NVIC 管 */
SCB->VTOR = MCU_APP_BASE;  __DSB(); __ISB();       /* 改完 VTOR 必须过屏障 */
__set_MSP(app_msp);                                /* 用向量表第 0 项，不许写死 */
__enable_irq();                                    /* 还 PRIMASK，交给 App */
((void (*)(void))app_reset)();                     /* ★ 用带 Thumb 位的原始值 */
```

---

## 6. ESP-12S 透传链路

### 6.1 四态状态机

```
NET_IDLE --CWJAP--> NET_TCP --CIPSTART--> NET_READY --CIPSEND--> NET_PASSTHRU
    ↑                                                                    │
    └────────── WiFi DISCONNECT / CLOSED / +++ 退出 ─────────────────────┘
```

| 状态 | AT 可用 |
|---|---|
| `NET_IDLE` / `NET_TCP` / `NET_READY` | ✅ |
| `NET_PASSTHRU` | ❌ **全部失效**（发什么都当 TCP 数据） |

### 6.2 进入透传（顺序不能变）

```
AT                      → OK
ATE0                    → OK
AT+CWMODE=1             → OK      ← 出厂默认 2(AP)，AP 下 CWJAP 直接 ERROR
AT+CWJAP="ssid","pwd"   → WIFI CONNECTED / GOT IP / OK    (3~8 s)
AT+CIPMUX=0             → OK
AT+CIPMODE=1            → OK      ← ★ 必须在 CIPSTART 之前，建连后改只回 ERROR
AT+CIPSTART="TCP","192.168.137.1",9000 → CONNECT / OK
AT+CIPSEND              → '>'     ← 不带长度参数；带参数=命令模式
```

等 `>` **必须字节级**：`'>'` 后面没有换行，行解析永远等不到。

### 6.3 退出透传 `+++`

| 条件 | 说明 |
|---|---|
| 裸三连 `+` | 不是 `AT+++`，不带 `\r\n` |
| 前后各 1 s 静默 | 期间串口上一个字节都不能有 |

**静默期要封锁两个上行入口**：`ESP_SendData`（AT 应答）和 `ESP_SendRaw`（LVGL 的 Send 按钮）——只拦一个的现象是"不点 Send 能退出，点过一次就退不出来"。
**`+++` 本身不能走 `ESP_SendData`**（第一行就把自己拦死），直接 `HAL_UART_Transmit`。

**这个固件的 `+++` 确认 OK 经常不来**（AT 2.3.0.0-dev）：实测发出后 1.5 s 窗口内一个字节都没有，但芯片**其实已经退出**。所以判定要兜底：

```c
if (!ok) { if (ESP_Cmd("AT", 1500) == ESP_OK) ok = 1; }   /* 用最终状态代替响应报文 */
```

退出后还要补一条 `AT+CIPMODE=0`——`+++` 只退透传、**不断 TCP**。整个退出约 5.4 s。

### 6.4 心跳与断线恢复

透传态下 TCP 断开不一定以 `CLOSED` 文本送达，所以用应用层心跳：PC 每 2 s 发 `7F`，板上回 `7E`；连续 6 s 没收到就清会话 → `+++` 退出 → `AT+CIPCLOSE` → 重连。

**别用一个变量同时表示"我在不在透传"和"允不允许自动进"**——会死循环重进。拆成 `s_in_passthru`（事实）与 `s_pt_allow`（意图）。

### 6.5 AT 指令速查（本机实测可用）

| 类别 | 指令 |
|---|---|
| 基础 | `AT` / `ATE0` / `AT+RST` / `AT+GMR` |
| WiFi | `AT+CWMODE=1` / `AT+CWJAP="ssid","pwd"` / `AT+CIPSTA?` / `AT+CWQAP` |
| TCP | `AT+CIPMUX=0` / `AT+CIPMODE=1` / `AT+CIPSTART="TCP","ip",port` / `AT+CIPSEND` / `AT+CIPCLOSE` |
| MQTT（8 参数） | `AT+MQTTUSERCFG=0,1,"id","user","pass",0,0,""` / `AT+MQTTCONN=0,"broker",1883,0` / `AT+MQTTSUB` / `AT+MQTTPUB` |
| 串口 | `AT+UART_CUR=460800,8,1,0,0`（**CUR 不是 DEF**，掉电恢复 115200 能自愈） |

⚠️ 这版固件 **`AT+MQTTUSERCFG=?` 返回 ERROR**（不支持 `=?`），不能靠它判断指令是否存在。

---

## 7. 时序与实测

| 环节 | 实测/计算 |
|---|---|
| UART 460800 | 45 KB/s，331 KB 理论上限 7.3 s |
| W25 擦 81 扇区 | 约 3.5 s |
| 分块往返（324 块） | 约 2 块/秒 → **2.5~3 分钟**（停等协议主导） |
| END 读回重算 CRC32 | 约 1.5 s |
| Bootloader 搬运（擦 6 扇区 + 写 331 KB） | 约 6 s，**无任何串口输出** |

一次完整升级 ≈ 3 分钟传输 + 6 秒静默搬运。**瓶颈是停等往返，不是 Flash。**

---

## 8. 踩过的坑（结论式，别再试）

| 坑 | 结论 |
|---|---|
| `AT+CIPMODE=1` 放在 CIPSTART 之后 | 只回 ERROR，透传不生效 |
| 出厂 `CWMODE=2`(AP) 直接 CWJAP | ERROR，必须先 `CWMODE=1` |
| `+++\r\n` 当逃逸序列 | 不认，必须裸三连且前后静默 |
| 退出只拦了 `ESP_SendData` | "点过 Send 就退不出来" |
| 等 `+++` 的 OK | 这个固件常丢，必须用 `AT` 探最终状态 |
| 忘记 `AT+CIPMODE=0` | 退出后 TCP 还连着，状态错乱 |
| W25 写前没发 `0x06` | 写了没反应，读回全 `0xFF` |
| 擦除用 `HAL_Delay` 猜时间 | 必须轮询 SR1 BUSY |
| 按 128 KB 步长擦 App 区 | F4 扇区不均匀，撞非扇区首地址直接失败 |
| 把 `state` 放内部 Flash | 搬运会擦掉自己 → 无限重搬 |
| CRC32 等收完再整包算 | 内存装不下，必须增量 `Update` |
| **升级发起端没有 `NVIC_SystemReset()`** | 收完只置 PENDING，不重启 → bootloader 永不触发（本机实际踩过） |
| 跳转用 `reset & ~1u` | 偶数地址 → `INVSTATE` → HardFault。**比较用偶数，跳转用带 Thumb 位的原值** |
| `__disable_irq()` 后不还 PRIMASK | App 起来所有中断被屏蔽，卡死在等 HSE |
| bootloader 里 `HAL_Init()` 却不给 `SysTick_Handler` | 1 ms 后落进 startup 的 `B .` 死循环 |

---

## 9. 排障速查

| 现象 | 原因 | 处置 |
|---|---|---|
| `[OTA] bad size` | START 的长度字段不对 | 检查上位机 payload 是否 16 B `<IIII` |
| START 后 35 s 无响应 | 擦除慢或死等 | 看是否 81 个扇区都在擦；查 W25 供电 |
| 某块连续 3 次失败 | 丢包或写失败 | 上位机会报块号；先重试一次 |
| `[OTA] crc32 mismatch` | W25 内容损坏 | 重发；连续失败查 SPI 互斥与速率 |
| `[OTA] OK` 后不重启 | App 是旧版（无软复位） | 断电重上电手动触发一次搬运，然后烧新 App |
| 复位后静默超过 15 s | 搬运失败停在 `while(1)` | 断电重上电自动重试；仍不行 ST-Link 重烧 |
| 板子 TCP 日志里"反复启动" | 日志环冲回吐，不是真重启 | 看块号是否连续即可判断 |

---

## 10. 未做

| 项 | 说明 |
|---|---|
| 回滚 | `0x100000` 起 1 MB 备份区空置。方案：搬前先备份旧 App，新固件起来后 N 秒内没确认则回退 |
| 版本号 | App 启动打 `[APP] vX.Y.Z`，升级完一眼可辨；版本统一放 `board_flash_map.h` |
| 提速 | 停等改滑动窗口，或 ESP 提到 921600；预计可压到 1 分钟内 |
| 固件天花板 | 暂存区 1016 KB 够用，但 **App 区只有 496 KB，涨过就装不下** |
