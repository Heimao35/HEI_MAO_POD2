/**
 * @file ui_dsh_monitor.c
 * @brief “DSH 监控”模式页面实现（UI 层，不包含联网/协议逻辑）。
 *
 * 视觉与交互约定：
 * - 页面背景使用 UI_COLOR_PAGE_BG 不透明纯色，不绘制壁纸或模糊背景，
 *   避免在监控/审批场景引入额外的全屏合成开销；
 * - 顶部显示会话标题（18px 全字库，超长用省略号）；
 * - 总体状态行：没有转录内容时居中显示等待/连接提示，有内容时固定在
 *   标题下方，显示当前总体状态（思考中/工具步骤名/正在停止/空闲等）；
 * - 中部滚动转录区：当前最新一轮的步骤行“状态 步骤名 耗时”，以及该轮
 *   完成后追加的最终回答纯文本（按设备宽度折行）。内部维护行缓冲，但
 *   只创建 11 个固定可见行标签；滚动/计时时仅刷新这个窗口，LVGL 对象
 *   数量固定。running 行用本地单调时钟每 200ms 刷新。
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
#include <stdio.h>
#include <string.h>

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

/* 中部转录滚动区：11 个固定可见行标签，每行 22px（与 18px 字库行高一致）；
 * 视口内容区高度 220px，可容纳 10 个完整行，第 11 行用于平滑滚动的部分行。 */
#define DSH_LIST_Y              104
#define DSH_LIST_X              ((UI_HOR_RES - DSH_LIST_WIDTH) / 2)
#define DSH_LIST_WIDTH          400
#define DSH_LIST_HEIGHT         226
#define DSH_LIST_PAD_TOP        3
#define DSH_LIST_PAD_BOTTOM     3
#define DSH_LIST_PAD_RIGHT      8
#define DSH_ROW_WIDTH           (DSH_LIST_WIDTH - DSH_LIST_PAD_RIGHT)
#define DSH_ROW_HEIGHT          22
#define DSH_ROW_PITCH           22
#define DSH_VISIBLE_ROWS        11
#define DSH_ROWS_LAYER_Y        (DSH_LIST_Y + DSH_LIST_PAD_TOP)
#define DSH_ROWS_LAYER_H        (DSH_LIST_HEIGHT - DSH_LIST_PAD_TOP - \
                                 DSH_LIST_PAD_BOTTOM)
#define DSH_MAX_STEPS           256
#define DSH_STEP_LABEL_MAX      48
#define DSH_FINAL_ANSWER_MAX    16384U
/* 折行后的最后回答：最坏每字节一个换行 → 16384 行 + 末尾一行。 */
#define DSH_ANS_MAX_LINES       (DSH_FINAL_ANSWER_MAX + 1U)
/* 打包缓冲：原文最多 16384 字节 + 每行一个 NUL（最坏 16385 行）。 */
#define DSH_ANS_PACK_MAX        (DSH_FINAL_ANSWER_MAX * 2U + 1U)
#define DSH_ROW_TEXT_MAX        512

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
static lv_obj_t *s_status;     /**< 总体状态行（空转录居中，有内容固定在顶部） */
static lv_obj_t *s_list;       /**< 中部纵向滚动容器（只承载滚动/滚动条） */
static lv_obj_t *s_tray;       /**< s_list 内的透明撑高对象，决定虚拟总行高 */
static lv_obj_t *s_rows_layer; /**< 固定视口内裁剪的 11 行标签层 */
static lv_obj_t *s_rows[DSH_VISIBLE_ROWS]; /**< 固定数量可见行标签 */
static lv_timer_t *s_tick_timer;           /**< running 行 200ms 本地刷新 */
static lv_obj_t *s_stop_btn;   /**< 底部圆形停止键 */
static lv_obj_t *s_stop_icon;  /**< 停止键内的黑色圆角矩形 */
static bool s_stop_enabled = true; /**< 后端按 running+binding 启用停止键 */

/* 当前轮步骤快照（UI 持有的拷贝，用于本地 running 计时和窗口渲染）。
 * 固定 PSRAM 分配，不按步骤动态申请。 */
typedef struct {
    char label[DSH_STEP_LABEL_MAX + 1];
    uint8_t state;
    uint32_t duration_ms;
} dsh_ui_step_snap_t;

static dsh_ui_step_snap_t *s_step_snap;
static size_t s_step_count;
static uint32_t s_omitted_steps;
static uint32_t s_steps_tick_ms; /**< 最近一次步骤快照的 lv_tick 锚点 */

/* 最终回答行缓冲（固定 PSRAM）：打包文本 + 每行起始偏移。 */
static char *s_ans_lines;
static uint16_t *s_ans_line_off;
static size_t s_ans_line_count;
static size_t s_ans_pack_len;
static bool s_answer_visible;
static bool s_answer_truncated;
static size_t s_ans_src_len;
static uint64_t s_ans_src_hash;
static bool s_ans_src_truncated;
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

/* ============================ 转录行缓冲与固定行窗口 ============================ */

static uint64_t fnv1a64(const char *data, size_t len)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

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

static size_t ui_total_lines(void)
{
    size_t lines = s_step_count;
    if (s_omitted_steps > 0U) lines++;
    if (s_answer_visible) {
        lines += 1U + s_ans_line_count;
        if (s_answer_truncated) lines++;
    }
    return lines;
}

static void format_step_line(const dsh_ui_step_snap_t *st, uint32_t now_ms,
                             char *out, size_t cap)
{
    if (!st || !out || cap == 0) return;
    uint32_t duration = st->duration_ms;
    if (st->state == UI_DSH_STEP_RUNNING) {
        uint32_t add = now_ms - s_steps_tick_ms;
        uint64_t total = (uint64_t)duration + add;
        duration = total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
    }
    char dur[24];
    format_duration(duration, dur, sizeof(dur));
    snprintf(out, cap, "%s %s %s", step_state_text(st->state), st->label, dur);
}

/* 返回虚拟行号对应的文本；不属于当前内容时返回 NULL。
 * 步骤行与提示使用静态格式化缓冲，答案行直接指向固定打包缓冲。 */
static const char *get_line_content(size_t line, lv_color_t *color)
{
    if (!color) return NULL;
    *color = UI_COLOR_TEXT_SECONDARY;
    size_t pos = line;
    if (s_omitted_steps > 0U) {
        if (pos == 0) {
            snprintf(s_row_text_buf, sizeof(s_row_text_buf),
                     "已省略 %u 个较早步骤", (unsigned)s_omitted_steps);
            *color = UI_COLOR_TEXT_MUTED;
            return s_row_text_buf;
        }
        pos--;
    }
    if (pos < s_step_count) {
        if (!s_step_snap) return NULL;
        const dsh_ui_step_snap_t *st = &s_step_snap[pos];
        format_step_line(st, lv_tick_get(), s_row_text_buf,
                         sizeof(s_row_text_buf));
        *color = st->state == UI_DSH_STEP_RUNNING
                     ? UI_COLOR_TEXT : UI_COLOR_TEXT_SECONDARY;
        return s_row_text_buf;
    }
    pos -= s_step_count;
    if (s_answer_visible) {
        if (pos == 0) {
            *color = UI_COLOR_TEXT;
            return "最终回答";
        }
        pos--;
        if (pos < s_ans_line_count) {
            size_t off = s_ans_line_off ? s_ans_line_off[pos] : 0;
            *color = UI_COLOR_TEXT;
            return (s_ans_lines && off < s_ans_pack_len)
                       ? &s_ans_lines[off] : "";
        }
        pos -= s_ans_line_count;
        if (s_answer_truncated && pos == 0) {
            *color = UI_COLOR_TEXT_MUTED;
            return "内容过长，已截断";
        }
    }
    return NULL;
}

/* 仅刷新固定 11 个可见行标签：滚动、步骤更新和 running 计时都走这里，
 * 不为每行/每段答案创建 LVGL 控件。 */
static void refresh_visible_rows(void)
{
    if (!s_list || !s_rows_layer) return;
    size_t total = ui_total_lines();
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    if (scroll_y < 0) scroll_y = 0;
    size_t first = (size_t)(scroll_y / DSH_ROW_PITCH);
    int32_t frac = scroll_y % DSH_ROW_PITCH;
    for (size_t i = 0; i < DSH_VISIBLE_ROWS; ++i) {
        lv_obj_t *row = s_rows[i];
        if (!row) continue;
        size_t line = first + i;
        lv_color_t color;
        const char *text = line < total ? get_line_content(line, &color) : NULL;
        if (!text) {
            if (!lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN))
                lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        set_label_if_changed(row, text);
        lv_obj_set_style_text_color(row, color, 0);
        lv_obj_set_pos(row, 0, (int32_t)i * DSH_ROW_PITCH - frac);
        if (lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN))
            lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    }
}

static void list_scroll_cb(lv_event_t *event)
{
    (void)event;
    refresh_visible_rows();
}

static void tick_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_page || lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN)) return;
    refresh_visible_rows();
}

static void update_status_and_tray(size_t total_lines)
{
    bool has_content = total_lines > 0U;
    if (s_status) {
        lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0,
                     has_content ? DSH_STATUS_Y : DSH_STATUS_EMPTY_Y);
    }
    if (s_tray) {
        int32_t h = has_content
                        ? (int32_t)(total_lines * DSH_ROW_PITCH) : 1;
        lv_obj_set_height(s_tray, h);
    }
}

/* 结束当前回答行：记录起始偏移并写入 NUL 分隔。 */
static bool finish_answer_line(size_t line_start)
{
    if (s_ans_line_count >= DSH_ANS_MAX_LINES) return false;
    if (s_ans_pack_len >= DSH_ANS_PACK_MAX) return false;
    s_ans_line_off[s_ans_line_count++] = (uint16_t)line_start;
    s_ans_lines[s_ans_pack_len++] = '\0';
    return true;
}

/* 按 UTF-8 字符和 18px 全字库宽度把最终回答折行，保留原始空白与空行；
 * 换行符不显示，只作为行分隔。只在答案完整接收后调用一次。 */
static bool build_answer_lines(const char *text, size_t len)
{
    s_ans_line_count = 0;
    s_ans_pack_len = 0;
    if (!text || len == 0) return true;
    if (!s_ans_lines || !s_ans_line_off) return false;
    const lv_font_t *font = ui_font_18();
    const int32_t max_w = DSH_ROW_WIDTH - 8;
    size_t line_start = 0;
    bool line_active = false;
    int32_t line_w = 0;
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
            if (!line_active) {
                line_start = s_ans_pack_len;
                line_active = true;
            }
            if (!finish_answer_line(line_start)) return false;
            i += n;
            if (cp == '\r' && i < len && text[i] == '\n') i++;
            line_active = false;
            line_w = 0;
            line_start = s_ans_pack_len;
            continue;
        }
        if (!line_active) {
            line_start = s_ans_pack_len;
            line_active = true;
            line_w = 0;
        }
        int32_t glyph_w = (int32_t)lv_font_get_glyph_width(font, cp, 0);
        if (line_w > 0 && line_w + glyph_w > max_w) {
            if (!finish_answer_line(line_start)) return false;
            line_start = s_ans_pack_len;
            line_w = 0;
            line_active = true;
        }
        if (s_ans_pack_len + n >= DSH_ANS_PACK_MAX) return false;
        memcpy(s_ans_lines + s_ans_pack_len, text + i, n);
        s_ans_pack_len += n;
        line_w += glyph_w;
        i += n;
    }
    if (line_active) {
        if (!finish_answer_line(line_start)) return false;
    }
    return true;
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

    /* ---- 总体状态行：空转录居中，有内容时固定在标题下方 ---- */
    s_status = lv_label_create(s_page);
    lv_obj_set_width(s_status, DSH_STATUS_WIDTH);
    lv_obj_set_height(s_status, DSH_STATUS_HEIGHT);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_status, ui_font_18(), 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, DSH_STATUS_EMPTY_Y);
    lv_label_set_text(s_status, DSH_DEFAULT_STATUS);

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

    /* 固定 11 行标签层：位于滚动区上方、不接收触摸（触摸穿透到 s_list），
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

    /* 固定 PSRAM 行缓冲：步骤快照、最终回答打包文本与行偏移；只在创建时
     * 分配一次，后续 chunk/步骤更新不动态申请。 */
    s_step_snap = lv_malloc(sizeof(*s_step_snap) * DSH_MAX_STEPS);
    s_ans_lines = lv_malloc(DSH_ANS_PACK_MAX);
    s_ans_line_off = lv_malloc(sizeof(*s_ans_line_off) * DSH_ANS_MAX_LINES);
    if (!s_step_snap || !s_ans_lines || !s_ans_line_off) {
        if (s_step_snap) lv_free(s_step_snap);
        if (s_ans_lines) lv_free(s_ans_lines);
        if (s_ans_line_off) lv_free(s_ans_line_off);
        s_step_snap = NULL;
        s_ans_lines = NULL;
        s_ans_line_off = NULL;
    }
    s_tick_timer = lv_timer_create(tick_timer_cb, 200, NULL);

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
    /* 进入页面时恢复当前可见窗口的绘制；实际内容由 DSH 后端 reset 刷新。 */
    refresh_visible_rows();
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

void ui_dsh_monitor_set_turn_steps(const ui_dsh_step_t *steps, size_t count,
                                   uint32_t omitted_steps)
{
    if (!s_list || !s_status) return;
    if (!steps) count = 0;
    if (count > DSH_MAX_STEPS) count = DSH_MAX_STEPS;

    /* 记录当前是否位于底部：新步骤到达时只有原本在底部才自动跟随最新；
     * 用户已上翻查看历史时保持原滚动位置。 */
    const int32_t old_scroll_y = lv_obj_get_scroll_y(s_list);
    const bool was_at_bottom = lv_obj_get_scroll_bottom(s_list) <= 2;

    if (s_step_snap) {
        for (size_t i = 0; i < count; ++i) {
            dsh_ui_step_snap_t *dst = &s_step_snap[i];
            memset(dst, 0, sizeof(*dst));
            const char *label = steps[i].label ? steps[i].label : "";
            snprintf(dst->label, sizeof(dst->label), "%s", label);
            uint8_t state = (uint8_t)steps[i].state;
            if (state > UI_DSH_STEP_CANCELLED) state = UI_DSH_STEP_CANCELLED;
            dst->state = state;
            dst->duration_ms = steps[i].duration_ms;
        }
        s_step_count = count;
    } else {
        s_step_count = 0;
    }
    s_omitted_steps = omitted_steps;
    s_steps_tick_ms = lv_tick_get();

    size_t total = ui_total_lines();
    update_status_and_tray(total);
    lv_obj_update_layout(s_list);
    if (total == 0U) {
        lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    } else if (was_at_bottom) {
        /* 跟随最新步骤（时间线末尾）。 */
        lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    } else {
        /* 已向上翻阅：保持当前位置，不因追加/更新而跳动。 */
        lv_obj_scroll_to_y(s_list, old_scroll_y, LV_ANIM_OFF);
    }
    refresh_visible_rows();
}

void ui_dsh_monitor_set_final_answer(const char *text, size_t len,
                                     bool truncated)
{
    if (!s_list || !s_status) return;
    if (!text || len == 0U || len > DSH_FINAL_ANSWER_MAX) {
        text = NULL;
        len = 0U;
        truncated = false;
    }
    uint64_t hash = text ? fnv1a64(text, len) : 0ULL;
    if (s_answer_visible == (text != NULL) && s_ans_src_len == len &&
        s_ans_src_hash == hash && s_ans_src_truncated == truncated)
        return;

    lv_obj_update_layout(s_list);
    const int32_t old_scroll_y = lv_obj_get_scroll_y(s_list);
    const bool was_at_bottom = lv_obj_get_scroll_bottom(s_list) <= 2;

    s_ans_line_count = 0;
    s_ans_pack_len = 0;
    s_answer_visible = false;
    s_answer_truncated = truncated;
    if (text && len > 0U) {
        if (build_answer_lines(text, len)) {
            s_answer_visible = true;
        } else {
            s_ans_line_count = 0;
            s_ans_pack_len = 0;
        }
    }
    s_ans_src_len = len;
    s_ans_src_hash = hash;
    s_ans_src_truncated = truncated;

    size_t total = ui_total_lines();
    update_status_and_tray(total);
    lv_obj_update_layout(s_list);
    if (total == 0U) {
        lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    } else if (s_answer_visible) {
        if (was_at_bottom) {
            /* 位于底部时自动滚到“最终回答”标题开头（受底部边界约束）。 */
            size_t heading_line = (s_omitted_steps > 0U ? 1U : 0U) +
                                  s_step_count;
            lv_obj_scroll_to_y(s_list,
                               (int32_t)heading_line * DSH_ROW_PITCH,
                               LV_ANIM_OFF);
        } else {
            /* 用户已上翻：不强行拉回底部，保持原位置。 */
            lv_obj_scroll_to_y(s_list, old_scroll_y, LV_ANIM_OFF);
        }
    } else if (was_at_bottom) {
        lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    } else {
        lv_obj_scroll_to_y(s_list, old_scroll_y, LV_ANIM_OFF);
    }
    refresh_visible_rows();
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
