/**
 * @file ui_dsh_monitor.h
 * @brief “DSH 监控”模式页面：会话标题、总体状态、步骤/最终回答滚动区、停止键与审批弹窗。
 *
 * 页面布局（460x460，深色不透明背景，不渲染壁纸）：
 *   - 顶部：当前会话标题（单行，超长省略）；
 *   - 总体状态行：等待连接/正在停止/空闲/思考中/工具步骤名等；没有转录内容时
 *     居中显示，有内容时固定在标题下方；
 *   - 中部滚动转录区：当前最新一轮的步骤行（“状态 步骤名 耗时”）以及该轮
 *     正常完成后追加的最终回答（纯文本按宽度折行）。固定只创建 11 个可见
 *     行标签，滚动时刷新窗口内容；running 行用本地单调时钟每 200ms 刷新。
 *   - 底部中央：圆形白底停止按钮，内部为较小黑色圆角矩形；
 *   - 审批弹窗：lv_layer_top 模态层，卡片贴近屏幕下方，样式与关机/配网
 *     弹窗一致，显示工具/命令摘要/原因/目录以及“允许本次/拒绝”两个按键。
 *
 * 本文件负责 UI 骨架、行缓冲/折行/滚动与交互回调。网络、配对和协议解析由
 * DSH 后端模块通过下面的 setter/show/hide/callback 接口驱动。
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

/** 更新总体状态行；NULL 或空字符串显示“等待连接”。 */
void ui_dsh_monitor_set_task_status(const char *status);

/** 步骤状态（与协议 state 字段一一对应，显示映射固定）。 */
typedef enum {
    UI_DSH_STEP_RUNNING = 0,
    UI_DSH_STEP_DONE,
    UI_DSH_STEP_FAILED,
    UI_DSH_STEP_CANCELLED,
} ui_dsh_step_state_t;

/**
 * @brief 一个步骤行（对应协议 v4 step 对象；不包含命令正文/工具结果）。
 *
 * label 已经由电脑端转换成中文，UI 原样显示；指针内容在函数返回前被复制。
 * duration_ms：running 时是电脑发送时的已执行时间种子（之后由 UI 本地
 * 单调时钟递增）；done/failed/cancelled 是最终耗时。
 */
typedef struct {
    const char *label;
    ui_dsh_step_state_t state;
    uint32_t duration_ms;
} ui_dsh_step_t;

/**
 * @brief 发布当前最新一轮的步骤快照（最多 256 行）及被裁掉的较早步骤数。
 *
 * 新步骤按给定顺序逐行显示为“状态 步骤名 耗时”；running 行由 UI 每 200ms
 * 本地刷新可见行耗时，不要求后端周期调用。omitted_steps>0 时在步骤顶部
 * 显示“已省略 N 个较早步骤”。项目超过可视高度时可上下滚动；列表原本在
 * 底部时自动跟随最新步骤，用户上滑查看历史时保持当前位置。清空步骤请传
 * count=0（或 steps=NULL），重置滚动位置由 set_final_answer(NULL,0,false)
 * 与清空步骤共同完成。
 */
void ui_dsh_monitor_set_turn_steps(const ui_dsh_step_t *steps, size_t count,
                                   uint32_t omitted_steps);

/**
 * @brief 发布当前轮已经完整接收的最终回答（纯文本，追加在步骤之后）。
 *
 * 只应在 final_answer_begin/chunk/end 全部校验通过后调用；UI 只在此时
 * 一次性按字体宽度折行并生成最终回答行。text=NULL 或 len=0 表示清空最终
 * 回答（reset/断线时调用）。len 固定上限 16 KiB；truncated=true 时在答案
 * 末尾追加“内容过长，已截断”。如果用户位于列表底部，新答案出现时自动滚
 * 到“最终回答”标题开头；用户已上翻时保持原位置。保留原始换行与空白。
 */
void ui_dsh_monitor_set_final_answer(const char *text, size_t len,
                                     bool truncated);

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
