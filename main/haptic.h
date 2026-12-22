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
    HAPTIC_EVENT_POWER,          /**< 开关机：500 ms 连续长震动（DRO 固定谐振频率） */
    HAPTIC_EVENT_RATCHET,        /**< 滚轮每跨过一档的短促棘轮“咔哒” */
    /**
     * 通知栏展开：一长一短两段震动（长 174 ms → 约 54 ms 间隔 →
     * 短 20 ms）。只由通知栏首次展开时非阻塞投递。
     */
    HAPTIC_EVENT_NOTIFY,
    /**
     * 充电插入“充能”波形：约 800 ms 连续长震动（DRO 宽频扫频），
     * 音调从 84 Hz 连续升到 232 Hz，幅度平滑渐强后淡出。由 PMIC
     * 检测到 VBUS 插入时非阻塞投递。
     */
    HAPTIC_EVENT_CHARGE_IN,
    /**
     * 充电结束“泄放”波形：约 800 ms 连续长震动，是 CHARGE_IN 的
     * 严格时间反演：音调从 232 Hz 连续降到 84 Hz，幅度平滑衰减。
     * 充电拔出或充满/停止充电时投递。
     */
    HAPTIC_EVENT_CHARGE_OUT,
} haptic_event_t;

/** 创建队列和常驻 worker；不等待 DA7280/DCDC1 就绪，不阻塞启动。 */
esp_err_t haptic_init(void);

/** 非阻塞投递震动事件；队列满或尚未初始化时直接丢弃。 */
void haptic_play(haptic_event_t event);

/**
 * @brief 开始“两短一长”震动提醒：每轮两短一长，重复 rounds 轮。
 *
 * 番茄钟使用 10 轮；闹钟使用 60 轮，共用同一套节拍与 DA7280 波形。
 * 非阻塞：只向 haptic worker 队列投递控制命令；真正的 RTWM 序列触发与
 * 轮次节拍全部由 worker 用 esp_timer_get_time() 驱动，绝不在 LVGL
 * 回调/ISR 中等待。返回 false 表示 rounds 为 0、DA7280 尚未就绪或队列
 * 已满，此时不会进入提醒状态。提醒进行期间普通点击类事件会被 worker
 * 丢弃，直到自然播完或调用 haptic_stop_timer_alarm()。
 */
bool haptic_start_alarm_rounds(uint8_t rounds);

/**
 * @brief 开始“计时结束”震动提醒：两短一长为一轮，共播放十轮。
 *
 * 等价于 haptic_start_alarm_rounds(10)，保留给番茄钟使用。
 */
bool haptic_start_timer_alarm(void);

/**
 * @brief 立即停止正在播放的计时结束/闹钟震动提醒（非阻塞）。
 *
 * 立即清除逻辑 active 状态并向 worker 投递停止命令；worker 在 I2C
 * 允许的最短时间内停止 DA7280 RTWM 序列并丢弃队列中残留的点击事件。
 * 可在 LVGL 回调中安全调用。
 */
void haptic_stop_timer_alarm(void);

/**
 * @brief 查询计时结束/闹钟提醒是否仍在播放/等待播放。
 *
 * 从成功调用 haptic_start_alarm_rounds()/haptic_start_timer_alarm()
 * 起为 true；自然完成全部轮次（含最后一段长震动的实际时长）或调用
 * haptic_stop_timer_alarm() 后为 false。用于通知栏在震动结束前禁止
 * 自动收起。
 */
bool haptic_timer_alarm_active(void);

/**
 * @brief 关机/重启前的同步长震动反馈。
 *
 * 仅在 DA7280 已就绪且队列投递成功时返回 true；随后阻塞等待约
 * 540 ms（500 ms 连续长震动 + 余量，受 timeout_ms 上限约束）以保证
 * 震动在 PMIC 断电前完成。只能在非 LVGL 任务（如 system_power worker）调用，
 * 不可在 LVGL 回调、ISR 或持 LVGL 锁时调用。
 */
bool haptic_power_feedback(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* HAPTIC_H */
