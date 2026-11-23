/**
  ******************************************************************************
  * @file    LCD.c
  * @brief   ILI9488 3.5" TFT（MSP3520 / 320x480 / SPI1）屏驱动
  *
  *  ============================ 精读指引 ============================
  *  这个文件只做一件事：**把字节送到屏上，并让屏正确显示**。
  *  它是 LVGL 的"底座"——LVGL 不关心 SPI 怎么翻转，它只要求你能做到：
  *
  *      1) 告诉屏"我要写哪一块区域"      -> LCD_SetWindow()
  *      2) 把这块区域的像素连续送进去    -> 自己写个 SPI 发送 + CS/DC 控制
  *
  *  所以读这个文件时，请把注意力放在这两件事上，其余（初始化表）当"配好就不用动"的部分。
  *
  *  建议的阅读顺序（由浅入深）：
  *      ① LCD_WR_REG / LCD_WR_DATA  —— 命令和数据是怎么区分的（DC 引脚）
  *      ② LCD_SetWindow             —— 窗口机制，为什么发完 0x2C 就能连写像素
  *      ③ LCD_Fill                  —— 一次开窗 + 连续灌像素，性能的关键
  *      ④ LCD_Init                  —— 初始化表，重点只看 0x36 和 0x3A 两条
  *      ⑤ 其余（延时 / 读ID / 复位）—— 排障时才需要
  *
  *  ⚠ 一个必须知道的坑：
  *     本文件的 Delay_Ms() 依赖 DWT 周期计数器，而 DWT 必须先由 Delay_Init() 使能。
  *     LCD_Init() 内部**没有**调用 Delay_Init()，所以调用 LCD_Init() 之前必须先调 Delay_Init()，
  *     否则 Delay_Us() 里的 while 循环永远不退出（CYCCNT 恒为 0），程序会静默卡死。
  ******************************************************************************
  */

#include "LVGL/LCD.h"
#include "LVGL/lcd_cfg.h"
#include "spi.h"
#include <stdio.h>

/* ==========================================================================
 * 一、微秒级延时：用 DWT 周期计数器，不依赖任何中断
 *
 * 为什么不用 HAL_Delay()：
 *   HAL_Delay() 靠 SysTick 中断累加 uwTick。在 FreeRTOS 里 SysTick 被内核接管，
 *   而且初始化早期中断可能还没开，用它做屏的精确短延时不可靠。
 *   DWT（Data Watchpoint and Trace）是 Cortex-M 内核自带的一个周期计数器，
 *   直接读寄存器就能得到"CPU 跑了多少个时钟"，纯软件轮询，任何上下文都能用。
 * ========================================================================== */

/**
  * @brief  使能 DWT 周期计数器。
  * @note   只做两件事：
  *         1) DEMCR.TRCENA = 1  —— 打开跟踪单元总开关（不打开 DWT 寄存器不可用）
  *         2) DWT.CYCCNTENA = 1 —— 让 CYCCNT 开始计数
  *         这是一个"前置条件"，没调它，后面的 Delay_Us() 会死循环。
  */
void Delay_Init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* 打开跟踪单元总开关 */
    DWT->CYCCNT = 0;                                   /* 计数器清零 */
    DWT->CTRL  |= DWT_CTRL_CYCCNTENA_Msk;              /* 开始计数 */
}

/**
  * @brief  微秒级忙等延时。
  * @param  us 要延时的微秒数
  * @note   原理：把微秒换算成 CPU 周期数，然后死等 CYCCNT 差值到量。
  *         SystemCoreClock = 168000000 时，1us = 168 个周期。
  *         CYCCNT 是 32 位，168MHz 下约 25.6 秒溢出一次；
  *         这里用无符号减法 (CYCCNT - start) 天然能跨越溢出点，所以不必额外处理。
  */
void Delay_Us(uint32_t us)
{
    uint32_t start = DWT->CYCCNT;
    uint32_t ticks = us * (SystemCoreClock / 1000000U);

    while ((DWT->CYCCNT - start) < ticks) { }
}

/**
  * @brief  毫秒级延时（循环调用 Delay_Us）。
  * @note   阻塞式，不要在大循环里用它等很久，会让 CPU 白转。
  */
void Delay_Ms(uint32_t ms)
{
    while (ms--) { Delay_Us(1000); }
}

/* ==========================================================================
 * 二、SPI 底层：收发一个字节
 * ========================================================================== */

/**
  * @brief  SPI1 全双工收发一个字节。
  * @param  dat 要发送的字节
  * @retval 同时收到的字节（本工程在写命令/写数据时用不到，读 ID 时用）
  * @note   为什么用 TransmitReceive 而不是 Transmit：
  *         STM32 的 SPI 是"全双工"外设 —— 只要你产生时钟，数据就会同时进和出。
  *         HAL_SPI_Transmit() 在某些 HAL 版本里会在结束时把 SPE 清零（关闭 SPI），
  *         而 SPI 一旦被关闭，接收移位寄存器就不再工作，读操作会永远等不到 RXNE。
  *         用 TransmitReceive 它能保证"时钟持续产生、收和发同步完成"，读 ID 才不会卡住。
  *
  *         注意：这是"一个字节一次 HAL 调用"，效率不高（HAL 内部有状态机开销）。
  *         所以下面 SPI_WritePixels() 才会攒成 192 字节一次发。
  */
static uint8_t SPI_RW(uint8_t dat)
{
    uint8_t rx = 0;

    /* 超时 100ms：正常一个字节 10.5MHz 下只要 0.8us，100ms 是给"卡死时能退出"用的 */
    HAL_SPI_TransmitReceive(&hspi1, &dat, &rx, 1, 100);

    return rx;
}

/**
  * @brief  批量刷同一个颜色的像素（RGB888，每像素 3 字节）。
  * @param  r/g/b 颜色分量（已经展开成 8 位）
  * @param  px    像素个数
  * @note   为什么要攒成 192 字节再发：
  *         如果每像素调一次 HAL_SPI_Transmit，HAL 的状态机开销会占掉大部分时间，
  *         192 字节一次发能把"每字节的固定开销"摊薄，实测快 3~5 倍。
  *
  *         192 = 64 像素 x 3 字节，为什么是 64：
  *         - 太小（如 16）开销还是明显
  *         - 太大（如整屏）局部数组会吃掉几百 KB 栈
  *         64 是这个屏 + 这个 HAL 下比较平衡的值。
  */
#if !LCD_PIXEL_RGB565
/* 18bit 专用：16bit 模式下不编译，免得白占 Flash 还报"未使用"警告 */
static void SPI_WritePixels(uint8_t r, uint8_t g, uint8_t b, uint32_t px)
{
    uint8_t buf[192];
    uint32_t i;

    /* 先把 64 个像素的颜色铺进缓冲区，后面循环直接发同一块内存 */
    for (i = 0; i < 64U; i++)
    {
        buf[i * 3U + 0U] = r;
        buf[i * 3U + 1U] = g;
        buf[i * 3U + 2U] = b;
    }

    /* 满 64 像素就整块发 */
    while (px >= 64U)
    {
        HAL_SPI_Transmit(&hspi1, buf, 192, 200);
        px -= 64U;
    }

    /* 最后不足 64 像素的部分，按实际字节数发（px * 3） */
    if (px > 0U)
    {
        HAL_SPI_Transmit(&hspi1, buf, (uint16_t)(px * 3U), 200);
    }
}
#endif /* !LCD_PIXEL_RGB565 */

/**
  * @brief  切换 SPI1 速率。
  * @param  fast 1 = 写屏速率；0 = 读屏速率
  * @note   写周期 50ns ≈ 20MHz 上限，读周期 150ns ≈ 6.7MHz，所以读必须降速，
  *         否则读回来是垃圾数据。分频值在 LVGL/lcd_cfg.h，别在这儿写死。
  *
  *         SPI1 挂 APB2 = 84MHz：/8 = 10.5MHz，/4 = 21MHz，/2 = 42MHz，/16 = 5.25MHz。
  *         改速率必须：关 SPI -> 改参数 -> 重新 Init -> 开 SPI。
  */
void LCD_SetSpeed(uint8_t fast)
{
    __HAL_SPI_DISABLE(&hspi1);                    /* 改配置前必须先关外设 */

    hspi1.Init.BaudRatePrescaler = fast ? LCD_SPI_WRITE_PRESCALER
                                        : LCD_SPI_READ_PRESCALER;

    HAL_SPI_Init(&hspi1);                          /* 按新参数重新初始化 */
    __HAL_SPI_ENABLE(&hspi1);
}

/* ==========================================================================
 * 三、写命令 / 写数据：区别只在 DC 引脚
 *
 * 8080/SPI 屏的约定：
 *      DC = 0  这一个字节是"命令"（让屏执行某个动作）
 *      DC = 1  这一个字节是"数据"（命令的参数，或者像素）
 * 同一个字节 0x2C，DC=0 时屏理解成"准备写显存"，DC=1 时就只是普通数据。
 * ========================================================================== */

/**
  * @brief  向屏发一个命令字节。
  * @note   CS 拉低 -> DC 拉低 -> 发字节 -> CS 拉高。
  *         CS 在每次操作后都拉高，是因为本工程用"短事务"模式；
  *         连续刷像素时才会把 CS 一直压住（见 LCD_Fill）。
  */
static void LCD_WR_REG(uint8_t cmd)
{
    LCD_CS_L();
    LCD_DC_L();          /* DC = 0：告诉屏"接下来是命令" */
    SPI_RW(cmd);
    LCD_CS_H();
}

/**
  * @brief  向屏发一个数据字节（命令参数）。
  */
static void LCD_WR_DATA(uint8_t dat)
{
    LCD_CS_L();
    LCD_DC_H();          /* DC = 1：告诉屏"接下来是数据" */
    SPI_RW(dat);
    LCD_CS_H();
}

/* ==========================================================================
 * 四、硬件复位与读 ID
 * ========================================================================== */

/**
  * @brief  硬件复位：给屏的 RST 引脚一个"低-高"脉冲。
  * @note   ILI9488 要求复位低电平至少保持 10us，这里保守给 100ms。
  *         复位后必须等 120ms 以上才能发 Sleep Out（0x11），这里给 50ms + 后面的流程覆盖。
  */
void LCD_Reset(void)
{
    LCD_RST_H();
    Delay_Ms(10);
    LCD_RST_L();        /* 拉低：屏进入复位状态 */
    Delay_Ms(100);
    LCD_RST_H();        /* 拉高：复位结束，屏开始内部初始化 */
    Delay_Ms(50);
}

/**
  * @brief  读 ILI9488 的 ID（RDDID，命令 0x04）。
  * @retval 24 位 ID，本屏应该是 0x009488
  * @note   ★ 读操作的三个关键点，任何一个错了都会读回垃圾：
  *
  *         1) **必须降速到 5.25MHz**。读周期下限 150ns ≈ 6.7MHz，
  *            用写屏的 10.5MHz 去读，屏来不及把数据摆上 MISO，读回来就是乱码。
  *
  *         2) **CS 必须整段保持低**。中间不能抬 CS，否则屏会认为事务结束，
  *            后面的字节读出来全是 0xFF。
  *
  *         3) **第一个字节是 dummy**。RDDID 返回 4 个字节：第 1 个是无效的
  *            （屏还没准备好），真正有用的是后面 3 个（00 94 88）。
  *
  *         调用完会自动把速率恢复成 10.5MHz，不影响后面的刷屏。
  */
uint32_t LCD_ReadID(void)
{
    uint8_t b1, b2, b3;
    const uint8_t dummy = 0xFF;   /* 为了产生时钟，发什么都行 */

    LCD_SetSpeed(0);              /* 降速到 5.25MHz */

    LCD_CS_L();                   /* 整段事务：CS 一直保持低 */
    LCD_DC_L();
    SPI_RW(0x04);                 /* 命令：RDDID */
    LCD_DC_H();                   /* 之后都是数据 */
    SPI_RW(dummy);                /* 第 1 字节：无效，丢弃 */
    b1 = SPI_RW(dummy);           /* 第 2 字节 */
    b2 = SPI_RW(dummy);           /* 第 3 字节 */
    b3 = SPI_RW(dummy);           /* 第 4 字节 */
    LCD_CS_H();

    LCD_SetSpeed(1);              /* 恢复 10.5MHz */

    return ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | b3;
}

/* ==========================================================================
 * 五、窗口与填充 —— 这是全文件最重要的两个函数
 * ========================================================================== */

/**
  * @brief  设置接下来要写入的矩形区域（"开窗"）。
  * @param  x0,y0 左上角坐标；x1,y1 右下角坐标（含端点）
  * @note   ★ 窗口机制是理解整个刷屏性能的关键：
  *
  *         屏内部有一个"写指针"，默认在左上角。
  *         CASET(0x2A) 设定列的起止，RASET(0x2B) 设定行的起止，
  *         RAMWR(0x2C) 之后，**每收到一个像素数据，写指针自动往右移一格**；
  *         移到最后一行末尾会自动跳到下一行开头。
  *
  *         所以：**开一次窗，就能连续灌 w*h 个像素，不用再发任何命令。**
  *         这就是 LCD_Fill() 能"200ms 刷满整屏"而不会更慢的原因。
  *
  *         ⚠ 注意本函数**不拉 CS**：它是以 CS 低电平状态"退场"的。
  *         调用者必须自己保证：开窗前 CS 是低的（或者紧接着拉低），写完像素再拉高。
  *         这是本文件的一个隐含契约，改代码时别破坏它。
  */
void LCD_SetWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    /* 列地址：必须发 4 个字节，高字节在前 */
    LCD_WR_REG(0x2A);                    /* CASET */
    LCD_WR_DATA(x0 >> 8);  LCD_WR_DATA(x0 & 0xFF); 
    LCD_WR_DATA(x1 >> 8);  LCD_WR_DATA(x1 & 0xFF); 

    /* 行地址 */
    LCD_WR_REG(0x2B);                    /* RASET */
    LCD_WR_DATA(y0 >> 8);  LCD_WR_DATA(y0 & 0xFF);
    LCD_WR_DATA(y1 >> 8);  LCD_WR_DATA(y1 & 0xFF);

    /* 命令屏：开始写显存。之后的每个像素都会自动填进窗口 */
    LCD_WR_REG(0x2C);                    /* RAMWR */
}

/**
  * @brief  用单色填满整屏。
  * @param  color RGB565 颜色（16 位：R5 G6 B5）
  * @note   ★ 这里有一个必须理解的转换：
  *
  *         屏工作在 18bit 模式（0x3A = 0x66），每个像素要 **3 个字节**（R/G/B 各 8 位，
  *         但实际只取高 6 位有效）。而颜色宏是 RGB565（16 位），所以要"展开"：
  *
  *              RGB565:  RRRRR GGGGGG BBBBB     (5+6+5 = 16 位)
  *              转 888:  RRRRR 000 -> 高 5 位放在字节高位
  *                       GGGGGG 00 -> 高 6 位放在字节高位
  *                       BBBBB 000 -> 高 5 位放在字节高位
  *
  *         代码里：
  *             (color >> 8) & 0xF8  取 R 的 5 位，&0xF8 保留高 5 位、低 3 位清零
  *             (color >> 3) & 0xFC  取 G 的 6 位，&0xFC 保留高 6 位、低 2 位清零
  *             (color << 3)         取 B 的 5 位并左移到高位
  *
  *         所以纯红 0xF800 -> R=0xF8, G=0x00, B=0x00 ✔
  *
  *         性能要点：LCD_SetWindow 只调一次（不是每像素一次），
  *         然后 CS 压住、DC 拉高，一口气灌 320*480=153600 个像素。
  */
void LCD_Fill(uint16_t color)
{
    LCD_SetWindow(0, 0, LCD_W - 1, LCD_H - 1);   /* 开整屏窗口 */

    LCD_CS_L();          /* CS 压住，整段事务不松开 */
    LCD_DC_H();          /* 切到数据模式，后面全是像素 */

#if LCD_PIXEL_RGB565
    /* 16bit：每像素 2 字节，高字节先出（0xF800 要发 F8、00，反了会红蓝偏移） */
    {
        uint8_t  buf[192];                 /* 96 像素 × 2 字节 */
        uint32_t px = (uint32_t)LCD_W * LCD_H;
        const uint8_t hi = (uint8_t)(color >> 8);
        const uint8_t lo = (uint8_t)(color & 0xFF);
        uint32_t i;

        for (i = 0; i < 96U; i++)
        {
            buf[i * 2U + 0U] = hi;
            buf[i * 2U + 1U] = lo;
        }

        while (px >= 96U)
        {
            HAL_SPI_Transmit(&hspi1, buf, 192, 200);
            px -= 96U;
        }
        if (px > 0U)
            HAL_SPI_Transmit(&hspi1, buf, (uint16_t)(px * 2U), 200);
    }
#else
    /* 18bit 模式：每个像素 3 字节，从 RGB565 "展开"成 RGB666 */
    {
        const uint8_t r = (color >> 8) & 0xF8;
        const uint8_t g = (color >> 3) & 0xFC;
        const uint8_t b = color << 3;

        SPI_WritePixels(r, g, b, (uint32_t)LCD_W * LCD_H);
    }
#endif

    LCD_CS_H();
}

/* ==========================================================================
 * 六、初始化序列
 *
 * 这一大段是"面板校准参数"，由屏厂/卖家提供，**一般不需要改**。
 * 你只需要重点关注其中两条：
 *
 *   0x36 (MADCTL)  —— 决定显示方向和红蓝顺序
 *   0x3A (COLMOD)  —— 决定每像素几个字节（这条直接决定你的缓冲区怎么算）
 *
 * 其余（0xC0/0xC1/0xC5/0xE0/0xE1...）是电源电压、VCOM、伽马曲线，
 * 改了会让屏变暗、偏色、甚至不亮，除非你有明确的实测依据，否则别动。
 * ========================================================================== */

/**
  * @brief  ILI9488 完整初始化。
  * @note   ⚠ 本函数**不调用 Delay_Init()**。调用它之前必须先调 Delay_Init()，
  *         否则内部 Delay_Ms() 会死循环（DWT 计数器没跑）。
  */
void LCD_Init(void)
{
    LCD_Reset();                              /* 先硬复位 */

    /* ---- 电源与面板参数（厂商校准值，别动）---- */
    LCD_WR_REG(0xF7);  LCD_WR_DATA(0xA9); LCD_WR_DATA(0x51);
                       LCD_WR_DATA(0x2C); LCD_WR_DATA(0x82);   /* Adjust Control 3：泵压比等 */
    LCD_WR_REG(0xC0);  LCD_WR_DATA(0x11); LCD_WR_DATA(0x09);   /* Power Control 1：GVDD 电压 */
    LCD_WR_REG(0xC1);  LCD_WR_DATA(0x41);                      /* Power Control 2：VGH/VGL 电压 */
    LCD_WR_REG(0xC5);  LCD_WR_DATA(0x00); LCD_WR_DATA(0x0A);
                       LCD_WR_DATA(0x80);                      /* VCOM Control：公共电极电压 */
    LCD_WR_REG(0xB1);  LCD_WR_DATA(0xB0); LCD_WR_DATA(0x11);   /* Frame Rate：刷新率分频 */
    LCD_WR_REG(0xB4);  LCD_WR_DATA(0x02);                      /* Display Inversion：反显控制 */
    LCD_WR_REG(0xB6);  LCD_WR_DATA(0x02); LCD_WR_DATA(0x42);   /* Display Function：门/源极驱动设置 */
    LCD_WR_REG(0xB7);  LCD_WR_DATA(0xC6);                      /* Entry Mode Set：写入方向 */
    LCD_WR_REG(0xBE);  LCD_WR_DATA(0x00); LCD_WR_DATA(0x04);   /* HS Lanes Control：高速通道数 */
    LCD_WR_REG(0xE9);  LCD_WR_DATA(0x00);                      /* Set Image Function：关闭 24bit 数据处理 */

    /* ---- ★ 关键 1：显示方向 ---- */
    /* 0x36 = MADCTL，控制"显存怎么映射到屏幕"：
     *      bit7 MY : 行地址方向反转
     *      bit6 MX : 列地址方向反转
     *      bit5 MV : 行列交换（= 横屏/竖屏切换）
     *      bit4 ML : 垂直刷新顺序
     *      bit3 BGR: 1 = BGR 顺序，0 = RGB 顺序
     *      低 3 位保留
     *
     * 本工程写 0x08 = 只有 BGR 置位 -> MY=0 MX=0 MV=0 -> **竖屏 320(宽) x 480(高)**
     * 如果发现红蓝反了：把 0x08 改成 0x00
     * 如果想转成横屏 480x320：改成 0x28 (MV|BGR)，同时 LCD_W/LCD_H 要互换
     *
     * ⚠ LVGL 那边的 lv_display_create(320, 480) 必须和这里一致，否则界面会错位。 */
    LCD_WR_REG(0x36);  LCD_WR_DATA(0x08);

    /* ---- ★ 关键 2：像素格式 ---- */
    /* 0x3A = COLMOD：0x55 = 16bit(2 字节/像素)，0x66 = 18bit(3 字节/像素)，0x77 = 24bit。
     * 开关在 LVGL/lcd_cfg.h，lv_port_disp.c 的 flush 必须同步（同一个宏控制）。 */
#if LCD_PIXEL_RGB565
    LCD_WR_REG(0x3A);  LCD_WR_DATA(0x55);   /* 16bit / pixel */
#else
    LCD_WR_REG(0x3A);  LCD_WR_DATA(0x66);   /* 18bit / pixel */
#endif

    /* ---- 伽马曲线（正/负极性各 15 个参数，厂商校准值）---- */
    LCD_WR_REG(0xE0);                                          /* Positive Gamma */
    LCD_WR_DATA(0x00); LCD_WR_DATA(0x07); LCD_WR_DATA(0x10); LCD_WR_DATA(0x09);
    LCD_WR_DATA(0x17); LCD_WR_DATA(0x0B); LCD_WR_DATA(0x41); LCD_WR_DATA(0x89);
    LCD_WR_DATA(0x4B); LCD_WR_DATA(0x0A); LCD_WR_DATA(0x0C); LCD_WR_DATA(0x0E);
    LCD_WR_DATA(0x18); LCD_WR_DATA(0x1B); LCD_WR_DATA(0x0F);

    LCD_WR_REG(0xE1);                                          /* Negative Gamma */
    LCD_WR_DATA(0x00); LCD_WR_DATA(0x17); LCD_WR_DATA(0x1A); LCD_WR_DATA(0x04);
    LCD_WR_DATA(0x0E); LCD_WR_DATA(0x06); LCD_WR_DATA(0x2F); LCD_WR_DATA(0x45);
    LCD_WR_DATA(0x43); LCD_WR_DATA(0x02); LCD_WR_DATA(0x0A); LCD_WR_DATA(0x09);
    LCD_WR_DATA(0x32); LCD_WR_DATA(0x36); LCD_WR_DATA(0x0F);

    /* ---- 退出睡眠，开显示 ---- */
    LCD_WR_REG(0x11);                    /* Sleep Out：退出睡眠模式 */
    Delay_Ms(120);                      /* ★ 手册要求至少等 120ms，少等会花屏 */
    LCD_WR_REG(0x29);                    /* Display ON：打开显示 */
    Delay_Ms(50);
}

/* ==========================================================================
 * 七、点亮测试（排障用，正常流程不需要调用）
 * ========================================================================== */

/**
  * @brief  点亮自检：读 ID + 循环刷四种纯色。
  * @note   这个函数是"验证硬件通不通"用的，它会把串口打印一堆 [S1]~[S8] 标记。
  *         接 LVGL 之后就不需要它了（LVGL 自己会把界面画上去）。
  *
  *         ★ 注意它内部会调用 Delay_Init() —— 这也说明：
  *           如果直接调 LCD_Init() 而不经过这里，就必须自己先调 Delay_Init()。
  */
void LCD_Demo(void)
{
    uint32_t id;
    int round;

    printf("\r\n[S1] demo start\r\n");

    Delay_Init();                        /* DWT 计数器使能，后面的 Delay_Ms 才能用 */
    printf("[D1] DWT ready\r\n");

    /* 这一段是"用 HAL 的 tick 反证 DWT 延时是活的"：
       前后打印 HAL_GetTick()，如果差 ~100 说明延时真的生效了。 */
    printf("[T] HAL_tick before = %d\r\n", (int)HAL_GetTick());
    Delay_Ms(100);
    printf("[T] HAL_tick after  = %d\r\n", (int)HAL_GetTick());
    printf("[D2] DWT delay 100ms ok\r\n");

    /* 每一步都打点：万一卡住，看最后一个 [Dn] 就知道停在哪 */
    LCD_RST_H();
    printf("[D3] RST high\r\n");
    LCD_Reset();
    printf("[D4] LCD_Reset returned\r\n");
    printf("[S2] reset done\r\n");

    /* 读 ID 验证 SPI 读通路。期望 0x009488 */
    id = LCD_ReadID();
    printf("[S3] id read back\r\n");
    printf("[S4] ID=%06X\r\n", (unsigned)id);

    if (id != 0x009488)
    {
        printf("[FAIL] ID is not 0x009488\r\n");
        if (id == 0x000000)
            printf("  -> MISO always LOW: check SDO(PB4), CS pin, PB0(W25_CS)\r\n");
        else if (id == 0xFFFFFF)
            printf("  -> MISO always HIGH: check power, RST, SDO wiring\r\n");
        else if (id == 0x009341)
            printf("  -> it is ILI9341, not this module\r\n");
        else
            printf("  -> random value: read clock too fast, or T_DIN/T_DO swapped\r\n");
        printf("[WARN] ID mismatch, continue anyway to test write path\r\n");
    }
    else
    {
        printf("[OK] ID correct\r\n");
    }

    printf("[S4b] LCD_Init start\r\n");
    LCD_Init();
    printf("[S4c] LCD_Init done\r\n");
    printf("init done, fill colors...\r\n");

    /* 刷三遍四色，肉眼确认颜色和满屏 */
    for (round = 0; round < 3; round++)
    {
        printf("[S5] RED\r\n");   LCD_Fill(RED);   Delay_Ms(400);
        printf("[S6] GREEN\r\n"); LCD_Fill(GREEN); Delay_Ms(400);
        printf("[S7] BLUE\r\n");  LCD_Fill(BLUE);  Delay_Ms(400);
        printf("[S8] WHITE\r\n"); LCD_Fill(WHITE); Delay_Ms(400);
    }
    printf("===== demo done =====\r\n");
}