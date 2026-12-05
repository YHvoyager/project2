#include "APP/APP_LVGL.h"
#include "LVGL/lv_port_indev.h"
#include "UI/setup_ui.h" /* AnyUI 导出的界面入口 setup_ui() */
#include "UI/custom_event.h"
#include "UI/status_bar.h" /* 顶部状态栏：WiFi 图标 + 时间 */
#include "APP/APP_TempHumiPoll.h"
#include "Utils/SD.h" /* SD_History*：折线图数据源（每分钟均值） */
#include "Communication/ESP12S.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h> /* uintptr_t：把扫描表下标塞进 user_data */

#define LVGL_TASK_STACK 1536 /* 单位 word，= 6KB 栈 */
#define LVGL_TASK_PRIORITY 3 

static StackType_t lvgl_stack[LVGL_TASK_STACK]; // LVGL 任务栈
static StaticTask_t lvgl_tcb;                   // LVGL 任务控制块
static TaskHandle_t lvgl_handle;                // LVGL 任务句柄


static lv_obj_t *ui_humi_label;
static lv_obj_t *ui_temp_label;
static lv_obj_t *TH_bar; // 温湿度条

/* ESP12S 串口助手页用到的三个对象 */
static lv_obj_t *ui_led_switch; /* switch_49 */
static lv_obj_t *ui_send_area;  /* text_area_63 发送输入 */
static lv_obj_t *ui_recv_area;  /* text_area_70 接收显示 */

/* 功能页（tab_82）：WiFi 热点选择 */
static lv_obj_t *ui_scan_btn;   /* button_95 */
static lv_obj_t *ui_status_lbl; /* label_97 */
static lv_obj_t *ui_ap_list;    /* list_94 */
static lv_obj_t *ui_pwd_area;   /* text_area_98 */
static lv_obj_t *ui_pwd_kb;     /* keyboard_99，默认隐藏 */

/* receive 区最多保留多少字符。
 * lv_conf.h 里 LV_MEM_SIZE 只有 28KB，textarea 的文本是堆里分配的，
 * 不设上限跑一晚上就把 LVGL 的堆吃光了（现象：界面突然局部不刷新）。 */
#define UI_RECV_TEXT_MAX 800

static uint32_t s_last_cycle;  // 上次采集序号（TH_Value_t.count）
static uint32_t s_phase_start; // 本采集周期起点，用于进度条倒计时

static void ui_data_timer_cb(lv_timer_t *timer);
static void ui_esp_rx_timer_cb(lv_timer_t *timer);
static void ui_scan_timer_cb(lv_timer_t *timer);
static void ui_bind_objects(void);

/* LVGL 堆体检。
 * lv_conf.h 里 LV_USE_ASSERT_MALLOC = 1，堆一耗尽就会走 LV_ASSERT_HANDLER，
 * 默认行为是 while(1) —— LVGL 任务当场停住，屏幕"刷一下就定住"，
 * 串口一个字都不打，根本看不出是内存问题。
 * 所以关键节点都把余量打出来，卡住时对照最后一次打印就够了。 */
static void ui_mem_report(const char *tag)
{
    lv_mem_monitor_t m;

    lv_mem_monitor(&m);
    printf("[LVGL] mem %-12s free=%5u/%5u biggest=%5u frag=%u%%\r\n",
           tag, (unsigned)m.free_size, (unsigned)m.total_size,
           (unsigned)m.free_biggest_size, (unsigned)m.frag_pct);
}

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

    /* ★ 必须在 setup_ui() 之后，界面对象这时候才存在 */
    ui_bind_objects();

    /* 建完全部对象后的基线。以后每次重建列表都会再打一条，对照着看有没有往下掉。 */
    ui_mem_report("after-bind");

    /* 顶部状态栏。传 NULL = 自己挂到 lv_layer_top()：
     * 不依赖 AnyUI 导出结构、不占 screen 的子对象序号，
     * 以后你在 AnyUI 里加了容器，把这里换成 StatusBar_Init(那个容器) 即可。 */
    StatusBar_Init(NULL);

    if (ui_temp_label && ui_humi_label && TH_bar)
    {
        s_last_cycle = 0;
        s_phase_start = lv_tick_get();
        lv_timer_create(ui_data_timer_cb, 33, NULL); /* 30fps 刷新温湿度 */
        printf("[UI] data timer started\r\n");
    }
    else
    {
        printf("[UI] bind failed, temp/humi won't refresh\r\n");
    }

    if (ui_recv_area)
    {
        lv_timer_create(ui_esp_rx_timer_cb, 100, NULL); /* 10Hz 把 ESP 收到的数据贴到屏幕 */
        printf("[UI] esp rx timer started\r\n");
    }

    if (ui_ap_list)
    {
        /* 5Hz 轮询扫描结果版本号。扫描本身在 ESP 任务里做，这里只负责画。 */
        lv_timer_create(ui_scan_timer_cb, 200, NULL);
        printf("[UI] scan timer started\r\n");
    }

    /* 开关初始化：清成"关"，并把灯同步成灭 */
    if (ui_led_switch)
    {
        lv_obj_remove_state(ui_led_switch, LV_STATE_CHECKED);
        lv_obj_add_event_cb(ui_led_switch, ui_switch_led, LV_EVENT_VALUE_CHANGED, NULL);
        ui_switch_led(NULL); /* 传 NULL = 以开关当前状态为准 */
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

/* 按"父容器 + 子对象序号"逐层取句柄。不能按 class 搜索：
 * 同屏有两个内容相同的 lv_label、两个 textarea，搜不唯一。
 * 序号对应 setup_screen_0.c 的创建顺序，AnyUI 重导出改了顺序会变成 NULL
 * （有 lv_obj_check_type 校验，不会静默显示错值）。
 *
 *   screen_0
 *   └ tabview_58                       (0)
 *     ├ tab_59 温湿度页                (0)
 *     │  ├ switch_49                   (0)
 *     │  └ container_43                (1)
 *     │     ├ label_44/45  标题        (0,1)
 *     │     ├ label_46     温度值      (2)  ← 绑定
 *     │     ├ label_47     湿度值      (3)  ← 绑定
 *     │     └ bar_48                   (4)
 *     └ tab_60 ESP12S 页               (1)
 *        ├ text_area_70   receive      (0)  ← 接收显示
 *        ├ huanhang / Clear / Send     (1,2,3)
 *        ├ text_area_63   send 输入    (4)  ← 发送输入
 *        └ keyboard_62                 (5)
 */
/* 在 parent 的直接子对象里找第 n 个指定类型的对象（n 从 0 起，按创建顺序）。
 *
 * 为什么不用 lv_obj_get_child(parent, 固定序号)：
 * AnyUI 一重新导出，只要在中间插了新控件（比如这次的 Humi/Temp 两个 chart），
 * 后面所有同级的序号整体后移，绑定就全部错位。更坑的是 label 错绑到 label
 * 上时 lv_obj_check_type 依然通过，校验拦不住 —— 现象是温度数字把"温度"
 * 两个标题字盖掉，不报任何错。
 *
 * 按类型过滤后，序号只在"同类控件的先后顺序"里计数，
 * 插 chart / 按钮 / 分隔线都不会影响。 */
static lv_obj_t *child_of_class(lv_obj_t *parent, const lv_obj_class_t *cls, int32_t n)
{
    if (parent == NULL)
        return NULL;

    uint32_t cnt = lv_obj_get_child_count(parent);

    for (uint32_t i = 0; i < cnt; i++)
    {
        lv_obj_t *c = lv_obj_get_child(parent, (int32_t)i);

        if (lv_obj_check_type(c, cls))
        {
            if (n == 0)
                return c;
            n--;
        }
    }
    return NULL;
}

/* ============================================================
 * 温湿度趋势图（数据来自 SD 卡的分钟均值）
 *
 * AnyUI 在 container_43 里预留了两张 lv_chart，生成代码里塞的是 12 个
 * 示例点（10,20,...,70），上电会看到一条斜线。这里把序列换到自己的
 * 30 点窗口，数据源不再是 2 秒一次的实时值，而是：
 *   · 上电时从 record.txt 尾部读最近 30 条（每分钟一条）；
 *   · 运行中每分钟把新的均值推进 RAM 历史环，UI 按版本号重画。
 * 这样重新烧录后不用等一分钟，就能直接看到最近半小时的趋势。
 *
 * 点击某一点：图表自身会发 LV_EVENT_VALUE_CHANGED，回调里用
 * lv_chart_get_pressed_point() 取索引，把该点的时间和数值显示在图上
 * 的小浮窗里，4 秒后自动隐藏。
 *
 * 自动缩放 Y 轴：传感器是 ×10 定点，若温度固定 -40~80℃，129px 高的
 * 图里 1℃ 只有 1px，室内 0.1~0.5℃ 的变化会被压成直线。这里每次
 * 重画按窗口内有效值重算量程，并保留最小跨度 + 刻度吸附。
 * ============================================================ */
#define UI_TREND_POINTS 30u /* 30 点 × 1 分钟 = 最近 30 分钟 */

/* 硬边界：和采集任务的校验门限一致，Y 轴不越出物理量程 */
#define UI_TREND_TEMP_HARD_MIN (-400) /* -40.0 ℃ ×10 */
#define UI_TREND_TEMP_HARD_MAX 800    /*  80.0 ℃ ×10 */
#define UI_TREND_HUMI_HARD_MIN 0
#define UI_TREND_HUMI_HARD_MAX 1000 /* 100.0 %RH ×10 */

/* 最小可视跨度与刻度吸附步长（×10 定点） */
#define UI_TREND_TEMP_MIN_SPAN 50  /* 5.0 ℃ */
#define UI_TREND_TEMP_STEP     5   /* 0.5 ℃ */
#define UI_TREND_HUMI_MIN_SPAN 100 /* 10.0 %RH */
#define UI_TREND_HUMI_STEP     10  /* 1.0 %RH */

/* 每个点的采样时间，给点击浮窗用 */
typedef struct
{
    uint8_t hh;
    uint8_t mm;
    uint8_t valid;
} ui_trend_time_t;

typedef struct
{
    lv_obj_t *chart;
    lv_chart_series_t *series;
    int32_t *points;         /* 外部缓冲，长度必须是 UI_TREND_POINTS */
    ui_trend_time_t *times;  /* 和 points 同下标的采样时间 */
    lv_obj_t *tip;           /* 点击数值浮窗，挂在 chart 下 */
    uint32_t tip_hide_at;    /* lv_tick 到期时间 */
    uint8_t humi;            /* 1=取 Humi_x10，0=取 Temp_x10 */
    uint8_t range_fitted;    /* 第一次有历史数据后强制贴合一次量程 */
    int32_t hard_min;
    int32_t hard_max;
    int32_t min_span;
    int32_t step;
    int32_t range_min;
    int32_t range_max;
} ui_trend_t;

static int32_t s_temp_points[UI_TREND_POINTS];
static int32_t s_humi_points[UI_TREND_POINTS];
static ui_trend_time_t s_temp_times[UI_TREND_POINTS];
static ui_trend_time_t s_humi_times[UI_TREND_POINTS];
static SD_HistoryItem_t s_hist_items[UI_TREND_POINTS];
static uint32_t s_hist_version_seen;
static ui_trend_t s_temp_trend;
static ui_trend_t s_humi_trend;

static void ui_trend_chart_event_cb(lv_event_t *e);

/* 向下/向上取整到 step 的整数倍。C 的整除向零截断，
 * 负温度直接用会往 0 偏，所以单独处理余数。 */
static int32_t ui_trend_floor(int32_t v, int32_t step)
{
    int32_t q = v / step;

    if ((v % step) != 0 && v < 0)
        q--;
    return q * step;
}

static int32_t ui_trend_ceil(int32_t v, int32_t step)
{
    int32_t q = v / step;

    if ((v % step) != 0 && v > 0)
        q++;
    return q * step;
}

/* 把 chart 接到固定长度的外部缓冲上，并清空示例数据。
 *
 * 顺序很重要：先 set_ext_y_array 再 set_point_count。
 * 生成代码里序列还指着 12 点的 value_array_1/2，如果先把点数改成 30，
 * chart 就会按 30 点去读那个 12 点数组（越界）；先换缓冲、后改点数，
 * 两个数组长度始终和 point_cnt 一致。
 *
 * 用 CIRCULAR 模式只是为了让绘图固定按数组下标 0..29 取点，
 * 实际数据由 ui_trend_load() 一次性重写；这样点击到的屏幕序号
 * 就是数组下标，不用再去算 start_point。 */
static void ui_trend_bind(ui_trend_t *t, lv_obj_t *chart, int32_t *points,
                          ui_trend_time_t *times, uint8_t humi,
                          int32_t hard_min, int32_t hard_max,
                          int32_t min_span, int32_t step,
                          int32_t init_min, int32_t init_max,
                          lv_color_t color)
{
    if (t == NULL || chart == NULL || points == NULL || times == NULL)
        return;
    if (!lv_obj_check_type(chart, &lv_chart_class))
        return;

    t->series = lv_chart_get_series_next(chart, NULL);
    if (t->series == NULL)
        return;

    t->chart = chart;
    t->points = points;
    t->times = times;
    t->humi = humi;
    t->tip = NULL;
    t->tip_hide_at = 0u;
    t->range_fitted = 0u;
    t->hard_min = hard_min;
    t->hard_max = hard_max;
    t->min_span = min_span;
    t->step = step;
    t->range_min = init_min;
    t->range_max = init_max;

    lv_chart_set_type(chart, LV_CHART_TYPE_LINE);
    lv_chart_set_ext_y_array(chart, t->series, points);
    lv_chart_set_point_count(chart, UI_TREND_POINTS);
    lv_chart_set_all_value(chart, t->series, LV_CHART_POINT_NONE);
    lv_chart_set_update_mode(chart, LV_CHART_UPDATE_MODE_CIRCULAR);
    lv_chart_set_div_line_count(chart, 4, 4);
    lv_chart_set_range(chart, LV_CHART_AXIS_PRIMARY_Y, init_min, init_max);
    lv_chart_set_series_color(chart, t->series, color);

    /* 30 个点如果都画默认的 8px 圆点会连成一串珠子；
     * 缩成 3px 小点：折线更干净，第一个采样点也能看见。 */
    lv_obj_set_style_line_width(chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_size(chart, 3, 3, LV_PART_INDICATOR);

    /* chart 默认不可点击；加上才能收到 PRESSED → VALUE_CHANGED */
    lv_obj_add_flag(chart, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(chart, ui_trend_chart_event_cb,
                        LV_EVENT_VALUE_CHANGED, t);

    /* 点击浮窗：平时隐藏，回调里改文字/位置后再显示 */
    t->tip = lv_label_create(chart);
    if (t->tip != NULL)
    {
        lv_obj_add_flag(t->tip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(t->tip, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(t->tip, LV_OPA_90, 0);
        lv_obj_set_style_bg_color(t->tip, lv_color_hex(0x1f2937), 0);
        lv_obj_set_style_text_color(t->tip, lv_color_white(), 0);
        lv_obj_set_style_radius(t->tip, 4, 0);
        lv_obj_set_style_pad_all(t->tip, 4, 0);
        lv_obj_set_style_border_width(t->tip, 0, 0);
        lv_obj_set_style_text_font(t->tip, &lv_font_montserrat_14, 0);
    }
}

/* 按当前窗口内的有效点重算 Y 轴量程。
 *
 * 正常情况下只有两种情况真的改量程：
 *   1) 数据跑到当前量程外（必须扩）；
 *   2) 当前量程比"需要的跨度"大了一倍以上（老极值滚出窗口后收回来）。
 * 第一次载入历史时 force=1，直接贴合，避免沿用占位量程。
 * 其余时候保持不变，免得每分钟整体跳一下。 */
static void ui_trend_autoscale(ui_trend_t *t, uint8_t force)
{
    int32_t vmin = 0;
    int32_t vmax = 0;
    uint8_t found = 0u;
    uint32_t i;

    if (t == NULL || t->chart == NULL || t->points == NULL)
        return;

    for (i = 0u; i < UI_TREND_POINTS; i++)
    {
        int32_t v = t->points[i];

        if (v == LV_CHART_POINT_NONE)
            continue;

        if (found == 0u)
        {
            vmin = v;
            vmax = v;
            found = 1u;
        }
        else if (v < vmin)
        {
            vmin = v;
        }
        else if (v > vmax)
        {
            vmax = v;
        }
    }

    if (found == 0u)
        return; /* 全是空点：保持上一次量程 */

    /* 数据跨度两侧留一点余量，但不小于最小可视跨度 */
    int32_t margin = t->min_span / 10;
    int32_t span;

    if (margin < t->step)
        margin = t->step;

    span = (vmax - vmin) + margin * 2;
    if (span < t->min_span)
        span = t->min_span;

    int32_t center = (vmin + vmax) / 2;
    int32_t lo = center - span / 2;
    int32_t hi = lo + span;

    /* 先把窗口整体推进硬边界，再吸附刻度，避免在边界处只剩半截量程 */
    if (lo < t->hard_min)
    {
        hi += t->hard_min - lo;
        lo = t->hard_min;
    }
    if (hi > t->hard_max)
    {
        lo -= hi - t->hard_max;
        hi = t->hard_max;
    }
    if (lo < t->hard_min)
        lo = t->hard_min;

    lo = ui_trend_floor(lo, t->step);
    hi = ui_trend_ceil(hi, t->step);

    if (lo < t->hard_min)
        lo = t->hard_min;
    if (hi > t->hard_max)
        hi = t->hard_max;
    if (hi <= lo)
        return;

    if ((force != 0u) || (vmin < t->range_min) || (vmax > t->range_max) ||
        ((t->range_max - t->range_min) > span * 2))
    {
        t->range_min = lo;
        t->range_max = hi;
        t->range_fitted = 1u;
        lv_chart_set_range(t->chart, LV_CHART_AXIS_PRIMARY_Y, lo, hi);
    }
}

/* 把一份历史快照装进 chart：旧的在前，新的在右。
 * 不足 30 条时右对齐，左边留空，新记录继续从右侧生长。 */
static void ui_trend_load(ui_trend_t *t, const SD_HistoryItem_t *items,
                          uint32_t count)
{
    uint32_t i, n;

    if (t == NULL || t->chart == NULL || t->series == NULL ||
        t->points == NULL || t->times == NULL || items == NULL)
    {
        return;
    }

    n = (count > UI_TREND_POINTS) ? UI_TREND_POINTS : count;

    for (i = 0u; i < UI_TREND_POINTS; i++)
    {
        t->points[i] = LV_CHART_POINT_NONE;
        t->times[i].valid = 0u;
    }

    for (i = 0u; i < n; i++)
    {
        const SD_HistoryItem_t *it = &items[count - n + i];
        uint32_t dst = UI_TREND_POINTS - n + i;

        t->points[dst] = (int32_t)(t->humi ? it->Humi_x10 : it->Temp_x10);
        t->times[dst].hh = it->hh;
        t->times[dst].mm = it->mm;
        t->times[dst].valid = it->time_valid;
    }

    /* 保证屏幕从左到右就是数组下标 0..29，点击回调可以直接用 */
    lv_chart_set_x_start_point(t->chart, t->series, 0u);
    ui_trend_autoscale(t, (uint8_t)(t->range_fitted == 0u));
    lv_chart_refresh(t->chart);

    if (t->tip != NULL)
    {
        lv_obj_add_flag(t->tip, LV_OBJ_FLAG_HIDDEN); /* 数据变了，旧浮窗作废 */
    }
}

/* 历史环版本变了才重画（一分钟最多一次） */
static void ui_trend_sync_history(void)
{
    uint32_t ver = SD_HistoryVersion();
    uint32_t count;

    if (ver == s_hist_version_seen)
    {
        return;
    }
    s_hist_version_seen = ver;

    count = SD_HistorySnapshot(s_hist_items, UI_TREND_POINTS);
    ui_trend_load(&s_temp_trend, s_hist_items, count);
    ui_trend_load(&s_humi_trend, s_hist_items, count);
}

/* 点击图上的点：显示"时间 + 数值"浮窗，4 秒后自动隐藏。
 * 索引来自 chart 自身的按下检测（get_index_from_x），
 * 比在回调里自己换算触摸坐标更准，也自动兼容内边距。 */
static void ui_trend_chart_event_cb(lv_event_t *e)
{
    ui_trend_t *t = (ui_trend_t *)lv_event_get_user_data(e);
    uint32_t idx;
    int32_t value;
    int32_t w, h, px, py, tw, th, tx, ty;
    char text[32];

    if (t == NULL || t->chart == NULL || t->tip == NULL ||
        t->series == NULL || t->points == NULL || t->times == NULL)
    {
        return;
    }

    idx = lv_chart_get_pressed_point(t->chart);
    if (idx >= UI_TREND_POINTS)
    {
        return; /* LV_CHART_POINT_NONE：没按在任何点上 */
    }

    value = t->points[idx];
    if (value == LV_CHART_POINT_NONE)
    {
        return; /* 空白槽（历史不足 30 条时的左半边） */
    }

    if (t->times[idx].valid != 0u)
    {
        if (t->humi != 0u)
        {
            (void)snprintf(text, sizeof(text), "%02u:%02u  %d.%d %%",
                           (unsigned)t->times[idx].hh,
                           (unsigned)t->times[idx].mm,
                           (int)(value / 10), (int)(value % 10));
        }
        else if (value < 0)
        {
            (void)snprintf(text, sizeof(text), "%02u:%02u  -%d.%d C",
                           (unsigned)t->times[idx].hh,
                           (unsigned)t->times[idx].mm,
                           (int)((-value) / 10), (int)((-value) % 10));
        }
        else
        {
            (void)snprintf(text, sizeof(text), "%02u:%02u  %d.%d C",
                           (unsigned)t->times[idx].hh,
                           (unsigned)t->times[idx].mm,
                           (int)(value / 10), (int)(value % 10));
        }
    }
    else
    {
        if (t->humi != 0u)
        {
            (void)snprintf(text, sizeof(text), "--:--  %d.%d %%",
                           (int)(value / 10), (int)(value % 10));
        }
        else if (value < 0)
        {
            (void)snprintf(text, sizeof(text), "--:--  -%d.%d C",
                           (int)((-value) / 10), (int)((-value) % 10));
        }
        else
        {
            (void)snprintf(text, sizeof(text), "--:--  %d.%d C",
                           (int)(value / 10), (int)(value % 10));
        }
    }

    lv_label_set_text(t->tip, text);
    lv_obj_remove_flag(t->tip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(t->tip);

    w = lv_obj_get_content_width(t->chart);
    h = lv_obj_get_content_height(t->chart);
    if ((w <= 0) || (h <= 0) || (t->range_max <= t->range_min))
    {
        return;
    }

    px = (int32_t)(((int64_t)w * (int32_t)idx) /
                   (int32_t)(UI_TREND_POINTS - 1u));
    py = h - (int32_t)(((int64_t)(value - t->range_min) * h) /
                       (t->range_max - t->range_min));
    if (py < 0)
    {
        py = 0;
    }
    if (py > h)
    {
        py = h;
    }

    tw = lv_obj_get_width(t->tip);
    th = lv_obj_get_height(t->tip);
    tx = px - tw / 2;
    ty = py - th - 5;
    if (tx < 0)
    {
        tx = 0;
    }
    if (tx > (w - tw))
    {
        tx = w - tw;
    }
    if (ty < 0)
    {
        ty = py + 5; /* 点太靠上：浮窗改到点下方 */
    }
    if (ty > (h - th))
    {
        ty = h - th;
    }
    if (ty < 0)
    {
        ty = 0;
    }
    lv_obj_set_pos(t->tip, tx, ty);

    t->tip_hide_at = lv_tick_get() + 4000u;
}

/* 在 33ms 的 UI 定时器里顺手收浮窗，不需要额外定时器 */
static void ui_trend_tip_tick(ui_trend_t *t, uint32_t now)
{
    if (t == NULL || t->tip == NULL)
    {
        return;
    }
    if (lv_obj_has_flag(t->tip, LV_OBJ_FLAG_HIDDEN))
    {
        return;
    }
    if ((int32_t)(now - t->tip_hide_at) >= 0)
    {
        lv_obj_add_flag(t->tip, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 把控件从当前父对象挪到 tab 页里，并落到指定坐标（相对 tab 内容区）。
 * 用 align(TOP_LEFT)+set_pos 而不是纯 set_pos：键盘对象创建时带
 * lv_obj_align(TOP_LEFT)，两种写法混用容易在换父后被重新居中对齐。 */
static void ui_move_to_tab(lv_obj_t *obj, lv_obj_t *tab, lv_coord_t x, lv_coord_t y)
{
    if (obj == NULL || tab == NULL)
    {
        return;
    }
    lv_obj_set_parent(obj, tab);
    lv_obj_set_align(obj, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(obj, x, y);
}

static void ui_bind_objects(void)
{
    lv_obj_t *scr      = lv_screen_active();
    lv_obj_t *tabview  = lv_obj_get_child(scr, 0);
    lv_obj_t *content  = NULL;
    lv_obj_t *tab_th   = NULL;
    lv_obj_t *tab_esp  = NULL;
    lv_obj_t *tab_func = NULL;

    if (tabview != NULL && lv_obj_check_type(tabview, &lv_tabview_class))
        content = lv_tabview_get_content(tabview);

    if (content != NULL)
    {
        /* TabView 的内容容器负责滑动翻页，此设置保留顶部按钮切换。 */
        lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
        /* tab 页的顺序由设计器决定，不会因为往里加控件而变；
         * 变的只是 tab 内部子对象的序号，所以这里用固定下标是安全的。 */
        tab_th   = lv_obj_get_child(content, 0); /* tab_59 温湿度监测 */
        tab_esp  = lv_obj_get_child(content, 1); /* tab_60 ESP12S */
        tab_func = lv_obj_get_child(content, 2); /* tab_82 功能 */
    }

    /* ---------- 文字颜色兜底 ----------
     * 这次导出把 tabview 背景改成了深紫 0x4240a9，但生成的代码里没有一个
     * lv_style_set_text_color，全部走 LVGL 默认的黑色 —— 深紫底 + 黑字基本看不清，
     * 看起来就像"中文字体丢了"。其实字体没问题：lv_font_font_zh_16 还在工程里，
     * lv_conf 的字体开关也没动，只是画出来的字和背景一个颜色。
     *
     * tab bar 按钮（PART_ITEMS）和深紫色的 tab_59 用白字；
     * tab_60 是白底（tab_60_style 的 bg 是 0xffffff），必须改回黑字，否则白底白字。
     * 治本的做法是回 AnyUI 里把文字颜色设好，这段只是兜底。
     */
    if (tabview != NULL)
    {
        lv_obj_set_style_text_color(tabview, lv_color_white(), LV_PART_MAIN);
        lv_obj_set_style_text_color(tabview, lv_color_white(), LV_PART_ITEMS);
    }
    if (tab_esp != NULL)
        lv_obj_set_style_text_color(tab_esp, lv_color_black(), LV_PART_MAIN);

    /* ---------- 温湿度页 ---------- */
    if (tab_th != NULL)
    {
        lv_obj_t *cont;

        /* ★ 新导出里 switch_49 被删掉了，tab_59 现在只有 container_43 一个子对象。
         * 原来写死的 lv_obj_get_child(tab_th, 1) 会拿到 NULL，
         * 于是下面整段绑定被跳过 → ui_temp_label 等全为 NULL →
         * 温湿度刷新定时器压根没创建（现象：数字定住不动，串口也不报错）。
         * 两个都改成按类型找，删掉 switch 也不会连带打死温湿度。 */
        ui_led_switch = child_of_class(tab_th, &lv_switch_class, 0); /* 没有就是 NULL */
        cont          = child_of_class(tab_th, &lv_obj_class, 0);    /* container_43 */

        if (cont != NULL)
        {
            /* container_43 里的 label 顺序：label_44(温度标题) → label_45(湿度标题)
             *                                  → label_46(温度值)   → label_47(湿度值)
             * 所以要的是第 2 个和第 3 个（0 基）。chart 插在最前面，不影响这个相对顺序。 */
            ui_temp_label = child_of_class(cont, &lv_label_class, 2); /* label_46 温度值 */
            ui_humi_label = child_of_class(cont, &lv_label_class, 3); /* label_47 湿度值 */
            TH_bar        = child_of_class(cont, &lv_bar_class, 0);   /* bar_48 */

            if (ui_temp_label != NULL && !lv_obj_check_type(ui_temp_label, &lv_label_class))
                ui_temp_label = NULL;
            if (ui_humi_label != NULL && !lv_obj_check_type(ui_humi_label, &lv_label_class))
                ui_humi_label = NULL;
            if (TH_bar != NULL && !lv_obj_check_type(TH_bar, &lv_bar_class))
                TH_bar = NULL;

            /* ---------- 布局微调：两列以容器中线对称 ----------
             * AnyUI 里这几个是手摆的绝对坐标：
             *   左列（温度标题 x=88 / 数值 x=83）中心约 104
             *   右列（湿度标题 x=175 / 数值 x=170）中心约 191
             *   容器 301 宽，中线在 150.5 —— 整体偏左，而且左右间距 87 也不对称。
             * 这里统一改成"相对容器中线对齐"：-75 / +75，正好关于中线对称。
             *
             * 用 align 而不是写死坐标的关键原因：数值文本会从 "9.5" 变成 "-12.5"
             * 甚至 "100.0"，宽度一直在变。写死 x 的话每变一次就左右抖一下，
             * align 是按对象自身中心算的，宽度变了也稳稳对齐。
             *
             * 图表和进度条同理：原来左边留 16、右边留 45，看着偏左，改成居中。
             */
            {
                lv_obj_t *ttl_t = child_of_class(cont, &lv_label_class, 0); /* label_44 温度标题 */
                lv_obj_t *ttl_h = child_of_class(cont, &lv_label_class, 1); /* label_45 湿度标题 */
                lv_obj_t *ch_h  = child_of_class(cont, &lv_chart_class, 0); /* Humi，下面那张 */
                lv_obj_t *ch_t  = child_of_class(cont, &lv_chart_class, 1); /* Temp，上面那张 */

                /* 温度暖色、湿度蓝色；初始量程只是占位，
                 * 第一次载入历史后 ui_trend_autoscale() 会贴合真实跨度。 */
                ui_trend_bind(&s_temp_trend, ch_t, s_temp_points, s_temp_times, 0u,
                              UI_TREND_TEMP_HARD_MIN, UI_TREND_TEMP_HARD_MAX,
                              UI_TREND_TEMP_MIN_SPAN, UI_TREND_TEMP_STEP,
                              0, 500, lv_color_hex(0xff8a3d));
                ui_trend_bind(&s_humi_trend, ch_h, s_humi_points, s_humi_times, 1u,
                              UI_TREND_HUMI_HARD_MIN, UI_TREND_HUMI_HARD_MAX,
                              UI_TREND_HUMI_MIN_SPAN, UI_TREND_HUMI_STEP,
                              0, 1000, lv_color_hex(0x4fc3f7));

                if (ttl_t)          lv_obj_align(ttl_t,        LV_ALIGN_TOP_MID, -75, 8);
                if (ui_temp_label)  lv_obj_align(ui_temp_label, LV_ALIGN_TOP_MID, -75, 44);
                if (ttl_h)          lv_obj_align(ttl_h,        LV_ALIGN_TOP_MID,  75, 8);
                if (ui_humi_label)  lv_obj_align(ui_humi_label, LV_ALIGN_TOP_MID,  75, 44);
                if (TH_bar)         lv_obj_align(TH_bar,        LV_ALIGN_TOP_MID,   0, 76);
                if (ch_t)           lv_obj_align(ch_t,          LV_ALIGN_TOP_MID,   0, 115);
                if (ch_h)           lv_obj_align(ch_h,          LV_ALIGN_TOP_MID,   0, 253);
            }
        }
    }

    /* ---------- ESP12S 页 ---------- */
    if (tab_esp != NULL)
    {
        /* 这一页只有两个 textarea：第 0 个是 text_area_70（接收显示），
         * 第 1 个是 text_area_63（发送输入）。中间夹着的按钮/复选框/键盘都不算。 */
        ui_recv_area = child_of_class(tab_esp, &lv_textarea_class, 0); /* text_area_70 */
        ui_send_area = child_of_class(tab_esp, &lv_textarea_class, 1); /* text_area_63 */

        /* 第一个按钮原来是「\r\n」（只是往输入框里插一个换行，看不出反馈），
         * 功能已改成"发送但不清空"，文字跟着改成"重发"。
         * 在代码里改文字，免得 AnyUI 下次导出又变回 \r\n。 */
        {
            lv_obj_t *btn = child_of_class(tab_esp, &lv_button_class, 0); /* huanhang_button */

            if (btn != NULL)
            {
                lv_obj_t *lbl = lv_obj_get_child(btn, 0); /* label_69 */

                if (lbl != NULL && lv_obj_check_type(lbl, &lv_label_class))
                    lv_label_set_text(lbl, "\351\207\215\345\217\221"); /* 重发 */
            }
        }

        if (ui_recv_area != NULL && !lv_obj_check_type(ui_recv_area, &lv_textarea_class))
            ui_recv_area = NULL;
        if (ui_send_area != NULL && !lv_obj_check_type(ui_send_area, &lv_textarea_class))
            ui_send_area = NULL;
    }

    /* ---------- 功能页：WiFi 热点选择 ----------
     * ★ AnyUI 这一版把这 5 个控件建在了屏幕根上（lv_xxx_create(screen_0.screen_0)），
     *   不是 tab_82 里面。两个后果都很隐蔽：
     *     ① 切回温湿度/串口页，列表和键盘还浮在屏幕上（tabview 裁剪不到它们）；
     *     ② 留在屏幕根上按类找会和别的控件撞车，序号一变就绑错对象。
     *   所以统一挪进 tab_82。
     *
     * 坐标要补偿：tab_82 的原点在屏幕 (-12, 52)
     *   = tabview.pos(-12, 12) + tab bar 高 40。
     * 生成代码写的是屏幕绝对坐标，进 tab 之后要减掉这个原点：
     *   list(1,87)→(13,35)   button(234,56)→(246,4)   label(1,65)→(13,13)
     *   textarea(1,283)→(13,231)   keyboard(-12,320)→(0,268)
     * 校验：keyboard 268+148 = 416 = tab 内容区高度，正好贴底，说明换算对。
     * ⚠ 以后在 AnyUI 里改这几个控件的位置，这里的数字要同步改。
     *   更省事的做法是把它们直接拖进「功能」页再导出，坐标就不用补偿了。 */
    if (tab_func != NULL)
    {
        /* 下面全是绝对坐标，先把 tab 页的内边距钉成 0。
         * 不设的话任何主题/样式给的 padding 都会让整套坐标整体偏移，
         * 而 set_pos 的参照是父对象的【内容区】，不是边框。 */
        lv_obj_set_style_pad_all(tab_func, 0, LV_PART_MAIN);

        ui_move_to_tab(child_of_class(scr, &lv_list_class, 0),     tab_func,  13,  35); /* list_94 */
        ui_move_to_tab(child_of_class(scr, &lv_button_class, 0),   tab_func, 246,   4); /* button_95 */
        ui_move_to_tab(child_of_class(scr, &lv_label_class, 0),    tab_func,  13,  13); /* label_97 */
        ui_move_to_tab(child_of_class(scr, &lv_textarea_class, 0), tab_func,  13, 231); /* text_area_98 */
        ui_move_to_tab(child_of_class(scr, &lv_keyboard_class, 0), tab_func,   0, 268); /* keyboard_99 */

        /* 挪完再按类找 —— 顺序不能反：上面还是屏幕根的子对象，
         * 在 tab_func 里按类找会一个都拿不到（全 NULL，还不报错）。 */
        ui_ap_list    = child_of_class(tab_func, &lv_list_class, 0);
        ui_scan_btn   = child_of_class(tab_func, &lv_button_class, 0);
        ui_status_lbl = child_of_class(tab_func, &lv_label_class, 0); /* label_96 在 button 里，不算直接子对象 */
        ui_pwd_area   = child_of_class(tab_func, &lv_textarea_class, 0);
        ui_pwd_kb     = child_of_class(tab_func, &lv_keyboard_class, 0);

        /* 这一页底色是 tabview 的深紫 0x4240a9，裸 label 默认黑字 → 看不见。
         * 这里兜底改白（和上面 tab_esp 白底改黑字是同一类问题）。 */
        if (ui_status_lbl != NULL)
        {
            lv_obj_set_style_text_color(ui_status_lbl, lv_color_white(), LV_PART_MAIN);
            lv_label_set_text(ui_status_lbl, "\346\234\252\346\211\253\346\217\217"); /* 未扫描 */
        }

        /* 扫描按钮：AnyUI 里的占位文字是 "Button"，改成中文 */
        if (ui_scan_btn != NULL)
        {
            lv_obj_t *lbl = lv_obj_get_child(ui_scan_btn, 0); /* label_96 */

            if (lbl != NULL && lv_obj_check_type(lbl, &lv_label_class))
                lv_label_set_text(lbl, "\346\211\253\346\217\217"); /* 扫描 */

            lv_obj_add_event_cb(ui_scan_btn, scan_clicked, LV_EVENT_CLICKED, NULL);
        }

        /* 密码框：单行 + 密文显示。
         * 注意 one_line 必须在 set_size 之后语义才稳（生成代码已经 set 过 size）。 */
        if (ui_pwd_area != NULL)
        {
            lv_textarea_set_password_mode(ui_pwd_area, true);
            lv_textarea_set_one_line(ui_pwd_area, true);
            lv_textarea_set_max_length(ui_pwd_area, 32);
            lv_textarea_set_placeholder_text(ui_pwd_area, "WiFi \345\257\206\347\240\201"); /* 密码 */

            /* ★ 生成代码里这行是 lv_obj_remove_flag(CLICK_FOCUSABLE)，
             *   焦点能力被关掉 → 永远收不到 LV_EVENT_FOCUSED → 点了不弹键盘。
             *   这一版 text_area_98 恰好没带这行，但 AnyUI 有时会加，
             *   所以这里显式补一次，幂等。 */
            lv_obj_add_flag(ui_pwd_area, LV_OBJ_FLAG_CLICK_FOCUSABLE);

            /* ★ 必须一条一条注册，不能写成 A|B|C|D。
             *   lv_event.c:75 的比较是 `filter == e->code`（相等），不是按位与：
             *       if(filter == LV_EVENT_ALL || filter == e->code)
             *   所以位或出来的组合值永远匹配不上任何真实事件，
             *   回调一次都不会被调用 —— 现象就是"点上去毫无反应，也不报错"。
             *   不想逐条写就只能用 LV_EVENT_ALL，但那会连 DRAW 一起收进回调。 */
            lv_obj_add_event_cb(ui_pwd_area, ta_focus_kb, LV_EVENT_FOCUSED, NULL);
            lv_obj_add_event_cb(ui_pwd_area, ta_focus_kb, LV_EVENT_DEFOCUSED, NULL);
            lv_obj_add_event_cb(ui_pwd_area, ta_focus_kb, LV_EVENT_READY, NULL);
            lv_obj_add_event_cb(ui_pwd_area, ta_focus_kb, LV_EVENT_CANCEL, NULL);
        }

        /* 键盘默认收起。不设的话一进页面就占掉下面半屏。 */
        if (ui_pwd_kb != NULL)
        {
            lv_obj_add_flag(ui_pwd_kb, LV_OBJ_FLAG_HIDDEN);
        }

        /* 清掉设计器里的 "Item 1/2/3" 占位行，等扫描结果来了再填。
         * 先塞一条提示，否则开机看到的是个空心白框，不知道能干嘛。 */
        if (ui_ap_list != NULL)
        {
            /* ★★ 这两行是治"整屏卡死"的关键，别删。
             *
             * 现象：串口刷 `lv_draw_buf_create_ex: No memory: 294x7, cf:16,
             *       stride:1176, 8232Byte`，然后屏幕定住不刷新。
             * 294 正好是列表宽度，7 是滚动条粗细 —— 这是【列表的水平滚动条】。
             *
             * LVGL 9 画半透明滚动条时要开一层 ARGB8888 图层缓冲：
             *   294 × 7 × 4B = 8232 字节，一次就要 8KB。
             * 而对象池在 CCM 里只有 28KB（到 0x10010000 就结束了，加不了），
             * 分不出来就每帧重试、每帧失败 → 画面永远出不来。
             *
             * 根治不是把池子调大，而是不要这个滚动条：
             *   · 只留垂直滚动 —— 列表本来就不该左右滚
             *   · 滚动条干脆不画 —— 没有半透明滚动条就没有 layer */
            lv_obj_set_scroll_dir(ui_ap_list, LV_DIR_VER);
            lv_obj_set_scrollbar_mode(ui_ap_list, LV_SCROLLBAR_MODE_OFF);

            /* 圆角裁剪在 LVGL 9 里要额外开一层 mask 图层，同样从对象池里抠。
             * 列表这种大控件只要有一条边露出圆角，就可能要好几 KB。
             * 方角换来的是不再分配图层 —— 界面上几乎看不出来，值得。 */
            lv_obj_set_style_radius(ui_ap_list, 0, LV_PART_MAIN);
            lv_obj_set_style_clip_corner(ui_ap_list, false, LV_PART_MAIN);

            lv_obj_clean(ui_ap_list);
            lv_list_add_text(ui_ap_list, "\350\257\267\347\202\271\346\211\253\346\217\217"); /* 请点扫描 */
        }

        printf("[UI] func page: list=%p scan=%p lbl=%p pwd=%p kb=%p\r\n",
               (void *)ui_ap_list, (void *)ui_scan_btn, (void *)ui_status_lbl,
               (void *)ui_pwd_area, (void *)ui_pwd_kb);
    }

    /* 顺带把温度 label 实际用的字体指针打出来：
     * font 应该等于 zh16，不相等说明样式继承断了（中文会显示成方块/空白）；
     * 两个都非 0 但屏幕上还是看不见字，那就是颜色问题，不是字体问题。 */
    printf("[UI] bind: temp=%p humi=%p bar=%p sw=%p send=%p recv=%p font=%p zh16=%p\r\n",
           (void *)ui_temp_label, (void *)ui_humi_label, (void *)TH_bar,
           (void *)ui_led_switch, (void *)ui_send_area, (void *)ui_recv_area,
           (void *)(ui_temp_label ? lv_obj_get_style_text_font(ui_temp_label, LV_PART_MAIN) : NULL),
           (void *)&lv_font_font_zh_16);
}

/* ================= 功能页：扫描结果刷新 =================
 * ESP 任务扫完会把 s_scan.version +1，这里只比对这一个 uint32，
 * 变了才重建列表 —— 200ms 轮询的代价就是读一个数，不重建时不碰 LVGL 对象。
 *
 * ★ 为什么不在 ESP 扫完时直接改 list：lv_* 只能在 LVGL 任务里调，
 *   ESP 任务碰了就是跨任务改对象，轻则花屏重则死机。
 */
static uint32_t s_scan_ver_seen;
static uint8_t s_conn_seen = 0xFFu;

static void ui_scan_rebuild(void)
{
    const esp_scan_result_t *r = ESP_GetScanResult();
    uint8_t i;

    if (ui_ap_list == NULL)
    {
        return;
    }

    /* 先清空：lv_obj_clean 只删子对象，list 本体留着 */
    lv_obj_clean(ui_ap_list);

    if (r->count == 0u)
    {
        /* 注意用字：字库是 336 字的子集，"没""找"都不在里面，
         * 写成"没找到热点"会显示成方块。"无热点"三个字都有字形。 */
        lv_list_add_text(ui_ap_list, "\346\227\240\347\203\255\347\202\271"); /* 无热点 */
        return;
    }

    for (i = 0u; i < r->count; i++)
    {
        const esp_ap_info_t *ap = &r->ap[i];
        const char *enc;
        char text[64];
        lv_obj_t *btn;

        switch (ap->ecn)
        {
        case 0u:
            enc = "OPEN";
            break;
        case 1u:
            enc = "WEP";
            break;
        case 2u:
        case 3u:
        case 4u:
            enc = "WPA2";
            break;
        default:
            enc = "WPA3";
            break;
        }

        /* 直接写 dBm，不画信号条：省得为了几个竖条再占一份字库/图形，
         * 而且数字一眼就能比出强弱（-45 比 -72 强）。 */
        (void)snprintf(text, sizeof(text), "%s  %s  %d", enc, ap->ssid, (int)ap->rssi);

        btn = lv_list_add_button(ui_ap_list, NULL, text);
        if (btn != NULL)
        {
            /* user_data 存【扫描表下标】而不是按钮序号：
             * 排序和去重一变，按钮序号就和表对不上，会连到别人的热点。 */
            lv_obj_add_event_cb(btn, ap_clicked, LV_EVENT_CLICKED,
                                (void *)(uintptr_t)(uint32_t)i);
        }
    }

    /* 每次重建列表后都报一次。这个数如果一路往下掉，就是有地方漏了。 */
    ui_mem_report("after-scan");
}

static void ui_scan_timer_cb(lv_timer_t *timer)
{
    const esp_scan_result_t *r = ESP_GetScanResult();
    lv_obj_t *lbl = APP_UI_StatusLabel();
    uint8_t st;

    (void)timer;

    /* ① 有新的扫描结果 */
    if (r->version != s_scan_ver_seen)
    {
        s_scan_ver_seen = r->version;
        ui_scan_rebuild();

        if (lbl != NULL)
        {
            lv_label_set_text_fmt(lbl, "\346\211\253\346\217\217\345\256\214\346\210\220 %u",
                                  (unsigned)r->count); /* 扫描完成 N */
        }
        s_conn_seen = 0xFFu; /* 让下面的连接状态重新刷一次 */
    }

    /* ② 连接状态（连接要 20 秒，得有中间反馈） */
    st = ESP_GetConnState();
    if ((st != s_conn_seen) && (lbl != NULL))
    {
        s_conn_seen = st;

        switch (st)
        {
        case (uint8_t)ESP_CONN_BUSY:
            lv_label_set_text(lbl, "\350\277\236\346\216\245\344\270\255..."); /* 连接中... */
            break;
        case (uint8_t)ESP_CONN_OK:
            lv_label_set_text_fmt(lbl, "\345\267\262\350\277\236\346\216\245 %s",
                                  ESP_GetConnSsid()); /* 已连接 xxx */
            break;
        case (uint8_t)ESP_CONN_FAIL:
            lv_label_set_text(lbl, "\350\277\236\346\216\245\345\244\261\350\264\245"); /* 连接失败 */
            break;
        default:
            break;
        }
    }
}

/* ---------------- 句柄导出 ---------------- */
lv_obj_t *APP_UI_TempLabel(void) { return ui_temp_label; }
lv_obj_t *APP_UI_HumiLabel(void) { return ui_humi_label; }
lv_obj_t *APP_UI_LedSwitch(void) { return ui_led_switch; }
lv_obj_t *APP_UI_SendArea(void)  { return ui_send_area;  }
lv_obj_t *APP_UI_RecvArea(void)  { return ui_recv_area;  }
lv_obj_t *APP_UI_ScanBtn(void)     { return ui_scan_btn;   }
lv_obj_t *APP_UI_StatusLabel(void) { return ui_status_lbl; }
lv_obj_t *APP_UI_ApList(void)      { return ui_ap_list;    }
lv_obj_t *APP_UI_PwdArea(void)     { return ui_pwd_area;   }
lv_obj_t *APP_UI_PwdKeyboard(void) { return ui_pwd_kb;     }

/* 温湿度刷新（33ms ≈ 30fps）。label 仍显示 2 秒一次的实时值；
 * 折线图只在历史环版本变化时重画（1 分钟一个新点，来自 SD 分钟均值）。
 * 进度条复用成距下次采集的倒计时。 */
static void ui_data_timer_cb(lv_timer_t *timer)
{
    (void)timer; // 忽略参数

    TH_Value_t v; // 温湿度值
    TH_GetValue(&v);

    uint32_t now = lv_tick_get_cb();

    ui_trend_sync_history(); /* 有新的分钟记录才重画，平时直接返回 */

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
    }

    //2秒走完一圈
    uint32_t elapsed = now - s_phase_start;
    uint32_t pct = elapsed * 100 / TH_POLL_PERIOD_MS;

    if (pct > 100u)
        pct = 100u;

    lv_bar_set_value(TH_bar, (int32_t)pct, LV_ANIM_OFF);

    /* 点击浮窗 4 秒到期后收起，复用这个 33ms 定时器 */
    ui_trend_tip_tick(&s_temp_trend, now);
    ui_trend_tip_tick(&s_humi_trend, now);
}

/* ESP12S 接收显示（100ms）。只搬运不解析 —— 解析在 ESP12S_Task 里，那边才是唯一读者。 */
static void ui_esp_rx_timer_cb(lv_timer_t *timer)
{
    char     buf[129];
    uint16_t n;
    uint32_t total = 0;
    const char *txt;
    size_t   len;

    (void)timer;

    if (ui_recv_area == NULL)
        return;

    /* 一次最多搬 8 块，避免某次 ESP 吐一大堆时把 LVGL 任务卡住 */
    while (total < 1024u)
    {
        n = ESP_UiTake(buf, (uint16_t)(sizeof(buf) - 1u));
        if (n == 0u)
            break;

        buf[n] = '\0';
        lv_textarea_add_text(ui_recv_area, buf);
        total += n;
    }

    if (total == 0u)
        return; /* 没新数据，连滚动都不做 */

    /* 文本超上限：保留尾部（最新的行），切点对齐到 UTF-8 字符起始 */
    txt = lv_textarea_get_text(ui_recv_area);
    len = (txt != NULL) ? strlen(txt) : 0u;

    if (len > UI_RECV_TEXT_MAX)
    {
        static char tail[UI_RECV_TEXT_MAX + 1];
        size_t keep = UI_RECV_TEXT_MAX;
        size_t cut  = len - keep;

        /* 不切在多字节字符中间，否则屏幕上出现半截乱码 */
        while (cut < len && ((uint8_t)txt[cut] & 0xC0u) == 0x80u)
            cut++;

        keep = len - cut;
        memcpy(tail, txt + cut, keep);
        tail[keep] = '\0';

        lv_textarea_set_text(ui_recv_area, tail);
    }

    /* 贴完滚到最底，否则用户看到的永远是开头的旧内容 */
    lv_obj_scroll_to_y(ui_recv_area, LV_COORD_MAX, LV_ANIM_OFF);
}
