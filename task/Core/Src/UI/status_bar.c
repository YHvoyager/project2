/**
 * @file status_bar.c
 * @brief 顶部状态栏：WiFi 连接状态图标 + RTC 时间
 *
 * 图标三态：
 *   已连接  绿色 LV_SYMBOL_WIFI
 *   连接中  橙色 LV_SYMBOL_WIFI（CWJAP 已发出、还没结果）
 *   未连接  灰色 LV_SYMBOL_WIFI + LV_SYMBOL_CLOSE（wifi 后面带个叉）
 *
 * 状态来源是 ESP_IsWifiConnected() / ESP_IsWifiTrying()，
 * 这两个值在 ESP_ReadLine 里按 URC 实时更新，掉线能立刻反映出来。
 */

#include "UI/status_bar.h"
#include "rtc.h"
#include "Communication/ESP12S.h"

/* 状态栏专用小字库（16px）：ASCII 全部 + 一二三四五六日周，由 lv_font_conv 生成。
 * 为什么不直接用 lv_font_font_zh_16：那个字库的字符集里**没有"一二三四五六"**，
 * 写"周一"会变成方框。这个专项字库 53KB，只给状态栏用。 */
LV_FONT_DECLARE(lv_font_status_16);

/* ---------------- 可调参数 ---------------- */
#define SB_H            24    /* 状态栏高度，和 AnyUI 里给 tabview 让出的 24px 对应 */
#define SB_PAD_X        8     /* 左右内边距 */
#define SB_BG_COLOR     0x1B1B1F /* 背景：近黑，压在浅色 tab bar 上对比清楚 */

#define SB_COLOR_ON     0x12B76A /* 已连接：绿 */
#define SB_COLOR_WAIT   0xF79009 /* 连接中：橙 */
#define SB_COLOR_OFF    0x98A2B3 /* 未连接：灰 */
#define SB_COLOR_DATE   0xD0D5DD /* 日期：浅灰，比时间弱一档 */

#define SB_WIFI_FORCE_NONE 0xFF

/* 200ms 轮询。以前是 1000ms，加秒之后 1 秒的周期和 RTC 的秒边界对不上，
 * 会出现"同一秒显示两次、下一跳直接跳过"的抖动。200ms 靠下面的
 * "值没变就不刷"去重，既跟得上秒跳变，又不会每 200ms 都重绘。 */
#define SB_TICK_MS      200

/* ---------------- 内部状态 ---------------- */
static lv_obj_t *s_root;     /* 状态栏容器 */
static lv_obj_t *s_wifi_lbl; /* 左侧 WiFi 图标 */
static lv_obj_t *s_time_lbl; /* 右侧 时:分:秒 */
static lv_obj_t *s_date_lbl; /* 中间 月-日 星期几 */

/* HAL 的 RTC_WeekDay：1=周一 … 7=周日。
 * 全部写成八进制 UTF-8 转义 —— AC5 不认 "\u6e29" 这种 UCN，会转成 UCS-2，
 * 但八进制字节序列是原样进 .rodata 的，跟编译器无关。 */
static const char *const k_week_cn[] = {
    "\345\221\250\344\270\200", /* 周一 */
    "\345\221\250\344\272\214", /* 周二 */
    "\345\221\250\344\270\211", /* 周三 */
    "\345\221\250\345\233\233", /* 周四 */
    "\345\221\250\344\272\224", /* 周五 */
    "\345\221\250\345\205\255", /* 周六 */
    "\345\221\250\346\227\245", /* 周日 */
};

/* 手动强制状态：0xFF = 不强制，跟随 ESP 实际状态。
 * 由任意任务写入，单字节读写原子，不需要加锁。 */
static volatile uint8_t s_wifi_force = SB_WIFI_FORCE_NONE;
static uint8_t          s_wifi_shown = 0xFF; /* 0xFF = 还没画过，强制首帧刷新 */

static int s_hh = -1, s_mm = -1, s_ss = -1;   /* -1 = 还没显示过，强制首帧刷新 */
static int s_mon = -1, s_day = -1, s_wd = -1;

/* ---------------- 对外接口 ---------------- */

void StatusBar_SetWifi(sb_wifi_t st)
{
    /* 只写变量，不碰任何 lv_ 接口 —— 所以 ESP 任务里也能直接调。
     * 平时用不上：默认就是自动跟随 ESP 的真实状态。 */
    s_wifi_force = (uint8_t)st;
}

/* ---------------- 内部实现 ---------------- */

static void sb_apply_wifi(uint8_t st)
{
    switch (st)
    {
    case (uint8_t)SB_WIFI_ON:
        lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(SB_COLOR_ON), 0);
        break;

    case (uint8_t)SB_WIFI_CONNECTING:
        lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(SB_COLOR_WAIT), 0);
        break;

    default:
        /* 断开：wifi 弧线后面跟一个叉。这两个码位都在 Montserrat 自带的
         * FontAwesome 子集里（0xF1EB / 0xF00D），不用额外字库。
         * 想做成"一条斜杠压在 wifi 上"的效果要另加对象并做旋转变换，
         * 24px 高的小图标不值得 —— 加个叉已经一眼能分辨。 */
        lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI " " LV_SYMBOL_CLOSE);
        lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(SB_COLOR_OFF), 0);
        break;
    }
}

/**
 * @brief 1 秒一次的刷新：读 RTC + 同步 WiFi 状态
 * @note  跑在 lv_timer_handler() 所在任务（lvgl 任务）里，碰 UI 是安全的
 */
static void sb_tick_cb(lv_timer_t *timer)
{
    (void)timer;

    /* ---- 日期 + 时间：秒变了才动时间，日期/星期变了才动日期 ----
     * 每次都 set_text 会触发局部重绘，虽然只有 320x24 一小块，
     * 但能省就省 —— 屏幕上任何一次无谓重绘都是在占 SPI 带宽。 */
    {
        uint8_t mon = 0, day = 0, hh = 0, mi = 0, ss = 0, wd = 0;

        if (RTC_GetDateTime(NULL, &mon, &day, &hh, &mi, &ss, &wd) == HAL_OK)
        {
            if ((int)hh != s_hh || (int)mi != s_mm || (int)ss != s_ss)
            {
                s_hh = (int)hh;
                s_mm = (int)mi;
                s_ss = (int)ss;
                lv_label_set_text_fmt(s_time_lbl, "%02d:%02d:%02d", s_hh, s_mm, s_ss);
            }

            if ((int)mon != s_mon || (int)day != s_day || (int)wd != s_wd)
            {
                s_mon = (int)mon;
                s_day = (int)day;
                s_wd  = (int)wd;
                /* wd 可能是 0（首次读、备份域丢电后日期域没写），兜底按周日算 */
                lv_label_set_text_fmt(s_date_lbl, "%02d-%02d %s",
                                      s_mon, s_day,
                                      k_week_cn[(s_wd >= 1 && s_wd <= 7) ? (s_wd - 1) : 6]);
            }
        }
    }

    /* ---- WiFi：状态变了才重画，没变一个字节都不发 ---- */
    {
        uint8_t st;

        if (s_wifi_force != SB_WIFI_FORCE_NONE)
            st = s_wifi_force;
        else if (ESP_IsWifiConnected())
            st = (uint8_t)SB_WIFI_ON;
        else if (ESP_IsWifiTrying())
            st = (uint8_t)SB_WIFI_CONNECTING;
        else
            st = (uint8_t)SB_WIFI_OFF;

        if (st != s_wifi_shown)
        {
            s_wifi_shown = st;
            sb_apply_wifi(st);
        }
    }
}

void StatusBar_Init(lv_obj_t *root)
{
    if (s_root != NULL)
        return; /* 已经建过，重复调用直接返回（防止重进界面时建两份） */

    if (root != NULL)
    {
        /* 用调用者给的容器 */
        s_root = root;
    }
    else
    {
        /* 没有就自己建：挂在 lv_layer_top()，切屏幕/切 tab 都不会消失，
         * 且不占用 AnyUI 导出结构体的成员序号（ui_bind_objects 里那些
         * lv_obj_get_child(scr, 0) 的假设不会被破坏）。 */
        s_root = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_root, lv_pct(100), SB_H);
        lv_obj_set_pos(s_root, 0, 0);
    }

    /* 样式统一补正：圆角/边框/内边距都要清掉，
     * 否则 lv_obj 默认带圆角和边框，24px 高的条上很明显 */
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(SB_BG_COLOR), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);

    /* 不清这两条：容器会在 320x24 里滚出一条滚动条，还会把下层的点击吃掉 */
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_CLICKABLE);

    /* ---- 左侧：WiFi 图标 ----
     * 字体必须是 Montserrat：lv_font_font_zh_16 的字符集是 0x20-0x7F + 中文字表，
     * 不含 0xF1EB，用中文字体显示会变成一个空方块。 */
    s_wifi_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_wifi_lbl, &lv_font_montserrat_14, 0);
    lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI);
    lv_obj_align(s_wifi_lbl, LV_ALIGN_LEFT_MID, SB_PAD_X, 0);

    /* ---- 中间：日期 + 星期 ----
     * "11-29 周六" 固定 8 个字符宽，所以居中不会随日期变化而左右抖。
     * 居中位置 -26：WiFi 图标占 8~19、时间占 249~312，
     * 两者之间的空档中心在 134，相对容器中线 160 就是 -26。 */
    s_date_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_date_lbl, &lv_font_status_16, 0);
    lv_obj_set_style_text_color(s_date_lbl, lv_color_hex(SB_COLOR_DATE), 0);
    lv_label_set_text(s_date_lbl, "--/-- --");
    lv_obj_align(s_date_lbl, LV_ALIGN_CENTER, -26, 0);

    /* ---- 右侧：时:分:秒 ----
     * 用 align(RIGHT_MID) 而不是写死坐标：文本从 "09:05:01" 变成 "23:59:58"
     * 宽度不变，但右对齐能保证始终贴住右边，不用算宽度。 */
    s_time_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_time_lbl, &lv_font_status_16, 0);
    lv_obj_set_style_text_color(s_time_lbl, lv_color_white(), 0);
    lv_label_set_text(s_time_lbl, "--:--:--");
    lv_obj_align(s_time_lbl, LV_ALIGN_RIGHT_MID, -SB_PAD_X, 0);

    /* 先画一次首帧，别让用户干等 200ms 才看见 */
    sb_tick_cb(NULL);

    lv_timer_create(sb_tick_cb, SB_TICK_MS, NULL);
}
