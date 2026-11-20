#ifndef __APP_LVGL_H__
#define __APP_LVGL_H__ 

#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include "lvgl.h"
#include "LVGL/lv_port_disp.h"

uint8_t APP_LVGL_TaskCreate(void);  

#endif