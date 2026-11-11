# TFT 触摸屏驱动实现与点亮实录

| 项 | 内容 |
|---|---|
| 适用工程 | `FreeRTOS_F407VET6`（STM32F407VET6 + HAL + FreeRTOS） |
| 涉及代码 | `Core/Src/LCD.c`、`Core/Inc/LCD.h` |
| 目标器件 | ILI9488（MSP3520 模块，480×320，4-wire SPI） |
| 文档状态 | **显示已点亮**（四色刷屏验证通过）；触摸与画点/字符尚未实现 |
| 版本 | v1.0（2026-11-11） |
| 对应提交 | `36d2200` |

> 配套文档：`docs/TFT触摸屏-硬件与接口技术文档.md`（引脚定义、接线方案、XPT2046 原理、T_DIN/T_DO 命名陷阱）。
> 本文只讲**软件怎么写的、踩了什么坑、数据是多少**。

---

## 1. 分层结构

```
LCD_Demo()            演示/自检：读 ID、初始化、刷三色
   ├── LCD_Init()     初始化序列（87 字节，含 120ms 等待）
   ├── LCD_Reset()    硬件复位：RST 低 100ms → 高 50ms
   ├── LCD_ReadID()   读 RDDID(0x04)，**目前返回错误值，见 6 节**
   ├── LCD_Fill()     整屏填充，走窗口机制
   │     └── SPI_WritePixels()   批量发送，64 像素/次
   ├── LCD_SetWindow()  CASET / RASET / RAMWR
   └── LCD_WR_REG() / LCD_WR_DATA()   命令/数据（DC 控制）
         └── SPI_RW()   单字节收发（HAL_SPI_TransmitReceive）
```

| 文件 | 行数 | 职责 |
|---|---|---|
| `Core/Src/LCD.c` | 约 300 | 全部实现，含 DWT 延时 |
| `Core/Inc/LCD.h` | 约 60 | 引脚宏、颜色常量、函数声明 |

**没有引入 `GUI.c`。** 商家那份 `USER/GUI.c` 里的画线、画矩形、显示字符都依赖 `LCD_DrawPoint()`，等画点实现后再搬。

---

## 2. SPI 传输层

### 2.1 单字节收发

```c
static uint8_t SPI_RW(uint8_t dat)
{
    uint8_t rx = 0;
    HAL_SPI_TransmitReceive(&hspi1, &dat, &rx, 1, 100);
    return rx;
}
```

**这里必须用 HAL 调用，不能改写成寄存器直操。** 原因见 2.3。

### 2.2 ★ 批量发送：刷屏性能的关键

`LCD_Fill()` 一次要写 480×320 = **153600 个像素**，每像素 3 字节（RGB666），合计 **460800 字节**。

如果每字节调一次 `SPI_RW()`，就是 **46 万次 `HAL_SPI_TransmitReceive()` 调用**。HAL 每次调用要做参数检查、状态机切换、使能外设、超时判断，开销 2~10 μs，累计 **每色 4.6 秒**。

改成批量：

```c
static void SPI_WritePixels(uint8_t r, uint8_t g, uint8_t b, uint32_t px)
{
    uint8_t buf[192];                       /* 64 个像素 */
    uint32_t i;
    for (i = 0; i < 64U; i++) {
        buf[i * 3U + 0U] = r;
        buf[i * 3U + 1U] = g;
        buf[i * 3U + 2U] = b;
    }
    while (px >= 64U) {
        HAL_SPI_Transmit(&hspi1, buf, 192, 200);
        px -= 64U;
    }
    if (px > 0U) {
        HAL_SPI_Transmit(&hspi1, buf, (uint16_t)(px * 3U), 200);
    }
}
```

调用次数从 460800 → **2400**。

| 方式 | 函数调用次数 | 刷一色耗时 |
|---|---|---|
| 逐字节 `HAL_SPI_TransmitReceive` | 460800 | **≈ 4.6 s** |
| 批量 192 字节 `HAL_SPI_Transmit` | 2400 | **≈ 0.36 s** |

理论值：460800 字节 × 8 bit ÷ 10.5 MHz = **351 ms**，实测 0.36 s，基本贴着 SPI 物理极限 —— 说明瓶颈已经不在 CPU，而在 SPI 时钟。

### 2.3 ★ 为什么手写寄存器版会卡死

曾把 `SPI_RW` 改成：

```c
while ((SPI1->SR & SPI_SR_TXE) == 0U) { }
*(volatile uint8_t *)&SPI1->DR = dat;
while ((SPI1->SR & SPI_SR_RXNE) == 0U) { }   /* ← 死在这里 */
return *(volatile uint8_t *)&SPI1->DR;
```

结果**屏幕彻底不显示**。

根因：**STM32F4 的 `HAL_SPI_Init()` 结尾是 `__HAL_SPI_DISABLE()`**，使能动作藏在 `HAL_SPI_TransmitReceive()` 内部每次都自己做一次 `__HAL_SPI_ENABLE()`。

所以 `MX_SPI1_Init()` 返回之后，SPI1 实际处于 **DISABLE** 状态。此时手写版本写 `DR` 不会产生任何时钟，`RXNE` 永远不置位 → 死循环。

> **教训**：HAL 里"看起来多余"的动作往往有原因。改成寄存器直操之前，先读一遍被替换函数的源码。

### 2.4 速度切换

```c
void LCD_SetSpeed(uint8_t fast)
{
    __HAL_SPI_DISABLE(&hspi1);
    hspi1.Init.BaudRatePrescaler = fast ? SPI_BAUDRATEPRESCALER_8      /* 10.5 MHz 写 */
                                        : SPI_BAUDRATEPRESCALER_16;    /* 5.25 MHz 读 */
    HAL_SPI_Init(&hspi1);
    __HAL_SPI_ENABLE(&hspi1);
}
```

ILI9488 手册：写周期最小 50 ns（20 MHz），读周期最小 150 ns（**6.7 MHz**）。所以读操作必须降速，否则读回垃圾。

---

## 3. ★ 延时：为什么放弃 HAL_Delay

### 3.1 实测故障

`LCD_Reset()` 第一次用 `HAL_Delay(10)`，程序**永久卡死**。

加诊断打印后得到决定性数据：

```
[D1] DWT ready
[T] HAL_tick before = 1
[T] HAL_tick after  = 1
```

`HAL_GetTick()` 前后都是 **1** —— `uwTick` 从 `HAL_Init()` 之后只加过一次，再没动过。`HAL_Delay()` 的实现是 `while ((HAL_GetTick() - tickstart) < wait)`，tick 不动就永远出不来。

**这个工程里 `HAL_Delay` 从来没有被真正执行过**，所以问题一直潜伏：

| 文件 | `HAL_Delay` 使用 |
|---|---|
| `RS485.c` | 零处（用 DMA + FreeRTOS 延时） |
| `W5500.c` | 一处 `HAL_Delay(1)`，但 `W5500_Init()` 在 `main.c` 里是**注释掉的** |
| `FreeRTOS_main.c`、`APP/*.c` | 零处 |

### 3.2 解法：DWT 周期计数器

Cortex-M4 内核自带 `DWT->CYCCNT`，每个 CPU 周期 +1，168 MHz 下约 25.5 秒回绕一次。**不占外设、不吃中断、不依赖任何 RTOS 或 HAL 状态**。

```c
void Delay_Init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* 使能 DWT */
    DWT->CYCCNT = 0;
    DWT->CTRL  |= DWT_CTRL_CYCCNTENA_Msk;             /* 启动周期计数器 */
}

void Delay_Us(uint32_t us)
{
    uint32_t start = DWT->CYCCNT;
    uint32_t ticks = us * (SystemCoreClock / 1000000U);
    while ((DWT->CYCCNT - start) < ticks) { }
}

void Delay_Ms(uint32_t ms)
{
    while (ms--) { Delay_Us(1000); }
}
```

`Delay_Init()` 必须在任何 `Delay_*` 之前调用一次。

### 3.3 遗留：HAL 时基仍是坏的

DWT 只是绕开，**没修好**。`HAL_Delay` 在工程里依然是"调用即卡死"。

根因未查明，已知事实：

- HAL 时基源是 **TIM1**（`stm32f4xx_hal_timebase_tim.c`），不是 SysTick
- `HAL_InitTick()` 里 `HAL_TIM_Base_Start_IT(&htim1)` + `HAL_NVIC_EnableIRQ(TIM1_UP_TIM10_IRQn)` 都有
- `stm32f4xx_it.c` 里 `extern TIM_HandleTypeDef htim1;` 与 `HAL_TIM_IRQHandler(&htim1)` 也对
- 但中断只触发了一次（tick 从 0 到 1 后停住）

⚠ **任何新代码都不要用 `HAL_Delay`**，包括 `W5500_Init()` 里那行 `HAL_Delay(1)` —— 目前它是注释状态，一旦打开就会卡死。

---

## 4. 初始化序列

完整 87 字节见硬件文档**附录 A**，这里只记三个容易出错的点：

| 命令 | 值 | 说明 |
|---|---|---|
| `0x3A` | `0x66` | 18 bit RGB666，**每像素 3 字节**。改 `0x55` 可走 RGB565（2 字节/点，省 1/3 带宽） |
| `0x36` | `0x08` | MADCTL：BGR=1，竖屏 320×480。若要横屏改成 `0x68` |
| `0x11` | — | Sleep Out，之后**必须等 120 ms** 才能发 `0x29` |

`0x36` 的 BGR 位（bit3）决定 R/B 是否互换。如果刷红色时屏幕显示蓝色，就是这个位配反了 —— 目前实测**颜色正确**，保持 `0x08`。

---

## 5. 窗口与填充

```c
void LCD_SetWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    LCD_WR_REG(0x2A);                    /* CASET 列地址 */
    LCD_WR_DATA(x0 >> 8);  LCD_WR_DATA(x0 & 0xFF);
    LCD_WR_DATA(x1 >> 8);  LCD_WR_DATA(x1 & 0xFF);
    LCD_WR_REG(0x2B);                    /* RASET 行地址 */
    LCD_WR_DATA(y0 >> 8);  LCD_WR_DATA(y0 & 0xFF);
    LCD_WR_DATA(y1 >> 8);  LCD_WR_DATA(y1 & 0xFF);
    LCD_WR_REG(0x2C);                    /* RAMWR 准备写显存 */
}
```

★ **`LCD_Fill` 只在整屏开始/结束时各动一次 CS**：

```c
LCD_CS_L();
LCD_DC_H();
SPI_WritePixels(r, g, b, 480 * 320);
LCD_CS_H();
```

商家 demo 是每个字节都翻一次 CS（全屏 46 万次 GPIO 翻转），那是纯浪费。

---

## 6. 读 ID 的异常（未解决）

| 项 | 值 |
|---|---|
| 期望 | `0x009488` |
| 实测 | **`0x403300`** |
| 读法 | `0x04`(RDDID) 后读 4 字节，丢第 1 个 dummy |
| 速度 | 5.25 MHz（`/16`） |

`0x403300` 不是随机噪声（`40 33 00` 三个字节都很整齐），但和 `0x009488` 对不上任何移位关系。三种可能：

1. **PB4 上说话的不是屏幕** —— 板载 W25Q16 的 SO 也并在这根线上。虽然 `PB0`(`W25_CS`) 已配成输出高，但若硬件连接有问题，W25Q16 仍可能在应答
2. **MISO 缺上拉** —— 商家 demo 的 SPI 引脚配置是 `GPIO_PuPd_UP`，本工程是 `GPIO_NOPULL`；XPT2046/ILI9488 在 CS 高时 SDO 是高阻
3. **读时序相位差半拍** —— 首位丢失导致整体错位（但手动移位对不上）

**不影响显示**：初始化全流程是纯写操作，ID 只用于自检。优先级排在画点/字符之后。

---

## 7. 点亮过程的故障排查实录

从"上电无任何反应"到"四色刷屏"，按顺序排除的故障：

| # | 现象 | 根因 | 解法 |
|---|---|---|---|
| 1 | 编译报 `L6200E: SVC_Handler multiply defined` | CubeMX 生成了 `SVC_Handler`/`PendSV_Handler` 空实现，与 FreeRTOS `port.c` 经宏映射后的同名符号冲突 | `it.c` 里用 `#if 0` 注释掉（CubeMX 再生成会回来，需复检） |
| 2 | 串口只打一行就停，不重启 | `HAL_Delay` 卡死（`uwTick` 停在 1） | 改用 DWT 延时 |
| 3 | 刷一色要 4.6 秒 | 46 万次 `HAL_SPI_TransmitReceive` | 批量发送 |
| 4 | 改寄存器直操后彻底不显示 | `HAL_SPI_Init()` 结尾 `__HAL_SPI_DISABLE()`，`SPE=0` 导致等不到 `RXNE` | 退回 HAL 调用 |
| 5 | 主栈 1 KB | `printf` + `HAL_UART_Transmit` 调用深 | `Stack_Size` 0x400 → 0x1000 |

### ★ 一个判断错误要记下来

中途根据手机拍摄的视频截图判断"屏幕显示纯蓝 = 刷色成功"，据此推断"写通路完全正常"，方向走偏了一轮。

**实际只是背光**。手机拍液晶屏会把背光拍成偏蓝，**截图不能作为颜色证据**。判断屏幕是否真的在显示内容，应当以串口阶段标记 + 肉眼直接观察为准。

---

## 8. 性能现状

| 指标 | 值 |
|---|---|
| SPI 时钟（写 / 读） | 10.5 MHz / 5.25 MHz |
| 单色全屏耗时 | ≈ 0.36 s |
| 理论极限（10.5 MHz，460800 字节） | 351 ms |
| CPU 占用 | **100%**（阻塞式发送，全程卡在 `HAL_SPI_Transmit` 里） |
| Flash / RAM 占用 | 22.6 KB / 88.8 KB |

**CPU 全程被占**是目前最大的短板。上 SPI+DMA 后：

- 刷一屏可降到 ≈ 0.35 s 且 CPU 零占用（DMA 后台搬）
- 对 FreeRTOS 多任务意义很大：现在的 0.36 秒里 RS485 采集和 W5500 都会停摆

---

## 9. 遗留问题清单

| # | 问题 | 影响 | 优先级 |
|---|---|---|---|
| 1 | `HAL_Delay` 坏（TIM1 时基只触发一次中断） | 任何调用都会静默卡死 | 高（现在是隐患） |
| 2 | 刷屏占 CPU 全程 | 阻塞 RS485 / W5500 | 中（上 DMA） |
| 3 | ID 读回 `0x403300` | 无法自检，不影响显示 | 低 |
| 4 | 18 bit 模式（每像素 3 字节） | 比 RGB565 慢 1/3 | 低（改 `0x3A=0x55`） |
| 5 | 画出点、字符、图形 | 无法显示业务数据 | 高（下一步） |
| 6 | 触摸完全未实现 | 无法交互 | 中 |

---

## 10. 下一步

1. **画点 `LCD_DrawPoint()`** —— 窗口设成 1×1，写 3 字节
2. **字符显示** —— 取模 + 描点，或搬商家 `GUI.c` 里的 `GUI_ShowCHA` 系列
3. **清理调试代码** —— 删掉 `LCD_Demo()` 里的 `[S*]`/`[D*]` 标记和三轮循环
4. 接业务数据 —— 把 RS485 采到的温湿度、火焰状态显示上去
5. 修 `HAL_Delay`（TIM1 链路）
6. 触摸（XPT2046 软件 SPI + 四点校准）
