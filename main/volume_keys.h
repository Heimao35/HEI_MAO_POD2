#pragma once
#include "camera_controls.h"
#include "esp_err.h"

/* GPIO35 音量+、GPIO34 音量-。按键按下接地，内部上拉；主 UI 和
 * screen_power_init 完成后在 LVGL 锁外调用。无 GPIO ISR、无音频 I/O。
 * 熄屏且音频准备/播放中允许静默调节，不亮屏；无音频时不添加唤醒源。
 *
 * 拍照模式只复用 GPIO35 作为快门；GPIO34 在拍照页不再具有切换/动作
 * 语义。退出拍照页/锁屏后必须恢复 VOLUME_KEYS_MODE_VOLUME，音量值不变。 */
esp_err_t volume_keys_init(void);

typedef enum {
    VOLUME_KEYS_MODE_VOLUME = 0,
    VOLUME_KEYS_MODE_CAMERA,
} volume_keys_mode_t;

/* 原子切换按键语义；相机模式只响应首次按下，不连发。 */
void volume_keys_set_mode(volume_keys_mode_t mode);

/* 相机模式事件回调，在按键任务上下文调用；只应投递请求，不等待 I/O。 */
typedef void (*volume_keys_camera_cb_t)(camera_key_event_t event);
void volume_keys_set_camera_callback(volume_keys_camera_cb_t cb);
