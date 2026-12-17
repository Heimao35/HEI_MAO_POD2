/**
 * @file ui_alarm_page.h
 * @brief 时钟模式“闹钟”子页：实时时钟、5 个闹钟列表与全屏编辑子页。
 *
 * 功能移植自 ESP-TERMINAL 示例的 ui_menu_alarm.c，并按本项目规范调整：
 * - 顶部实时时间使用与番茄钟相同的 48px 滚动数字动画，日期/星期中文化；
 * - 列表显示 5 个闹钟槽：项目风格开关（白色选中轨道 + SWITCH 震动）、
 *   时间与中文星期摘要；点击时间区域进入编辑子页；
 * - 编辑子页的小时/分钟滚轮采用时钟设置页（ui_clock_settings.c）同款
 *   样式/吸附动画，并复用其逐档棘轮震动跟踪逻辑；
 * - 星期按键使用“周一..周天”中文标签，选中为项目统一的白色底 + 黑字，
 *   按下带 ui_apply_pressed_style 与按钮点击触觉；
 * - 修改直接写 alarm 模块 RAM（NVS 保存由现有 player_settings 快照完成）；
 * - 编辑子页从右侧滑入/滑出，期间不冒泡手势，阻止切页/边缘面板。
 *
 * 所有函数必须在 LVGL 锁内调用；本模块不访问 Flash/SD/I2C。
 */
#ifndef UI_ALARM_PAGE_H
#define UI_ALARM_PAGE_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 在给定的闹钟子页容器（s_alarm_page）内创建页面内容与编辑子页。 */
void ui_alarm_page_create(lv_obj_t *parent);

/**
 * @brief 刷新闹钟页实时时钟与日期（由时钟模式 100ms 轮询调用）。
 *
 * 仅当闹钟子页可见且编辑子页未打开时由 ui_clock_mode 调用；内部按 RTC
 * 快照秒数变化驱动滚动数字动画；隐藏较久后首次刷新直接对齐，不漫长滚动。
 */
void ui_alarm_page_refresh(void);

/** @brief 从 alarm 模块 RAM 重新同步 5 行列表（时间、星期摘要、开关）。 */
void ui_alarm_page_sync_rows(void);

/** @brief 查询闹钟编辑子页是否处于显示/滑入状态（供 ui_manager 拦截手势）。 */
bool ui_alarm_page_edit_visible(void);

/** @brief 立即关闭编辑子页（锁屏/离开时钟模式时调用，无动画）。 */
void ui_alarm_page_close_edit_immediately(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_ALARM_PAGE_H */
