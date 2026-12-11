/**
 * @file camera_preview.h
 * @brief OV5647 预览 / 单张拍照后台管线。
 *
 * 预览：OV5647 RAW8 800x640 @50fps -> CSI -> ISP（裁 640x640）-> PPA
 *       -> RGB565 460x460 -> LVGL canvas。
 * 拍照：暂停预览 -> OV5647 RAW10 1920x1080 -> ISP 中心裁 1080x1080 ->
 *       硬件 JPEG -> SD。照片保持方形，与拍照页取景器一致。
 *
 * 所有 CSI/ISP/PPA/I2C/SD 操作都在 camera worker 中执行；UI 只投递
 * 原子请求并读取状态。LVGL canvas 的缓冲切换由 frame callback 完成。
 */
#ifndef CAMERA_PREVIEW_H
#define CAMERA_PREVIEW_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CAMERA_PREVIEW_IDLE = 0,
    CAMERA_PREVIEW_STARTING,
    CAMERA_PREVIEW_STREAMING,
    CAMERA_PREVIEW_CAPTURING,
    CAMERA_PREVIEW_ERROR,
} camera_preview_state_t;

/** 一帧 460x460 RGB565 已写入稳定缓冲；回调在 camera worker 中执行。 */
typedef void (*camera_frame_cb_t)(const void *frame, uint32_t sequence);

/** 创建 worker/队列；不访问摄像头硬件。 */
esp_err_t camera_preview_init(void);

/** 注册帧回调（ui_camera 注册，回调内负责 LVGL 锁）。 */
void camera_preview_set_frame_callback(camera_frame_cb_t cb);

/** 请求开始/停止预览；均为异步、可在 LVGL 回调中调用。 */
void camera_preview_request_start(void);
void camera_preview_request_stop(void);

/** 请求单张拍照；只在 STREAMING 状态有效。 */
void camera_preview_request_capture(void);

/** 状态/空闲快照。camera_preview_is_idle() 为关机/Light-sleep 屏障使用。 */
camera_preview_state_t camera_preview_get_state(void);
bool camera_preview_is_active(void);
bool camera_preview_is_idle(void);

/** 一轮拍照动作（取图/编码/保存/预览恢复）是否仍在进行。 */
bool camera_preview_capture_busy(void);

/** 最近一次拍照结果：0=无新结果，1=成功，<0=esp_err_t。读取即清零。 */
int camera_preview_take_capture_result(void);

/** 是否检测到可用的 DW9714P AF VCM（开机探测结果）。 */
bool camera_preview_focus_supported(void);

/**
 * @brief 请求以 (x,y) 为中心执行一轮点击对焦。
 *
 * 坐标为 460x460 预览页屏幕坐标。只在 STREAMING 且没有拍照/对焦在途
 * 时接受；对焦在 camera worker 中异步执行，预览继续刷新。
 *
 * @return true 表示请求已接受；false 表示当前状态/硬件不允许。
 */
bool camera_preview_request_focus(uint16_t x, uint16_t y);

/** 一轮点击对焦是否仍在进行。 */
bool camera_preview_focus_busy(void);

/** 最近一次对焦结果：0=无新结果/被中止，1=成功，<0=失败。读取即清零。 */
int camera_preview_take_focus_result(void);

/** 已发布预览帧计数（诊断/测试）。 */
uint32_t camera_preview_frame_count(void);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_PREVIEW_H */
