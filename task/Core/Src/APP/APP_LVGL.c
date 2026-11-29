#include "APP/APP_LVGL.h"
#include "LVGL/lv_port_indev.h"
#include "UI/setup_ui.h" /* AnyUI 导出的界面入口 setup_ui() */
#include "UI/custom_event.h"
#include "UI/status_bar.h" /* 顶部状态栏：WiFi 图标 + 时间 */
#include "APP/APP_TempHumiPoll.h"
#include "Communication/ESP12S.h"
#include <stdlib.h>
#include <string.h>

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

/* receive 区最多保留多少字符。
 * lv_conf.h 里 LV_MEM_SIZE 只有 28KB，textarea 的文本是堆里分配的，
 * 不设上限跑一晚上就把 LVGL 的堆吃光了（现象：界面突然局部不刷新）。 */
#define UI_RECV_TEXT_MAX 800

static uint32_t s_last_cycle;  // 上次循环时间
static uint32_t s_phase_start; // 上次循环开始时间

static void ui_data_timer_cb(lv_timer_t *timer);
static void ui_esp_rx_timer_cb(lv_timer_t *timer);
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

    /* ★ 必须在 setup_ui() 之后，界面对象这时候才存在 */
    ui_bind_objects();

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

static void ui_bind_objects(void)
{
    lv_obj_t *scr     = lv_screen_active();
    lv_obj_t *tabview = lv_obj_get_child(scr, 0);
    lv_obj_t *content = NULL;
    lv_obj_t *tab_th  = NULL;
    lv_obj_t *tab_esp = NULL;

    if (tabview != NULL && lv_obj_check_type(tabview, &lv_tabview_class))
        content = lv_tabview_get_content(tabview);

    if (content != NULL)
    {
        /* TabView 的内容容器负责滑动翻页，此设置保留顶部按钮切换。 */
        lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
        tab_th  = lv_obj_get_child(content, 0);
        tab_esp = lv_obj_get_child(content, 1);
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

    /* 顺带把温度 label 实际用的字体指针打出来：
     * font 应该等于 zh16，不相等说明样式继承断了（中文会显示成方块/空白）；
     * 两个都非 0 但屏幕上还是看不见字，那就是颜色问题，不是字体问题。 */
    printf("[UI] bind: temp=%p humi=%p bar=%p sw=%p send=%p recv=%p font=%p zh16=%p\r\n",
           (void *)ui_temp_label, (void *)ui_humi_label, (void *)TH_bar,
           (void *)ui_led_switch, (void *)ui_send_area, (void *)ui_recv_area,
           (void *)(ui_temp_label ? lv_obj_get_style_text_font(ui_temp_label, LV_PART_MAIN) : NULL),
           (void *)&lv_font_font_zh_16);
}

/* ---------------- 句柄导出 ---------------- */
lv_obj_t *APP_UI_TempLabel(void) { return ui_temp_label; }
lv_obj_t *APP_UI_HumiLabel(void) { return ui_humi_label; }
lv_obj_t *APP_UI_LedSwitch(void) { return ui_led_switch; }
lv_obj_t *APP_UI_SendArea(void)  { return ui_send_area;  }
lv_obj_t *APP_UI_RecvArea(void)  { return ui_recv_area;  }

/* 温湿度刷新（33ms ≈ 30fps）。数值来自 RS485 采集任务，2 秒一次，
 * 这里只做"取最新值贴到 label"。进度条复用成距下次采集的倒计时。 */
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
    }

    //2秒走完一圈
    uint32_t elapsed = now - s_phase_start;
    uint32_t pct = elapsed * 100 / TH_POLL_PERIOD_MS;

    if (pct > 100u)
        pct = 100u;

    lv_bar_set_value(TH_bar, (int32_t)pct, LV_ANIM_OFF);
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
