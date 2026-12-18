/**
 * @file ui_clock_mode.c
 * @brief “时钟”模式页面实现：番茄钟 + 闹钟占位、水平子页切换、
 *        倒计时滚动数字/环形滑盘动画以及通知栏同步。
 *
 * 层级：
 *   s_page（460x460 半透明深色遮罩背景，透出自定义壁纸；EVENT_BUBBLE 到主屏幕）
 *     ├─ s_pomo_page（x=0 默认；环形刻度盘 + 滚动 MM:SS + 提示）
 *     └─ s_alarm_page（x=460 占位；闹钟图标 + “功能开发中”）
 * 两个子页横向排列，由 ui_manager 的手势识别调用 show_page() 做水平
 * 滑动切换；进入模式时无动画复位到番茄钟。
 *
 * 番茄钟交互完全移植自 ESP-TERMINAL 示例（ui_menu_pomodoro.c）：
 * - 70% 屏宽圆盘 + 6 档刻度（30s/1m/5m/30m/45m/1h），拖动圆环跨档时
 *   投递 HAPTIC_EVENT_RATCHET（与时钟设置滚轮相同的棘轮声）；
 * - 松手吸附到最近档位并立即开始倒计时；中央 116px 透明圆点击取消，
 *   同时播放环形进度条 420ms ease-in 收缩动画；
 * - 四位数字用 12 行竖向 strip 做滚动动画（380ms 基础 + 每格 95ms，
 *   上限 2200ms），由后台 pomodoro 快照的 revision 每秒驱动一次。
 * 原示例的蜂鸣器提示全部改为震动：档位=棘轮；开始计时无额外提示；
 * 计时结束的“两短一长 ×10 轮”由 haptic.c 的新序列/worker 节拍完成。
 *
 * 通知栏联动（挂在本文件的 100ms 轮询定时器里，不依赖页面是否可见）：
 * - 快照进入 WARNING（剩余 <= 3s）时展开通知栏，内容“时间到！”+ 右侧
 *   “停止”按钮，hold=true；ALARM 阶段继续 hold；
 * - 自然播完十轮（ALARM -> IDLE）后释放 hold，通知栏再计时 3 秒自动
 *   收起；点击“停止”/页面中央取消会取消计时、停止震动并立即收起通知；
 * - 用户手动上滑收起不影响震动：本控制器检测到通知栏消失后，本轮事件
 *   不再自动弹出，但后台倒计时与震动照常运行。
 */

#include "ui_clock_mode.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "alarm.h"
#include "haptic.h"
#include "pomodoro.h"
#include "ui_alarm_page.h"
#include "ui_fonts.h"
#include "ui_notify_bar.h"

/* ======================== 番茄钟 UI 参数（同示例工程） ======================== */
/** 拖动吸附角：与档位角度相差 <= 11° 时视为进入该档并触发棘轮震动。 */
#define POMO_SNAP_DEG              11
/** 圆盘尺寸占屏幕短边百分比 (70% -> 322px)。 */
#define POMO_KNOB_PCT              70
/** 圆盘边缘到刻度线的内缩像素。 */
#define POMO_TICK_INSET            26
/** 刻度线半径到文字半径的间距。 */
#define POMO_LBL_GAP               18
/** 中央取消触摸区半径（直径 116px）。 */
#define POMO_CENTER_CANCEL_RADIUS  58
/** 圆环粗细。 */
#define POMO_ARC_STROKE_PX         12
/** 取消时环形进度收缩动画时长。 */
#define POMO_CANCEL_SHRINK_MS      420

/* 滚动 MM:SS 数字（与示例及主时钟一致）：48px 字体，单列最小 40px。 */
#define POMO_TIME_FONT             (&lv_font_montserrat_48)
#define POMO_TIME_DIGIT_COL_W      40
#define POMO_TIME_SLOT_PAD         4
#define POMO_TIME_ANIM_BASE_MS     380
#define POMO_TIME_ANIM_PER_SLOT_MS 95
#define POMO_TIME_ANIM_MAX_MS      2200
/** strip 行数 0..11：'-', 0, 9, 8..1, 末尾重复 '0' 用于 1→0 单步回绕。 */
#define POMO_TIME_STRIP_LAST_ROW   11

/** 棘轮震动最短间隔：与时钟设置滚轮/声光条一致，避免快速甩动连成嗡嗡声。 */
#define POMO_RATCHET_MIN_INTERVAL_MS 30U
/**
 * 时钟模式页面深色背景遮罩的不透明度：
 * 页面背景色仍为 UI_COLOR_PAGE_BG_DARK，但以半透明覆盖在固定壁纸层之上，
 * 既保留自定义背景图可见，又为白色文字/圆环/日期提供足够对比度。
 * 数值越大越不透明（越利于可读性）；当前 LV_OPA_70 约 70% 遮罩。
 */
#define CLOCK_PAGE_BG_OPA          LV_OPA_70
/** 轮询后台快照与通知栏同步的周期（只读 RAM 快照，不访问 I2C/SD）。 */
#define POMO_UI_POLL_MS            100

/** 番茄钟通知事件 id；后续闹钟或其他系统消息使用不同 id。 */
#define POMODORO_NOTIFY_ID         ((uint32_t)0x504F4D4FUL) /* 'POMO' */
/** 闹钟通知事件 id（与番茄钟区分，便于通知栏归属判断）。 */
#define ALARM_NOTIFY_ID            ((uint32_t)0x414C524DUL) /* 'ALRM' */
/** 低电量通知事件 id；图标使用 LV_SYMBOL_BATTERY_EMPTY，无右侧按键。 */
#define BATTERY_NOTIFY_ID          ((uint32_t)0x42415454UL) /* 'BATT' */
/** 电池电量严格低于 20% 触发“电量较低”通知。 */
#define BATTERY_LOW_NOTIFY_PCT     20U

/* ======================== 档位定义（同示例） ======================== */
static const uint32_t slot_seconds[6] = {30, 60, 5 * 60, 30 * 60, 45 * 60, 60 * 60};
static const char *slot_labels[6] = {"30s", "1m", "5m", "30m", "45m", "1h"};
/* 档位在圆盘上的角度（0° 在正上方，顺时针）：30/90/150/210/270/330。 */
static const int32_t slot_deg[6] = {30, 90, 150, 210, 270, 330};

/* 6 个角度的 sin/cos 千分值表（避免引入 math.h 浮点三角函数；和示例
 * lrint(sin(a)*R) 的取整结果一致，最大误差 < 0.5px）。 */
static const int16_t s_slot_sin_pml[6] = {500, 1000, 500, -500, -1000, -500};
static const int16_t s_slot_cos_pml[6] = {866, 0, -866, -866, 0, 866};

/* ======================== 页面与滚动数字上下文 ======================== */
typedef struct {
    lv_obj_t *viewport;
    lv_obj_t *strip;
    int8_t shown_digit;
    int8_t target_digit;
} pomo_roll_digit_t;

typedef struct {
    lv_obj_t *arc;
    int32_t v_start;
} pomo_arc_shrink_var_t;

typedef struct {
    lv_obj_t *knob;
    lv_obj_t *arc;
    lv_obj_t *time_row;
    pomo_roll_digit_t roll_m10;
    pomo_roll_digit_t roll_m01;
    pomo_roll_digit_t roll_s10;
    pomo_roll_digit_t roll_s01;
    lv_obj_t *hint_lbl;

    bool arc_dragging;
    bool arc_shrink_anim;
    pomo_arc_shrink_var_t arc_shrink;
    int32_t drag_preview_idx;
    int32_t active_slot_idx;
    uint32_t last_ratchet_ms;
} pomodoro_ui_ctx_t;

static pomodoro_ui_ctx_t s_ctx;
static lv_obj_t *s_page;
static lv_obj_t *s_pomo_page;
static lv_obj_t *s_alarm_page;
static lv_timer_t *s_poll_timer;
static bool s_active;            /* 当前是否处于时钟模式 */
static int32_t s_page_index;     /* 0=Pomodoro, 1=Alarm */
static uint32_t s_last_revision = UINT32_MAX;

/* 通知栏同步状态（仅 LVGL 线程访问） */
static bool s_notice_cycle;      /* 当前番茄钟提醒周期（WARNING/ALARM）已开始 */
static bool s_notice_suppressed; /* 用户手动上滑收起，本轮不再自动弹出 */
static bool s_notice_owned;      /* 通知栏当前展示的是番茄钟事件 */
static pomodoro_phase_t s_notice_last_phase = POMODORO_PHASE_IDLE;

/* 闹钟通知栏同步状态（与番茄钟同样的归属/上滑收起语义）。 */
static bool s_alarm_notice_cycle;
static bool s_alarm_notice_suppressed;
static bool s_alarm_notice_owned;

/* 低电量通知状态：
 * - s_batt_low_latch 记录本次“低于 20%”是否已经触发过，避免通知条
 *   自动收起后仍在低电量状态下每隔 3 秒反复弹出；电量恢复到 >=20%
 *   后清除锁存，下次再跌破 20% 才会重新触发；
 * - s_batt_notice_pending 表示本次低电量事件尚未成功调用 show（一帧内
 *   的过渡状态）；
 * - s_batt_notice_owned 仅用于识别低电量通知条当前是否仍在显示。 */
static bool s_batt_low_latch;
static bool s_batt_notice_pending;
static bool s_batt_notice_owned;

/* ======================== 小工具 ======================== */
static int32_t scale_pml_round(int32_t pml, int32_t radius)
{
    int64_t v = (int64_t)pml * (int64_t)radius;
    if (v >= 0) return (int32_t)((v + 500) / 1000);
    return (int32_t)((v - 500) / 1000);
}

static int32_t circ_dist_deg(int32_t a, int32_t b)
{
    int32_t d = a > b ? a - b : b - a;
    return d <= 360 - d ? d : 360 - d;
}

static int32_t nearest_slot_deg(int32_t v)
{
    int32_t best = slot_deg[0];
    int32_t best_d = circ_dist_deg(v, slot_deg[0]);
    for (int i = 1; i < 6; i++) {
        const int32_t d = circ_dist_deg(v, slot_deg[i]);
        if (d < best_d) {
            best_d = d;
            best = slot_deg[i];
        }
    }
    return best;
}

static int32_t index_for_deg(int32_t deg)
{
    for (int i = 0; i < 6; i++) {
        if (slot_deg[i] == deg) return i;
    }
    return -1;
}

static int32_t index_for_seconds(uint32_t sec)
{
    for (int i = 0; i < 6; i++) {
        if (slot_seconds[i] == sec) return i;
    }
    return -1;
}

static void set_hint_text(const char *text)
{
    if (!s_ctx.hint_lbl) return;
    const char *old = lv_label_get_text(s_ctx.hint_lbl);
    if (old && strcmp(old, text) == 0) return;
    lv_label_set_text(s_ctx.hint_lbl, text);
}

/* ======================== 滚动 MM:SS 数字（移植示例） ======================== */

/** 数字 -> strip 行号：'-'=0，'0'=1，'9'=2 ... '1'=10，重复 '0'=11。 */
static uint8_t pomo_digit_to_slot(int8_t d)
{
    if (d < 0) return 0;
    if (d > 9) d = 9;
    if (d == 0) return 1u;
    return (uint8_t)(11u - (uint8_t)d);
}

/** strip 行号 1..11 -> 数字环 0..9（行 11 与行 1 同为 0）。 */
static int8_t pomo_ring_idx_from_slot(uint8_t s)
{
    if (s == 0u || s > 11u) return -1;
    if (s == 11u) return 0;
    return (int8_t)(s - 1u);
}

static uint8_t pomo_ring_step_fwd_slot(uint8_t s)
{
    if (s == 0u) return s;
    if (s == 10u) return 11u;
    if (s == 11u) return 2u;
    return (uint8_t)(s + 1u);
}

static uint8_t pomo_ring_step_back_slot(uint8_t s)
{
    if (s == 0u) return 0u;
    if (s == 1u) return 10u;
    if (s == 2u) return 1u;
    return (uint8_t)(s - 1u);
}

static lv_coord_t pomo_slot_height(void)
{
    return lv_font_get_line_height(POMO_TIME_FONT) + POMO_TIME_SLOT_PAD * 2;
}

static lv_coord_t pomo_strip_y_for_slot(uint8_t s)
{
    const lv_coord_t sh = pomo_slot_height();
    return (lv_coord_t)(-((int32_t)POMO_TIME_STRIP_LAST_ROW - (int32_t)s) *
                        (int32_t)sh);
}

static void pomo_roll_digit_sync_shown_from_geometry(pomo_roll_digit_t *r)
{
    if (!r->strip) return;
    const lv_coord_t sh = pomo_slot_height();
    const lv_coord_t y = lv_obj_get_y(r->strip);
    int32_t s;
    if (y <= 0) {
        s = POMO_TIME_STRIP_LAST_ROW -
            (int32_t)(((int32_t)(-y) + (int32_t)sh / 2) / (int32_t)sh);
    } else {
        s = POMO_TIME_STRIP_LAST_ROW -
            (int32_t)(((int32_t)y + (int32_t)sh / 2) / (int32_t)sh);
    }
    if (s < 0) s = 0;
    if (s > POMO_TIME_STRIP_LAST_ROW) s = POMO_TIME_STRIP_LAST_ROW;
    if (s == 0) {
        r->shown_digit = -1;
    } else if (s == 1u || s == 11u) {
        r->shown_digit = 0;
    } else {
        r->shown_digit = (int8_t)(11 - s);
    }
}

/**
 * 动画被新的目标打断时，strip 可能停在两行之间：先按最近行推断数字并
 * 对齐到该数字的规范行，保证 shown_digit 与几何位置一致。
 */
static void pomo_roll_digit_resync_after_anim_cut(pomo_roll_digit_t *r)
{
    if (!r->strip || !lv_obj_is_valid(r->strip)) return;
    const lv_coord_t y = lv_obj_get_y(r->strip);
    lv_coord_t best_d = LV_COORD_MAX;
    uint8_t nearest_s = 0;
    for (uint8_t s = 0; s <= POMO_TIME_STRIP_LAST_ROW; s++) {
        const lv_coord_t sy = pomo_strip_y_for_slot(s);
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
    const uint8_t canon = pomo_digit_to_slot(digit);
    lv_obj_set_y(r->strip, pomo_strip_y_for_slot(canon));
    pomo_roll_digit_sync_shown_from_geometry(r);
}

static void pomo_anim_strip_y(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v);
}

static void pomo_roll_anim_ready_cb(lv_anim_t *anim)
{
    pomo_roll_digit_t *rd = (pomo_roll_digit_t *)lv_anim_get_user_data(anim);
    if (rd && rd->strip && lv_obj_is_valid(rd->strip)) {
        rd->shown_digit = rd->target_digit;
        /* 停在重复 '0' 行时吸附回主 0 行，下一次动画从规范行出发。 */
        if (lv_obj_get_y(rd->strip) == pomo_strip_y_for_slot(11)) {
            lv_obj_set_y(rd->strip, pomo_strip_y_for_slot(1));
        }
    }
}

static uint32_t pomo_anim_duration_ms(uint8_t from_slot, uint8_t to_slot,
                                      int ring_steps)
{
    int dist = (int)to_slot - (int)from_slot;
    if (dist < 0) dist = -dist;
    if (from_slot != 0u && to_slot != 0u && ring_steps >= 0) {
        dist = ring_steps;
    }
    uint32_t ms = POMO_TIME_ANIM_BASE_MS +
                  (uint32_t)dist * POMO_TIME_ANIM_PER_SLOT_MS;
    if (ms > POMO_TIME_ANIM_MAX_MS) ms = POMO_TIME_ANIM_MAX_MS;
    return ms;
}

static lv_coord_t pomo_time_digit_col_width(void)
{
    const uint16_t gw = lv_font_get_glyph_width(POMO_TIME_FONT, '0', '0');
    lv_coord_t w = (lv_coord_t)gw + 12;
    if (w < POMO_TIME_DIGIT_COL_W) w = POMO_TIME_DIGIT_COL_W;
    return w;
}

static void pomo_roll_digit_build(pomo_roll_digit_t *r, lv_obj_t *parent,
                                  lv_coord_t col_w)
{
    memset(r, 0, sizeof(*r));
    r->shown_digit = -1;
    r->target_digit = -1;

    const lv_coord_t sh = pomo_slot_height();

    r->viewport = lv_obj_create(parent);
    lv_obj_remove_flag(r->viewport, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(r->viewport, col_w, sh);
    lv_obj_set_style_bg_opa(r->viewport, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(r->viewport, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(r->viewport, 0, LV_PART_MAIN);

    r->strip = lv_obj_create(r->viewport);
    lv_obj_remove_flag(r->strip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(r->strip, col_w, sh * (POMO_TIME_STRIP_LAST_ROW + 1));
    lv_obj_set_style_bg_opa(r->strip, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(r->strip, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(r->strip, 0, LV_PART_MAIN);
    lv_obj_set_pos(r->strip, 0, pomo_strip_y_for_slot(0));

    static const char *const sym[] = {
        "-", "0", "9", "8", "7", "6", "5", "4", "3", "2", "1", "0",
    };
    for (int i = 0; i < (int)(sizeof(sym) / sizeof(sym[0])); i++) {
        lv_obj_t *lb = lv_label_create(r->strip);
        lv_obj_remove_flag(lb, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_text(lb, sym[i]);
        lv_label_set_long_mode(lb, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(lb, POMO_TIME_FONT, LV_PART_MAIN);
        /* 调色板：纯白数字，与项目其它页面保持一致（原示例为淡蓝白）。 */
        lv_obj_set_style_text_color(lb, UI_COLOR_TEXT, LV_PART_MAIN);
        lv_obj_set_style_text_opa(lb, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_letter_space(lb, 1, LV_PART_MAIN);
        lv_obj_set_size(lb, col_w, sh);
        lv_obj_set_pos(lb, 0, (POMO_TIME_STRIP_LAST_ROW - i) * sh);
    }
}

static void pomo_roll_digit_animate_to(pomo_roll_digit_t *r, int8_t new_digit)
{
    if (!r->strip || !lv_obj_is_valid(r->strip)) return;
    r->target_digit = new_digit;
    lv_anim_delete(r->strip, pomo_anim_strip_y);
    pomo_roll_digit_resync_after_anim_cut(r);

    const uint8_t from_slot = pomo_digit_to_slot(r->shown_digit);
    const uint8_t to_slot = pomo_digit_to_slot(new_digit);
    if (from_slot == to_slot) return;

    const lv_coord_t y_from = pomo_strip_y_for_slot(from_slot);
    lv_coord_t y_to = pomo_strip_y_for_slot(to_slot);
    int ring_steps = -1;

    if (from_slot != 0u && to_slot != 0u) {
        const int8_t rf = pomo_ring_idx_from_slot(from_slot);
        const int8_t rt = pomo_ring_idx_from_slot(to_slot);
        if (rf >= 0 && rt >= 0) {
            const int step_fwd = (int)((rt - rf + 10) % 10);
            const int step_back = (int)((rf - rt + 10) % 10);
            ring_steps = step_fwd <= step_back ? step_fwd : step_back;
            uint8_t s = from_slot;
            if (step_fwd <= step_back) {
                for (int k = 0; k < ring_steps; k++)
                    s = pomo_ring_step_fwd_slot(s);
            } else {
                for (int k = 0; k < ring_steps; k++)
                    s = pomo_ring_step_back_slot(s);
            }
            y_to = pomo_strip_y_for_slot(s);
        }
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, r->strip);
    lv_anim_set_exec_cb(&a, pomo_anim_strip_y);
    lv_anim_set_values(&a, y_from, y_to);
    lv_anim_set_duration(&a, pomo_anim_duration_ms(from_slot, to_slot, ring_steps));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_completed_cb(&a, pomo_roll_anim_ready_cb);
    lv_anim_set_user_data(&a, r);
    lv_anim_start(&a);
}

static void pomo_apply_time_roll(uint32_t remaining_s, bool running)
{
    if (!s_ctx.time_row || !lv_obj_is_valid(s_ctx.time_row)) return;
    if (!s_ctx.roll_m10.strip || !lv_obj_is_valid(s_ctx.roll_m10.strip)) return;

    if (!running) {
        pomo_roll_digit_animate_to(&s_ctx.roll_m10, -1);
        pomo_roll_digit_animate_to(&s_ctx.roll_m01, -1);
        pomo_roll_digit_animate_to(&s_ctx.roll_s10, -1);
        pomo_roll_digit_animate_to(&s_ctx.roll_s01, -1);
        return;
    }

    const unsigned mm = remaining_s / 60U;
    const unsigned ss = remaining_s % 60U;
    pomo_roll_digit_animate_to(&s_ctx.roll_m10, (int8_t)((mm / 10U) % 10U));
    pomo_roll_digit_animate_to(&s_ctx.roll_m01, (int8_t)(mm % 10U));
    pomo_roll_digit_animate_to(&s_ctx.roll_s10, (int8_t)((ss / 10U) % 10U));
    pomo_roll_digit_animate_to(&s_ctx.roll_s01, (int8_t)(ss % 10U));
}

/* ======================== 环形进度收缩（取消动画） ======================== */

static void pomo_arc_shrink_exec(void *var, int32_t p)
{
    pomo_arc_shrink_var_t *s = (pomo_arc_shrink_var_t *)var;
    if (!s || !s->arc || !lv_obj_is_valid(s->arc)) return;
    int32_t val = s->v_start - (int32_t)((int64_t)s->v_start * (int64_t)p / 1024LL);
    if (val < 0) val = 0;
    lv_arc_set_value(s->arc, val);
}

static void pomo_arc_shrink_ready(lv_anim_t *anim)
{
    pomodoro_ui_ctx_t *c = (pomodoro_ui_ctx_t *)lv_anim_get_user_data(anim);
    if (!c) return;
    if (c->arc && lv_obj_is_valid(c->arc)) lv_arc_set_value(c->arc, 0);
    c->arc_shrink_anim = false;
}

static void pomo_start_cancel_shrink_anim(void)
{
    if (!s_ctx.arc || !lv_obj_is_valid(s_ctx.arc)) {
        s_ctx.arc_shrink_anim = false;
        return;
    }
    (void)lv_anim_delete(&s_ctx.arc_shrink, pomo_arc_shrink_exec);
    s_ctx.arc_shrink.arc = s_ctx.arc;
    s_ctx.arc_shrink.v_start = lv_arc_get_value(s_ctx.arc);
    if (s_ctx.arc_shrink.v_start < 0) s_ctx.arc_shrink.v_start = 0;
    s_ctx.arc_shrink_anim = true;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_ctx.arc_shrink);
    lv_anim_set_exec_cb(&a, pomo_arc_shrink_exec);
    lv_anim_set_values(&a, 0, 1024);
    lv_anim_set_duration(&a, POMO_CANCEL_SHRINK_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_user_data(&a, &s_ctx);
    lv_anim_set_completed_cb(&a, pomo_arc_shrink_ready);
    lv_anim_start(&a);
}

/* ======================== 番茄钟通知栏同步 ======================== */

static void pomodoro_notify_stop_cb(void *user_data)
{
    (void)user_data;
    /* 通知栏右侧“停止”按键：取消/结束番茄钟并立即停止震动提醒。
     * pomodoro_cancel 仅入队（非阻塞）；通知栏先立即收起，避免等待
     * worker 处理期间仍显示“时间到！”。 */
    pomodoro_cancel();
    if (s_notice_owned) {
        if (ui_notify_bar_is_showing(POMODORO_NOTIFY_ID)) {
            ui_notify_bar_hide(POMODORO_NOTIFY_ID);
        }
        s_notice_owned = false;
        if (s_notice_cycle) s_notice_suppressed = true;
    }
}

/**
 * 页面上的取消/重新计时动作主动收起当前番茄钟通知。
 * 若提醒周期进行中，标记为 suppressed，防止旧快照尚未切到 IDLE/FOCUS
 * 时下一轮轮询又把通知条重新弹出。
 */
static void pomodoro_notice_hide_owned(void)
{
    if (s_notice_owned) {
        if (ui_notify_bar_is_showing(POMODORO_NOTIFY_ID)) {
            ui_notify_bar_hide(POMODORO_NOTIFY_ID);
        }
        s_notice_owned = false;
        if (s_notice_cycle) s_notice_suppressed = true;
    }
}

/**
 * 根据后台快照同步通知栏。规则：
 *   WARNING/ALARM：首次进入时展开“时间到！”+“停止”，hold=true；
 *                  此后保持 hold；若用户手动上滑收起，则本轮 suppressed，
 *                  不再自动弹出（震动不受通知栏显隐影响）。
 *   WARNING -> 非活跃：视为取消/重新计时，收起旧通知。
 *   ALARM -> IDLE：自然播完（或外部停止），释放 hold，让通知栏在完整
 *                  3 秒后自动收起；已点击“停止”时 owned 已清除。
 *   FOCUS 且旧通知仍在自动收起窗口：新计时开始，立即收起旧通知。
 */
static void pomodoro_notice_sync(const pomodoro_snapshot_t *snap)
{
    const pomodoro_phase_t phase = snap->phase;
    const bool active = (phase == POMODORO_PHASE_WARNING ||
                         phase == POMODORO_PHASE_ALARM);

    /* 通知条已自行收起（用户上滑/自动超时/被其他事件替换）时更新归属。 */
    if (s_notice_owned) {
        if (!ui_notify_bar_is_showing(POMODORO_NOTIFY_ID)) {
            s_notice_owned = false;
            if (active) s_notice_suppressed = true;
        }
    }

    if (active) {
        if (!s_notice_cycle) {
            s_notice_cycle = true;
            s_notice_suppressed = false;
            ui_notify_bar_show(POMODORO_NOTIFY_ID, LV_SYMBOL_BELL, "时间到！",
                               "停止", pomodoro_notify_stop_cb, NULL, true);
            s_notice_owned = true;
        } else if (!s_notice_suppressed && s_notice_owned) {
            /* 保持：WARNING 直到 ALARM 自然结束前都不得自动收起。 */
            ui_notify_bar_set_hold(POMODORO_NOTIFY_ID, true);
        }
    } else if (s_notice_cycle) {
        if (s_notice_last_phase == POMODORO_PHASE_ALARM &&
            phase == POMODORO_PHASE_IDLE) {
            /* 十轮震动自然结束：释放 hold，通知条从此刻起 3 秒后自动收起；
             * owned 保留，便于之后新计时开始时立即收起残留通知。 */
            if (s_notice_owned) {
                ui_notify_bar_set_hold(POMODORO_NOTIFY_ID, false);
            }
        } else {
            /* 从 WARNING 直接取消/重新计时，或 ALARM 被页面取消。 */
            if (s_notice_owned) {
                if (ui_notify_bar_is_showing(POMODORO_NOTIFY_ID)) {
                    ui_notify_bar_hide(POMODORO_NOTIFY_ID);
                }
                s_notice_owned = false;
            }
        }
        s_notice_cycle = false;
        s_notice_suppressed = false;
    } else if (s_notice_owned && phase == POMODORO_PHASE_FOCUS) {
        /* 自然结束后的 3 秒自动收起窗口内用户又开始了新计时。 */
        if (ui_notify_bar_is_showing(POMODORO_NOTIFY_ID)) {
            ui_notify_bar_hide(POMODORO_NOTIFY_ID);
        }
        s_notice_owned = false;
    }
    s_notice_last_phase = phase;
}

/* ======================== 闹钟通知栏同步 ======================== */

static void alarm_notify_stop_cb(void *user_data)
{
    (void)user_data;
    /* 右侧“停止”按键：立即停止 60 轮震动并收起通知栏。alarm_stop_ringing
     * 只操作 RAM 与否决队列（非阻塞），I2C 停止由 haptic worker 完成。 */
    alarm_stop_ringing();
    if (s_alarm_notice_owned) {
        if (ui_notify_bar_is_showing(ALARM_NOTIFY_ID)) {
            ui_notify_bar_hide(ALARM_NOTIFY_ID);
        }
        s_alarm_notice_owned = false;
        if (s_alarm_notice_cycle) s_alarm_notice_suppressed = true;
    }
}

/**
 * 根据 alarm 状态同步通知栏：
 *   ringing=true：展开“闹钟：时:分”+“停止”按键，hold=true 直到震动结束；
 *   用户上滑收起后本轮 suppressed，不再自动弹出（震动不受影响）；
 *   自然结束（60 轮播完）后释放 hold，3 秒后自动收起；点击“停止”立即收起。
 */
static void alarm_notice_sync(const alarm_status_t *st)
{
    const bool active = st->ringing;
    if (s_alarm_notice_owned) {
        if (!ui_notify_bar_is_showing(ALARM_NOTIFY_ID)) {
            s_alarm_notice_owned = false;
            if (active) s_alarm_notice_suppressed = true;
        }
    }
    if (active) {
        if (!s_alarm_notice_cycle) {
            char text[32];
            (void)snprintf(text, sizeof(text), "闹钟：%u:%02u",
                           (unsigned)st->hour, (unsigned)st->minute);
            s_alarm_notice_cycle = true;
            s_alarm_notice_suppressed = false;
            ui_notify_bar_show(ALARM_NOTIFY_ID, LV_SYMBOL_BELL, text, "停止",
                               alarm_notify_stop_cb, NULL, true);
            s_alarm_notice_owned = true;
        } else if (!s_alarm_notice_suppressed && s_alarm_notice_owned) {
            ui_notify_bar_set_hold(ALARM_NOTIFY_ID, true);
        }
    } else if (s_alarm_notice_cycle) {
        if (s_alarm_notice_owned) {
            ui_notify_bar_set_hold(ALARM_NOTIFY_ID, false);
        }
        s_alarm_notice_cycle = false;
        s_alarm_notice_suppressed = false;
    }
}

/* ======================== 低电量通知栏同步 ======================== */

/**
 * 电池读数必须来自 PMIC 的有效采样：power_valid + battery_present +
 * battery_pct_valid；未知电量不会触发通知（也不拿演示百分比判断）。
 * 阈值严格小于 20%，即 19% 及以下触发，20% 不触发。
 */
static bool battery_is_low(void)
{
    const ui_device_state_t *st = ui_get_device_state();
    return st->power_valid && st->battery_present &&
           st->battery_pct_valid &&
           st->battery_pct < BATTERY_LOW_NOTIFY_PCT;
}

/**
 * 低电量通知：低于 20% 时仅触发一次“电量较低”展开（3 秒自动收起，
 * 无按键）。手动上滑/自动收起后本次低电量周期不重复弹出；电量恢复
 * >=20% 时若通知仍在显示则立即收起并解除锁存。多通知堆叠机制下，
 * 它会直接插入通知栈顶部，已有的番茄钟/闹钟通知自动下移让位，不会
 * 覆盖或干扰它们各自的“停止”按键。
 */
static void battery_notice_sync(void)
{
    const bool low = battery_is_low();

    if (!low) {
        s_batt_low_latch = false;
        s_batt_notice_pending = false;
        if (s_batt_notice_owned) {
            if (ui_notify_bar_is_showing(BATTERY_NOTIFY_ID)) {
                ui_notify_bar_hide(BATTERY_NOTIFY_ID);
            }
            s_batt_notice_owned = false;
        }
        return;
    }

    if (!s_batt_low_latch) {
        s_batt_low_latch = true;
        s_batt_notice_pending = true;
    }
    if (s_batt_notice_owned) {
        if (!ui_notify_bar_is_showing(BATTERY_NOTIFY_ID)) {
            s_batt_notice_owned = false;
            s_batt_notice_pending = false;
        }
    }
    if (s_batt_notice_pending && !s_batt_notice_owned) {
        /* 多通知堆叠机制下无需等待其它通知收起：低电量通知直接插入
         * 堆叠最上方，原有番茄钟/闹钟通知条自动下移让位。 */
        ui_notify_bar_show(BATTERY_NOTIFY_ID, LV_SYMBOL_BATTERY_EMPTY,
                           "电量较低", NULL, NULL, NULL, false);
        s_batt_notice_owned = true;
        s_batt_notice_pending = false;
    }
}

/* ======================== 番茄钟页面刷新 ======================== */

static void pomo_page_apply_snapshot(const pomodoro_snapshot_t *snap, bool force)
{
    if (!s_pomo_page) return;
    if (!force && snap->revision == s_last_revision) return;
    s_last_revision = snap->revision;

    const bool running = (snap->phase == POMODORO_PHASE_FOCUS ||
                          snap->phase == POMODORO_PHASE_WARNING);

    if (!running) {
        pomo_apply_time_roll(0, false);
        set_hint_text("拖动圆环，松手开始");
        if (s_ctx.arc && !s_ctx.arc_dragging && !s_ctx.arc_shrink_anim) {
            lv_arc_set_value(s_ctx.arc, 0);
        }
        s_ctx.active_slot_idx = -1;
        return;
    }

    pomo_apply_time_roll(snap->remaining_s, true);
    set_hint_text("专注中");

    if (s_ctx.arc && !s_ctx.arc_dragging && !s_ctx.arc_shrink_anim) {
        const uint32_t total_s = snap->total_s;
        if (s_ctx.active_slot_idx < 0) {
            s_ctx.active_slot_idx = index_for_seconds(total_s);
        }
        if (total_s > 0u && s_ctx.active_slot_idx >= 0) {
            /* 进度与示例一致：从档位角度按剩余比例递减，向上取整到度。 */
            const int32_t slot = slot_deg[s_ctx.active_slot_idx];
            uint32_t progress_deg = ((uint32_t)slot * snap->remaining_s +
                                     (total_s - 1u)) / total_s;
            if (progress_deg > (uint32_t)slot) progress_deg = (uint32_t)slot;
            lv_arc_set_value(s_ctx.arc, (int32_t)progress_deg);
        }
    }
}

/* ======================== 圆环/中央取消交互 ======================== */

static void arc_interaction_cb(lv_event_t *e)
{
    lv_obj_t *arc = lv_event_get_target(e);
    const lv_event_code_t code = lv_event_get_code(e);
    if (!arc) return;

    if (code == LV_EVENT_PRESSED) {
        (void)lv_anim_delete(&s_ctx.arc_shrink, pomo_arc_shrink_exec);
        s_ctx.arc_shrink_anim = false;
        s_ctx.arc_dragging = true;
        s_ctx.drag_preview_idx = -1;
        return;
    }

    if (code == LV_EVENT_PRESS_LOST) {
        /* 圆环中心非命中区可能在拖动中被判定 press lost，不当作松手。 */
        s_ctx.arc_dragging = false;
        s_ctx.drag_preview_idx = -1;
        return;
    }

    if (code == LV_EVENT_RELEASED) {
        const int32_t v = lv_arc_get_value(arc);
        const int32_t snapped = nearest_slot_deg(v);
        s_ctx.arc_dragging = false;
        s_ctx.drag_preview_idx = -1;
        lv_arc_set_value(arc, snapped);
        const int32_t idx = index_for_deg(snapped);
        if (idx >= 0) {
            /* 松手吸附到档位后立即开始/重启倒计时（同示例 arm 语义），
             * 同时收起旧的番茄钟通知（若在 3s 自动收起窗口内）。 */
            s_ctx.active_slot_idx = idx;
            pomodoro_notice_hide_owned();
            if (!pomodoro_start(slot_seconds[idx])) {
                s_ctx.active_slot_idx = -1;
            }
        }
        return;
    }

    if (code != LV_EVENT_VALUE_CHANGED) return;
    if (!s_ctx.arc_dragging) return;

    const int32_t v = lv_arc_get_value(arc);
    const int32_t snapped = nearest_slot_deg(v);
    const int32_t d = circ_dist_deg(v, snapped);
    const bool locked = (d <= POMO_SNAP_DEG);
    if (!locked) {
        s_ctx.drag_preview_idx = -1;
        return;
    }
    /* 拖动过程中不 set_value，避免与 LVGL arc 的跟手计算互相拉扯；
     * 只在“进入新档位”的瞬间投递一次棘轮震动，最短间隔 30 ms。 */
    const int32_t idx = index_for_deg(snapped);
    if (idx < 0) return;
    if (idx != s_ctx.drag_preview_idx) {
        s_ctx.drag_preview_idx = idx;
        const uint32_t now = lv_tick_get();
        if ((uint32_t)(now - s_ctx.last_ratchet_ms) >=
            POMO_RATCHET_MIN_INTERVAL_MS) {
            haptic_play(HAPTIC_EVENT_RATCHET);
            s_ctx.last_ratchet_ms = now;
        }
    }
}

static void center_cancel_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!s_ctx.arc || !lv_obj_is_valid(s_ctx.arc)) return;
    s_ctx.arc_dragging = false;
    s_ctx.drag_preview_idx = -1;
    s_ctx.active_slot_idx = -1;
    pomo_start_cancel_shrink_anim();
    /* 中央点击：取消倒计时并立即停止结束震动；同时收起番茄钟通知。 */
    pomodoro_notice_hide_owned();
    pomodoro_cancel();
}

/* ======================== 页面创建 ======================== */

static void pomodoro_page_build(lv_obj_t *panel)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.drag_preview_idx = -1;
    s_ctx.active_slot_idx = -1;
    s_ctx.last_ratchet_ms = lv_tick_get() - POMO_RATCHET_MIN_INTERVAL_MS;

    lv_obj_set_style_pad_all(panel, 0, LV_PART_MAIN);

    const int32_t res_min = UI_HOR_RES < UI_VER_RES ? UI_HOR_RES : UI_VER_RES;
    const int32_t knob_side = (res_min * POMO_KNOB_PCT) / 100;

    /* 圆盘容器：70% 屏宽（460 -> 322px），透明，不接触摸但允许事件冒泡。
     * 页面在开机创建时处于隐藏状态，因此这里直接用屏幕短边计算像素
     * 尺寸，不依赖 lv_pct() 的延迟布局解析。 */
    lv_obj_t *knob = lv_obj_create(panel);
    s_ctx.knob = knob;
    lv_obj_set_size(knob, knob_side, knob_side);
    lv_obj_center(knob);
    lv_obj_set_style_bg_opa(knob, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(knob, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(knob, 0, LV_PART_MAIN);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(knob, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(knob, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    const lv_coord_t cw = (lv_coord_t)knob_side;
    const lv_coord_t ch = (lv_coord_t)knob_side;

    const lv_coord_t cx = cw / 2;
    const lv_coord_t cy = ch / 2;
    /* knob 在 s_pomo_page 中居中定位（与 lv_obj_center 一致）；档位文字
     * 改挂到全屏 panel 上计算绝对坐标，避免被 knob 的 322x322 边界裁剪。 */
    const lv_coord_t knob_x = (UI_HOR_RES - (lv_coord_t)knob_side) / 2;
    const lv_coord_t knob_y = (UI_VER_RES - (lv_coord_t)knob_side) / 2;
    lv_coord_t Rtick = (cw < ch ? cw : ch) / 2 - POMO_TICK_INSET;
    if (Rtick < 6) Rtick = 6;
    const lv_coord_t Rlbl = Rtick + POMO_LBL_GAP;

    /* 6 条刻度线与档位文字，绕圆盘均匀分布；对象不拦截触摸。 */
    for (int i = 0; i < 6; i++) {
        const lv_coord_t x = scale_pml_round(s_slot_sin_pml[i], Rtick);
        const lv_coord_t y = -scale_pml_round(s_slot_cos_pml[i], Rtick);

        lv_obj_t *tick = lv_obj_create(knob);
        lv_obj_set_size(tick, 3, 14);
        lv_obj_set_style_bg_color(tick, UI_COLOR_TEXT_MUTED, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(tick, 2, LV_PART_MAIN);
        lv_obj_set_style_border_width(tick, 0, LV_PART_MAIN);
        lv_obj_set_pos(tick, cx + x - 1, cy + y - 7);
        lv_obj_set_style_transform_pivot_x(tick, 1, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(tick, 7, LV_PART_MAIN);
        /* LVGL 旋转单位为 0.1°，刻度自身朝上，旋转 slot_deg[i]。 */
        lv_obj_set_style_transform_rotation(tick, slot_deg[i] * 10, LV_PART_MAIN);
        lv_obj_add_flag(tick, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_remove_flag(tick, LV_OBJ_FLAG_CLICKABLE);

        const lv_coord_t lx = scale_pml_round(s_slot_sin_pml[i], Rlbl);
        const lv_coord_t ly = -scale_pml_round(s_slot_cos_pml[i], Rlbl);
        /* 档位文字作为 panel 的子对象（而不是 knob 的子对象）：
         * 左侧 “45m” 在圆盘左缘处标签框会伸到 knob 坐标 x<0，本 LVGL
         * 构建的裁剪区以对象 bounds 为准，会裁掉首字符 “4” 只剩 “5m”。
         * 挂到全屏 panel 并按 knob 居中偏移换算坐标后不再被 knob 裁剪，
         * 视觉位置与原设计完全一致；非点击且 EVENT_BUBBLE 到主屏幕。 */
        lv_obj_t *lb = lv_label_create(panel);
        lv_label_set_text(lb, slot_labels[i]);
        lv_obj_set_style_text_color(lb, UI_COLOR_TEXT_CAPTION, LV_PART_MAIN);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_label_set_long_mode(lb, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lb, 52);
        lv_obj_set_height(lb, lv_font_get_line_height(&lv_font_montserrat_14));
        lv_coord_t dx = -18;
        if (i == 1) dx += 8; /* 1m 稍向右偏，避免贴近圆环 */
        lv_obj_set_pos(lb, knob_x + cx + lx + dx, knob_y + cy + ly - 10);
        lv_obj_add_flag(lb, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_remove_flag(lb, LV_OBJ_FLAG_CLICKABLE);
    }

    /* 可拖动圆环：与示例一致，关闭自动命中测试和事件冒泡，防止在圆环
     * 上拖动被主屏幕当成左右滑动切页。 */
    lv_obj_t *arc = lv_arc_create(knob);
    s_ctx.arc = arc;
    lv_coord_t arc_side = (cw < ch ? cw : ch) - 56;
    if (arc_side < 96) arc_side = (cw < ch ? cw : ch) - 44;
    if (arc_side < 80) {
        lv_coord_t m = (cw < ch ? cw : ch) - 36;
        arc_side = m > 80 ? m : 80;
    }
    lv_obj_set_size(arc, arc_side, arc_side);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_mode(arc, LV_ARC_MODE_NORMAL);
    lv_arc_set_range(arc, 0, 359);
    /* 初始停在两档之间（正上方 90° 附近），避免一碰就立刻吸附开始。 */
    lv_arc_set_value(arc, 90);

    lv_obj_set_style_arc_width(arc, POMO_ARC_STROKE_PX, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, UI_COLOR_CONTROL_BG, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, POMO_ARC_STROKE_PX, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_MAIN);
    lv_obj_add_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    /* 关闭 ADV_HITTEST 后圆环内部空洞也能持续接收拖动；扩大点击范围
     * 让细圆环更容易按住。 */
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_ext_click_area(arc, 28);

    lv_obj_add_event_cb(arc, arc_interaction_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(arc, arc_interaction_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(arc, arc_interaction_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(arc, arc_interaction_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 中央取消热区：116x116 透明圆，位于圆环内部。 */
    lv_obj_t *center_cancel = lv_obj_create(knob);
    lv_obj_set_size(center_cancel, POMO_CENTER_CANCEL_RADIUS * 2,
                    POMO_CENTER_CANCEL_RADIUS * 2);
    lv_obj_center(center_cancel);
    lv_obj_set_style_bg_opa(center_cancel, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(center_cancel, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(center_cancel, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_add_flag(center_cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(center_cancel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(center_cancel, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(center_cancel, center_cancel_cb, LV_EVENT_CLICKED, NULL);

    /* 中间滚动时间 MM:SS：4 个滚动数字 + 冒号，浮在圆盘中央。 */
    const lv_coord_t col_w = pomo_time_digit_col_width();
    const lv_coord_t sh = pomo_slot_height();
    lv_obj_t *time_row = lv_obj_create(panel);
    s_ctx.time_row = time_row;
    lv_obj_add_flag(time_row, LV_OBJ_FLAG_FLOATING);
    lv_obj_remove_flag(time_row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(time_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(time_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(time_row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(time_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(time_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(time_row, 4, LV_PART_MAIN);

    pomo_roll_digit_build(&s_ctx.roll_m10, time_row, col_w);
    pomo_roll_digit_build(&s_ctx.roll_m01, time_row, col_w);

    lv_obj_t *colon = lv_label_create(time_row);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_font(colon, POMO_TIME_FONT, LV_PART_MAIN);
    lv_obj_set_style_text_color(colon, UI_COLOR_TEXT, LV_PART_MAIN);
    lv_obj_remove_flag(colon, LV_OBJ_FLAG_CLICKABLE);

    pomo_roll_digit_build(&s_ctx.roll_s10, time_row, col_w);
    pomo_roll_digit_build(&s_ctx.roll_s01, time_row, col_w);

    lv_obj_set_size(time_row, LV_SIZE_CONTENT, sh);
    lv_obj_align(time_row, LV_ALIGN_CENTER, 0, 10);
    lv_obj_add_flag(time_row, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* 底部提示文字：使用 18px 全字库显示中文，不新增字库文件。 */
    lv_obj_t *hint = lv_label_create(panel);
    s_ctx.hint_lbl = hint;
    lv_label_set_text(hint, "拖动圆环，松手开始");
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_MUTED, LV_PART_MAIN);
    lv_obj_set_style_text_font(hint, ui_font_18(), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_add_flag(hint, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_remove_flag(hint, LV_OBJ_FLAG_CLICKABLE);
}

/* ======================== 子页水平切换 ======================== */

static void page_anim_x_cb(void *obj, int32_t x)
{
    lv_obj_set_x((lv_obj_t *)obj, x);
}

static void page_anim_stop(void)
{
    if (s_pomo_page) lv_anim_delete(s_pomo_page, page_anim_x_cb);
    if (s_alarm_page) lv_anim_delete(s_alarm_page, page_anim_x_cb);
}

static void pages_place_now(int32_t idx)
{
    if (!s_pomo_page || !s_alarm_page) return;
    lv_obj_set_x(s_pomo_page, idx == 1 ? -(int32_t)UI_HOR_RES : 0);
    lv_obj_set_x(s_alarm_page, idx == 1 ? 0 : (int32_t)UI_HOR_RES);
}

static void page_animate_x(lv_obj_t *obj, int32_t target)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, page_anim_x_cb);
    lv_anim_set_values(&a, lv_obj_get_x(obj), target);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_start(&a);
}

void ui_clock_mode_show_page(ui_clock_page_t page)
{
    if (!s_page) return;
    if (ui_alarm_page_edit_visible()) return;
    const int32_t idx = (page == UI_CLOCK_PAGE_ALARM) ? 1 : 0;
    if (idx == s_page_index) return;
    s_page_index = idx;
    page_anim_stop();
    page_animate_x(s_pomo_page, idx == 1 ? -(int32_t)UI_HOR_RES : 0);
    page_animate_x(s_alarm_page, idx == 1 ? 0 : (int32_t)UI_HOR_RES);
    if (idx == 1) {
        /* 首次/切回闹钟页时立即对齐实时时钟并同步列表行。 */
        ui_alarm_page_sync_rows();
    }
}

ui_clock_page_t ui_clock_mode_current_page(void)
{
    return s_page_index == 1 ? UI_CLOCK_PAGE_ALARM : UI_CLOCK_PAGE_POMODORO;
}

/* ======================== 轮询定时器 ======================== */

static void clock_mode_poll_cb(lv_timer_t *timer)
{
    (void)timer;
    /* 通知栏同步必须始终运行：即使离开时钟模式/在锁屏，也要处理番茄钟
     * 提前 3 秒展开、闹钟响铃事件、结束释放 hold 与自动收起。 */
    pomodoro_snapshot_t snap;
    pomodoro_get_snapshot(&snap);
    alarm_status_t ast;
    alarm_get_status(&ast);
    pomodoro_notice_sync(&snap);
    alarm_notice_sync(&ast);
    battery_notice_sync();

    /* 页面刷新只在时钟模式激活且未被锁屏遮挡时进行：番茄钟页只在显示
     * 时更新滚动数字；闹钟页在未打开编辑子页时更新实时时钟/日期，避免
     * 隐藏页面频繁跑动画（锁屏遮挡时 ui_manager 给 s_page 加 HIDDEN）。 */
    if (s_active && s_page && !lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN)) {
        if (s_page_index == UI_CLOCK_PAGE_POMODORO) {
            pomo_page_apply_snapshot(&snap, false);
        } else if (!ui_alarm_page_edit_visible()) {
            ui_alarm_page_refresh();
        }
    }
}

/* ======================== 创建与进出模式 ======================== */

void ui_clock_mode_create(lv_obj_t *parent)
{
    s_page = lv_obj_create(parent);
    lv_obj_set_size(s_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_page, 0, 0);
    /* 背景：保留原页面深色底 UI_COLOR_PAGE_BG_DARK，但设为 CLOCK_PAGE_BG_OPA
     * 半透明覆盖在固定壁纸层之上，透出自定义背景图的同时提高文字/圆环
     * 可读性（原纯色不透明 -> 现在约 70% 深色遮罩）。番茄钟和闹钟主页面
     * 透明共享这一背景与同一张壁纸；闹钟编辑子页使用自己的深色不透明底。 */
    lv_obj_set_style_bg_color(s_page, UI_COLOR_PAGE_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_page, CLOCK_PAGE_BG_OPA, 0);
    lv_obj_set_style_border_width(s_page, 0, 0);
    lv_obj_set_style_radius(s_page, 0, 0);
    lv_obj_set_style_pad_all(s_page, 0, 0);
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);
    /* 页面级手势（左边缘模式栏、状态栏下拉设置等）需要冒泡到主屏幕。 */
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);

    /* 番茄钟子页：x=0 默认。 */
    s_pomo_page = lv_obj_create(s_page);
    lv_obj_set_size(s_pomo_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_pomo_page, 0, 0);
    lv_obj_set_style_bg_opa(s_pomo_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pomo_page, 0, 0);
    lv_obj_set_style_radius(s_pomo_page, 0, 0);
    lv_obj_set_style_pad_all(s_pomo_page, 0, 0);
    lv_obj_remove_flag(s_pomo_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pomo_page, LV_OBJ_FLAG_EVENT_BUBBLE);
    pomodoro_page_build(s_pomo_page);

    /* 闹钟子页：默认在右侧 x=UI_HOR_RES。 */
    s_alarm_page = lv_obj_create(s_page);
    lv_obj_set_size(s_alarm_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_alarm_page, UI_HOR_RES, 0);
    lv_obj_set_style_bg_opa(s_alarm_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_alarm_page, 0, 0);
    lv_obj_set_style_radius(s_alarm_page, 0, 0);
    lv_obj_set_style_pad_all(s_alarm_page, 0, 0);
    lv_obj_remove_flag(s_alarm_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_alarm_page, LV_OBJ_FLAG_EVENT_BUBBLE);
    ui_alarm_page_create(s_alarm_page);

    s_page_index = 0;
    s_active = false;

    /* 100ms 轮询：只读 pomodoro/alarm RAM 快照与 RTC RAM 快照；
     * 无 I2C/SD/Flash 访问。 */
    s_poll_timer = lv_timer_create(clock_mode_poll_cb, POMO_UI_POLL_MS, NULL);
}

lv_obj_t *ui_clock_mode_get_page(void)
{
    return s_page;
}

void ui_clock_mode_on_mode_enter(void)
{
    if (!s_page) return;
    s_active = true;
    /* 每次进入都强制回到番茄钟，不保存上次停留的子页；编辑子页若残留
     * （例如从锁屏/其他模式返回）立即无动画关闭。 */
    ui_alarm_page_close_edit_immediately();
    page_anim_stop();
    s_page_index = 0;
    pages_place_now(0);

    /* 清理可能残留的拖动/收缩状态，再立即按后台快照刷新页面。 */
    s_ctx.arc_dragging = false;
    s_ctx.drag_preview_idx = -1;
    lv_anim_delete(&s_ctx.arc_shrink, pomo_arc_shrink_exec);
    s_ctx.arc_shrink_anim = false;

    pomodoro_snapshot_t snap;
    pomodoro_get_snapshot(&snap);
    alarm_status_t ast;
    alarm_get_status(&ast);
    pomo_page_apply_snapshot(&snap, true);
    ui_alarm_page_sync_rows();
    /* 若进入时正处于提醒/响铃阶段，立即同步通知栏，不等下一 tick。 */
    pomodoro_notice_sync(&snap);
    alarm_notice_sync(&ast);
    battery_notice_sync();
}

void ui_clock_mode_on_mode_leave(void)
{
    s_active = false;
    ui_alarm_page_close_edit_immediately();
    page_anim_stop();
    pages_place_now(s_page_index);
    s_ctx.arc_dragging = false;
    s_ctx.drag_preview_idx = -1;
}

bool ui_clock_mode_alarm_edit_visible(void)
{
    return ui_alarm_page_edit_visible();
}

void ui_clock_mode_close_for_lock(void)
{
    /* 锁屏时立即无动画关闭闹钟编辑页并停止滚轮棘轮定时器；番茄钟/闹钟
     * 后台计时和震动提醒不受影响。 */
    ui_alarm_page_close_edit_immediately();
}
