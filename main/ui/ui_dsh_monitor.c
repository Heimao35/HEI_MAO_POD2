/**
 * @file ui_dsh_monitor.c
 * @brief “DSH 监控”模式页面实现（UI 层，不包含联网/协议逻辑）。
 *
 * 视觉与交互约定：
 * - 页面背景使用 UI_COLOR_PAGE_BG 不透明纯色，不绘制壁纸或模糊背景，
 *   避免在监控/审批场景引入额外的全屏合成开销；
 * - 顶部显示会话标题（18px 全字库，超长用省略号）；
 * - 中部为可上下滚动的逐行状态列表（18px 全字库，单行省略）：首行是
 *   当前总体状态，其后每个时间线项目一行，行数超过可视高度时可滑动；
 *   新项目到达且原本位于底部时自动跟随最新，用户上滑后保持当前位置；
 * - 底部中央是 84px 白色圆形停止键，内部为 28x22 黑色圆角矩形；
 * - 审批弹窗在首次显示时惰性创建于 lv_layer_top：全屏 60% 黑色遮罩 +
 *   底部 382px 宽深色圆角卡片，配色/圆角/边框/按键样式与关机、配网等
 *   弹窗一致。卡片贴近屏幕下沿，会覆盖停止键；弹窗打开时由
 *   ui_manager 拦截全局手势。
 *
 * 所有 setter/show/hide 接口由 DSH 后端在 LVGL 锁内调用；按钮回调
 * 运行在 LVGL 任务中，后端只应投递异步命令。
 */

#include "ui_dsh_monitor.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ui_fonts.h"

/* ============================ 页面布局参数 ============================ */

/* 顶部会话标题：位于状态栏（38px）下方，单行省略；宽度左右各留 30px。 */
#define DSH_TITLE_Y             (UI_STATUSBAR_HEIGHT + 14)
#define DSH_TITLE_WIDTH         400
#define DSH_TITLE_HEIGHT        26

/* 中部状态列表：位于标题下方、停止键上方，纵向滚动；每行单行省略。 */
#define DSH_LIST_Y              (UI_STATUSBAR_HEIGHT + 50)
#define DSH_LIST_WIDTH          400
#define DSH_LIST_HEIGHT         242
#define DSH_LIST_PAD_TOP        2
#define DSH_LIST_PAD_BOTTOM     4
#define DSH_LIST_PAD_RIGHT      8
#define DSH_ROW_WIDTH           (DSH_LIST_WIDTH - DSH_LIST_PAD_RIGHT)
#define DSH_ROW_HEIGHT          24
#define DSH_ROW_GAP             4
#define DSH_ROW_TEXT_MAX        512
#define DSH_MAX_ITEMS           40

/* 底部停止键：圆形白底 84px，底部留 34px；内部黑色圆角矩形 28x22。 */
#define DSH_STOP_SIZE           84
#define DSH_STOP_BOTTOM         34
#define DSH_STOP_ICON_WIDTH     28
#define DSH_STOP_ICON_HEIGHT    22
#define DSH_STOP_ICON_RADIUS    6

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

/* 默认占位文本：后端尚未发布状态/会话时显示，不伪造演示状态。 */
#define DSH_DEFAULT_TITLE       "未连接"
#define DSH_DEFAULT_STATUS      "等待连接"

/* ============================ 页面对象 ============================ */

static lv_obj_t *s_page;       /**< 全屏不透明模式页面 */
static lv_obj_t *s_title;      /**< 顶部会话标题 */
static lv_obj_t *s_status_list; /**< 中部纵向滚动状态列表 */
static lv_obj_t *s_status;     /**< 列表首行的当前总体状态 */
static lv_obj_t *s_stop_btn;   /**< 底部圆形停止键 */
static lv_obj_t *s_item_rows[DSH_MAX_ITEMS]; /**< 时间线逐行标签池 */
static size_t s_item_rows_created;           /**< 已惰性创建的标签数量 */
static bool s_list_has_items;                /**< 当前是否显示项目行 */
static char s_row_text_buf[DSH_ROW_TEXT_MAX + 1]; /**< 行格式化缓冲 */
static lv_obj_t *s_stop_icon;  /**< 停止键内的黑色圆角矩形 */
static bool s_stop_enabled = true; /**< 后端按 running+binding 启用停止键 */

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

/* ============================ 状态列表行 ============================ */

/* 按 UTF-8 完整字符追加，缓冲不足时在字符边界截断，避免半个汉字显示为乱码。 */
static void row_text_append(char *out, size_t cap, size_t *pos, const char *text)
{
    if (!out || !pos || cap == 0 || !text) return;
    while (*text && *pos + 1 < cap) {
        unsigned char c = (unsigned char)*text;
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        if (*pos + n >= cap) break;
        bool complete = true;
        for (size_t i = 1; i < n; ++i) {
            if (text[i] == '\0') {
                complete = false;
                break;
            }
        }
        if (!complete) break;
        memcpy(out + *pos, text, n);
        *pos += n;
        text += n;
    }
    out[*pos] = '\0';
}

/* 将协议时间线项目格式化为单行文本；具体状态/标题/正文拼接集中在此，
 * 顶层页面只负责逐行显示和滚动。 */
static void format_status_item(const ui_dsh_item_t *item, char *out,
                               size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!item) return;
    const char *kind = item->kind ? item->kind : "";
    const char *title = item->title ? item->title : "";
    const char *text = item->text ? item->text : "";
    const char *state = item->state ? item->state : "";
    const char *result = item->result ? item->result : "";
    bool is_command = strcmp(kind, "command") == 0;
    size_t pos = 0;

    const char *fallback = "状态";
    if (strcmp(kind, "user") == 0) fallback = "用户";
    else if (strcmp(kind, "assistant") == 0) fallback = "DSH";
    else if (is_command) fallback = "命令";
    else if (strcmp(kind, "notice") == 0) fallback = "提示";

    const char *state_label = NULL;
    if (is_command) {
        if (strcmp(state, "running") == 0) state_label = "运行中";
        else if (strcmp(state, "done") == 0) state_label = "已完成";
        else if (strcmp(state, "failed") == 0) state_label = "失败";
        else if (strcmp(state, "cancelled") == 0) state_label = "已取消";
    }
    if (state_label) {
        row_text_append(out, cap, &pos, state_label);
        row_text_append(out, cap, &pos, " ");
    }
    row_text_append(out, cap, &pos, title[0] ? title : fallback);
    if (text[0]) {
        row_text_append(out, cap, &pos, "：");
        row_text_append(out, cap, &pos, text);
    }
    if (is_command && strcmp(state, "failed") == 0 && result[0]) {
        row_text_append(out, cap, &pos, "  |  结果：");
        row_text_append(out, cap, &pos, result);
    }
}

/* 惰性创建一个列表行标签；未使用的行保持 HIDDEN，不参与 flex 排版。 */
static lv_obj_t *create_item_row(void)
{
    if (!s_status_list) return NULL;
    lv_obj_t *row = lv_label_create(s_status_list);
    if (!row) return NULL;
    lv_obj_set_width(row, DSH_ROW_WIDTH);
    lv_obj_set_height(row, DSH_ROW_HEIGHT);
    lv_label_set_long_mode(row, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(row, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(row, ui_font_18(), 0);
    lv_label_set_text(row, "");
    lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    return row;
}

/* ============================ 停止键 ============================ */

static void stop_clicked_cb(lv_event_t *event)
{
    (void)event;
    /* 仅 running 且有 binding 时后端才启用；禁用状态直接忽略点击。 */
    if (!s_stop_enabled) return;
    /* 只通知后端；后端负责发送 stop 并更新状态/禁用按钮。按钮本身在按下
     * 时由 LVGL PRESSED 状态提供浅灰反馈，并由全局输入钩子播放点击震动。 */
    if (s_action_cb) s_action_cb(UI_DSH_ACTION_STOP);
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

/* ============================ 对外接口 ============================ */

void ui_dsh_monitor_create(lv_obj_t *parent)
{
    s_page = lv_obj_create(parent);
    lv_obj_set_size(s_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_page, 0, 0);
    /* 深色不透明背景：不依赖 ui_manager 的壁纸层/透明混合。 */
    lv_obj_set_style_bg_color(s_page, UI_COLOR_PAGE_BG, 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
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

    /* ---- 中部：可上下滚动的逐行状态列表 ---- */
    s_status_list = lv_obj_create(s_page);
    lv_obj_set_size(s_status_list, DSH_LIST_WIDTH, DSH_LIST_HEIGHT);
    lv_obj_align(s_status_list, LV_ALIGN_TOP_MID, 0, DSH_LIST_Y);
    lv_obj_set_style_bg_opa(s_status_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_status_list, 0, 0);
    lv_obj_set_style_radius(s_status_list, 0, 0);
    lv_obj_set_style_pad_top(s_status_list, DSH_LIST_PAD_TOP, 0);
    lv_obj_set_style_pad_bottom(s_status_list, DSH_LIST_PAD_BOTTOM, 0);
    lv_obj_set_style_pad_left(s_status_list, 0, 0);
    lv_obj_set_style_pad_right(s_status_list, DSH_LIST_PAD_RIGHT, 0);
    lv_obj_set_style_pad_row(s_status_list, DSH_ROW_GAP, 0);
    /* 内容超过可视高度时显示右侧细滚动条，空闲时不占视觉注意力。 */
    lv_obj_set_style_width(s_status_list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_status_list, UI_COLOR_TEXT_MUTED,
                              LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_status_list, LV_OPA_60, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_status_list, 2, LV_PART_SCROLLBAR);
    lv_obj_set_scroll_dir(s_status_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_status_list, LV_SCROLLBAR_MODE_AUTO);
    /* 列表滚动到端部时不把滚动链传给不可滚动的页面；事件仍冒泡到主屏幕，
     * 保留左右边缘模式栏/声光栏等全局手势。 */
    lv_obj_remove_flag(s_status_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                                         LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_flag(s_status_list, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_flex_flow(s_status_list, LV_FLEX_FLOW_COLUMN);
    /* 没有项目行时总体状态在区域中央显示；有项目时改为顶部逐行列表。 */
    lv_obj_set_flex_align(s_status_list, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* 首行：当前总体状态（等待连接/正在停止/思考中/运行命令等）。 */
    s_status = lv_label_create(s_status_list);
    lv_obj_set_width(s_status, DSH_ROW_WIDTH);
    lv_obj_set_height(s_status, DSH_ROW_HEIGHT);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_status, ui_font_18(), 0);
    lv_label_set_text(s_status, DSH_DEFAULT_STATUS);

    /* ---- 底部中央：圆形白底停止键 + 黑色圆角矩形 ---- */
    s_stop_btn = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_stop_btn);
    lv_obj_set_size(s_stop_btn, DSH_STOP_SIZE, DSH_STOP_SIZE);
    lv_obj_set_style_bg_color(s_stop_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_stop_btn, LV_OPA_COVER, 0);
    /* 按下反馈：白底变浅灰，内部黑色圆角矩形保持清晰可见。 */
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
    lv_obj_align(s_stop_btn, LV_ALIGN_BOTTOM_MID, 0, -DSH_STOP_BOTTOM);
    lv_obj_add_event_cb(s_stop_btn, stop_clicked_cb, LV_EVENT_CLICKED, NULL);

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
}

lv_obj_t *ui_dsh_monitor_get_page(void)
{
    return s_page;
}

void ui_dsh_monitor_on_mode_enter(void)
{
    /* 本轮只做 UI：保留上次显示的标题/状态等待后端 reset 刷新。后续接入
     * DSH 后端时在这里发起连接/恢复；不在此处阻塞。 */
}

void ui_dsh_monitor_on_mode_leave(void)
{
    /* 顶层模态弹窗不属于模式页子树，离开模式时必须显式隐藏，避免盖住
     * 下一个模式或锁屏。待审批退回桌面由后续后端在断线时处理。 */
    ui_dsh_monitor_hide_approval();
    ui_dsh_monitor_hide_pair_request();
}

void ui_dsh_monitor_close_for_lock(void)
{
    ui_dsh_monitor_hide_approval();
    ui_dsh_monitor_hide_pair_request();
}

void ui_dsh_monitor_set_action_callback(ui_dsh_action_cb_t cb)
{
    s_action_cb = cb;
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

void ui_dsh_monitor_set_status_items(const ui_dsh_item_t *items, size_t count)
{
    if (!s_status_list || !s_status) return;
    if (!items) count = 0;
    if (count > DSH_MAX_ITEMS) count = DSH_MAX_ITEMS;

    /* 记录当前是否位于底部：新条目到达时只有原本在底部才自动跟随最新
     * 一行，用户上滑查看历史时保持原位置。上一次变更后已更新过布局，
     * 这里直接读取现有坐标，避免无变化的刷新也重复排版。 */
    const int32_t old_scroll_y = lv_obj_get_scroll_y(s_status_list);
    const bool was_at_bottom = lv_obj_get_scroll_bottom(s_status_list) <= 2;
    bool changed = false;

    for (size_t i = 0; i < count; ++i) {
        if (i >= s_item_rows_created) {
            lv_obj_t *row = create_item_row();
            if (!row) {
                count = i; /* 内存不足时只更新已创建的行 */
                break;
            }
            s_item_rows[s_item_rows_created++] = row;
        }
        lv_obj_t *row = s_item_rows[i];
        format_status_item(&items[i], s_row_text_buf, sizeof(s_row_text_buf));
        if (strcmp(lv_label_get_text(row), s_row_text_buf) != 0) {
            lv_label_set_text(row, s_row_text_buf);
            changed = true;
        }
        if (lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
            changed = true;
        }
    }
    for (size_t i = count; i < s_item_rows_created; ++i) {
        if (!lv_obj_has_flag(s_item_rows[i], LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(s_item_rows[i], LV_OBJ_FLAG_HIDDEN);
            changed = true;
        }
    }

    const bool has_items = count > 0;
    if (has_items != s_list_has_items) {
        s_list_has_items = has_items;
        /* 无项目时保持原有“总体状态居中”观感；有项目时改为左对齐列表。 */
        lv_obj_set_flex_align(s_status_list,
                              has_items ? LV_FLEX_ALIGN_START
                                        : LV_FLEX_ALIGN_CENTER,
                              has_items ? LV_FLEX_ALIGN_START
                                        : LV_FLEX_ALIGN_CENTER,
                              has_items ? LV_FLEX_ALIGN_START
                                        : LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_text_align(s_status,
                                    has_items ? LV_TEXT_ALIGN_LEFT
                                              : LV_TEXT_ALIGN_CENTER,
                                    0);
        changed = true;
    }
    if (!changed) return;

    lv_obj_update_layout(s_status_list);
    if (!has_items) {
        lv_obj_scroll_to_y(s_status_list, 0, LV_ANIM_OFF);
    } else if (was_at_bottom) {
        /* 跟随最新一行（时间线末尾）。 */
        lv_obj_scroll_to_view(s_item_rows[count - 1], LV_ANIM_OFF);
    } else {
        /* 已向上翻阅历史：保持原滚动位置，不因追加/更新而跳动。 */
        lv_obj_scroll_to_y(s_status_list, old_scroll_y, LV_ANIM_OFF);
    }
}

void ui_dsh_monitor_set_stop_enabled(bool enabled)
{
    if (!s_stop_btn) return;
    s_stop_enabled = enabled;
    if (enabled) lv_obj_remove_state(s_stop_btn, LV_STATE_DISABLED);
    else lv_obj_add_state(s_stop_btn, LV_STATE_DISABLED);
}

void ui_dsh_monitor_show_approval(const ui_dsh_approval_t *info)
{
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
