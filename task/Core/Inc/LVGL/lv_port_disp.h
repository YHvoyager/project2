#ifndef LV_PORT_DISP_H
#define LV_PORT_DISP_H

#include "lvgl.h"          /* 引入 LVGL 全部类型：lv_display_t、渲染模式、flush 回调等 */
#include "LVGL/LCD.h"
#include "spi.h"

void LVGL_PortDispInit(void);

#endif