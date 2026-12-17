/**
 * @file alarm.c
 * @brief 闹钟后台任务实现（RTC 分钟匹配 + 60 轮两短一长震动）。
 *
 * 线程模型：
 * - 槽位与响铃状态由 s_lock 自旋锁保护（UI 任务读写、worker 读取）；
 * - worker 只读 rtc_clock 的 RAM 快照与槽位拷贝，触发时调用
 *   haptic_start_alarm_rounds(ALARM_RING_ROUNDS) 并在本地记录本次响铃
 *   代次；结束条件优先使用 haptic_timer_alarm_active() 的真实完成状态，
 *   保证通知栏 hold 直到震动真正结束；另有硬超时兜底防止状态卡死；
 * - 若 DA7280 暂不可用（haptic 返回 false），仍进入有界 fallback 响铃
 *   时长以展示通知，避免状态永远卡住；停止按钮仍然有效。
 *
 * 本任务不访问 NVS/Flash/OTA，可以用 worker_task_create() 的 PSRAM 栈。
 */

#include "alarm.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "haptic.h"
#include "player_settings.h"
#include "rtc_clock.h"
#include "worker_task.h"

static const char *TAG = "alarm";

#define ALARM_TASK_STACK        4096U
#define ALARM_TASK_PRIO         3U
#define ALARM_POLL_MS           100U
/* 60 轮兜底时长：与 haptic.c 节拍一致，最后一段长震动开始于
 * (60-1)*800 + 200 = 47400 ms，174 ms 长震动 + 30 ms 余量 -> 47604 ms；
 * 再加 50 ms 裕量，DA7280 不存在时也不会立即结束通知。 */
#define ALARM_FALLBACK_RING_MS  \
    ((ALARM_RING_ROUNDS - 1U) * 800U + 200U + 174U + 30U + 50U)
/* 极端情况下 haptic active 卡住时的硬超时（略大于正常 60 轮时长）。 */
#define ALARM_HARD_TIMEOUT_MS   (ALARM_FALLBACK_RING_MS + 5000U)

static TaskHandle_t s_task;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static alarm_slot_t s_slots[ALARM_COUNT];
static bool s_ringing;
static uint8_t s_ring_hour, s_ring_minute;
static uint32_t s_revision;
static uint32_t s_ring_epoch;

/* 仅 alarm worker 访问：每个槽最近触发过的本地日历分钟 key。 */
static uint32_t s_fired_minute_key[ALARM_COUNT];

/* 仅 alarm worker 访问：当前响铃的检测上下文。 */
static bool s_local_ringing;
static bool s_local_haptic_started;
static uint32_t s_local_epoch;
static int64_t s_local_fallback_deadline_us;
static int64_t s_local_hard_deadline_us;

static uint8_t sanitize_hour(uint8_t h) { return h < 24U ? h : 0U; }
static uint8_t sanitize_minute(uint8_t m) { return m < 60U ? m : 0U; }

static uint32_t minute_key(const rtc_datetime_t *t)
{
    /* 与示例一致的本地日历分钟唯一键：包含年月日与时分，跨天/跨年不混。 */
    return (uint32_t)((((uint32_t)t->year * 13U + t->month) * 32U + t->day) *
                          24U + t->hour) *
                         60U +
               t->minute;
}

static void read_slots(alarm_slot_t out[ALARM_COUNT])
{
    portENTER_CRITICAL(&s_lock);
    memcpy(out, s_slots, sizeof(s_slots));
    portEXIT_CRITICAL(&s_lock);
}

/* 开始一次响铃：先请求 haptic 震动，再发布状态，确保 UI 看到 ringing
 * 时震动请求已经入队；随后在 worker 本地记录结束判定上下文。 */
static void begin_ring(uint8_t hour, uint8_t minute)
{
    const bool haptic_ok = haptic_start_alarm_rounds(ALARM_RING_ROUNDS);
    const int64_t now_us = esp_timer_get_time();

    portENTER_CRITICAL(&s_lock);
    s_ringing = true;
    s_ring_hour = hour;
    s_ring_minute = minute;
    s_ring_epoch++;
    s_revision++;
    const uint32_t epoch = s_ring_epoch;
    portEXIT_CRITICAL(&s_lock);

    s_local_ringing = true;
    s_local_haptic_started = haptic_ok;
    s_local_epoch = epoch;
    s_local_fallback_deadline_us =
        now_us + (int64_t)ALARM_FALLBACK_RING_MS * 1000LL;
    s_local_hard_deadline_us =
        now_us + (int64_t)ALARM_HARD_TIMEOUT_MS * 1000LL;

    if (!haptic_ok) {
        ESP_LOGW(TAG, "Ring started (haptic unavailable, fallback %u ms): %02u:%02u",
                 (unsigned)ALARM_FALLBACK_RING_MS, (unsigned)hour,
                 (unsigned)minute);
    } else {
        ESP_LOGI(TAG, "Ring started (%u rounds): %02u:%02u",
                 (unsigned)ALARM_RING_ROUNDS, (unsigned)hour,
                 (unsigned)minute);
    }
}

/* 推进响铃结束判定（worker 每 100 ms 调用）。 */
static void advance_ring_state(void)
{
    alarm_status_t st;
    alarm_get_status(&st);
    if (!st.ringing) {
        s_local_ringing = false;
        return;
    }
    if (!s_local_ringing) return; /* 只可能由本 worker 启动 */

    const int64_t now_us = esp_timer_get_time();
    bool done;
    if (s_local_haptic_started) {
        done = !haptic_timer_alarm_active() ||
               now_us >= s_local_hard_deadline_us;
    } else {
        done = now_us >= s_local_fallback_deadline_us;
    }
    if (!done) return;

    const bool haptic_still_active = haptic_timer_alarm_active();
    bool cleared = false;
    portENTER_CRITICAL(&s_lock);
    if (s_ringing && s_ring_epoch == s_local_epoch) {
        s_ringing = false;
        s_ring_epoch++;
        s_revision++;
        cleared = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (haptic_still_active) haptic_stop_timer_alarm();
    if (cleared) {
        ESP_LOGI(TAG, "Ring finished (%s)",
                 s_local_haptic_started ? "vibration complete" : "fallback timeout");
    }
    s_local_ringing = false;
}

static void alarm_worker(void *arg)
{
    (void)arg;
    for (;;) {
        advance_ring_state();

        rtc_clock_snapshot_t rt;
        rtc_clock_get_snapshot(&rt);
        if (rt.valid && rt.time.weekday <= 6U) {
            alarm_slot_t slots[ALARM_COUNT];
            read_slots(slots);
            const uint32_t mk = minute_key(&rt.time);
            const uint8_t wbit = (uint8_t)(1U << rt.time.weekday);
            bool should_ring = false;
            uint8_t trig_h = 0, trig_m = 0;
            for (int i = 0; i < ALARM_COUNT; ++i) {
                const alarm_slot_t *sl = &slots[i];
                if (!sl->enabled) continue;
                if (sl->hour != rt.time.hour || sl->minute != rt.time.minute)
                    continue;
                if ((sl->wday_mask & wbit) == 0U) continue;
                if (s_fired_minute_key[i] == mk) continue;
                s_fired_minute_key[i] = mk;
                if (!should_ring) {
                    should_ring = true;
                    trig_h = sl->hour;
                    trig_m = sl->minute;
                }
            }
            if (should_ring) {
                alarm_status_t st;
                alarm_get_status(&st);
                if (st.ringing) {
                    ESP_LOGI(TAG, "Alarm %02u:%02u matched while already ringing",
                             (unsigned)trig_h, (unsigned)trig_m);
                } else {
                    begin_ring(trig_h, trig_m);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(ALARM_POLL_MS));
    }
}

esp_err_t alarm_init(void)
{
    if (s_task) return ESP_OK;

    memset(s_fired_minute_key, 0xFF, sizeof(s_fired_minute_key));
    portENTER_CRITICAL(&s_lock);
    memset(s_slots, 0, sizeof(s_slots));
    s_ringing = false;
    s_ring_hour = 0;
    s_ring_minute = 0;
    s_revision++;
    s_ring_epoch++;
    portEXIT_CRITICAL(&s_lock);

    /* 开机恢复：player_settings_init() 已把 NVS 快照解码到 RAM；本函数
     * 只读取 RAM，不访问 Flash。 */
    alarm_slot_t saved[ALARM_COUNT];
    memset(saved, 0, sizeof(saved));
    player_settings_get_alarms(saved);
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < ALARM_COUNT; ++i) {
        s_slots[i].enabled = saved[i].enabled;
        s_slots[i].hour = sanitize_hour(saved[i].hour);
        s_slots[i].minute = sanitize_minute(saved[i].minute);
        s_slots[i].wday_mask = (uint8_t)(saved[i].wday_mask & 0x7FU);
    }
    portEXIT_CRITICAL(&s_lock);

    if (worker_task_create(alarm_worker, "alarm", ALARM_TASK_STACK, NULL,
                           ALARM_TASK_PRIO, &s_task, tskNO_AFFINITY) != pdPASS) {
        s_task = NULL;
        worker_task_log_create_failure(TAG, "alarm");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Alarm service ready (%d slots, %u rounds)",
             ALARM_COUNT, (unsigned)ALARM_RING_ROUNDS);
    return ESP_OK;
}

void alarm_get_slot(int index, alarm_slot_t *out)
{
    if (!out || index < 0 || index >= ALARM_COUNT) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_slots[index];
    portEXIT_CRITICAL(&s_lock);
}

void alarm_set_slot(int index, const alarm_slot_t *slot)
{
    if (!slot || index < 0 || index >= ALARM_COUNT) return;
    portENTER_CRITICAL(&s_lock);
    s_slots[index].enabled = slot->enabled;
    s_slots[index].hour = sanitize_hour(slot->hour);
    s_slots[index].minute = sanitize_minute(slot->minute);
    s_slots[index].wday_mask = (uint8_t)(slot->wday_mask & 0x7FU);
    portEXIT_CRITICAL(&s_lock);
}

void alarm_get_all(alarm_slot_t out[ALARM_COUNT])
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    memcpy(out, s_slots, sizeof(s_slots));
    portEXIT_CRITICAL(&s_lock);
}

bool alarm_any_enabled(void)
{
    bool any = false;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < ALARM_COUNT; ++i) {
        if (s_slots[i].enabled) {
            any = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return any;
}

void alarm_get_status(alarm_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    out->ringing = s_ringing;
    out->hour = s_ring_hour;
    out->minute = s_ring_minute;
    out->revision = s_revision;
    portEXIT_CRITICAL(&s_lock);
}

void alarm_stop_ringing(void)
{
    bool was_ringing;
    portENTER_CRITICAL(&s_lock);
    was_ringing = s_ringing;
    if (s_ringing) {
        s_ringing = false;
        s_ring_epoch++;
        s_revision++;
    }
    portEXIT_CRITICAL(&s_lock);
    if (was_ringing) {
        haptic_stop_timer_alarm();
        ESP_LOGI(TAG, "Ring stopped by user");
    }
}

bool alarm_keep_awake(void)
{
    portENTER_CRITICAL(&s_lock);
    const bool ringing = s_ringing;
    portEXIT_CRITICAL(&s_lock);
    return ringing;
}
