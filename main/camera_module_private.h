/**
 * @file camera_module_private.h
 * @brief camera_module 与 camera_preview 之间的 sensor 句柄交接。
 *
 * 只允许摄像头实现文件包含；UI/host 测试不应依赖 esp_cam_sensor 类型。
 */
#ifndef CAMERA_MODULE_PRIVATE_H
#define CAMERA_MODULE_PRIVATE_H

#include "esp_cam_sensor.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 开机初始化后常驻的 OV5647 设备；未检测到时为 NULL。 */
esp_cam_sensor_device_t *camera_module_sensor(void);
const esp_cam_sensor_format_t *camera_module_preview_format(void);
const esp_cam_sensor_format_t *camera_module_still_format(void);

/**
 * @brief 通过 OV5647 PAD 寄存器把 GPIO0 拉高，给 DW9714P 的 XSD 使能。
 *
 * 已实测确认 DW9714P 的 XSD 接在 OV5647 GPIO0。实现与 esp_cam_sensor 的
 * CONFIG_CAMERA_OV5647_ENABLE_MOTOR_BY_GPIO0 相同：写 0x3002=1、
 * 0x3010=1、0x300D=1，并等待 12 ms。
 *
 * OV5647 的格式表会把 0x3002 写回 0，因此每次 esp_cam_sensor_set_format()
 * 之后都必须重新调用。camera_preview 在预览打开、切 1920x1080 拍照和
 * 恢复预览后都会重新拉高 GPIO0 并写回上次的 VCM DAC 位置。
 */
esp_err_t camera_module_af_pad_high(void);

/**
 * @brief 传感器 SCCB 无响应时复位 I2C 总线并重新读取 PID。
 *
 * IO27/IO29 已由硬件固定，这里不再操作任何 GPIO。用于预览停流/重新
 * 进入时写寄存器失败的自愈；成功后调用方需要重新
 * esp_cam_sensor_set_format() 写回格式。
 */
esp_err_t camera_module_recover(void);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_MODULE_PRIVATE_H */
