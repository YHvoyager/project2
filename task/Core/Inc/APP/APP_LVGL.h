#ifndef __APP_LVGL_H__
#define __APP_LVGL_H__ 

#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include "lvgl.h"
#include "LVGL/lv_port_disp.h"

uint8_t APP_LVGL_TaskCreate(void);  

/* UI 对象句柄。AnyUI 把控件关在 static 结构体里，外部拿不到，
 * 所以在界面建好后按对象树路径取一次，存成全局给按钮回调和定时器用。
 * 只能在 LVGL 任务里、setup_ui() 之后调用；没建好时返回 NULL。 */
lv_obj_t *APP_UI_TempLabel(void);   /* label_46  温度数值 */
lv_obj_t *APP_UI_HumiLabel(void);   /* label_47  湿度数值 */
lv_obj_t *APP_UI_LedSwitch(void);   /* switch_49 总开关 */
lv_obj_t *APP_UI_SendArea(void);    /* tab_60 的 text_area_63 —— 发送输入区 */
lv_obj_t *APP_UI_RecvArea(void);    /* tab_60 的 text_area_70 —— 接收显示区 */

/* 功能页（tab_82）：WiFi 热点选择 */
lv_obj_t *APP_UI_ScanBtn(void);     /* button_95      扫描按钮 */
lv_obj_t *APP_UI_StatusLabel(void); /* label_97       状态文字 */
lv_obj_t *APP_UI_ApList(void);      /* list_94        热点列表 */
lv_obj_t *APP_UI_PwdArea(void);     /* text_area_98   密码输入 */
lv_obj_t *APP_UI_PwdKeyboard(void); /* keyboard_99    密码键盘（默认隐藏） */

#endif
