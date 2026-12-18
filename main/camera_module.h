/**
 * @file camera_module.h
 * @brief OV5647 摄像头模块初始化（开机识别由 module_manager 负责）。
 *
 * 插座识别已统一交给 module_manager：开机只在 IO31 未检出扬声器上拉、
 * 且 IO28 读出摄像头下拉时，才调用 camera_module_init() 用现有 I2C1
 * 初始化 OV5647 sensor（SCCB 地址 0x36，PID 0x5647）。检测结果在本轮
 * 运行期间保持不变，运行中不响应拔出/重插。
 *
 * 本模块不访问 IO28/IO31 识别脚，也不访问 CSI/ISP/PPA 或 LVGL。sensor
 * 句柄在开机初始化后常驻，由 camera_preview 进入拍照页时复用，避免二次
 * SCCB 探测。IO27/IO29 保持复位默认输入，固件完全不配置或驱动。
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
 * @brief 在 module_manager 判定为摄像头模块后初始化 OV5647。
 *
 * 必须在 PMIC 初始化之后调用（I2C1 已由 PMIC 创建）。本函数不再读取
 * IO28；若 SCCB 初始化失败会返回错误并保持 present=false，不重试。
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
