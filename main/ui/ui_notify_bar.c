/**
 * @file ui_notify_bar.c
 * @brief 全局通知栏实现（支持多条通知同时堆叠）。
 *
 * 结构：
 *   lv_layer_top()
 *     └─ s_layer（全屏透明、不可点击容器；不影响下层页面触摸）
 *         └─ s_slots[0..3]（预创建 4 条通知，每条独立含：）
 *             └─ bar（444x96 圆角矩形，圆角 24）
 *                 ├─ icon   左侧事件图标（FontAwesome 26px 符号）
 *                 ├─ text   18px 全字库事件文字（自动省略）
 *                 └─ button 最右侧可选按键（白字 + 20% 白底圆角，80x48）
 *
 * 堆叠布局：
 *   s_order[0..count-1] 保存当前可见通知，下标 0 为最新（最上方）。
 *   第 i 条的 Y 坐标固定为 NOTIFY_TOP_Y + i*(NOTIFY_HEIGHT+NOTIFY_GAP)，
 *   即 8 / 112 / 216 / 320；4 条总高 416px，不超出 460px 屏幕。
 *   - 新通知插入到顶部：新条从屏幕上方滑入到 y=8（300ms ease-out），
 *     所有旧通知同步向下移动到各自新下标位置（260ms ease-out）。
 *   - 任一通知收起：立即从 s_order 移除，其余通知同时向上移动到新下标
 *     位置（260ms ease-out）；被收起的条从当前位置向上滑出并渐隐
 *     （240ms ease-in）。因此收起后旧通知会回到更靠上的原位。
 *   - 4 条槽位全部占用时再来新通知：最底部最旧的一条立即收起让位。
 *   - 同一 id 已显示时只更新文字/按键/hold，不重新插入或改变堆叠顺序。
 *
 * 动画：每条通知独立的 lv_anim（var=slot）以 0..1024 进度同时插值 Y 与
 * 整条透明度；快速连续 show/hide 时取消旧动画并从当前实际位置起步。
 *
 * 触摸：每个 bar 可点击，条外由非点击 s_layer 穿透到下层；条内记录按下
 * 坐标，拖动中一旦上移 >=20px 且 |dy|>|dx| 即收起该条（松手再兜底判断）。
 * 按键自身带 EVENT_BUBBLE，因此从按键上开始的拖动也能被该条感知。
 *
 * 自动收起：单只 100ms lv_timer 遍历所有条；hold 的条不超时；无任何
 * 需要计时的条时暂停定时器（light-sleep 期间 lv_tick 仍随 esp_timer
 * 前进，唤醒后会立即按超时收起）。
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
#define NOTIFY_GAP            8
#define NOTIFY_RADIUS         24
#define NOTIFY_SHOW_MS        300
#define NOTIFY_SHIFT_MS       260
#define NOTIFY_HIDE_MS        240
#define NOTIFY_AUTO_HIDE_MS   3000
#define NOTIFY_POLL_MS        100
/* 上滑收起判定：与主屏幕 40px 手势阈值错开，避免轻点按钮的细小抖动；
 * 条高 96px 时 20px 上滑即可收起。 */
#define NOTIFY_SWIPE_DIST     20
/* 同时存在的最多通知条数：4 条 + 3 个间距 + 顶部 8px = 416px。 */
#define NOTIFY_SLOT_COUNT     4

/* 隐藏位置（完全在屏幕上方之外）。 */
#define NOTIFY_HIDDEN_Y       (-(int32_t)(NOTIFY_HEIGHT + NOTIFY_TOP_Y))

typedef struct notify_slot {
    lv_obj_t *bar;
    lv_obj_t *icon;
    lv_obj_t *text;
    lv_obj_t *button;
    lv_obj_t *button_label;

    uint32_t id;
    bool visible;        /**< 逻辑展开状态（展开动画开始 true，收起开始 false） */
    bool hiding;         /**< 正在执行收起动画（已不在 s_order 中） */
    bool hold;           /**< true 时禁止该条自动收起 */
    uint32_t deadline_ms;/**< 该条自动收起截止 lv_tick；hold 时无效 */
    ui_notify_action_cb_t action;
    void *action_data;

    /* 当前实际姿态（动画每帧更新；用于中断后从当前位置继续）。 */
    int32_t cur_y;
    lv_opa_t cur_opa;

    /* 当前动画起止值。 */
    int32_t anim_from_y;
    int32_t anim_to_y;
    lv_opa_t anim_from_opa;
    lv_opa_t anim_to_opa;
    bool anim_hide_after; /**< 动画完成后执行隐藏收尾 */

    /* 该条独立的上滑手势跟踪。 */
    bool swipe_tracking;
    lv_point_t swipe_start;
} notify_slot_t;

static lv_obj_t *s_layer;
static lv_timer_t *s_timer;
static notify_slot_t s_slots[NOTIFY_SLOT_COUNT];
/* 可见通知顺序：s_order[0] 为最上方（最新）。 */
static notify_slot_t *s_order[NOTIFY_SLOT_COUNT];
static int s_order_count;

/* ---------------- 前向声明 ---------------- */
static void notify_update_timer(void);
static void notify_slot_hide_ptr(notify_slot_t *slot);

/* ---------------- 顺序与位置辅助 ---------------- */
static int32_t notify_y_for_index(int index)
{
    return NOTIFY_TOP_Y + (int32_t)index * (NOTIFY_HEIGHT + NOTIFY_GAP);
}

static int notify_order_index(const notify_slot_t *slot)
{
    for (int i = 0; i < s_order_count; ++i) {
        if (s_order[i] == slot) return i;
    }
    return -1;
}

static void notify_order_remove(notify_slot_t *slot)
{
    int idx = notify_order_index(slot);
    if (idx < 0) return;
    for (int i = idx; i + 1 < s_order_count; ++i) s_order[i] = s_order[i + 1];
    s_order[--s_order_count] = NULL;
}

static void notify_order_insert_top(notify_slot_t *slot)
{
    if (s_order_count >= NOTIFY_SLOT_COUNT) return;
    for (int i = s_order_count; i > 0; --i) s_order[i] = s_order[i - 1];
    s_order[0] = slot;
    s_order_count++;
}

/* ---------------- 单条动画 ---------------- */
static void notify_slot_apply_pose(notify_slot_t *slot, int32_t y,
                                   lv_opa_t opa)
{
    slot->cur_y = y;
    slot->cur_opa = opa;
    lv_obj_set_y(slot->bar, y);
    lv_obj_set_style_opa(slot->bar, opa, 0);
}

/** 以 0..1024 进度同时插值 Y 与整条透明度。 */
static void notify_slot_anim_exec(void *var, int32_t p)
{
    notify_slot_t *slot = (notify_slot_t *)var;
    if (!slot) return;
    if (p < 0) p = 0;
    if (p > 1024) p = 1024;
    const int32_t dy = slot->anim_to_y - slot->anim_from_y;
    const int32_t dopa = (int32_t)slot->anim_to_opa -
                         (int32_t)slot->anim_from_opa;
    const int32_t y = slot->anim_from_y + (dy * p) / 1024;
    const int32_t opa = (int32_t)slot->anim_from_opa + (dopa * p) / 1024;
    notify_slot_apply_pose(slot, y, (lv_opa_t)opa);
}

static void notify_slot_mark_hidden(notify_slot_t *slot)
{
    slot->visible = false;
    slot->hiding = false;
    slot->hold = false;
    slot->swipe_tracking = false;
    slot->id = 0;
    notify_slot_apply_pose(slot, NOTIFY_HIDDEN_Y, LV_OPA_TRANSP);
    lv_obj_add_flag(slot->bar, LV_OBJ_FLAG_HIDDEN);
    notify_update_timer();
}

static void notify_slot_force_finish_hide(notify_slot_t *slot)
{
    lv_anim_delete(slot, notify_slot_anim_exec);
    notify_slot_mark_hidden(slot);
}

static void notify_slot_anim_completed(lv_anim_t *a)
{
    notify_slot_t *slot = (notify_slot_t *)lv_anim_get_user_data(a);
    if (!slot) return;
    slot->cur_y = slot->anim_to_y;
    slot->cur_opa = slot->anim_to_opa;
    lv_obj_set_y(slot->bar, slot->anim_to_y);
    lv_obj_set_style_opa(slot->bar, slot->anim_to_opa, 0);
    if (slot->anim_hide_after) notify_slot_mark_hidden(slot);
}

/**
 * 启动单条 Y+透明度动画。
 * @param hide_after 动画完成后把该条标记为隐藏并释放槽位
 */
static void notify_slot_animate(notify_slot_t *slot, int32_t to_y,
                                lv_opa_t to_opa, uint32_t duration_ms,
                                lv_anim_path_cb_t path, bool hide_after)
{
    if (!slot || !slot->bar) return;
    lv_anim_delete(slot, notify_slot_anim_exec);
    slot->anim_from_y = slot->cur_y;
    slot->anim_to_y = to_y;
    slot->anim_from_opa = slot->cur_opa;
    slot->anim_to_opa = to_opa;
    slot->anim_hide_after = hide_after;

    if (hide_after && slot->cur_y == NOTIFY_HIDDEN_Y &&
        slot->cur_opa == LV_OPA_TRANSP) {
        notify_slot_mark_hidden(slot);
        return;
    }
    if (slot->cur_y == to_y && slot->cur_opa == to_opa && !hide_after) {
        return;
    }
    if (duration_ms == 0U) {
        notify_slot_apply_pose(slot, to_y, to_opa);
        if (hide_after) notify_slot_mark_hidden(slot);
        return;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, slot);
    lv_anim_set_values(&a, 0, 1024);
    lv_anim_set_duration(&a, duration_ms);
    lv_anim_set_path_cb(&a, path);
    lv_anim_set_exec_cb(&a, notify_slot_anim_exec);
    lv_anim_set_completed_cb(&a, notify_slot_anim_completed);
    lv_anim_set_user_data(&a, slot);
    lv_anim_start(&a);
}

/* ---------------- 自动收起定时器 ---------------- */
static void notify_update_timer(void)
{
    if (!s_timer) return;
    bool need = false;
    for (int i = 0; i < NOTIFY_SLOT_COUNT; ++i) {
        if (s_slots[i].visible && !s_slots[i].hold) {
            need = true;
            break;
        }
    }
    if (need) lv_timer_resume(s_timer);
    else lv_timer_pause(s_timer);
}

static void notify_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    const uint32_t now = lv_tick_get();
    notify_slot_t *expired[NOTIFY_SLOT_COUNT];
    int n = 0;
    for (int i = 0; i < s_order_count; ++i) {
        notify_slot_t *sl = s_order[i];
        if (!sl->visible || sl->hold) continue;
        if ((int32_t)(now - sl->deadline_ms) >= 0) {
            expired[n++] = sl;
        }
    }
    for (int k = 0; k < n; ++k) notify_slot_hide_ptr(expired[k]);
    notify_update_timer();
}

/* ---------------- 收起 ---------------- */
/** 收起某一条：从堆叠中移除，其余条上移补位，自身向上滑出。 */
static void notify_slot_hide_ptr(notify_slot_t *slot)
{
    if (!slot || !slot->visible) return;
    slot->visible = false;
    slot->hiding = true;
    slot->hold = false;
    slot->swipe_tracking = false;
    notify_order_remove(slot);

    /* 其余可见通知同时上移到各自新下标对应的 Y 坐标。 */
    for (int i = 0; i < s_order_count; ++i) {
        notify_slot_t *other = s_order[i];
        const int32_t target = notify_y_for_index(i);
        if (other->cur_y != target || other->cur_opa != LV_OPA_COVER) {
            notify_slot_animate(other, target, LV_OPA_COVER, NOTIFY_SHIFT_MS,
                                lv_anim_path_ease_out, false);
        }
    }

    if (slot->cur_y == NOTIFY_HIDDEN_Y && slot->cur_opa == LV_OPA_TRANSP) {
        notify_slot_force_finish_hide(slot);
    } else {
        notify_slot_animate(slot, NOTIFY_HIDDEN_Y, LV_OPA_TRANSP,
                            NOTIFY_HIDE_MS, lv_anim_path_ease_in, true);
    }
    notify_update_timer();
}

/* ---------------- 内容与事件回调 ---------------- */
static void notify_slot_update_content(notify_slot_t *slot,
                                       const char *icon_symbol,
                                       const char *text,
                                       const char *button_label,
                                       ui_notify_action_cb_t action,
                                       void *action_data, bool hold)
{
    lv_label_set_text(slot->icon, icon_symbol ? icon_symbol : LV_SYMBOL_BELL);
    lv_label_set_text(slot->text, text ? text : "");
    const bool has_button = (button_label && button_label[0] != '\0' &&
                             action != NULL);
    if (has_button) {
        lv_label_set_text(slot->button_label, button_label);
        lv_obj_remove_flag(slot->button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(slot->text, 280);
    } else {
        lv_obj_add_flag(slot->button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(slot->text, 370);
    }
    slot->action = action;
    slot->action_data = action_data;
    slot->hold = hold;
    slot->deadline_ms = hold ? 0 : (lv_tick_get() + NOTIFY_AUTO_HIDE_MS);
}

/** 按键点击：只调用该条回调，由回调决定是否隐藏自身。 */
static void notify_button_clicked_cb(lv_event_t *e)
{
    notify_slot_t *slot = (notify_slot_t *)lv_event_get_user_data(e);
    if (!slot || !slot->visible) return;
    ui_notify_action_cb_t action = slot->action;
    void *data = slot->action_data;
    if (action) action(data);
}

static bool notify_swipe_up_reached(const notify_slot_t *slot,
                                    const lv_point_t *p)
{
    const int32_t dx = p->x - slot->swipe_start.x;
    const int32_t dy = p->y - slot->swipe_start.y;
    const int32_t abs_dx = dx < 0 ? -dx : dx;
    const int32_t abs_dy = dy < 0 ? -dy : dy;
    return dy <= -NOTIFY_SWIPE_DIST && abs_dy > abs_dx;
}

static void notify_bar_pressed_cb(lv_event_t *e)
{
    notify_slot_t *slot = (notify_slot_t *)lv_event_get_user_data(e);
    if (!slot || !slot->visible) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_indev_get_point(indev, &slot->swipe_start);
    slot->swipe_tracking = true;
}

static void notify_bar_pressing_cb(lv_event_t *e)
{
    notify_slot_t *slot = (notify_slot_t *)lv_event_get_user_data(e);
    if (!slot || !slot->visible || !slot->swipe_tracking) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (notify_swipe_up_reached(slot, &p)) {
        /* 拖动达到阈值立即收起该条，不必等松手。 */
        slot->swipe_tracking = false;
        notify_slot_hide_ptr(slot);
    }
}

static void notify_bar_released_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    notify_slot_t *slot = (notify_slot_t *)lv_event_get_user_data(e);
    if (!slot || !slot->swipe_tracking) return;
    slot->swipe_tracking = false;
    if (code == LV_EVENT_PRESS_LOST) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (notify_swipe_up_reached(slot, &p)) {
        notify_slot_hide_ptr(slot);
    }
}

/* ---------------- 创建 ---------------- */
static void notify_create_slot(notify_slot_t *slot)
{
    memset(slot, 0, sizeof(*slot));
    slot->cur_y = NOTIFY_HIDDEN_Y;
    slot->cur_opa = LV_OPA_TRANSP;

    slot->bar = lv_obj_create(s_layer);
    lv_obj_set_size(slot->bar, NOTIFY_WIDTH, NOTIFY_HEIGHT);
    lv_obj_set_pos(slot->bar, (UI_HOR_RES - NOTIFY_WIDTH) / 2, NOTIFY_HIDDEN_Y);
    lv_obj_set_style_bg_color(slot->bar, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(slot->bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(slot->bar, UI_COLOR_TEXT, 0);
    lv_obj_set_style_border_opa(slot->bar, LV_OPA_20, 0);
    lv_obj_set_style_border_width(slot->bar, 1, 0);
    lv_obj_set_style_radius(slot->bar, NOTIFY_RADIUS, 0);
    lv_obj_set_style_pad_all(slot->bar, 0, 0);
    lv_obj_set_style_shadow_width(slot->bar, 0, 0);
    lv_obj_set_style_opa(slot->bar, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(slot->bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(slot->bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(slot->bar, notify_bar_pressed_cb, LV_EVENT_PRESSED,
                        slot);
    lv_obj_add_event_cb(slot->bar, notify_bar_pressing_cb, LV_EVENT_PRESSING,
                        slot);
    lv_obj_add_event_cb(slot->bar, notify_bar_released_cb, LV_EVENT_RELEASED,
                        slot);
    lv_obj_add_event_cb(slot->bar, notify_bar_released_cb,
                        LV_EVENT_PRESS_LOST, slot);

    slot->icon = lv_label_create(slot->bar);
    lv_label_set_text(slot->icon, LV_SYMBOL_BELL);
    lv_obj_set_style_text_color(slot->icon, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(slot->icon, &lv_font_montserrat_26, 0);
    lv_obj_align(slot->icon, LV_ALIGN_LEFT_MID, 18, 0);

    slot->text = lv_label_create(slot->bar);
    lv_label_set_text(slot->text, "");
    lv_obj_set_style_text_color(slot->text, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(slot->text, ui_font_18(), 0);
    lv_label_set_long_mode(slot->text, LV_LABEL_LONG_DOT);
    lv_obj_set_width(slot->text, 280);
    lv_obj_align(slot->text, LV_ALIGN_LEFT_MID, 58, 0);

    slot->button = lv_button_create(slot->bar);
    lv_obj_set_size(slot->button, 80, 48);
    lv_obj_align(slot->button, LV_ALIGN_RIGHT_MID, -12, 0);
    lv_obj_set_style_bg_color(slot->button, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(slot->button, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(slot->button, 0, 0);
    lv_obj_set_style_radius(slot->button, 12, 0);
    lv_obj_set_style_border_width(slot->button, 0, 0);
    ui_apply_pressed_style(slot->button);
    lv_obj_add_flag(slot->button, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(slot->button, notify_button_clicked_cb,
                        LV_EVENT_CLICKED, slot);
    slot->button_label = lv_label_create(slot->button);
    lv_label_set_text(slot->button_label, "");
    lv_obj_set_style_text_color(slot->button_label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(slot->button_label, ui_font_18(), 0);
    lv_obj_center(slot->button_label);
    lv_obj_add_flag(slot->button, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(slot->bar, LV_OBJ_FLAG_HIDDEN);
}

void ui_notify_bar_create(void)
{
    if (s_layer) return;

    /* 通知专用容器：必须非点击，条外触摸才能穿透到下层页面。 */
    s_layer = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_layer);
    lv_obj_set_size(s_layer, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_layer, 0, 0);
    lv_obj_set_style_bg_opa(s_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_layer, 0, 0);
    lv_obj_set_style_pad_all(s_layer, 0, 0);
    lv_obj_remove_flag(s_layer, LV_OBJ_FLAG_SCROLLABLE |
                                   LV_OBJ_FLAG_CLICKABLE |
                                   LV_OBJ_FLAG_EVENT_BUBBLE);

    for (int i = 0; i < NOTIFY_SLOT_COUNT; ++i) {
        notify_create_slot(&s_slots[i]);
    }
    s_order_count = 0;

    s_timer = lv_timer_create(notify_timer_cb, NOTIFY_POLL_MS, NULL);
    if (s_timer) lv_timer_pause(s_timer);
}

/* ---------------- 新通知入栈 ---------------- */
static notify_slot_t *notify_alloc_slot(void)
{
    for (int i = 0; i < NOTIFY_SLOT_COUNT; ++i) {
        if (!s_slots[i].visible && !s_slots[i].hiding) return &s_slots[i];
    }
    /* 有正在收起动画中的槽位：立即完成隐藏后复用。 */
    for (int i = 0; i < NOTIFY_SLOT_COUNT; ++i) {
        if (s_slots[i].hiding) {
            notify_slot_force_finish_hide(&s_slots[i]);
            return &s_slots[i];
        }
    }
    /* 4 条全部可见：立即收起最底部（最旧）的一条让位。 */
    if (s_order_count > 0) {
        notify_slot_t *oldest = s_order[s_order_count - 1];
        notify_order_remove(oldest);
        notify_slot_force_finish_hide(oldest);
        return oldest;
    }
    return &s_slots[0]; /* 理论不可达，防御 */
}

static void notify_show_new(uint32_t id, const char *icon_symbol,
                            const char *text, const char *button_label,
                            ui_notify_action_cb_t action, void *action_data,
                            bool hold)
{
    /* 同 id 的旧条若正在收起，先立即结束隐藏，避免同时出现两条同 id。 */
    for (int i = 0; i < NOTIFY_SLOT_COUNT; ++i) {
        if (s_slots[i].hiding && s_slots[i].id == id) {
            notify_slot_force_finish_hide(&s_slots[i]);
        }
    }

    notify_slot_t *slot = notify_alloc_slot();
    notify_slot_update_content(slot, icon_symbol, text, button_label,
                               action, action_data, hold);
    slot->id = id;
    slot->hiding = false;
    slot->swipe_tracking = false;

    notify_order_insert_top(slot);
    slot->visible = true;

    /* 新条从屏幕上方、透明度 0 滑入最上方 y=NOTIFY_TOP_Y。 */
    lv_anim_delete(slot, notify_slot_anim_exec);
    notify_slot_apply_pose(slot, NOTIFY_HIDDEN_Y, LV_OPA_TRANSP);
    lv_obj_remove_flag(slot->bar, LV_OBJ_FLAG_HIDDEN);
    /* 仅调整通知容器内部的层次，保证滑入时新条盖在旧条之上；不会越到
     * 同层的电源/OTA 模态弹窗上方。 */
    lv_obj_move_foreground(slot->bar);

    /* 旧条让位：所有已有通知按新下标下移一条。 */
    for (int i = 1; i < s_order_count; ++i) {
        notify_slot_t *other = s_order[i];
        const int32_t target = notify_y_for_index(i);
        if (other->cur_y != target || other->cur_opa != LV_OPA_COVER) {
            notify_slot_animate(other, target, LV_OPA_COVER, NOTIFY_SHIFT_MS,
                                lv_anim_path_ease_out, false);
        }
    }
    notify_slot_animate(slot, notify_y_for_index(0), LV_OPA_COVER,
                        NOTIFY_SHOW_MS, UI_ANIM_PATH, false);
    notify_update_timer();
    /* 每条新通知展开只播一次一长一短震动。 */
    haptic_play(HAPTIC_EVENT_NOTIFY);
}

void ui_notify_bar_show(uint32_t id, const char *icon_symbol,
                        const char *text, const char *button_label,
                        ui_notify_action_cb_t action, void *action_data,
                        bool hold)
{
    if (!s_layer) return;

    /* 相同 id 已显示：原地更新内容/hold，不改变堆叠顺序，不重复震动。 */
    for (int i = 0; i < s_order_count; ++i) {
        if (s_order[i]->id == id) {
            notify_slot_update_content(s_order[i], icon_symbol, text,
                                       button_label, action, action_data, hold);
            notify_update_timer();
            return;
        }
    }
    notify_show_new(id, icon_symbol, text, button_label, action, action_data,
                    hold);
}

void ui_notify_bar_set_hold(uint32_t id, bool hold)
{
    if (!s_layer) return;
    for (int i = 0; i < s_order_count; ++i) {
        notify_slot_t *slot = s_order[i];
        if (slot->id != id) continue;
        if (slot->hold == hold) return;
        slot->hold = hold;
        if (!hold) slot->deadline_ms = lv_tick_get() + NOTIFY_AUTO_HIDE_MS;
        else slot->deadline_ms = 0;
        notify_update_timer();
        return;
    }
}

void ui_notify_bar_hide(uint32_t id)
{
    if (!s_layer) return;
    if (id == 0) {
        while (s_order_count > 0) {
            notify_slot_t *slot = s_order[0];
            notify_slot_hide_ptr(slot);
        }
        return;
    }
    for (int i = 0; i < s_order_count; ++i) {
        if (s_order[i]->id == id) {
            notify_slot_hide_ptr(s_order[i]);
            return;
        }
    }
}

bool ui_notify_bar_is_visible(void)
{
    return s_layer != NULL && s_order_count > 0;
}

bool ui_notify_bar_is_showing(uint32_t id)
{
    if (!s_layer || id == 0) return false;
    for (int i = 0; i < s_order_count; ++i) {
        if (s_order[i]->id == id) return true;
    }
    return false;
}

uint32_t ui_notify_bar_current_id(void)
{
    if (!s_layer || s_order_count == 0) return 0;
    return s_order[0]->id;
}
