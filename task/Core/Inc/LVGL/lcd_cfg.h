#ifndef __LCD_CFG_H
#define __LCD_CFG_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/* 显示链路速度开关，LCD.c / spi.c / lv_port_disp.c 三处共用。
 * 单独建文件是为了不改 LCD.h —— 那个文件是 GBK 编码。 */

/* 每像素字节数：1 = 16bit(RGB565)，0 = 18bit(RGB666)
 * ⚠ 实测：这块 ILI9488 模块用 16bit 必定黑屏（已排除时钟 / DMA 地址 / 长度），
 *   原因定位在 0x3A=0x55 不被接受。别再盲目打开。 */
#define LCD_PIXEL_RGB565            0

/* 写屏分频。SPI1 挂 APB2=84MHz，只有 2 的幂，不存在 40MHz 这一档：
 *   /8 = 10.5MHz  合规（手册写周期 50ns → 20MHz 上限）
 *   /4 = 21MHz    超 5%，全屏 176ms
 *   /2 = 42MHz    超 110%，全屏 88ms   <- 当前值，**用户实测长期稳定，别再退回**
 * 超频是软失败（花屏/黑屏，不烧件）。
 * 2026-11-27 记录：曾把它误判成"屏幕定格"的原因退回 /4，用户实测 42MHz 正常，
 * 已回滚。这个值以后不要再凭手册推断去改。 */
#define LCD_SPI_WRITE_PRESCALER     SPI_BAUDRATEPRESCALER_2

/* 读操作固定降速，别跟着写速一起提 */
#define LCD_SPI_READ_PRESCALER      SPI_BAUDRATEPRESCALER_16

#ifdef __cplusplus
}
#endif

#endif /* __LCD_CFG_H */
