/**
 * @file ui_clock_mode.h
 * @brief “时钟”模式页面：番茄钟（默认）+ 闹钟两个横向子页。
 *
 * - 模式页本身由 ui_manager 作为普通模式页面（UI_MODE_CLOCK）管理；
 * - 页面默认停在番茄钟；左右滑动（在 ui_manager 手势中识别后调用
 *   ui_clock_mode_show_page()）在番茄钟与闹钟之间做水平滑动切换；
 * - 不保存子页状态：每次进入该模式时 ui_clock_mode_on_mode_enter()
 *   强制复位到番茄钟页；
 * - 番茄钟逻辑与界面交互移植自 ESP-TERMINAL 示例：拖动环形刻度盘选择
 *   档位，松手即开始倒计时；拖动跨档使用与时钟设置页一致的棘轮震动；
 *   中央点击取消；数字使用滚动条动画；倒计时结束/提醒由 pomodoro 后台
 *   模块驱动，通知栏与“时间到！”事件也在此模块统一同步；
 * - 闹钟子页（ui_alarm_page.c）显示实时时钟 + 5 个闹钟列表/编辑子页，
 *   响铃由 alarm 后台模块驱动；通知栏显示“闹钟：时:分”+“停止”并保持
 *   到 60 轮震动结束或用户点击停止。
 */
#ifndef UI_CLOCK_MODE_H
#define UI_CLOCK_MODE_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 时钟模式内的两个横向子页。 */
typedef enum {
    UI_CLOCK_PAGE_POMODORO = 0, /**< 番茄钟（进入模式时的默认页） */
    UI_CLOCK_PAGE_ALARM = 1,    /**< 闹钟（实时时钟 + 5 槽列表 + 编辑页） */
} ui_clock_page_t;

/** @brief 创建时钟模式页面（挂在主屏幕，默认隐藏）。 */
void ui_clock_mode_create(lv_obj_t *parent);

/** @brief 获取时钟模式页面对象（交给 ui_manager 存入 s_mode_pages）。 */
lv_obj_t *ui_clock_mode_get_page(void);

/**
 * @brief 进入时钟模式：取消子页动画并强制回到番茄钟页，刷新计时显示。
 * 由 ui_manager_switch_mode() 在目标模式为 UI_MODE_CLOCK 时调用。
 */
void ui_clock_mode_on_mode_enter(void);

/** @brief 离开时钟模式：停止子页切换动画并复位拖动状态。 */
void ui_clock_mode_on_mode_leave(void);

/**
 * @brief 水平滑动切换子页（带 350 ms 水平滑动动画）。
 * @param page 目标子页；与当前页相同时直接返回
 */
void ui_clock_mode_show_page(ui_clock_page_t page);

/** @brief 查询当前显示的子页。 */
ui_clock_page_t ui_clock_mode_current_page(void);

/**
 * @brief 闹钟编辑子页是否可见（供 ui_manager 在其打开时拦截全局手势）。
 */
bool ui_clock_mode_alarm_edit_visible(void);

/** @brief 锁屏/关机时立即关闭闹钟编辑页（无动画，后台计时与响铃不受影响）。 */
void ui_clock_mode_close_for_lock(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_CLOCK_MODE_H */
