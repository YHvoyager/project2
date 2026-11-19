/**
  ******************************************************************************
  * @file    LCD.h
  * @brief   ILI9488 3.5" TFT（MSP3520）最小驱动 —— 仅用于点亮验证
  * @note    显示走 SPI1（PB3/PB4/PB5），控制脚 PB12/PB14/PB15
  *          详见 docs/TFT触摸屏-硬件与接口技术文档.md
  ******************************************************************************
  */

#ifndef __LCD_H
#define __LCD_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/* ---------------- 屏幕参数（竖屏 320x480） ---------------- */
#define LCD_W   320
#define LCD_H   480

/* ---------------- RGB565 常用色 ---------------- */
#define WHITE       0xFFFF
#define BLACK       0x0000
#define BLUE        0x001F
#define RED         0xF800
#define GREEN       0x07E0
#define CYAN        0x7FFF
#define YELLOW      0xFFE0
#define GRAY        0x8430

/* ---------------- 控制脚快捷操作 ---------------- */
#define LCD_CS_H()   HAL_GPIO_WritePin(TFT_CS_GPIO_Port,     TFT_CS_Pin,     GPIO_PIN_SET)
#define LCD_CS_L()   HAL_GPIO_WritePin(TFT_CS_GPIO_Port,     TFT_CS_Pin,     GPIO_PIN_RESET)
#define LCD_DC_H()   HAL_GPIO_WritePin(TFT_DC_RS_GPIO_Port,  TFT_DC_RS_Pin,  GPIO_PIN_SET)
#define LCD_DC_L()   HAL_GPIO_WritePin(TFT_DC_RS_GPIO_Port,  TFT_DC_RS_Pin,  GPIO_PIN_RESET)
#define LCD_RST_H()  HAL_GPIO_WritePin(TFT_RESET_GPIO_Port,  TFT_RESET_Pin,  GPIO_PIN_SET)
#define LCD_RST_L()  HAL_GPIO_WritePin(TFT_RESET_GPIO_Port,  TFT_RESET_Pin,  GPIO_PIN_RESET)

/* ---------------- 对外接口 ---------------- */
void     Delay_Init(void);
void     Delay_Us(uint32_t us);
void     Delay_Ms(uint32_t ms);
void     LCD_SetSpeed(uint8_t fast);
void     LCD_Reset(void);
uint32_t LCD_ReadID(void);
void     LCD_Init(void);
void     LCD_SetWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void     LCD_Fill(uint16_t color);
void     LCD_Demo(void);

#ifdef __cplusplus
}
#endif

#endif /* __LCD_H */
