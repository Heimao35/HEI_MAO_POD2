/**
 * @file ui_dsh_monitor.h
 * @brief “DSH 监控”模式页面：标题、总体状态、v5 分页转录滚动区、停止键与审批弹窗。
 *
 * 页面布局（460x460，固定壁纸层 + UI_COLOR_PAGE_BG_DARK 80% 深色遮罩，
 * 与番茄钟/闹钟背景方式一致但遮罩更深）：
 *   - 顶部：当前会话标题（单行，超长省略）；
 *   - 总体状态行：等待连接/正在停止/空闲/思考中/工具步骤名等；没有转录内容时
 *     居中显示，有内容时固定在标题下方；右侧可显示本轮计时（整秒精度，
 *     格式与步骤耗时一致，如“用时：1m20s”）；审批/问答弹窗显示时播放与
 *     通知栏展开相同的震动；
 *   - 中部滚动转录区：协议 v5 分页转录，最多缓存两页。页面内包含用户消息/
 *     最终回答文本片段（按宽度折行，相邻同角色片段连续拼接）和步骤行；
 *     用户消息显示为靠右的圆角气泡（气泡宽度随最长行自适应，文字在气泡内
 *     左对齐），气泡与下方步骤之间自动留出一行空白；运行命令带 detail 时
 *     显示两行（第一行末尾冒号，第二行缩进摘要）。
 *     内部维护两页行缓冲，但只创建 17 个固定可见行标签；滚动/计时只刷新
 *     窗口，running 行用本地单调时钟每 200ms 刷新。滚动到已加载边界时通过
 *     回调请求相邻页；阅读历史期间有新页面时在滚动区内显示“有新内容”。
 *   - 停止按钮：位于屏幕右侧中部，非空闲（runState=running）时从右侧滑入，
 *     空闲时向右滑出屏幕（渐慢曲线）；只创建一次，不参与页面滚动布局；
 *   - 审批弹窗：lv_layer_top 模态层，卡片贴近屏幕下方，样式与关机/配网
 *     弹窗一致，显示工具/命令摘要/原因/目录以及“允许本次/拒绝”两个按键。
 *   - 选项问答弹窗：lv_layer_top 模态层，同为深色圆角卡片但更高更宽，问题
 *     与选项在内部纵向滚动；支持多问题与多选，底部“提交回答”回传选择结果。
 *
 * 本文件负责 UI 骨架、页面折行/行缓冲/滚动与交互回调。网络、配对和协议
 * 解析由 DSH 后端模块通过下面的接口驱动。除 ui_manager 的生命周期钩子外，
 * 所有 setter/show/hide 接口都必须在持有 LVGL 锁时调用；回调在 LVGL 任务
 * 中执行，后端只能投递命令/队列，不能在其中阻塞等待网络或做 JSON/Flash。
 */
#ifndef UI_DSH_MONITOR_H
#define UI_DSH_MONITOR_H

#include <stddef.h>

#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 页面按钮动作：停止本轮、审批允许/拒绝、配对确认同意/拒绝、语音输入。 */
typedef enum {
    UI_DSH_ACTION_STOP = 0,
    UI_DSH_ACTION_ALLOW,
    UI_DSH_ACTION_DENY,
    UI_DSH_ACTION_PAIR_ACCEPT,
    UI_DSH_ACTION_PAIR_DENY,
    /** 语音输入模式中按住麦克风按键，开始录音。 */
    UI_DSH_ACTION_VOICE_START,
    /** 松开麦克风按键，结束录音并请求识别。 */
    UI_DSH_ACTION_VOICE_STOP,
    /** 关闭语音输入模式/锁屏/任务开始等：取消正在进行的录音或识别。 */
    UI_DSH_ACTION_VOICE_CANCEL,
} ui_dsh_action_t;

/** 按钮动作回调（在 LVGL 任务上下文执行）。 */
typedef void (*ui_dsh_action_cb_t)(ui_dsh_action_t action);

/** 语音输入文字最大字节数（UTF-8，含输入框编辑后的内容）。 */
#define UI_DSH_VOICE_TEXT_MAX 1024U

/**
 * @brief 语音输入发送回调（LVGL 任务上下文、持有 LVGL 锁时执行）。
 *
 * text 为输入框中用户确认后的 UTF-8 文本（已保证非空且 <=1024 字节）。
 * 后端只能复制字符串并投递队列，不能阻塞或做网络/JSON/Flash 操作。
 */
typedef void (*ui_dsh_text_cb_t)(const char *text);

/** 注册语音输入“发送”按键回调；NULL 表示暂不支持发送。 */
void ui_dsh_monitor_set_send_text_callback(ui_dsh_text_cb_t cb);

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

/** 进入 DSH 模式时调用（恢复按钮位置与可见窗口；不重播页面滑入）。 */
void ui_dsh_monitor_on_mode_enter(void);

/** 离开 DSH 模式时调用：取消语音输入并关闭审批等顶层弹窗。 */
void ui_dsh_monitor_on_mode_leave(void);

/** 锁屏/关机前调用：取消语音输入并隐藏顶层弹窗，不改变标题/状态内容。 */
void ui_dsh_monitor_close_for_lock(void);

/** 注册停止/审批按钮动作回调；NULL 表示暂无后端处理。 */
void ui_dsh_monitor_set_action_callback(ui_dsh_action_cb_t cb);

/** 更新顶部会话标题；NULL 或空字符串显示“未连接”。 */
void ui_dsh_monitor_set_session_title(const char *title);

/** 更新总体状态行；NULL 或空字符串显示“等待连接”。 */
void ui_dsh_monitor_set_task_status(const char *status);

/**
 * @brief 更新总体状态右侧的本轮计时标签。
 *
 * elapsed_seconds 为整秒计时值（不显示小数），显示格式与步骤耗时一致，
 * 例如 12 -> “用时：12s”、80 -> “用时：1m20s”、3720 -> “用时：1h02m”。
 * visible=false 时隐藏标签并恢复状态文本占满整行（原居中布局）。
 */
void ui_dsh_monitor_set_turn_timer(bool visible, uint32_t elapsed_seconds);

/** 步骤状态（与协议 state 字段一一对应，显示映射固定）。 */
typedef enum {
    UI_DSH_STEP_RUNNING = 0,
    UI_DSH_STEP_DONE,
    UI_DSH_STEP_FAILED,
    UI_DSH_STEP_CANCELLED,
} ui_dsh_step_state_t;

/** 页面条目类型：文本片段或步骤。 */
typedef enum {
    UI_DSH_PAGE_ITEM_TEXT = 0,
    UI_DSH_PAGE_ITEM_STEP = 1,
} ui_dsh_page_item_kind_t;

/** 文本角色：本轮直接用户消息 / 最终回答。 */
typedef enum {
    UI_DSH_TEXT_ROLE_USER = 0,
    UI_DSH_TEXT_ROLE_ANSWER = 1,
} ui_dsh_text_role_t;

/** 一页中的一个条目（对应协议 v5 页面 item；指针在函数返回前被复制）。 */
typedef struct {
    uint8_t kind;          /**< ui_dsh_page_item_kind_t */
    uint8_t role;          /**< text：ui_dsh_text_role_t */
    uint8_t state;         /**< step：ui_dsh_step_state_t */
    bool has_diff;         /**< step：是否有成功编辑/写入的增删行数 */
    uint32_t diff_added;   /**< +N 行数（绿色） */
    uint32_t diff_removed; /**< -N 行数（红色） */
    uint32_t duration_ms;  /**< step：running 种子或最终耗时 */
    int32_t page;          /**< step：所属页面 */
    const char *id;        /**< step：匹配 update 用，<=96 字节 */
    const char *label;     /**< step：中文步骤名，<=48 字节 */
    const char *text;      /**< text：文本片段，<=1024 字节 */
    const char *detail;    /**< step：可选摘要，<=200 字节 */
} ui_dsh_page_item_t;

/** 后端当前缓存的一页完整内容（最多两页，按 page_index 升序传入）。 */
typedef struct {
    int32_t page_index;
    uint32_t revision;            /**< 页面内容版本；变化时 UI 重新折行 */
    const ui_dsh_page_item_t *items;
    size_t item_count;
} ui_dsh_page_view_t;

/** UI 发给后端的视图事件（在 LVGL 任务上下文回调，后端只投递队列）。 */
typedef enum {
    UI_DSH_VIEW_EVENT_REQUEST_PAGE = 0,   /**< value = 需要请求的页号 */
    UI_DSH_VIEW_EVENT_FOLLOWING_LATEST,  /**< value = 1/0，用户是否位于最新页底部 */
} ui_dsh_view_event_t;

typedef void (*ui_dsh_view_cb_t)(ui_dsh_view_event_t event, int32_t value);

/** 注册页面/滚动事件回调；NULL 表示没有后端处理。 */
void ui_dsh_monitor_set_view_callback(ui_dsh_view_cb_t cb);

/**
 * @brief 重置当前轮页面视图（reset/断线时调用）。
 *
 * 清空 UI 侧两页缓存、行缓冲和滚动位置，恢复“跟随最新页”状态与默认提示。
 * 调用后再通过 set_view_info / set_pages 发布新一轮元数据与页面。
 */
void ui_dsh_monitor_reset_turn(void);

/** 更新当前视图元数据（page_count=0 表示无页面；latest_page=-1 表示 null）。 */
void ui_dsh_monitor_set_view_info(uint32_t page_count, int32_t latest_page);

/** 显示/隐藏滚动区内的“有新内容”提示（用户阅读历史期间有新页面）。 */
void ui_dsh_monitor_set_new_content_hint(bool show);

/**
 * @brief 发布当前缓存的完整页面快照（最多两页，按页号升序）。
 *
 * 未完整接收的页面不应传入。UI 只在页面内容变化（新页/重载/淘汰）时调用，
 * 每页文本按 18px 字体折行、步骤展开为 1-2 行（含 detail 摘要行）；只创建
 * 固定 17 个可见行标签，滚动时刷新窗口。用户位于底部且跟随最新页时自动
 * 滚到最新页（步骤页到底部，最终回答页到开头）；阅读历史时保持页内锚点。
 * 最多缓存两页，新页到达由后端 evict 后再传入。
 */
void ui_dsh_monitor_set_pages(const ui_dsh_page_view_t *pages, size_t count);

/** 增量更新已缓存页面中的一个步骤（update.upsert_step 命中缓存页时）。 */
typedef struct {
    const char *id;
    const char *label;
    const char *detail;       /**< 可为 NULL/空字符串（无摘要行） */
    ui_dsh_step_state_t state;
    bool has_diff;            /**< 成功编辑/写入的行数统计 */
    uint32_t diff_added;
    uint32_t diff_removed;
    uint32_t duration_ms;
    int32_t page;
} ui_dsh_step_view_t;

void ui_dsh_monitor_upsert_step(const ui_dsh_step_view_t *step);

/** 设备选项问答（协议 v5 可选扩展 user-question-options）。 */
#define UI_DSH_QUESTION_MAX_QUESTIONS 8U
#define UI_DSH_QUESTION_MAX_OPTIONS   16U

typedef struct {
    const char *label;       /**< 选项标签（回答时回传该 label） */
    const char *description; /**< 可选说明，NULL/空字符串隐藏 */
} ui_dsh_option_t;

typedef struct {
    const char *header;      /**< 可选小标题 */
    const char *question;    /**< 问题正文 */
    const char *detail;      /**< 可选补充说明 */
    bool multi_select;       /**< 是否允许多选 */
    const ui_dsh_option_t *options;
    size_t option_count;
} ui_dsh_question_t;

/**
 * @brief 用户提交答案回调（LVGL 任务上下文、持有 LVGL 锁时执行）。
 *
 * prompt_id 为当前活动问答 id；selected_masks 与 show_question 的问题顺序
 * 一一对应，每项 bit0..bitN 对应 options 的选项下标（0 表示明确跳过）。
 * 后端只能把参数复制后投递队列，不能阻塞或做网络/JSON/Flash 操作。
 */
typedef void (*ui_dsh_question_answer_cb_t)(const char *prompt_id,
                                            const uint16_t *selected_masks,
                                            size_t question_count);

void ui_dsh_monitor_set_question_answer_callback(
    ui_dsh_question_answer_cb_t cb);

/**
 * @brief 显示设备选项问答弹窗（支持多问题、多选与纵向滚动）。
 *
 * 弹窗位于 lv_layer_top，样式与审批弹窗一致，但卡片更高、内容区可上下
 * 滚动。用户选择选项后点击“提交回答”，UI 通过回调回传每题选中的选项位图；
 * 未选择任何选项的问题以空数组（跳过）提交。提交后控件保持禁用，直到
 * 后端调用 ui_dsh_monitor_hide_question() 关闭弹窗，或调用
 * ui_dsh_monitor_question_set_busy(false) 在错误后允许修正重试。
 */
void ui_dsh_monitor_show_question(const char *prompt_id,
                                  const ui_dsh_question_t *questions,
                                  size_t question_count);

/** 隐藏设备选项问答弹窗（close_question/stale_question/断线/离开模式）。 */
void ui_dsh_monitor_hide_question(void);

/** 查询问答弹窗当前是否显示（供 ui_manager 拦截全局手势）。 */
bool ui_dsh_monitor_is_question_visible(void);

/** 设置问答提交中/可重试状态；false 会重新启用提交按键（保留已选状态）。 */
void ui_dsh_monitor_question_set_busy(bool busy);

/** 启用/禁用停止键（仅 runState=running 且有 binding 且非停止中时启用）。 */
void ui_dsh_monitor_set_stop_enabled(bool enabled);

/**
 * @brief 显示/隐藏右侧停止键（非空闲显示、空闲隐藏）。
 *
 * 首次显示时从屏幕右侧滑入到右侧中部固定位置；隐藏时向右滑出屏幕。
 * 两次动画均使用 UI_ANIM_DURATION_MS 与渐慢曲线 UI_ANIM_PATH；切换中再次
 * 调用会从当前横向位置平滑转向，不阻塞 LVGL 任务。
 */
void ui_dsh_monitor_set_stop_visible(bool visible);

/**
 * @brief 由后端一次性设置右侧按钮组合状态（避免中途产生错误动画）。
 *
 * stop_visible=true 时显示停止键（任务运行中）；否则当麦克风模块存在且
 * mic_visible=true 时，同一位置显示麦克风按键（已连接且空闲）。两者都为
 * false 时按键隐藏在屏幕右侧外。麦克风模式下按钮图案变为话筒，按下进入
 * 语音输入模式；任务运行时话筒向右滑出，切换为停止图案后滑回原位；任务
 * 结束/空闲时停止键以相同方式切换回话筒。
 */
void ui_dsh_monitor_set_controls(bool stop_visible, bool mic_visible);

/**
 * @brief 通知 UI 麦克风扩展模块是否插入。
 *
 * 模块只在开机识别一次。未插入时不显示麦克风按键、不进入语音输入模式；
 * 首次调用应发生在页面创建后、后端发布 controls 之前。
 */
void ui_dsh_monitor_set_microphone_present(bool present);

/**
 * @brief 将一次识别结果追加到语音输入框草稿末尾。
 *
 * 仅影响 UI 本地文本；后端在识别完成后调用。新文字自动接在已有草稿后面，
 * 不覆盖之前的内容；输入框文字在关闭语音模式后仍保留，只有发送成功才清空。
 * 总长度按 UTF-8 字节截断到 UI_DSH_VOICE_TEXT_MAX，不拆分 UTF-8 字符。
 * 空字符串直接忽略；语音模式未打开时调用也不会修改草稿。
 */
void ui_dsh_monitor_append_voice_text(const char *text);

/**
 * @brief 设置/清除语音输入模式的状态提示（显示在输入框底部）。
 *
 * status=NULL/空字符串时隐藏提示；error=true 使用错误色。不会修改输入框
 * 中的识别文字。
 */
void ui_dsh_monitor_set_voice_status(const char *status, bool error);

/**
 * @brief 设置语音识别/发送进行中状态。
 *
 * busy=true 时忽略按住麦克风、退格和发送操作，避免并发请求；识别结果
 * 或错误到达后后端应设回 false。不影响输入框已有文字。
 */
void ui_dsh_monitor_set_voice_busy(bool busy);

/**
 * @brief 上报发送结果：ok=true 清空已发送草稿、关闭语音输入模式并收起
 * 输入框；false 时保留输入内容并在输入框底部显示 message（失败原因）。
 */
void ui_dsh_monitor_voice_sent(bool ok, const char *message);

/** 立即关闭语音输入模式（取消录音/识别并复位按钮，用于锁屏/断线）。 */
void ui_dsh_monitor_close_voice_mode(void);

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
