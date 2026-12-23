/**
 * @file ui_wifi_settings.c
 * @brief Wi-Fi 配网子页 + 密码输入弹窗 + 底部动画键盘。
 *
 * 维护约定：
 * - 页面布局与蓝牙设置子页一致：顶部开关、已保存网络卡片、状态行、
 *   可滚动扫描列表；只改文字/颜色，不重建对象，不改变设置主页布局；
 * - 本页不直接访问 SDIO/Wi-Fi 协议栈/Flash，全部状态来自 wifi_audio.h；
 * - 蓝牙/Wi-Fi 互斥由 wifi_audio/bt_audio 后端执行，退出页面时刷新设置
 *   主页两个入口配色；开关切换时立即刷新两入口；
 * - 密码弹窗位于 lv_layer_top，样式中性深灰+白色描边+18 号全字库，与
 *   关机/取消配对弹窗一致；键盘为 LVGL 自带 lv_keyboard，仅覆盖底部；
 * - 键盘展开/收起与弹窗上移/下移都用 220ms ease-out 动画，禁止瞬移；
 *   点击键盘外任意区域只收起键盘，弹窗保持打开并回落居中；
 * - 所有 LVGL 访问都在调用方/定时器的 LVGL 锁内完成。
 */

#include "ui_wifi_settings.h"
#include "wifi_audio.h"
#include "ui_fonts.h"
#include "ui_settings.h"
#include "haptic.h"

#include <stdio.h>
#include <string.h>

/* ============================ 页面尺寸 ============================ */
#define SWITCH_ROW_W   380
#define SWITCH_ROW_H   76
#define SWITCH_ROW_X   ((UI_HOR_RES - SWITCH_ROW_W) / 2)
#define SWITCH_ROW_Y   60
#define SWITCH_W       110
#define SWITCH_H       56

#define SAVED_ROW_X    40
#define SAVED_ROW_Y    144
#define SAVED_ROW_W    380
#define SAVED_ROW_H    64

#define STATUS_Y       212
#define WIFI_LIST_X         30
#define WIFI_LIST_Y         238
#define WIFI_LIST_W         (UI_HOR_RES - WIFI_LIST_X * 2)
#define WIFI_LIST_H         (UI_VER_RES - WIFI_LIST_Y - 10)

#define ROW_H          64
#define ROW_GAP        8
#define WIFI_UI_ROWS   WIFI_AUDIO_MAX_DEVICES
#define NOTICE_MS      2000

/* ======================== 密码弹窗与键盘布局 ======================== */
/* 关机弹窗风格卡片 382x260，水平居中；无键盘时垂直居中 (y=100)。
 * 键盘高度 196、从屏幕底部滑入（顶边 y=264）；弹窗上移到 y=4 后底边
 * 264 与键盘顶边衔接，避免遮挡输入栏和按钮。 */
#define DIALOG_W        382
#define DIALOG_H        260
#define DIALOG_X        ((UI_HOR_RES - DIALOG_W) / 2)
#define DIALOG_BASE_Y   ((UI_VER_RES - DIALOG_H) / 2)
#define DIALOG_RAISE_Y  4
#define KB_HEIGHT       196
#define KB_SHOW_Y       (UI_VER_RES - KB_HEIGHT)
#define DIALOG_ANIM_MS  220
/* 输入光标闪烁半周期（ms）：与主题默认 400ms 接近，清晰可辨。 */
#define INPUT_CURSOR_BLINK_MS 500U

/* ============================ 页面对象 ============================ */
static lv_obj_t *s_page;
static lv_obj_t *s_back;
static lv_obj_t *s_saved_row;
static lv_obj_t *s_saved_icon;
static lv_obj_t *s_saved_label;
static lv_obj_t *s_power_switch;
static lv_obj_t *s_status;
static lv_obj_t *s_list;
static lv_obj_t *s_empty;
static lv_timer_t *s_timer;
static bool s_visible;

static bool s_saved_valid;
static char s_saved_display[WIFI_AUDIO_SSID_MAX + 8];

/* 取消保存确认弹窗（与蓝牙取消配对弹窗同风格）。 */
static lv_obj_t *s_forget_overlay;
static lv_obj_t *s_forget_hint;
static lv_obj_t *s_forget_confirm;
static lv_obj_t *s_forget_cancel;
static bool s_saved_long_pressed;

/* 扫描结果行池。 */
typedef struct {
    lv_obj_t *row;
    lv_obj_t *label;
    char ssid[WIFI_AUDIO_SSID_MAX];
    int8_t rssi;
    uint8_t authmode;
} wifi_ui_row_t;
static wifi_ui_row_t s_rows[WIFI_UI_ROWS];

/* 连接弹窗 + 底部键盘。 */
static lv_obj_t *s_conn_overlay;
static lv_obj_t *s_conn_card;
static lv_obj_t *s_conn_title;
static lv_obj_t *s_ssid_ta;
static lv_obj_t *s_pass_ta;
static lv_obj_t *s_conn_cancel;
static lv_obj_t *s_conn_confirm;
static lv_obj_t *s_kb;
static bool s_kb_visible;
static bool s_kb_close_after;

static char s_notice[64];
static uint32_t s_notice_tick;

static void refresh_all(void);

/* ============================ 动画与返回 ============================ */

static void anim_x(void *obj, int32_t x)
{
    lv_obj_set_x((lv_obj_t *)obj, x);
}

static void anim_y(void *obj, int32_t y)
{
    lv_obj_set_y((lv_obj_t *)obj, y);
}

static void hidden(lv_anim_t *anim)
{
    (void)anim;
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
    /* 子页开关可能改变 Wi-Fi 开关，且打开 Wi-Fi 会互斥关闭蓝牙；
     * 退出后同步设置主页两个入口配色。 */
    ui_settings_refresh_wifi();
    ui_settings_refresh_bluetooth();
}

static void slide_out(void)
{
    lv_anim_delete(s_page, anim_x);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_page);
    lv_anim_set_values(&a, lv_obj_get_x(s_page), UI_HOR_RES);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, anim_x);
    lv_anim_set_completed_cb(&a, hidden);
    lv_anim_start(&a);
}

static void animate_y(lv_obj_t *obj, int32_t target, uint32_t ms,
                      lv_anim_completed_cb_t done)
{
    if (!obj) return;
    lv_anim_delete(obj, anim_y);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, lv_obj_get_y(obj), target);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, anim_y);
    if (done) lv_anim_set_completed_cb(&a, done);
    lv_anim_start(&a);
}

/* ============================ 状态刷新 ============================ */

static void set_notice(const char *text)
{
    if (!text) text = "";
    snprintf(s_notice, sizeof(s_notice), "%s", text);
    s_notice_tick = lv_tick_get();
}

static void refresh_status(void)
{
    bool on = wifi_audio_is_enabled();
    if (on) lv_obj_add_state(s_power_switch, LV_STATE_CHECKED);
    else    lv_obj_remove_state(s_power_switch, LV_STATE_CHECKED);

    const char *text = "";
    bool highlight = false;
    char buf[WIFI_AUDIO_SSID_MAX + 16];

    if (s_notice[0] && lv_tick_elaps(s_notice_tick) < NOTICE_MS) {
        text = s_notice;
    } else if (s_notice[0]) {
        s_notice[0] = '\0';
    }

    if (!text[0]) {
        wifi_audio_state_t state = wifi_audio_get_state();
        if (state == WIFI_AUDIO_STATE_OFF) {
            text = "WiFi已关闭";
        } else if (!wifi_audio_link_ready()) {
            text = "WiFi启动中…";
        } else {
            switch (state) {
            case WIFI_AUDIO_STATE_CONNECTED: {
                char ssid[WIFI_AUDIO_SSID_MAX];
                wifi_audio_get_connected_ssid(ssid, sizeof(ssid));
                snprintf(buf, sizeof(buf), "已连接：%s",
                         ssid[0] ? ssid : "WiFi");
                text = buf;
                highlight = true;
                break;
            }
            case WIFI_AUDIO_STATE_CONNECTING:
                text = "正在连接…";
                break;
            case WIFI_AUDIO_STATE_SCANNING:
                text = "正在搜索附近网络…";
                break;
            case WIFI_AUDIO_STATE_ERROR:
                text = "连接失败";
                break;
            case WIFI_AUDIO_STATE_ON:
            default:
                text = "已开启，未连接";
                break;
            }
        }
    }

    lv_label_set_text(s_status, text);
    lv_obj_set_style_text_color(s_status,
                                highlight ? UI_COLOR_TEXT : UI_COLOR_TEXT_SECONDARY, 0);
}

static void refresh_empty_hint(size_t count)
{
    if (count > 0) {
        lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    wifi_audio_state_t state = wifi_audio_get_state();
    if (state == WIFI_AUDIO_STATE_CONNECTED ||
        state == WIFI_AUDIO_STATE_CONNECTING) {
        lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const char *hint;
    if (state == WIFI_AUDIO_STATE_OFF)
        hint = "WiFi已关闭，打开开关后开始搜索";
    else if (!wifi_audio_link_ready())
        hint = "WiFi链路未就绪";
    else if (state == WIFI_AUDIO_STATE_SCANNING)
        hint = "正在搜索附近的网络…";
    else if (state == WIFI_AUDIO_STATE_ERROR)
        hint = "连接失败，可重新选择网络";
    else
        hint = "未发现WiFi网络";
    lv_label_set_text(s_empty, hint);
    lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
}

/* 弹窗相关回调前置声明 */
static void open_connect_dialog(const char *ssid);
static void wifi_row_clicked_cb(lv_event_t *event);

static void create_row_objects(unsigned index)
{
    wifi_ui_row_t *item = &s_rows[index];
    item->row = lv_obj_create(s_list);
    lv_obj_set_size(item->row, WIFI_LIST_W, ROW_H);
    lv_obj_set_pos(item->row, 0, (int32_t)index * (ROW_H + ROW_GAP));
    lv_obj_set_style_bg_color(item->row, UI_COLOR_LIST_ROW_BG, 0);
    lv_obj_set_style_bg_opa(item->row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(item->row, 0, 0);
    lv_obj_set_style_radius(item->row, 12, 0);
    lv_obj_set_style_pad_all(item->row, 0, 0);
    lv_obj_remove_flag(item->row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(item->row, LV_OBJ_FLAG_CLICKABLE);
    ui_apply_pressed_style(item->row);
    lv_obj_add_event_cb(item->row, wifi_row_clicked_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)index);

    item->label = lv_label_create(item->row);
    lv_obj_set_style_text_font(item->label, ui_font_18(), 0);
    lv_obj_set_style_text_color(item->label, UI_COLOR_TEXT, 0);
    lv_label_set_long_mode(item->label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(item->label, WIFI_LIST_W - 32);
    lv_obj_align(item->label, LV_ALIGN_LEFT_MID, 16, 0);
    lv_label_set_text(item->label, "");
    lv_obj_remove_flag(item->label, LV_OBJ_FLAG_CLICKABLE);

    item->ssid[0] = '\0';
    item->rssi = -127;
    item->authmode = 0;
    lv_obj_add_flag(item->row, LV_OBJ_FLAG_HIDDEN);
}

static void wifi_row_clicked_cb(lv_event_t *event)
{
    unsigned index = (unsigned)(uintptr_t)lv_event_get_user_data(event);
    if (index >= WIFI_UI_ROWS || !s_rows[index].row) return;
    if (s_rows[index].ssid[0] == '\0') return;
    open_connect_dialog(s_rows[index].ssid);
}

static void refresh_saved(void)
{
    if (!s_saved_label) return;
    bool valid = false;
    char ssid[WIFI_AUDIO_SSID_MAX] = {0};
    char pass[WIFI_AUDIO_PASS_MAX] = {0};
    valid = wifi_audio_get_saved(ssid, sizeof(ssid), pass, sizeof(pass));
    char display[sizeof(s_saved_display)];
    if (valid) snprintf(display, sizeof(display), "%s", ssid);
    else snprintf(display, sizeof(display), "暂无已保存网络");
    if (strcmp(display, s_saved_display) != 0) {
        snprintf(s_saved_display, sizeof(s_saved_display), "%s", display);
        lv_label_set_text(s_saved_label, s_saved_display);
    }
    s_saved_valid = valid;
    lv_obj_set_style_text_color(s_saved_label,
                                valid ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_color(s_saved_icon,
                                valid ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
}

static void hide_forget_dialog(void)
{
    if (s_forget_overlay) lv_obj_add_flag(s_forget_overlay, LV_OBJ_FLAG_HIDDEN);
}

static void forget_cancel_cb(lv_event_t *event)
{
    (void)event;
    hide_forget_dialog();
}

static void forget_confirm_cb(lv_event_t *event)
{
    (void)event;
    hide_forget_dialog();
    wifi_audio_forget_saved();
    set_notice("已取消保存");
    refresh_all();
}

static void create_forget_dialog(void)
{
    s_forget_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_forget_overlay);
    lv_obj_set_size(s_forget_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_style_bg_color(s_forget_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_forget_overlay, LV_OPA_60, 0);
    lv_obj_add_flag(s_forget_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_forget_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);

    lv_obj_t *card = lv_obj_create(s_forget_overlay);
    lv_obj_set_size(card, 382, 204);
    lv_obj_center(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE |
                             LV_OBJ_FLAG_EVENT_BUBBLE |
                             LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_30, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_set_style_text_color(card, lv_color_white(), 0);
    lv_obj_set_style_text_font(card, ui_font_18(), 0);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "取消保存");
    lv_obj_set_width(title, 350);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

    s_forget_hint = lv_label_create(card);
    lv_obj_set_width(s_forget_hint, 350);
    lv_label_set_long_mode(s_forget_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_forget_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_opa(s_forget_hint, LV_OPA_70, 0);
    lv_label_set_text(s_forget_hint, "确定取消保存该网络吗？");
    lv_obj_align(s_forget_hint, LV_ALIGN_TOP_MID, 0, 56);

    s_forget_confirm = lv_button_create(card);
    lv_obj_set_size(s_forget_confirm, 166, 44);
    lv_obj_align(s_forget_confirm, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_forget_confirm, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_forget_confirm, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_forget_confirm, 0, 0);
    ui_apply_pressed_style(s_forget_confirm);
    lv_obj_remove_flag(s_forget_confirm, LV_OBJ_FLAG_EVENT_BUBBLE |
                                        LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_forget_confirm, forget_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(s_forget_confirm);
    lv_label_set_text(cl, "确认");
    lv_obj_center(cl);

    s_forget_cancel = lv_button_create(card);
    lv_obj_set_size(s_forget_cancel, 166, 44);
    lv_obj_align(s_forget_cancel, LV_ALIGN_BOTTOM_LEFT, 180, 0);
    lv_obj_set_style_bg_color(s_forget_cancel, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_forget_cancel, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_forget_cancel, 0, 0);
    ui_apply_pressed_style(s_forget_cancel);
    lv_obj_remove_flag(s_forget_cancel, LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_forget_cancel, forget_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl2 = lv_label_create(s_forget_cancel);
    lv_label_set_text(cl2, "取消");
    lv_obj_center(cl2);
}

static void show_forget_dialog(void)
{
    if (!s_saved_valid) return;
    if (!s_forget_overlay) create_forget_dialog();
    char text[sizeof(s_saved_display) + 32];
    snprintf(text, sizeof(text), "确定取消保存%s吗？", s_saved_display);
    lv_label_set_text(s_forget_hint, text);
    lv_obj_remove_flag(s_forget_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_forget_overlay);
}

static void saved_pressed_cb(lv_event_t *event)
{
    (void)event;
    s_saved_long_pressed = false;
}

static void saved_long_pressed_cb(lv_event_t *event)
{
    (void)event;
    if (!s_saved_valid) return;
    s_saved_long_pressed = true;
    show_forget_dialog();
}

static void saved_clicked_cb(lv_event_t *event)
{
    (void)event;
    if (s_saved_long_pressed) {
        s_saved_long_pressed = false;
        return;
    }
    if (!s_saved_valid) return;
    if (!wifi_audio_is_enabled()) {
        wifi_audio_set_enabled(true);
        wifi_audio_scan_start();
        ui_settings_refresh_wifi();
        ui_settings_refresh_bluetooth();
        set_notice("正在打开WiFi…");
        refresh_all();
        return;
    }
    if (wifi_audio_is_connected()) return;
    esp_err_t err = wifi_audio_connect_saved();
    if (err == ESP_ERR_INVALID_STATE) set_notice("WiFi未就绪，无法连接");
    else if (err == ESP_ERR_NOT_FOUND) set_notice("暂无已保存网络");
    else if (err != ESP_OK) set_notice("连接请求失败");
    else s_notice[0] = '\0';
    refresh_all();
}

static void refresh_devices(void)
{
    wifi_audio_device_t devices[WIFI_AUDIO_MAX_DEVICES];
    size_t count = 0;
    if (wifi_audio_is_enabled() && wifi_audio_link_ready())
        count = wifi_audio_get_devices(devices, WIFI_AUDIO_MAX_DEVICES);
    if (count > WIFI_UI_ROWS) count = WIFI_UI_ROWS;

    for (size_t i = 0; i < count; ++i) {
        wifi_ui_row_t *item = &s_rows[i];
        if (!item->row) {
            create_row_objects((unsigned)i);
        }
        const char *display = devices[i].ssid[0] ? devices[i].ssid : "(未知网络)";
        char next[WIFI_AUDIO_SSID_MAX];
        size_t next_len = strnlen(display, sizeof(next) - 1);
        memcpy(next, display, next_len);
        next[next_len] = '\0';
        if (strcmp(item->ssid, next) != 0 ||
            item->rssi != devices[i].rssi ||
            item->authmode != devices[i].authmode) {
            memcpy(item->ssid, next, sizeof(item->ssid));
            item->rssi = devices[i].rssi;
            item->authmode = devices[i].authmode;
            lv_label_set_text(item->label, item->ssid);
        }
        lv_obj_remove_flag(item->row, LV_OBJ_FLAG_HIDDEN);
    }
    for (size_t i = count; i < WIFI_UI_ROWS; ++i) {
        if (s_rows[i].row) lv_obj_add_flag(s_rows[i].row, LV_OBJ_FLAG_HIDDEN);
    }
    refresh_empty_hint(count);
}

static void refresh_all(void)
{
    refresh_saved();
    refresh_status();
    refresh_devices();
}

static void page_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    refresh_all();
}

/* ============================ 密码弹窗/键盘 ============================ */

static void kb_hide_done(lv_anim_t *anim);

/* 输入光标可见性由当前正在编辑的输入栏独占控制：不依赖 LVGL 的
 * LV_STATE_FOCUSED（点击键盘时焦点会转移到键盘对象，导致输入栏的
 * 焦点被清除）；两个输入栏初始均隐藏光标，只有键盘展开并指向某一栏
 * 时该栏显示实心竖线光标，其余情况全部隐藏。 */
static void set_cursor_visible(lv_obj_t *ta, bool visible)
{
    if (!ta) return;
    const lv_style_selector_t sels[2] = {
        LV_PART_CURSOR,
        LV_PART_CURSOR | LV_STATE_FOCUSED,
    };
    for (unsigned i = 0; i < 2; ++i) {
        /* 始终保留 2px 光标几何宽度，只用透明度显隐，避免切换时
         * 光标区域计算/重排产生位置偏移。 */
        lv_obj_set_style_border_opa(ta, visible ? LV_OPA_COVER : LV_OPA_TRANSP,
                                    sels[i]);
        lv_obj_set_style_bg_opa(ta, LV_OPA_TRANSP, sels[i]);
    }
}

static void hide_input_cursors(void)
{
    set_cursor_visible(s_ssid_ta, false);
    set_cursor_visible(s_pass_ta, false);
}

static void conn_dialog_hide_immediate(void)
{
    lv_anim_delete(s_conn_card, anim_y);
    lv_obj_set_y(s_conn_card, DIALOG_BASE_Y);
    if (s_conn_overlay) lv_obj_add_flag(s_conn_overlay, LV_OBJ_FLAG_HIDDEN);
    if (s_kb) {
        lv_anim_delete(s_kb, anim_y);
        lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_y(s_kb, UI_VER_RES);
    }
    s_kb_visible = false;
    s_kb_close_after = false;
    hide_input_cursors();
}

static void keyboard_hide(bool close_after)
{
    hide_input_cursors();
    if (!s_kb || !s_kb_visible) {
        if (close_after) conn_dialog_hide_immediate();
        return;
    }
    s_kb_close_after = close_after;
    s_kb_visible = false;
    animate_y(s_kb, UI_VER_RES, DIALOG_ANIM_MS, kb_hide_done);
    animate_y(s_conn_card, DIALOG_BASE_Y, DIALOG_ANIM_MS, NULL);
}

static void kb_hide_done(lv_anim_t *anim)
{
    (void)anim;
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    if (s_kb_close_after) {
        s_kb_close_after = false;
        if (s_conn_overlay) lv_obj_add_flag(s_conn_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

static void keyboard_show(lv_obj_t *ta)
{
    if (!s_kb || !ta) return;
    /* 光标只出现在当前正在输入的这一栏；切换栏位时关闭另一栏光标。 */
    set_cursor_visible(s_ssid_ta, ta == s_ssid_ta);
    set_cursor_visible(s_pass_ta, ta == s_pass_ta);
    /* 触发 LVGL textarea 内部重新计算光标区域并从“显示”相位启动闪烁，
     * 避免从之前残留的隐藏相位开始或焦点未转移到输入栏时不闪。 */
    lv_obj_t *label = lv_textarea_get_label(ta);
    if (label) lv_obj_send_event(label, LV_EVENT_STYLE_CHANGED, NULL);
    lv_keyboard_set_textarea(s_kb, ta);
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    if (!s_kb_visible) {
        s_kb_visible = true;
        s_kb_close_after = false;
        lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_kb);
        animate_y(s_kb, KB_SHOW_Y, DIALOG_ANIM_MS, NULL);
    }
    animate_y(s_conn_card, DIALOG_RAISE_Y, DIALOG_ANIM_MS, NULL);
}

/* 使用 PRESSED 而非 CLICKED：lv_textarea 默认可滚动，触摸按下时的微小
 * 抖动就会让 LVGL 进入滚动判定并抑制 CLICKED，导致键盘无法展开。
 * PRESSED 在按下瞬间必到，既可靠又能在键盘已展开时直接切换输入栏。 */
static void textarea_pressed_cb(lv_event_t *event)
{
    lv_obj_t *ta = lv_event_get_target(event);
    keyboard_show(ta);
}

static void textarea_changed_cb(lv_event_t *event)
{
    (void)event;
    if (s_conn_title) lv_label_set_text(s_conn_title, "连接WiFi");
}

static void dismiss_kb_cb(lv_event_t *event)
{
    (void)event;
    if (s_kb_visible) keyboard_hide(false);
}

static void kb_ready_cb(lv_event_t *event)
{
    (void)event;
    keyboard_hide(false);
}

static void kb_cancel_cb(lv_event_t *event)
{
    (void)event;
    keyboard_hide(false);
}

/* 键盘按键触觉：使用棘轮事件（HAPTIC_EVENT_RATCHET），只在按下瞬间
 * （LV_EVENT_PRESSED）播放一次；松手/重复输入不播放，与其他按钮的
 * CLICK_DOWN/CLICK_UP 全局输入钩子逻辑不同。LVGL 普通回调在
 * lv_buttonmatrix 类事件之后执行，此时 selected_button 已更新为按下
 * 的键；没有按到按键（间隙/无效键）时为 BUTTON_NONE，不震动。 */
static void kb_pressed_cb(lv_event_t *event)
{
    (void)event;
    if (lv_keyboard_get_selected_button(s_kb) != LV_BUTTONMATRIX_BUTTON_NONE)
        haptic_play(HAPTIC_EVENT_RATCHET);
}

static void conn_cancel_cb(lv_event_t *event)
{
    (void)event;
    if (s_kb_visible) keyboard_hide(true);
    else conn_dialog_hide_immediate();
}

static void conn_confirm_cb(lv_event_t *event)
{
    (void)event;
    const char *ssid = lv_textarea_get_text(s_ssid_ta);
    const char *pass = lv_textarea_get_text(s_pass_ta);
    size_t sl = ssid ? strlen(ssid) : 0;
    size_t pl = pass ? strlen(pass) : 0;
    if (sl == 0) {
        lv_label_set_text(s_conn_title, "SSID不能为空");
        return;
    }
    if (sl > WIFI_AUDIO_SSID_LEN) {
        lv_label_set_text(s_conn_title, "SSID无效");
        return;
    }
    if (pl > WIFI_AUDIO_PASS_LEN) {
        lv_label_set_text(s_conn_title, "密码无效");
        return;
    }
    if (pl > 0 && pl < 8) {
        lv_label_set_text(s_conn_title, "密码至少8位");
        return;
    }
    esp_err_t err = wifi_audio_connect(ssid, pass ? pass : "");
    if (err == ESP_ERR_INVALID_STATE) set_notice("WiFi未就绪，无法连接");
    else if (err == ESP_ERR_INVALID_ARG) set_notice("网络信息无效");
    else if (err != ESP_OK) set_notice("连接请求失败");
    else s_notice[0] = '\0';
    if (s_kb_visible) keyboard_hide(true);
    else conn_dialog_hide_immediate();
    refresh_all();
}

/* 输入光标本体样式：白色 2px 左竖线，500ms 明/灭闪烁；显隐由
 * set_cursor_visible() 独占控制，避免 LVGL 焦点变化造成“两个都闪/
 * 点击后反而消失”的问题。 */
static void style_input_cursor(lv_obj_t *ta)
{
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
        lv_obj_set_style_anim_duration(ta, INPUT_CURSOR_BLINK_MS, sels[i]);
    }
}

static void create_conn_dialog(void)
{
    s_conn_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_conn_overlay);
    lv_obj_set_size(s_conn_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_style_bg_color(s_conn_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_conn_overlay, LV_OPA_60, 0);
    lv_obj_add_flag(s_conn_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_conn_overlay, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    /* 点击弹窗外的遮罩仅收起键盘，不关闭弹窗。 */
    lv_obj_add_event_cb(s_conn_overlay, dismiss_kb_cb, LV_EVENT_CLICKED, NULL);

    s_conn_card = lv_obj_create(s_conn_overlay);
    lv_obj_set_size(s_conn_card, DIALOG_W, DIALOG_H);
    /* 显式 TOP_LEFT 对齐：后续用 lv_obj_set_y 做上移/下移避让动画，
     * 位置必须相对屏幕左上角计算，而不是相对其它对齐锚点。 */
    lv_obj_set_align(s_conn_card, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(s_conn_card, DIALOG_X, DIALOG_BASE_Y);
    lv_obj_remove_flag(s_conn_card, LV_OBJ_FLAG_SCROLLABLE |
                                    LV_OBJ_FLAG_EVENT_BUBBLE |
                                    LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(s_conn_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_conn_card, dismiss_kb_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_bg_color(s_conn_card, lv_color_hex(0x242424), 0);
    lv_obj_set_style_bg_opa(s_conn_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_conn_card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s_conn_card, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_conn_card, 1, 0);
    lv_obj_set_style_radius(s_conn_card, 18, 0);
    lv_obj_set_style_pad_all(s_conn_card, 12, 0);
    lv_obj_set_style_text_color(s_conn_card, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_conn_card, ui_font_18(), 0);

    s_conn_title = lv_label_create(s_conn_card);
    lv_label_set_text(s_conn_title, "连接WiFi");
    lv_obj_set_width(s_conn_title, 350);
    lv_obj_set_style_text_align(s_conn_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_conn_title, LV_ALIGN_TOP_MID, 0, 6);

    /* 两个输入栏：上方 SSID（自动填入点击的 WiFi 名称），下方密码。 */
    s_ssid_ta = lv_textarea_create(s_conn_card);
    lv_obj_set_size(s_ssid_ta, 350, 42);
    lv_obj_align(s_ssid_ta, LV_ALIGN_TOP_MID, 0, 44);
    lv_textarea_set_one_line(s_ssid_ta, true);
    lv_textarea_set_max_length(s_ssid_ta, WIFI_AUDIO_SSID_LEN);
    lv_textarea_set_placeholder_text(s_ssid_ta, "SSID");
    lv_obj_set_style_text_font(s_ssid_ta, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_ssid_ta, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_color(s_ssid_ta, UI_COLOR_LIST_ROW_BG, 0);
    lv_obj_set_style_bg_opa(s_ssid_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ssid_ta, lv_color_hex(0x555555), 0);
    lv_obj_set_style_border_width(s_ssid_ta, 1, 0);
    lv_obj_set_style_border_opa(s_ssid_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_ssid_ta, 10, 0);
    lv_obj_set_style_pad_left(s_ssid_ta, 10, 0);
    lv_obj_set_style_pad_right(s_ssid_ta, 10, 0);
    lv_obj_set_style_pad_top(s_ssid_ta, 6, 0);
    lv_obj_set_style_pad_bottom(s_ssid_ta, 6, 0);
    style_input_cursor(s_ssid_ta);
    /* set_one_line() 会把高度改为 LV_SIZE_CONTENT；恢复 42px 触摸区域，
     * 避免空占位文字时高度过小。 */
    lv_obj_set_height(s_ssid_ta, 42);
    lv_obj_add_event_cb(s_ssid_ta, textarea_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_ssid_ta, textarea_changed_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);

    s_pass_ta = lv_textarea_create(s_conn_card);
    lv_obj_set_size(s_pass_ta, 350, 42);
    lv_obj_align(s_pass_ta, LV_ALIGN_TOP_MID, 0, 96);
    lv_textarea_set_one_line(s_pass_ta, true);
    /* 按用户要求密码明文显示，不启用 password_mode 掩码。 */
    lv_textarea_set_max_length(s_pass_ta, WIFI_AUDIO_PASS_LEN);
    lv_textarea_set_placeholder_text(s_pass_ta, "密码");
    lv_obj_set_style_text_font(s_pass_ta, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_pass_ta, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_color(s_pass_ta, UI_COLOR_LIST_ROW_BG, 0);
    lv_obj_set_style_bg_opa(s_pass_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_pass_ta, lv_color_hex(0x555555), 0);
    lv_obj_set_style_border_width(s_pass_ta, 1, 0);
    lv_obj_set_style_border_opa(s_pass_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pass_ta, 10, 0);
    lv_obj_set_style_pad_left(s_pass_ta, 10, 0);
    lv_obj_set_style_pad_right(s_pass_ta, 10, 0);
    lv_obj_set_style_pad_top(s_pass_ta, 6, 0);
    lv_obj_set_style_pad_bottom(s_pass_ta, 6, 0);
    style_input_cursor(s_pass_ta);
    /* set_one_line() 会把高度改为 LV_SIZE_CONTENT；恢复 42px 触摸区域，
     * 避免空占位文字时高度过小。 */
    lv_obj_set_height(s_pass_ta, 42);
    lv_obj_add_event_cb(s_pass_ta, textarea_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_pass_ta, textarea_changed_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);

    /* 下方两个按键：左取消、右确认；样式复用弹窗半透明按钮。 */
    s_conn_cancel = lv_button_create(s_conn_card);
    lv_obj_set_size(s_conn_cancel, 166, 44);
    lv_obj_align(s_conn_cancel, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_conn_cancel, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_conn_cancel, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_conn_cancel, 0, 0);
    ui_apply_pressed_style(s_conn_cancel);
    lv_obj_remove_flag(s_conn_cancel, LV_OBJ_FLAG_EVENT_BUBBLE |
                                      LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_conn_cancel, conn_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(s_conn_cancel);
    lv_label_set_text(cl, "取消");
    lv_obj_center(cl);

    s_conn_confirm = lv_button_create(s_conn_card);
    lv_obj_set_size(s_conn_confirm, 166, 44);
    lv_obj_align(s_conn_confirm, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(s_conn_confirm, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_conn_confirm, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(s_conn_confirm, 0, 0);
    ui_apply_pressed_style(s_conn_confirm);
    lv_obj_remove_flag(s_conn_confirm, LV_OBJ_FLAG_EVENT_BUBBLE |
                                       LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_conn_confirm, conn_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl2 = lv_label_create(s_conn_confirm);
    lv_label_set_text(cl2, "确认");
    lv_obj_center(cl2);

    /* LVGL 自带键盘：放在 lv_layer_top，与遮罩同层且显示时置顶；平时
     * 位于屏幕下方隐藏，不拦截任何触摸。 */
    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, UI_HOR_RES, KB_HEIGHT);
    /* 关键：lv_keyboard 构造函数默认使用 LV_ALIGN_BOTTOM_MID。若保留下方
     * 对齐，lv_obj_set_y / 动画设置的 y 会变成“相对父对象底部”的偏移，
     * 键盘实际位置被算到屏幕外而看不见。改为 TOP_LEFT 后 y=UI_VER_RES
     * 表示隐藏在屏幕下方，动画到 KB_SHOW_Y 才从底部升起。 */
    lv_obj_set_align(s_kb, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(s_kb, 0, UI_VER_RES);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_EVENT_BUBBLE |
                             LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_keyboard_set_popovers(s_kb, false);
    lv_obj_set_style_bg_color(s_kb, UI_COLOR_PAGE_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_kb, 0, 0);
    lv_obj_set_style_radius(s_kb, 0, 0);
    lv_obj_set_style_pad_all(s_kb, 4, 0);
    lv_obj_set_style_pad_row(s_kb, 4, 0);
    lv_obj_set_style_pad_column(s_kb, 4, 0);
    /* 默认按键（数字/字符）使用白色底+黑字；LVGL 键盘控制表中带
     * CHECKED 标记的功能键（退格、ABC、1#、换行等）使用深色底+白字，
     * 与原先配色对调。 */
    lv_obj_set_style_bg_color(s_kb, UI_COLOR_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, UI_COLOR_ON_ACCENT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_18, LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 6, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, UI_COLOR_CONTROL_BG,
                              LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER,
                            LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(s_kb, UI_COLOR_TEXT,
                                LV_PART_ITEMS | LV_STATE_CHECKED);
    /* 按下效果与其它按钮一致：中性提亮底 + 2px 白色描边。
     * 字母键使用 POPOVER 控制位，LVGL 会把按下键的绘制区域向上弹出；
     * 已禁用 popovers，因此这里显示为正常按键高亮。 */
    lv_obj_set_style_bg_color(s_kb, UI_COLOR_PRESSED_BG,
                              LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER,
                            LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(s_kb, UI_COLOR_TEXT,
                                LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_kb, UI_COLOR_TEXT,
                                  LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_border_opa(s_kb, LV_OPA_80,
                                LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_kb, 2,
                                  LV_PART_ITEMS | LV_STATE_PRESSED);
    /* 功能键（退格/ABC/1#/换行等 CHECKED 键）默认深色，按下时反转为
     * 白底黑字，避免与深色默认背景太接近而看不出按下反馈。 */
    lv_obj_set_style_bg_color(s_kb, UI_COLOR_TEXT,
                              LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER,
                            LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(s_kb, UI_COLOR_ON_ACCENT,
                                LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(s_kb, UI_COLOR_TEXT,
                                  LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_set_style_border_opa(s_kb, LV_OPA_COVER,
                                LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(s_kb, 2,
                                  LV_PART_ITEMS | LV_STATE_PRESSED | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_kb, kb_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_kb, kb_ready_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, kb_cancel_cb, LV_EVENT_CANCEL, NULL);
    hide_input_cursors();
}

static void open_connect_dialog(const char *ssid)
{
    if (!s_conn_overlay) create_conn_dialog();
    lv_label_set_text(s_conn_title, "连接WiFi");
    lv_textarea_set_text(s_ssid_ta, ssid ? ssid : "");
    lv_textarea_set_text(s_pass_ta, "");
    lv_textarea_set_cursor_pos(s_ssid_ta, LV_TEXTAREA_CURSOR_LAST);
    hide_input_cursors();
    /* 关闭上一次可能残留的键盘，重置到居中位置后显示弹窗。 */
    lv_anim_delete(s_kb, anim_y);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_y(s_kb, UI_VER_RES);
    s_kb_visible = false;
    s_kb_close_after = false;
    lv_anim_delete(s_conn_card, anim_y);
    lv_obj_set_y(s_conn_card, DIALOG_BASE_Y);
    lv_obj_remove_flag(s_conn_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_conn_overlay);
    lv_obj_move_foreground(s_kb);
}

/* ============================ 用户交互 ============================ */

static void power_switch_changed_cb(lv_event_t *event)
{
    lv_obj_t *sw = lv_event_get_target(event);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    haptic_play(HAPTIC_EVENT_SWITCH);
    wifi_audio_set_enabled(on);
    if (on) wifi_audio_scan_start();
    else    wifi_audio_scan_stop();
    /* 打开 Wi-Fi 会互斥关闭蓝牙，立即同步设置主页入口配色。 */
    ui_settings_refresh_wifi();
    ui_settings_refresh_bluetooth();
    refresh_all();
}

static void back_clicked_cb(lv_event_t *event)
{
    (void)event;
    ui_wifi_settings_hide();
}

/* ============================ 页面构建 ============================ */

static void create_power_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, SWITCH_ROW_W, SWITCH_ROW_H);
    lv_obj_set_pos(row, SWITCH_ROW_X, SWITCH_ROW_Y);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, "WiFi");
    lv_obj_set_style_text_font(label, ui_font_22(), 0);
    lv_obj_set_style_text_color(label, UI_COLOR_TEXT, 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 12, 0);

    s_power_switch = lv_switch_create(row);
    lv_obj_set_size(s_power_switch, SWITCH_W, SWITCH_H);
    lv_obj_align(s_power_switch, LV_ALIGN_RIGHT_MID, -12, 0);
    lv_obj_set_style_bg_color(s_power_switch, UI_COLOR_CONTROL_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_power_switch, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_power_switch, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_power_switch, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_power_switch, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_power_switch, UI_COLOR_TEXT,
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(s_power_switch, LV_OPA_COVER,
                            LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_radius(s_power_switch, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_power_switch, UI_COLOR_TEXT, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_power_switch, UI_COLOR_PAGE_BG_DARK,
                              LV_PART_KNOB | LV_STATE_CHECKED);
    lv_obj_set_style_radius(s_power_switch, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s_power_switch, 0, LV_PART_KNOB);
    lv_obj_add_event_cb(s_power_switch, power_switch_changed_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);
}

static void create_saved_row(lv_obj_t *parent)
{
    s_saved_row = lv_obj_create(parent);
    lv_obj_set_size(s_saved_row, SAVED_ROW_W, SAVED_ROW_H);
    lv_obj_set_pos(s_saved_row, SAVED_ROW_X, SAVED_ROW_Y);
    lv_obj_set_style_bg_color(s_saved_row, UI_COLOR_LIST_ROW_BG, 0);
    lv_obj_set_style_bg_opa(s_saved_row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_saved_row, 0, 0);
    lv_obj_set_style_radius(s_saved_row, 12, 0);
    lv_obj_set_style_pad_all(s_saved_row, 0, 0);
    lv_obj_remove_flag(s_saved_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_saved_row, LV_OBJ_FLAG_CLICKABLE);
    ui_apply_pressed_style(s_saved_row);
    lv_obj_add_event_cb(s_saved_row, saved_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_saved_row, saved_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_saved_row, saved_long_pressed_cb,
                        LV_EVENT_LONG_PRESSED, NULL);

    s_saved_icon = lv_label_create(s_saved_row);
    lv_label_set_text(s_saved_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(s_saved_icon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_saved_icon, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_align(s_saved_icon, LV_ALIGN_LEFT_MID, 16, 0);

    s_saved_label = lv_label_create(s_saved_row);
    lv_obj_set_width(s_saved_label, SAVED_ROW_W - 52 - 16);
    lv_obj_set_style_text_font(s_saved_label, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_saved_label, UI_COLOR_TEXT_MUTED, 0);
    lv_label_set_long_mode(s_saved_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_saved_label, "暂无已保存网络");
    lv_obj_align(s_saved_label, LV_ALIGN_LEFT_MID, 52, 0);
    lv_obj_remove_flag(s_saved_label, LV_OBJ_FLAG_CLICKABLE);
    refresh_saved();
}

static void create_device_list(lv_obj_t *parent)
{
    s_list = lv_obj_create(parent);
    lv_obj_set_size(s_list, WIFI_LIST_W, WIFI_LIST_H);
    lv_obj_set_pos(s_list, WIFI_LIST_X, WIFI_LIST_Y);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                               LV_OBJ_FLAG_SCROLL_CHAIN_HOR);

    s_empty = lv_label_create(s_list);
    lv_obj_set_width(s_empty, WIFI_LIST_W - 40);
    /* 空列表提示可能包含“连接失败，可重新选择网络”等新字，使用 18 号
     * 全字库避免 16 号子集缺字。 */
    lv_obj_set_style_text_font(s_empty, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_empty, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_align(s_empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_empty, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_empty, "WiFi已关闭，打开开关后开始搜索");
    lv_obj_align(s_empty, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_CLICKABLE);
}

void ui_wifi_settings_create(lv_obj_t *parent)
{
    s_page = lv_obj_create(parent);
    lv_obj_set_size(s_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_page, UI_HOR_RES, 0);
    lv_obj_set_style_bg_color(s_page, UI_COLOR_PAGE_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page, 0, 0);
    lv_obj_set_style_radius(s_page, 0, 0);
    lv_obj_set_style_pad_all(s_page, 0, 0);
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE |
                               LV_OBJ_FLAG_EVENT_BUBBLE |
                               LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(s_page);
    lv_label_set_text(title, "WiFi");
    lv_obj_set_style_text_font(title, ui_font_22(), 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 16);

    s_back = lv_button_create(s_page);
    lv_obj_set_size(s_back, 44, 44);
    lv_obj_set_pos(s_back, 12, 8);
    lv_obj_set_style_bg_opa(s_back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_back, 0, 0);
    lv_obj_set_style_shadow_width(s_back, 0, 0);
    lv_obj_t *arrow = lv_label_create(s_back);
    lv_label_set_text(arrow, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(arrow, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(arrow, UI_COLOR_TEXT, 0);
    lv_obj_center(arrow);
    lv_obj_add_event_cb(s_back, back_clicked_cb, LV_EVENT_CLICKED, NULL);

    create_power_row(s_page);
    create_saved_row(s_page);

    s_status = lv_label_create(s_page);
    lv_obj_set_width(s_status, WIFI_LIST_W);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_status, ui_font_18(), 0);
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_status, "WiFi已关闭");
    lv_obj_set_pos(s_status, WIFI_LIST_X, STATUS_Y);

    create_device_list(s_page);

    s_visible = false;
    s_notice[0] = '\0';
    s_timer = lv_timer_create(page_timer_cb, 250, NULL);
    lv_timer_pause(s_timer);
}

void ui_wifi_settings_show(void)
{
    if (!s_page || s_visible) return;
    if (s_conn_overlay) conn_dialog_hide_immediate();
    hide_forget_dialog();
    s_saved_long_pressed = false;
    lv_anim_delete(s_page, anim_x);
    lv_obj_set_x(s_page, UI_HOR_RES);
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_page);
    s_visible = true;

    s_notice[0] = '\0';
    wifi_audio_scan_start();
    refresh_all();
    lv_timer_resume(s_timer);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_page);
    lv_anim_set_values(&a, UI_HOR_RES, 0);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, anim_x);
    lv_anim_start(&a);
}

void ui_wifi_settings_hide(void)
{
    if (!s_page || !s_visible) return;
    hide_forget_dialog();
    if (s_conn_overlay) conn_dialog_hide_immediate();
    s_saved_long_pressed = false;
    lv_timer_pause(s_timer);
    wifi_audio_scan_stop();
    slide_out();
}

void ui_wifi_settings_close_for_lock(void)
{
    if (!s_page || !s_visible) return;
    hide_forget_dialog();
    if (s_conn_overlay) conn_dialog_hide_immediate();
    s_saved_long_pressed = false;
    lv_timer_pause(s_timer);
    wifi_audio_scan_stop();
    slide_out();
}

bool ui_wifi_settings_is_visible(void)
{
    return s_visible;
}
