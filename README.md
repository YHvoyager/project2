# 环境监测终端 · STM32F407VET6

以 STM32F407VET6 为核心的环境监测终端：RS485 温湿度采集、本地 3.5" 触摸屏、
以太网 + WiFi 双通道上报、SD 卡历史记录，并支持基于 ESP-12S 的**远程 OTA 升级**。

STM32F407VET6（168MHz / 512KB Flash / 192KB SRAM）· FreeRTOS · HAL 1.8.5 · Keil MDK
LVGL 9.2.2 · W5500（硬件 TCP/IP）· ESP-12S（ESP8266）· FatFs

---

## 功能

| 模块 | 实现 |
|---|---|
| 环境采集 | RS485 Modbus-RTU，9600 8N1，温湿度两个连续寄存器，2 s 轮询；30 个样本算一次分钟均值（全程 ×10 定点整数，不碰浮点） |
| 本地显示 | ILI9488 320×480，SPI1 18bit + SPI/2 = 42 MHz，全屏刷新 88 ms；LVGL 9.2.2 界面（温湿度页 / 设置页 / 热点扫描 / 串口助手） |
| 以太网 | W5500 硬件 TCP/IP，SPI2，TCP Server `:5000`：日志泵 + 上位机命令 / 在线调参 |
| WiFi | ESP-12S AT 管理，运行时提速 115200 → 460800；透传态做 OTA 数据通道 |
| 云端上报 | MQTT 每 5 s 上行温湿度，订阅主题接收下行命令（如 `ota`） |
| 时间 | RTC（LSE 32.768 kHz）+ SNTP 上电对时；状态栏显示 WiFi / 网络 / 日期时间 |
| 数据留存 | SD 卡（SDIO 1-bit + FatFs）`record.txt` 追加分钟记录；启动时回读最近 30 条生成折线图 |
| OTA | W25Q16 暂存 → 头 + CRC32 校验 → Bootloader 搬运到 App 区；480 KB 固件 11 s（460800） |

---

## 硬件

| 用途 | 引脚 / 说明 |
|---|---|
| USART1 | PA9 / PA10，**仅故障钩子停机抢救输出**（正常日志走网口） |
| USART2 RS485 | PA2 / PA3，MAX485 `EN = PE7`，DMA1_S5/S6 |
| USART3 ESP-12S | PD8 = TX / PD9 = RX，DMA1_S1/S3；模块 RST = **PB11** |
| SPI1 | SCK = PB3、MOSI = PB5；MISO 分时复用：TFT = PA6 / W25Q16 = PB4 |
| TFT ILI9488 | CS = PB15、DC = PB14、RST = PB12 |
| 触摸 XPT2046 | T_CLK = PC4、T_CS = PE9、T_DIN = PA0、T_DO = PE6、T_IRQ = PE10（软件 SPI） |
| W25Q16 | /CS = PB0（与 TFT 共用 SPI1） |
| W5500 | SCLK = PB10、MISO = PC2、MOSI = PC3、SCS = PE13（SPI2） |
| SD 卡 | SDIO：PC8~PC12 + PD2 |
| LED / 按键 | LED = PA7；K0 = PE4、K1 = PE3 |
| HAL 时基 | TIM1（≤5 优先级中断内禁止调用 FreeRTOS API） |

> 火焰 / 烟雾传感器的 IO 尚未定稿，当前版本未接入。

---

## 软件架构

```
task/
├── Bootloader/            Bootloader：固件头校验 + W25Q16 → 内部 Flash 搬运
├── Core/
│   ├── Src/
│   │   ├── Communication/ RS485 · Modbus · W5500 · ESP_AT/ESP_LINK/ESP_SNTP · LOG · W25Q16 · WifiStore
│   │   ├── APP/           APP_TempHumiPoll · APP_LVGL · APP_MQTT · APP_SDTest
│   │   ├── UI/            AnyUI 导出界面 + status_bar + custom_event
│   │   ├── LVGL/          lv_port_disp / lv_port_indev
│   │   └── Utils/         SD.c（FatFs 封装）· CRC32 · FwHeader
│   └── Inc/               board_flash_map.h（Flash 地址唯一来源）
├── FreeRTOS/              内核源码
├── lvgl/                  LVGL 9.2.2
├── MDK-ARM/               FreeRTOS_F407VET6.uvprojx（App）· Bootloader.uvprojx
└── tools/                 字体生成、AnyUI 导出后处理脚本
```

分层原则：`Communication/` 只做协议与链路，`APP/` 负责任务与业务，
`Utils/` 提供落盘与校验，**Flash 地址一律从 `board_flash_map.h` 取**。

---

## FreeRTOS 设计

9 个任务全部 `xTaskCreateStatic` 静态创建，tick 1 kHz，抢占式 + 同优先级 1 ms 时隙轮转，
`configMAX_PRIORITIES = 5`（合法 0~4），堆仅 2 KB。

| 任务 | 优先级 | 栈 | 周期 | 职责 |
|---|---|---|---|---|
| `W5500_Task` | **4** | 2 KB | 50 ms | socket 收发 + 日志泵（TCP 日志消费者） |
| `lvgl` | 3 | 6 KB | 5~100 ms | LVGL 刷新、触摸事件 |
| `ESP12S_Task` | 3 | 4 KB | 10 ms / 100 ms | AT 事务、链路状态机、OTA 通道 |
| `TempHumiPoll` | 3 | 1.5 KB | 2 s | Modbus 采集、分钟均值、写卡 |
| `Tmr Svc` | 2 | 1 KB | 内核 | 软件定时器服务 |
| `task1` | 1 | 3 KB | 5 s | SD 挂载、表头校验、WiFi 记忆加载 |
| `MQTT_Task` | 1 | 3 KB | 5 s（OTA 可打断） | MQTT 连 / 断 / 发布 |
| `start_task` | 1 | 1 KB | 一次性 | 批量创建任务后自删 |
| `Idle` | 0 | 0.5 KB | 常驻 | 空闲 |

共享资源按临界区代价分级保护：

| 资源 | 机制 | 理由 |
|---|---|---|
| SPI1（TFT + W25Q16） | **递归互斥量** + 优先级继承 | 事务几十毫秒，必须阻塞等待；驱动有嵌套需求，递归版避免自己等自己 |
| AT 串口事务 | 互斥量 + 非阻塞试锁（`ESP_AtTryLock`） | 从发指令到收应答整段互斥，避免 URC 排空抢走 `OK`/`ERROR` |
| SD 卡 | 互斥量（`_FS_REENTRANT = 0`） | FatFs 非线程安全，串行化三个任务的卡访问 |
| RS485 DMA | 二值信号量（ISR Give / 任务带超时 Take） | 把阻塞轮询改为让出 CPU |
| 日志输出 | **关中断临界区 + 1 KB 环形缓冲** | 逐字符高频写入、可能落在故障钩子里，ISR 不能取互斥量 |

---

## 快速开始

1. 环境：Keil MDK 5（**AC5 编译器**）+ STM32F4 DFP；串口 / ST-Link 驱动。
2. WiFi 凭证：复制 `task/Core/Inc/Communication/wifi_config.h.example` 为同目录
   `wifi_config.h` 并填入 SSID / 密码（真实值不进版本库）。
3. App 工程：打开 `task/MDK-ARM/FreeRTOS_F407VET6.uvprojx`，Rebuild。
4. Bootloader：打开 `task/MDK-ARM/Bootloader.uvprojx`，烧到 `0x08000000`；
   App 烧到 `0x08004000`，之后升级走 OTA 即可。
5. ESP-12S 固件：**只能用安信可 1112 号（4 MB）**，乐鑫官方只发 2 MB 版，应用永远加载不了。

> **不要点 CubeMX 的 Generate Code**：会重写 `.uvprojx`，把外设初始化插到 `RS485_Init()` 之前。
> 需要改外设时手工改 `.ioc` 与生成代码的 `USER CODE` 区。

---

## Flash 分区

| 介质 | 区域 | 地址 / 大小 |
|---|---|---|
| 内部 Flash | Bootloader | `0x08000000`，16 KB（S0） |
| 内部 Flash | App | `0x08004000`，496 KB（S1~S7） |
| W25Q16 | 元数据（独占扇区） | `0x000000`，4 KB |
| W25Q16 | OTA 暂存 | `0x001000`，1020 KB |
| W25Q16 | 固件备份 | `0x100000`，1 MB（预留，回滚未启用） |

地址唯一来源：`task/Core/Inc/board_flash_map.h`（含 `#if` 编译期自检）。

---

## 已知限制

- **SD 当前只跑 1-bit**：4-bit 切不过去，排查方向是 D1~D3 接线；`SDIO_CK = 12 MHz`。
- **OTA 回滚未实现**：W25Q16 的 1 MB 备份区空着。
- **MQTT 业务仅手动验证**，未做长稳与异常注入测试。
- 多任务 `printf` 的**行原子性未保证**：逐字符写入环冲，被高优先级任务打断时日志行会串行。
- RAM 余量紧（IRAM1 约 1.6 KB），新增任务或缓冲前先看 map。

---

## 文档

| 文档 | 内容 |
|---|---|
| [项目文档](项目文档.md) | 总览、硬件、引脚总表、文档索引 |
| [OTA 全链路](docs/OTA-全链路技术文档.md) | 分区、协议、接收、搬运、透传、排障 |
| [显示子系统](docs/显示子系统技术文档.md) | TFT / 触摸、LVGL 链路、刷新优化、AnyUI 导入 |
| [W5500 以太网](docs/W5500-以太网技术文档.md) | BSB 布局差异、SPI 帧、寄存器、状态机 |
| [RS485 Modbus](docs/RS485-Modbus技术文档.md) | 硬件、DMA 收发、CRC16、帧解析、字节序 |
| [SD 卡](docs/SD卡技术文档.md) | SDIO 接线、PLL48 前提、时钟分频、FatFs 取舍 |
| [Keil 工程与工具链](docs/Keil工程与工具链技术文档.md) | uvprojx 陷阱、下载算法、脚本清单、错误对照 |
| [移植进度](task/移植进度.md) | 阶段性进度与结论留档 |

---

## 说明

个人学习 / 工程实践项目，硬件为自制核心板 + 外围模块。
文档里的结论均来自实测，出现的"事故记录"保留原始现象与最终归因，便于复盘。
