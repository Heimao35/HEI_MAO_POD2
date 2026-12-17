/**
 * @file ui_alarm_page.c
 * @brief 闹钟子页实现：实时时钟 + 5 个闹钟槽列表 + 全屏编辑子页。
 *
 * 交互与风格约定（按当前项目统一规范）：
 * - 顶部实时 HH:MM:SS 使用与番茄钟相同的 48px 滚动数字（12 行 strip，
 *   380ms 基础 + 95ms/格，上限 2200ms），文字纯白；
 * - 列表行：项目统一深灰卡片 UI_COLOR_LIST_ROW_BG；
 *   * 开关为项目统一样式（关闭深灰轨道，打开白色轨道+深色旋钮），
 *     用户拨动时投递 HAPTIC_EVENT_SWITCH（与姿态/防误触开关一致）；
 *   * 时间区域是真正的按钮（按下 ui_apply_pressed_style 提亮+白描边，
 *     全局输入钩子自动给出 CLICK_DOWN/CLICK_UP 触觉），点击打开编辑页；
 * - 编辑页小时/分钟滚轮完全采用时钟设置页样式（26px、3 行、白色 20%
 *   选中底条、圆角 8），并复用其 10ms 几何跟踪/30ms 最短间隔棘轮震动；
 * - 星期按键顺序为 周一..周天（中文），选中白底黑字、未选中深灰；
 *   按下同样使用 ui_apply_pressed_style 与 lv_button 自动点击触觉；
 * - 修改立即写入 alarm 模块 RAM；NVS 由现有 player_settings 快照保存，
 *   本文件不调用任何 Flash/NVS/I2C/SD API。
 */

#include "ui_alarm_page.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "alarm.h"
#include "haptic.h"
#include "rtc_clock.h"
#include "ui_fonts.h"
#include "ui_statusbar.h"

/* ======================== 滚动实时时钟参数 ======================== */
#define ALR_FONT                    (&lv_font_montserrat_48)
#define ALR_DIGIT_COL_W             40
#define ALR_SLOT_PAD                4
#define ALR_TIME_ANIM_BASE_MS       380
#define ALR_TIME_ANIM_PER_SLOT_MS   95
#define ALR_TIME_ANIM_MAX_MS        2200
/** strip 行数与番茄钟一致：'-',0,9..1,重复0（用于 1→0 单步回绕）。 */
#define ALR_STRIP_LAST_ROW          11
/** 距上次刷新超过该时间（页面/锁屏隐藏后回来）直接对齐时间，不做长动画。 */
#define ALR_SNAP_GAP_MS             1500U

/* ======================== 页面布局常量 ======================== */
#define ALARM_TITLE_X               16
#define ALARM_TITLE_Y               44
#define ALARM_TOP_Y                 62
#define ALARM_TOP_H                 112
#define ALARM_LIST_Y                178
#define ALARM_LIST_H                (UI_VER_RES - ALARM_LIST_Y - 8)
#define ALARM_ROW_H                 68
#define ALARM_ROW_RADIUS            10
#define ALARM_ROW_GAP               8
#define ALARM_SWITCH_W              88
#define ALARM_SWITCH_H              44
#define ALARM_TAP_H                 56
#define ALARM_TIME_FONT             (&lv_font_montserrat_26)

/* 编辑子页（位于闹钟页内，从右侧滑入；不冒泡手势）。 */
#define ALARM_EDIT_ROW_W            400
#define ALARM_EDIT_ROW_H            118
#define ALARM_EDIT_ROW_Y            98
#define ALARM_EDIT_ROLLER_Y         20
#define ALARM_EDIT_BACK_Y           42
#define ALARM_EDIT_TITLE_Y          50
#define ALARM_EDIT_WK_Y             238
#define ALARM_EDIT_WK_W             436
#define ALARM_EDIT_WK_H             48
#define ALARM_EDIT_WK_BTN_H         44
#define ALARM_EDIT_HINT_Y           18

/* 滚轮棘轮触觉参数与 ui_clock_settings.c 完全一致。 */
#define ROLLER_TICK_TIMER_MS        10U
#define ROLLER_TICK_MIN_INTERVAL_MS 30U
#define ROLLER_SNAP_TIMEOUT_MS      350U

/* ======================== 滚动数字结构/状态 ======================== */
typedef struct {
    lv_obj_t *viewport;
    lv_obj_t *strip;
    int8_t shown_digit;
    int8_t target_digit;
} alr_roll_digit_t;

static lv_obj_t *s_root;       /* 传入的 s_alarm_page */
static lv_obj_t *s_top;        /* 顶部实时时钟区 */
static lv_obj_t *s_time_row;
static lv_obj_t *s_date_label;
static lv_obj_t *s_scroll;     /* 闹钟列表滚动区 */
static lv_obj_t *s_row_sw[ALARM_COUNT];
static lv_obj_t *s_row_time[ALARM_COUNT];
static lv_obj_t *s_row_wd[ALARM_COUNT];
static alr_roll_digit_t s_roll_h10, s_roll_h01, s_roll_m10, s_roll_m01,
                        s_roll_s10, s_roll_s01;

static uint32_t s_last_refresh_tick;
static int s_last_h = -1, s_last_m = -1, s_last_s = -1;

/* 24 槽编辑页对象与状态。 */
static lv_obj_t *s_edit_page;
static lv_obj_t *s_edit_title;
static lv_obj_t *s_roller_h;
static lv_obj_t *s_roller_m;
static lv_obj_t *s_wk_btn[7];
static lv_obj_t *s_wk_label[7];
static bool s_edit_visible;
static bool s_editor_loading;
static int s_edit_index = -1;

/* 滚轮跨档棘轮跟踪（与时钟设置页相同）。 */
static lv_timer_t *s_roller_tick_timer;
static lv_obj_t *s_roller_active;
static bool s_roller_pressed;
static int32_t s_roller_last_row;
static uint32_t s_roller_last_tick_ms;
static uint32_t s_roller_release_ms;

/* 星期按钮顺序：周一..周天；对应 RTC weekday 位（bit0=周日）。 */
static const uint8_t s_wd_bits[7] = {1, 2, 3, 4, 5, 6, 0};
static const char *const s_wd_labels[7] = {
    "周一", "周二", "周三", "周四", "周五", "周六", "周天",
};
/* RTC weekday 0=周日 .. 6=周六 -> 中文星期。 */
static const char *const s_wd_cn_rtc[7] = {
    "周天", "周一", "周二", "周三", "周四", "周五", "周六",
};

/* ======================== 滚动数字（与番茄钟/示例一致） ======================== */
static uint8_t alr_digit_to_slot(int8_t d)
{
    if (d < 0) return 0;
    if (d > 9) d = 9;
    if (d == 0) return 1u;
    return (uint8_t)(11u - (uint8_t)d);
}

static int8_t alr_ring_idx_from_slot(uint8_t s)
{
    if (s == 0u || s > 11u) return -1;
    if (s == 11u) return 0;
    return (int8_t)(s - 1u);
}

static uint8_t alr_ring_step_fwd_slot(uint8_t s)
{
    if (s == 0u) return s;
    if (s == 10u) return 11u;
    if (s == 11u) return 2u;
    return (uint8_t)(s + 1u);
}

static uint8_t alr_ring_step_back_slot(uint8_t s)
{
    if (s == 0u) return 0u;
    if (s == 1u) return 10u;
    if (s == 2u) return 1u;
    return (uint8_t)(s - 1u);
}

static lv_coord_t alr_slot_height(void)
{
    return lv_font_get_line_height(ALR_FONT) + ALR_SLOT_PAD * 2;
}

static lv_coord_t alr_strip_y_for_slot(uint8_t s)
{
    const lv_coord_t sh = alr_slot_height();
    return (lv_coord_t)(-((int32_t)ALR_STRIP_LAST_ROW - (int32_t)s) *
                        (int32_t)sh);
}

static void alr_sync_shown_from_geom(alr_roll_digit_t *r)
{
    if (!r->strip) return;
    const lv_coord_t sh = alr_slot_height();
    const lv_coord_t y = lv_obj_get_y(r->strip);
    int32_t k;
    if (y <= 0) {
        k = ALR_STRIP_LAST_ROW -
            (int32_t)(((int32_t)(-y) + (int32_t)sh / 2) / (int32_t)sh);
    } else {
        k = ALR_STRIP_LAST_ROW -
            (int32_t)(((int32_t)y + (int32_t)sh / 2) / (int32_t)sh);
    }
    if (k < 0) k = 0;
    if (k > ALR_STRIP_LAST_ROW) k = ALR_STRIP_LAST_ROW;
    if (k == 0) r->shown_digit = -1;
    else if (k == 1 || k == 11) r->shown_digit = 0;
    else r->shown_digit = (int8_t)(11 - k);
}

static void alr_resync_after_cut(alr_roll_digit_t *r)
{
    if (!r->strip || !lv_obj_is_valid(r->strip)) return;
    const lv_coord_t y = lv_obj_get_y(r->strip);
    lv_coord_t best_d = LV_COORD_MAX;
    uint8_t nearest_s = 0;
    for (uint8_t s = 0; s <= ALR_STRIP_LAST_ROW; s++) {
        const lv_coord_t sy = alr_strip_y_for_slot(s);
        lv_coord_t d = y - sy;
        if (d < 0) d = (lv_coord_t)(-d);
        if (d < best_d) {
            best_d = d;
            nearest_s = s;
        }
    }
    int8_t digit;
    if (nearest_s == 0u) digit = -1;
    else if (nearest_s == 1u || nearest_s == 11u) digit = 0;
    else digit = (int8_t)(11 - (int32_t)nearest_s);
    r->shown_digit = digit;
    lv_obj_set_y(r->strip, alr_strip_y_for_slot(alr_digit_to_slot(digit)));
    alr_sync_shown_from_geom(r);
}

static void alr_anim_y(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v);
}

static void alr_anim_ready(lv_anim_t *anim)
{
    alr_roll_digit_t *rd = (alr_roll_digit_t *)lv_anim_get_user_data(anim);
    if (rd && rd->strip && lv_obj_is_valid(rd->strip)) {
        rd->shown_digit = rd->target_digit;
        if (lv_obj_get_y(rd->strip) == alr_strip_y_for_slot(11)) {
            lv_obj_set_y(rd->strip, alr_strip_y_for_slot(1));
        }
    }
}

static uint32_t alr_anim_duration_ms(uint8_t from_slot, uint8_t to_slot,
                                     int ring_steps)
{
    int dist = (int)to_slot - (int)from_slot;
    if (dist < 0) dist = -dist;
    if (from_slot != 0u && to_slot != 0u && ring_steps >= 0) {
        dist = ring_steps;
    }
    uint32_t ms = ALR_TIME_ANIM_BASE_MS +
                  (uint32_t)dist * ALR_TIME_ANIM_PER_SLOT_MS;
    if (ms > ALR_TIME_ANIM_MAX_MS) ms = ALR_TIME_ANIM_MAX_MS;
    return ms;
}

static lv_coord_t alr_col_width(void)
{
    const uint16_t gw = lv_font_get_glyph_width(ALR_FONT, '0', '0');
    lv_coord_t w = (lv_coord_t)gw + 12;
    if (w < ALR_DIGIT_COL_W) w = ALR_DIGIT_COL_W;
    return w;
}

static void alr_build_digit(alr_roll_digit_t *r, lv_obj_t *parent,
                            lv_coord_t col_w)
{
    memset(r, 0, sizeof(*r));
    r->shown_digit = -1;
    r->target_digit = -1;
    const lv_coord_t sh = alr_slot_height();

    r->viewport = lv_obj_create(parent);
    lv_obj_remove_flag(r->viewport, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(r->viewport, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(r->viewport, col_w, sh);
    lv_obj_set_style_bg_opa(r->viewport, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(r->viewport, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(r->viewport, 0, LV_PART_MAIN);

    r->strip = lv_obj_create(r->viewport);
    lv_obj_remove_flag(r->strip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(r->strip, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(r->strip, col_w, sh * (ALR_STRIP_LAST_ROW + 1));
    lv_obj_set_style_bg_opa(r->strip, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(r->strip, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(r->strip, 0, LV_PART_MAIN);
    lv_obj_set_pos(r->strip, 0, alr_strip_y_for_slot(0));

    static const char *const sym[] = {
        "-", "0", "9", "8", "7", "6", "5", "4", "3", "2", "1", "0",
    };
    for (int i = 0; i < (int)(sizeof(sym) / sizeof(sym[0])); i++) {
        lv_obj_t *lb = lv_label_create(r->strip);
        lv_obj_remove_flag(lb, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_text(lb, sym[i]);
        lv_label_set_long_mode(lb, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(lb, ALR_FONT, LV_PART_MAIN);
        lv_obj_set_style_text_color(lb, UI_COLOR_TEXT, LV_PART_MAIN);
        lv_obj_set_style_text_opa(lb, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_letter_space(lb, 1, LV_PART_MAIN);
        lv_obj_set_size(lb, col_w, sh);
        lv_obj_set_pos(lb, 0, (ALR_STRIP_LAST_ROW - i) * sh);
    }
}

static void alr_roll_set_immediate(alr_roll_digit_t *r, int8_t digit)
{
    if (!r->strip || !lv_obj_is_valid(r->strip)) return;
    lv_anim_delete(r->strip, alr_anim_y);
    r->shown_digit = digit;
    r->target_digit = digit;
    lv_obj_set_y(r->strip, alr_strip_y_for_slot(alr_digit_to_slot(digit)));
}

static void alr_roll_to(alr_roll_digit_t *r, int8_t new_digit, bool animate)
{
    if (!r->strip || !lv_obj_is_valid(r->strip)) return;
    if (!animate) {
        alr_roll_set_immediate(r, new_digit);
        return;
    }
    r->target_digit = new_digit;
    lv_anim_delete(r->strip, alr_anim_y);
    alr_resync_after_cut(r);

    const uint8_t from_slot = alr_digit_to_slot(r->shown_digit);
    const uint8_t to_slot = alr_digit_to_slot(new_digit);
    if (from_slot == to_slot) return;

    const lv_coord_t y_from = alr_strip_y_for_slot(from_slot);
    lv_coord_t y_to = alr_strip_y_for_slot(to_slot);
    int ring_steps = -1;
    if (from_slot != 0u && to_slot != 0u) {
        const int8_t rf = alr_ring_idx_from_slot(from_slot);
        const int8_t rt = alr_ring_idx_from_slot(to_slot);
        if (rf >= 0 && rt >= 0) {
            const int step_fwd = (int)((rt - rf + 10) % 10);
            const int step_back = (int)((rf - rt + 10) % 10);
            ring_steps = step_fwd <= step_back ? step_fwd : step_back;
            uint8_t s = from_slot;
            if (step_fwd <= step_back) {
                for (int k = 0; k < ring_steps; k++)
                    s = alr_ring_step_fwd_slot(s);
            } else {
                for (int k = 0; k < ring_steps; k++)
                    s = alr_ring_step_back_slot(s);
            }
            y_to = alr_strip_y_for_slot(s);
        }
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, r->strip);
    lv_anim_set_exec_cb(&a, alr_anim_y);
    lv_anim_set_values(&a, y_from, y_to);
    lv_anim_set_duration(&a, alr_anim_duration_ms(from_slot, to_slot, ring_steps));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_completed_cb(&a, alr_anim_ready);
    lv_anim_set_user_data(&a, r);
    lv_anim_start(&a);
}

/* ======================== 列表与日期辅助 ======================== */
static void fmt_wd_list(char *buf, size_t cap, uint8_t mask)
{
    mask &= 0x7FU;
    if (mask == 0u) {
        (void)snprintf(buf, cap, "未选择");
        return;
    }
    if (mask == 0x7FU) {
        (void)snprintf(buf, cap, "每天");
        return;
    }
    buf[0] = '\0';
    bool first = true;
    for (int j = 0; j < 7; ++j) {
        if ((mask & (uint8_t)(1U << s_wd_bits[j])) == 0U) continue;
        size_t len = strlen(buf);
        if (!first && len + 1 < cap) {
            strncat(buf, " ", cap - len - 1);
            len = strlen(buf);
        }
        first = false;
        strncat(buf, s_wd_labels[j], cap - len - 1);
    }
}

void ui_alarm_page_sync_rows(void)
{
    for (int i = 0; i < ALARM_COUNT; ++i) {
        alarm_slot_t sl;
        alarm_get_slot(i, &sl);
        char tb[8];
        (void)snprintf(tb, sizeof(tb), "%02u:%02u", (unsigned)sl.hour,
                       (unsigned)sl.minute);
        if (s_row_time[i] && lv_obj_is_valid(s_row_time[i])) {
            const char *old = lv_label_get_text(s_row_time[i]);
            if (!old || strcmp(old, tb) != 0) lv_label_set_text(s_row_time[i], tb);
        }
        char wb[64];
        fmt_wd_list(wb, sizeof(wb), sl.wday_mask);
        if (s_row_wd[i] && lv_obj_is_valid(s_row_wd[i])) {
            const char *old = lv_label_get_text(s_row_wd[i]);
            if (!old || strcmp(old, wb) != 0) lv_label_set_text(s_row_wd[i], wb);
        }
        if (s_row_sw[i] && lv_obj_is_valid(s_row_sw[i])) {
            /* 程序化设置 CHECKED 不会发送 VALUE_CHANGED，不会误震/回写。 */
            if (sl.enabled) lv_obj_add_state(s_row_sw[i], LV_STATE_CHECKED);
            else lv_obj_remove_state(s_row_sw[i], LV_STATE_CHECKED);
        }
    }
}

static void update_date_label(bool valid, const rtc_datetime_t *t)
{
    if (!s_date_label || !lv_obj_is_valid(s_date_label)) return;
    char buf[48];
    if (!valid || !t) {
        (void)snprintf(buf, sizeof(buf), "时间未设置");
    } else {
        const int wd = (t->weekday <= 6U) ? (int)t->weekday : 0;
        (void)snprintf(buf, sizeof(buf), "%04u-%02u-%02u  %s",
                       (unsigned)t->year, (unsigned)t->month, (unsigned)t->day,
                       s_wd_cn_rtc[wd]);
    }
    const char *old = lv_label_get_text(s_date_label);
    if (!old || strcmp(old, buf) != 0) lv_label_set_text(s_date_label, buf);
}

void ui_alarm_page_refresh(void)
{
    if (!s_time_row) return;
    rtc_clock_snapshot_t rt;
    rtc_clock_get_snapshot(&rt);
    const uint32_t now_ms = lv_tick_get();
    const bool first = (s_last_refresh_tick == 0U);
    const uint32_t gap = now_ms - s_last_refresh_tick;
    const bool snap = first || gap > ALR_SNAP_GAP_MS;
    s_last_refresh_tick = now_ms;

    if (!rt.valid) {
        const bool animate = !snap && s_last_h >= 0;
        alr_roll_to(&s_roll_h10, -1, animate);
        alr_roll_to(&s_roll_h01, -1, animate);
        alr_roll_to(&s_roll_m10, -1, animate);
        alr_roll_to(&s_roll_m01, -1, animate);
        alr_roll_to(&s_roll_s10, -1, animate);
        alr_roll_to(&s_roll_s01, -1, animate);
        s_last_h = s_last_m = s_last_s = -1;
        update_date_label(false, NULL);
        return;
    }

    const int h = rt.time.hour;
    const int m = rt.time.minute;
    const int s = rt.time.second;
    const bool need_snap = snap || s_last_h < 0;
    if (need_snap) {
        alr_roll_to(&s_roll_h10, (int8_t)((h / 10) % 10), false);
        alr_roll_to(&s_roll_h01, (int8_t)(h % 10), false);
        alr_roll_to(&s_roll_m10, (int8_t)((m / 10) % 10), false);
        alr_roll_to(&s_roll_m01, (int8_t)(m % 10), false);
        alr_roll_to(&s_roll_s10, (int8_t)((s / 10) % 10), false);
        alr_roll_to(&s_roll_s01, (int8_t)(s % 10), false);
    } else if (h != s_last_h || m != s_last_m || s != s_last_s) {
        alr_roll_to(&s_roll_h10, (int8_t)((h / 10) % 10), true);
        alr_roll_to(&s_roll_h01, (int8_t)(h % 10), true);
        alr_roll_to(&s_roll_m10, (int8_t)((m / 10) % 10), true);
        alr_roll_to(&s_roll_m01, (int8_t)(m % 10), true);
        alr_roll_to(&s_roll_s10, (int8_t)((s / 10) % 10), true);
        alr_roll_to(&s_roll_s01, (int8_t)(s % 10), true);
    }
    s_last_h = h;
    s_last_m = m;
    s_last_s = s;
    update_date_label(true, &rt.time);
}

/* ======================== 列表交互 ======================== */
static void alarm_switch_changed_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= ALARM_COUNT) return;
    alarm_slot_t sl;
    alarm_get_slot(idx, &sl);
    sl.enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
    alarm_set_slot(idx, &sl);
    /* 与姿态感应/防误触/蓝牙开关一致：用户拨动拨动开关时投递开关震动。 */
    haptic_play(HAPTIC_EVENT_SWITCH);
    /* 立即刷新状态栏闹钟图标，无需等 1 秒周期更新。 */
    ui_statusbar_update();
}

static void alarm_edit_open(int idx);

static void alarm_row_click_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= ALARM_COUNT) return;
    alarm_edit_open(idx);
}

/* ======================== 编辑子页：滚轮与星期按钮 ======================== */
static void roller_tick_stop(void)
{
    s_roller_active = NULL;
    s_roller_pressed = false;
    if (s_roller_tick_timer) lv_timer_pause(s_roller_tick_timer);
}

/* 与 ui_clock_settings.c 相同的最近行号几何算法（拖动时 label 被直接
 * 移动，吸附动画时 label y 在 200ms 内变化）。 */
static int32_t roller_row_at_center(lv_obj_t *roller)
{
    if (!roller) return 0;
    lv_obj_t *label = lv_obj_get_child(roller, 0);
    if (!label) return (int32_t)lv_roller_get_selected(roller);
    const lv_font_t *font = lv_obj_get_style_text_font(roller, LV_PART_MAIN);
    int32_t line_space = lv_obj_get_style_text_line_space(roller, LV_PART_MAIN);
    int32_t font_h = lv_font_get_line_height(font);
    int32_t line_unit = font_h + line_space;
    if (line_unit <= 0) return (int32_t)lv_roller_get_selected(roller);
    int32_t h = lv_obj_get_content_height(roller);
    int32_t mid_y1 = h / 2 - font_h / 2;
    int32_t diff = mid_y1 - lv_obj_get_y(label);
    int32_t row;
    if (diff >= 0) row = (diff + line_unit / 2) / line_unit;
    else row = -((-diff + line_unit / 2) / line_unit);
    int32_t count = (int32_t)lv_roller_get_option_count(roller);
    if (row < 0) row = 0;
    else if (row >= count) row = count - 1;
    return row;
}

static void roller_tick_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_roller_active || !s_edit_visible || s_editor_loading) {
        roller_tick_stop();
        return;
    }
    int32_t row = roller_row_at_center(s_roller_active);
    uint32_t now = lv_tick_get();
    if (row != s_roller_last_row) {
        if ((uint32_t)(now - s_roller_last_tick_ms) >=
            ROLLER_TICK_MIN_INTERVAL_MS) {
            haptic_play(HAPTIC_EVENT_RATCHET);
            s_roller_last_tick_ms = now;
        }
        s_roller_last_row = row;
    }
    if (!s_roller_pressed) {
        int32_t target = (int32_t)lv_roller_get_selected(s_roller_active);
        if (row == target ||
            (uint32_t)(now - s_roller_release_ms) >= ROLLER_SNAP_TIMEOUT_MS) {
            roller_tick_stop();
        }
    }
}

static void roller_pressed_cb(lv_event_t *event)
{
    if (s_editor_loading) return;
    lv_obj_t *roller = lv_event_get_target(event);
    if (lv_obj_has_state(roller, LV_STATE_DISABLED)) return;
    s_roller_active = roller;
    s_roller_pressed = true;
    s_roller_last_row = roller_row_at_center(roller);
    s_roller_last_tick_ms = lv_tick_get() - ROLLER_TICK_MIN_INTERVAL_MS;
    s_roller_release_ms = lv_tick_get();
    if (s_roller_tick_timer) lv_timer_resume(s_roller_tick_timer);
}

static void roller_released_cb(lv_event_t *event)
{
    if (s_editor_loading) return;
    lv_obj_t *roller = lv_event_get_target(event);
    if (s_roller_active != roller) return;
    /* 松手后继续跟踪 LVGL 200ms 吸附动画，直到落位或超时。 */
    s_roller_pressed = false;
    s_roller_release_ms = lv_tick_get();
}

static void alarm_edit_save_from_rollers(void)
{
    if (s_edit_index < 0 || s_edit_index >= ALARM_COUNT) return;
    alarm_slot_t sl;
    alarm_get_slot(s_edit_index, &sl);
    if (s_roller_h) sl.hour = (uint8_t)lv_roller_get_selected(s_roller_h);
    if (s_roller_m) sl.minute = (uint8_t)lv_roller_get_selected(s_roller_m);
    alarm_set_slot(s_edit_index, &sl);
    ui_alarm_page_sync_rows();
}

static void alarm_roller_changed_cb(lv_event_t *event)
{
    if (s_editor_loading) return;
    lv_obj_t *target = lv_event_get_target(event);
    alarm_edit_save_from_rollers();
    if (s_roller_tick_timer) {
        if (!s_roller_active) {
            s_roller_active = target;
            s_roller_last_row = roller_row_at_center(target);
            s_roller_last_tick_ms = lv_tick_get() - ROLLER_TICK_MIN_INTERVAL_MS;
        }
        s_roller_pressed = false;
        s_roller_release_ms = lv_tick_get();
        lv_timer_resume(s_roller_tick_timer);
    }
}

static void wk_btn_apply_style(int i, bool on)
{
    lv_obj_t *b = s_wk_btn[i];
    lv_obj_t *lb = s_wk_label[i];
    if (!b || !lv_obj_is_valid(b) || !lb || !lv_obj_is_valid(lb)) return;
    if (on) {
        lv_obj_set_style_bg_color(b, UI_COLOR_TEXT, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(lb, UI_COLOR_ON_ACCENT, 0);
    } else {
        lv_obj_set_style_bg_color(b, UI_COLOR_CONTROL_BG, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(lb, UI_COLOR_TEXT, 0);
    }
}

static void wk_btn_refresh_from_slot(int i)
{
    if (s_edit_index < 0 || s_edit_index >= ALARM_COUNT) return;
    alarm_slot_t sl;
    alarm_get_slot(s_edit_index, &sl);
    const bool on = (sl.wday_mask & (uint8_t)(1U << s_wd_bits[i])) != 0U;
    wk_btn_apply_style(i, on);
}

static void wk_btn_pressed_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= 7) return;
    if (s_wk_label[i] && lv_obj_is_valid(s_wk_label[i])) {
        /* 选中为白底黑字，按下项目统一变深灰底时临时改白字保证可读。 */
        lv_obj_set_style_text_color(s_wk_label[i], UI_COLOR_TEXT, 0);
    }
}

static void wk_btn_released_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i >= 0 && i < 7) wk_btn_refresh_from_slot(i);
}

static void wk_btn_clicked_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= 7 || s_edit_index < 0 || s_edit_index >= ALARM_COUNT)
        return;
    alarm_slot_t sl;
    alarm_get_slot(s_edit_index, &sl);
    sl.wday_mask ^= (uint8_t)(1U << s_wd_bits[i]);
    sl.wday_mask &= 0x7FU;
    alarm_set_slot(s_edit_index, &sl);
    wk_btn_refresh_from_slot(i);
    ui_alarm_page_sync_rows();
}

/* ======================== 编辑子页动画与打开/关闭 ======================== */
static void edit_anim_x(void *obj, int32_t x)
{
    lv_obj_set_x((lv_obj_t *)obj, x);
}

static void edit_hidden_cb(lv_anim_t *anim)
{
    (void)anim;
    if (!s_edit_page) return;
    lv_obj_add_flag(s_edit_page, LV_OBJ_FLAG_HIDDEN);
    s_edit_visible = false;
    roller_tick_stop();
    ui_alarm_page_sync_rows();
}

static void alarm_edit_close(void)
{
    if (!s_edit_page || !s_edit_visible) return;
    roller_tick_stop();
    lv_anim_delete(s_edit_page, edit_anim_x);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_edit_page);
    lv_anim_set_values(&a, lv_obj_get_x(s_edit_page), UI_HOR_RES);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, edit_anim_x);
    lv_anim_set_completed_cb(&a, edit_hidden_cb);
    lv_anim_start(&a);
}

static void edit_back_cb(lv_event_t *e)
{
    (void)e;
    alarm_edit_close();
}

static void alarm_edit_open(int idx)
{
    if (!s_edit_page || idx < 0 || idx >= ALARM_COUNT || s_edit_visible) return;
    s_edit_index = idx;
    alarm_slot_t sl;
    alarm_get_slot(idx, &sl);

    s_editor_loading = true;
    lv_roller_set_selected(s_roller_h, sl.hour, LV_ANIM_OFF);
    lv_roller_set_selected(s_roller_m, sl.minute, LV_ANIM_OFF);
    s_editor_loading = false;

    if (s_edit_title) {
        char tt[24];
        (void)snprintf(tt, sizeof(tt), "闹钟 %d", idx + 1);
        lv_label_set_text(s_edit_title, tt);
    }
    for (int i = 0; i < 7; ++i) wk_btn_refresh_from_slot(i);

    roller_tick_stop();
    lv_anim_delete(s_edit_page, edit_anim_x);
    lv_obj_set_x(s_edit_page, UI_HOR_RES);
    lv_obj_remove_flag(s_edit_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_edit_page);
    s_edit_visible = true;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_edit_page);
    lv_anim_set_values(&a, UI_HOR_RES, 0);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, edit_anim_x);
    lv_anim_start(&a);
}

bool ui_alarm_page_edit_visible(void)
{
    return s_edit_visible;
}

void ui_alarm_page_close_edit_immediately(void)
{
    if (!s_edit_page) return;
    roller_tick_stop();
    lv_anim_delete(s_edit_page, edit_anim_x);
    lv_obj_add_flag(s_edit_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_x(s_edit_page, UI_HOR_RES);
    s_edit_visible = false;
    s_edit_index = -1;
}

/* ======================== 控件创建 ======================== */
static void style_project_switch(lv_obj_t *sw)
{
    /* 与 ui_motion_settings.c / ui_lock_wallpaper_settings.c 完全一致的
     * 轨道/指示层/旋钮配色；尺寸按列表行高缩小到 88x44。 */
    lv_obj_set_size(sw, ALARM_SWITCH_W, ALARM_SWITCH_H);
    lv_obj_set_style_bg_color(sw, UI_COLOR_CONTROL_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_pad_all(sw, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sw, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, UI_COLOR_TEXT,
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER,
                            LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, UI_COLOR_TEXT, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sw, UI_COLOR_PAGE_BG_DARK,
                              LV_PART_KNOB | LV_STATE_CHECKED);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sw, 0, LV_PART_KNOB);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *create_alarm_switch(lv_obj_t *parent, int index)
{
    lv_obj_t *sw = lv_switch_create(parent);
    style_project_switch(sw);
    lv_obj_add_event_cb(sw, alarm_switch_changed_cb, LV_EVENT_VALUE_CHANGED,
                        (void *)(intptr_t)index);
    return sw;
}

static void build_alarm_list(lv_obj_t *parent)
{
    s_scroll = lv_obj_create(parent);
    lv_obj_set_size(s_scroll, UI_HOR_RES - 8, ALARM_LIST_H);
    lv_obj_align(s_scroll, LV_ALIGN_TOP_MID, 0, ALARM_LIST_Y);
    lv_obj_set_style_bg_opa(s_scroll, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scroll, 4, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_scroll, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_scroll, ALARM_ROW_GAP, LV_PART_MAIN);
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_scroll, LV_SCROLLBAR_MODE_OFF);

    for (int i = 0; i < ALARM_COUNT; ++i) {
        lv_obj_t *row = lv_obj_create(s_scroll);
        lv_obj_set_size(row, lv_pct(100), ALARM_ROW_H);
        lv_obj_set_style_bg_color(row, UI_COLOR_LIST_ROW_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(row, ALARM_ROW_RADIUS, LV_PART_MAIN);
        lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(row, 6, LV_PART_MAIN);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 8, LV_PART_MAIN);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);

        s_row_sw[i] = create_alarm_switch(row, i);

        /* 整块时间/星期区是按钮：按下提亮+白描边（项目统一按钮反馈），
         * lv_button 由输入钩子自动播放 CLICK_DOWN/CLICK_UP 触觉。 */
        lv_obj_t *tap = lv_button_create(row);
        lv_obj_set_flex_grow(tap, 1);
        lv_obj_set_height(tap, ALARM_TAP_H);
        lv_obj_set_style_bg_opa(tap, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(tap, 0, 0);
        lv_obj_set_style_shadow_width(tap, 0, 0);
        lv_obj_set_style_radius(tap, 10, 0);
        lv_obj_set_style_pad_all(tap, 2, 0);
        ui_apply_pressed_style(tap);
        lv_obj_add_event_cb(tap, alarm_row_click_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *inner = lv_obj_create(tap);
        lv_obj_set_size(inner, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_opa(inner, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(inner, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(inner, 0, LV_PART_MAIN);
        lv_obj_set_flex_flow(inner, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(inner, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(inner, 10, LV_PART_MAIN);
        lv_obj_remove_flag(inner, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *tl = lv_label_create(inner);
        lv_obj_set_style_text_font(tl, ALARM_TIME_FONT, LV_PART_MAIN);
        lv_obj_set_style_text_color(tl, UI_COLOR_TEXT, LV_PART_MAIN);
        lv_label_set_text(tl, "00:00");
        lv_obj_remove_flag(tl, LV_OBJ_FLAG_CLICKABLE);
        s_row_time[i] = tl;

        lv_obj_t *wl = lv_label_create(inner);
        lv_label_set_long_mode(wl, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(wl, 1);
        lv_obj_set_style_text_font(wl, ui_font_18(), LV_PART_MAIN);
        lv_obj_set_style_text_color(wl, UI_COLOR_TEXT_SECONDARY, LV_PART_MAIN);
        lv_label_set_text(wl, "未选择");
        lv_obj_remove_flag(wl, LV_OBJ_FLAG_CLICKABLE);
        s_row_wd[i] = wl;
    }
}

static void build_live_clock(lv_obj_t *parent)
{
    s_top = lv_obj_create(parent);
    lv_obj_set_size(s_top, UI_HOR_RES, ALARM_TOP_H);
    lv_obj_align(s_top, LV_ALIGN_TOP_MID, 0, ALARM_TOP_Y);
    lv_obj_set_style_bg_opa(s_top, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_top, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_top, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_top, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_top, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_top, 4, LV_PART_MAIN);
    lv_obj_remove_flag(s_top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_top, LV_OBJ_FLAG_EVENT_BUBBLE);

    const lv_coord_t cw = alr_col_width();
    const lv_coord_t sh = alr_slot_height();
    s_time_row = lv_obj_create(s_top);
    lv_obj_set_size(s_time_row, LV_SIZE_CONTENT, sh);
    lv_obj_set_style_bg_opa(s_time_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_time_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_time_row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_time_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_time_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_time_row, 4, LV_PART_MAIN);
    lv_obj_remove_flag(s_time_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_time_row, LV_OBJ_FLAG_EVENT_BUBBLE);

    alr_build_digit(&s_roll_h10, s_time_row, cw);
    alr_build_digit(&s_roll_h01, s_time_row, cw);
    lv_obj_t *c1 = lv_label_create(s_time_row);
    lv_label_set_text(c1, ":");
    lv_obj_set_style_text_font(c1, ALR_FONT, LV_PART_MAIN);
    lv_obj_set_style_text_color(c1, UI_COLOR_TEXT, LV_PART_MAIN);
    lv_obj_remove_flag(c1, LV_OBJ_FLAG_CLICKABLE);
    alr_build_digit(&s_roll_m10, s_time_row, cw);
    alr_build_digit(&s_roll_m01, s_time_row, cw);
    lv_obj_t *c2 = lv_label_create(s_time_row);
    lv_label_set_text(c2, ":");
    lv_obj_set_style_text_font(c2, ALR_FONT, LV_PART_MAIN);
    lv_obj_set_style_text_color(c2, UI_COLOR_TEXT, LV_PART_MAIN);
    lv_obj_remove_flag(c2, LV_OBJ_FLAG_CLICKABLE);
    alr_build_digit(&s_roll_s10, s_time_row, cw);
    alr_build_digit(&s_roll_s01, s_time_row, cw);

    s_date_label = lv_label_create(s_top);
    lv_obj_set_style_text_font(s_date_label, ui_font_18(), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_date_label, UI_COLOR_TEXT_SECONDARY,
                                LV_PART_MAIN);
    lv_label_set_text(s_date_label, "时间未设置");
    lv_obj_remove_flag(s_date_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_date_label, LV_OBJ_FLAG_EVENT_BUBBLE);
}

static void build_hour_minute_options(char *out, size_t cap, unsigned count)
{
    size_t used = 0;
    for (unsigned v = 0; v < count; ++v) {
        int n = snprintf(out + used, cap - used, v == 0 ? "%02u" : "\n%02u", v);
        if (n <= 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
}

static lv_obj_t *create_edit_roller(lv_obj_t *parent, const char *opts,
                                    int x)
{
    lv_obj_t *r = lv_roller_create(parent);
    lv_roller_set_options(r, opts, LV_ROLLER_MODE_NORMAL);
    lv_obj_set_width(r, 100);
    lv_obj_set_pos(r, x, ALARM_EDIT_ROLLER_Y);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_pad_all(r, 0, 0);
    /* 与时钟设置页滚轮一致：26px、3 行、行距 4、白色 20% 选中底条。 */
    lv_obj_set_style_text_font(r, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_font(r, &lv_font_montserrat_26, LV_PART_SELECTED);
    lv_obj_set_style_text_line_space(r, 4, 0);
    lv_obj_set_style_text_color(r, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_bg_color(r, UI_COLOR_TEXT, LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(r, LV_OPA_20, LV_PART_SELECTED);
    lv_obj_set_style_text_color(r, UI_COLOR_TEXT, LV_PART_SELECTED);
    lv_obj_set_style_radius(r, 8, LV_PART_SELECTED);
    lv_obj_set_style_border_width(r, 0, LV_PART_SELECTED);
    lv_roller_set_visible_row_count(r, 3);
    /* 关闭链式滚动/手势冒泡，防止滚到边缘时切页或触发外层手势。 */
    lv_obj_remove_flag(r, LV_OBJ_FLAG_EVENT_BUBBLE |
                          LV_OBJ_FLAG_GESTURE_BUBBLE |
                          LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                          LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_event_cb(r, alarm_roller_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(r, roller_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(r, roller_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(r, roller_released_cb, LV_EVENT_PRESS_LOST, NULL);
    return r;
}

static void edit_caption(lv_obj_t *parent, const char *text, int center_x)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_font(lb, ui_font_18(), 0);
    lv_obj_set_style_text_color(lb, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(lb, 50);
    lv_obj_set_pos(lb, center_x - 25, 0);
    lv_obj_remove_flag(lb, LV_OBJ_FLAG_CLICKABLE);
}

static void build_edit_page(lv_obj_t *parent)
{
    s_edit_page = lv_obj_create(parent);
    lv_obj_set_size(s_edit_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_edit_page, UI_HOR_RES, 0);
    lv_obj_set_style_bg_color(s_edit_page, UI_COLOR_PAGE_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_edit_page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_edit_page, 0, 0);
    lv_obj_set_style_radius(s_edit_page, 0, 0);
    lv_obj_set_style_pad_all(s_edit_page, 0, 0);
    /* 模态编辑页：不向屏幕冒泡任何触摸/手势，编辑期间不会切页或弹出面板。 */
    lv_obj_remove_flag(s_edit_page, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(s_edit_page, LV_OBJ_FLAG_HIDDEN);

    /* 返回键与项目其它设置子页一致：44x44 透明按钮 + 内置左箭头。 */
    lv_obj_t *back = lv_button_create(s_edit_page);
    lv_obj_set_size(back, 44, 44);
    lv_obj_set_pos(back, 12, ALARM_EDIT_BACK_Y);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_t *arrow = lv_label_create(back);
    lv_label_set_text(arrow, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(arrow, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(arrow, UI_COLOR_TEXT, 0);
    lv_obj_center(arrow);
    lv_obj_add_event_cb(back, edit_back_cb, LV_EVENT_CLICKED, NULL);

    s_edit_title = lv_label_create(s_edit_page);
    lv_label_set_text(s_edit_title, "闹钟 1");
    lv_obj_set_style_text_font(s_edit_title, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_edit_title, UI_COLOR_TEXT, 0);
    lv_obj_align(s_edit_title, LV_ALIGN_TOP_MID, 0, ALARM_EDIT_TITLE_Y);

    static char hour_opts[200];
    static char min_opts[400];
    build_hour_minute_options(hour_opts, sizeof(hour_opts), 24);
    build_hour_minute_options(min_opts, sizeof(min_opts), 60);

    lv_obj_t *row = lv_obj_create(s_edit_page);
    lv_obj_set_size(row, ALARM_EDIT_ROW_W, ALARM_EDIT_ROW_H);
    lv_obj_set_pos(row, (UI_HOR_RES - ALARM_EDIT_ROW_W) / 2, ALARM_EDIT_ROW_Y);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    edit_caption(row, "时", 135);
    edit_caption(row, "分", 265);
    s_roller_h = create_edit_roller(row, hour_opts, 85);
    s_roller_m = create_edit_roller(row, min_opts, 215);
    lv_obj_t *colon = lv_label_create(row);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_font(colon, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(colon, UI_COLOR_TEXT, 0);
    lv_obj_set_pos(colon, 195, 54);
    lv_obj_remove_flag(colon, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *wk_bar = lv_obj_create(s_edit_page);
    lv_obj_set_size(wk_bar, ALARM_EDIT_WK_W, ALARM_EDIT_WK_H);
    lv_obj_set_pos(wk_bar, (UI_HOR_RES - ALARM_EDIT_WK_W) / 2, ALARM_EDIT_WK_Y);
    lv_obj_set_style_bg_opa(wk_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wk_bar, 0, 0);
    lv_obj_set_style_pad_all(wk_bar, 0, 0);
    lv_obj_set_flex_flow(wk_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wk_bar, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(wk_bar, 2, 0);
    lv_obj_remove_flag(wk_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < 7; ++i) {
        lv_obj_t *b = lv_button_create(wk_bar);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_height(b, ALARM_EDIT_WK_BTN_H);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 2, 0);
        lv_obj_set_style_bg_color(b, UI_COLOR_CONTROL_BG, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        ui_apply_pressed_style(b);

        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text(lb, s_wd_labels[i]);
        lv_obj_set_style_text_font(lb, ui_font_18(), 0);
        lv_obj_set_style_text_color(lb, UI_COLOR_TEXT, 0);
        lv_obj_center(lb);

        lv_obj_add_event_cb(b, wk_btn_pressed_cb, LV_EVENT_PRESSED,
                            (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, wk_btn_released_cb, LV_EVENT_RELEASED,
                            (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, wk_btn_released_cb, LV_EVENT_PRESS_LOST,
                            (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, wk_btn_clicked_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        s_wk_btn[i] = b;
        s_wk_label[i] = lb;
    }

    lv_obj_t *hint = lv_label_create(s_edit_page);
    lv_label_set_text(hint, "修改自动保存");
    lv_obj_set_style_text_font(hint, ui_font_18(), 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_CAPTION, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -ALARM_EDIT_HINT_Y);

    /* 滚轮棘轮跟踪定时器：创建后暂停，按下滚轮时恢复。 */
    s_roller_tick_timer =
        lv_timer_create(roller_tick_timer_cb, ROLLER_TICK_TIMER_MS, NULL);
    if (s_roller_tick_timer) lv_timer_pause(s_roller_tick_timer);
}

void ui_alarm_page_create(lv_obj_t *parent)
{
    s_root = parent;
    s_last_refresh_tick = 0;
    s_last_h = s_last_m = s_last_s = -1;
    s_edit_visible = false;
    s_edit_index = -1;
    s_editor_loading = false;

    /* 标题（状态栏 38px 以下，避免与状态栏时间/电量重叠）。 */
    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, "闹钟");
    lv_obj_set_style_text_font(title, ui_font_18(), 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_pos(title, ALARM_TITLE_X, ALARM_TITLE_Y);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    build_live_clock(parent);
    build_alarm_list(parent);
    build_edit_page(parent);

    ui_alarm_page_sync_rows();
}
