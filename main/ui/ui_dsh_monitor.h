/**
 * @file ui_dsh_monitor.h
 * @brief “DSH 监控”模式页面：会话标题、逐行任务状态列表、停止本轮与权限审批弹窗。
 *
 * 页面布局（460x460，深色不透明背景，不渲染壁纸）：
 *   - 顶部：当前会话标题（单行，超长省略）；
 *   - 中部：可上下滚动的状态列表。首行是当前总体状态（等待连接、正在
 *     停止、思考中、运行命令等），后面按时间线顺序逐行显示全部项目，
 *     每行包含项目状态/标题/正文/失败结果摘要；
 *   - 底部中央：圆形白底停止按钮，内部为较小黑色圆角矩形；
 *   - 审批弹窗：lv_layer_top 模态层，卡片贴近屏幕下方，样式与关机/配网
 *     弹窗一致，显示工具/命令摘要/原因/目录以及“允许本次/拒绝”两个按键。
 *
 * 本文件负责 UI 骨架与交互回调。网络、配对和协议解析由 DSH 后端模块
 * 通过下面的 setter/show/hide/callback 接口驱动。
 * 除 ui_manager 的创建/模式生命周期钩子（在 LVGL 锁内调用）外，所有
 * setter/show/hide 接口也必须在持有 LVGL 锁时调用；回调在 LVGL 任务中
 * 执行，后端只能投递命令，不能在其中阻塞等待网络或做 JSON/Flash 操作。
 */
#ifndef UI_DSH_MONITOR_H
#define UI_DSH_MONITOR_H

#include <stddef.h>

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 页面按钮动作：停止本轮、审批允许/拒绝、配对确认同意/拒绝。 */
typedef enum {
    UI_DSH_ACTION_STOP = 0,
    UI_DSH_ACTION_ALLOW,
    UI_DSH_ACTION_DENY,
    UI_DSH_ACTION_PAIR_ACCEPT,
    UI_DSH_ACTION_PAIR_DENY,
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

/** 更新状态列表首行的总体状态文本；NULL 或空字符串显示“等待连接”。 */
void ui_dsh_monitor_set_task_status(const char *status);

/**
 * @brief 更新中部逐行状态列表（时间线项目），支持上下滚动。
 *
 * 列表首行始终保留 set_task_status() 的总体状态，其后每个项目一行：
 * command 显示运行中/已完成/失败/已取消 + 工具名/命令摘要（失败时附结果），
 * user/assistant/notice 显示“标题：正文”。每行单行省略，宽度固定；条目
 * 超过可视高度时可上下滑动。新条目到达且列表原本位于底部时自动跟随最新
 * 一行；用户上滑查看历史时保留当前位置。count=0 或 items=NULL 时清空
 * 项目行，只显示总体状态。字段指针在函数返回前会被 LVGL 复制，调用方
 * 无需保留；单次最多显示 40 项（与协议时间线上限一致）。
 */
typedef struct {
    const char *kind;   /**< user / assistant / command / notice */
    const char *title;  /**< 显示标签（用户、DSH、工具名等） */
    const char *text;   /**< 主体文本（可为空） */
    const char *state;  /**< 仅 command：running/done/failed/cancelled */
    const char *result; /**< 仅失败 command 的简短结果（可为空） */
} ui_dsh_item_t;

void ui_dsh_monitor_set_status_items(const ui_dsh_item_t *items,
                                     size_t count);

/** 启用/禁用底部停止键（仅 runState=running 且有 binding 时启用）。 */
void ui_dsh_monitor_set_stop_enabled(bool enabled);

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

/**
 * @brief 显示配对确认弹窗（电脑名称 + 来源 IP，同意/拒绝）。
 *
 * 仅在未配对、DSH 页面在前台、屏幕点亮且 Wi-Fi 已连接时由后端调用；
 * 弹窗样式与审批弹窗一致，位于屏幕下方。点击按钮后自动禁用防止重复
 * 提交；后端负责在同意/拒绝/超时/TCP 断开时调用 hide_pair_request()。
 */
void ui_dsh_monitor_show_pair_request(const char *pc_name,
                                      const char *peer_ip);

/** 隐藏配对确认弹窗（拒绝/超时/TCP 断开/离开模式/锁屏时调用）。 */
void ui_dsh_monitor_hide_pair_request(void);

/** 查询配对确认弹窗当前是否显示（供 ui_manager 拦截全局手势）。 */
bool ui_dsh_monitor_is_pair_request_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_DSH_MONITOR_H */
