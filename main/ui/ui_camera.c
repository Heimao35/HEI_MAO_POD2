/**
 * @file ui_camera.c
 * @brief 拍照模式页面实现（已移除录像模式与相关按键 UI）。
 *
 * 图层与其它模式页一致：固定壁纸层 -> 本页 -> 锁屏/面板/状态栏。
 * 本页只持有一个 460x460 RGB565 canvas；camera_preview worker 把 PPA
 * 输出缓冲指针交给 ui_camera_frame_cb，本页在 LVGL 锁内切换 canvas
 * 源，不做任何像素拷贝，也不访问 CSI/ISP/I2C/SD。
 *
 * 物理键语义由 volume_keys 的 CAMERA 模式转交：
 *   GPIO35（音量+） = 快门（仅拍照）
 *   GPIO34（音量-） = 拍照页不再使用，保持无动作
 * 退出拍照页/锁屏时恢复普通音量键。
 *
 * 页面底部中央是触摸快门键：白色实心圆 + 带空隙的白色外圈，与
 * GPIO35 等价。页面中央的小位移点击执行点击对焦；左右滑动不再切换
 * 模式，边缘滑动仍留给主屏的模式栏/声光栏手势。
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
/* 点击与滑动的分界：主屏手势阈值是 40 px，这里取 20 px，既能把点击
 * 与边缘滑动区分开，又不会把轻微手抖当成点击。 */
#define CAMERA_TAP_MAX_DRIFT 20
#define CAMERA_FOCUS_BOX_SIZE 72

/* ---- 底部快门键几何 ----
 * 视觉结构（从外到内）：
 *   1. 外圈：92x92 的透明圆形，2 px 白色边框，作为“白色圆环”；
 *   2. 内圈：64x64 的白色实心圆，作为拍照按键本体；
 *   3. 两者之间留约 12 px 的透明空隙（外圈 2 px 边框画在 92 px 内），
 *      透出取景画面。
 * 整个 92x92 外圈都是点击热区：内圈不可点击，触摸会落到外圈；这样
 * 点白圆、点空隙或点圆环都能触发拍照。外圈不设置 EVENT_BUBBLE，因此
 * 不会触发 page 上的点击对焦，也不会把事件传给主屏手势（按钮位于屏幕
 * 底部中央，远离左右边缘手势起点）。 */
#define CAMERA_SHUTTER_OUTER_SIZE 92
#define CAMERA_SHUTTER_INNER_SIZE 64
#define CAMERA_SHUTTER_BOTTOM     24
#define CAMERA_SHUTTER_RING_WIDTH 2

static lv_obj_t *s_page;
static lv_obj_t *s_canvas;
static lv_obj_t *s_hint;
static lv_obj_t *s_focus_box;       /* 点击对焦框（页面内、canvas 之上） */
static lv_obj_t *s_shutter;         /* 底部快门：外圈圆环 + 点击热区 */
static lv_obj_t *s_shutter_inner;   /* 底部快门：白色实心圆 */
static lv_point_t s_tap_press;
static bool s_tap_press_valid;
static bool s_focus_waiting;        /* 已请求对焦，等待结果 */
static uint32_t s_focus_box_until;  /* 对焦结果框的保留截止 tick */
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

/* 对焦框：比 canvas 晚创建，位于画面之上；不接收触摸，点击仍由 page
 * 处理。颜色只表达状态（白=对焦中，绿=成功，红=失败）。 */
static void focus_box_hide(void)
{
    if (s_focus_box) lv_obj_add_flag(s_focus_box, LV_OBJ_FLAG_HIDDEN);
    s_focus_waiting = false;
    s_focus_box_until = 0;
}

static void focus_box_show(int x, int y, lv_color_t color)
{
    if (!s_focus_box) return;
    const int size = CAMERA_FOCUS_BOX_SIZE;
    int left = x - size / 2;
    int top = y - size / 2;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (left > UI_HOR_RES - size) left = UI_HOR_RES - size;
    if (top > UI_VER_RES - size) top = UI_VER_RES - size;
    lv_obj_set_pos(s_focus_box, left, top);
    lv_obj_set_style_border_color(s_focus_box, color, 0);
    lv_obj_remove_flag(s_focus_box, LV_OBJ_FLAG_HIDDEN);
}

/* 点击对焦的按下释放处理：只记录起点，释放时按小位移判定为点击。
 * 不调用 lv_event_stop_bubbling()，主屏的边缘面板手势继续有效。 */
static bool camera_page_tap_allowed(void)
{
    return s_page && page_is_shown() && !ui_lockscreen_is_visible() &&
           !system_power_is_active() &&
           ui_manager_get_current_mode() == UI_MODE_CAMERA;
}

static void camera_page_pressed_cb(lv_event_t *e)
{
    (void)e;
    s_tap_press_valid = false;
    if (!camera_page_tap_allowed()) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_indev_get_point(indev, &s_tap_press);
    s_tap_press_valid = true;
}

static void camera_page_released_cb(lv_event_t *e)
{
    (void)e;
    if (!s_tap_press_valid) return;
    s_tap_press_valid = false;
    if (!camera_page_tap_allowed()) return;

    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t rel;
    lv_indev_get_point(indev, &rel);
    int dx = rel.x - s_tap_press.x;
    int dy = rel.y - s_tap_press.y;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;

    /* 明显拖动不再触发任何模式切换；边缘滑动继续交给 ui_manager 的
     * 模式栏/声光栏手势。只有小位移点击执行点击对焦。 */
    if (dx >= CAMERA_TAP_MAX_DRIFT || dy >= CAMERA_TAP_MAX_DRIFT) return;
    if (camera_preview_capture_busy() || camera_preview_focus_busy()) return;
    if (!camera_preview_request_focus((uint16_t)rel.x, (uint16_t)rel.y)) return;

    /* 只保留对焦框：白色=对焦中，结果由定时器改成绿/红。 */
    s_focus_waiting = true;
    s_focus_box_until = 0;
    focus_box_show(rel.x, rel.y, lv_color_white());
}

/* 快门动作（调用方必须已持 LVGL 锁）：
 * - 只拍摄单张照片；预览未就绪时提示“相机未就绪”；
 * - 对焦/拍照在途时直接忽略，连击不会排队第二次动作。 */
static void camera_shutter_action(void)
{
    if (camera_preview_capture_busy() || camera_preview_focus_busy()) return;

    if (camera_preview_get_state() == CAMERA_PREVIEW_STREAMING) {
        camera_preview_request_capture();
        s_notice_until = 0;
        set_hint("保存中...", true);
    } else {
        s_notice_until = lv_tick_get() + CAMERA_NOTICE_MS;
        set_hint("相机未就绪", true);
    }
}

/* 外圈按下的视觉反馈：白色内圆降到 70% 不透明度；松开或按压丢失时
 * 恢复。外圈圆环本身保持不变，避免整块按钮闪烁。 */
static void shutter_pressed_cb(lv_event_t *e)
{
    (void)e;
    if (s_shutter_inner) lv_obj_set_style_opa(s_shutter_inner, LV_OPA_70, 0);
}

static void shutter_released_cb(lv_event_t *e)
{
    (void)e;
    if (s_shutter_inner) lv_obj_set_style_opa(s_shutter_inner, LV_OPA_COVER, 0);
}

static void shutter_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (!camera_page_tap_allowed()) return;
    camera_shutter_action();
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

    /* 对焦结果：先读 busy 再读结果。worker 的写入顺序是“先结果、后清
     * busy”，所以看到 busy=false 时结果一定已经就绪；否则可能把刚完成
     * 的一轮对焦误判为中止。对焦只改框颜色，不显示文字提示。 */
    const bool focus_busy = camera_preview_focus_busy();
    const int focus_result = camera_preview_take_focus_result();
    if (focus_result > 0) {
        s_focus_waiting = false;
        s_focus_box_until = lv_tick_get() + CAMERA_NOTICE_MS;
        if (s_focus_box)
            lv_obj_set_style_border_color(s_focus_box, lv_color_hex(0x4CD964), 0);
    } else if (focus_result < 0) {
        s_focus_waiting = false;
        s_focus_box_until = lv_tick_get() + CAMERA_NOTICE_MS;
        if (s_focus_box)
            lv_obj_set_style_border_color(s_focus_box, lv_color_hex(0xFF3B30), 0);
    }
    if (s_focus_waiting && !focus_busy) {
        /* 停止预览/锁屏/切模式会中止对焦且不产生结果，直接收起对焦框。 */
        focus_box_hide();
    }
    if (s_focus_box_until &&
        (int32_t)(lv_tick_get() - s_focus_box_until) >= 0) {
        focus_box_hide();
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
        break;
    case CAMERA_PREVIEW_CAPTURING:
        set_hint("保存中...", true);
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

    /* 对焦框：透明底色、白色 2 px 边框；不接收触摸，点击交给 page。 */
    s_focus_box = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_focus_box);
    lv_obj_set_size(s_focus_box, CAMERA_FOCUS_BOX_SIZE, CAMERA_FOCUS_BOX_SIZE);
    lv_obj_set_style_bg_opa(s_focus_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_focus_box, 2, 0);
    lv_obj_set_style_border_color(s_focus_box, lv_color_white(), 0);
    lv_obj_set_style_radius(s_focus_box, 8, 0);
    lv_obj_set_style_pad_all(s_focus_box, 0, 0);
    lv_obj_remove_flag(s_focus_box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_focus_box, LV_OBJ_FLAG_HIDDEN);

    s_hint = lv_label_create(s_page);
    lv_label_set_text(s_hint, "正在启动相机...");
    lv_obj_set_style_text_color(s_hint, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_hint, ui_font_18(), 0);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_hint);
    lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);

    /* ---- 底部快门键 ----
     * 外圈是 92x92 的透明圆形容器，只有 2 px 白色边框；内圈是 64x64
     * 白色实心圆。两者之间约 12 px 的透明空隙透出取景画面，形成
     * “白色圆环包围按键”的视觉。外圈最后创建，位于 canvas/对焦框之上。
     *
     * 点击热区是整个外圈：内圈不可点击，触摸会落到外圈；外圈不设
     * EVENT_BUBBLE，所以点按钮不会触发 page 的点击对焦，也不会干扰
     * 主屏手势（按钮位于底部中央，远离左右边缘起点）。 */
    s_shutter = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_shutter);
    lv_obj_set_size(s_shutter, CAMERA_SHUTTER_OUTER_SIZE, CAMERA_SHUTTER_OUTER_SIZE);
    lv_obj_set_style_bg_opa(s_shutter, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_shutter, CAMERA_SHUTTER_RING_WIDTH, 0);
    lv_obj_set_style_border_color(s_shutter, lv_color_white(), 0);
    lv_obj_set_style_radius(s_shutter, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(s_shutter, 0, 0);
    lv_obj_remove_flag(s_shutter, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_shutter, LV_OBJ_FLAG_CLICKABLE);
    /* 相机快门是自定义 lv_obj 按钮：按下/松开通过全局输入钩子触发
     * click-down/click-up，与内圆透明度按压反馈同步。 */
    ui_haptic_button_mark(s_shutter);
    lv_obj_align(s_shutter, LV_ALIGN_BOTTOM_MID, 0, -CAMERA_SHUTTER_BOTTOM);

    s_shutter_inner = lv_obj_create(s_shutter);
    lv_obj_remove_style_all(s_shutter_inner);
    lv_obj_set_size(s_shutter_inner, CAMERA_SHUTTER_INNER_SIZE,
                    CAMERA_SHUTTER_INNER_SIZE);
    lv_obj_set_style_bg_color(s_shutter_inner, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_shutter_inner, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_shutter_inner, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(s_shutter_inner, 0, 0);
    lv_obj_remove_flag(s_shutter_inner,
                       LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(s_shutter_inner);

    /* 外圈事件：按下把内圈降到 70% 不透明度；松开/滑出恢复；CLICKED
     * 时执行快门动作。PRESS_LOST 与 RELEASED 共用恢复回调，避免手指
     * 滑出按钮后一直保持半透明。 */
    lv_obj_add_event_cb(s_shutter, shutter_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_shutter, shutter_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_shutter, shutter_released_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_shutter, shutter_clicked_cb, LV_EVENT_CLICKED, NULL);

    camera_preview_set_frame_callback(camera_frame_cb);
    volume_keys_set_camera_callback(ui_camera_handle_key);
    lv_timer_create(camera_timer_cb, CAMERA_HINT_POLL_MS, NULL);
    /* 点击对焦：page 本身是 clickable，canvas 被显式设为不可点击，因此
     * canvas 上的触摸会落到 page；EVENT_BUBBLE 保持边缘手势不受影响。 */
    lv_obj_add_event_cb(s_page, camera_page_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_page, camera_page_released_cb, LV_EVENT_RELEASED, NULL);
    ESP_LOGI(TAG, "Camera page ready; GPIO35=shutter, photo only");
}

lv_obj_t *ui_camera_get_page(void)
{
    return s_page;
}

void ui_camera_on_mode_enter(void)
{
    /* 每次进入拍照页恢复快门键不透明，并清理上一次的提示/对焦状态。 */
    if (s_shutter_inner) lv_obj_set_style_opa(s_shutter_inner, LV_OPA_COVER, 0);
    s_notice_until = 0;
    focus_box_hide();
    s_tap_press_valid = false;
    (void)camera_preview_take_focus_result();
    set_canvas_visible(false);
    set_hint("正在启动相机...", true);
    volume_keys_set_mode(VOLUME_KEYS_MODE_CAMERA);
    camera_preview_request_start();
}

void ui_camera_on_mode_leave(void)
{
    volume_keys_set_mode(VOLUME_KEYS_MODE_VOLUME);
    camera_preview_request_stop();
    /* 恢复快门键透明度，防止按压中途退出后一直变暗。 */
    if (s_shutter_inner) lv_obj_set_style_opa(s_shutter_inner, LV_OPA_COVER, 0);
    focus_box_hide();
    s_tap_press_valid = false;
    (void)camera_preview_take_focus_result();
    set_canvas_visible(false);
    set_hint(NULL, false);
}

void ui_camera_close_for_lock(void)
{
    /* 锁屏盖住本页；先恢复音量键语义并停止 CSI/PPA，防止锁屏 MJPEG
     * 与摄像头同时占用硬件资源。解锁后 500 ms 定时器会自动重启预览。 */
    volume_keys_set_mode(VOLUME_KEYS_MODE_VOLUME);
    camera_preview_request_stop();
    if (s_shutter_inner) lv_obj_set_style_opa(s_shutter_inner, LV_OPA_COVER, 0);
    focus_box_hide();
    s_tap_press_valid = false;
    (void)camera_preview_take_focus_result();
    set_canvas_visible(false);
    set_hint(NULL, false);
}

void ui_camera_handle_key(camera_key_event_t event)
{
    if (!lvgl_port_lock(5)) return;
    if (!page_is_shown() || ui_lockscreen_is_visible() || system_power_is_active() ||
        ui_manager_get_current_mode() != UI_MODE_CAMERA) {
        lvgl_port_unlock();
        return;
    }

    /* 一轮拍照（取图/编码/保存/预览恢复）或点击对焦完成前不响应快门；
     * 连击事件直接丢弃，避免排队第二次拍照或中途移镜。GPIO34 不再产生
     * 相机事件，这里只处理 Camera key 的快门。 */
    if (camera_preview_capture_busy() || camera_preview_focus_busy()) {
        lvgl_port_unlock();
        return;
    }

    (void)event;
    camera_shutter_action();
    lvgl_port_unlock();
}
