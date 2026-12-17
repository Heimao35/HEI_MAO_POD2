/**
 * @file ui_notify_bar.c
 * @brief 全局通知栏实现。
 *
 * 结构：
 *   lv_layer_top()
 *     └─ s_bar（444x96 圆角矩形，顶部 y=8，覆盖 38px 状态栏区域）
 *         ├─ s_icon  左侧事件图标（FontAwesome 26px 符号）
 *         ├─ s_text  18px 全字库事件文字（自动省略）
 *         └─ s_button 最右侧可选按键（白字 + 20% 白底圆角）
 *
 * 动画：同一个 lv_anim 同时驱动 Y 位移与整条透明度。
 *   展开：从 y=-(H+TOP_Y)、opa=0 滑入到 y=TOP_Y、opa=255，300 ms
 *         ease-out（由快到慢落位）；
 *   收起：从当前位置/透明度滑出到 y=-(H+TOP_Y)、opa=0，240 ms
 *         ease-in（先慢后快离开视野）。
 * 快速连续 show/hide 时先删除旧动画并从当前位置起步，不会闪烁/跳变。
 *
 * 触摸：s_bar 可点击，条外区域不在其命中范围（layer_top 本身不可点击），
 * 因此不阻挡下层页面/手势；条内记录按下坐标，拖动过程中一旦向上位移
 * dy <= -20px 且 |dy| > |dx| 就立即开始收起（松手时再做一次兜底判断），
 * 较矮的条容易滑出命中区域、难以触发，因此高度已增大到 96px 并降低
 * 触发阈值。按键自身带 EVENT_BUBBLE，因此从按键上开始的拖动也能被
 * 条感知；普通点击因位移很小不会误收起。
 *
 * 自动收起：lv_timer 100 ms 检查 lv_tick_get() 截止时间（light-sleep 期间
 * lv_tick 随 esp_timer 前进，唤醒后会立即按超时收起）；hold 期间暂停该
 * 定时器，释放 hold 时重新计 3 秒。
 */

#include "ui_notify_bar.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "haptic.h"
#include "ui_fonts.h"

/* ---------------- 布局与动画常量 ---------------- */
#define NOTIFY_WIDTH          444
#define NOTIFY_HEIGHT         96
#define NOTIFY_TOP_Y          8
#define NOTIFY_RADIUS         24
#define NOTIFY_SHOW_MS        300
#define NOTIFY_HIDE_MS        240
#define NOTIFY_AUTO_HIDE_MS   3000
#define NOTIFY_POLL_MS        100
/* 上滑收起判定：与主屏幕 40px 手势阈值错开，避免轻点按钮的细小抖动；
 * 条高 96px 时 20px 上滑即可收起，比原先 32px 更容易触发。 */
#define NOTIFY_SWIPE_DIST     20

/* 隐藏位置（完全在屏幕上方之外）。 */
#define NOTIFY_HIDDEN_Y       (-(int32_t)(NOTIFY_HEIGHT + NOTIFY_TOP_Y))

static lv_obj_t *s_bar;
static lv_obj_t *s_icon;
static lv_obj_t *s_text;
static lv_obj_t *s_button;
static lv_obj_t *s_button_label;
static lv_timer_t *s_timer;

static uint32_t s_id;
static bool s_visible;        /**< 逻辑展开状态（展开动画开始即 true，收起开始即 false） */
static bool s_hold;           /**< true 时禁止自动收起 */
static uint32_t s_deadline_ms;/**< 自动收起截止 lv_tick；hold 时无效 */
static ui_notify_action_cb_t s_action;
static void *s_action_data;

/* 当前动画起点/终点（用于在一个 exec 回调里同时换算透明度）。 */
static int32_t s_anim_from_y;
static int32_t s_anim_to_y;
static lv_opa_t s_anim_from_opa;
static lv_opa_t s_anim_to_opa;
static lv_opa_t s_current_opa;
static int32_t s_current_y = NOTIFY_HIDDEN_Y;

/* 上滑手势跟踪。 */
static bool s_swipe_tracking;
static lv_point_t s_swipe_start;

/* ---------------- 前向声明 ---------------- */

/* ---------------- 动画 ---------------- */

/** 以当前动画进度同时设置 Y 与整条透明度；只用条自身的 444x64 区域。 */
static void notify_anim_exec(void *obj, int32_t y)
{
    lv_obj_t *bar = (lv_obj_t *)obj;
    lv_obj_set_y(bar, y);
    s_current_y = y;

    const int32_t den = s_anim_to_y - s_anim_from_y;
    int32_t frac;
    if (den == 0) {
        frac = 1024;
    } else {
        int32_t num = (y - s_anim_from_y) * 1024;
        if (den < 0) num = -num;
        frac = num / (den < 0 ? -den : den);
        if (frac < 0) frac = 0;
        if (frac > 1024) frac = 1024;
    }
    const lv_opa_t opa = (lv_opa_t)((s_anim_from_opa * (1024 - frac) +
                                     s_anim_to_opa * frac) / 1024);
    s_current_opa = opa;
    lv_obj_set_style_opa(bar, opa, 0);
}

/** 取消条上正在运行的位移动画。 */
static void notify_anim_stop(void)
{
    if (s_bar) lv_anim_delete(s_bar, notify_anim_exec);
}

/** 启动 Y+透明度动画；调用方已更新 s_anim_* 与逻辑状态。 */
static void notify_anim_start(int32_t from_y, int32_t to_y,
                              lv_opa_t from_opa, lv_opa_t to_opa,
                              uint32_t duration_ms, lv_anim_path_cb_t path,
                              lv_anim_completed_cb_t completed)
{
    s_anim_from_y = from_y;
    s_anim_to_y = to_y;
    s_anim_from_opa = from_opa;
    s_anim_to_opa = to_opa;
    s_current_y = from_y;
    s_current_opa = from_opa;
    lv_obj_set_y(s_bar, from_y);
    lv_obj_set_style_opa(s_bar, from_opa, 0);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_bar);
    lv_anim_set_values(&a, from_y, to_y);
    lv_anim_set_duration(&a, duration_ms);
    lv_anim_set_path_cb(&a, path);
    lv_anim_set_exec_cb(&a, notify_anim_exec);
    lv_anim_set_completed_cb(&a, completed);
    lv_anim_start(&a);
}

/** 收起动画完成：仍处于收起逻辑状态时才真正 HIDDEN。 */
static void notify_hide_complete(lv_anim_t *a)
{
    (void)a;
    if (s_visible) return; /* 动画途中又展开了，不隐藏 */
    lv_obj_set_y(s_bar, NOTIFY_HIDDEN_Y);
    lv_obj_set_style_opa(s_bar, LV_OPA_TRANSP, 0);
    s_current_y = NOTIFY_HIDDEN_Y;
    s_current_opa = LV_OPA_TRANSP;
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
}

/* ---------------- 自动收起定时器 ---------------- */

static void notify_timer_state(void)
{
    if (!s_timer) return;
    /* 仅在“已展开且未 hold”时需要 100 ms 超时检查。 */
    if (s_visible && !s_hold) lv_timer_resume(s_timer);
    else lv_timer_pause(s_timer);
}

static void notify_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_visible || s_hold) return;
    if ((int32_t)(lv_tick_get() - s_deadline_ms) >= 0) {
        ui_notify_bar_hide(s_id);
    }
}

/* ---------------- 事件回调 ---------------- */

static void notify_button_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (!s_visible) return;
    ui_notify_action_cb_t action = s_action;
    void *data = s_action_data;
    if (action) action(data);
    /* 不在这里强制隐藏：部分事件（例如“关闭提示”）可能只更新内容，
     * 番茄钟的停止回调会自行调用 ui_notify_bar_hide()。 */
}

static void notify_pressed_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_indev_get_point(indev, &s_swipe_start);
    s_swipe_tracking = true;
}

/* 上滑判定：PRESSING 时提前触发（拖动达到阈值即开始收起，不必等松手），
 * RELEASED 时兜底（兼容只产生按下/释放两帧的快速轻扫）。 */
static bool notify_swipe_up_reached(const lv_point_t *p)
{
    const int32_t dx = p->x - s_swipe_start.x;
    const int32_t dy = p->y - s_swipe_start.y;
    const int32_t abs_dx = dx < 0 ? -dx : dx;
    const int32_t abs_dy = dy < 0 ? -dy : dy;
    return dy <= -NOTIFY_SWIPE_DIST && abs_dy > abs_dx;
}

static void notify_pressing_cb(lv_event_t *e)
{
    (void)e;
    if (!s_swipe_tracking) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (notify_swipe_up_reached(&p)) {
        /* 一旦触发收起即停止跟踪，后续 release 不再重复调用 hide。 */
        s_swipe_tracking = false;
        ui_notify_bar_hide(s_id);
    }
}

static void notify_released_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (!s_swipe_tracking) return;
    s_swipe_tracking = false;
    if (code == LV_EVENT_PRESS_LOST) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    /* 只识别“明显向上”的滑动；hold 不阻止手动上滑收起。 */
    if (notify_swipe_up_reached(&p)) {
        ui_notify_bar_hide(s_id);
    }
}

/* ---------------- 公共接口 ---------------- */

void ui_notify_bar_create(void)
{
    if (s_bar) return;

    /* 独立挂在 lv_layer_top()：永远高于主屏幕上的状态栏/页面/锁屏/面板；
     * layer_top 自身不可点击，条外触摸直接穿透到下层 UI。 */
    s_bar = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_bar, NOTIFY_WIDTH, NOTIFY_HEIGHT);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, NOTIFY_HIDDEN_Y);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_bar, UI_COLOR_TEXT, 0);
    lv_obj_set_style_border_opa(s_bar, LV_OPA_20, 0);
    lv_obj_set_style_border_width(s_bar, 1, 0);
    lv_obj_set_style_radius(s_bar, NOTIFY_RADIUS, 0);
    lv_obj_set_style_pad_all(s_bar, 0, 0);
    lv_obj_set_style_shadow_width(s_bar, 0, 0);
    lv_obj_set_style_opa(s_bar, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_bar, notify_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_bar, notify_pressing_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_bar, notify_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_bar, notify_released_cb, LV_EVENT_PRESS_LOST, NULL);

    /* 左侧事件图标：字体自带 BELL（U+F0F3），白色 26px。 */
    s_icon = lv_label_create(s_bar);
    lv_label_set_text(s_icon, LV_SYMBOL_BELL);
    lv_obj_set_style_text_color(s_icon, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_icon, &lv_font_montserrat_26, 0);
    lv_obj_align(s_icon, LV_ALIGN_LEFT_MID, 18, 0);

    /* 事件文字：18px 全字库保证中文/全角标点齐全；不可点击，触摸由
     * 外层 s_bar 接收，用于上滑收起。 */
    s_text = lv_label_create(s_bar);
    lv_label_set_text(s_text, "");
    lv_obj_set_style_text_color(s_text, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_text, ui_font_18(), 0);
    lv_label_set_long_mode(s_text, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_text, 280);
    lv_obj_align(s_text, LV_ALIGN_LEFT_MID, 58, 0);

    /* 最右侧可选按键：沿用弹窗按键的 20% 白底 + 按下提亮/白描边风格。
     * EVENT_BUBBLE 让从按键开始的拖动也冒泡到 s_bar 以支持上滑收起。 */
    s_button = lv_button_create(s_bar);
    lv_obj_set_size(s_button, 80, 48);
    lv_obj_align(s_button, LV_ALIGN_RIGHT_MID, -12, 0);
    lv_obj_set_style_bg_color(s_button, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(s_button, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_button, 0, 0);
    lv_obj_set_style_radius(s_button, 12, 0);
    lv_obj_set_style_border_width(s_button, 0, 0);
    ui_apply_pressed_style(s_button);
    lv_obj_add_flag(s_button, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_button, notify_button_clicked_cb, LV_EVENT_CLICKED,
                        NULL);
    s_button_label = lv_label_create(s_button);
    lv_label_set_text(s_button_label, "");
    lv_obj_set_style_text_color(s_button_label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_button_label, ui_font_18(), 0);
    lv_obj_center(s_button_label);
    lv_obj_add_flag(s_button, LV_OBJ_FLAG_HIDDEN);

    s_timer = lv_timer_create(notify_timer_cb, NOTIFY_POLL_MS, NULL);
    if (s_timer) lv_timer_pause(s_timer);

    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
    s_hold = false;
    s_id = 0;
}

void ui_notify_bar_show(uint32_t id, const char *icon_symbol,
                        const char *text, const char *button_label,
                        ui_notify_action_cb_t action, void *action_data,
                        bool hold)
{
    if (!s_bar) return;

    const bool was_visible = s_visible;
    /* 更新内容；LVGL label 会复制文本，调用方的临时字符串安全。 */
    lv_label_set_text(s_icon, icon_symbol ? icon_symbol : LV_SYMBOL_BELL);
    lv_label_set_text(s_text, text ? text : "");
    const bool has_button = (button_label && button_label[0] != '\0' &&
                             action != NULL);
    if (has_button) {
        lv_label_set_text(s_button_label, button_label);
        lv_obj_remove_flag(s_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(s_text, 280);
    } else {
        lv_obj_add_flag(s_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(s_text, 370);
    }
    s_action = action;
    s_action_data = action_data;
    s_id = id;
    s_hold = hold;
    s_deadline_ms = hold ? 0 : (lv_tick_get() + NOTIFY_AUTO_HIDE_MS);

    if (was_visible) {
        /* 已展开：仅更新内容和保持状态，不重复展开动画/震动。 */
        notify_timer_state();
        return;
    }

    /* 从收起/收起动画中途重新展开：取消旧动画，从当前可见位置起步。 */
    notify_anim_stop();
    const bool was_hidden_obj = lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    int32_t from_y = was_hidden_obj ? NOTIFY_HIDDEN_Y : lv_obj_get_y(s_bar);
    lv_opa_t from_opa = was_hidden_obj ? LV_OPA_TRANSP : s_current_opa;
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    s_visible = true;
    s_swipe_tracking = false;

    notify_anim_start(from_y, NOTIFY_TOP_Y, from_opa, LV_OPA_COVER,
                      NOTIFY_SHOW_MS, UI_ANIM_PATH, NULL);
    notify_timer_state();
    /* 展开震动：一长一短，每次从收起状态重新展开只播一次。 */
    haptic_play(HAPTIC_EVENT_NOTIFY);
}

void ui_notify_bar_set_hold(uint32_t id, bool hold)
{
    if (!s_bar || !s_visible || id != s_id) return;
    if (s_hold == hold) return;
    s_hold = hold;
    if (!hold) {
        /* 保持解除后给用户完整的 3 秒阅读时间，而不是沿用展开时已经
         * 超过的旧截止时间。 */
        s_deadline_ms = lv_tick_get() + NOTIFY_AUTO_HIDE_MS;
    } else {
        s_deadline_ms = 0;
    }
    notify_timer_state();
}

void ui_notify_bar_hide(uint32_t id)
{
    if (!s_bar) return;
    if (id != 0 && s_id != id) return;
    if (!s_visible) return;

    s_visible = false;
    s_swipe_tracking = false;
    s_hold = false;
    notify_timer_state();
    notify_anim_stop();

    if (lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN)) return;
    notify_anim_start(lv_obj_get_y(s_bar), NOTIFY_HIDDEN_Y, s_current_opa,
                      LV_OPA_TRANSP, NOTIFY_HIDE_MS, lv_anim_path_ease_in,
                      notify_hide_complete);
}

bool ui_notify_bar_is_visible(void)
{
    return s_visible;
}

uint32_t ui_notify_bar_current_id(void)
{
    return s_id;
}
