/**
 * @file pomodoro.h
 * @brief 番茄钟后台计时与结束提醒（与 LVGL 页面生命周期解耦）。
 *
 * 设计目标：
 * - 计时状态在独立 worker 中推进：离开时钟模式、进入锁屏甚至熄屏
 *   Light-sleep 期间都不会停止；时间基准使用 esp_timer_get_time()，
 *   该时钟在 light-sleep 唤醒后由 IDF 补偿（单调、微秒级）。
 * - UI 只读取无锁快照（phase / remaining_s / total_s / revision），
 *   不直接碰硬件；结束前的提醒状态与结束时触发的 DA7280 震动提醒都
 *   由本模块 worker 通过 haptic 门面完成，不依赖 LVGL 定时器是否运行。
 * - 所有命令通过队列交给 worker 串行处理，避免 LVGL 回调与 worker
 *   同时修改状态/触发停止造成竞态；队列投递均采用 0 超时非阻塞。
 */
#ifndef POMODORO_H
#define POMODORO_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 番茄钟提前提醒窗口：剩余 3 秒时进入 WARNING，通知栏显示“时间到！”。 */
#define POMODORO_NOTICE_LEAD_US (3LL * 1000LL * 1000LL)

/** 番茄钟阶段（供 UI 页面与通知栏控制器共同判断显示逻辑）。 */
typedef enum {
    POMODORO_PHASE_IDLE = 0, /**< 空闲：未计时，未提醒 */
    POMODORO_PHASE_FOCUS,    /**< 计时中，剩余时间大于 3 秒 */
    POMODORO_PHASE_WARNING,  /**< 计时中，剩余时间 <= 3 秒：通知栏展开并保持 */
    POMODORO_PHASE_ALARM,    /**< 倒计时结束：正在播放十轮“两短一长”震动 */
} pomodoro_phase_t;

/** 无锁状态快照；UI 每次定时器读取一个副本即可。 */
typedef struct {
    pomodoro_phase_t phase; /**< 当前阶段 */
    uint32_t remaining_s;   /**< 剩余秒数（向上取整）；IDLE/ALARM 为 0 */
    uint32_t total_s;       /**< 本次设定的总秒数；IDLE/ALARM 为 0 */
    /**
     * 状态版本号：phase 或 remaining_s 每变化一次递增。UI 据此跳过
     * 无变化的重复刷新，同时保留每秒滚动数字动画的触发时机。
     */
    uint32_t revision;
} pomodoro_snapshot_t;

/**
 * @brief 创建番茄钟 worker 队列与常驻任务（PSRAM 栈）。
 *
 * 不访问 Flash/NVS；不等待 DA7280 就绪。可重复调用，已初始化时直接
 * 返回 ESP_OK。建议在 haptic_init() 之后、UI 可用之前调用。
 */
esp_err_t pomodoro_init(void);

/**
 * @brief 设定并启动/重启倒计时（非阻塞）。
 *
 * - 会替换当前倒计时；
 * - 若上一轮正在播放结束震动提醒，会先停止提醒再开始新计时；
 * - duration_s 为 0 或模块未初始化时返回 false。
 */
bool pomodoro_start(uint32_t duration_s);

/**
 * @brief 取消倒计时/提示，并立即停止结束震动提醒（非阻塞）。
 *
 * 页面中央点击取消、通知栏“停止”按键均调用此接口。worker 串行执行：
 * 若当前处于 ALARM 阶段会调用 haptic_stop_timer_alarm()；随后状态回到
 * IDLE，UI 快照在数十毫秒内更新。状态从 WARNING/ALARM 变为 IDLE 时
 * UI 通知控制器据此收起或保持通知栏。
 */
void pomodoro_cancel(void);

/** @brief 复制当前状态快照（临界区极短，可在 LVGL 定时器/回调调用）。 */
void pomodoro_get_snapshot(pomodoro_snapshot_t *out);

/**
 * @brief 熄屏 Light-sleep 期间是否需要保持 CPU 活跃。
 *
 * 在 WARNING（提前 3 秒）到 ALARM（十轮震动结束）期间返回 true：
 * DA7280 的短/长节拍由 worker 软件定时触发，必须让 CPU 按 100 ms 级
 * 节拍运行，不能被 1 秒一次的 light-sleep 周期拉长。由 screen_power
 * 的 dark_idle() 检查，等价于“播放中不进入 Light-sleep”。
 */
bool pomodoro_keep_awake(void);

#ifdef __cplusplus
}
#endif

#endif /* POMODORO_H */
