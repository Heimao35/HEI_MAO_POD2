/**
 * @file ui_camera.h
 * @brief 拍照模式页面（实时预览 + 拍照/录像模式状态）。
 *
 * 页面本身不访问 CSI/ISP/PPA/I2C/SD；camera_preview worker 负责硬件，
 * 本模块只维护 canvas、提示文字和物理按键语义。
 */
#ifndef UI_CAMERA_H
#define UI_CAMERA_H

#include "camera_controls.h"
#include "ui_common.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_camera_create(lv_obj_t *parent);
lv_obj_t *ui_camera_get_page(void);

/** ui_manager 在模式切换/锁屏时调用（持有 LVGL 锁）。 */
void ui_camera_on_mode_enter(void);
void ui_camera_on_mode_leave(void);
void ui_camera_close_for_lock(void);

/** volume_keys 的相机模式回调；可在非 LVGL 任务中调用。 */
void ui_camera_handle_key(camera_key_event_t event);

#ifdef __cplusplus
}
#endif

#endif /* UI_CAMERA_H */
