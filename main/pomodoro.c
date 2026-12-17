/**
 * @file pomodoro.c
 * @brief 番茄钟后台计时 worker 实现。
 *
 * 结构：
 *   LVGL/UI 任务              pomodoro worker (PSRAM 栈, 低优先级)
 *     │ pomodoro_start()          │ 处理命令队列 + 推进倒计时
 *     │ pomodoro_cancel() ──────► │ 修改受临界区保护的状态
 *     │ pomodoro_get_snapshot() ◄─┤ 发布 phase/remaining/total/revision
 *     │                            ├─ WARNING 阶段：通知栏由 UI 轮询展示
 *     │                            └─ 到 0 时调用 haptic_start_timer_alarm()
 *
 * 计时使用 esp_timer_get_time() 的截止时间（deadline），不做逐秒累加，
 * 因而 worker 被调度延迟时不会累积误差；light-sleep 期间 IDF 会补偿
 * esp_timer 时间（sleep_modes.c 中 esp_timer_private_set）。
 *
 * 本任务不访问 NVS/Flash/OTA，可以用 worker_task_create() 的 PSRAM 栈；
 * 任务常驻，正常路径不调用 worker_task_exit()。
 */

#include "pomodoro.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "haptic.h"
#include "worker_task.h"

static const char *TAG = "pomodoro";

#define POMODORO_TASK_STACK   4096U
#define POMODORO_TASK_PRIO    3U
#define POMODORO_POLL_MS      50U
#define POMODORO_QUEUE_LEN    4U

enum {
    POMODORO_CMD_START = 1,
    POMODORO_CMD_CANCEL = 2,
};

typedef struct {
    uint8_t cmd;
    uint32_t duration_s;
} pomodoro_cmd_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_task;

/* 状态由 s_mux 保护：worker 写入，任意任务读取快照。临界区只复制几个
 * 标量，不调用任何 FreeRTOS 阻塞 API 或硬件操作。 */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static pomodoro_phase_t s_phase = POMODORO_PHASE_IDLE;
static uint32_t s_remaining_s;
static uint32_t s_total_s;
static uint32_t s_revision;
static int64_t s_deadline_us;

static uint64_t ceil_us_to_s(int64_t rem_us)
{
    if (rem_us <= 0) return 0;
    return (uint64_t)((rem_us + 999999LL) / 1000000LL);
}

/* worker 侧：发布阶段/剩余秒数变化并递增 revision。 */
static void publish_state(pomodoro_phase_t phase, uint32_t remaining_s,
                          uint32_t total_s)
{
    portENTER_CRITICAL(&s_mux);
    if (phase != s_phase || remaining_s != s_remaining_s ||
        total_s != s_total_s) {
        s_phase = phase;
        s_remaining_s = remaining_s;
        s_total_s = total_s;
        s_revision++;
    }
    portEXIT_CRITICAL(&s_mux);
}

/* worker 侧：读取当前阶段与截止时间。 */
static void worker_read_state(pomodoro_phase_t *phase, int64_t *deadline_us,
                              uint32_t *remaining_s, uint32_t *total_s)
{
    portENTER_CRITICAL(&s_mux);
    if (phase) *phase = s_phase;
    if (deadline_us) *deadline_us = s_deadline_us;
    if (remaining_s) *remaining_s = s_remaining_s;
    if (total_s) *total_s = s_total_s;
    portEXIT_CRITICAL(&s_mux);
}

static void worker_handle_start(uint32_t duration_s)
{
    if (duration_s == 0U) return;

    pomodoro_phase_t old_phase;
    worker_read_state(&old_phase, NULL, NULL, NULL);
    if (old_phase == POMODORO_PHASE_ALARM) {
        /* 新一轮计时覆盖旧提醒：先让 haptic worker 停止当前震动。 */
        haptic_stop_timer_alarm();
    }

    const int64_t now_us = esp_timer_get_time();
    const int64_t duration_us = (int64_t)duration_s * 1000000LL;
    const int64_t deadline_us = now_us + duration_us;
    const pomodoro_phase_t phase =
        duration_us <= POMODORO_NOTICE_LEAD_US ? POMODORO_PHASE_WARNING
                                               : POMODORO_PHASE_FOCUS;

    portENTER_CRITICAL(&s_mux);
    s_deadline_us = deadline_us;
    s_total_s = duration_s;
    s_remaining_s = duration_s;
    s_phase = phase;
    s_revision++;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Start: %u s (deadline in %lld us)", (unsigned)duration_s,
             (long long)duration_us);
}

static void worker_handle_cancel(void)
{
    pomodoro_phase_t old_phase;
    worker_read_state(&old_phase, NULL, NULL, NULL);
    if (old_phase == POMODORO_PHASE_ALARM) {
        haptic_stop_timer_alarm();
    }

    portENTER_CRITICAL(&s_mux);
    const bool changed = (s_phase != POMODORO_PHASE_IDLE ||
                          s_remaining_s != 0U || s_total_s != 0U);
    s_deadline_us = 0;
    s_total_s = 0;
    s_remaining_s = 0;
    s_phase = POMODORO_PHASE_IDLE;
    if (changed) s_revision++;
    portEXIT_CRITICAL(&s_mux);
    if (old_phase != POMODORO_PHASE_IDLE) {
        ESP_LOGI(TAG, "Cancel from phase %d", (int)old_phase);
    }
}

static void worker_service_timer(void)
{
    pomodoro_phase_t phase;
    int64_t deadline_us;
    uint32_t remaining_s;
    uint32_t total_s;
    worker_read_state(&phase, &deadline_us, &remaining_s, &total_s);

    if (phase == POMODORO_PHASE_FOCUS || phase == POMODORO_PHASE_WARNING) {
        const int64_t now_us = esp_timer_get_time();
        const int64_t rem_us = deadline_us - now_us;
        if (rem_us <= 0) {
            /* 先发布 ALARM 再触发震动：UI 可能立即看到 ALARM 并保持通知；
             * 若 haptic 尚未就绪/启动失败，再回退到 IDLE 让通知栏释放。 */
            publish_state(POMODORO_PHASE_ALARM, 0U, 0U);
            const bool started = haptic_start_timer_alarm();
            ESP_LOGI(TAG, "Countdown finished; alarm vibration %s",
                     started ? "started" : "unavailable");
            if (!started) {
                publish_state(POMODORO_PHASE_IDLE, 0U, 0U);
            }
            return;
        }
        const uint32_t rem_s = (uint32_t)ceil_us_to_s(rem_us);
        const pomodoro_phase_t new_phase =
            rem_us <= POMODORO_NOTICE_LEAD_US ? POMODORO_PHASE_WARNING
                                              : POMODORO_PHASE_FOCUS;
        if (new_phase != phase || rem_s != remaining_s) {
            /* total_s 保持不变；仅 phase/remaining 变化时 publish_state
             * 会自动递增 revision。 */
            publish_state(new_phase, rem_s, total_s);
        }
    } else if (phase == POMODORO_PHASE_ALARM) {
        /* 自然播完十轮或外部停止后 haptic active 清零；worker 轮询到
         * 后把阶段切回 IDLE。外部取消命令会直接改 IDLE，不依赖这里。 */
        if (!haptic_timer_alarm_active()) {
            publish_state(POMODORO_PHASE_IDLE, 0U, 0U);
            ESP_LOGI(TAG, "Alarm vibration ended");
        }
    }
}

static void pomodoro_task(void *arg)
{
    (void)arg;
    for (;;) {
        pomodoro_cmd_t cmd;
        if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(POMODORO_POLL_MS)) ==
            pdTRUE) {
            do {
                if (cmd.cmd == POMODORO_CMD_START) {
                    worker_handle_start(cmd.duration_s);
                } else if (cmd.cmd == POMODORO_CMD_CANCEL) {
                    worker_handle_cancel();
                }
            } while (xQueueReceive(s_queue, &cmd, 0) == pdTRUE);
        }
        worker_service_timer();
    }
}

esp_err_t pomodoro_init(void)
{
    if (s_task) return ESP_OK;
    s_queue = xQueueCreate(POMODORO_QUEUE_LEN, sizeof(pomodoro_cmd_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    if (worker_task_create(pomodoro_task, "pomodoro", POMODORO_TASK_STACK,
                           NULL, POMODORO_TASK_PRIO, &s_task,
                           tskNO_AFFINITY) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        s_task = NULL;
        worker_task_log_create_failure(TAG, "pomodoro");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool pomodoro_start(uint32_t duration_s)
{
    if (!s_queue || duration_s == 0U) return false;
    pomodoro_cmd_t cmd = {
        .cmd = POMODORO_CMD_START,
        .duration_s = duration_s,
    };
    /* 超时 0：绝不在 LVGL 回调中阻塞；队列满时本次请求丢弃。 */
    return xQueueSend(s_queue, &cmd, 0) == pdTRUE;
}

void pomodoro_cancel(void)
{
    if (!s_queue) return;
    pomodoro_cmd_t cmd = {
        .cmd = POMODORO_CMD_CANCEL,
        .duration_s = 0,
    };
    (void)xQueueSend(s_queue, &cmd, 0);
}

void pomodoro_get_snapshot(pomodoro_snapshot_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    out->phase = s_phase;
    out->remaining_s = s_remaining_s;
    out->total_s = s_total_s;
    out->revision = s_revision;
    portEXIT_CRITICAL(&s_mux);
}

bool pomodoro_keep_awake(void)
{
    portENTER_CRITICAL(&s_mux);
    const pomodoro_phase_t phase = s_phase;
    portEXIT_CRITICAL(&s_mux);
    return phase == POMODORO_PHASE_WARNING || phase == POMODORO_PHASE_ALARM;
}
