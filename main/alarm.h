/**
 * @file alarm.h
 * @brief 闹钟后台模块：最多 5 个按星期重复的闹钟、RTC 时间匹配与震动响铃。
 *
 * 机制移植自示例工程的 app_alarm：
 * - 每个槽保存 enabled / hour / minute / wday_mask（bit0=周日..bit6=周六，
 *   与 PCF85063TP 的 RTC weekday 编码一致）；
 * - 后台任务轮询 rtc_clock_get_snapshot() 的 RAM 快照（不做 I2C），
 *   时间匹配且该分钟未触发过时开始响铃，每分钟最多触发一次；
 * - 响铃震动复用番茄钟的“两短一长”波形，共 60 轮（约 47.6 秒），
 *   可被 alarm_stop_ringing() 立即停止；
 * - 设置持久化沿用现有 player_settings 的 TLV/NVS 快照链路：本模块只
 *   持有 RAM，UI 修改后由 player_settings_capture() 统一读取并 3 秒合并
 *   保存，绝不在此模块或 UI 回调中直接写 Flash。
 */
#ifndef ALARM_H
#define ALARM_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 闹钟槽数量（与示例工程一致，最多 5 个）。 */
#define ALARM_COUNT            5
/** 响铃震动轮数：与番茄钟相同的两短一长，闹钟播放 60 轮。 */
#define ALARM_RING_ROUNDS      60U

/**
 * @brief 单个闹钟槽（RAM 表示）。
 *
 * wday_mask 使用 RTC 编码：bit0=周日、bit1=周一 ... bit6=周六。UI 按
 * “周一..周天”的顺序展示按钮，但内部掩码与 RTC weekday 字段直接对应。
 */
typedef struct {
    bool    enabled;
    uint8_t hour;      /**< 0..23 */
    uint8_t minute;    /**< 0..59 */
    uint8_t wday_mask; /**< bit0=周日 .. bit6=周六 */
} alarm_slot_t;

/** 响铃状态快照（通知栏控制器读取）。 */
typedef struct {
    bool     ringing;  /**< 当前是否处于响铃提醒中 */
    uint8_t  hour;     /**< 正在响铃的闹钟设定时（用于“闹钟：时:分”文本） */
    uint8_t  minute;   /**< 正在响铃的闹钟设定分 */
    uint32_t revision; /**< 状态版本号：响铃开始/结束递增 */
} alarm_status_t;

/**
 * @brief 初始化闹钟模块：从 player_settings RAM 快照恢复槽位并启动后台任务。
 *
 * 必须在 player_settings_init() 之后调用（只读取 RAM，不访问 Flash）；
 * 创建常驻低优先级 PSRAM 栈任务（不访问 NVS/Flash）。可重复调用。
 */
esp_err_t alarm_init(void);

/** @brief 读取指定槽位（临界区拷贝，任何任务可安全调用）。 */
void alarm_get_slot(int index, alarm_slot_t *out);

/**
 * @brief 更新指定槽位（仅改 RAM；越界/非法字段会被夹到合法范围）。
 *
 * 调用方通常在 LVGL 锁内（UI 回调）；真正的 NVS 保存由现有 3 秒合并
 * 设置快照完成。不直接停止正在进行的响铃。
 */
void alarm_set_slot(int index, const alarm_slot_t *slot);

/** @brief 一次性复制全部槽位，供 player_settings_capture() 生成设置快照。 */
void alarm_get_all(alarm_slot_t out[ALARM_COUNT]);

/**
 * @brief 是否存在任意已启用的闹钟槽位。
 *
 * 仅表示用户开启过闹钟（armed 状态），不代表当前正在响铃；状态栏闹钟
 * 图标使用该查询，和示例工程的状态栏提示语义一致。
 */
bool alarm_any_enabled(void);

/** @brief 读取响铃状态快照（临界区拷贝）。 */
void alarm_get_status(alarm_status_t *out);

/**
 * @brief 立即停止当前响铃（含震动）并清除 ringing 状态（非阻塞）。
 *
 * 通知栏“停止”按钮/页面关闭时调用；可在 LVGL 回调中安全执行，I2C
 * 停止命令由 haptic worker 异步完成。
 */
void alarm_stop_ringing(void);

/**
 * @brief 响铃期间是否需要阻止熄屏 Light-sleep。
 *
 * 两短一长 60 轮节拍由 haptic worker 100 ms 级定时驱动，必须让 CPU
 * 保持运行；由 screen_power 的 dark_idle() 与 pomodoro_keep_awake() 一并检查。
 */
bool alarm_keep_awake(void);

#ifdef __cplusplus
}
#endif

#endif /* ALARM_H */
