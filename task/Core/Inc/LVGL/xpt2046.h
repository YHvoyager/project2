#ifndef __XPT2046_H__
#define __XPT2046_H__

#include "main.h"
#include "LVGL/LCD.h"
/* 注意：本文件不引用 lv_port_indev.h。
   依赖方向是 lv_port_indev.c → xpt2046.h，底层驱动不该知道 LVGL 的存在。 */


#define XPT_CS_L()     HAL_GPIO_WritePin(T_CS_GPIO_Port,  T_CS_Pin,  GPIO_PIN_RESET)
#define XPT_CS_H()     HAL_GPIO_WritePin(T_CS_GPIO_Port,  T_CS_Pin,  GPIO_PIN_SET)
#define XPT_CLK_L()    HAL_GPIO_WritePin(T_CLK_GPIO_Port, T_CLK_Pin, GPIO_PIN_RESET)
#define XPT_CLK_H()    HAL_GPIO_WritePin(T_CLK_GPIO_Port, T_CLK_Pin, GPIO_PIN_SET)
#define XPT_DIN_L()    HAL_GPIO_WritePin(T_DIN_GPIO_Port, T_DIN_Pin, GPIO_PIN_RESET)
#define XPT_DIN_H()    HAL_GPIO_WritePin(T_DIN_GPIO_Port, T_DIN_Pin, GPIO_PIN_SET)
#define XPT_DO_READ()  HAL_GPIO_ReadPin(T_DO_GPIO_Port,   T_DO_Pin)
#define XPT_IRQ_READ() HAL_GPIO_ReadPin(T_IRQ_GPIO_Port,  T_IRQ_Pin)

void    XPT2046_Sync(void);                        /* 强制 SPI 状态机复位 */
uint8_t XPT2046_GetXY(uint16_t *x, uint16_t *y);   /* 有触摸返回 1 */


#endif