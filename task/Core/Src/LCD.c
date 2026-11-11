/**
  ******************************************************************************
  * @file    LCD.c
  * @brief   ILI9488 3.5" TFT（MSP3520）最小驱动 —— 仅用于点亮验证
  * @note    本文件只做四件事：写命令 / 写数据 / 读 ID / 整屏填充。
  *          画点、图形、字符、触摸都还没有，等 ID 验证通过后再加。
  ******************************************************************************
  */

#include "LCD.h"
#include "spi.h"
#include <stdio.h>

/* ==========================================================================
 * 零、DWT 延时（不依赖任何中断，绕开 HAL_Delay 的时基依赖）
 * ========================================================================== */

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

/* ==========================================================================
 * 一、SPI 底层
 * ========================================================================== */

/**
  * @brief  SPI1 全双工收发一个字节（主机模式必然产生时钟，所以"收"也要带发送）
  */
static uint8_t SPI_RW(uint8_t dat)
{
    uint8_t rx = 0;
    /* 用 HAL 而不是手写寄存器：HAL_SPI_TransmitReceive 内部每次都会
       __HAL_SPI_ENABLE()，而 HAL_SPI_Init() 结尾是 __HAL_SPI_DISABLE()。
       手写版本若遇到 SPE=0 会永远等不到 RXNE。 */
    HAL_SPI_TransmitReceive(&hspi1, &dat, &rx, 1, 100);
    return rx;
}

/* 批量发送：一次最多 64 个像素（192 字节），把 46 万次函数调用压到 2400 次 */
static void SPI_WritePixels(uint8_t r, uint8_t g, uint8_t b, uint32_t px)
{
    uint8_t buf[192];
    uint32_t i;
    for (i = 0; i < 64U; i++)
    {
        buf[i * 3U + 0U] = r;
        buf[i * 3U + 1U] = g;
        buf[i * 3U + 2U] = b;
    }
    while (px >= 64U)
    {
        HAL_SPI_Transmit(&hspi1, buf, 192, 200);
        px -= 64U;
    }
    if (px > 0U)
    {
        HAL_SPI_Transmit(&hspi1, buf, (uint16_t)(px * 3U), 200);
    }
}

/**
  * @brief  切换 SPI1 速率
  * @param  fast: 1 = /8 = 10.5MHz（写）；0 = /16 = 5.25MHz（读）
  * @note   ILI9488 手册：写周期最小 50ns(20MHz)，读周期最小 150ns(6.7MHz)。
  *         所以读操作必须降速，否则读回来是垃圾。
  */
void LCD_SetSpeed(uint8_t fast)
{
    __HAL_SPI_DISABLE(&hspi1);
    hspi1.Init.BaudRatePrescaler = fast ? SPI_BAUDRATEPRESCALER_8
                                        : SPI_BAUDRATEPRESCALER_16;
    HAL_SPI_Init(&hspi1);
    __HAL_SPI_ENABLE(&hspi1);
}

/* ==========================================================================
 * 二、命令 / 数据
 * ========================================================================== */

static void LCD_WR_REG(uint8_t cmd)
{
    LCD_CS_L();
    LCD_DC_L();          /* DC=0：命令 */
    SPI_RW(cmd);
    LCD_CS_H();
}

static void LCD_WR_DATA(uint8_t dat)
{
    LCD_CS_L();
    LCD_DC_H();          /* DC=1：数据 */
    SPI_RW(dat);
    LCD_CS_H();
}

/* ==========================================================================
 * 三、复位与读 ID
 * ========================================================================== */

void LCD_Reset(void)
{
    LCD_RST_H();
    Delay_Ms(10);
    LCD_RST_L();
    Delay_Ms(100);
    LCD_RST_H();
    Delay_Ms(50);
}

/**
  * @brief  读 ILI9488 的 RDDID(0x04)
  * @retval 24 位 ID，正常应为 0x009488
  * @note   RDDID 返回 4 个字节：第 1 个是无效字节，后 3 个才是 00 94 88。
  *         整个读过程 CS 必须一直保持低，中间不能拉高。
  */
uint32_t LCD_ReadID(void)
{
    uint8_t b1, b2, b3;
    const uint8_t dummy = 0xFF;

    LCD_SetSpeed(0);     /* 读：降到 5.25MHz */

    LCD_CS_L();
    LCD_DC_L();
    SPI_RW(0x04);        /* RDDID */
    LCD_DC_H();
    SPI_RW(dummy);       /* 第 1 字节无效，丢弃 */
    b1 = SPI_RW(dummy);
    b2 = SPI_RW(dummy);
    b3 = SPI_RW(dummy);
    LCD_CS_H();

    LCD_SetSpeed(1);     /* 恢复 10.5MHz */

    return ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | b3;
}

/* ==========================================================================
 * 四、窗口与填充
 * ========================================================================== */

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

/**
  * @brief  整屏填一种颜色
  * @note   只拉低一次 CS，中间连续发完。商家 demo 是每个字节都翻一次 CS，
  *         全屏要 46 万次 GPIO 翻转，这里修正掉。
  */
void LCD_Fill(uint16_t color)
{
    const uint8_t r = (color >> 8) & 0xF8;
    const uint8_t g = (color >> 3) & 0xFC;
    const uint8_t b = color << 3;

    LCD_SetWindow(0, 0, LCD_W - 1, LCD_H - 1);

    LCD_CS_L();
    LCD_DC_H();
    SPI_WritePixels(r, g, b, (uint32_t)LCD_W * LCD_H);
    LCD_CS_H();
}

/* ==========================================================================
 * 五、初始化
 * ========================================================================== */

void LCD_Init(void)
{
    LCD_Reset();

    LCD_WR_REG(0xF7);  LCD_WR_DATA(0xA9); LCD_WR_DATA(0x51);
                       LCD_WR_DATA(0x2C); LCD_WR_DATA(0x82);
    LCD_WR_REG(0xC0);  LCD_WR_DATA(0x11); LCD_WR_DATA(0x09);
    LCD_WR_REG(0xC1);  LCD_WR_DATA(0x41);
    LCD_WR_REG(0xC5);  LCD_WR_DATA(0x00); LCD_WR_DATA(0x0A); LCD_WR_DATA(0x80);
    LCD_WR_REG(0xB1);  LCD_WR_DATA(0xB0); LCD_WR_DATA(0x11);
    LCD_WR_REG(0xB4);  LCD_WR_DATA(0x02);
    LCD_WR_REG(0xB6);  LCD_WR_DATA(0x02); LCD_WR_DATA(0x42);
    LCD_WR_REG(0xB7);  LCD_WR_DATA(0xC6);
    LCD_WR_REG(0xBE);  LCD_WR_DATA(0x00); LCD_WR_DATA(0x04);
    LCD_WR_REG(0xE9);  LCD_WR_DATA(0x00);
    LCD_WR_REG(0x36);  LCD_WR_DATA(0x08);      /* 竖屏 320x480，BGR=1 */
    LCD_WR_REG(0x3A);  LCD_WR_DATA(0x66);      /* 18bit RGB666 */

    /* 正极性伽马 */
    LCD_WR_REG(0xE0);
    LCD_WR_DATA(0x00); LCD_WR_DATA(0x07); LCD_WR_DATA(0x10); LCD_WR_DATA(0x09);
    LCD_WR_DATA(0x17); LCD_WR_DATA(0x0B); LCD_WR_DATA(0x41); LCD_WR_DATA(0x89);
    LCD_WR_DATA(0x4B); LCD_WR_DATA(0x0A); LCD_WR_DATA(0x0C); LCD_WR_DATA(0x0E);
    LCD_WR_DATA(0x18); LCD_WR_DATA(0x1B); LCD_WR_DATA(0x0F);

    /* 负极性伽马 */
    LCD_WR_REG(0xE1);
    LCD_WR_DATA(0x00); LCD_WR_DATA(0x17); LCD_WR_DATA(0x1A); LCD_WR_DATA(0x04);
    LCD_WR_DATA(0x0E); LCD_WR_DATA(0x06); LCD_WR_DATA(0x2F); LCD_WR_DATA(0x45);
    LCD_WR_DATA(0x43); LCD_WR_DATA(0x02); LCD_WR_DATA(0x0A); LCD_WR_DATA(0x09);
    LCD_WR_DATA(0x32); LCD_WR_DATA(0x36); LCD_WR_DATA(0x0F);

    LCD_WR_REG(0x11);                    /* Sleep Out */
    Delay_Ms(120);                      /* ★ 必须等 120ms，不能省 */
    LCD_WR_REG(0x29);                    /* Display ON */
    Delay_Ms(50);
}

/* ==========================================================================
 * 六、演示
 * ========================================================================== */

void LCD_Demo(void)
{
    uint32_t id;
    int round;

    printf("\r\n[S1] demo start\r\n");

    Delay_Init();
    printf("[D1] DWT ready\r\n");

    printf("[T] HAL_tick before = %d\r\n", (int)HAL_GetTick());
    Delay_Ms(100);
    printf("[T] HAL_tick after  = %d\r\n", (int)HAL_GetTick());
    printf("[D2] DWT delay 100ms ok\r\n");

    LCD_RST_H();
    printf("[D3] RST high\r\n");
    LCD_Reset();
    printf("[D4] LCD_Reset returned\r\n");
    printf("[S2] reset done\r\n");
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

    for (round = 0; round < 3; round++)
    {
        printf("[S5] RED\r\n");   LCD_Fill(RED);   Delay_Ms(400);
        printf("[S6] GREEN\r\n"); LCD_Fill(GREEN); Delay_Ms(400);
        printf("[S7] BLUE\r\n");  LCD_Fill(BLUE);  Delay_Ms(400);
        printf("[S8] WHITE\r\n"); LCD_Fill(WHITE); Delay_Ms(400);
    }
    printf("===== demo done =====\r\n");
}
