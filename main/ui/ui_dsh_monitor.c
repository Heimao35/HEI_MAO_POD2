/**
 * @file ui_dsh_monitor.c
 * @brief “DSH 监控”模式页面实现（UI 层，不包含联网/协议逻辑）。
 *
 * 视觉与交互约定：
 * - 页面背景与番茄钟/闹钟一致：使用 UI_COLOR_PAGE_BG_DARK 半透明深色遮罩
 *   覆盖在固定壁纸层上，透出自定义壁纸；DSH 遮罩进一步加深到 80% 不透明度，
 *   让监控转录保持足够可读性，不额外做模糊或多层合成；
 * - 顶部显示会话标题（18px 全字库，超长用省略号）；
 * - 总体状态行：没有转录内容时居中显示等待/连接提示，有内容时固定在
 *   标题下方，显示当前总体状态（思考中/工具步骤名/正在停止/空闲等）；
 *   右侧可选显示本轮计时（“用时：1m20s”，整秒精度、与步骤耗时相同格式）；
 * - 用户消息渲染为右侧圆角气泡：气泡整体靠右、宽度按最长行自适应（不超过
 *   约 80% 内容宽度），文字在气泡内左对齐；气泡与下方步骤之间自动空出一行；
 * - 中部滚动转录区（协议 v5 分页）：最多缓存两页中的条目。文本条目
 *   （user/answer）按顺序连续拼接并按 18px 字库宽度折行，相邻同角色
 *   片段之间不插空行；步骤显示“状态 步骤名 耗时”，有 detail 时第一行
 *   末尾加冒号、第二行缩进 12px 显示摘要。每页文本/步骤展开为固定行高
 *   的虚拟行缓冲，但只创建 17 个固定可见行标签；滚动、本地计时和增量
 *   步骤更新都只刷新窗口，LVGL 对象数量固定。滚动到已加载边界时通过
 *   回调请求相邻页；“有新内容”徽标显示在滚动区内。
 * - 停止键是 84px 白色圆形（内部 28x22 黑色圆角矩形），固定在屏幕右侧
 *   中部并覆盖在加高后的滚动区上方；仅非空闲时从右侧滑入、空闲时向右
 *   滑出，动画曲线为渐慢曲线；
 * - 审批弹窗在首次显示时惰性创建于 lv_layer_top：全屏 60% 黑色遮罩 +
 *   底部 382px 宽深色圆角卡片，配色/圆角/边框/按键样式与关机、配网等
 *   弹窗一致。卡片贴近屏幕下沿，会覆盖停止键；弹窗打开时由
 *   ui_manager 拦截全局手势。审批弹窗与选项问答弹窗显示时播放
 *   HAPTIC_EVENT_NOTIFY（与通知栏展开相同的一长一短震动）。
 *
 * 所有 setter/show/hide 接口由 DSH 后端在 LVGL 锁内调用；按钮与滚动
 * 回调运行在 LVGL 任务中，后端只应投递异步命令/队列，不能阻塞。
 */

#include "ui_dsh_monitor.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "haptic.h"
#include "ui_fonts.h"

/* ============================ 页面布局参数 ============================ */

/* 顶部会话标题：位于状态栏（38px）下方，单行省略；宽度左右各留 30px。 */
#define DSH_TITLE_Y             (UI_STATUSBAR_HEIGHT + 14)
#define DSH_TITLE_WIDTH         400
#define DSH_TITLE_HEIGHT        26

/* 总体状态行：空转录时居中；有内容时固定在标题下方。 */
#define DSH_STATUS_WIDTH        400
#define DSH_STATUS_HEIGHT       22
#define DSH_STATUS_Y            82
#define DSH_STATUS_EMPTY_Y      198
/* 状态行右侧计时标签：宽度容纳“用时：1h02m”，右对齐显示；状态文本始终
 * 占满整行并保持屏幕居中，计时标签叠加在右侧，不改变状态文本的位置。 */
#define DSH_STATUS_TIMER_WIDTH  132
#define DSH_STATUS_TIMER_X      (DSH_STATUS_WIDTH - DSH_STATUS_TIMER_WIDTH)

/* 中部转录滚动区：加高后视口内容区 336px（15 个完整行 + 滚动余量），
 * 使用 17 个固定可见行标签（每行 22px，与 18px 字库行高一致）覆盖平滑
 * 滚动的部分行；只刷新这个固定窗口，不按页内行数创建 LVGL 对象。 */
#define DSH_LIST_Y              104
#define DSH_LIST_X              ((UI_HOR_RES - DSH_LIST_WIDTH) / 2)
#define DSH_LIST_WIDTH          400
/* 停止键移出底部后，内容区加高到底部留 14px，可见固定行数 17。 */
#define DSH_LIST_HEIGHT         342
#define DSH_LIST_PAD_TOP        3
#define DSH_LIST_PAD_BOTTOM     3
#define DSH_LIST_PAD_RIGHT      8
#define DSH_ROW_WIDTH           (DSH_LIST_WIDTH - DSH_LIST_PAD_RIGHT)
#define DSH_ROW_HEIGHT          22
#define DSH_ROW_PITCH           22
/* 用户消息气泡：整体靠右，宽度按最长折行自适应，最大约 80% 内容宽度；
 * 文字在气泡内左对齐并保留左右内边距，圆角气泡背景覆盖所有用户文本行。 */
#define DSH_USER_BUBBLE_MAX_W   312
#define DSH_USER_BUBBLE_MIN_W   44
#define DSH_BUBBLE_PAD_X        10
/* 折行宽度之外的 4px 余量，避免字体度量/字距舍入导致最长行末字被省略。 */
#define DSH_BUBBLE_EXTRA_W      4
#define DSH_BUBBLE_RADIUS       11
#define DSH_UI_PAGE_MAX_BUBBLES 160U
#define DSH_BUBBLE_MAX_VISIBLE  DSH_VISIBLE_ROWS
#define DSH_VISIBLE_ROWS        17
#define DSH_ROWS_LAYER_Y        (DSH_LIST_Y + DSH_LIST_PAD_TOP)
#define DSH_ROWS_LAYER_H        (DSH_LIST_HEIGHT - DSH_LIST_PAD_TOP - \
                                 DSH_LIST_PAD_BOTTOM)
/* v5 分页转录：最多两页；每页容量与插件 transcript-pages.js 一致。 */
#define DSH_UI_MAX_PAGES        2U
#define DSH_UI_PAGE_MAX_STEPS   128U
#define DSH_UI_PAGE_MAX_TEXT    8192U
#define DSH_UI_STEP_ID_MAX      96U
#define DSH_UI_STEP_LABEL_MAX   48U
#define DSH_UI_STEP_DETAIL_MAX  200U
/* 虚拟行上限：文本最多 8192 行（全换行）+ 每步骤最多 2 行 + 余量。 */
#define DSH_UI_PAGE_MAX_LINES   (DSH_UI_PAGE_MAX_TEXT + DSH_UI_PAGE_MAX_STEPS * 2U + 16U)
/* 页面打包文本：原始文本 <=8192 字节 + 每行一个 NUL（最坏 8192 行）。 */
#define DSH_UI_PAGE_PACK_MAX    (DSH_UI_PAGE_MAX_TEXT * 2U + 16U)
#define DSH_ROW_TEXT_MAX        512
#define DSH_DETAIL_INDENT       12
/* 编辑/写入行数统计保持 DSH 颜色语义：+N 绿色、-N 红色（深色背景可读）。 */
#define DSH_DIFF_ADDED_HEX      0x3FB950
#define DSH_DIFF_REMOVED_HEX    0xF85149

/* 右侧中部停止键：圆形白底 84px，屏幕右侧留 18px，垂直居中；
 * 隐藏位置在屏幕右边界外，滑入/滑出均使用渐慢曲线。 */
#define DSH_STOP_SIZE           84
#define DSH_STOP_RIGHT_MARGIN   18
#define DSH_STOP_Y              ((UI_VER_RES - DSH_STOP_SIZE) / 2)
#define DSH_STOP_SHOWN_X        (UI_HOR_RES - DSH_STOP_SIZE - DSH_STOP_RIGHT_MARGIN)
#define DSH_STOP_HIDDEN_X       (UI_HOR_RES)
#define DSH_STOP_ICON_WIDTH     28
#define DSH_STOP_ICON_HEIGHT    22
#define DSH_STOP_ICON_RADIUS    6

/* 语音输入模式（仅插入麦克风扩展模块时可用）：
 * - 空闲时同一枚右侧圆形按键显示话筒图案；
 * - 点击进入后按键移动到屏幕下方居中（188,360 84px），输入框在屏幕中心
 *   展开 392x150，退格键/发送键为 64px 白色圆键，分列按键左右；
 * - 输入框内部使用只显示、不弹出键盘的 lv_textarea：自带 2px 闪烁竖线
 *   光标标示文字插入点（始终位于末尾），长文本可在 96px 视口内滚动；
 *   连续多次录音的识别结果自动追加到已有草稿后，关闭语音模式保留草稿，
 *   仅发送成功才清空；
 * - 按住麦克风按键开始录音，松开停止；点击输入框外区域关闭并收起；
 * - 任务开始运行时话筒向右滑出，图标切换为停止矩形后再滑回右侧原位。 */
#define DSH_VOICE_BTN_X        ((UI_HOR_RES - DSH_STOP_SIZE) / 2)
#define DSH_VOICE_BTN_Y        (UI_VER_RES - DSH_STOP_SIZE - 22)
#define DSH_VOICE_AUX_SIZE     64
#define DSH_VOICE_AUX_GAP      16
#define DSH_VOICE_BACK_X       (DSH_VOICE_BTN_X - DSH_VOICE_AUX_GAP - DSH_VOICE_AUX_SIZE)
#define DSH_VOICE_SEND_X       (DSH_VOICE_BTN_X + DSH_STOP_SIZE + DSH_VOICE_AUX_GAP)
#define DSH_VOICE_AUX_Y        (DSH_VOICE_BTN_Y + \
                                (DSH_STOP_SIZE - DSH_VOICE_AUX_SIZE) / 2)
#define DSH_VOICE_INPUT_W      392
#define DSH_VOICE_INPUT_H      150
#define DSH_VOICE_INPUT_X      ((UI_HOR_RES - DSH_VOICE_INPUT_W) / 2)
#define DSH_VOICE_INPUT_PAD    14
#define DSH_VOICE_INPUT_TEXT_H 96
#define DSH_VOICE_INPUT_HINT_Y (DSH_VOICE_INPUT_PAD + DSH_VOICE_INPUT_TEXT_H + 4)
#define DSH_VOICE_INPUT_HINT_H 20
#define DSH_VOICE_INPUT_RADIUS 18
/* 光标闪烁半周期，与 Wi-Fi 密码输入框保持一致。 */
#define DSH_VOICE_CURSOR_BLINK_MS 500U
#define DSH_VOICE_SWAP_MS      UI_ANIM_FAST_MS
#define DSH_VOICE_INPUT_ANIM_MS UI_ANIM_FAST_MS
#define DSH_MIC_ICON_W         30
#define DSH_MIC_ICON_H         40
#define DSH_VOICE_ERROR_HEX    0xF85149

/* 选项问答弹窗：与审批弹窗同风格但更宽更高，内部问题/选项可上下滚动。 */
#define DSH_Q_CARD_W            424
#define DSH_Q_CARD_H            400
#define DSH_Q_CARD_BOTTOM       18
#define DSH_Q_CONTENT_W         (DSH_Q_CARD_W - 24)
#define DSH_Q_SCROLL_Y          52
#define DSH_Q_SCROLL_H          272
#define DSH_Q_BLOCK_W           392
#define DSH_Q_OPTION_H_MIN      44
#define DSH_Q_OPTION_TEXT_W     372
#define DSH_Q_BTN_H             44

/* 审批弹窗：与关机/配网弹窗同宽的 382px 卡片，贴近屏幕底部，覆盖停止键。 */
#define DSH_APPROVAL_CARD_W     382
#define DSH_APPROVAL_CARD_H     236
#define DSH_APPROVAL_BOTTOM     20
#define DSH_APPROVAL_TITLE_Y    4
#define DSH_APPROVAL_CONTENT_W  350
#define DSH_APPROVAL_CONTENT_H  106
#define DSH_APPROVAL_CONTENT_Y  38
#define DSH_APPROVAL_BTN_W      166
#define DSH_APPROVAL_BTN_H      44
#define DSH_APPROVAL_BTN2_X     180

/* 深色背景遮罩不透明度：与番茄钟/闹钟共用固定壁纸层 + UI_COLOR_PAGE_BG_DARK
 * 的方式，但比 CLOCK_PAGE_BG_OPA（LV_OPA_70）更深一档，提高转录可读性。 */
#define DSH_PAGE_BG_OPA         LV_OPA_80

/* 默认占位文本：后端尚未发布状态/会话时显示，不伪造演示状态。 */
#define DSH_DEFAULT_TITLE       "未连接"
#define DSH_DEFAULT_STATUS      "等待连接"

/* ============================ 页面对象 ============================ */

static lv_obj_t *s_page;       /**< 全屏不透明模式页面 */
static lv_obj_t *s_title;      /**< 顶部会话标题 */
static lv_obj_t *s_status_row; /**< 总体状态行容器（状态文本 + 右侧计时） */
static lv_obj_t *s_status;     /**< 总体状态文本（空转录居中，有内容固定在顶部） */
static lv_obj_t *s_timer;      /**< 本轮计时标签（状态右侧，可隐藏） */
static bool s_timer_visible;   /**< 计时标签当前是否显示 */
static uint32_t s_timer_seconds; /**< 最近一次设置的整秒数（调试/测试） */
static lv_obj_t *s_list;       /**< 中部纵向滚动容器（只承载滚动/滚动条） */
static lv_obj_t *s_tray;       /**< s_list 内的透明撑高对象，决定虚拟总行高 */
static lv_obj_t *s_bubble_layer; /**< 气泡背景层（在行标签层下方） */
static lv_obj_t *s_bubble_bgs[DSH_BUBBLE_MAX_VISIBLE]; /**< 固定气泡背景对象 */
static lv_obj_t *s_rows_layer; /**< 固定视口内裁剪的 17 行标签层 */
static lv_obj_t *s_rows[DSH_VISIBLE_ROWS]; /**< 固定数量可见行标签 */
/* 行标签文本签名：LV_LABEL_LONG_DOT 会在标签内部文本里写入“...”，
 * lv_label_get_text() 返回的是被截断后的字符串，不能直接与原始行文本比较；
 * 否则大量文本行每次 200ms 刷新都会误判为“变化”并反复 free/malloc 标签
 * 文本、重新测量与重绘，在锁屏/解锁和大文本页面叠加时放大 PSRAM 抖动。
 * 这里缓存原始文本哈希、长度、宽度与 recolor 状态，只有真实变化才更新。 */
typedef struct {
    uint64_t hash;
    size_t len;
    int32_t width;
    bool recolor;
    bool valid;
} ui_row_sig_t;
static ui_row_sig_t s_row_sig[DSH_VISIBLE_ROWS];
static lv_obj_t *s_loading_label; /**< 滚动区内“正在加载...”占位（无页面时） */
static lv_obj_t *s_new_hint;      /**< 滚动区内“有新内容”浮层徽标 */
static lv_timer_t *s_tick_timer;  /**< running 行 200ms 本地刷新 */
static lv_obj_t *s_stop_btn;   /**< 右侧中部圆形停止/麦克风键（语音模式移到底部居中） */
static lv_obj_t *s_stop_icon;  /**< 停止图标：黑色圆角矩形 */
static lv_obj_t *s_mic_icon;   /**< 麦克风图标：黑色胶囊+U 形支架+底座 */
static bool s_stop_enabled = true; /**< 后端按 running+binding 启用停止键 */
static bool s_stop_visible;        /**< running 时显示停止键（右侧滑入/滑出） */
static bool s_mic_present;         /**< 开机检测到麦克风扩展模块 */
static bool s_mic_visible;         /**< 已认证空闲时后端允许显示麦克风键 */

/* 语音输入模式对象（覆盖层/输入框/退格/发送），创建时隐藏。 */
static lv_obj_t *s_voice_overlay;      /**< 全屏透明点击层：点击其他区域关闭 */
static lv_obj_t *s_voice_input;        /**< 屏幕中心输入框卡片 */
static lv_obj_t *s_voice_textarea;     /**< 输入框内的多行文本+闪烁光标 */
static lv_obj_t *s_voice_hint_label;   /**< 底部状态/错误提示 */
static lv_obj_t *s_voice_back_btn;     /**< 麦克风左侧退格键 */
static lv_obj_t *s_voice_send_btn;     /**< 麦克风右侧发送键 */
static ui_dsh_text_cb_t s_text_cb;     /**< 发送按键回调（由后端注册） */

static bool s_voice_mode;      /**< 语音输入模式打开（输入框+底部麦克风） */
static bool s_voice_recording; /**< 正按住麦克风录音 */
static bool s_voice_busy;      /**< 后端识别中，忽略编辑/录音 */
static bool s_voice_sending;   /**< 已按发送，等待 prompt_result */
static bool s_voice_closing;   /**< 输入框收起动画进行中 */
/* 语音输入草稿：跨多次录音连续追加，关闭语音模式/锁屏/离开页面均保留，
 * 只有发送成功或用户退格删空才清空。textarea 始终与这个缓冲区同步，光标
 * 固定在末尾，表示下一段识别文字的插入位置。 */
static char s_voice_text[UI_DSH_VOICE_TEXT_MAX + 1]; /**< 当前输入草稿 */
static char s_voice_status[128]; /**< 输入框底部状态/错误提示 */
static bool s_voice_status_error;

/* 圆形主按键动画状态：
 * kind 表示当前显示的图标；pose 是已到达/目标停靠点（右侧/底部/屏外）。
 * 切换话筒↔停止时先滑出屏幕，phase=SWAP_OUT 完成后在屏幕外切换图标，
 * 再以 SWAP_IN 滑回右侧原位；语音模式进出使用 VOICE_IN/VOICE_OUT。 */
enum {
    BTN_KIND_HIDDEN = 0,
    BTN_KIND_STOP,
    BTN_KIND_MIC,
};
enum {
    BTN_POSE_HIDDEN = 0,
    BTN_POSE_SHOWN,
    BTN_POSE_VOICE,
};
enum {
    BTN_PHASE_IDLE = 0,
    BTN_PHASE_SLIDE,
    BTN_PHASE_SWAP_OUT,
    BTN_PHASE_SWAP_IN,
    BTN_PHASE_VOICE_IN,
    BTN_PHASE_VOICE_OUT,
};
static uint8_t s_btn_kind = BTN_KIND_STOP;
static uint8_t s_btn_pose = BTN_POSE_HIDDEN;
static uint8_t s_btn_phase = BTN_PHASE_IDLE;
static uint8_t s_btn_pending_kind = BTN_KIND_STOP;
static uint8_t s_btn_pending_pose = BTN_POSE_HIDDEN;
static uint32_t s_btn_anim_gen;
static uint32_t s_voice_input_anim_gen;

/* ---- v5 两页固定行缓冲 ---- */
enum {
    UI_LINE_TEXT = 0,      /**< 文本行，ref=页 pack 中偏移 */
    UI_LINE_STEP = 1,      /**< 步骤首行，ref=页内步骤索引 */
    UI_LINE_STEP_DETAIL = 2, /**< 步骤摘要第二行，ref=页内步骤索引 */
};

/* 一个用户消息气泡的页内元数据：起始虚拟行、行数、气泡总宽（含内边距）。 */
typedef struct {
    uint16_t start_line;
    uint16_t line_count;
    uint16_t width;
} ui_bubble_t;

typedef struct {
    uint16_t ref;
    uint8_t type;
    uint8_t role;   /* 文本：UI_DSH_TEXT_ROLE_USER/ANSWER */
    uint8_t bubble; /* user 气泡索引；0xFF 表示非气泡行 */
    uint8_t pad;
} ui_line_t;

typedef struct {
    char id[DSH_UI_STEP_ID_MAX + 1];
    char label[DSH_UI_STEP_LABEL_MAX + 1];
    char detail[DSH_UI_STEP_DETAIL_MAX + 1];
    uint8_t state;
    bool has_diff;
    uint32_t diff_added;
    uint32_t diff_removed;
    uint32_t duration_ms;
    uint32_t tick_ms; /**< running 快照的 lv_tick 锚点 */
} ui_step_snap_t;

typedef struct {
    bool valid;
    int32_t page_index;
    uint32_t revision;
    size_t line_count;
    size_t step_count;
    size_t bubble_count;
    size_t pack_len;
    bool has_answer; /**< 页内含 role=answer 文本（用于跟随最新页定位） */
    ui_line_t *lines;
    char *pack;
    ui_step_snap_t *steps;
    ui_bubble_t *bubbles;
} ui_page_t;

/* 每页固定缓冲一次分配：行描述符 + 折行文本 + 128 步骤快照 + 气泡元数据。 */
typedef struct {
    ui_page_t page;
    ui_line_t lines[DSH_UI_PAGE_MAX_LINES];
    char pack[DSH_UI_PAGE_PACK_MAX];
    ui_step_snap_t steps[DSH_UI_PAGE_MAX_STEPS];
    ui_bubble_t bubbles[DSH_UI_PAGE_MAX_BUBBLES];
} ui_page_slot_t;

static ui_page_slot_t *s_page_slots; /**< 固定 2 页缓冲 */
static ui_page_t *s_ui_pages[DSH_UI_MAX_PAGES]; /**< 按页号升序的已加载页 */
static size_t s_ui_page_count;
static uint32_t s_view_page_count;
static int32_t s_view_latest_page = -1;
static bool s_following_latest = true;
static bool s_new_hint_visible;
static int32_t s_last_req_page = -1;
static uint32_t s_last_req_tick_ms;
static bool s_suppress_scroll;
static ui_dsh_view_cb_t s_view_cb;
static char s_row_text_buf[DSH_ROW_TEXT_MAX + 1]; /**< 行格式化缓冲 */

/* 审批弹窗对象（首次使用时创建，隐藏时只加 HIDDEN 不销毁，避免反复分配）。 */
static lv_obj_t *s_ap_overlay;   /**< lv_layer_top 全屏遮罩 */
static lv_obj_t *s_ap_card;      /**< 底部深色卡片 */
static lv_obj_t *s_ap_tool;      /**< “工具：...”行 */
static lv_obj_t *s_ap_text;      /**< 命令/参数摘要 */
static lv_obj_t *s_ap_reason;    /**< “原因：...”行 */
static lv_obj_t *s_ap_cwd;       /**< “目录：...”行 */
static lv_obj_t *s_ap_scroll;    /**< 内容滚动区 */
static lv_obj_t *s_ap_allow_btn; /**< 允许本次 */
static lv_obj_t *s_ap_deny_btn;  /**< 拒绝 */
static bool s_approval_busy;     /**< 已点击按钮，等待后端 close/error */

/* 配对确认弹窗（首次使用时惰性创建，样式复用底部弹窗）。 */
static lv_obj_t *s_pair_overlay;
static lv_obj_t *s_pair_card;
static lv_obj_t *s_pair_pc;
static lv_obj_t *s_pair_ip;
static lv_obj_t *s_pair_accept_btn;
static lv_obj_t *s_pair_deny_btn;
static bool s_pair_busy;

/* 设备选项问答弹窗（首次显示时惰性创建于 lv_layer_top，内部滚动显示）。 */
static lv_obj_t *s_q_overlay;
static lv_obj_t *s_q_card;
static lv_obj_t *s_q_scroll;
static lv_obj_t *s_q_submit;
static lv_obj_t *s_q_opt_rows[UI_DSH_QUESTION_MAX_QUESTIONS]
                              [UI_DSH_QUESTION_MAX_OPTIONS];
static char s_q_prompt_id[97];
static uint16_t s_q_masks[UI_DSH_QUESTION_MAX_QUESTIONS];
static uint8_t s_q_multi[UI_DSH_QUESTION_MAX_QUESTIONS];
static uint8_t s_q_opt_count[UI_DSH_QUESTION_MAX_QUESTIONS];
static size_t s_q_count;
static bool s_q_busy;
static ui_dsh_question_answer_cb_t s_q_answer_cb;

/* 后端动作回调：停止本轮 / 允许本次 / 拒绝。 */
static ui_dsh_action_cb_t s_action_cb;

/* ============================ 小工具 ============================ */

static void set_label_if_changed(lv_obj_t *label, const char *text)
{
    if (!label || !text) return;
    if (strcmp(lv_label_get_text(label), text) != 0)
        lv_label_set_text(label, text);
}

/* 设置审批弹窗中的可选文本行：为空时隐藏，有内容时加上前缀。 */
static void set_optional_label(lv_obj_t *label, const char *prefix,
                               const char *text)
{
    if (!label) return;
    if (!text || text[0] == '\0') {
        lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(label, "");
        return;
    }
    lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
    if (prefix && prefix[0] != '\0')
        lv_label_set_text_fmt(label, "%s%s", prefix, text);
    else
        lv_label_set_text(label, text);
}

/* ============================ v5 页面行缓冲与固定行窗口 ============================ */

/* 耗时格式：<60s 保留一位小数并去掉 .0（不足 0.1s 显示 0.0s）；
 * 60s..1h 为 MmSSs；>=1h 为 HhMMm。 */
static void format_duration(uint32_t ms, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    if (ms < 100U) {
        snprintf(out, cap, "%s", "0.0s");
    } else if (ms < 60000U) {
        uint32_t tenths = (ms + 50U) / 100U;
        if (tenths % 10U == 0U)
            snprintf(out, cap, "%us", (unsigned)(tenths / 10U));
        else
            snprintf(out, cap, "%u.%us", (unsigned)(tenths / 10U),
                     (unsigned)(tenths % 10U));
    } else if (ms < 3600000U) {
        uint32_t secs = ms / 1000U;
        snprintf(out, cap, "%um%02us", (unsigned)(secs / 60U),
                 (unsigned)(secs % 60U));
    } else {
        uint32_t hours = ms / 3600000U;
        uint32_t mins = (ms % 3600000U) / 60000U;
        snprintf(out, cap, "%uh%02um", (unsigned)hours, (unsigned)mins);
    }
}

static const char *step_state_text(uint8_t state)
{
    switch (state) {
    case UI_DSH_STEP_RUNNING: return "运行中";
    case UI_DSH_STEP_DONE: return "已完成";
    case UI_DSH_STEP_FAILED: return "失败";
    case UI_DSH_STEP_CANCELLED: return "已取消";
    default: return "运行中";
    }
}

static void ui_page_reset_fields(ui_page_t *pg)
{
    if (!pg) return;
    pg->valid = false;
    pg->page_index = -1;
    pg->revision = 0;
    pg->line_count = 0;
    pg->step_count = 0;
    pg->bubble_count = 0;
    pg->pack_len = 0;
    pg->has_answer = false;
}

static ui_page_t *find_page_by_index(int32_t page_index)
{
    for (size_t i = 0; i < s_ui_page_count; ++i) {
        if (s_ui_pages[i] && s_ui_pages[i]->page_index == page_index)
            return s_ui_pages[i];
    }
    return NULL;
}

static size_t ui_total_lines(void)
{
    size_t total = 0;
    for (size_t i = 0; i < s_ui_page_count; ++i)
        total += s_ui_pages[i] ? s_ui_pages[i]->line_count : 0;
    return total;
}

/* 指定页之前（按页号升序）的总行数，用于把页内行换算成全局滚动位置。 */
static size_t page_start_lines(const ui_page_t *page)
{
    size_t before = 0;
    for (size_t i = 0; i < s_ui_page_count; ++i) {
        if (s_ui_pages[i] == page) return before;
        before += s_ui_pages[i] ? s_ui_pages[i]->line_count : 0;
    }
    return before;
}

/* 页内行描述：文本行追加 NUL 分隔；步骤行不占文本缓冲。 */
static bool page_push_line(ui_page_t *pg, uint8_t type, uint16_t ref,
                           uint8_t role, uint8_t bubble)
{
    if (!pg || pg->line_count >= DSH_UI_PAGE_MAX_LINES) return false;
    if (type == UI_LINE_TEXT) {
        if (pg->pack_len >= DSH_UI_PAGE_PACK_MAX) return false;
        pg->pack[pg->pack_len++] = '\0';
    }
    ui_line_t *ln = &pg->lines[pg->line_count++];
    ln->type = type;
    ln->ref = ref;
    ln->role = role;
    ln->bubble = bubble;
    ln->pad = 0;
    return true;
}

/* 在用户消息气泡与下方内容之间插入一个空行（非气泡普通行）。 */
static bool page_push_spacer_line(ui_page_t *pg)
{
    if (!pg || pg->line_count >= DSH_UI_PAGE_MAX_LINES) return false;
    if (pg->pack_len >= DSH_UI_PAGE_PACK_MAX) return false;
    uint16_t off = (uint16_t)pg->pack_len;
    pg->pack[pg->pack_len++] = '\0';
    ui_line_t *ln = &pg->lines[pg->line_count++];
    ln->type = UI_LINE_TEXT;
    ln->ref = off;
    ln->role = UI_DSH_TEXT_ROLE_ANSWER; /* 空字符串，仅占一行高度 */
    ln->bubble = 0xFF;
    ln->pad = 0;
    return true;
}

typedef struct {
    bool active;
    size_t line_start;
    int32_t line_w;
    uint8_t role;
    uint8_t bubble;      /* 0xFF：普通文本行；否则用户气泡索引 */
    int32_t max_line_w;  /* 当前气泡内最长折行像素宽度 */
} ui_wrap_ctx_t;

static bool finish_wrap_line(ui_page_t *pg, ui_wrap_ctx_t *ctx)
{
    if (!ctx->active) return true;
    if (ctx->bubble != 0xFF && ctx->line_w > ctx->max_line_w)
        ctx->max_line_w = ctx->line_w;
    if (!page_push_line(pg, UI_LINE_TEXT, (uint16_t)ctx->line_start,
                        ctx->role, ctx->bubble))
        return false;
    ctx->active = false;
    ctx->line_start = pg->pack_len;
    ctx->line_w = 0;
    return true;
}

/* 连续喂入文本片段：同一角色跨文本条目保持同一行/同一折行状态，不插空行；
 * 换行符只作行分隔；空白与空行原样保留。用户气泡使用较窄的最大内容宽度，
 * 以便气泡整体靠右且保留左侧空白。 */
static bool feed_text(ui_page_t *pg, ui_wrap_ctx_t *ctx, const char *text,
                      size_t len, uint8_t role)
{
    if (!pg || !ctx || !text || len == 0) return true;
    if (ctx->active && ctx->role != role) {
        if (!finish_wrap_line(pg, ctx)) return false;
    }
    ctx->role = role;
    const lv_font_t *font = ui_font_18();
    const int32_t max_w = ctx->bubble != 0xFF
                              ? DSH_USER_BUBBLE_MAX_W - 2 * DSH_BUBBLE_PAD_X -
                                    DSH_BUBBLE_EXTRA_W
                              : DSH_ROW_WIDTH - 8;
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)text[i];
        uint32_t cp;
        size_t n;
        if (c < 0x80U) {
            cp = c;
            n = 1;
        } else if ((c & 0xE0U) == 0xC0U && i + 1U < len) {
            cp = ((uint32_t)(c & 0x1FU) << 6) |
                 ((unsigned char)text[i + 1U] & 0x3FU);
            n = 2;
        } else if ((c & 0xF0U) == 0xE0U && i + 2U < len) {
            cp = ((uint32_t)(c & 0x0FU) << 12) |
                 (((unsigned char)text[i + 1U] & 0x3FU) << 6) |
                 ((unsigned char)text[i + 2U] & 0x3FU);
            n = 3;
        } else if ((c & 0xF8U) == 0xF0U && i + 3U < len) {
            cp = ((uint32_t)(c & 0x07U) << 18) |
                 (((unsigned char)text[i + 1U] & 0x3FU) << 12) |
                 (((unsigned char)text[i + 2U] & 0x3FU) << 6) |
                 ((unsigned char)text[i + 3U] & 0x3FU);
            n = 4;
        } else {
            cp = c;
            n = 1;
        }
        if (cp == '\n' || cp == '\r') {
            if (!ctx->active) {
                ctx->line_start = pg->pack_len;
                ctx->line_w = 0;
                ctx->active = true;
            }
            if (!finish_wrap_line(pg, ctx)) return false;
            i += n;
            if (cp == '\r' && i < len && text[i] == '\n') i++;
            ctx->line_start = pg->pack_len;
            ctx->line_w = 0;
            ctx->active = false;
            continue;
        }
        if (!ctx->active) {
            ctx->line_start = pg->pack_len;
            ctx->line_w = 0;
            ctx->role = role;
            ctx->active = true;
        }
        int32_t glyph_w = (int32_t)lv_font_get_glyph_width(font, cp, 0);
        if (ctx->line_w > 0 && ctx->line_w + glyph_w > max_w) {
            if (!finish_wrap_line(pg, ctx)) return false;
            ctx->line_start = pg->pack_len;
            ctx->line_w = 0;
            ctx->role = role;
            ctx->active = true;
        }
        if (pg->pack_len + n >= DSH_UI_PAGE_PACK_MAX) return false;
        memcpy(pg->pack + pg->pack_len, text + i, n);
        pg->pack_len += n;
        ctx->line_w += glyph_w;
        i += n;
    }
    return true;
}

static void begin_text_run(ui_page_t *pg, ui_wrap_ctx_t *ctx, uint8_t role)
{
    ctx->active = false;
    ctx->line_start = pg->pack_len;
    ctx->line_w = 0;
    ctx->role = role;
    ctx->bubble = 0xFF;
    ctx->max_line_w = 0;
    if (role == UI_DSH_TEXT_ROLE_USER &&
        pg->bubble_count < DSH_UI_PAGE_MAX_BUBBLES) {
        size_t idx = pg->bubble_count++;
        pg->bubbles[idx].start_line = (uint16_t)pg->line_count;
        pg->bubbles[idx].line_count = 0;
        pg->bubbles[idx].width = 0;
        ctx->bubble = (uint8_t)idx;
    }
}

/* 结束一个用户气泡文本块：确定气泡总宽（最长行 + 左右内边距，限制在
 * [MIN_W, MAX_W]），并记录气泡覆盖的行数。 */
static void finalize_user_bubble(ui_page_t *pg, ui_wrap_ctx_t *ctx)
{
    if (!pg || !ctx || ctx->bubble == 0xFF) return;
    uint8_t idx = ctx->bubble;
    if (idx < pg->bubble_count) {
        ui_bubble_t *b = &pg->bubbles[idx];
        size_t count = pg->line_count > b->start_line
                           ? pg->line_count - b->start_line : 0U;
        if (count == 0U) {
            if ((size_t)idx + 1U == pg->bubble_count) pg->bubble_count--;
        } else {
            b->line_count = (uint16_t)count;
            int32_t w = ctx->max_line_w + 2 * DSH_BUBBLE_PAD_X +
                        DSH_BUBBLE_EXTRA_W;
            if (w < DSH_USER_BUBBLE_MIN_W) w = DSH_USER_BUBBLE_MIN_W;
            if (w > DSH_USER_BUBBLE_MAX_W) w = DSH_USER_BUBBLE_MAX_W;
            b->width = (uint16_t)w;
        }
    }
    ctx->bubble = 0xFF;
    ctx->max_line_w = 0;
}

/* 从后端页面快照构建页内虚拟行：文本折行、用户气泡、气泡后空行、
 * 步骤展开为 1-2 行。只有整页到达后才调用，失败时该页保持不可用。 */
static bool build_page_from_view(ui_page_slot_t *slot,
                                 const ui_dsh_page_view_t *view)
{
    if (!slot || !view || (!view->items && view->item_count > 0)) return false;
    ui_page_t *pg = &slot->page;
    ui_page_reset_fields(pg);
    pg->page_index = view->page_index;
    pg->revision = view->revision;
    ui_wrap_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bubble = 0xFF;
    ctx.line_start = 0;
    uint32_t now_tick = lv_tick_get();
    bool text_run = false;
    uint8_t run_role = 0;
    bool pending_user_gap = false;

    for (size_t i = 0; i < view->item_count; ++i) {
        const ui_dsh_page_item_t *it = &view->items[i];
        if (it->kind == UI_DSH_PAGE_ITEM_TEXT) {
            uint8_t role = it->role;
            if (role > UI_DSH_TEXT_ROLE_ANSWER) return false;
            if (role == UI_DSH_TEXT_ROLE_ANSWER) pg->has_answer = true;
            if (!text_run || run_role != role) {
                if (text_run) {
                    if (!finish_wrap_line(pg, &ctx)) return false;
                    bool was_user = run_role == UI_DSH_TEXT_ROLE_USER;
                    finalize_user_bubble(pg, &ctx);
                    if (was_user) pending_user_gap = true;
                }
                if (pending_user_gap && role != UI_DSH_TEXT_ROLE_USER) {
                    if (!page_push_spacer_line(pg)) return false;
                    pending_user_gap = false;
                }
                begin_text_run(pg, &ctx, role);
                text_run = true;
                run_role = role;
            }
            const char *txt = it->text ? it->text : "";
            if (!feed_text(pg, &ctx, txt, strlen(txt), role)) return false;
        } else if (it->kind == UI_DSH_PAGE_ITEM_STEP) {
            if (text_run) {
                if (!finish_wrap_line(pg, &ctx)) return false;
                bool was_user = run_role == UI_DSH_TEXT_ROLE_USER;
                finalize_user_bubble(pg, &ctx);
                text_run = false;
                if (was_user) pending_user_gap = true;
            }
            if (pending_user_gap) {
                if (!page_push_spacer_line(pg)) return false;
                pending_user_gap = false;
            }
            if (pg->step_count >= DSH_UI_PAGE_MAX_STEPS) return false;
            ui_step_snap_t *st = &pg->steps[pg->step_count];
            memset(st, 0, sizeof(*st));
            snprintf(st->id, sizeof(st->id), "%s", it->id ? it->id : "");
            snprintf(st->label, sizeof(st->label), "%s",
                     it->label ? it->label : "");
            snprintf(st->detail, sizeof(st->detail), "%s",
                     it->detail ? it->detail : "");
            uint8_t state = it->state;
            if (state > UI_DSH_STEP_CANCELLED) state = UI_DSH_STEP_CANCELLED;
            st->state = state;
            st->has_diff = it->has_diff;
            st->diff_added = it->diff_added;
            st->diff_removed = it->diff_removed;
            st->duration_ms = it->duration_ms;
            st->tick_ms = now_tick;
            uint16_t idx = (uint16_t)pg->step_count++;
            if (!page_push_line(pg, UI_LINE_STEP, idx, 0, 0xFF)) return false;
            if (st->detail[0] &&
                !page_push_line(pg, UI_LINE_STEP_DETAIL, idx, 0, 0xFF))
                return false;
        } else {
            return false;
        }
    }
    if (text_run) {
        if (!finish_wrap_line(pg, &ctx)) return false;
        finalize_user_bubble(pg, &ctx);
    }
    pg->valid = true;
    return true;
}

/* 一条虚拟行的完整渲染信息：文本内容、颜色、标签横向位置/宽度，
 * 以及用户气泡背景的全局位置与尺寸（非气泡行 has_bubble=false）。 */
typedef struct {
    const char *text;
    lv_color_t color;
    bool recolor; /**< 步骤行含 #RRGGBB 内联颜色（diff 绿/红） */
    int32_t x;
    int32_t width;
    bool has_bubble;
    int32_t bubble_x;
    int32_t bubble_w;
    size_t bubble_start_line;
    size_t bubble_lines;
} ui_line_view_t;

static bool get_line_view(size_t line, ui_line_view_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->color = UI_COLOR_TEXT;
    out->x = 0;
    out->width = DSH_ROW_WIDTH;
    size_t pos = line;
    size_t page_base = 0;
    for (size_t p = 0; p < s_ui_page_count; ++p) {
        ui_page_t *pg = s_ui_pages[p];
        if (!pg) continue;
        if (pos >= pg->line_count) {
            pos -= pg->line_count;
            page_base += pg->line_count;
            continue;
        }
        const ui_line_t *ln = &pg->lines[pos];
        if (ln->type == UI_LINE_TEXT) {
            out->text = ln->ref < pg->pack_len ? pg->pack + ln->ref : "";
            if (ln->bubble != 0xFF && pg->bubbles &&
                ln->bubble < pg->bubble_count) {
                const ui_bubble_t *b = &pg->bubbles[ln->bubble];
                if (b->width > 2 * DSH_BUBBLE_PAD_X &&
                    b->line_count > 0) {
                    out->has_bubble = true;
                    out->bubble_w = b->width;
                    out->bubble_x = DSH_ROW_WIDTH - (int32_t)b->width;
                    out->x = out->bubble_x + DSH_BUBBLE_PAD_X;
                    out->width = (int32_t)b->width - 2 * DSH_BUBBLE_PAD_X;
                    out->bubble_start_line =
                        page_base + (size_t)b->start_line;
                    out->bubble_lines = b->line_count;
                }
            }
            return true;
        }
        if (ln->ref >= pg->step_count) return false;
        ui_step_snap_t *st = &pg->steps[ln->ref];
        if (ln->type == UI_LINE_STEP_DETAIL) {
            out->text = st->detail;
            out->color = UI_COLOR_TEXT_MUTED;
            out->x = DSH_DETAIL_INDENT;
            out->width = DSH_ROW_WIDTH - DSH_DETAIL_INDENT;
            return true;
        }
        uint32_t duration = st->duration_ms;
        if (st->state == UI_DSH_STEP_RUNNING) {
            uint32_t add = lv_tick_get() - st->tick_ms;
            uint64_t total = (uint64_t)duration + add;
            duration = total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
        }
        char dur[24];
        format_duration(duration, dur, sizeof(dur));
        bool has_info = st->detail[0] != '\0' || st->has_diff;
        int n = snprintf(s_row_text_buf, sizeof(s_row_text_buf), "%s %s %s%s",
                         step_state_text(st->state), st->label, dur,
                         has_info ? "：" : "");
        if (st->has_diff && n > 0 && (size_t)n < sizeof(s_row_text_buf)) {
            /* LVGL 内联着色只在此步骤行启用；其他文本行关闭 recolor，
             * 保证用户/回答文本中的 # 字符按原样显示。 */
            snprintf(s_row_text_buf + n, sizeof(s_row_text_buf) - (size_t)n,
                     "#%06x +%u# #%06x -%u#", DSH_DIFF_ADDED_HEX,
                     (unsigned)st->diff_added, DSH_DIFF_REMOVED_HEX,
                     (unsigned)st->diff_removed);
            out->recolor = true;
        }
        out->text = s_row_text_buf;
        out->color = st->state == UI_DSH_STEP_RUNNING
                         ? UI_COLOR_TEXT : UI_COLOR_TEXT_SECONDARY;
        return true;
    }
    return false;
}

static uint64_t row_text_hash(const char *text, size_t len)
{
    uint64_t h = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)text[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void refresh_visible_rows(void)
{
    if (!s_list || !s_rows_layer) return;
    size_t total = ui_total_lines();
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    if (scroll_y < 0) scroll_y = 0;
    size_t first = (size_t)(scroll_y / DSH_ROW_PITCH);
    int32_t frac = scroll_y % DSH_ROW_PITCH;

    /* 收集当前窗口覆盖到的用户气泡块（固定气泡背景对象复用）。 */
    size_t bub_starts[DSH_BUBBLE_MAX_VISIBLE];
    size_t bub_lines[DSH_BUBBLE_MAX_VISIBLE];
    int32_t bub_x[DSH_BUBBLE_MAX_VISIBLE];
    int32_t bub_w[DSH_BUBBLE_MAX_VISIBLE];
    size_t bub_n = 0;

    for (size_t i = 0; i < DSH_VISIBLE_ROWS; ++i) {
        lv_obj_t *row = s_rows[i];
        if (!row) continue;
        size_t line = first + i;
        ui_line_view_t view;
        bool have = line < total && get_line_view(line, &view);
        if (!have || !view.text) {
            if (!lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN))
                lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
            s_row_sig[i].valid = false;
            continue;
        }
        if (view.has_bubble) {
            bool seen = false;
            for (size_t k = 0; k < bub_n; ++k) {
                if (bub_starts[k] == view.bubble_start_line &&
                    bub_lines[k] == view.bubble_lines) {
                    seen = true;
                    break;
                }
            }
            if (!seen && bub_n < DSH_BUBBLE_MAX_VISIBLE) {
                bub_starts[bub_n] = view.bubble_start_line;
                bub_lines[bub_n] = view.bubble_lines;
                bub_x[bub_n] = view.bubble_x;
                bub_w[bub_n] = view.bubble_w;
                bub_n++;
            }
        }
        if (lv_obj_get_width(row) != view.width)
            lv_obj_set_width(row, view.width);
        if (lv_label_get_recolor(row) != view.recolor)
            lv_label_set_recolor(row, view.recolor);
        size_t text_len = strlen(view.text);
        uint64_t text_hash = row_text_hash(view.text, text_len);
        ui_row_sig_t *sig = &s_row_sig[i];
        bool text_changed = !sig->valid || sig->len != text_len ||
                            sig->hash != text_hash ||
                            sig->width != view.width ||
                            sig->recolor != view.recolor;
        if (text_changed) {
            lv_label_set_text(row, view.text);
            sig->hash = text_hash;
            sig->len = text_len;
            sig->width = view.width;
            sig->recolor = view.recolor;
            sig->valid = true;
        }
        lv_obj_set_style_text_color(row, view.color, 0);
        lv_obj_set_pos(row, view.x, (int32_t)i * DSH_ROW_PITCH - frac);
        if (lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN))
            lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    /* 气泡背景层位于文本行标签下方，几何随滚动同步更新并自动裁剪。 */
    for (size_t k = 0; k < DSH_BUBBLE_MAX_VISIBLE; ++k) {
        lv_obj_t *bg = s_bubble_bgs[k];
        if (!bg) continue;
        if (k < bub_n) {
            int32_t y = (int32_t)(bub_starts[k] * DSH_ROW_PITCH) - scroll_y;
            int32_t h = (int32_t)(bub_lines[k] * DSH_ROW_PITCH);
            lv_obj_set_pos(bg, bub_x[k], y);
            lv_obj_set_size(bg, bub_w[k], h);
            if (lv_obj_has_flag(bg, LV_OBJ_FLAG_HIDDEN))
                lv_obj_remove_flag(bg, LV_OBJ_FLAG_HIDDEN);
        } else if (!lv_obj_has_flag(bg, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void update_layout_state(void)
{
    size_t total = ui_total_lines();
    bool has_content = (s_view_page_count > 0U) || (total > 0U);
    if (s_status_row) {
        lv_obj_align(s_status_row, LV_ALIGN_TOP_MID, 0,
                     has_content ? DSH_STATUS_Y : DSH_STATUS_EMPTY_Y);
    }
    if (s_tray) {
        int32_t h = total > 0U ? (int32_t)(total * DSH_ROW_PITCH) : 1;
        lv_obj_set_height(s_tray, h);
    }
    if (s_loading_label) {
        bool show = (s_view_page_count > 0U && s_ui_page_count == 0U);
        if (show) lv_obj_remove_flag(s_loading_label, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_loading_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_new_hint) {
        bool show = s_new_hint_visible && total > 0U;
        if (show) lv_obj_remove_flag(s_new_hint, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_new_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

static void scroll_to_y_programmatic(int32_t y)
{
    if (!s_list) return;
    s_suppress_scroll = true;
    lv_obj_scroll_to_y(s_list, y, LV_ANIM_OFF);
    s_suppress_scroll = false;
}

static void request_page_throttled(int32_t page)
{
    if (!s_view_cb || page < 0) return;
    uint32_t now = lv_tick_get();
    if (page == s_last_req_page && now - s_last_req_tick_ms < 1000U)
        return;
    s_last_req_page = page;
    s_last_req_tick_ms = now;
    s_view_cb(UI_DSH_VIEW_EVENT_REQUEST_PAGE, page);
}

/* 用户滚动到已加载内容边界时请求相邻页；在最新页底部时进入跟随状态。 */
static void evaluate_user_scroll(void)
{
    if (!s_list || s_ui_page_count == 0U) return;
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    if (scroll_y < 0) scroll_y = 0;
    int32_t bottom = lv_obj_get_scroll_bottom(s_list);
    bool at_top = scroll_y <= 2;
    bool at_bottom = bottom <= 2;
    int32_t low = s_ui_pages[0]->page_index;
    int32_t high = s_ui_pages[s_ui_page_count - 1U]->page_index;
    if (at_top && low > 0) request_page_throttled(low - 1);
    if (at_bottom && high >= 0 &&
        (uint32_t)(high + 1) < s_view_page_count)
        request_page_throttled(high + 1);
    bool following = at_bottom && s_view_page_count > 0U &&
                     s_view_latest_page >= 0 &&
                     high == s_view_latest_page;
    if (following != s_following_latest) {
        s_following_latest = following;
        if (s_view_cb)
            s_view_cb(UI_DSH_VIEW_EVENT_FOLLOWING_LATEST,
                      following ? 1 : 0);
    }
}

static void list_scroll_cb(lv_event_t *event)
{
    (void)event;
    refresh_visible_rows();
    if (s_suppress_scroll) return;
    evaluate_user_scroll();
}

static void tick_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_page || lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN)) return;
    refresh_visible_rows();
}

/* ============================ 停止/麦克风键与语音输入 ============================ */

static void stop_anim_x_cb(void *obj, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)obj, v);
}

static void stop_anim_y_cb(void *obj, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)obj, v);
}

static void voice_input_anim_cb(void *obj, int32_t v)
{
    if (!obj) return;
    if (v < 1) v = 1;
    lv_obj_set_height((lv_obj_t *)obj, v);
    /* 上下从屏幕中心展开/收起：高度变化时保持水平居中轴不变。 */
    lv_obj_set_y((lv_obj_t *)obj, (UI_VER_RES - v) / 2);
}

static void btn_set_icon_kind(uint8_t kind)
{
    s_btn_kind = kind;
    if (s_stop_icon) {
        if (kind == BTN_KIND_STOP)
            lv_obj_remove_flag(s_stop_icon, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(s_stop_icon, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_mic_icon) {
        if (kind == BTN_KIND_MIC)
            lv_obj_remove_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 只有停止图标受 s_stop_enabled 控制；话筒图标始终可点击（语音忙时由回调
 * 忽略按下），避免后端在空闲时调用 set_stop_enabled(false) 把话筒键禁用。 */
static void btn_update_enabled(void)
{
    if (!s_stop_btn) return;
    if (s_btn_kind == BTN_KIND_STOP && !s_stop_enabled)
        lv_obj_add_state(s_stop_btn, LV_STATE_DISABLED);
    else
        lv_obj_remove_state(s_stop_btn, LV_STATE_DISABLED);
}

static void btn_anim_delete_all(void)
{
    if (!s_stop_btn) return;
    lv_anim_delete(s_stop_btn, stop_anim_x_cb);
    lv_anim_delete(s_stop_btn, stop_anim_y_cb);
}

static void btn_animate_to(int32_t to_x, int32_t to_y, uint32_t ms, uint8_t phase);

static void btn_finish_phase(void)
{
    switch (s_btn_phase) {
    case BTN_PHASE_SLIDE:
        s_btn_phase = BTN_PHASE_IDLE;
        s_btn_pose = s_btn_pending_pose;
        btn_set_icon_kind(s_btn_pending_kind);
        btn_update_enabled();
        break;
    case BTN_PHASE_SWAP_OUT:
        /* 已滑到屏幕右侧外：在屏幕外换图标，再滑回右侧原位。 */
        btn_set_icon_kind(s_btn_pending_kind);
        btn_update_enabled();
        btn_animate_to(DSH_STOP_SHOWN_X, DSH_STOP_Y, DSH_VOICE_SWAP_MS,
                       BTN_PHASE_SWAP_IN);
        break;
    case BTN_PHASE_SWAP_IN:
    case BTN_PHASE_VOICE_OUT:
        s_btn_phase = BTN_PHASE_IDLE;
        s_btn_pose = s_btn_pending_pose;
        btn_set_icon_kind(s_btn_pending_kind);
        btn_update_enabled();
        break;
    case BTN_PHASE_VOICE_IN:
        s_btn_phase = BTN_PHASE_IDLE;
        s_btn_pose = BTN_POSE_VOICE;
        s_btn_kind = BTN_KIND_MIC;
        btn_update_enabled();
        break;
    default:
        s_btn_phase = BTN_PHASE_IDLE;
        break;
    }
}

static void btn_anim_completed_cb(lv_anim_t *anim)
{
    uint32_t gen = (uint32_t)(uintptr_t)lv_anim_get_user_data(anim);
    if (!s_stop_btn || gen != s_btn_anim_gen) return;
    btn_finish_phase();
}

static void btn_animate_to(int32_t to_x, int32_t to_y, uint32_t ms, uint8_t phase)
{
    if (!s_stop_btn) return;
    btn_anim_delete_all();
    s_btn_anim_gen++;
    uint32_t gen = s_btn_anim_gen;
    s_btn_phase = phase;
    int32_t from_x = lv_obj_get_style_x(s_stop_btn, 0);
    int32_t from_y = lv_obj_get_style_y(s_stop_btn, 0);
    bool started = false;
    if (from_x != to_x) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_stop_btn);
        lv_anim_set_values(&a, from_x, to_x);
        lv_anim_set_duration(&a, ms);
        lv_anim_set_path_cb(&a, UI_ANIM_PATH);
        lv_anim_set_exec_cb(&a, stop_anim_x_cb);
        lv_anim_set_user_data(&a, (void *)(uintptr_t)gen);
        lv_anim_set_completed_cb(&a, btn_anim_completed_cb);
        lv_anim_start(&a);
        started = true;
    }
    if (from_y != to_y) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_stop_btn);
        lv_anim_set_values(&a, from_y, to_y);
        lv_anim_set_duration(&a, ms);
        lv_anim_set_path_cb(&a, UI_ANIM_PATH);
        lv_anim_set_exec_cb(&a, stop_anim_y_cb);
        lv_anim_set_user_data(&a, (void *)(uintptr_t)gen);
        if (!started) lv_anim_set_completed_cb(&a, btn_anim_completed_cb);
        lv_anim_start(&a);
        started = true;
    }
    if (!started) btn_finish_phase();
}

/* 根据后端目标（停止/空闲话筒/隐藏）更新右侧圆形按键。animate=false 用于
 * 锁屏/模式离开/初始化等场景，直接同步到位。 */
static void btn_apply_controls(bool animate)
{
    if (!s_stop_btn) return;
    uint8_t desired_kind = s_stop_visible
                               ? BTN_KIND_STOP
                               : ((s_mic_present && s_mic_visible)
                                      ? BTN_KIND_MIC : BTN_KIND_HIDDEN);
    uint8_t desired_pose = desired_kind == BTN_KIND_HIDDEN
                               ? BTN_POSE_HIDDEN : BTN_POSE_SHOWN;
    if (!animate) {
        btn_anim_delete_all();
        s_btn_anim_gen++;
        s_btn_phase = BTN_PHASE_IDLE;
        s_btn_pending_kind = desired_kind;
        s_btn_pending_pose = desired_pose;
        btn_set_icon_kind(desired_kind);
        s_btn_pose = desired_pose;
        lv_obj_set_pos(s_stop_btn,
                       desired_pose == BTN_POSE_SHOWN
                           ? DSH_STOP_SHOWN_X : DSH_STOP_HIDDEN_X,
                       DSH_STOP_Y);
        btn_update_enabled();
        return;
    }
    if (s_voice_mode) return;
    if (s_btn_phase != BTN_PHASE_IDLE || s_btn_pose == BTN_POSE_VOICE) {
        /* 动画或语音过渡未完成又收到新的控制状态：直接同步到新目标，
         * 避免两段滑出/滑入互相覆盖留下错误位置。 */
        btn_apply_controls(false);
        return;
    }
    if (s_btn_pose == desired_pose && s_btn_kind == desired_kind) {
        /* 幂等调用：若动画因熄屏/暂停被冻结，恢复后直接对齐到目标位置。 */
        int32_t target_x = desired_pose == BTN_POSE_SHOWN
                               ? DSH_STOP_SHOWN_X : DSH_STOP_HIDDEN_X;
        if (!lv_anim_get(s_stop_btn, stop_anim_x_cb) &&
            !lv_anim_get(s_stop_btn, stop_anim_y_cb) &&
            (lv_obj_get_style_x(s_stop_btn, 0) != target_x ||
             lv_obj_get_style_y(s_stop_btn, 0) != DSH_STOP_Y))
            lv_obj_set_pos(s_stop_btn, target_x, DSH_STOP_Y);
        return;
    }
    if (desired_pose == BTN_POSE_HIDDEN) {
        s_btn_pending_kind = BTN_KIND_HIDDEN;
        s_btn_pending_pose = BTN_POSE_HIDDEN;
        btn_animate_to(DSH_STOP_HIDDEN_X, DSH_STOP_Y, UI_ANIM_DURATION_MS,
                       BTN_PHASE_SLIDE);
        return;
    }
    if (s_btn_pose == BTN_POSE_HIDDEN) {
        /* 从屏幕右侧外滑入右侧中部：先定好图标再滑入。 */
        btn_set_icon_kind(desired_kind);
        btn_update_enabled();
        s_btn_pending_kind = desired_kind;
        s_btn_pending_pose = BTN_POSE_SHOWN;
        btn_animate_to(DSH_STOP_SHOWN_X, DSH_STOP_Y, UI_ANIM_DURATION_MS,
                       BTN_PHASE_SLIDE);
        return;
    }
    /* 同在原位的话筒↔停止切换：向右滑出，屏幕外换图标，再向左滑回原位。 */
    s_btn_pending_kind = desired_kind;
    s_btn_pending_pose = BTN_POSE_SHOWN;
    btn_animate_to(DSH_STOP_HIDDEN_X, DSH_STOP_Y, DSH_VOICE_SWAP_MS,
                   BTN_PHASE_SWAP_OUT);
}

/* 创建黑色矢量麦克风图标：胶囊话筒 + U 形支架 + 竖杆/底座。 */
static lv_obj_t *voice_mic_icon_create(lv_obj_t *parent)
{
    lv_obj_t *icon = lv_obj_create(parent);
    lv_obj_remove_style_all(icon);
    lv_obj_set_size(icon, DSH_MIC_ICON_W, DSH_MIC_ICON_H);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE |
                                   LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(icon, 0, 0);
    lv_obj_set_style_border_width(icon, 0, 0);
    lv_obj_set_style_bg_opa(icon, LV_OPA_TRANSP, 0);

    lv_obj_t *capsule = lv_obj_create(icon);
    lv_obj_remove_style_all(capsule);
    lv_obj_set_size(capsule, 12, 21);
    lv_obj_set_pos(capsule, 9, 0);
    lv_obj_set_style_bg_color(capsule, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(capsule, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(capsule, 6, 0);
    lv_obj_remove_flag(capsule, LV_OBJ_FLAG_CLICKABLE |
                                     LV_OBJ_FLAG_SCROLLABLE);

    static const lv_point_precise_t holder_pts[] = {
        {3, 13}, {3, 22}, {6, 28}, {10, 31}, {15, 32},
        {20, 31}, {24, 28}, {27, 22}, {27, 13},
    };
    lv_obj_t *holder = lv_line_create(icon);
    lv_line_set_points(holder, holder_pts,
                       sizeof(holder_pts) / sizeof(holder_pts[0]));
    lv_obj_set_size(holder, DSH_MIC_ICON_W, DSH_MIC_ICON_H);
    lv_obj_set_pos(holder, 0, 0);
    lv_obj_set_style_line_color(holder, lv_color_black(), 0);
    lv_obj_set_style_line_width(holder, 3, 0);
    lv_obj_set_style_line_rounded(holder, true, 0);
    lv_obj_remove_flag(holder, LV_OBJ_FLAG_CLICKABLE |
                                    LV_OBJ_FLAG_SCROLLABLE);

    static const lv_point_precise_t stem_pts[] = {{15, 32}, {15, 37}};
    lv_obj_t *stem = lv_line_create(icon);
    lv_line_set_points(stem, stem_pts,
                       sizeof(stem_pts) / sizeof(stem_pts[0]));
    lv_obj_set_size(stem, DSH_MIC_ICON_W, DSH_MIC_ICON_H);
    lv_obj_set_pos(stem, 0, 0);
    lv_obj_set_style_line_color(stem, lv_color_black(), 0);
    lv_obj_set_style_line_width(stem, 3, 0);
    lv_obj_set_style_line_rounded(stem, true, 0);
    lv_obj_remove_flag(stem, LV_OBJ_FLAG_CLICKABLE |
                                  LV_OBJ_FLAG_SCROLLABLE);

    static const lv_point_precise_t base_pts[] = {{8, 38}, {22, 38}};
    lv_obj_t *base = lv_line_create(icon);
    lv_line_set_points(base, base_pts,
                       sizeof(base_pts) / sizeof(base_pts[0]));
    lv_obj_set_size(base, DSH_MIC_ICON_W, DSH_MIC_ICON_H);
    lv_obj_set_pos(base, 0, 0);
    lv_obj_set_style_line_color(base, lv_color_black(), 0);
    lv_obj_set_style_line_width(base, 3, 0);
    lv_obj_set_style_line_rounded(base, true, 0);
    lv_obj_remove_flag(base, LV_OBJ_FLAG_CLICKABLE |
                                  LV_OBJ_FLAG_SCROLLABLE);
    return icon;
}

static void voice_update_aux_enabled(void)
{
    bool can_edit = s_voice_mode && !s_voice_busy && !s_voice_sending &&
                    !s_voice_recording;
    bool has_text = s_voice_text[0] != '\0';
    if (s_voice_back_btn) {
        if (can_edit && has_text)
            lv_obj_remove_state(s_voice_back_btn, LV_STATE_DISABLED);
        else
            lv_obj_add_state(s_voice_back_btn, LV_STATE_DISABLED);
    }
    if (s_voice_send_btn) {
        if (can_edit && has_text)
            lv_obj_remove_state(s_voice_send_btn, LV_STATE_DISABLED);
        else
            lv_obj_add_state(s_voice_send_btn, LV_STATE_DISABLED);
    }
}

/* 光标样式沿用 Wi-Fi 配网输入框：2px 白色左竖线、透明背景、500ms 闪烁。
 * SELECTOR 同时覆盖普通与 FOCUSED 两种状态，避免点击文本框后主题样式
 * 覆盖光标外观；闪烁由 lv_textarea 自带动画驱动且不依赖焦点。 */
static void voice_style_cursor(lv_obj_t *ta)
{
    if (!ta) return;
    const lv_style_selector_t sels[2] = {
        LV_PART_CURSOR,
        LV_PART_CURSOR | LV_STATE_FOCUSED,
    };
    for (unsigned i = 0; i < 2; ++i) {
        lv_obj_set_style_border_color(ta, UI_COLOR_TEXT, sels[i]);
        lv_obj_set_style_border_opa(ta, LV_OPA_COVER, sels[i]);
        lv_obj_set_style_border_width(ta, 2, sels[i]);
        lv_obj_set_style_border_side(ta, LV_BORDER_SIDE_LEFT, sels[i]);
        lv_obj_set_style_pad_left(ta, -1, sels[i]);
        lv_obj_set_style_bg_opa(ta, LV_OPA_TRANSP, sels[i]);
        lv_obj_set_style_anim_duration(ta, DSH_VOICE_CURSOR_BLINK_MS, sels[i]);
    }
}

/* 把草稿缓冲区同步到 textarea：内容变化时整体刷新，光标始终置于末尾
 * （下一段识别文字的插入点），并把视图滚到最后一行。发送 label 的
 * STYLE_CHANGED 事件用于强制 LVGL 重算光标区域并重新开始闪烁。 */
static void voice_sync_textarea(void)
{
    if (!s_voice_textarea) return;
    const char *cur = lv_textarea_get_text(s_voice_textarea);
    if (!cur || strcmp(cur, s_voice_text) != 0)
        lv_textarea_set_text(s_voice_textarea, s_voice_text);
    lv_textarea_set_cursor_pos(s_voice_textarea, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_update_layout(s_voice_textarea);
    lv_obj_t *label = lv_textarea_get_label(s_voice_textarea);
    if (label) lv_obj_send_event(label, LV_EVENT_STYLE_CHANGED, NULL);
    lv_obj_scroll_to_y(s_voice_textarea, LV_COORD_MAX, LV_ANIM_OFF);
}

static void voice_refresh_ui(void)
{
    if (s_voice_hint_label) {
        if (s_voice_status[0]) {
            set_label_if_changed(s_voice_hint_label, s_voice_status);
            lv_obj_remove_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(
                s_voice_hint_label,
                s_voice_status_error ? lv_color_hex(DSH_VOICE_ERROR_HEX)
                                     : UI_COLOR_TEXT_SECONDARY, 0);
        } else {
            set_label_if_changed(s_voice_hint_label, "");
            lv_obj_add_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    voice_update_aux_enabled();
}

static void voice_set_status_local(const char *status, bool error)
{
    if (status && status[0])
        snprintf(s_voice_status, sizeof(s_voice_status), "%s", status);
    else
        s_voice_status[0] = '\0';
    s_voice_status_error = error;
    voice_refresh_ui();
}

/* 追加一段识别文字：保留已有草稿，直接接在末尾；总长度按 UTF-8 字节
 * 截断到 UI_DSH_VOICE_TEXT_MAX，截断位置落在续字节上时回退到字符起点，
 * 保证不会产生半截中文/emoji。 */
static void voice_append_text_local(const char *text)
{
    if (!text || !text[0]) return;
    size_t cur = strlen(s_voice_text);
    if (cur >= UI_DSH_VOICE_TEXT_MAX) return;
    size_t add = strlen(text);
    if (add > UI_DSH_VOICE_TEXT_MAX) add = UI_DSH_VOICE_TEXT_MAX;
    size_t room = UI_DSH_VOICE_TEXT_MAX - cur;
    if (add > room) {
        add = room;
        while (add > 0 &&
               (((unsigned char)text[add]) & 0xC0U) == 0x80U)
            add--;
    }
    if (add > 0) {
        memcpy(s_voice_text + cur, text, add);
        s_voice_text[cur + add] = '\0';
    }
    voice_sync_textarea();
    voice_refresh_ui();
}

static void voice_backspace_local(void)
{
    size_t len = strlen(s_voice_text);
    if (!len) return;
    /* 逐“字”退格：删除最后一个完整 UTF-8 字符（中文 3 字节/emoji 4 字节）。 */
    while (len > 0 &&
           (((unsigned char)s_voice_text[len - 1] & 0xC0U) == 0x80U))
        len--;
    if (len > 0) len--;
    s_voice_text[len] = '\0';
    voice_sync_textarea();
    voice_refresh_ui();
}

static void voice_input_anim_completed(lv_anim_t *anim)
{
    uint32_t gen = (uint32_t)(uintptr_t)lv_anim_get_user_data(anim);
    if (gen != s_voice_input_anim_gen || !s_voice_input) return;
    if (!s_voice_mode) {
        lv_obj_add_flag(s_voice_input, LV_OBJ_FLAG_HIDDEN);
        s_voice_closing = false;
    } else {
        voice_input_anim_cb(s_voice_input, DSH_VOICE_INPUT_H);
    }
}

static void voice_input_animate(int32_t from_h, int32_t to_h, uint32_t ms)
{
    if (!s_voice_input) return;
    lv_anim_delete(s_voice_input, voice_input_anim_cb);
    s_voice_input_anim_gen++;
    uint32_t gen = s_voice_input_anim_gen;
    voice_input_anim_cb(s_voice_input, from_h);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_voice_input);
    lv_anim_set_values(&a, from_h, to_h);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, voice_input_anim_cb);
    lv_anim_set_user_data(&a, (void *)(uintptr_t)gen);
    lv_anim_set_completed_cb(&a, voice_input_anim_completed);
    lv_anim_start(&a);
}

static void voice_enter_mode(void)
{
    if (!s_stop_btn || !s_voice_input || s_voice_mode) return;
    if (!s_mic_present || !s_mic_visible || s_stop_visible) return;
    if (s_btn_phase != BTN_PHASE_IDLE || s_btn_pose != BTN_POSE_SHOWN ||
        s_btn_kind != BTN_KIND_MIC)
        return;

    s_voice_mode = true;
    s_voice_closing = false;
    s_voice_recording = false;
    s_voice_busy = false;
    s_voice_sending = false;
    /* 草稿 s_voice_text 跨语音模式开关保留；这里只清理上次的临时提示。 */
    s_voice_status[0] = '\0';
    s_voice_status_error = false;

    if (s_voice_overlay)
        lv_obj_remove_flag(s_voice_overlay, LV_OBJ_FLAG_HIDDEN);
    if (s_voice_input) {
        lv_obj_remove_flag(s_voice_input, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(s_voice_input, DSH_VOICE_INPUT_W);
        lv_obj_set_pos(s_voice_input, DSH_VOICE_INPUT_X, (UI_VER_RES - 1) / 2);
        voice_input_animate(1, DSH_VOICE_INPUT_H, DSH_VOICE_INPUT_ANIM_MS);
    }
    if (s_voice_back_btn) {
        lv_obj_set_pos(s_voice_back_btn, DSH_VOICE_BACK_X, DSH_VOICE_AUX_Y);
        lv_obj_remove_flag(s_voice_back_btn, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_voice_send_btn) {
        lv_obj_set_pos(s_voice_send_btn, DSH_VOICE_SEND_X, DSH_VOICE_AUX_Y);
        lv_obj_remove_flag(s_voice_send_btn, LV_OBJ_FLAG_HIDDEN);
    }
    /* 恢复草稿显示并把光标放回末尾；空草稿继续显示 placeholder。 */
    voice_sync_textarea();
    voice_refresh_ui();

    btn_set_icon_kind(BTN_KIND_MIC);
    btn_update_enabled();
    s_btn_pending_kind = BTN_KIND_MIC;
    s_btn_pending_pose = BTN_POSE_VOICE;
    btn_animate_to(DSH_VOICE_BTN_X, DSH_VOICE_BTN_Y, UI_ANIM_DURATION_MS,
                   BTN_PHASE_VOICE_IN);
}

static void voice_close_internal(bool animate, bool notify_cancel)
{
    if (!s_voice_mode && !s_voice_closing) return;
    /* 发送中不发送 VOICE_CANCEL：prompt 此时可能已提交给 DSH，取消本地
     * 等待会让迟到的 prompt_result 被丢弃，导致成功后草稿无法清空。
     * 录音/识别阶段关闭仍需通知后端取消采集或丢弃音频。 */
    bool was_active = s_voice_recording || s_voice_busy;
    s_voice_recording = false;
    s_voice_busy = false;
    s_voice_sending = false;
    s_voice_mode = false;
    /* 草稿 s_voice_text 不在这里清空：关闭语音输入模式、锁屏、离开 DSH
     * 模式或任务开始运行时都保留，下次打开可继续编辑/追加/发送。 */
    s_voice_status[0] = '\0';
    s_voice_status_error = false;

    if (s_voice_overlay)
        lv_obj_add_flag(s_voice_overlay, LV_OBJ_FLAG_HIDDEN);
    if (s_voice_back_btn)
        lv_obj_add_flag(s_voice_back_btn, LV_OBJ_FLAG_HIDDEN);
    if (s_voice_send_btn)
        lv_obj_add_flag(s_voice_send_btn, LV_OBJ_FLAG_HIDDEN);
    if (s_voice_hint_label)
        lv_obj_add_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN);
    if (notify_cancel && was_active && s_action_cb)
        s_action_cb(UI_DSH_ACTION_VOICE_CANCEL);

    if (s_voice_input) {
        if (animate) {
            s_voice_closing = true;
            int32_t cur_h = lv_obj_get_height(s_voice_input);
            if (cur_h < 1) cur_h = 1;
            voice_input_animate(cur_h, 1, DSH_VOICE_INPUT_ANIM_MS);
        } else {
            lv_anim_delete(s_voice_input, voice_input_anim_cb);
            s_voice_input_anim_gen++;
            lv_obj_set_height(s_voice_input, DSH_VOICE_INPUT_H);
            lv_obj_add_flag(s_voice_input, LV_OBJ_FLAG_HIDDEN);
            s_voice_closing = false;
        }
    } else {
        s_voice_closing = false;
    }
    voice_update_aux_enabled();

    if (!animate) {
        btn_apply_controls(false);
        return;
    }
    uint8_t desired_kind = s_stop_visible
                               ? BTN_KIND_STOP
                               : ((s_mic_present && s_mic_visible)
                                      ? BTN_KIND_MIC : BTN_KIND_HIDDEN);
    if (desired_kind == BTN_KIND_HIDDEN) {
        s_btn_pending_kind = BTN_KIND_HIDDEN;
        s_btn_pending_pose = BTN_POSE_HIDDEN;
        btn_animate_to(DSH_STOP_HIDDEN_X, DSH_STOP_Y, DSH_VOICE_SWAP_MS,
                       BTN_PHASE_VOICE_OUT);
    } else if (desired_kind == BTN_KIND_MIC) {
        s_btn_pending_kind = BTN_KIND_MIC;
        s_btn_pending_pose = BTN_POSE_SHOWN;
        btn_animate_to(DSH_STOP_SHOWN_X, DSH_STOP_Y, UI_ANIM_DURATION_MS,
                       BTN_PHASE_VOICE_OUT);
    } else {
        /* 任务开始运行：话筒先向右滑出，在右侧外换为停止图标，再滑回原位。 */
        s_btn_pending_kind = BTN_KIND_STOP;
        s_btn_pending_pose = BTN_POSE_SHOWN;
        btn_animate_to(DSH_STOP_HIDDEN_X, DSH_STOP_Y, DSH_VOICE_SWAP_MS,
                       BTN_PHASE_SWAP_OUT);
    }
}

static void stop_clicked_cb(lv_event_t *event)
{
    (void)event;
    if (s_btn_phase != BTN_PHASE_IDLE) return;
    if (s_btn_kind == BTN_KIND_STOP) {
        /* 仅 running 且有 binding 时后端才启用；隐藏/禁用状态忽略点击。 */
        if (!s_stop_enabled || !s_stop_visible) return;
        /* 只通知后端；后端负责发送 stop 并更新状态/禁用按钮。 */
        if (s_action_cb) s_action_cb(UI_DSH_ACTION_STOP);
    } else if (s_btn_kind == BTN_KIND_MIC && !s_voice_mode &&
               s_btn_pose == BTN_POSE_SHOWN) {
        voice_enter_mode();
    }
}

static void stop_pressed_cb(lv_event_t *event)
{
    (void)event;
    if (s_btn_phase != BTN_PHASE_IDLE || !s_voice_mode) return;
    if (!s_mic_present || s_btn_kind != BTN_KIND_MIC) return;
    if (s_voice_busy || s_voice_sending || s_voice_recording) return;
    s_voice_recording = true;
    voice_set_status_local("正在聆听...", false);
    voice_update_aux_enabled();
    if (s_action_cb) s_action_cb(UI_DSH_ACTION_VOICE_START);
}

static void stop_released_cb(lv_event_t *event)
{
    (void)event;
    if (!s_voice_mode || !s_voice_recording) return;
    s_voice_recording = false;
    voice_set_status_local("正在识别...", false);
    voice_update_aux_enabled();
    if (s_action_cb) s_action_cb(UI_DSH_ACTION_VOICE_STOP);
}

static void voice_overlay_cb(lv_event_t *event)
{
    (void)event;
    if (!s_voice_mode || s_voice_sending) return;
    voice_close_internal(true, true);
}

static void voice_backspace_cb(lv_event_t *event)
{
    (void)event;
    if (!s_voice_mode || s_voice_busy || s_voice_sending ||
        s_voice_recording)
        return;
    voice_backspace_local();
}

static void voice_send_cb(lv_event_t *event)
{
    (void)event;
    if (!s_voice_mode || s_voice_busy || s_voice_sending ||
        s_voice_recording || !s_voice_text[0])
        return;
    if (!s_text_cb) {
        voice_set_status_local("发送不可用", true);
        return;
    }
    s_voice_sending = true;
    voice_set_status_local("正在发送...", false);
    voice_update_aux_enabled();
    s_text_cb(s_voice_text);
}

/* ============================ 审批弹窗 ============================ */

static void approval_clicked_cb(lv_event_t *event)
{
    if (s_approval_busy) return;
    const ui_dsh_action_t action =
        (ui_dsh_action_t)(uintptr_t)lv_event_get_user_data(event);
    /* 点击后立即禁用两个按键，等待 close_approval 或 error；不在 UI 层
     * 自动隐藏或重放决定，避免与服务器状态不一致。 */
    s_approval_busy = true;
    if (s_ap_allow_btn) lv_obj_add_state(s_ap_allow_btn, LV_STATE_DISABLED);
    if (s_ap_deny_btn) lv_obj_add_state(s_ap_deny_btn, LV_STATE_DISABLED);
    if (s_action_cb) s_action_cb(action);
}

/* 创建审批弹窗：样式与 ui_power_dialog / ui_wifi_settings 的确认弹窗一致。 */
static void create_approval_dialog(void)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    s_ap_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_ap_overlay);
    lv_obj_set_size(s_ap_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_style_bg_color(s_ap_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_ap_overlay, LV_OPA_60, 0);
    lv_obj_add_flag(s_ap_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ap_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);

    s_ap_card = lv_obj_create(s_ap_overlay);
    lv_obj_set_size(s_ap_card, DSH_APPROVAL_CARD_W, DSH_APPROVAL_CARD_H);
    /* 弹窗出现在屏幕下方并覆盖停止键；遮罩仍然全屏拦截下层触摸。 */
    lv_obj_align(s_ap_card, LV_ALIGN_BOTTOM_MID, 0, -DSH_APPROVAL_BOTTOM);
    lv_obj_remove_flag(s_ap_card, LV_OBJ_FLAG_SCROLLABLE |
                                     LV_OBJ_FLAG_EVENT_BUBBLE |
                                     LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s_ap_card, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_ap_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ap_card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s_ap_card, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_ap_card, 1, 0);
    lv_obj_set_style_radius(s_ap_card, 18, 0);
    lv_obj_set_style_pad_all(s_ap_card, 12, 0);
    lv_obj_set_style_text_color(s_ap_card, lv_color_white(), 0);
    /* 审批内容包含动态命令/路径，统一用 18px 全字库避免缺字。 */
    lv_obj_set_style_text_font(s_ap_card, ui_font_18(), 0);

    lv_obj_t *title = lv_label_create(s_ap_card);
    lv_label_set_text(title, "允许本次操作？");
    lv_obj_set_width(title, DSH_APPROVAL_CONTENT_W);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, DSH_APPROVAL_TITLE_Y);

    /* 内容区：高度固定、内部纵向滚动，长命令/原因/路径不会把底部按钮
     * 挤出卡片；滚动条关闭，与设置页列表保持一致。 */
    s_ap_scroll = lv_obj_create(s_ap_card);
    lv_obj_set_size(s_ap_scroll, DSH_APPROVAL_CONTENT_W,
                    DSH_APPROVAL_CONTENT_H);
    lv_obj_align(s_ap_scroll, LV_ALIGN_TOP_MID, 0, DSH_APPROVAL_CONTENT_Y);
    lv_obj_set_style_bg_opa(s_ap_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ap_scroll, 0, 0);
    lv_obj_set_style_radius(s_ap_scroll, 0, 0);
    lv_obj_set_style_pad_all(s_ap_scroll, 0, 0);
    lv_obj_set_scroll_dir(s_ap_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_ap_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_ap_scroll, LV_OBJ_FLAG_EVENT_BUBBLE |
                                        LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_flex_flow(s_ap_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_ap_scroll, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_ap_scroll, 4, 0);

    s_ap_tool = lv_label_create(s_ap_scroll);
    lv_obj_set_width(s_ap_tool, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_ap_tool, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_ap_tool, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(s_ap_tool, ui_font_18(), 0);

    s_ap_text = lv_label_create(s_ap_scroll);
    lv_obj_set_width(s_ap_text, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_ap_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_ap_text, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_ap_text, ui_font_18(), 0);

    s_ap_reason = lv_label_create(s_ap_scroll);
    lv_obj_set_width(s_ap_reason, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_ap_reason, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_ap_reason, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(s_ap_reason, ui_font_18(), 0);

    s_ap_cwd = lv_label_create(s_ap_scroll);
    lv_obj_set_width(s_ap_cwd, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_ap_cwd, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_ap_cwd, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_font(s_ap_cwd, ui_font_18(), 0);

    s_ap_allow_btn = lv_button_create(s_ap_card);
    lv_obj_set_size(s_ap_allow_btn, DSH_APPROVAL_BTN_W, DSH_APPROVAL_BTN_H);
    lv_obj_align(s_ap_allow_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_ap_allow_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_ap_allow_btn, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_ap_allow_btn, 0, 0);
    ui_apply_pressed_style(s_ap_allow_btn);
    lv_obj_remove_flag(s_ap_allow_btn, LV_OBJ_FLAG_EVENT_BUBBLE |
                                         LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_ap_allow_btn, approval_clicked_cb,
                        LV_EVENT_CLICKED,
                        (void *)(uintptr_t)UI_DSH_ACTION_ALLOW);
    lv_obj_t *allow_label = lv_label_create(s_ap_allow_btn);
    lv_label_set_text(allow_label, "允许本次");
    lv_obj_center(allow_label);

    s_ap_deny_btn = lv_button_create(s_ap_card);
    lv_obj_set_size(s_ap_deny_btn, DSH_APPROVAL_BTN_W, DSH_APPROVAL_BTN_H);
    lv_obj_align(s_ap_deny_btn, LV_ALIGN_BOTTOM_LEFT,
                 DSH_APPROVAL_BTN2_X, 0);
    lv_obj_set_style_bg_color(s_ap_deny_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_ap_deny_btn, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_ap_deny_btn, 0, 0);
    ui_apply_pressed_style(s_ap_deny_btn);
    lv_obj_remove_flag(s_ap_deny_btn, LV_OBJ_FLAG_EVENT_BUBBLE |
                                        LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_ap_deny_btn, approval_clicked_cb,
                        LV_EVENT_CLICKED,
                        (void *)(uintptr_t)UI_DSH_ACTION_DENY);
    lv_obj_t *deny_label = lv_label_create(s_ap_deny_btn);
    lv_label_set_text(deny_label, "拒绝");
    lv_obj_center(deny_label);
}

/* ============================ 配对确认弹窗 ============================ */

static void pair_clicked_cb(lv_event_t *event)
{
    if (s_pair_busy) return;
    const ui_dsh_action_t action =
        (ui_dsh_action_t)(uintptr_t)lv_event_get_user_data(event);
    s_pair_busy = true;
    if (s_pair_accept_btn)
        lv_obj_add_state(s_pair_accept_btn, LV_STATE_DISABLED);
    if (s_pair_deny_btn)
        lv_obj_add_state(s_pair_deny_btn, LV_STATE_DISABLED);
    if (s_action_cb) s_action_cb(action);
}

static void create_pair_dialog(void)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    s_pair_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_pair_overlay);
    lv_obj_set_size(s_pair_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_style_bg_color(s_pair_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_pair_overlay, LV_OPA_60, 0);
    lv_obj_add_flag(s_pair_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_pair_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                         LV_OBJ_FLAG_EVENT_BUBBLE |
                                         LV_OBJ_FLAG_GESTURE_BUBBLE);

    s_pair_card = lv_obj_create(s_pair_overlay);
    lv_obj_set_size(s_pair_card, DSH_APPROVAL_CARD_W, 204);
    lv_obj_align(s_pair_card, LV_ALIGN_BOTTOM_MID, 0, -DSH_APPROVAL_BOTTOM);
    lv_obj_remove_flag(s_pair_card, LV_OBJ_FLAG_SCROLLABLE |
                                      LV_OBJ_FLAG_EVENT_BUBBLE |
                                      LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s_pair_card, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_pair_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_pair_card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s_pair_card, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_pair_card, 1, 0);
    lv_obj_set_style_radius(s_pair_card, 18, 0);
    lv_obj_set_style_pad_all(s_pair_card, 12, 0);
    lv_obj_set_style_text_color(s_pair_card, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_pair_card, ui_font_18(), 0);

    lv_obj_t *title = lv_label_create(s_pair_card);
    lv_label_set_text(title, "配对请求");
    lv_obj_set_width(title, DSH_APPROVAL_CONTENT_W);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);

    s_pair_pc = lv_label_create(s_pair_card);
    lv_obj_set_width(s_pair_pc, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_pair_pc, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_pair_pc, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_pair_pc, UI_COLOR_TEXT, 0);
    lv_obj_align(s_pair_pc, LV_ALIGN_TOP_MID, 0, 44);

    s_pair_ip = lv_label_create(s_pair_card);
    lv_obj_set_width(s_pair_ip, DSH_APPROVAL_CONTENT_W);
    lv_label_set_long_mode(s_pair_ip, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_pair_ip, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_pair_ip, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_align(s_pair_ip, LV_ALIGN_TOP_MID, 0, 78);

    s_pair_accept_btn = lv_button_create(s_pair_card);
    lv_obj_set_size(s_pair_accept_btn, DSH_APPROVAL_BTN_W,
                    DSH_APPROVAL_BTN_H);
    lv_obj_align(s_pair_accept_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_pair_accept_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_pair_accept_btn, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_pair_accept_btn, 0, 0);
    ui_apply_pressed_style(s_pair_accept_btn);
    lv_obj_remove_flag(s_pair_accept_btn, LV_OBJ_FLAG_EVENT_BUBBLE |
                                             LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_pair_accept_btn, pair_clicked_cb,
                        LV_EVENT_CLICKED,
                        (void *)(uintptr_t)UI_DSH_ACTION_PAIR_ACCEPT);
    lv_obj_t *accept_label = lv_label_create(s_pair_accept_btn);
    lv_label_set_text(accept_label, "同意");
    lv_obj_center(accept_label);

    s_pair_deny_btn = lv_button_create(s_pair_card);
    lv_obj_set_size(s_pair_deny_btn, DSH_APPROVAL_BTN_W,
                    DSH_APPROVAL_BTN_H);
    lv_obj_align(s_pair_deny_btn, LV_ALIGN_BOTTOM_LEFT,
                 DSH_APPROVAL_BTN2_X, 0);
    lv_obj_set_style_bg_color(s_pair_deny_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_pair_deny_btn, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_pair_deny_btn, 0, 0);
    ui_apply_pressed_style(s_pair_deny_btn);
    lv_obj_remove_flag(s_pair_deny_btn, LV_OBJ_FLAG_EVENT_BUBBLE |
                                           LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_pair_deny_btn, pair_clicked_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)UI_DSH_ACTION_PAIR_DENY);
    lv_obj_t *deny_label = lv_label_create(s_pair_deny_btn);
    lv_label_set_text(deny_label, "拒绝");
    lv_obj_center(deny_label);
}

/* ============================ 设备选项问答弹窗 ============================ */

static void question_option_apply_style(size_t qi, size_t oi, bool selected)
{
    if (qi >= UI_DSH_QUESTION_MAX_QUESTIONS ||
        oi >= UI_DSH_QUESTION_MAX_OPTIONS)
        return;
    lv_obj_t *row = s_q_opt_rows[qi][oi];
    if (!row) return;
    lv_obj_set_style_bg_color(row, selected ? lv_color_white()
                                            : UI_COLOR_CONTROL_BG, 0);
    uint32_t n = lv_obj_get_child_count(row);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t *child = lv_obj_get_child(row, (int32_t)i);
        if (!child) continue;
        lv_color_t color;
        if (selected)
            color = (i == 0) ? UI_COLOR_ON_ACCENT : UI_COLOR_READING_INK;
        else
            color = (i == 0) ? UI_COLOR_TEXT : UI_COLOR_TEXT_SECONDARY;
        lv_obj_set_style_text_color(child, color, 0);
    }
}

static void question_option_clicked_cb(lv_event_t *event)
{
    if (s_q_busy) return;
    uintptr_t code = (uintptr_t)lv_event_get_user_data(event);
    size_t qi = (size_t)(code >> 8);
    size_t oi = (size_t)(code & 0xFFU);
    if (qi >= s_q_count || oi >= s_q_opt_count[qi]) return;
    uint16_t bit = (uint16_t)(1U << oi);
    if (s_q_multi[qi]) {
        s_q_masks[qi] ^= bit;
    } else {
        /* 再点已选项可取消选择，从而显式跳过该问题。 */
        s_q_masks[qi] = (s_q_masks[qi] == bit) ? 0U : bit;
    }
    for (size_t i = 0; i < s_q_opt_count[qi]; ++i)
        question_option_apply_style(qi, i, (s_q_masks[qi] & (1U << i)) != 0U);
}

static void question_submit_clicked_cb(lv_event_t *event)
{
    (void)event;
    if (s_q_busy || s_q_count == 0U || !s_q_prompt_id[0]) return;
    s_q_busy = true;
    if (s_q_submit) lv_obj_add_state(s_q_submit, LV_STATE_DISABLED);
    if (s_q_answer_cb) {
        s_q_answer_cb(s_q_prompt_id, s_q_masks, s_q_count);
    } else {
        s_q_busy = false;
        if (s_q_submit) lv_obj_remove_state(s_q_submit, LV_STATE_DISABLED);
    }
}

static lv_obj_t *question_add_label(lv_obj_t *parent, int32_t width,
                                    const char *text, lv_color_t color)
{
    if (!parent || !text || !text[0]) return NULL;
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_width(lbl, width);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(lbl, ui_font_18(), 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_label_set_text(lbl, text);
    return lbl;
}

static void create_question_dialog(void)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    s_q_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_q_overlay);
    lv_obj_set_size(s_q_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_style_bg_color(s_q_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_q_overlay, LV_OPA_60, 0);
    lv_obj_add_flag(s_q_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_q_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);

    s_q_card = lv_obj_create(s_q_overlay);
    lv_obj_set_size(s_q_card, DSH_Q_CARD_W, DSH_Q_CARD_H);
    lv_obj_align(s_q_card, LV_ALIGN_BOTTOM_MID, 0, -DSH_Q_CARD_BOTTOM);
    lv_obj_remove_flag(s_q_card, LV_OBJ_FLAG_SCROLLABLE |
                                     LV_OBJ_FLAG_EVENT_BUBBLE |
                                     LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s_q_card, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_q_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_q_card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s_q_card, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_q_card, 1, 0);
    lv_obj_set_style_radius(s_q_card, 18, 0);
    lv_obj_set_style_pad_all(s_q_card, 12, 0);
    lv_obj_set_style_text_color(s_q_card, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_q_card, ui_font_18(), 0);

    lv_obj_t *title = lv_label_create(s_q_card);
    lv_label_set_text(title, "请回答问题");
    lv_obj_set_width(title, DSH_Q_CONTENT_W);
    lv_obj_set_height(title, 24);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, ui_font_18(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *hint = lv_label_create(s_q_card);
    lv_label_set_text(hint, "未选择的问题视为跳过");
    lv_obj_set_width(hint, DSH_Q_CONTENT_W);
    lv_obj_set_height(hint, 22);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_font(hint, ui_font_18(), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 26);

    /* 问题和选项可能很多：内容区固定高度、内部纵向滚动，卡片本身保持
     * 较高的 424x400 桌面弹窗样式；布局/配色沿用审批/关机弹窗。 */
    s_q_scroll = lv_obj_create(s_q_card);
    lv_obj_set_size(s_q_scroll, DSH_Q_CONTENT_W, DSH_Q_SCROLL_H);
    lv_obj_align(s_q_scroll, LV_ALIGN_TOP_MID, 0, DSH_Q_SCROLL_Y);
    lv_obj_set_style_bg_opa(s_q_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_q_scroll, 0, 0);
    lv_obj_set_style_radius(s_q_scroll, 0, 0);
    lv_obj_set_style_pad_top(s_q_scroll, 2, 0);
    lv_obj_set_style_pad_bottom(s_q_scroll, 4, 0);
    lv_obj_set_style_pad_left(s_q_scroll, 0, 0);
    lv_obj_set_style_pad_right(s_q_scroll, 8, 0);
    lv_obj_set_style_width(s_q_scroll, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_q_scroll, UI_COLOR_TEXT_MUTED,
                              LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_q_scroll, LV_OPA_60, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_q_scroll, 2, LV_PART_SCROLLBAR);
    lv_obj_set_scroll_dir(s_q_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_q_scroll, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_remove_flag(s_q_scroll, LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                                       LV_OBJ_FLAG_SCROLL_CHAIN_HOR |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_flex_flow(s_q_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_q_scroll, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_q_scroll, 12, 0);

    s_q_submit = lv_button_create(s_q_card);
    lv_obj_set_size(s_q_submit, DSH_Q_CONTENT_W, DSH_Q_BTN_H);
    lv_obj_align(s_q_submit, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_q_submit, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_q_submit, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_q_submit, UI_COLOR_TEXT_MUTED,
                              LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(s_q_submit, LV_OPA_COVER, LV_STATE_DISABLED);
    lv_obj_set_style_radius(s_q_submit, 12, 0);
    lv_obj_set_style_shadow_width(s_q_submit, 0, 0);
    ui_apply_pressed_style(s_q_submit);
    lv_obj_remove_flag(s_q_submit, LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_q_submit, question_submit_clicked_cb,
                        LV_EVENT_CLICKED, NULL);
    lv_obj_t *submit_label = lv_label_create(s_q_submit);
    lv_label_set_text(submit_label, "提交回答");
    lv_obj_set_style_text_color(submit_label, UI_COLOR_ON_ACCENT, 0);
    lv_obj_set_style_text_font(submit_label, ui_font_18(), 0);
    lv_obj_center(submit_label);
}

void ui_dsh_monitor_set_question_answer_callback(
    ui_dsh_question_answer_cb_t cb)
{
    s_q_answer_cb = cb;
}

void ui_dsh_monitor_question_set_busy(bool busy)
{
    if (!s_q_overlay) return;
    s_q_busy = busy;
    if (!s_q_submit) return;
    if (busy) lv_obj_add_state(s_q_submit, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_q_submit, LV_STATE_DISABLED);
}

void ui_dsh_monitor_show_question(const char *prompt_id,
                                  const ui_dsh_question_t *questions,
                                  size_t question_count)
{
    if (!prompt_id || !prompt_id[0] || !questions || question_count == 0U) {
        ui_dsh_monitor_hide_question();
        return;
    }
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    if (!s_q_overlay) create_question_dialog();
    if (!s_q_overlay || !s_q_scroll) return;
    if (question_count > UI_DSH_QUESTION_MAX_QUESTIONS)
        question_count = UI_DSH_QUESTION_MAX_QUESTIONS;

    snprintf(s_q_prompt_id, sizeof(s_q_prompt_id), "%s", prompt_id);
    s_q_count = 0;
    s_q_busy = false;
    memset(s_q_opt_rows, 0, sizeof(s_q_opt_rows));
    memset(s_q_masks, 0, sizeof(s_q_masks));
    memset(s_q_multi, 0, sizeof(s_q_multi));
    memset(s_q_opt_count, 0, sizeof(s_q_opt_count));
    lv_obj_clean(s_q_scroll);

    for (size_t qi = 0; qi < question_count; ++qi) {
        const ui_dsh_question_t *src = &questions[qi];
        size_t oc = src->option_count;
        if (oc > UI_DSH_QUESTION_MAX_OPTIONS)
            oc = UI_DSH_QUESTION_MAX_OPTIONS;
        s_q_multi[qi] = src->multi_select ? 1U : 0U;
        s_q_opt_count[qi] = (uint8_t)oc;

        lv_obj_t *block = lv_obj_create(s_q_scroll);
        lv_obj_remove_style_all(block);
        lv_obj_set_width(block, DSH_Q_BLOCK_W);
        lv_obj_set_height(block, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(block, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(block, 0, 0);
        lv_obj_set_style_radius(block, 0, 0);
        lv_obj_set_style_pad_all(block, 0, 0);
        lv_obj_set_style_pad_row(block, 4, 0);
        lv_obj_remove_flag(block, LV_OBJ_FLAG_CLICKABLE |
                                      LV_OBJ_FLAG_SCROLLABLE |
                                      LV_OBJ_FLAG_EVENT_BUBBLE |
                                      LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_set_flex_flow(block, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(block, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

        question_add_label(block, DSH_Q_BLOCK_W, src->header,
                           UI_COLOR_TEXT_SECONDARY);
        question_add_label(block, DSH_Q_BLOCK_W,
                           (src->question && src->question[0])
                               ? src->question : "", UI_COLOR_TEXT);
        question_add_label(block, DSH_Q_BLOCK_W, src->detail,
                           UI_COLOR_TEXT_SECONDARY);
        if (src->multi_select)
            question_add_label(block, DSH_Q_BLOCK_W, "可多选",
                               UI_COLOR_TEXT_MUTED);

        for (size_t oi = 0; oi < oc; ++oi) {
            const ui_dsh_option_t *opt = &src->options[oi];
            lv_obj_t *row = lv_obj_create(block);
            lv_obj_remove_style_all(row);
            lv_obj_set_width(row, DSH_Q_BLOCK_W);
            lv_obj_set_height(row, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_color(row, UI_COLOR_CONTROL_BG, 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(row, 10, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_pad_left(row, 10, 0);
            lv_obj_set_style_pad_right(row, 10, 0);
            lv_obj_set_style_pad_top(row, 8, 0);
            lv_obj_set_style_pad_bottom(row, 8, 0);
            lv_obj_set_style_pad_row(row, 2, 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                                  LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE |
                                      LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            ui_apply_pressed_style(row);
            lv_obj_add_event_cb(row, question_option_clicked_cb,
                                LV_EVENT_CLICKED,
                                (void *)(uintptr_t)((qi << 8) | oi));
            question_add_label(row, DSH_Q_OPTION_TEXT_W,
                               opt && opt->label ? opt->label : "",
                               UI_COLOR_TEXT);
            if (opt && opt->description && opt->description[0]) {
                question_add_label(row, DSH_Q_OPTION_TEXT_W,
                                   opt->description,
                                   UI_COLOR_TEXT_SECONDARY);
            }
            s_q_opt_rows[qi][oi] = row;
        }
    }
    s_q_count = question_count;
    if (s_q_submit)
        lv_obj_remove_state(s_q_submit, LV_STATE_DISABLED);
    lv_obj_scroll_to_y(s_q_scroll, 0, LV_ANIM_OFF);
    lv_obj_remove_flag(s_q_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_q_overlay);
    /* 新的设备选项问答出现时播放与通知栏展开相同的一长一短震动。 */
    haptic_play(HAPTIC_EVENT_NOTIFY);
}

void ui_dsh_monitor_hide_question(void)
{
    if (!s_q_overlay) return;
    lv_obj_add_flag(s_q_overlay, LV_OBJ_FLAG_HIDDEN);
    s_q_busy = false;
    s_q_count = 0;
    s_q_prompt_id[0] = '\0';
    if (s_q_submit)
        lv_obj_remove_state(s_q_submit, LV_STATE_DISABLED);
}

bool ui_dsh_monitor_is_question_visible(void)
{
    return s_q_overlay &&
           !lv_obj_has_flag(s_q_overlay, LV_OBJ_FLAG_HIDDEN);
}

/* ============================ 对外接口 ============================ */

void ui_dsh_monitor_create(lv_obj_t *parent)
{
    s_page = lv_obj_create(parent);
    lv_obj_set_size(s_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_page, 0, 0);
    /* 与番茄钟/闹钟相同的背景方式：UI_COLOR_PAGE_BG_DARK 半透明覆盖在
     * ui_manager 的固定壁纸层上，透出壁纸；80% 遮罩比时钟页（70%）更深，
     * 保证监控文字对比度。不修改壁纸层，也不增加模糊/额外合成层。 */
    lv_obj_set_style_bg_color(s_page, UI_COLOR_PAGE_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_page, DSH_PAGE_BG_OPA, 0);
    lv_obj_set_style_border_width(s_page, 0, 0);
    lv_obj_set_style_radius(s_page, 0, 0);
    lv_obj_set_style_pad_all(s_page, 0, 0);
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);
    /* 保留事件冒泡：左右边缘模式栏/声光栏及状态栏下拉等全局手势仍由
     * 主屏幕手势回调处理（审批弹窗打开时另行拦截）。 */
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);

    /* ---- 顶部：当前会话标题 ---- */
    s_title = lv_label_create(s_page);
    lv_obj_set_width(s_title, DSH_TITLE_WIDTH);
    lv_obj_set_height(s_title, DSH_TITLE_HEIGHT);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_title, ui_font_18(), 0);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, DSH_TITLE_Y);
    lv_label_set_text(s_title, DSH_DEFAULT_TITLE);

    /* ---- 总体状态行：空转录居中，有内容时固定在标题下方。
     * 状态文本始终保持 400px 宽度并居中（与加入计时前一致）；右侧“用时：”
     * 标签作为独立层右对齐显示，不改变状态文本的宽度与水平位置。 ---- */
    s_status_row = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_status_row);
    lv_obj_set_size(s_status_row, DSH_STATUS_WIDTH, DSH_STATUS_HEIGHT);
    lv_obj_align(s_status_row, LV_ALIGN_TOP_MID, 0, DSH_STATUS_EMPTY_Y);
    lv_obj_remove_flag(s_status_row, LV_OBJ_FLAG_CLICKABLE |
                                          LV_OBJ_FLAG_SCROLLABLE |
                                          LV_OBJ_FLAG_EVENT_BUBBLE |
                                          LV_OBJ_FLAG_GESTURE_BUBBLE);

    s_status = lv_label_create(s_status_row);
    lv_obj_set_pos(s_status, 0, 0);
    lv_obj_set_width(s_status, DSH_STATUS_WIDTH);
    lv_obj_set_height(s_status, DSH_STATUS_HEIGHT);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_status, ui_font_18(), 0);
    lv_label_set_text(s_status, DSH_DEFAULT_STATUS);

    s_timer = lv_label_create(s_status_row);
    lv_obj_set_pos(s_timer, DSH_STATUS_TIMER_X, 0);
    lv_obj_set_size(s_timer, DSH_STATUS_TIMER_WIDTH, DSH_STATUS_HEIGHT);
    lv_label_set_long_mode(s_timer, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_timer, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_timer, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(s_timer, ui_font_18(), 0);
    lv_label_set_text(s_timer, "");
    lv_obj_add_flag(s_timer, LV_OBJ_FLAG_HIDDEN);
    s_timer_visible = false;
    s_timer_seconds = 0;

    /* ---- 中部：虚拟高度滚动容器（只承载滚动/滚动条） ---- */
    s_list = lv_obj_create(s_page);
    lv_obj_set_size(s_list, DSH_LIST_WIDTH, DSH_LIST_HEIGHT);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, DSH_LIST_Y);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_radius(s_list, 0, 0);
    lv_obj_set_style_pad_top(s_list, DSH_LIST_PAD_TOP, 0);
    lv_obj_set_style_pad_bottom(s_list, DSH_LIST_PAD_BOTTOM, 0);
    lv_obj_set_style_pad_left(s_list, 0, 0);
    lv_obj_set_style_pad_right(s_list, DSH_LIST_PAD_RIGHT, 0);
    lv_obj_set_style_width(s_list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_list, UI_COLOR_TEXT_MUTED,
                              LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_60, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_list, 2, LV_PART_SCROLLBAR);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);
    /* 滚动到端部时不把滚动链传给页面；事件仍冒泡到主屏幕，保留边缘手势。 */
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                                    LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_list, list_scroll_cb, LV_EVENT_SCROLL, NULL);

    /* 透明撑高对象：其高度 = 虚拟总行数 × 行距，让滚动条/惯性/边界正确。 */
    s_tray = lv_obj_create(s_list);
    lv_obj_remove_style_all(s_tray);
    lv_obj_set_size(s_tray, 1, 1);
    lv_obj_set_pos(s_tray, 0, 0);
    lv_obj_remove_flag(s_tray, LV_OBJ_FLAG_CLICKABLE |
                                    LV_OBJ_FLAG_SCROLLABLE |
                                    LV_OBJ_FLAG_EVENT_BUBBLE |
                                    LV_OBJ_FLAG_GESTURE_BUBBLE);

    /* 固定气泡背景层：位于文本行标签下方；圆角气泡对象按可见窗口复用，
     * 不随页内气泡数量创建/销毁 LVGL 对象。 */
    s_bubble_layer = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_bubble_layer);
    lv_obj_set_size(s_bubble_layer, DSH_ROW_WIDTH, DSH_ROWS_LAYER_H);
    lv_obj_align(s_bubble_layer, LV_ALIGN_TOP_LEFT, DSH_LIST_X, DSH_ROWS_LAYER_Y);
    lv_obj_remove_flag(s_bubble_layer, LV_OBJ_FLAG_CLICKABLE |
                                          LV_OBJ_FLAG_SCROLLABLE |
                                          LV_OBJ_FLAG_EVENT_BUBBLE |
                                          LV_OBJ_FLAG_GESTURE_BUBBLE);
    for (size_t i = 0; i < DSH_BUBBLE_MAX_VISIBLE; ++i) {
        lv_obj_t *bg = lv_obj_create(s_bubble_layer);
        lv_obj_remove_style_all(bg);
        lv_obj_set_size(bg, DSH_USER_BUBBLE_MIN_W, DSH_ROW_HEIGHT);
        lv_obj_set_style_bg_color(bg, UI_COLOR_CONTROL_BG, 0);
        lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bg, DSH_BUBBLE_RADIUS, 0);
        lv_obj_remove_flag(bg, LV_OBJ_FLAG_CLICKABLE |
                                  LV_OBJ_FLAG_SCROLLABLE |
                                  LV_OBJ_FLAG_EVENT_BUBBLE |
                                  LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
        s_bubble_bgs[i] = bg;
    }

    /* 固定 17 行标签层：位于滚动区上方、不接收触摸（触摸穿透到 s_list），
     * 仅通过刷新文本/偏移显示当前窗口。 */
    s_rows_layer = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_rows_layer);
    lv_obj_set_size(s_rows_layer, DSH_ROW_WIDTH, DSH_ROWS_LAYER_H);
    lv_obj_align(s_rows_layer, LV_ALIGN_TOP_LEFT, DSH_LIST_X, DSH_ROWS_LAYER_Y);
    lv_obj_remove_flag(s_rows_layer, LV_OBJ_FLAG_CLICKABLE |
                                         LV_OBJ_FLAG_SCROLLABLE |
                                         LV_OBJ_FLAG_EVENT_BUBBLE |
                                         LV_OBJ_FLAG_GESTURE_BUBBLE);
    for (size_t i = 0; i < DSH_VISIBLE_ROWS; ++i) {
        lv_obj_t *row = lv_label_create(s_rows_layer);
        lv_obj_set_size(row, DSH_ROW_WIDTH, DSH_ROW_HEIGHT);
        lv_label_set_long_mode(row, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_style_text_color(row, UI_COLOR_TEXT_SECONDARY, 0);
        lv_obj_set_style_text_font(row, ui_font_18(), 0);
        lv_obj_set_pos(row, 0, (int32_t)i * DSH_ROW_PITCH);
        lv_label_set_text(row, "");
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        s_rows[i] = row;
    }

    /* 滚动区内“正在加载...”占位：页面未到达时显示，不新建独立页面/弹窗。 */
    s_loading_label = lv_label_create(s_page);
    lv_obj_set_size(s_loading_label, DSH_ROW_WIDTH, DSH_ROW_HEIGHT);
    lv_obj_set_style_text_align(s_loading_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_loading_label, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(s_loading_label, ui_font_18(), 0);
    lv_obj_align(s_loading_label, LV_ALIGN_TOP_LEFT, DSH_LIST_X,
                 DSH_LIST_Y + DSH_LIST_HEIGHT / 2 - 11);
    lv_label_set_text(s_loading_label, "正在加载...");
    lv_obj_add_flag(s_loading_label, LV_OBJ_FLAG_HIDDEN);

    /* “有新内容”提示：阅读历史期间收到新页面时显示在滚动区内右上角；
     * 不接收触摸，不改变滚动位置。 */
    s_new_hint = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_new_hint);
    lv_obj_set_size(s_new_hint, 96, 28);
    lv_obj_align(s_new_hint, LV_ALIGN_TOP_RIGHT, -38, DSH_LIST_Y + 6);
    lv_obj_set_style_bg_color(s_new_hint, UI_COLOR_LIST_ROW_BG, 0);
    lv_obj_set_style_bg_opa(s_new_hint, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_new_hint, 8, 0);
    lv_obj_remove_flag(s_new_hint, LV_OBJ_FLAG_CLICKABLE |
                                      LV_OBJ_FLAG_SCROLLABLE |
                                      LV_OBJ_FLAG_EVENT_BUBBLE |
                                      LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_t *new_hint_label = lv_label_create(s_new_hint);
    lv_label_set_text(new_hint_label, "有新内容");
    lv_obj_set_style_text_color(new_hint_label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(new_hint_label, ui_font_18(), 0);
    lv_obj_center(new_hint_label);
    lv_obj_add_flag(s_new_hint, LV_OBJ_FLAG_HIDDEN);

    /* 固定两页 PSRAM 行缓冲：每页含虚拟行描述符、折行文本包和 128 个步骤
     * 快照；只在创建时一次分配，后续页面替换/步骤更新不动态申请。 */
    s_page_slots = lv_malloc(sizeof(ui_page_slot_t) * DSH_UI_MAX_PAGES);
    if (s_page_slots) {
        memset(s_page_slots, 0, sizeof(ui_page_slot_t) * DSH_UI_MAX_PAGES);
        for (size_t i = 0; i < DSH_UI_MAX_PAGES; ++i) {
            s_page_slots[i].page.lines = s_page_slots[i].lines;
            s_page_slots[i].page.pack = s_page_slots[i].pack;
            s_page_slots[i].page.steps = s_page_slots[i].steps;
            s_page_slots[i].page.bubbles = s_page_slots[i].bubbles;
            ui_page_reset_fields(&s_page_slots[i].page);
        }
    }
    s_tick_timer = lv_timer_create(tick_timer_cb, 200, NULL);

    /* ---- 语音输入模式（默认隐藏）：全屏点击关闭层 + 中心输入框 + 副键 ----
     * 子对象顺序刻意保持 overlay → input → back/send → 主按键，主按键始终
     * 位于最上层；输入框/副键在 onclick 展开后可直接接收触摸。 */
    s_voice_overlay = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_voice_overlay);
    lv_obj_set_size(s_voice_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_voice_overlay, 0, 0);
    lv_obj_add_flag(s_voice_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_voice_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_voice_overlay, voice_overlay_cb, LV_EVENT_CLICKED,
                        NULL);
    lv_obj_add_flag(s_voice_overlay, LV_OBJ_FLAG_HIDDEN);

    s_voice_input = lv_obj_create(s_page);
    lv_obj_set_size(s_voice_input, DSH_VOICE_INPUT_W, DSH_VOICE_INPUT_H);
    lv_obj_set_pos(s_voice_input, DSH_VOICE_INPUT_X,
                   (UI_VER_RES - DSH_VOICE_INPUT_H) / 2);
    lv_obj_add_flag(s_voice_input, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_voice_input, LV_OBJ_FLAG_SCROLLABLE |
                                     LV_OBJ_FLAG_EVENT_BUBBLE |
                                     LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s_voice_input, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_voice_input, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_voice_input, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s_voice_input, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_voice_input, 1, 0);
    lv_obj_set_style_radius(s_voice_input, DSH_VOICE_INPUT_RADIUS, 0);
    lv_obj_set_style_pad_all(s_voice_input, 0, 0);
    lv_obj_set_style_text_font(s_voice_input, ui_font_18(), 0);

    /* 输入区：只用于显示与滚动的 textarea（不绑定软键盘）。
     * - 默认空内容显示 placeholder“按住麦克风说话”，颜色为次要灰；
     * - 有文字时显示白色 18px 全字库，超出 96px 高度后可在框内纵向滚动；
     * - 内置 2px 闪烁竖线光标始终位于文字末尾，指示下一段识别的插入点；
     * - 关闭 cursor_click_pos，触摸拖动只滚动文本，不会误把光标点到中间
     *   导致后续追加/退格的语义与“末尾追加”不一致。 */
    s_voice_textarea = lv_textarea_create(s_voice_input);
    lv_obj_set_size(s_voice_textarea,
                    DSH_VOICE_INPUT_W - 2 * DSH_VOICE_INPUT_PAD,
                    DSH_VOICE_INPUT_TEXT_H);
    lv_obj_set_pos(s_voice_textarea, DSH_VOICE_INPUT_PAD,
                   DSH_VOICE_INPUT_PAD);
    lv_textarea_set_placeholder_text(s_voice_textarea, "按住麦克风说话");
    lv_textarea_set_cursor_click_pos(s_voice_textarea, false);
    lv_textarea_set_text_selection(s_voice_textarea, false);
    lv_obj_set_style_bg_opa(s_voice_textarea, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_voice_textarea, LV_OPA_TRANSP,
                            LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(s_voice_textarea, 0, 0);
    lv_obj_set_style_outline_width(s_voice_textarea, 0, 0);
    lv_obj_set_style_outline_width(s_voice_textarea, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_shadow_width(s_voice_textarea, 0, 0);
    lv_obj_set_style_radius(s_voice_textarea, 0, 0);
    lv_obj_set_style_pad_all(s_voice_textarea, 0, 0);
    lv_obj_set_style_text_font(s_voice_textarea, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_voice_textarea, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_voice_textarea, ui_font_18(),
                               LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_text_color(s_voice_textarea, UI_COLOR_TEXT_MUTED,
                                LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_scroll_dir(s_voice_textarea, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_voice_textarea, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_voice_textarea,
                       LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                       LV_OBJ_FLAG_SCROLL_CHAIN_HOR |
                       LV_OBJ_FLAG_EVENT_BUBBLE |
                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    voice_style_cursor(s_voice_textarea);
    lv_textarea_set_text(s_voice_textarea, "");

    s_voice_hint_label = lv_label_create(s_voice_input);
    lv_obj_set_pos(s_voice_hint_label, DSH_VOICE_INPUT_PAD,
                   DSH_VOICE_INPUT_HINT_Y);
    lv_obj_set_size(s_voice_hint_label,
                    DSH_VOICE_INPUT_W - 2 * DSH_VOICE_INPUT_PAD,
                    DSH_VOICE_INPUT_HINT_H);
    lv_label_set_long_mode(s_voice_hint_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_voice_hint_label, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_voice_hint_label,
                                UI_COLOR_TEXT_SECONDARY, 0);
    lv_label_set_text(s_voice_hint_label, "");
    lv_obj_remove_flag(s_voice_hint_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_voice_input, LV_OBJ_FLAG_HIDDEN);

    /* 退格键（左）/发送键（右）：64px 白色圆键，黑色图标/文字。 */
    s_voice_back_btn = lv_button_create(s_page);
    lv_obj_set_size(s_voice_back_btn, DSH_VOICE_AUX_SIZE,
                    DSH_VOICE_AUX_SIZE);
    lv_obj_set_pos(s_voice_back_btn, DSH_VOICE_BACK_X, DSH_VOICE_AUX_Y);
    lv_obj_set_style_bg_color(s_voice_back_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_voice_back_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_voice_back_btn, UI_COLOR_TEXT_SECONDARY,
                              LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_voice_back_btn, UI_COLOR_TEXT_MUTED,
                              LV_STATE_DISABLED);
    lv_obj_set_style_radius(s_voice_back_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(s_voice_back_btn, 0, 0);
    lv_obj_set_style_border_width(s_voice_back_btn, 0, 0);
    lv_obj_set_style_pad_all(s_voice_back_btn, 0, 0);
    lv_obj_remove_flag(s_voice_back_btn, LV_OBJ_FLAG_SCROLLABLE |
                                           LV_OBJ_FLAG_EVENT_BUBBLE |
                                           LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_voice_back_btn, voice_backspace_cb,
                        LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_label = lv_label_create(s_voice_back_btn);
    lv_label_set_text(back_label, LV_SYMBOL_BACKSPACE);
    lv_obj_set_style_text_color(back_label, lv_color_black(), 0);
    lv_obj_set_style_text_font(back_label, &lv_font_montserrat_22, 0);
    lv_obj_center(back_label);
    lv_obj_add_flag(s_voice_back_btn, LV_OBJ_FLAG_HIDDEN);

    s_voice_send_btn = lv_button_create(s_page);
    lv_obj_set_size(s_voice_send_btn, DSH_VOICE_AUX_SIZE,
                    DSH_VOICE_AUX_SIZE);
    lv_obj_set_pos(s_voice_send_btn, DSH_VOICE_SEND_X, DSH_VOICE_AUX_Y);
    lv_obj_set_style_bg_color(s_voice_send_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_voice_send_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_voice_send_btn, UI_COLOR_TEXT_SECONDARY,
                              LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_voice_send_btn, UI_COLOR_TEXT_MUTED,
                              LV_STATE_DISABLED);
    lv_obj_set_style_radius(s_voice_send_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(s_voice_send_btn, 0, 0);
    lv_obj_set_style_border_width(s_voice_send_btn, 0, 0);
    lv_obj_set_style_pad_all(s_voice_send_btn, 0, 0);
    lv_obj_remove_flag(s_voice_send_btn, LV_OBJ_FLAG_SCROLLABLE |
                                           LV_OBJ_FLAG_EVENT_BUBBLE |
                                           LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_voice_send_btn, voice_send_cb, LV_EVENT_CLICKED,
                        NULL);
    lv_obj_t *send_label = lv_label_create(s_voice_send_btn);
    lv_label_set_text(send_label, "发送");
    lv_obj_set_style_text_color(send_label, lv_color_black(), 0);
    lv_obj_set_style_text_font(send_label, ui_font_18(), 0);
    lv_obj_center(send_label);
    lv_obj_add_flag(s_voice_send_btn, LV_OBJ_FLAG_HIDDEN);

    /* ---- 右侧中部：圆形白底停止/麦克风主键（初始在屏幕右侧外） ---- */
    s_stop_btn = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_stop_btn);
    lv_obj_set_size(s_stop_btn, DSH_STOP_SIZE, DSH_STOP_SIZE);
    lv_obj_set_style_bg_color(s_stop_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_stop_btn, LV_OPA_COVER, 0);
    /* 按下反馈：白底变浅灰，内部黑色图标保持清晰可见。 */
    lv_obj_set_style_bg_color(s_stop_btn, UI_COLOR_TEXT_SECONDARY,
                              LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_stop_btn, UI_COLOR_TEXT_MUTED,
                              LV_STATE_DISABLED);
    lv_obj_set_style_radius(s_stop_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_stop_btn, 0, 0);
    lv_obj_set_style_pad_all(s_stop_btn, 0, 0);
    lv_obj_remove_flag(s_stop_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_stop_btn, LV_OBJ_FLAG_CLICKABLE);
    /* 自定义 lv_obj 按钮：纳入全局点击触觉反馈。 */
    ui_haptic_button_mark(s_stop_btn);
    /* 初始停在屏幕右边界外；显示/隐藏与模式切换由控制状态动画驱动。 */
    lv_obj_set_pos(s_stop_btn, DSH_STOP_HIDDEN_X, DSH_STOP_Y);
    lv_obj_add_event_cb(s_stop_btn, stop_clicked_cb, LV_EVENT_CLICKED, NULL);
    /* 语音输入模式中按住=开始录音、松开/滑出=结束录音。 */
    lv_obj_add_event_cb(s_stop_btn, stop_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_stop_btn, stop_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_stop_btn, stop_released_cb, LV_EVENT_PRESS_LOST,
                        NULL);

    s_stop_icon = lv_obj_create(s_stop_btn);
    lv_obj_remove_style_all(s_stop_icon);
    lv_obj_set_size(s_stop_icon, DSH_STOP_ICON_WIDTH,
                    DSH_STOP_ICON_HEIGHT);
    lv_obj_set_style_bg_color(s_stop_icon, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_stop_icon, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_stop_icon, DSH_STOP_ICON_RADIUS, 0);
    lv_obj_set_style_pad_all(s_stop_icon, 0, 0);
    lv_obj_remove_flag(s_stop_icon, LV_OBJ_FLAG_CLICKABLE |
                                        LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(s_stop_icon);

    s_mic_icon = voice_mic_icon_create(s_stop_btn);
    lv_obj_center(s_mic_icon);
    lv_obj_add_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *ui_dsh_monitor_get_page(void)
{
    return s_page;
}

void ui_dsh_monitor_on_mode_enter(void)
{
    /* 进入页面时恢复当前可见窗口的绘制；实际内容由 DSH 后端 reset 刷新。
     * 语音输入模式不跨模式保留：若上次离页前仍打开，直接收起并同步按钮。 */
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    refresh_visible_rows();
    btn_apply_controls(false);
}

void ui_dsh_monitor_on_mode_leave(void)
{
    /* 顶层模态弹窗不属于模式页子树，离开模式时必须显式隐藏，避免盖住
     * 下一个模式或锁屏。待审批退回桌面由后续后端在断线时处理。 */
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    ui_dsh_monitor_hide_approval();
    ui_dsh_monitor_hide_pair_request();
    ui_dsh_monitor_hide_question();
}

void ui_dsh_monitor_close_for_lock(void)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    ui_dsh_monitor_hide_approval();
    ui_dsh_monitor_hide_pair_request();
    ui_dsh_monitor_hide_question();
}

void ui_dsh_monitor_set_action_callback(ui_dsh_action_cb_t cb)
{
    s_action_cb = cb;
}

void ui_dsh_monitor_set_send_text_callback(ui_dsh_text_cb_t cb)
{
    s_text_cb = cb;
}

void ui_dsh_monitor_set_session_title(const char *title)
{
    if (!s_title) return;
    if (!title || title[0] == '\0') title = DSH_DEFAULT_TITLE;
    set_label_if_changed(s_title, title);
}

void ui_dsh_monitor_set_task_status(const char *status)
{
    if (!s_status) return;
    if (!status || status[0] == '\0') status = DSH_DEFAULT_STATUS;
    set_label_if_changed(s_status, status);
}

void ui_dsh_monitor_set_turn_timer(bool visible, uint32_t elapsed_seconds)
{
    if (!s_timer || !s_status) return;
    s_timer_seconds = elapsed_seconds;
    if (visible) {
        /* 以整秒传入，不显示小数；复用步骤计时的 MmSSs/HhMMm 格式。 */
        char dur[24];
        char text[48];
        uint64_t ms = (uint64_t)elapsed_seconds * 1000ULL;
        if (ms > UINT32_MAX) ms = UINT32_MAX;
        /* format_duration 对 <100ms 返回 "0.0s"；计时最小单位为秒，
         * 0 秒单独显示为 "0s"，其余整秒值复用同一 MmSSs/HhMMm 格式。 */
        if (elapsed_seconds == 0U)
            snprintf(dur, sizeof(dur), "%s", "0s");
        else
            format_duration((uint32_t)ms, dur, sizeof(dur));
        snprintf(text, sizeof(text), "用时：%s", dur);
        set_label_if_changed(s_timer, text);
        if (!s_timer_visible) {
            /* 状态文本宽度保持不变，始终在屏幕水平居中；计时标签仅叠加
             * 显示在右侧，不挤压或移动状态文本。 */
            lv_obj_remove_flag(s_timer, LV_OBJ_FLAG_HIDDEN);
            s_timer_visible = true;
        }
    } else if (s_timer_visible) {
        lv_obj_add_flag(s_timer, LV_OBJ_FLAG_HIDDEN);
        s_timer_visible = false;
    }
}

void ui_dsh_monitor_set_view_callback(ui_dsh_view_cb_t cb)
{
    s_view_cb = cb;
}

void ui_dsh_monitor_reset_turn(void)
{
    if (s_page_slots) {
        for (size_t i = 0; i < DSH_UI_MAX_PAGES; ++i)
            ui_page_reset_fields(&s_page_slots[i].page);
    }
    s_ui_page_count = 0;
    s_following_latest = true;
    s_new_hint_visible = false;
    s_last_req_page = -1;
    s_last_req_tick_ms = 0;
    if (s_list) {
        s_suppress_scroll = true;
        lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
        s_suppress_scroll = false;
    }
    update_layout_state();
    refresh_visible_rows();
}

void ui_dsh_monitor_set_view_info(uint32_t page_count, int32_t latest_page)
{
    if (page_count == 0U) {
        latest_page = -1;
    } else if (latest_page < 0 || (uint32_t)latest_page >= page_count) {
        latest_page = (int32_t)page_count - 1;
    }
    s_view_page_count = page_count;
    s_view_latest_page = latest_page;
    update_layout_state();
    if (s_list) lv_obj_update_layout(s_list);
    refresh_visible_rows();
    if (s_following_latest && page_count > 0U && latest_page >= 0 &&
        !find_page_by_index(latest_page)) {
        request_page_throttled(latest_page);
    }
}

void ui_dsh_monitor_set_new_content_hint(bool show)
{
    s_new_hint_visible = show;
    update_layout_state();
}

void ui_dsh_monitor_set_pages(const ui_dsh_page_view_t *pages, size_t count)
{
    if (!s_list || !s_page_slots) return;
    if (!pages) count = 0;
    if (count > DSH_UI_MAX_PAGES) count = DSH_UI_MAX_PAGES;

    ui_dsh_page_view_t sorted[DSH_UI_MAX_PAGES];
    for (size_t i = 0; i < count; ++i) sorted[i] = pages[i];
    if (count == 2 && sorted[0].page_index > sorted[1].page_index) {
        ui_dsh_page_view_t tmp = sorted[0];
        sorted[0] = sorted[1];
        sorted[1] = tmp;
    }

    /* 记录改动前的阅读锚点（页号 + 页内行 + 像素余量）；页面插入/淘汰时
     * 尽量让屏幕上的内容保持不动，避免跳到无关位置。 */
    bool had_pages = s_ui_page_count > 0U;
    int32_t old_scroll = lv_obj_get_scroll_y(s_list);
    if (old_scroll < 0) old_scroll = 0;
    int32_t anchor_page = -1;
    size_t anchor_line = 0;
    int32_t anchor_frac = 0;
    if (had_pages && ui_total_lines() > 0U) {
        size_t gline = (size_t)(old_scroll / DSH_ROW_PITCH);
        size_t before = 0;
        bool found = false;
        for (size_t i = 0; i < s_ui_page_count; ++i) {
            ui_page_t *pg = s_ui_pages[i];
            if (!pg) continue;
            if (gline < before + pg->line_count) {
                anchor_page = pg->page_index;
                anchor_line = gline - before;
                anchor_frac = old_scroll % DSH_ROW_PITCH;
                found = true;
                break;
            }
            before += pg->line_count;
        }
        if (!found) {
            ui_page_t *last = s_ui_pages[s_ui_page_count - 1U];
            anchor_page = last->page_index;
            anchor_line = last->line_count > 0U ? last->line_count - 1U : 0U;
            anchor_frac = 0;
        }
    }

    /* 复用 page_index + revision 均未变化的页缓冲，其余槽位先释放再构建
     * 新页；接收中的页面不会列入这里，因此最多仍只保留两页完整内容。 */
    int view_slot[DSH_UI_MAX_PAGES] = {-1, -1};
    bool slot_used[DSH_UI_MAX_PAGES] = {false, false};
    for (size_t j = 0; j < count; ++j) {
        for (size_t i = 0; i < DSH_UI_MAX_PAGES; ++i) {
            ui_page_t *pg = &s_page_slots[i].page;
            if (pg->valid && pg->page_index == sorted[j].page_index &&
                pg->revision == sorted[j].revision) {
                view_slot[j] = (int)i;
                slot_used[i] = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < DSH_UI_MAX_PAGES; ++i) {
        if (!slot_used[i]) ui_page_reset_fields(&s_page_slots[i].page);
    }
    for (size_t j = 0; j < count; ++j) {
        if (view_slot[j] >= 0) continue;
        int free_slot = -1;
        for (size_t i = 0; i < DSH_UI_MAX_PAGES; ++i) {
            if (!slot_used[i]) {
                free_slot = (int)i;
                break;
            }
        }
        if (free_slot < 0) break;
        slot_used[free_slot] = true;
        if (build_page_from_view(&s_page_slots[free_slot], &sorted[j]))
            view_slot[j] = free_slot;
        else
            ui_page_reset_fields(&s_page_slots[free_slot].page);
    }

    s_ui_page_count = 0;
    for (size_t j = 0; j < count; ++j) {
        if (view_slot[j] >= 0)
            s_ui_pages[s_ui_page_count++] = &s_page_slots[view_slot[j]].page;
    }

    update_layout_state();
    lv_obj_update_layout(s_list);
    bool has_pages = s_ui_page_count > 0U;

    if (s_following_latest && s_view_page_count > 0U) {
        ui_page_t *latest = find_page_by_index(s_view_latest_page);
        if (latest) {
            /* 步骤页跟随到底部最新步骤；最终回答页停在页开头，避免只看
             * 到长答案末尾。 */
            int32_t target = latest->has_answer
                ? (int32_t)(page_start_lines(latest) * DSH_ROW_PITCH)
                : LV_COORD_MAX;
            scroll_to_y_programmatic(target);
        } else if (!has_pages) {
            scroll_to_y_programmatic(0);
        } else {
            scroll_to_y_programmatic(old_scroll);
        }
    } else if (has_pages && anchor_page >= 0) {
        ui_page_t *ap = find_page_by_index(anchor_page);
        if (ap) {
            size_t line = anchor_line;
            if (ap->line_count == 0U) line = 0U;
            else if (line >= ap->line_count) line = ap->line_count - 1U;
            int32_t target = (int32_t)((page_start_lines(ap) + line) *
                                       DSH_ROW_PITCH) + anchor_frac;
            scroll_to_y_programmatic(target);
        } else if (has_pages) {
            /* 原阅读页已被淘汰：退回页号最接近的已加载页开头。 */
            ui_page_t *pick = s_ui_pages[0];
            int32_t pick_diff = pick->page_index >= anchor_page
                                    ? pick->page_index - anchor_page
                                    : anchor_page - pick->page_index;
            for (size_t i = 1; i < s_ui_page_count; ++i) {
                ui_page_t *cand = s_ui_pages[i];
                int32_t diff = cand->page_index >= anchor_page
                                   ? cand->page_index - anchor_page
                                   : anchor_page - cand->page_index;
                if (diff < pick_diff) {
                    pick = cand;
                    pick_diff = diff;
                }
            }
            scroll_to_y_programmatic(
                (int32_t)(page_start_lines(pick) * DSH_ROW_PITCH));
        } else {
            scroll_to_y_programmatic(0);
        }
    } else {
        scroll_to_y_programmatic(0);
    }
    refresh_visible_rows();

    /* 跟随最新页且当前只加载了最新页时，预取上一页，方便直接向上滚动；
     * 后端会保留相邻页并用第二个槽位装载。 */
    if (s_following_latest && s_ui_page_count == 1U &&
        s_view_latest_page >= 0 &&
        s_ui_pages[0]->page_index == s_view_latest_page &&
        s_ui_pages[0]->page_index > 0) {
        request_page_throttled(s_ui_pages[0]->page_index - 1);
    }
}

/* 步骤摘要行增删后，同步调整位于其后方的用户气泡起始行号。 */
static void page_lines_inserted(ui_page_t *pg, size_t pos)
{
    if (!pg) return;
    for (size_t i = 0; i < pg->bubble_count; ++i) {
        if (pg->bubbles[i].line_count > 0 &&
            pg->bubbles[i].start_line >= pos)
            pg->bubbles[i].start_line++;
    }
}

static void page_line_removed(ui_page_t *pg, size_t pos)
{
    if (!pg) return;
    for (size_t i = 0; i < pg->bubble_count; ++i) {
        if (pg->bubbles[i].line_count > 0 &&
            pg->bubbles[i].start_line > pos)
            pg->bubbles[i].start_line--;
    }
}

void ui_dsh_monitor_upsert_step(const ui_dsh_step_view_t *sv)
{
    if (!sv || !sv->id || !sv->id[0] || !s_page_slots || !s_list) return;
    ui_page_t *pg = find_page_by_index(sv->page);
    if (!pg) return;
    uint8_t new_state = (uint8_t)sv->state;
    if (new_state > UI_DSH_STEP_CANCELLED) new_state = UI_DSH_STEP_CANCELLED;
    const char *label = sv->label ? sv->label : "";
    const char *detail = sv->detail ? sv->detail : "";

    int32_t idx = -1;
    for (size_t i = 0; i < pg->step_count; ++i) {
        if (strcmp(pg->steps[i].id, sv->id) == 0) {
            idx = (int32_t)i;
            break;
        }
    }
    int32_t old_scroll = lv_obj_get_scroll_y(s_list);
    if (old_scroll < 0) old_scroll = 0;

    if (idx >= 0) {
        ui_step_snap_t *st = &pg->steps[idx];
        bool old_has = st->detail[0] != '\0';
        bool new_has = detail[0] != '\0';
        int32_t step_line = -1;
        for (size_t i = 0; i < pg->line_count; ++i) {
            if (pg->lines[i].type == UI_LINE_STEP &&
                pg->lines[i].ref == (uint16_t)idx) {
                step_line = (int32_t)i;
                break;
            }
        }
        snprintf(st->label, sizeof(st->label), "%s", label);
        st->state = new_state;
        st->has_diff = sv->has_diff;
        st->diff_added = sv->diff_added;
        st->diff_removed = sv->diff_removed;
        st->duration_ms = sv->duration_ms;
        st->tick_ms = lv_tick_get();
        bool layout_changed = false;
        if (old_has && !new_has) {
            st->detail[0] = '\0';
            if (step_line >= 0 &&
                (size_t)step_line + 1U < pg->line_count &&
                pg->lines[step_line + 1].type == UI_LINE_STEP_DETAIL &&
                pg->lines[step_line + 1].ref == (uint16_t)idx) {
                size_t pos = (size_t)step_line + 1U;
                if (pos + 1U < pg->line_count) {
                    memmove(&pg->lines[pos], &pg->lines[pos + 1U],
                            (pg->line_count - pos - 1U) * sizeof(pg->lines[0]));
                }
                pg->line_count--;
                page_line_removed(pg, pos);
                layout_changed = true;
            }
        } else if (!old_has && new_has) {
            if (step_line >= 0 &&
                pg->line_count < DSH_UI_PAGE_MAX_LINES) {
                snprintf(st->detail, sizeof(st->detail), "%s", detail);
                size_t pos = (size_t)step_line + 1U;
                if (pos < pg->line_count) {
                    memmove(&pg->lines[pos + 1U], &pg->lines[pos],
                            (pg->line_count - pos) * sizeof(pg->lines[0]));
                }
                pg->lines[pos].type = UI_LINE_STEP_DETAIL;
                pg->lines[pos].ref = (uint16_t)idx;
                pg->lines[pos].role = 0;
                pg->lines[pos].bubble = 0xFF;
                pg->lines[pos].pad = 0;
                pg->line_count++;
                page_lines_inserted(pg, pos);
                layout_changed = true;
            } else {
                st->detail[0] = '\0';
            }
        } else if (new_has) {
            snprintf(st->detail, sizeof(st->detail), "%s", detail);
        } else {
            st->detail[0] = '\0';
        }
        if (layout_changed) {
            update_layout_state();
            lv_obj_update_layout(s_list);
            if (s_following_latest &&
                find_page_by_index(s_view_latest_page) == pg)
                scroll_to_y_programmatic(LV_COORD_MAX);
            else
                scroll_to_y_programmatic(old_scroll);
        }
        refresh_visible_rows();
        return;
    }

    /* 新步骤追加到所属缓存页末尾（步骤首次出现顺序）。若当前页尾仍是
     * 用户消息气泡（页面先到、步骤后经 upsert 追加），先补一行间隔。 */
    if (pg->step_count >= DSH_UI_PAGE_MAX_STEPS) return;
    bool need_gap = false;
    if (pg->line_count > 0U) {
        const ui_line_t *last = &pg->lines[pg->line_count - 1U];
        if (last->type == UI_LINE_TEXT && last->bubble != 0xFF)
            need_gap = true;
    }
    size_t need = 1U + (detail[0] ? 1U : 0U) + (need_gap ? 1U : 0U);
    if (pg->line_count + need > DSH_UI_PAGE_MAX_LINES) return;
    if (need_gap && !page_push_spacer_line(pg)) return;
    ui_step_snap_t *st = &pg->steps[pg->step_count];
    memset(st, 0, sizeof(*st));
    snprintf(st->id, sizeof(st->id), "%s", sv->id);
    snprintf(st->label, sizeof(st->label), "%s", label);
    snprintf(st->detail, sizeof(st->detail), "%s", detail);
    st->state = new_state;
    st->has_diff = sv->has_diff;
    st->diff_added = sv->diff_added;
    st->diff_removed = sv->diff_removed;
    st->duration_ms = sv->duration_ms;
    st->tick_ms = lv_tick_get();
    uint16_t sidx = (uint16_t)pg->step_count;
    if (!page_push_line(pg, UI_LINE_STEP, sidx, 0, 0xFF)) return;
    if (st->detail[0] &&
        !page_push_line(pg, UI_LINE_STEP_DETAIL, sidx, 0, 0xFF)) {
        pg->line_count--;
        return;
    }
    pg->step_count++;

    update_layout_state();
    lv_obj_update_layout(s_list);
    if (s_following_latest && find_page_by_index(s_view_latest_page) == pg)
        scroll_to_y_programmatic(LV_COORD_MAX);
    else
        scroll_to_y_programmatic(old_scroll);
    refresh_visible_rows();
}

void ui_dsh_monitor_set_stop_enabled(bool enabled)
{
    if (!s_stop_btn) return;
    s_stop_enabled = enabled;
    /* 像素状态只对停止图标生效：空闲时同一对象显示话筒，不能被后端
     * set_stop_enabled(false) 禁用成灰色。 */
    btn_update_enabled();
}

void ui_dsh_monitor_set_stop_visible(bool visible)
{
    if (!s_stop_btn) return;
    if (s_voice_mode && visible) {
        /* 运行中点击/状态切换：先收起语音输入，再走话筒滑出→停止滑入。 */
        s_stop_visible = true;
        voice_close_internal(true, true);
        return;
    }
    s_stop_visible = visible;
    if (s_voice_mode) return;
    btn_apply_controls(true);
}

void ui_dsh_monitor_set_controls(bool stop_visible, bool mic_visible)
{
    if (!s_stop_btn) return;
    s_stop_visible = stop_visible;
    s_mic_visible = mic_visible;
    if (s_voice_mode) {
        bool mic_ok = s_mic_present && s_mic_visible && !s_stop_visible;
        if (!mic_ok) voice_close_internal(true, true);
        return;
    }
    btn_apply_controls(true);
}

void ui_dsh_monitor_set_microphone_present(bool present)
{
    s_mic_present = present;
    if (!present && (s_voice_mode || s_voice_closing))
        voice_close_internal(false, true);
    else if (!s_voice_mode)
        btn_apply_controls(true);
}

void ui_dsh_monitor_append_voice_text(const char *text)
{
    if (!s_voice_mode) return;
    voice_append_text_local(text);
}

void ui_dsh_monitor_set_voice_status(const char *status, bool error)
{
    if (!s_voice_mode) return;
    voice_set_status_local(status, error);
}

void ui_dsh_monitor_set_voice_busy(bool busy)
{
    if (!s_voice_mode) return;
    s_voice_busy = busy;
    voice_update_aux_enabled();
}

void ui_dsh_monitor_voice_sent(bool ok, const char *message)
{
    if (!s_voice_mode) {
        /* 发送成功后任务可能先启动/锁屏，语音模式已先被收起；此时迟到的
         * prompt_result 成功仍要清空草稿，避免已提交的文字之后重新出现。 */
        if (ok) {
            s_voice_sending = false;
            s_voice_busy = false;
            if (s_voice_text[0]) {
                s_voice_text[0] = '\0';
                voice_sync_textarea();
                voice_refresh_ui();
            }
        }
        return;
    }
    s_voice_sending = false;
    s_voice_busy = false;
    if (ok) {
        /* 只有发送成功才清空草稿；失败分支保留全部文字供用户修改/重试。 */
        s_voice_text[0] = '\0';
        voice_sync_textarea();
        voice_refresh_ui();
        voice_close_internal(true, false);
    } else {
        voice_set_status_local((message && message[0]) ? message
                                                       : "发送失败，请重试",
                               true);
    }
}

void ui_dsh_monitor_close_voice_mode(void)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
}

void ui_dsh_monitor_show_approval(const ui_dsh_approval_t *info)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    if (!s_ap_overlay) create_approval_dialog();
    if (!s_ap_overlay) return;

    const char *tool = info ? info->tool : NULL;
    const char *text = info ? info->text : NULL;
    const char *reason = info ? info->reason : NULL;
    const char *cwd = info ? info->cwd : NULL;
    set_optional_label(s_ap_tool, "工具：", tool);
    set_optional_label(s_ap_text, NULL, text);
    set_optional_label(s_ap_reason, "原因：", reason);
    set_optional_label(s_ap_cwd, "目录：", cwd);

    /* 新审批/重发时重新启用按钮并回到内容顶部。 */
    s_approval_busy = false;
    if (s_ap_allow_btn)
        lv_obj_remove_state(s_ap_allow_btn, LV_STATE_DISABLED);
    if (s_ap_deny_btn)
        lv_obj_remove_state(s_ap_deny_btn, LV_STATE_DISABLED);
    if (s_ap_scroll) lv_obj_scroll_to_y(s_ap_scroll, 0, LV_ANIM_OFF);

    lv_obj_remove_flag(s_ap_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_ap_overlay);
    /* 审批弹窗显示时播放与通知栏展开相同的一长一短震动。 */
    haptic_play(HAPTIC_EVENT_NOTIFY);
}

void ui_dsh_monitor_hide_approval(void)
{
    if (!s_ap_overlay) return;
    lv_obj_add_flag(s_ap_overlay, LV_OBJ_FLAG_HIDDEN);
    s_approval_busy = false;
    if (s_ap_allow_btn)
        lv_obj_remove_state(s_ap_allow_btn, LV_STATE_DISABLED);
    if (s_ap_deny_btn)
        lv_obj_remove_state(s_ap_deny_btn, LV_STATE_DISABLED);
}

bool ui_dsh_monitor_is_approval_visible(void)
{
    return s_ap_overlay && !lv_obj_has_flag(s_ap_overlay, LV_OBJ_FLAG_HIDDEN);
}

void ui_dsh_monitor_show_pair_request(const char *pc_name,
                                      const char *peer_ip)
{
    if (s_voice_mode || s_voice_closing) voice_close_internal(false, true);
    if (!s_pair_overlay) create_pair_dialog();
    if (!s_pair_overlay) return;
    if (s_pair_pc)
        lv_label_set_text_fmt(s_pair_pc, "电脑：%s",
                              (pc_name && pc_name[0]) ? pc_name : "(未知)");
    if (s_pair_ip)
        lv_label_set_text_fmt(s_pair_ip, "IP：%s",
                              (peer_ip && peer_ip[0]) ? peer_ip : "(未知)");
    s_pair_busy = false;
    if (s_pair_accept_btn)
        lv_obj_remove_state(s_pair_accept_btn, LV_STATE_DISABLED);
    if (s_pair_deny_btn)
        lv_obj_remove_state(s_pair_deny_btn, LV_STATE_DISABLED);
    lv_obj_remove_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_pair_overlay);
}

void ui_dsh_monitor_hide_pair_request(void)
{
    if (!s_pair_overlay) return;
    lv_obj_add_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);
    s_pair_busy = false;
    if (s_pair_accept_btn)
        lv_obj_remove_state(s_pair_accept_btn, LV_STATE_DISABLED);
    if (s_pair_deny_btn)
        lv_obj_remove_state(s_pair_deny_btn, LV_STATE_DISABLED);
}

bool ui_dsh_monitor_is_pair_request_visible(void)
{
    return s_pair_overlay &&
           !lv_obj_has_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);
}
