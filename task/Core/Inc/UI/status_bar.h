/**
 * @file status_bar.h
 * @brief 顶部状态栏（仿手机）：WiFi 连接状态图标 + 时间
 *
 * 显示内容：
 *   左侧  LV_SYMBOL_WIFI（Montserrat 自带 FontAwesome 码位 0xF1EB）+ 颜色表状态
 *   右侧  "HH:MM"，数据来自 RTC
 *
 * 线程模型：
 *   StatusBar_Init()   只能在 LVGL 任务里调（会创建 lv_obj / lv_label）
 *   StatusBar_SetWifi() 任意任务都能调，只写一个 volatile 变量，
 *                       真正的界面刷新由 1 秒的 lv_timer 在 LVGL 任务里做
 *                       （LVGL 不是线程安全的，跨任务直接 set_text 会花屏甚至死机）
 */

#ifndef STATUS_BAR_H
#define STATUS_BAR_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    SB_WIFI_OFF = 0,   /* 未连接：灰 */
    SB_WIFI_CONNECTING, /* 连接中：橙 */
    SB_WIFI_ON          /* 已连接：绿 */
} sb_wifi_t;

/**
 * @brief 创建状态栏
 * @param root 要往里放状态栏的父对象：
 *             - 传 NULL：自己新建一个 320x24 的条挂到 lv_layer_top()，
 *               与 AnyUI 导出的界面完全解耦（推荐，导出不会覆盖它）
 *             - 传你画的容器：直接把那个容器当状态栏用，只做样式补正
 * @note  必须在 LVGL 任务里、setup_ui() 之后调用
 */
void StatusBar_Init(lv_obj_t *root);

/**
 * @brief 强制指定 WiFi 状态（默认不用调）
 * @note  默认行为是自动跟随 ESP_IsWifiConnected() / ESP_IsWifiTrying()，
 *        也就是状态栏会实时反映模块的真实连接情况。
 *        只有想临时覆盖显示（比如没接模块做调试）时才需要调这个。
 *        可在任意任务里调：只写一个 volatile 变量，不碰 LVGL 接口。
 */
void StatusBar_SetWifi(sb_wifi_t st);

#ifdef __cplusplus
}
#endif

#endif /* STATUS_BAR_H */
