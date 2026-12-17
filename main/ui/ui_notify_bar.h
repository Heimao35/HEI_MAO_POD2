/**
 * @file ui_notify_bar.h
 * @brief 全局通知栏：支持多条同时存在的圆角矩形悬浮通知条。
 *
 * 层级与布局：
 * - 容器挂在 lv_layer_top()，在所有模式页/设置/锁屏/全屏查看器之上；
 *   条外透明区域不阻挡下层触摸；后弹出的电源/OTA 模态弹窗仍在更上方。
 * - 最多同时显示 4 条（444x96、圆角 24、间距 8），最新通知固定在最上方
 *   y=8；已有通知自动向下移动让位；任一条收起后，其余通知自动上移补位。
 *   4 条总高度 8+4×96+3×8=416px，不超出 460px 屏幕。
 *
 * 交互（每条独立）：
 * - 从顶部滑入展开（300 ms ease-out + 透明度渐显），向上滑出收起
 *   （240 ms ease-in + 透明度渐隐）；其它通知条同时以 260 ms 位移让位/回位。
 * - 条内任意位置向上滑动 >= 20px 且 |dy|>|dx| 立即收起该条；每个条有
 *   独立的事件图标、事件文字与可选右侧按键。
 * - 默认展开后 3 秒自动收起；hold=true 时禁止自动收起（手动上滑仍可），
 *   hold 释放后重新计 3 秒。
 * - 每条新通知首次展开时投递 HAPTIC_EVENT_NOTIFY（一长一短）；同一 id
 *   的内容刷新不会重复震动/重排。
 * - 同一 id 再次 show 时原地更新内容、按键与 hold 状态，不改变堆叠位置。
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
 * @brief 创建通知层容器与通知条槽位（挂在 lv_layer_top()，默认全部隐藏）。
 *
 * 必须在 ui_manager_init() 中、LVGL 主循环开始前调用一次。
 */
void ui_notify_bar_create(void);

/**
 * @brief 展开一条通知并设置内容（相同 id 已显示时只更新该条内容）。
 *
 * @param id           事件标识（非 0）；相同 id 表示同一事件的内容刷新
 * @param icon_symbol  左侧图标符号，例如 LV_SYMBOL_BELL
 * @param text         事件文字（18px 全字库显示，过长自动省略）
 * @param button_label 右侧按键文字；NULL/空字符串表示本事件无按键
 * @param action       按键点击回调；button_label 非空时必须有效
 * @param action_data  透传给 action 的上下文
 * @param hold         true=禁止自动收起（手动上滑仍可收起）
 *
 * 若是新的 id：插入堆叠最上方（y=8），已有通知条下移一条；若槽位已满
 * （4 条同时显示），最底部的最旧通知条会被立即收起让出槽位。
 */
void ui_notify_bar_show(uint32_t id, const char *icon_symbol,
                        const char *text, const char *button_label,
                        ui_notify_action_cb_t action, void *action_data,
                        bool hold);

/**
 * @brief 修改指定通知的自动收起保持状态。
 *
 * 仅当该 id 正在显示时生效。hold 从 true 变为 false 时会把该条自动
 * 收起截止时间重置为“当前 + 3 秒”。
 */
void ui_notify_bar_set_hold(uint32_t id, bool hold);

/**
 * @brief 收起通知（带向上滑出动画；其余通知条同时上移补位）。
 * @param id 只收起匹配的事件；传 0 表示收起当前所有通知
 *
 * 手动上滑/自动超时/事件按键都会走同一收起路径；id 不存在时忽略。
 */
void ui_notify_bar_hide(uint32_t id);

/** @brief 查询是否至少有一条通知处于展开/展开动画中。 */
bool ui_notify_bar_is_visible(void);

/**
 * @brief 查询指定 id 的通知当前是否正在显示（含展开动画，收起开始即 false）。
 *
 * 多条通知同时存在时，控制逻辑应使用本函数按事件 id 判断自己的通知
 * 是否仍在显示，而不是用全局 is_visible()/current_id()。
 */
bool ui_notify_bar_is_showing(uint32_t id);

/** @brief 返回当前最上方（最新）可见通知的事件 id；无通知时返回 0。 */
uint32_t ui_notify_bar_current_id(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_NOTIFY_BAR_H */
