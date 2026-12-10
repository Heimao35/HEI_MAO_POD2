/**
 * @file camera_controls.h
 * @brief 拍照模式共用的按键/拍摄模式定义。
 *
 * 这里只放纯枚举，避免 volume_keys、ui_camera 和 camera_preview 之间
 * 互相包含实现头文件。物理键映射在 volume_keys.c 内集中定义。
 */
#ifndef CAMERA_CONTROLS_H
#define CAMERA_CONTROLS_H

#ifdef __cplusplus
extern "C" {
#endif

/** 拍照模式下的物理键事件。 */
typedef enum {
    CAMERA_KEY_SHUTTER = 0,   /**< 快门：拍照/开始或停止录像（录像后续实现）。 */
    CAMERA_KEY_MODE,          /**< 在拍照与录像模式之间切换。 */
} camera_key_event_t;

/** 拍照页当前拍摄模式。 */
typedef enum {
    CAMERA_CAPTURE_PHOTO = 0, /**< 单张拍照。 */
    CAMERA_CAPTURE_VIDEO,     /**< 录像（本轮只保留状态/UI，录制管线后续实现）。 */
} camera_capture_mode_t;

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_CONTROLS_H */
