/**
 * @file camera_module.h
 * @brief 摄像头模块开机检测（不再支持运行中热插拔）。
 *
 * 上电后只检查一次 IO28；若为低电平，再用现有 I2C1 初始化 OV5647
 * sensor（SCCB 地址 0x36，PID 0x5647）。检测结果在本轮运行期间保持不变：
 * 开机没有模块就永久隐藏拍照入口；开机有模块就保留入口，不再响应拔出。
 *
 * 本模块不访问 CSI/ISP/PPA，也不访问 LVGL。sensor 句柄在开机初始化后
 * 常驻，由 camera_preview 在进入拍照页时复用，避免二次 SCCB 探测。
 */
#ifndef CAMERA_MODULE_H
#define CAMERA_MODULE_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CAMERA_MODULE_NONE = 0,
    CAMERA_MODULE_OV5647,
} camera_module_type_t;

/**
 * @brief 开机检测一次并初始化 OV5647。
 *
 * 必须在 PMIC 初始化之后调用（I2C1 已由 PMIC 创建）。若 IO28 为高，
 * 直接返回 ESP_OK 并保持 present=false；若 IO28 为低但 SCCB 初始化失败，
 * 返回错误但不会在后续运行中重试。
 */
esp_err_t camera_module_init(void);

/** @brief 本轮开机是否检测到并成功初始化 OV5647（常量快照）。 */
bool camera_module_is_present(void);

/** @brief 本轮开机识别到的模块类型。 */
camera_module_type_t camera_module_get_type(void);

/**
 * @brief 本轮开机是否检测到 DW9714P 自动对焦 VCM。
 *
 * DW9714P 与 OV5647 共用 I2C1：先探测 0x0C（7-bit，手册 0x18 8-bit
 * 写地址的常见解释），再探测 0x18。没有 VCM 时点击对焦直接提示不支持。
 */
bool camera_module_af_supported(void);

/**
 * @brief 设置 DW9714P DAC 焦点位置。
 *
 * 使用普通模式 direct write（2 字节，不写寄存器地址、不做 DLC/LSC
 * 初始化），与 MTK FM50AF 示例一致。只能在相机 worker 中调用。
 *
 * @param position 0..1023；0 为镜头 INF 端，1023 为 MACRO 端。
 * @return ESP_OK 或 I2C 错误；未检测到 VCM 时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t camera_module_af_set_position(int position);

/** @brief 当前记录的 DAC 位置；未检测到 VCM 时为 0。 */
int camera_module_af_get_position(void);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_MODULE_H */
