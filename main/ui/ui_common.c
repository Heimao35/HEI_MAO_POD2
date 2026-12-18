/**
 * @file ui_common.c
 * @brief UI 公共实现 —— 全局设备状态单例、主屏幕获取
 */

#include "ui_common.h"
#include "haptic.h"
#include <string.h>

/** 全局设备状态（单例），初始值为全零 / false */
static ui_device_state_t s_device_state = {
    .wifi_connected    = false,
    .bt_connected      = false,
    .headphone_inserted = false,
    .sd_card_inserted  = false,
    .speaker_module_present = false,
    .charging          = false,
    .power_valid       = false,
    .battery_present   = false,
    .battery_pct_valid = false,
    .vbus_present      = false,
    .battery_pct       = 0,
    .brightness        = 80,
    .manual_brightness = 80,
    .volume            = 50,
    .auto_brightness   = false,
    .time_valid        = false,
    .weekday           = 0,
    .hour              = 0,
    .minute            = 0,
    .year              = 0,
    .month             = 0,
    .day               = 0,
};

/**
 * @brief 获取全局设备状态指针
 * @return 指向静态全局 ui_device_state_t 的指针，所有模块共享
 */
ui_device_state_t *ui_get_device_state(void)
{
    return &s_device_state;
}

/**
 * @brief 获取 LVGL 当前活动屏幕
 * @return lv_obj_t* 当前屏幕对象
 */
lv_obj_t *ui_get_screen(void)
{
    return lv_screen_active();
}

/* ======================== 按钮点击触觉输入钩子 ======================== */

/*
 * 为什么挂在 LVGL 输入设备而不是逐个按钮注册事件：
 * - 输入设备的 PRESSED/RELEASED 事件只发生一次，不受对象 EVENT_BUBBLE
 *   影响，不会出现父容器/子控件重复触发；
 * - 钩子只判断“本次按下目标是不是按钮类控件”，然后非阻塞调用
 *   haptic_play()；I2C 触发在 haptic worker 中完成，本回调不等待硬件。
 *
 * 按钮识别：
 * - lv_button_create() 创建的对象按 lv_button_class 自动识别；
 * - 自定义 lv_obj_create() 按钮通过 ui_haptic_button_mark() 打
 *   LV_OBJ_FLAG_USER_1 标记；
 * - 列表卡片/滚动网格不标记，避免滑动列表时误触发。
 */
static lv_obj_t *s_haptic_press_obj;

static bool ui_haptic_is_button(lv_obj_t *obj)
{
    if (!obj) return false;
    if (lv_obj_has_class(obj, &lv_button_class)) return true;
    return lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_1);
}

static void ui_haptic_indev_event_cb(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_param(event);

    if (code == LV_EVENT_PRESSED) {
        /* 每次新触摸都先清掉上一次未收到 RELEASED 的残留状态（例如滚动
         * 接管导致按压丢失），保证不会把后续释放误判成按钮松开。 */
        s_haptic_press_obj = NULL;
        if (!ui_haptic_is_button(obj)) return;
        if (lv_obj_has_state(obj, LV_STATE_DISABLED)) return;
        s_haptic_press_obj = obj;
        haptic_play(HAPTIC_EVENT_CLICK_DOWN);
    } else if (code == LV_EVENT_RELEASED) {
        if (!s_haptic_press_obj) return;
        lv_obj_t *pressed = s_haptic_press_obj;
        s_haptic_press_obj = NULL;
        /* 只有松手仍落在同一个按下目标上才播“松开”脉冲；滑动/被滚动
         * 接管（PRESS_LOST）不播，避免列表滚动时连续两次震动。 */
        if (obj == pressed) haptic_play(HAPTIC_EVENT_CLICK_UP);
    } else if (code == LV_EVENT_INDEV_RESET) {
        s_haptic_press_obj = NULL;
    }
}

void ui_haptic_install_input_hook(void)
{
    static bool installed;
    if (installed) return;
    lv_indev_t *indev = lv_indev_get_next(NULL);
    if (!indev) return;
    lv_indev_add_event_cb(indev, ui_haptic_indev_event_cb, LV_EVENT_ALL, NULL);
    installed = true;
}
