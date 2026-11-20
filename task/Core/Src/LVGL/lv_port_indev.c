#include "LVGL/lv_port_indev.h"

static void touchpad_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    uint16_t x, y;

    if (XPT2046_GetXY(&x, &y)) {          /* 1 = 有触摸（内部已做范围过滤） */
        data->point.x = x;
        data->point.y = y;
        data->state   = LV_INDEV_STATE_PRESSED;
    } else {
        data->state   = LV_INDEV_STATE_RELEASED;   /* 松开时坐标保留上次值 */
    }
}

void LVGL_PortIndevInit(void)
{   
    /* ★ 开机先强制同步一次：如果上次运行/烧录时 SPI 事务被打断，
     *   XPT2046 可能停在中间态，必须重新把它的状态机拨回空闲 */
    XPT2046_Sync();

    lv_indev_t *indev = lv_indev_create();                 /* 9.x：动态创建 */
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touchpad_read);            /* 注册回调 */
}