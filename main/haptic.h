/**
 * @file haptic.h
 * @brief DA7280 触觉反馈门面：UI 只投递事件，worker 独占 I2C0/波形触发。
 *
 * 非阻塞约定：
 * - haptic_play() 只向队列投递一个字节，超时为 0，可在 LVGL 回调中调用；
 * - I2C 初始化/波形上传/触发全部在独立 worker 任务中完成，不进入
 *   LVGL 锁、触摸 ISR 或音频关键路径。
 */
#ifndef HAPTIC_H
#define HAPTIC_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAPTIC_EVENT_CLICK_DOWN = 0, /**< 按下：较重、较实的短促脉冲 */
    HAPTIC_EVENT_CLICK_UP,       /**< 松开：较轻的短促回弹脉冲 */
    HAPTIC_EVENT_SWITCH,         /**< 开关：与 120 ms 旋钮滑动同步的两段式 */
    HAPTIC_EVENT_POWER,          /**< 开机/关机：约 207 ms 的三段渐强长震动 */
    HAPTIC_EVENT_RATCHET,        /**< 滚轮每跨过一档的短促棘轮“咔哒” */
} haptic_event_t;

/** 创建队列和常驻 worker；不等待 DA7280/DCDC1 就绪，不阻塞启动。 */
esp_err_t haptic_init(void);

/** 非阻塞投递震动事件；队列满或尚未初始化时直接丢弃。 */
void haptic_play(haptic_event_t event);

/**
 * @brief 关机/重启前的同步长震动反馈。
 *
 * 仅在 DA7280 已就绪且队列投递成功时返回 true；随后阻塞等待约
 * 207 ms（加少量余量，受 timeout_ms 上限约束）以保证震动在 PMIC
 * 断电前完成。只能在非 LVGL 任务（如 system_power worker）调用，
 * 不可在 LVGL 回调、ISR 或持 LVGL 锁时调用。
 */
bool haptic_power_feedback(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* HAPTIC_H */
