/**
 * @file ui_wifi_settings.h
 * @brief Wi-Fi 设置/配网子页：开关 + 已保存网络 + 扫描列表 + 密码输入弹窗。
 *
 * 页面样式、布局和进入/退出动画与蓝牙设置子页一致：全屏深色页从右侧
 * 350ms ease-out 滑入/滑出，左上角 44x44 返回箭头；是设置主页的视觉
 * 子页，不改变设置主页网格、状态栏或手势。
 *
 * 数据来自 wifi_audio.h；本页不直接访问 SDIO、Wi-Fi 协议栈或 Flash。
 * 点击扫描到的网络打开密码弹窗（lv_layer_top），包含 SSID/密码两栏
 * 和屏幕底部动画展开的 LVGL 键盘；点击键盘外任意区域仅收起键盘并让
 * 弹窗动画下移，不关闭弹窗。蓝牙/Wi-Fi 互斥由后端 wifi_audio/bt_audio
 * 保证，页面退出时同步设置主页两个入口配色。
 *
 * 所有接口要求调用方持有 LVGL 锁。
 */
#ifndef UI_WIFI_SETTINGS_H
#define UI_WIFI_SETTINGS_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 创建 Wi-Fi 设置/配网子页（初始隐藏，位于屏幕右侧）。 */
void ui_wifi_settings_create(lv_obj_t *parent);

/** @brief 从右侧滑入子页，并请求开始扫描。重复调用不重播动画。 */
void ui_wifi_settings_show(void);

/** @brief 收起弹窗/键盘并停止扫描，从当前位置滑出到右侧。 */
void ui_wifi_settings_hide(void);

/** @brief 进入锁屏前收起本页；不改变 Wi-Fi 电源意图。 */
void ui_wifi_settings_close_for_lock(void);

/** @brief 子页是否可见（供 ui_manager 拦截下层手势）。 */
bool ui_wifi_settings_is_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_WIFI_SETTINGS_H */
