#include "APP/APP_LVGL.h"
#include "LVGL/lv_port_indev.h"
#include "UI/setup_ui.h" /* AnyUI 导出的界面入口 setup_ui() */
#include "APP/APP_TempHumiPoll.h"

#define LVGL_TASK_STACK 1536 /* 单位 word，= 6KB 栈 */
#define LVGL_TASK_PRIORITY 2 /* 低于温湿度/W5500 的 3，采集优先 */

static StackType_t lvgl_stack[LVGL_TASK_STACK]; // LVGL 任务栈
static StaticTask_t lvgl_tcb;                   // LVGL 任务控制块
static TaskHandle_t lvgl_handle;                // LVGL 任务句柄


static lv_obj_t *ui_humi_label;
static lv_obj_t *ui_temp_label;
static lv_obj_t *TH_bar; // 温湿度条

static uint32_t s_last_cycle;  // 上次循环时间
static uint32_t s_phase_start; // 上次循环开始时间

static void ui_data_timer_cb(lv_timer_t *timer);
static void ui_bind_objects(void);

static uint32_t lv_tick_get_cb(void)
{
    return (uint32_t)xTaskGetTickCount();
}

static void lvgl_task(void *pvParameters)
{
    lv_init();

    /* ★ 这一句不设，界面永远不刷新，且不会报错 */
    lv_tick_set_cb(lv_tick_get_cb); // 设置 LVGL 时间回调函数

    LVGL_PortDispInit();  // 初始化显示端口
    LVGL_PortIndevInit(); // 初始化输入端口

    /* ---- AnyUI 导出的界面 ---- */
    setup_ui();

    ui_bind_objects();
    lv_timer_create(ui_data_timer_cb, 33, NULL);   //绑定33ms定时器，用于更新温湿度数据

    if (ui_temp_label && ui_humi_label && TH_bar)
    {
        s_last_cycle = 0;
        s_phase_start = lv_tick_get();
        lv_timer_create(ui_data_timer_cb, 50, NULL);
        printf("[UI] data timer started\r\n");
    }
    else
    {
        printf("[UI] bind failed\r\n");
    }

#if 0 /* ---- 原来的测试界面，留作回退对照 ---- */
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

static void ui_bind_objects(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* 第 2 个 label 是 label_46，第 3 个是 label_47 */
    ui_temp_label = lv_obj_get_child_by_type(scr, 2, &lv_label_class);
    ui_humi_label = lv_obj_get_child_by_type(scr, 3, &lv_label_class);

    /* 屏幕上只有这一个 bar */
    TH_bar = lv_obj_get_child_by_type(scr, 0, &lv_bar_class);
}

static void ui_data_timer_cb(lv_timer_t *timer)
{
    (void)timer; // 忽略参数

    TH_Value_t v; // 温湿度值
    TH_GetValue(&v);

    uint32_t now = lv_tick_get_cb();

    // 判断采集序号是否改变，改变了说明采集完成
    if (v.count != s_last_cycle)
    {
        s_last_cycle = v.count;
        s_phase_start = now; // 进度条从0开始
    }

    if (v.valid)
    {
        int temp = abs(v.Temp_x10); // 温度
        int humi = v.Humi_x10;      // 湿度

        // 零下温度单独处理
        if (v.Temp_x10 < 0)
            lv_label_set_text_fmt(ui_temp_label, "-%d.%d",
                                  temp / 10, temp % 10);
        else
            lv_label_set_text_fmt(ui_temp_label, "%d.%d",
                                  temp / 10, temp % 10);

        lv_label_set_text_fmt(ui_humi_label, "%d.%d",
                              humi / 10, humi % 10);

        lv_bar_set_value(TH_bar, 0, LV_ANIM_OFF);
    }

    //2秒走完一圈
    uint32_t elapsed = now - s_phase_start;
    uint32_t pct = elapsed * 100 / TH_POLL_PERIOD_MS;
    
    if (pct > 100u)
        pct = 100u;

    lv_bar_set_value(TH_bar, (int32_t)pct, LV_ANIM_OFF);
}