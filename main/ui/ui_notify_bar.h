/**
 * @file ui_notify_bar.h
 * @brief 全局通知栏：圆角矩形悬浮条，位于 lv_layer_top() 最上层。
 *
 * 交互约定：
 * - 所有页面（模式页、设置、锁屏、全屏查看器）之上置顶显示，展开时
 *   覆盖状态栏区域；不移动/不使用任何全屏遮罩，条外的触摸继续穿透。
 * - 从屏幕顶部滑入展开（300 ms ease-out + 透明度渐显），向上滑出收起
 *   （240 ms ease-in + 透明度渐隐）；条内任意位置向上滑动 >= 32 px 收起。
 * - 默认展开后 3 秒自动收起；hold=true 时禁止自动收起（手动上滑仍允许），
 *   hold 释放后重新开始 3 秒计时。
 * - 首次从收起状态展开时投递 HAPTIC_EVENT_NOTIFY（一长一短）；内容更新
 *   或已展开状态下不会重复震动。
 * - 左侧事件图标 + 中间事件文字 + 最右侧可选按键；后续闹钟/系统消息直接
 *   复用同一 API，通过 id 区分来源。
 *
 * 所有函数必须在持有 LVGL 锁的上下文调用；内部不访问 Flash/SD/I2C，
 * 震动只通过 haptic_play() 非阻塞投递。
 */
#ifndef UI_NOTIFY_BAR_H
#define UI_NOTIFY_BAR_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 事件按键点击回调（在 LVGL 线程/CLICKED 中执行，不可阻塞）。 */
typedef void (*ui_notify_action_cb_t)(void *user_data);

/**
 * @brief 创建通知栏（挂在 lv_layer_top()，默认收起隐藏）。
 *
 * 必须在 ui_manager_init() 中、LVGL 主循环开始前调用一次。创建后无需
 * 再调整 z-order；之后弹出的电源/OTA 等模态弹窗位于同层更上方，通知栏
 * 不会遮挡正在进行的确认操作。
 */
void ui_notify_bar_create(void);

/**
 * @brief 展开通知栏并设置内容（已在展开状态时只更新内容）。
 *
 * @param id           事件标识（非 0）；相同 id 表示同一事件的内容刷新
 * @param icon_symbol  左侧图标符号，例如 LV_SYMBOL_BELL
 * @param text         事件文字（18px 全字库显示，过长自动省略）
 * @param button_label 右侧按键文字；NULL/空字符串表示本事件无按键
 * @param action       按键点击回调；button_label 非空时必须有效
 * @param action_data  透传给 action 的上下文
 * @param hold         true=禁止自动收起（手动上滑仍可收起）
 */
void ui_notify_bar_show(uint32_t id, const char *icon_symbol,
                        const char *text, const char *button_label,
                        ui_notify_action_cb_t action, void *action_data,
                        bool hold);

/**
 * @brief 修改当前事件的自动收起保持状态。
 *
 * 仅当通知栏正在显示且 id 匹配时生效。hold 从 true 变为 false 时会把
 * 自动收起截止时间重置为“当前 + 3 秒”，因此番茄钟震动结束后仍有完整
 * 3 秒阅读时间。
 */
void ui_notify_bar_set_hold(uint32_t id, bool hold);

/**
 * @brief 收起通知栏（带向上滑出动画）。
 * @param id 只收起匹配的事件；传 0 表示不校验 id 直接收起
 *
 * 手动上滑/自动超时/事件按键都会走同一收起路径；id 不匹配时忽略。
 */
void ui_notify_bar_hide(uint32_t id);

/** @brief 查询通知栏当前是否处于展开/展开动画中（收起动画开始即 false）。 */
bool ui_notify_bar_is_visible(void);

/** @brief 返回当前/最近一次展示的事件 id；从未展示过时返回 0。 */
uint32_t ui_notify_bar_current_id(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_NOTIFY_BAR_H */
