/**
 * @file ui_settings.h
 * @brief 设置页面 —— 从屏幕上边缘下滑展开，占满全屏
 *
 * 页面内放置圆形按钮（两列排列），可上下滚动。
 * 当前按钮：WiFi设置、蓝牙、姿态感应设置、时钟设置、锁屏页面设置。
 * - 无线网络：短按切换 Wi-Fi 开关（自动关闭蓝牙）；长按进入配网页；
 * - 蓝牙：短按切换蓝牙开关（自动关闭 Wi-Fi）；长按进入蓝牙设置子页；
 * - 姿态感应/时钟：点击进入各自的独立子页；
 * - 其余条目保留原入口/占位行为。
 * 点击按钮可进入对应详细设置子页面；在屏幕下边缘上滑可收起设置页面。
 * 设置页面展开时状态栏隐藏。
 */

#ifndef UI_SETTINGS_H
#define UI_SETTINGS_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 创建设置页面 */
void ui_settings_create(lv_obj_t *parent);

/** @brief 展开设置页面（从顶部下滑动画） */
void ui_settings_show(void);

/** @brief 收起设置页面（向顶部上滑动画） */
void ui_settings_hide(void);

/** @brief 查询设置页面是否展开 */
bool ui_settings_is_visible(void);

/**
 * @brief 按 bt_audio 的电源意图刷新蓝牙入口按钮的开/关外观。
 *
 * 开启时按钮反白、关闭时恢复深灰；只改颜色，不改尺寸、网格、手势或
 * 图标字形。设置页短按、设置页展开以及蓝牙子页关闭后调用；状态未变化
 * 时不重复设置样式。调用方需持有 LVGL 锁。
 */
void ui_settings_refresh_bluetooth(void);

/**
 * @brief 按 wifi_audio 的电源意图刷新 Wi-Fi 入口按钮配色。
 *
 * 与蓝牙入口共用同一套反白/深灰样式；蓝牙/Wi-Fi 互斥切换后由设置页、
 * 两个设置子页的退出回调调用。调用方需持有 LVGL 锁。
 */
void ui_settings_refresh_wifi(void);

/**
 * @brief 刷新标题右侧的 P4/U4 版本标签：V<p4>(<u4>)。
 *
 * P4 版本来自 app descriptor；U4 版本来自 bt_audio 的最近一次 FW_INFO
 * 缓存，未知时显示 "--"。只在文本变化时改写标签，不改变标题位置、网格
 * 或手势。调用方需持有 LVGL 锁；设置页可见时由 1 秒状态刷新周期调用。
 */
void ui_settings_refresh_version(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_SETTINGS_H */
