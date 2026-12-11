/**
 * @file ui_camera.c
 * @brief 拍照模式页面实现。
 *
 * 图层与其它模式页一致：固定壁纸层 -> 本页 -> 锁屏/面板/状态栏。
 * 本页只持有一个 460x460 RGB565 canvas；camera_preview worker 把 PPA
 * 输出缓冲指针交给 ui_camera_frame_cb，本页在 LVGL 锁内切换 canvas
 * 源，不做任何像素拷贝，也不访问 CSI/ISP/I2C/SD。
 *
 * 物理键语义由 volume_keys 的 CAMERA 模式转交：
 *   GPIO35（音量+） = 快门
 *   GPIO34（音量-） = 拍照/录像模式切换
 * 退出拍照页/锁屏时恢复普通音量键。
 */
#include "ui_camera.h"

#include "camera_module.h"
#include "camera_preview.h"
#include "ui_fonts.h"
#include "ui_lockscreen.h"
#include "ui_manager.h"
#include "volume_keys.h"

#include <stdio.h>
#include <string.h>

#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "system_power.h"

static const char *TAG = "ui_camera";

#define CAMERA_HINT_POLL_MS 500
#define CAMERA_NOTICE_MS    1600

static lv_obj_t *s_page;
static lv_obj_t *s_canvas;
static lv_obj_t *s_hint;
static lv_obj_t *s_mode_label;
static camera_capture_mode_t s_capture_mode = CAMERA_CAPTURE_PHOTO;
static uint32_t s_notice_until;
static bool s_canvas_visible;
static bool s_has_frame; /* 至少成功把一帧交给 canvas，避免显示未初始化缓冲。 */

static bool page_is_shown(void)
{
    return s_page && !lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN);
}

static void set_hint(const char *text, bool visible)
{
    if (!s_hint) return;
    if (text && strcmp(lv_label_get_text(s_hint), text) != 0)
        lv_label_set_text(s_hint, text);
    if (visible) lv_obj_remove_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
}

static void set_mode_label(void)
{
    if (!s_mode_label) return;
    lv_label_set_text(s_mode_label, s_capture_mode == CAMERA_CAPTURE_PHOTO ? "拍照" : "录像");
    lv_obj_remove_flag(s_mode_label, LV_OBJ_FLAG_HIDDEN);
}

static void set_canvas_visible(bool visible)
{
    if (!s_canvas) return;
    s_canvas_visible = visible;
    if (visible) lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_HIDDEN);
}

static void camera_frame_cb(const void *frame, uint32_t sequence)
{
    (void)sequence;
    if (!s_page || !s_canvas || !frame) return;
    if (!lvgl_port_lock(20)) return;
    if (!page_is_shown() || ui_lockscreen_is_visible() ||
        ui_manager_get_current_mode() != UI_MODE_CAMERA) {
        lvgl_port_unlock();
        return;
    }
    /* 只切换 canvas 的缓冲指针。PPA 输出缓冲在模块存在期间常驻，
     * 页面隐藏/停止预览不会被释放，避免 LVGL 仍引用已释放内存。 */
    lv_canvas_set_buffer(s_canvas, (void *)frame, UI_HOR_RES, UI_VER_RES,
                         LV_COLOR_FORMAT_RGB565);
    s_has_frame = true;
    set_canvas_visible(true);
    set_hint(NULL, false);
    set_mode_label();
    lv_obj_invalidate(s_canvas);
    static bool logged_first_frame;
    if (!logged_first_frame) {
        ESP_LOGI(TAG, "First camera frame published to canvas (%p)", frame);
        logged_first_frame = true;
    }
    lvgl_port_unlock();
}

static void camera_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!page_is_shown() || ui_lockscreen_is_visible() || system_power_is_active() ||
        ui_manager_get_current_mode() != UI_MODE_CAMERA)
        return;

    const int result = camera_preview_take_capture_result();
    if (result) {
        if (result > 0) {
            s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
            set_hint("已保存", true);
        } else {
            s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
            set_hint("保存失败", true);
        }
    }

    const camera_preview_state_t state = camera_preview_get_state();
    if (s_notice_until && (int32_t)(lv_tick_get() - s_notice_until) >= 0) {
        s_notice_until = 0;
        set_hint(NULL, false);
    }

    switch (state) {
    case CAMERA_PREVIEW_IDLE:
        if (!camera_module_is_present()) {
            set_hint("未检测到摄像头模块", true);
            set_canvas_visible(false);
        } else {
            set_hint("正在启动相机...", true);
            camera_preview_request_start();
        }
        break;
    case CAMERA_PREVIEW_STARTING:
        set_hint("正在准备相机...", true);
        break;
    case CAMERA_PREVIEW_STREAMING:
        if (!s_notice_until) set_hint(NULL, false);
        set_canvas_visible(s_has_frame);
        set_mode_label();
        break;
    case CAMERA_PREVIEW_CAPTURING:
        set_hint("保存中...", true);
        set_mode_label();
        break;
    case CAMERA_PREVIEW_ERROR:
        set_hint("相机不可用", true);
        break;
    default:
        break;
    }
}

void ui_camera_create(lv_obj_t *parent)
{
    s_page = lv_obj_create(parent);
    lv_obj_set_size(s_page, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_page, 0, 0);
    lv_obj_set_style_bg_color(s_page, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page, 0, 0);
    lv_obj_set_style_radius(s_page, 0, 0);
    lv_obj_set_style_pad_all(s_page, 0, 0);
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);
    /* 保留冒泡：边缘模式栏、状态栏下拉设置、锁屏手势仍由主屏幕处理。 */
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);

    s_canvas = lv_canvas_create(s_page);
    lv_obj_set_size(s_canvas, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_HIDDEN);

    s_hint = lv_label_create(s_page);
    lv_label_set_text(s_hint, "正在启动相机...");
    lv_obj_set_style_text_color(s_hint, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_hint, ui_font_18(), 0);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_hint);
    lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);

    s_mode_label = lv_label_create(s_page);
    lv_label_set_text(s_mode_label, "拍照");
    lv_obj_set_style_text_color(s_mode_label, UI_COLOR_TEXT_SECONDARY, 0);
    lv_obj_set_style_text_font(s_mode_label, ui_font_18(), 0);
    lv_obj_align(s_mode_label, LV_ALIGN_BOTTOM_LEFT, 18, -16);
    lv_obj_add_flag(s_mode_label, LV_OBJ_FLAG_HIDDEN);

    camera_preview_set_frame_callback(camera_frame_cb);
    volume_keys_set_camera_callback(ui_camera_handle_key);
    lv_timer_create(camera_timer_cb, CAMERA_HINT_POLL_MS, NULL);
    ESP_LOGI(TAG, "Camera page ready; GPIO35=shutter GPIO34=photo/video");
}

lv_obj_t *ui_camera_get_page(void)
{
    return s_page;
}

void ui_camera_on_mode_enter(void)
{
    s_capture_mode = CAMERA_CAPTURE_PHOTO;
    s_notice_until = 0;
    set_canvas_visible(false);
    set_hint("正在启动相机...", true);
    set_mode_label();
    volume_keys_set_mode(VOLUME_KEYS_MODE_CAMERA);
    camera_preview_request_start();
}

void ui_camera_on_mode_leave(void)
{
    volume_keys_set_mode(VOLUME_KEYS_MODE_VOLUME);
    camera_preview_request_stop();
    set_canvas_visible(false);
    set_hint(NULL, false);
    if (s_mode_label) lv_obj_add_flag(s_mode_label, LV_OBJ_FLAG_HIDDEN);
}

void ui_camera_close_for_lock(void)
{
    /* 锁屏盖住本页；先恢复音量键语义并停止 CSI/PPA，防止锁屏 MJPEG
     * 与摄像头同时占用硬件资源。解锁后 500 ms 定时器会自动重启预览。 */
    volume_keys_set_mode(VOLUME_KEYS_MODE_VOLUME);
    camera_preview_request_stop();
    set_canvas_visible(false);
    set_hint(NULL, false);
    if (s_mode_label) lv_obj_add_flag(s_mode_label, LV_OBJ_FLAG_HIDDEN);
}

void ui_camera_handle_key(camera_key_event_t event)
{
    if (!lvgl_port_lock(5)) return;
    if (!page_is_shown() || ui_lockscreen_is_visible() || system_power_is_active() ||
        ui_manager_get_current_mode() != UI_MODE_CAMERA) {
        lvgl_port_unlock();
        return;
    }

    /* 一轮拍照动作（取图/编码/保存/预览恢复）完成前不响应快门键，
     * 模式切换也一并忽略；连击事件直接丢弃，避免排队第二次拍照。 */
    if (camera_preview_capture_busy()) {
        lvgl_port_unlock();
        return;
    }

    if (event == CAMERA_KEY_MODE) {
        if (camera_preview_get_state() == CAMERA_PREVIEW_CAPTURING) {
            lvgl_port_unlock();
            return;
        }
        s_capture_mode = s_capture_mode == CAMERA_CAPTURE_PHOTO
                             ? CAMERA_CAPTURE_VIDEO
                             : CAMERA_CAPTURE_PHOTO;
        set_mode_label();
        s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
        set_hint(s_capture_mode == CAMERA_CAPTURE_PHOTO ? "拍照模式" : "录像模式", true);
        lvgl_port_unlock();
        return;
    }

    if (s_capture_mode == CAMERA_CAPTURE_VIDEO) {
        /* 录像管线（MJPEG/AVI + PDM 音频）后续实现；本轮先把键位和
         * 模式状态固定下来，避免快门键在录像模式误拍单张。 */
        s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
        set_hint("录像功能开发中", true);
        lvgl_port_unlock();
        return;
    }

    if (camera_preview_get_state() == CAMERA_PREVIEW_STREAMING) {
        camera_preview_request_capture();
        s_notice_until = 0;
        set_hint("保存中...", true);
    } else {
        s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
        set_hint("相机未就绪", true);
    }
    lvgl_port_unlock();
}
