/**
 * @file ui_dsh_monitor.h
 * @brief “DSH 监控”模式页面：会话标题、任务状态、停止本轮与权限审批弹窗。
 *
 * 页面布局（460x460，深色不透明背景，不渲染壁纸）：
 *   - 顶部：当前会话标题（单行，超长省略）；
 *   - 中部：当前任务执行状态（思考中、运行命令、写入、编辑等）；
 *   - 底部中央：圆形白底停止按钮，内部为较小黑色圆角矩形；
 *   - 审批弹窗：lv_layer_top 模态层，卡片贴近屏幕下方，样式与关机/配网
 *     弹窗一致，显示工具/命令摘要/原因/目录以及“允许本次/拒绝”两个按键。
 *
 * 本文件当前只负责 UI 骨架与交互回调。网络、TLS、配对和协议解析由后续
 * DSH 后端模块通过下面的 setter/show/hide/callback 接口驱动。
 * 除 ui_manager 的创建/模式生命周期钩子（在 LVGL 锁内调用）外，所有
 * setter/show/hide 接口也必须在持有 LVGL 锁时调用；回调在 LVGL 任务中
 * 执行，后端只能投递命令，不能在其中阻塞等待网络或做 JSON/Flash 操作。
 */
#ifndef UI_DSH_MONITOR_H
#define UI_DSH_MONITOR_H

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 页面按钮动作：停止本轮、审批允许本次、审批拒绝。 */
typedef enum {
    UI_DSH_ACTION_STOP = 0,
    UI_DSH_ACTION_ALLOW,
    UI_DSH_ACTION_DENY,
} ui_dsh_action_t;

/** 按钮动作回调（在 LVGL 任务上下文执行）。 */
typedef void (*ui_dsh_action_cb_t)(ui_dsh_action_t action);

/**
 * @brief 权限审批显示内容，对应 DSH 设备协议中的 approval 对象。
 *
 * 字段均可为 NULL 或空字符串；为空时对应文本行隐藏。title 在 UI 上使用
 * 固定文案“允许本次操作？”，scope 固定为 once，因此不单独传入。
 * 指针内容在函数返回前被 LVGL 复制，调用方无需保留。
 */
typedef struct {
    const char *tool;   /**< 工具名，例如 pwsh / edit_file */
    const char *text;   /**< 命令或参数摘要 */
    const char *reason; /**< 申请原因（可选） */
    const char *cwd;    /**< 工作目录（可选） */
} ui_dsh_approval_t;

/** 创建 DSH 监控页面（挂在主屏幕，默认隐藏，由 ui_manager 管理显示）。 */
void ui_dsh_monitor_create(lv_obj_t *parent);

/** 获取页面对象，供 ui_manager 存入模式页数组。 */
lv_obj_t *ui_dsh_monitor_get_page(void);

/** 进入 DSH 模式时调用（当前仅保留生命周期钩子，后续接连接管理）。 */
void ui_dsh_monitor_on_mode_enter(void);

/** 离开 DSH 模式时调用：关闭审批弹窗，避免顶层模态残留在其他页面上。 */
void ui_dsh_monitor_on_mode_leave(void);

/** 锁屏/关机前调用：立即隐藏审批弹窗，不改变页面标题/状态内容。 */
void ui_dsh_monitor_close_for_lock(void);

/** 注册停止/审批按钮动作回调；NULL 表示暂无后端处理。 */
void ui_dsh_monitor_set_action_callback(ui_dsh_action_cb_t cb);

/** 更新顶部会话标题；NULL 或空字符串显示“未连接”。 */
void ui_dsh_monitor_set_session_title(const char *title);

/** 更新中央任务状态文本；NULL 或空字符串显示“等待连接”。 */
void ui_dsh_monitor_set_task_status(const char *status);

/**
 * @brief 显示权限审批弹窗并重置按钮为可点击。
 *
 * 弹窗每次显示时都会重新启用两个按键；后端在收到用户决定后应调用
 * ui_dsh_monitor_hide_approval()，或在 stale_approval/新审批到达时再次
 * 调用本函数覆盖内容。点击按钮后 UI 会自动禁用两个按键以防重复提交。
 */
void ui_dsh_monitor_show_approval(const ui_dsh_approval_t *info);

/** 隐藏权限审批弹窗（断线、审批结束、stale_approval 或离开模式时调用）。 */
void ui_dsh_monitor_hide_approval(void);

/** 查询审批弹窗当前是否显示（供 ui_manager 拦截全局手势）。 */
bool ui_dsh_monitor_is_approval_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_DSH_MONITOR_H */
