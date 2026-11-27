# SD 卡（SDIO 4-bit）技术文档

> 适用：STM32F407VET6 + 板载 microSD 座（原理图 U5）
> 状态：**接线已核对、时钟前提已满足，驱动尚未落地**（规划用于温湿度历史记录）
> 与 W5500 / RS485 无引脚交集

---

## 0. 一句话

板上是**标准 SDIO 4-bit 接法**，一根线都不用改；两个前提要注意：
**PLL48CLK 必须是 48 MHz**（现在已满足）、**板上没有上拉电阻**（先低速跑，不稳再飞电阻）。
**卡检测（CD）没引到 MCU**，程序里按"卡常驻"处理。

---

## 1. 接线（从原理图 U5 读出，已核对）

| 座子脚 | 信号 | STM32 | SDIO 复用 |
|---|---|---|---|
| 1 | DAT2 | **PC10** | SDIO_D2 |
| 2 | DAT3 | **PC11** | SDIO_D3 |
| 3 | CMD | **PD2** | SDIO_CMD |
| 4 | VDD | 3.3V + C19 100nF 去耦 | — |
| 5 | CLK | **PC12** | SDIO_CK |
| 6 | VSS | GND | — |
| 7 | DAT0 | **PC8** | SDIO_D0 |
| 8 | DAT1 | **PC9** | SDIO_D1 |
| 9 | CD | 只经 R21(1M) 下拉到 GND，**未接 MCU** | — |

- PC8~PC12 + PD2 在工程里**全空**，无冲突 ✅
- **CD 未接** → 不要写"等卡插入"的逻辑，也不要靠 CD 判断卡在不在

---

## 2. 时钟前提：PLL48CLK 必须 48 MHz

SDIO 的时钟源是 **PLL48CLK（PLLQ 输出）**，规范要求 **48 MHz**。

当前配置（`Core/Src/main.c` → `SystemClock_Config`）：

```c
OscillatorType = HSE,  HSEState = RCC_HSE_ON
PLLSource = HSE, PLLM = 4, PLLN = 168, PLLP = DIV2, PLLQ = 7
```

计算：`HSE 8 MHz / 4 = 2 MHz`（PLL 输入）→ `× 168 = 336 MHz`（VCO）→
`SYSCLK = 336/2 = 168 MHz`、`PLL48CLK = 336/7 = 48 MHz` ✅

> **历史坑**：早期用的是 HSI 16 MHz + `PLLQ = 4`，`PLL48CLK` 只有 32 MHz（不合法），
> SDIO 直接不工作。切到 HSE 8 MHz 后 `PLLQ=7` 正好 48 MHz，这个问题已经不存在了。
> **以后任何改主频的动作，都要顺手验一次 PLLQ**：`PLL48 = VCO / Q`，必须等于 48。

---

## 3. SDIO 时钟怎么算

F4 的公式是：

```
SDIO_CK = SDIOCLK / (ClockDiv + 2)     ← 不是 /(2×ClockDiv)
```

| 阶段 | ClockDiv | SDIO_CK |
|---|---|---|
| 卡识别（HAL 内部固定 `SDIO_INIT_CLK_DIV` = 118） | 118 | 400 kHz ✅ 规范要求 ≤400k |
| **正常工作（推荐）** | **0** | **24 MHz** |
| 降速备选 | 1 / 2 / 6 | 16 / 12 / 6 MHz |

4-bit @24 MHz 理论 12 MB/s，实测写 2~5 MB/s，记温湿度绰绰有余。

---

## 4. 工程要补什么

1. CubeMX 里把 SDIO 选成 **4-bit + SD 卡模式**（不是 MMC、不是 1-bit）
2. 生成后把 `sdio.c` / `sd_diskio.c`（若上 FatFS）手工加进 Keil 对应分组
3. ⚠ **不要点 Generate Code**——会覆盖 `.uvprojx`，把手工加的 FreeRTOS/APP/UI 分组清掉
4. NVIC 优先级按工程约定：**≥6**（能调 `FromISR` API）

---

## 5. 最小验证阶梯（先别碰文件系统）

| 步 | 动作 | 判据 |
|---|---|---|
| 1 | `HAL_SD_Init()` | 返回 `HAL_OK`，`hsd.CardType` 是 SDHC/SDSC |
| 2 | 读卡信息 | `CardCapacity`、`CardBlockSize = 512`、`RCA`、`CardVersion` 合理 |
| 3 | **读 0 号块** | `HAL_SD_ReadBlocks(&hsd, buf, 0, 1, 1000)`，`buf` 里是 MBR 签名 `55 AA`（偏移 510/511） |

第 3 步通过 = **命令通路 + 数据通路全通**，这时才值得往上搭文件系统或数据记录。

---

## 6. 上拉电阻：板上没有，先低速跑

SD 规范要求 CMD 与 DAT0~DAT3 各接 **10~47 kΩ 上拉到 3.3V**，U5 这一块只有去耦电容，**没有上拉**。

| 现状 | 后果 |
|---|---|
| 只有 MCU 内部上拉（约 40 kΩ） | 400 kHz 识别、≤12 MHz 通常能跑 |
| 24 MHz 4-bit 高速 | 可能偶发 CRC 错、写不进、卡掉线 |

**处理顺序**：先按 24 MHz 跑 → 出错降 `ClockDiv=2`（12 MHz）复测 → 12 MHz 还不稳，
就在 CMD + 4 根 DAT 上飞 10 kΩ 上拉（共 5 个电阻）。

---

## 7. FatFS 要不要上

| | A：裸 `HAL_SD`（推荐先用） | B：CubeMX + FatFS |
|---|---|---|
| 能力 | 按 512 B 扇区读写，没有文件名 | `f_open/f_write`，卡插电脑能直接看 |
| 工作量 | 2 个 .c | 十几个文件 + `sd_diskio.c` + `ffconf.h` |
| 风险 | 低 | 手工加文件多；且**必须避开 Generate Code** |
| 适合 | 固定格式的数据记录（自己定块头） | 需要 PC 直接读、要可读日志文件 |

**建议**：先用裸驱动把"写第 N 块 → 读回比对 → 断电重读"跑通，再决定要不要 FatFS。
温湿度 1 分钟一条、必须**攒满 512 B 扇区再写**（32 条 ≈ 32 分钟），否则会写废卡。

---

## 8. 资源占用

| 资源 | 用途 | 冲突 |
|---|---|---|
| SDIO 外设 | 4-bit | 无 |
| PC8~PC12、PD2 | SDIO 信号 | 工程当前全空 ✅ |
| DMA2 Stream3 / Stream6 | SDIO RX / TX | 现有 DMA2 Stream2/7（USART1）占用，**Stream3/6 空** ✅ |

`HAL_SD_ReadBlocks` 内部就用 DMA2_Stream3，不需要另外配 DMA 中断。

---

## 9. 遗留

| 项 | 说明 |
|---|---|
| 驱动未落地 | 接线与时钟前提已确认，代码还没写 |
| 上拉缺失 | 高速下可能不稳，先低速 |
| 卡在位检测 | CD 未接，只能靠 `HAL_SD_Init` 失败来判断 |
| 掉电保护 | FAT 在断电时可能损坏当天文件，长期记录建议裸扇区 + 自定块头 |
