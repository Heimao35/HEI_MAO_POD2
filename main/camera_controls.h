/**
 * @file camera_controls.h
 * @brief 拍照模式的物理键事件定义。
 *
 * 这里只放纯枚举，避免 volume_keys、ui_camera 和 camera_preview 之间
 * 互相包含实现头文件。物理键映射在 volume_keys.c 内集中定义。
 *
 * 录像功能已从主分支移除：GPIO34 在拍照页不再具有“拍照/录像切换”
 * 语义；拍照页只使用 GPIO35 快门事件。
 */
#ifndef CAMERA_CONTROLS_H
#define CAMERA_CONTROLS_H

#ifdef __cplusplus
extern "C" {
#endif

/** 拍照模式下的物理键事件。 */
typedef enum {
    CAMERA_KEY_SHUTTER = 0,   /**< 快门：拍摄单张照片。 */
} camera_key_event_t;

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_CONTROLS_H */
