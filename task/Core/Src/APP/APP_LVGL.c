#include "APP/APP_LVGL.h"
#include "LVGL/lv_port_indev.h" 
#include "UI/setup_ui.h"        /* AnyUI 导出的界面入口 setup_ui() */

#define LVGL_TASK_STACK 1536 /* 单位 word，= 6KB 栈 */
#define LVGL_TASK_PRIORITY 2 /* 低于温湿度/W5500 的 3，采集优先 */

static StackType_t lvgl_stack[LVGL_TASK_STACK]; // LVGL 任务栈
static StaticTask_t lvgl_tcb;                   // LVGL 任务控制块
static TaskHandle_t lvgl_handle;                // LVGL 任务句柄

static uint32_t lv_tick_get_cb(void)
{
    return (uint32_t)xTaskGetTickCount();
}

static void lvgl_task(void *pvParameters)
{
    lv_init();

    /* ★ 这一句不设，界面永远不刷新，且不会报错 */
    lv_tick_set_cb(lv_tick_get_cb);

    LVGL_PortDispInit();
    LVGL_PortIndevInit();

    /* ---- AnyUI 导出的界面 ---- */
    setup_ui();

#if 0   /* ---- 原来的测试界面，留作回退对照 ---- */
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x1B2B3A), 0); /* 深蓝底 */

    lv_obj_t *label = lv_label_create(scr);
    lv_label_set_text(label, "LVGL 9.2.2 OK");
    lv_obj_center(label);

    lv_obj_t *btn = lv_button_create(scr); /* ★ 9.x 是 lv_button，不是 lv_btn */
    lv_obj_set_size(btn, 160, 60);
    lv_obj_align(btn, LV_ALIGN_CENTER, 0, 80);

    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "TEST");
    lv_obj_center(btn_label);
#endif

    printf("[LVGL] init done, task running\r\n");

    for (;;)
    {
        /* 返回"下次该过多久再调我"，用它做休眠比写死 5ms 更省 CPU */
        uint32_t idle = lv_timer_handler();

        if (idle < 5U)
            idle = 5U;
        if (idle > 100U)
            idle = 100U;

        vTaskDelay(pdMS_TO_TICKS(idle));
    }
}

uint8_t APP_LVGL_TaskCreate(void)
{
    lvgl_handle = xTaskCreateStatic((TaskFunction_t)lvgl_task,
                                    (char *)"lvgl",
                                    (uint32_t)LVGL_TASK_STACK,
                                    (void *)NULL,
                                    (UBaseType_t)LVGL_TASK_PRIORITY,
                                    (StackType_t *)lvgl_stack,
                                    (StaticTask_t *)&lvgl_tcb);
    return (lvgl_handle != NULL) ? pdPASS : pdFAIL;
}