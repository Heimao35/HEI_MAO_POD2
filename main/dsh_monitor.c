/**
 * @file dsh_monitor.c
 * @brief DSH 监控后端（协议 v4 状态机 + U4 网络转发对接 + 现有 UI 驱动）。
 *
 * 数据流：
 *   U4 UDP/TCP 网络 <-> SDIO 分片 <-> bt_link worker <-> PSRAM 事件槽
 *   -> dsh worker(本文件) -> ui_dsh_monitor (LVGL 锁) / bt_link TX 槽。
 *
 * v4 只维护当前最新一轮：紧凑步骤（id/中文 label/state/duration，最多
 * 256 行）、省略计数和固定 16 KiB 最终回答缓冲。除配对凭据（token/pcName/
 * 来源 IP，存既有 NVS "player" 命名空间的小 key）外，步骤、最终回答、
 * 审批文本只保存在 PSRAM，断线/退出模式/复位即清空，不写 Flash。
 */

#include "dsh_monitor.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "bt_link.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "link_protocol.h"
#include "player_settings.h"
#include "screen_power.h"
#include "ui_dsh_monitor.h"
#include "ui_lockscreen.h"
#include "ui_manager.h"
#include "ui_power_dialog.h"
#include "ui_settings.h"
#include "wifi_audio.h"

static const char *TAG = "dsh_monitor";

#define DSH_PSRAM_CAPS        (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define DSH_TASK_STACK        6144U
#define DSH_TASK_PRIO         4U
#define DSH_POLL_MS           20U
#define DSH_UI_POLL_US        (100LL * 1000)

#define DSH_PROTOCOL_VERSION  4
#define DSH_PROTOCOL_ID       "dsh-device-bridge/4"
#define DSH_CONN_COUNT        LINK_DSH_CONN_MAX
#define DSH_FRAME_MAX         8192U
/* 接收缓冲需容纳“一帧最大值 + 下一块 U4 转发数据”：同一块里可能同时包含
 * 上一帧的尾部与下一帧的开头，不能把暂时的总字节数误判为单帧超长。 */
#define DSH_RX_BUF_SIZE       (4U + DSH_FRAME_MAX + LINK_DSH_DATA_MAX + 1U)
#define DSH_TITLE_MAX         160U
#define DSH_BINDING_MAX       96U
#define DSH_STEPS_MAX         256U
#define DSH_STEP_ID_MAX       96U
#define DSH_STEP_LABEL_MAX    48U
#define DSH_FINAL_ANSWER_MAX  16384U
#define DSH_AP_ID_MAX         96U
#define DSH_AP_TOOL_MAX       96U
#define DSH_AP_TEXT_MAX       2000U
#define DSH_AP_REASON_MAX     800U
#define DSH_AP_CWD_MAX        500U
#define DSH_TOKEN_MAX         PLAYER_SETTINGS_DSH_TOKEN_MAX
#define DSH_PC_NAME_MAX       PLAYER_SETTINGS_DSH_NAME_MAX
#define DSH_IP_MAX            PLAYER_SETTINGS_DSH_IP_MAX
#define DSH_DEVICE_ID_MAX     64U
#define DSH_DEVICE_NAME_MAX   64U
#define DSH_TX_SLOTS          4U
/* TCP 线帧为“4 字节大端 JSON 长度 + JSON”，JSON 上限与接收帧一致（8192）。 */
#define DSH_TX_JSON_MAX       DSH_FRAME_MAX
#define DSH_TX_FRAME_MAX      (4U + DSH_TX_JSON_MAX)
#define DSH_EVT_SLOTS         16U
#define DSH_LINK_DATA_MAX     LINK_DSH_DATA_MAX
#define DSH_TCP_PORT          LINK_DSH_TCP_PORT_DEFAULT

#define DSH_HANDSHAKE_TIMEOUT_US (10LL * 1000 * 1000)
#define DSH_WELCOME_TIMEOUT_US   (10LL * 1000 * 1000)
#define DSH_PAIR_TIMEOUT_US      (60LL * 1000 * 1000)
#define DSH_RX_TIMEOUT_US        (45LL * 1000 * 1000)
#define DSH_TX_TIMEOUT_US        (2LL * 1000 * 1000)
#define DSH_STOP_ACK_TIMEOUT_US  (5LL * 1000 * 1000)
#define DSH_STATE_RETRY_US       (200LL * 1000)
#define DSH_STATE_PERIOD_US      (500LL * 1000)

/* ============================ 数据结构 ============================ */

enum {
    DSH_STEP_RUNNING = 0,
    DSH_STEP_DONE,
    DSH_STEP_FAILED,
    DSH_STEP_CANCELLED,
};

typedef struct {
    char id[DSH_STEP_ID_MAX + 1];
    char label[DSH_STEP_LABEL_MAX + 1];
    uint8_t state;
    uint32_t duration_ms; /* running: 种子；终态：最终耗时 */
    int64_t anchor_us;    /* running: now_us - duration_ms*1000 */
} dsh_step_t;

typedef struct {
    char id[DSH_AP_ID_MAX + 1];
    char tool[DSH_AP_TOOL_MAX + 1];
    char text[DSH_AP_TEXT_MAX + 1];
    char reason[DSH_AP_REASON_MAX + 1];
    char cwd[DSH_AP_CWD_MAX + 1];
} dsh_approval_data_t;

typedef struct {
    char title[DSH_TITLE_MAX + 1];
    char binding[DSH_BINDING_MAX + 1];
    bool has_session;
    bool running;
    bool has_binding;
    bool has_turn;
    int64_t turn;
    uint32_t omitted_steps;
    uint16_t step_count;
    dsh_step_t steps[DSH_STEPS_MAX];
    bool approval_active;
    bool approval_decision_sent;
    dsh_approval_data_t approval;
    /* 最终回答：接收/显示状态；正文固定保存在 s_answer_buf。 */
    bool answer_receiving;
    bool answer_visible;
    bool answer_truncated;
    uint32_t answer_total_bytes;
    uint32_t answer_sent_bytes;
    uint32_t answer_len;
} dsh_model_t;

enum {
    CONN_FREE = 0,
    CONN_HANDSHAKE,
    CONN_PAIR_PENDING,
    CONN_AUTH_WAIT_WELCOME,
    CONN_AUTHED,
};

typedef struct {
    uint8_t state;
    bool closing;
    uint8_t ip[4];
    uint16_t port;
    int64_t deadline_us;
    int64_t last_rx_us;
    uint32_t rx_expected;
    uint32_t rx_len;
    uint8_t rx[DSH_RX_BUF_SIZE];
} dsh_conn_t;

enum {
    EVT_CONNECTED = 1,
    EVT_DATA,
    EVT_CLOSED,
    EVT_ACK,
    EVT_ERROR,
    EVT_RESET,
};

typedef struct {
    uint8_t type;
    uint8_t conn_id;
    uint8_t arg;
    uint16_t seq;
    uint16_t len;
    uint8_t ip[4];
    uint16_t port;
    uint8_t data[DSH_LINK_DATA_MAX];
} dsh_evt_slot_t;

typedef struct {
    bool used;
    bool close_after;
    bool in_flight;
    bool has_retry;
    bool retry_busy;
    uint8_t conn_id;
    uint16_t len;
    uint16_t offset;
    uint16_t seq;
    uint16_t inflight_chunk;
    int64_t sent_us;
    int64_t next_try_us;
    char data[DSH_TX_FRAME_MAX];
} dsh_tx_slot_t;

/* ============================ 运行时状态 ============================ */

static bool s_initialized;
static TaskHandle_t s_task;
static QueueHandle_t s_evt_q;
static QueueHandle_t s_action_q;
static dsh_model_t *s_model;
static dsh_conn_t *s_conns;
static dsh_tx_slot_t *s_tx_slots;
static dsh_evt_slot_t *s_evt_slots;
/* 最终回答固定 PSRAM 缓冲（临时接收与完整显示共用；上限 16 KiB + NUL）。 */
static char *s_answer_buf;
/* 传给 UI 层的步骤快照视图；在 LVGL 锁内填充/调用，内容立即被 UI 复制。 */
static ui_dsh_step_t *s_ui_steps;
static bool s_ui_answer_dirty = true;
static bool s_ui_reset_pending = true;

static atomic_uint s_evt_used;
static atomic_bool s_evt_overflow;
static atomic_bool s_link_reset_req;

/* 配对状态（token 只保存于 RAM/NVS，不写日志、不显示）。 */
static bool s_paired;
static char s_token[DSH_TOKEN_MAX + 1];
static char s_pc_name[DSH_PC_NAME_MAX + 1];
static char s_pc_ip[DSH_IP_MAX + 1];
static char s_device_id[DSH_DEVICE_ID_MAX + 1];
static char s_device_name[DSH_DEVICE_NAME_MAX + 1];

static bool s_pair_pending;
static uint8_t s_pair_conn;
static char s_pair_token[DSH_TOKEN_MAX + 1];
static char s_pair_pc[DSH_PC_NAME_MAX + 1];
static char s_pair_ip[DSH_IP_MAX + 1];

/* 当前已认证 TCP 连接（-1 无）。 */
static int s_active_conn = -1;

/* 停止本轮状态。 */
static bool s_stop_pending;
static char s_stop_request_id[32];
static uint32_t s_stop_counter;
static int64_t s_stop_ack_until_us;

/* TX FIFO ring. */
static uint8_t s_tx_head;
static uint8_t s_tx_tail;
static uint8_t s_tx_count;
static uint16_t s_tx_seq;
static int64_t s_tx_last_try_us;

/* 网络/UI 上下文。 */
static bool s_ui_visible;
static bool s_wifi_connected;
static bool s_net_active;

/* 上次发送给 U4 的状态。 */
static bool s_state_sent_valid;
static bool s_state_sent_active;
static bool s_state_sent_paired;
static bool s_state_sent_pairing;
static int64_t s_last_state_tx_us;
static int64_t s_next_state_try_us;

/* UI 去重缓存（仅 worker 访问，LVGL 锁内应用）。 */
static bool s_ui_dirty = true;
static char s_applied_title[DSH_TITLE_MAX + 1];
static char s_applied_status[128];
static bool s_applied_stop_enabled;
static bool s_applied_ui_valid;
static bool s_applied_pair_shown;
static char s_applied_pair_pc[DSH_PC_NAME_MAX + 1];
static char s_applied_pair_ip[DSH_IP_MAX + 1];
static bool s_applied_ap_shown;
static char s_applied_ap_id[DSH_AP_ID_MAX + 1];

/* ============================ 小工具 ============================ */

static void *psram_malloc(size_t size)
{
    return heap_caps_malloc(size ? size : 1U, DSH_PSRAM_CAPS);
}

static void psram_free(void *ptr)
{
    heap_caps_free(ptr);
}

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static bool json_get_string(const cJSON *obj, const char *key, char *out,
                            size_t out_size, size_t max_len, bool required)
{
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || cJSON_IsNull(item)) return !required;
    if (!cJSON_IsString(item) || !item->valuestring) return false;
    size_t len = strlen(item->valuestring);
    if (len > max_len) return false;
    if (len >= out_size) len = out_size - 1;
    memcpy(out, item->valuestring, len);
    out[len] = '\0';
    return true;
}

static bool json_get_int(const cJSON *obj, const char *key, int *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || !cJSON_IsNumber(item)) return false;
    if (out) *out = item->valueint;
    return true;
}

static bool json_get_bool(const cJSON *obj, const char *key, bool *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || !cJSON_IsBool(item)) return false;
    if (out) *out = cJSON_IsTrue(item);
    return true;
}

/* 非负整数（允许 0..UINT32_MAX，拒绝小数/负数/超界）。 */
static bool json_get_nonneg_u32(const cJSON *obj, const char *key,
                                uint32_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || !cJSON_IsNumber(item)) return false;
    double d = item->valuedouble;
    if (!(d >= 0.0) || d > 4294967295.0) return false;
    uint32_t v = (uint32_t)d;
    if ((double)v != d) return false;
    if (out) *out = v;
    return true;
}

/* reset.turn / final_answer_*.turn：非负安全整数或 null（仅 reset 允许 null）。 */
static bool json_get_turn_value(const cJSON *root, const char *key,
                                bool allow_null, bool *has_turn, int64_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!item) return false;
    if (cJSON_IsNull(item)) {
        if (!allow_null) return false;
        if (has_turn) *has_turn = false;
        if (out) *out = 0;
        return true;
    }
    if (!cJSON_IsNumber(item)) return false;
    double d = item->valuedouble;
    if (!(d >= 0.0) || d > 9007199254740991.0) return false;
    int64_t v = (int64_t)d;
    if ((double)v != d) return false;
    if (has_turn) *has_turn = true;
    if (out) *out = v;
    return true;
}

static bool utf8_valid(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i++];
        if (c < 0x80U) continue;
        size_t n;
        uint32_t cp;
        if ((c & 0xE0U) == 0xC0U) {
            n = 1;
            cp = c & 0x1FU;
        } else if ((c & 0xF0U) == 0xE0U) {
            n = 2;
            cp = c & 0x0FU;
        } else if ((c & 0xF8U) == 0xF0U) {
            n = 3;
            cp = c & 0x07U;
        } else {
            return false;
        }
        if (i + n > len) return false;
        for (size_t k = 0; k < n; ++k) {
            unsigned char cc = (unsigned char)s[i++];
            if ((cc & 0xC0U) != 0x80U) return false;
            cp = (cp << 6) | (cc & 0x3FU);
        }
        if (n == 1U && cp < 0x80U) return false;
        if (n == 2U && cp < 0x800U) return false;
        if (n == 3U && (cp < 0x10000U || cp > 0x10FFFFU)) return false;
        if (cp >= 0xD800U && cp <= 0xDFFFU) return false;
    }
    return true;
}

static bool parse_step_state(const char *state, uint8_t *out)
{
    if (!state || !out) return false;
    if (strcmp(state, "running") == 0) *out = DSH_STEP_RUNNING;
    else if (strcmp(state, "done") == 0) *out = DSH_STEP_DONE;
    else if (strcmp(state, "failed") == 0) *out = DSH_STEP_FAILED;
    else if (strcmp(state, "cancelled") == 0) *out = DSH_STEP_CANCELLED;
    else return false;
    return true;
}

static uint32_t step_elapsed_ms(const dsh_step_t *st, int64_t now)
{
    if (!st) return 0;
    if (st->state != DSH_STEP_RUNNING) return st->duration_ms;
    int64_t elapsed = (now - st->anchor_us) / 1000LL;
    if (elapsed < 0) elapsed = 0;
    if (elapsed > (int64_t)UINT32_MAX) elapsed = UINT32_MAX;
    return (uint32_t)elapsed;
}

/* 丢弃正在接收/尚未提交的最终回答；已完整显示的答案不受影响。 */
static void answer_discard_receiving(void)
{
    if (!s_model) return;
    s_model->answer_receiving = false;
    s_model->answer_len = 0;
    if (s_answer_buf) s_answer_buf[0] = '\0';
}

static dsh_conn_t *conn_by_id(uint8_t conn_id)
{
    if (!s_conns || conn_id >= DSH_CONN_COUNT) return NULL;
    dsh_conn_t *c = &s_conns[conn_id];
    return (c->state != CONN_FREE) ? c : NULL;
}

static bool conn_is_active(uint8_t conn_id)
{
    dsh_conn_t *c = conn_by_id(conn_id);
    return c && !c->closing && (int)conn_id == s_active_conn &&
           c->state == CONN_AUTHED;
}

/* ============================ 事件队列（link -> worker） ============================ */

static bool evt_alloc(uint8_t *idx_out)
{
    unsigned used = atomic_load(&s_evt_used);
    for (;;) {
        for (unsigned i = 0; i < DSH_EVT_SLOTS; ++i) {
            unsigned bit = 1U << i;
            if (!(used & bit)) {
                unsigned next = used | bit;
                if (atomic_compare_exchange_weak(&s_evt_used, &used, next)) {
                    *idx_out = (uint8_t)i;
                    return true;
                }
                break;
            }
        }
        if (used == (1U << DSH_EVT_SLOTS) - 1U) return false;
    }
}

static void evt_free(uint8_t idx)
{
    if (idx < DSH_EVT_SLOTS)
        atomic_fetch_and(&s_evt_used, ~(1U << idx));
}

static bool evt_post(dsh_evt_slot_t *src)
{
    if (!s_initialized || !s_evt_q || !s_evt_slots || !src) return false;
    uint8_t idx = 0;
    if (!evt_alloc(&idx)) {
        atomic_store(&s_evt_overflow, true);
        return false;
    }
    memcpy(&s_evt_slots[idx], src, sizeof(*src));
    if (xQueueSend(s_evt_q, &idx, 0) != pdTRUE) {
        evt_free(idx);
        atomic_store(&s_evt_overflow, true);
        return false;
    }
    return true;
}

void dsh_monitor_link_connected(uint8_t conn_id, const uint8_t ipv4[4],
                                uint16_t port)
{
    dsh_evt_slot_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = EVT_CONNECTED;
    evt.conn_id = conn_id;
    if (ipv4) memcpy(evt.ip, ipv4, 4);
    evt.port = port;
    (void)evt_post(&evt);
}

void dsh_monitor_link_data(uint8_t conn_id, const uint8_t *data, size_t len)
{
    if (!data || !len) return;
    if (len > DSH_LINK_DATA_MAX) {
        atomic_store(&s_evt_overflow, true);
        return;
    }
    dsh_evt_slot_t evt;
    evt.type = EVT_DATA;
    evt.conn_id = conn_id;
    evt.arg = 0;
    evt.seq = 0;
    evt.len = (uint16_t)len;
    memset(evt.ip, 0, sizeof(evt.ip));
    evt.port = 0;
    memcpy(evt.data, data, len);
    (void)evt_post(&evt);
}

void dsh_monitor_link_closed(uint8_t conn_id, uint8_t reason)
{
    dsh_evt_slot_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = EVT_CLOSED;
    evt.conn_id = conn_id;
    evt.arg = reason;
    (void)evt_post(&evt);
}

void dsh_monitor_link_ack(uint8_t conn_id, uint16_t seq, uint8_t status)
{
    dsh_evt_slot_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = EVT_ACK;
    evt.conn_id = conn_id;
    evt.seq = seq;
    evt.arg = status;
    (void)evt_post(&evt);
}

void dsh_monitor_link_error(uint8_t code)
{
    dsh_evt_slot_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = EVT_ERROR;
    evt.arg = code;
    (void)evt_post(&evt);
}

void dsh_monitor_link_reset(void)
{
    atomic_store(&s_link_reset_req, true);
}

/* ============================ UI 动作回调 ============================ */

static void dsh_ui_action_cb(ui_dsh_action_t action)
{
    if (!s_action_q) return;
    uint8_t a = (uint8_t)action;
    (void)xQueueSend(s_action_q, &a, 0);
}

/* ============================ 模型/连接清理 ============================ */

static void dsh_clear_model(void)
{
    if (!s_model) return;
    memset(s_model, 0, sizeof(*s_model));
    if (s_answer_buf) s_answer_buf[0] = '\0';
    s_ui_reset_pending = true;
    s_ui_answer_dirty = true;
    s_ui_dirty = true;
}

static void tx_clear_all(void)
{
    s_tx_head = s_tx_tail = s_tx_count = 0;
    s_tx_last_try_us = 0;
    if (s_tx_slots) {
        for (unsigned i = 0; i < DSH_TX_SLOTS; ++i)
            memset(&s_tx_slots[i], 0, sizeof(s_tx_slots[i]));
    }
}

static void conn_close_local(uint8_t conn_id, bool notify_u4)
{
    dsh_conn_t *c = conn_by_id(conn_id);
    if (!c) return;
    bool was_active = ((int)conn_id == s_active_conn);
    bool was_pair = s_pair_pending && s_pair_conn == conn_id;
    uint8_t state = c->state;
    ESP_LOGI(TAG, "conn %u close local (state %u, active %d, notify U4 %d)",
             (unsigned)conn_id, (unsigned)state, was_active ? 1 : 0,
             notify_u4 ? 1 : 0);
    memset(c, 0, sizeof(*c));
    c->state = CONN_FREE;
    if (was_active || state == CONN_AUTHED) {
        s_active_conn = -1;
        s_stop_pending = false;
        s_stop_ack_until_us = 0;
        dsh_clear_model();
    }
    if (was_pair) {
        s_pair_pending = false;
        memset(s_pair_token, 0, sizeof(s_pair_token));
        s_pair_pc[0] = '\0';
        s_pair_ip[0] = '\0';
        s_ui_dirty = true;
    }
    s_ui_dirty = true;
    if (notify_u4) (void)bt_link_dsh_close(conn_id);
}

static void drop_all_connections(bool notify_u4)
{
    if (s_conns) {
        for (uint8_t i = 0; i < DSH_CONN_COUNT; ++i) {
            if (conn_by_id(i)) conn_close_local(i, notify_u4);
        }
    }
    s_active_conn = -1;
    s_pair_pending = false;
    s_stop_pending = false;
    s_stop_ack_until_us = 0;
    tx_clear_all();
    dsh_clear_model();
    s_ui_dirty = true;
}

/* ============================ 连接建立/关闭 ============================ */

static void handle_connected(const dsh_evt_slot_t *evt)
{
    if (evt->conn_id >= DSH_CONN_COUNT || !s_conns) return;
    dsh_conn_t *c = &s_conns[evt->conn_id];
    if (c->state != CONN_FREE) {
        /* U4 reused an id while we still think it is used: clear stale local
         * state without sending CLOSE back to U4 (the new socket owns the id). */
        conn_close_local(evt->conn_id, false);
        c = &s_conns[evt->conn_id];
    }
    memset(c, 0, sizeof(*c));
    c->state = CONN_HANDSHAKE;
    memcpy(c->ip, evt->ip, 4);
    c->port = evt->port;
    c->deadline_us = now_us() + DSH_HANDSHAKE_TIMEOUT_US;
    ESP_LOGI(TAG, "TCP conn %u from %u.%u.%u.%u:%u", evt->conn_id,
             evt->ip[0], evt->ip[1], evt->ip[2], evt->ip[3],
             (unsigned)evt->port);
}

static void handle_closed(const dsh_evt_slot_t *evt)
{
    if (evt->conn_id >= DSH_CONN_COUNT) return;
    if (!conn_by_id(evt->conn_id)) return;
    ESP_LOGI(TAG, "TCP conn %u closed (reason %u)", evt->conn_id,
             (unsigned)evt->arg);
    conn_close_local(evt->conn_id, false);
}

/* ============================ 出站消息/TX 队列 ============================ */

static bool dsh_enqueue_frame(uint8_t conn_id, const char *json, size_t len,
                              bool close_after)
{
    if (!json || !len || len > DSH_TX_JSON_MAX) return false;
    dsh_conn_t *c = conn_by_id(conn_id);
    if (!c || c->closing) return false;
    if (s_tx_count >= DSH_TX_SLOTS) {
        ESP_LOGW(TAG, "DSH TX queue full (%u bytes dropped)", (unsigned)len);
        return false;
    }
    if (len + 4U > sizeof(s_tx_slots[s_tx_tail].data)) return false;
    dsh_tx_slot_t *slot = &s_tx_slots[s_tx_tail];
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->close_after = close_after;
    slot->conn_id = conn_id;
    /* 所有设备→电脑的 TCP 消息都必须带 4 字节大端长度头（UDP announce 不走这里）。 */
    uint32_t n = (uint32_t)len;
    slot->data[0] = (char)((n >> 24) & 0xFFU);
    slot->data[1] = (char)((n >> 16) & 0xFFU);
    slot->data[2] = (char)((n >> 8) & 0xFFU);
    slot->data[3] = (char)(n & 0xFFU);
    memcpy(slot->data + 4U, json, len);
    slot->len = (uint16_t)(len + 4U);
    s_tx_tail = (uint8_t)((s_tx_tail + 1U) % DSH_TX_SLOTS);
    s_tx_count++;
    if (close_after) c->closing = true;
    return true;
}

static bool dsh_send_json(uint8_t conn_id, cJSON *root, bool close_after)
{
    if (!root) return false;
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return false;
    bool ok = dsh_enqueue_frame(conn_id, text, strlen(text), close_after);
    cJSON_free(text);
    return ok;
}

static bool send_error_json(uint8_t conn_id, const char *code,
                            const char *message, bool close_after)
{
    ESP_LOGW(TAG, "DSH conn %u -> error %s: %s%s", (unsigned)conn_id,
             code ? code : "internal", message ? message : "",
             close_after ? " (closing)" : "");
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "error");
    cJSON_AddStringToObject(root, "code", code ? code : "internal");
    if (message && message[0])
        cJSON_AddStringToObject(root, "message", message);
    bool ok = dsh_send_json(conn_id, root, close_after);
    if (!ok && close_after) conn_close_local(conn_id, true);
    return ok;
}

static bool pair_result_send(uint8_t conn_id, bool ok, const char *reason,
                             bool close_after)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (close_after) conn_close_local(conn_id, true);
        return false;
    }
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "pair_result");
    cJSON_AddBoolToObject(root, "ok", ok);
    if (ok) {
        cJSON_AddStringToObject(root, "deviceId", s_device_id);
        cJSON_AddStringToObject(root, "deviceName", s_device_name);
    } else if (reason) {
        cJSON_AddStringToObject(root, "reason", reason);
    }
    bool sent = dsh_send_json(conn_id, root, close_after);
    if (!sent && close_after) conn_close_local(conn_id, true);
    return sent;
}

static void auth_result_send(uint8_t conn_id, bool ok, const char *reason,
                             bool close_after)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (close_after) conn_close_local(conn_id, true);
        return;
    }
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "auth_result");
    cJSON_AddBoolToObject(root, "ok", ok);
    if (!ok && reason) cJSON_AddStringToObject(root, "reason", reason);
    if (!dsh_send_json(conn_id, root, close_after) && close_after)
        conn_close_local(conn_id, true);
}

static void unpair_result_send(uint8_t conn_id, bool ok, const char *reason,
                               bool close_after)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (close_after) conn_close_local(conn_id, true);
        return;
    }
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "unpair_result");
    cJSON_AddBoolToObject(root, "ok", ok);
    if (!ok && reason) cJSON_AddStringToObject(root, "reason", reason);
    if (!dsh_send_json(conn_id, root, close_after) && close_after)
        conn_close_local(conn_id, true);
}

/* ============================ 帧解析/消息处理 ============================ */

static void send_pong(uint8_t conn_id, const cJSON *root)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) return;
    cJSON_AddNumberToObject(out, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(out, "type", "pong");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (t && cJSON_IsNumber(t)) cJSON_AddNumberToObject(out, "t", t->valuedouble);
    (void)dsh_send_json(conn_id, out, false);
}

static bool parse_approval_obj(const cJSON *obj, dsh_approval_data_t *out)
{
    if (!obj || !cJSON_IsObject(obj) || !out) return false;
    memset(out, 0, sizeof(*out));
    if (!json_get_string(obj, "id", out->id, sizeof(out->id),
                         DSH_AP_ID_MAX, true) ||
        !out->id[0])
        return false;
    if (!json_get_string(obj, "tool", out->tool, sizeof(out->tool),
                         DSH_AP_TOOL_MAX, false))
        return false;
    if (!json_get_string(obj, "text", out->text, sizeof(out->text),
                         DSH_AP_TEXT_MAX, false))
        return false;
    if (!json_get_string(obj, "reason", out->reason, sizeof(out->reason),
                         DSH_AP_REASON_MAX, false))
        return false;
    if (!json_get_string(obj, "cwd", out->cwd, sizeof(out->cwd),
                         DSH_AP_CWD_MAX, false))
        return false;
    return true;
}

static void handle_unpair_msg(uint8_t conn_id, const cJSON *root)
{
    char token[DSH_TOKEN_MAX + 1];
    if (!json_get_string(root, "token", token, sizeof(token),
                         DSH_TOKEN_MAX, true) || !token[0]) {
        unpair_result_send(conn_id, false, "invalid_request", true);
        return;
    }
    if (!s_paired) {
        /* Idempotent: PC clearing its local pairing can treat this as success. */
        unpair_result_send(conn_id, true, NULL, true);
        return;
    }
    if (strcmp(token, s_token) != 0) {
        unpair_result_send(conn_id, false, "auth_failed", true);
        return;
    }
    esp_err_t err = player_settings_clear_dsh_pair();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "clear DSH pairing NVS failed: %s", esp_err_to_name(err));
        unpair_result_send(conn_id, false, "internal", true);
        return;
    }
    ESP_LOGI(TAG, "DSH pairing cleared by computer");
    s_paired = false;
    memset(s_token, 0, sizeof(s_token));
    s_pc_name[0] = '\0';
    s_pc_ip[0] = '\0';
    if (s_pair_pending) {
        s_pair_pending = false;
        memset(s_pair_token, 0, sizeof(s_pair_token));
        s_pair_pc[0] = '\0';
        s_pair_ip[0] = '\0';
    }
    if (s_active_conn >= 0 && s_active_conn != (int)conn_id)
        conn_close_local((uint8_t)s_active_conn, true);
    if (s_active_conn == (int)conn_id) {
        s_active_conn = -1;
        s_stop_pending = false;
        dsh_clear_model();
        s_ui_dirty = true;
    }
    /* Send result and close this connection after the frame is flushed. */
    unpair_result_send(conn_id, true, NULL, true);
}

static void handle_pair_msg(uint8_t conn_id, dsh_conn_t *c, const cJSON *root)
{
    char token[DSH_TOKEN_MAX + 1];
    char pc[DSH_PC_NAME_MAX + 1];
    if (!json_get_string(root, "token", token, sizeof(token),
                         DSH_TOKEN_MAX, true) ||
        !token[0] ||
        !json_get_string(root, "pcName", pc, sizeof(pc),
                         DSH_PC_NAME_MAX, true) ||
        !pc[0]) {
        pair_result_send(conn_id, false, "invalid_request", true);
        return;
    }
    if (s_paired) {
        pair_result_send(conn_id, false, "already_paired", true);
        return;
    }
    /* Pairing dialog is only allowed while DSH monitor page is foreground,
     * unlocked, screen on and Wi-Fi connected (active context). */
    bool visible = s_ui_visible;
    if (lvgl_port_lock(20)) {
        visible = (ui_manager_get_current_mode() == UI_MODE_DSH) &&
                  !ui_lockscreen_is_visible() &&
                  !ui_settings_is_visible() &&
                  !ui_power_dialog_is_visible();
        lvgl_port_unlock();
    }
    if (screen_power_is_dark() || screen_power_display_suspended())
        visible = false;
    if (!visible || !wifi_audio_is_connected()) {
        pair_result_send(conn_id, false, "not_pairing", true);
        return;
    }
    if (s_pair_pending) {
        pair_result_send(conn_id, false, "busy", true);
        return;
    }
    memcpy(s_pair_token, token, strlen(token) + 1);
    memcpy(s_pair_pc, pc, strlen(pc) + 1);
    snprintf(s_pair_ip, sizeof(s_pair_ip), "%u.%u.%u.%u",
             c->ip[0], c->ip[1], c->ip[2], c->ip[3]);
    s_pair_pending = true;
    s_pair_conn = conn_id;
    c->state = CONN_PAIR_PENDING;
    c->deadline_us = now_us() + DSH_PAIR_TIMEOUT_US;
    s_ui_dirty = true;
    ESP_LOGI(TAG, "Pair request from %s (%s) pending user confirmation",
             s_pair_pc, s_pair_ip);
}

static void handle_auth_msg(uint8_t conn_id, dsh_conn_t *c, const cJSON *root)
{
    char token[DSH_TOKEN_MAX + 1];
    char pc[DSH_PC_NAME_MAX + 1];
    if (!json_get_string(root, "token", token, sizeof(token),
                         DSH_TOKEN_MAX, true) ||
        !token[0] ||
        !json_get_string(root, "pcName", pc, sizeof(pc),
                         DSH_PC_NAME_MAX, false)) {
        (void)send_error_json(conn_id, "invalid_request",
                              "token or pcName invalid", true);
        return;
    }
    if (!s_paired) {
        auth_result_send(conn_id, false, "not_paired", true);
        return;
    }
    if (strcmp(token, s_token) != 0) {
        auth_result_send(conn_id, false, "auth_failed", true);
        ESP_LOGW(TAG, "DSH auth failed from %u.%u.%u.%u",
                 c->ip[0], c->ip[1], c->ip[2], c->ip[3]);
        return;
    }
    /* Replace an existing authenticated connection only after new token
     * verification succeeds. */
    if (s_active_conn >= 0 && s_active_conn != (int)conn_id) {
        conn_close_local((uint8_t)s_active_conn, true);
        dsh_clear_model();
    }
    c->state = CONN_AUTH_WAIT_WELCOME;
    c->closing = false;
    c->deadline_us = now_us() + DSH_WELCOME_TIMEOUT_US;
    c->last_rx_us = now_us();
    s_ui_dirty = true;
    auth_result_send(conn_id, true, NULL, false);
    ESP_LOGI(TAG, "DSH auth ok from %s (%u.%u.%u.%u)", pc[0] ? pc : "?",
             c->ip[0], c->ip[1], c->ip[2], c->ip[3]);
}

static void handle_welcome(uint8_t conn_id, dsh_conn_t *c, const cJSON *root)
{
    char proto[48];
    if (!json_get_string(root, "protocol", proto, sizeof(proto),
                         sizeof(proto) - 1, true) ||
        strcmp(proto, DSH_PROTOCOL_ID) != 0) {
        (void)send_error_json(conn_id, "unsupported_protocol",
                              "protocol mismatch", true);
        return;
    }
    /* A new authenticated connection always starts from a fresh view. */
    if (s_active_conn >= 0 && s_active_conn != (int)conn_id)
        conn_close_local((uint8_t)s_active_conn, true);
    c->state = CONN_AUTHED;
    c->closing = false;
    c->deadline_us = 0;
    c->last_rx_us = now_us();
    s_active_conn = conn_id;
    s_stop_pending = false;
    s_stop_ack_until_us = 0;
    dsh_clear_model();
    s_ui_dirty = true;
    ESP_LOGI(TAG, "DSH client connected (conn %u)", conn_id);
}

static void handle_reset_msg(uint8_t conn_id, const cJSON *root)
{
    char title[DSH_TITLE_MAX + 1] = {0};
    char binding[DSH_BINDING_MAX + 1] = {0};
    char run_state[16] = {0};
    bool has_session = false;
    bool has_binding = false;
    bool running = false;
    bool approval_active = false;
    dsh_approval_data_t *approval = NULL;
    dsh_approval_data_t *tmp_ap = NULL;
    bool has_turn = false;
    int64_t turn = 0;
    uint32_t omitted_steps = 0;

    if (!json_get_turn_value(root, "turn", true, &has_turn, &turn)) {
        (void)send_error_json(conn_id, "invalid_message", "invalid turn", false);
        return;
    }
    const cJSON *om = cJSON_GetObjectItemCaseSensitive(root, "omittedSteps");
    if (om && !cJSON_IsNull(om)) {
        if (!json_get_nonneg_u32(root, "omittedSteps", &omitted_steps)) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid omittedSteps", false);
            return;
        }
    }

    const cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "session");
    if (session && !cJSON_IsNull(session)) {
        if (!cJSON_IsObject(session) ||
            !json_get_string(session, "title", title, sizeof(title),
                             DSH_TITLE_MAX, true) ||
            !title[0]) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid session", false);
            return;
        }
        has_session = true;
    }
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(root, "binding");
    if (b && !cJSON_IsNull(b)) {
        if (!json_get_string(root, "binding", binding, sizeof(binding),
                             DSH_BINDING_MAX, false)) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid binding", false);
            return;
        }
        has_binding = binding[0] != '\0';
    }
    if (!json_get_string(root, "runState", run_state, sizeof(run_state),
                         sizeof(run_state) - 1, true) ||
        (strcmp(run_state, "running") != 0 &&
         strcmp(run_state, "idle") != 0)) {
        (void)send_error_json(conn_id, "invalid_message",
                              "invalid runState", false);
        return;
    }
    running = strcmp(run_state, "running") == 0;

    const cJSON *ap = cJSON_GetObjectItemCaseSensitive(root, "approval");
    if (ap && !cJSON_IsNull(ap)) {
        tmp_ap = psram_malloc(sizeof(*tmp_ap));
        if (!tmp_ap || !parse_approval_obj(ap, tmp_ap)) {
            if (tmp_ap) psram_free(tmp_ap);
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid approval", false);
            return;
        }
        approval = tmp_ap;
        approval_active = true;
    }

    /* reset 是当前轮的完整重建：清空旧步骤、最终回答临时/显示缓冲、
     * 省略计数和旧审批，再应用本消息字段。 */
    dsh_clear_model();
    s_model->has_session = has_session;
    if (has_session) memcpy(s_model->title, title, strlen(title) + 1);
    s_model->has_binding = has_binding;
    if (has_binding) memcpy(s_model->binding, binding, strlen(binding) + 1);
    s_model->running = running;
    s_model->has_turn = has_turn;
    s_model->turn = turn;
    s_model->omitted_steps = omitted_steps;
    s_model->approval_active = approval_active;
    s_model->approval_decision_sent = false;
    if (approval_active && approval) {
        memcpy(&s_model->approval, approval, sizeof(*approval));
    }
    if (tmp_ap) psram_free(tmp_ap);
    s_stop_pending = false;
    s_stop_ack_until_us = 0;
    dsh_conn_t *c = conn_by_id(conn_id);
    if (c) c->last_rx_us = now_us();
    s_ui_answer_dirty = true;
    s_ui_dirty = true;
    ESP_LOGI(TAG, "DSH reset turn=%lld (has=%d) omitted=%u steps cleared",
             (long long)turn, has_turn ? 1 : 0,
             (unsigned)omitted_steps);
}

static bool step_from_json(const cJSON *obj, dsh_step_t *out,
                           uint32_t *duration_ms)
{
    if (!cJSON_IsObject(obj) || !out) return false;
    memset(out, 0, sizeof(*out));
    if (!json_get_string(obj, "id", out->id, sizeof(out->id),
                         DSH_STEP_ID_MAX, true) ||
        !out->id[0])
        return false;
    if (!json_get_string(obj, "label", out->label, sizeof(out->label),
                         DSH_STEP_LABEL_MAX, true) ||
        !out->label[0])
        return false;
    char state[16];
    if (!json_get_string(obj, "state", state, sizeof(state),
                         sizeof(state) - 1, true) ||
        !parse_step_state(state, &out->state))
        return false;
    if (!json_get_nonneg_u32(obj, "durationMs", duration_ms)) return false;
    return true;
}

static void upsert_step_state(dsh_step_t *parsed, uint32_t duration_ms)
{
    if (!s_model) return;
    int found = -1;
    for (uint16_t i = 0; i < s_model->step_count; ++i) {
        if (strcmp(s_model->steps[i].id, parsed->id) == 0) {
            found = (int)i;
            break;
        }
    }
    if (found < 0) {
        if (s_model->step_count >= DSH_STEPS_MAX) {
            /* 插件应已用 remove_step/set_omitted_steps 裁剪；这里做兜底，
             * 始终保留最新 256 行并递增本地省略计数。 */
            memmove(&s_model->steps[0], &s_model->steps[1],
                    (DSH_STEPS_MAX - 1U) * sizeof(s_model->steps[0]));
            s_model->step_count = DSH_STEPS_MAX - 1U;
            if (s_model->omitted_steps < UINT32_MAX)
                s_model->omitted_steps++;
        }
        found = (int)s_model->step_count;
        s_model->step_count++;
    }
    dsh_step_t *st = &s_model->steps[found];
    memset(st, 0, sizeof(*st));
    memcpy(st->id, parsed->id, strlen(parsed->id) + 1);
    memcpy(st->label, parsed->label, strlen(parsed->label) + 1);
    st->state = parsed->state;
    st->duration_ms = duration_ms;
    if (st->state == DSH_STEP_RUNNING) {
        /* 本地计时锚点 = 当前单调时间 - 电脑给出的已执行耗时种子。 */
        st->anchor_us = now_us() - (int64_t)duration_ms * 1000LL;
    } else {
        st->anchor_us = 0;
    }
}

static void remove_step_by_id(const char *id)
{
    if (!s_model || !id) return;
    for (uint16_t i = 0; i < s_model->step_count; ++i) {
        if (strcmp(s_model->steps[i].id, id) == 0) {
            if (i + 1U < s_model->step_count) {
                memmove(&s_model->steps[i], &s_model->steps[i + 1U],
                        (size_t)(s_model->step_count - i - 1U) *
                            sizeof(s_model->steps[0]));
            }
            s_model->step_count--;
            return;
        }
    }
}

static void handle_update_msg(uint8_t conn_id, const cJSON *root)
{
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(root, "ops");
    if (!ops || !cJSON_IsArray(ops)) {
        (void)send_error_json(conn_id, "invalid_message",
                              "ops must be an array", false);
        return;
    }
    const cJSON *op = NULL;
    cJSON_ArrayForEach(op, ops) {
        if (!cJSON_IsObject(op)) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid op", false);
            return;
        }
        char name[32];
        if (!json_get_string(op, "op", name, sizeof(name),
                             sizeof(name) - 1, true) || !name[0]) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "missing op", false);
            return;
        }
        if (strcmp(name, "upsert_step") == 0) {
            const cJSON *step_obj =
                cJSON_GetObjectItemCaseSensitive(op, "step");
            dsh_step_t parsed;
            uint32_t duration_ms = 0;
            if (!step_from_json(step_obj, &parsed, &duration_ms)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid step", false);
                return;
            }
            upsert_step_state(&parsed, duration_ms);
        } else if (strcmp(name, "remove_step") == 0) {
            char id[DSH_STEP_ID_MAX + 1];
            if (!json_get_string(op, "id", id, sizeof(id),
                                 DSH_STEP_ID_MAX, true) ||
                !id[0]) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid remove step id", false);
                return;
            }
            remove_step_by_id(id);
        } else if (strcmp(name, "set_omitted_steps") == 0) {
            uint32_t count = 0;
            if (!json_get_nonneg_u32(op, "count", &count)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid omitted count", false);
                return;
            }
            s_model->omitted_steps = count;
        } else if (strcmp(name, "set_title") == 0) {
            char title[DSH_TITLE_MAX + 1];
            if (!json_get_string(op, "title", title, sizeof(title),
                                 DSH_TITLE_MAX, true) || !title[0]) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid title", false);
                return;
            }
            memcpy(s_model->title, title, strlen(title) + 1);
            s_model->has_session = true;
        } else if (strcmp(name, "set_run_state") == 0) {
            char state[16];
            if (!json_get_string(op, "state", state, sizeof(state),
                                 sizeof(state) - 1, true) ||
                (strcmp(state, "running") != 0 &&
                 strcmp(state, "idle") != 0)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid state", false);
                return;
            }
            s_model->running = strcmp(state, "running") == 0;
            if (!s_model->running) {
                s_stop_pending = false;
                s_stop_ack_until_us = 0;
            }
        } else if (strcmp(name, "open_approval") == 0) {
            const cJSON *ap = cJSON_GetObjectItemCaseSensitive(op, "approval");
            dsh_approval_data_t *tmp = psram_malloc(sizeof(*tmp));
            if (!tmp || !parse_approval_obj(ap, tmp)) {
                if (tmp) psram_free(tmp);
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid approval", false);
                return;
            }
            memcpy(&s_model->approval, tmp, sizeof(*tmp));
            psram_free(tmp);
            s_model->approval_active = true;
            s_model->approval_decision_sent = false;
        } else if (strcmp(name, "close_approval") == 0) {
            char id[DSH_AP_ID_MAX + 1];
            if (!json_get_string(op, "id", id, sizeof(id),
                                 DSH_AP_ID_MAX, true)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid approval id", false);
                return;
            }
            if (s_model->approval_active &&
                strcmp(id, s_model->approval.id) == 0) {
                s_model->approval_active = false;
                s_model->approval_decision_sent = false;
            }
        } else {
            /* Unknown ops are ignored for same-version forward compatibility. */
        }
    }
    dsh_conn_t *c = conn_by_id(conn_id);
    if (c) c->last_rx_us = now_us();
    s_ui_dirty = true;
}

/* 最终回答消息的 turn 必须等于当前 reset.turn；不匹配的旧轮消息整条丢弃。 */
static bool final_answer_turn_matches(const cJSON *root, int64_t *turn_out)
{
    if (!s_model || !s_model->has_turn) return false;
    bool has_turn = false;
    int64_t turn = 0;
    if (!json_get_turn_value(root, "turn", false, &has_turn, &turn) ||
        !has_turn)
        return false;
    if (turn != s_model->turn) return false;
    if (turn_out) *turn_out = turn;
    return true;
}

static void handle_final_answer_begin(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    int64_t turn = 0;
    if (!final_answer_turn_matches(root, &turn)) return;

    uint32_t total = 0;
    uint32_t sent = 0;
    bool truncated = false;
    bool meta_ok = json_get_nonneg_u32(root, "totalBytes", &total) &&
                   json_get_nonneg_u32(root, "sentBytes", &sent) &&
                   json_get_bool(root, "truncated", &truncated);

    /* 同一当前轮的 begin 总是清空临时缓冲和已显示答案；未收齐前不显示。 */
    bool had_visible = s_model->answer_visible;
    s_model->answer_receiving = false;
    s_model->answer_visible = false;
    s_model->answer_truncated = false;
    s_model->answer_total_bytes = 0;
    s_model->answer_sent_bytes = 0;
    s_model->answer_len = 0;
    if (s_answer_buf) s_answer_buf[0] = '\0';
    if (had_visible) {
        s_ui_answer_dirty = true;
        s_ui_dirty = true;
    }

    if (!meta_ok || sent > DSH_FINAL_ANSWER_MAX || total < sent ||
        (truncated ? (total <= sent) : (total != sent))) {
        ESP_LOGW(TAG, "DSH invalid final_answer_begin (turn=%lld)",
                 (long long)turn);
        return;
    }
    s_model->answer_total_bytes = total;
    s_model->answer_sent_bytes = sent;
    s_model->answer_truncated = truncated;
    s_model->answer_receiving = true;
    ESP_LOGI(TAG, "DSH final answer begin turn=%lld sent=%u total=%u trunc=%d",
             (long long)turn, (unsigned)sent, (unsigned)total,
             truncated ? 1 : 0);
}

static void handle_final_answer_chunk(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!final_answer_turn_matches(root, NULL)) return;
    if (!s_model || !s_model->answer_receiving) return;
    uint32_t offset = 0;
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!json_get_nonneg_u32(root, "offset", &offset) ||
        !text || !cJSON_IsString(text) || !text->valuestring) {
        ESP_LOGW(TAG, "DSH final answer chunk invalid; discarded");
        answer_discard_receiving();
        return;
    }
    size_t n = strlen(text->valuestring);
    if (n == 0 || n > 512U || offset != s_model->answer_len ||
        s_model->answer_len > s_model->answer_sent_bytes ||
        n > (size_t)(s_model->answer_sent_bytes - s_model->answer_len) ||
        s_model->answer_len + n > DSH_FINAL_ANSWER_MAX ||
        !utf8_valid(text->valuestring, n) || !s_answer_buf) {
        ESP_LOGW(TAG, "DSH final answer chunk rejected (offset=%u len=%u); discarded",
                 (unsigned)offset, (unsigned)n);
        answer_discard_receiving();
        return;
    }
    memcpy(s_answer_buf + s_model->answer_len, text->valuestring, n);
    s_model->answer_len += (uint32_t)n;
    s_answer_buf[s_model->answer_len] = '\0';
}

static void handle_final_answer_end(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!final_answer_turn_matches(root, NULL)) return;
    if (!s_model || !s_model->answer_receiving) return;
    bool ok = s_model->answer_len == s_model->answer_sent_bytes &&
              s_model->answer_len <= DSH_FINAL_ANSWER_MAX &&
              s_answer_buf != NULL &&
              (s_model->answer_truncated
                   ? (s_model->answer_total_bytes > s_model->answer_sent_bytes)
                   : (s_model->answer_total_bytes == s_model->answer_sent_bytes)) &&
              utf8_valid(s_answer_buf, s_model->answer_len);
    s_model->answer_receiving = false;
    if (!ok) {
        s_model->answer_len = 0;
        if (s_answer_buf) s_answer_buf[0] = '\0';
        ESP_LOGW(TAG, "DSH final answer validation failed; discarded");
        return;
    }
    if (s_answer_buf) s_answer_buf[s_model->answer_len] = '\0';
    s_model->answer_visible = s_model->answer_len > 0;
    s_ui_answer_dirty = true;
    s_ui_dirty = true;
    ESP_LOGI(TAG, "DSH final answer committed (%u bytes, truncated=%d)",
             (unsigned)s_model->answer_len,
             s_model->answer_truncated ? 1 : 0);
}

static void handle_pc_error_msg(const cJSON *root)
{
    char code[48];
    if (!json_get_string(root, "code", code, sizeof(code),
                         sizeof(code) - 1, false))
        code[0] = '\0';
    if (strcmp(code, "stale_approval") == 0 ||
        strcmp(code, "invalid_decision") == 0 ||
        strcmp(code, "invalid_approval") == 0) {
        if (s_model) {
            s_model->approval_active = false;
            s_model->approval_decision_sent = false;
            s_ui_dirty = true;
        }
    }
    ESP_LOGW(TAG, "DSH PC error: %s", code[0] ? code : "(unknown)");
}

static void handle_ack_msg(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    char for_what[32];
    char req_id[96];
    bool ok = false;
    if (!json_get_string(root, "for", for_what, sizeof(for_what),
                         sizeof(for_what) - 1, false) ||
        !json_get_string(root, "requestId", req_id, sizeof(req_id),
                         sizeof(req_id) - 1, false))
        return;
    if (!json_get_bool(root, "ok", &ok)) return;
    if (strcmp(for_what, "stop") == 0 && s_stop_pending &&
        strcmp(req_id, s_stop_request_id) == 0) {
        if (ok) {
            ESP_LOGI(TAG, "DSH stop accepted, waiting state update");
            s_stop_ack_until_us = now_us() + DSH_STOP_ACK_TIMEOUT_US;
        } else {
            char code[32];
            if (!json_get_string(root, "code", code, sizeof(code),
                                 sizeof(code) - 1, false))
                code[0] = '\0';
            ESP_LOGW(TAG, "DSH stop failed: %s", code[0] ? code : "(unknown)");
            s_stop_pending = false;
            s_stop_ack_until_us = 0;
            s_ui_dirty = true;
        }
    }
}

static void process_message(uint8_t conn_id, dsh_conn_t *c, cJSON *root)
{
    int v = 0;
    if (!json_get_int(root, "v", &v) || v != DSH_PROTOCOL_VERSION) {
        (void)send_error_json(conn_id, "unsupported_protocol",
                              "protocol version must be 4", true);
        return;
    }
    char type[32];
    if (!json_get_string(root, "type", type, sizeof(type),
                         sizeof(type) - 1, true) || !type[0]) {
        (void)send_error_json(conn_id, "invalid_message",
                              "missing type", true);
        return;
    }
    if (strcmp(type, "unpair") == 0) {
        handle_unpair_msg(conn_id, root);
        return;
    }
    if (c->state == CONN_HANDSHAKE) {
        if (strcmp(type, "pair") == 0) handle_pair_msg(conn_id, c, root);
        else if (strcmp(type, "auth") == 0) handle_auth_msg(conn_id, c, root);
        else
            (void)send_error_json(conn_id, "auth_required",
                                  "pair or auth required", true);
        return;
    }
    if (c->state == CONN_PAIR_PENDING) {
        /* Ignore anything else while waiting for the local confirmation. */
        return;
    }
    if (c->state == CONN_AUTH_WAIT_WELCOME) {
        if (strcmp(type, "welcome") == 0) handle_welcome(conn_id, c, root);
        else
            (void)send_error_json(conn_id, "protocol_error",
                                  "welcome expected", true);
        return;
    }
    if (c->state != CONN_AUTHED || (int)conn_id != s_active_conn) return;

    c->last_rx_us = now_us();
    if (strcmp(type, "ping") == 0) {
        send_pong(conn_id, root);
    } else if (strcmp(type, "pong") == 0) {
        /* Device doesn't ping; ignore if received. */
    } else if (strcmp(type, "reset") == 0) {
        handle_reset_msg(conn_id, root);
    } else if (strcmp(type, "update") == 0) {
        handle_update_msg(conn_id, root);
    } else if (strcmp(type, "final_answer_begin") == 0) {
        handle_final_answer_begin(conn_id, root);
    } else if (strcmp(type, "final_answer_chunk") == 0) {
        handle_final_answer_chunk(conn_id, root);
    } else if (strcmp(type, "final_answer_end") == 0) {
        handle_final_answer_end(conn_id, root);
    } else if (strcmp(type, "error") == 0) {
        handle_pc_error_msg(root);
    } else if (strcmp(type, "ack") == 0) {
        handle_ack_msg(conn_id, root);
    } else if (strcmp(type, "welcome") == 0) {
        /* Duplicate welcome: ignore. */
    } else {
        (void)send_error_json(conn_id, "unsupported_type",
                              "unknown message type", true);
    }
}

static void feed_conn_data(uint8_t conn_id, const uint8_t *data, size_t len)
{
    if (!data || !len) return;
    dsh_conn_t *c = conn_by_id(conn_id);
    if (!c || c->closing) return;
    if (len > sizeof(c->rx) - 1U - c->rx_len) {
        (void)send_error_json(conn_id, "invalid_frame_length",
                              "receive buffer overflow", true);
        return;
    }
    memcpy(c->rx + c->rx_len, data, len);
    c->rx_len += (uint32_t)len;

    while (c && !c->closing && c->state != CONN_FREE) {
        if (c->rx_expected == 0) {
            if (c->rx_len < 4) break;
            uint32_t expected = ((uint32_t)c->rx[0] << 24) |
                                ((uint32_t)c->rx[1] << 16) |
                                ((uint32_t)c->rx[2] << 8) |
                                (uint32_t)c->rx[3];
            if (expected < 2 || expected > DSH_FRAME_MAX) {
                (void)send_error_json(conn_id, "invalid_frame_length",
                                      "frame length out of range", true);
                return;
            }
            c->rx_expected = expected;
        }
        uint32_t total = 4U + c->rx_expected;
        if (c->rx_len < total) break;
        cJSON *root = cJSON_ParseWithLength((const char *)(c->rx + 4),
                                            c->rx_expected);
        if (!root) {
            (void)send_error_json(conn_id, "invalid_json",
                                  "invalid JSON frame", true);
            return;
        }
        if (!cJSON_IsObject(root)) {
            cJSON_Delete(root);
            (void)send_error_json(conn_id, "invalid_message",
                                  "JSON root must be an object", true);
            return;
        }
        process_message(conn_id, c, root);
        cJSON_Delete(root);
        c = conn_by_id(conn_id);
        if (!c || c->closing) return;
        if (c->rx_len > total)
            memmove(c->rx, c->rx + total, c->rx_len - total);
        c->rx_len -= total;
        c->rx_expected = 0;
    }
}

/* ============================ 配对确认/超时 ============================ */

static void handle_pair_decision(bool accept)
{
    if (!s_pair_pending) return;
    uint8_t cid = s_pair_conn;
    s_pair_pending = false;
    s_ui_dirty = true;
    dsh_conn_t *c = conn_by_id(cid);
    if (!accept) {
        memset(s_pair_token, 0, sizeof(s_pair_token));
        s_pair_pc[0] = '\0';
        s_pair_ip[0] = '\0';
        if (c) pair_result_send(cid, false, "denied", true);
        return;
    }
    if (!c || c->closing) {
        memset(s_pair_token, 0, sizeof(s_pair_token));
        s_pair_pc[0] = '\0';
        s_pair_ip[0] = '\0';
        return;
    }
    esp_err_t err = player_settings_save_dsh_pair(s_pair_token, s_pair_pc,
                                                s_pair_ip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save DSH pairing failed: %s", esp_err_to_name(err));
        memset(s_pair_token, 0, sizeof(s_pair_token));
        s_pair_pc[0] = '\0';
        s_pair_ip[0] = '\0';
        (void)send_error_json(cid, "internal", "cannot save pairing", true);
        return;
    }
    s_paired = true;
    memcpy(s_token, s_pair_token, sizeof(s_token));
    memcpy(s_pc_name, s_pair_pc, sizeof(s_pc_name));
    memcpy(s_pc_ip, s_pair_ip, sizeof(s_pc_ip));
    memset(s_pair_token, 0, sizeof(s_pair_token));
    s_pair_pc[0] = '\0';
    s_pair_ip[0] = '\0';
    c->state = CONN_AUTH_WAIT_WELCOME;
    c->deadline_us = now_us() + DSH_WELCOME_TIMEOUT_US;
    c->last_rx_us = now_us();
    ESP_LOGI(TAG, "DSH paired with %s (%s)", s_pc_name, s_pc_ip);
    if (!pair_result_send(cid, true, NULL, false)) {
        /* 无法把成功结果交给电脑：回滚刚写入的配对记录，避免两端状态
         * 不一致（电脑会超时，设备也不应悄悄保持已配对）。 */
        ESP_LOGW(TAG, "send pair_result failed; rolling back pairing");
        (void)player_settings_clear_dsh_pair();
        s_paired = false;
        memset(s_token, 0, sizeof(s_token));
        s_pc_name[0] = '\0';
        s_pc_ip[0] = '\0';
        conn_close_local(cid, true);
    }
    s_ui_dirty = true;
}

static void timeout_pair_pending(void)
{
    if (!s_pair_pending) return;
    uint8_t cid = s_pair_conn;
    s_pair_pending = false;
    memset(s_pair_token, 0, sizeof(s_pair_token));
    s_pair_pc[0] = '\0';
    s_pair_ip[0] = '\0';
    s_ui_dirty = true;
    dsh_conn_t *c = conn_by_id(cid);
    if (c) pair_result_send(cid, false, "timeout", true);
}

/* ============================ UI 动作/TX/事件 ============================ */

static void handle_ui_action(uint8_t action)
{
    if (action == UI_DSH_ACTION_PAIR_ACCEPT) {
        handle_pair_decision(true);
        return;
    }
    if (action == UI_DSH_ACTION_PAIR_DENY) {
        handle_pair_decision(false);
        return;
    }
    if (s_active_conn < 0 || !conn_is_active((uint8_t)s_active_conn)) return;
    uint8_t cid = (uint8_t)s_active_conn;
    if (action == UI_DSH_ACTION_STOP) {
        if (!s_model || !s_model->running || !s_model->has_binding ||
            s_stop_pending)
            return;
        snprintf(s_stop_request_id, sizeof(s_stop_request_id), "stop-%lu",
                 (unsigned long)++s_stop_counter);
        cJSON *root = cJSON_CreateObject();
        if (!root) return;
        cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
        cJSON_AddStringToObject(root, "type", "stop");
        cJSON_AddStringToObject(root, "binding", s_model->binding);
        cJSON_AddStringToObject(root, "requestId", s_stop_request_id);
        bool ok = dsh_send_json(cid, root, false);
        if (ok) {
            s_stop_pending = true;
            s_stop_ack_until_us = 0;
            ESP_LOGI(TAG, "DSH stop requested (%s)", s_stop_request_id);
        } else {
            ESP_LOGW(TAG, "DSH stop send failed");
        }
        s_ui_dirty = true;
    } else if (action == UI_DSH_ACTION_ALLOW ||
               action == UI_DSH_ACTION_DENY) {
        if (!s_model || !s_model->approval_active ||
            s_model->approval_decision_sent)
            return;
        const char *decision =
            action == UI_DSH_ACTION_ALLOW ? "allow" : "deny";
        cJSON *root = cJSON_CreateObject();
        if (!root) return;
        cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
        cJSON_AddStringToObject(root, "type", "approval");
        cJSON_AddStringToObject(root, "id", s_model->approval.id);
        cJSON_AddStringToObject(root, "decision", decision);
        if (dsh_send_json(cid, root, false)) {
            s_model->approval_decision_sent = true;
            ESP_LOGI(TAG, "DSH approval %s sent for %s", decision,
                     s_model->approval.id);
        } else {
            ESP_LOGW(TAG, "DSH approval send failed");
            s_model->approval_active = false;
            s_model->approval_decision_sent = false;
        }
        s_ui_dirty = true;
    }
}

static void process_event(const dsh_evt_slot_t *evt)
{
    switch (evt->type) {
    case EVT_CONNECTED:
        handle_connected(evt);
        break;
    case EVT_DATA:
        feed_conn_data(evt->conn_id, evt->data, evt->len);
        break;
    case EVT_CLOSED:
        handle_closed(evt);
        break;
    case EVT_ACK:
        if (s_tx_count > 0) {
            dsh_tx_slot_t *slot = &s_tx_slots[s_tx_head];
            if (slot->in_flight && slot->conn_id == evt->conn_id &&
                slot->seq == evt->seq) {
                slot->in_flight = false;
                if (evt->arg == LINK_DSH_ACK_OK) {
                    slot->offset = (uint16_t)(slot->offset +
                                              slot->inflight_chunk);
                    if (slot->offset >= slot->len) {
                        bool close_after = slot->close_after;
                        uint8_t cid = slot->conn_id;
                        memset(slot, 0, sizeof(*slot));
                        s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
                        s_tx_count--;
                        if (close_after) conn_close_local(cid, true);
                    }
                } else if (evt->arg == LINK_DSH_ACK_BUSY) {
                    slot->has_retry = true;
                    slot->retry_busy = true;
                    slot->next_try_us = now_us() + 50000LL;
                } else {
                    ESP_LOGW(TAG, "DSH TX chunk ack failed (conn %u status %u)",
                             evt->conn_id, evt->arg);
                    uint8_t cid = slot->conn_id;
                    bool close_after = slot->close_after;
                    memset(slot, 0, sizeof(*slot));
                    s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
                    s_tx_count--;
                    conn_close_local(cid, true);
                    (void)close_after;
                }
            }
        }
        break;
    case EVT_ERROR:
        ESP_LOGW(TAG, "U4 DSH network error code %u", evt->arg);
        break;
    case EVT_RESET:
        break;
    default:
        break;
    }
}

static void service_tx(int64_t now)
{
    if (s_tx_count == 0) return;
    dsh_tx_slot_t *slot = &s_tx_slots[s_tx_head];
    if (!conn_by_id(slot->conn_id)) {
        memset(slot, 0, sizeof(*slot));
        s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
        s_tx_count--;
        return;
    }
    if (slot->in_flight) {
        if (now - slot->sent_us > DSH_TX_TIMEOUT_US) {
            ESP_LOGW(TAG, "DSH TX ack timeout (conn %u)", slot->conn_id);
            uint8_t cid = slot->conn_id;
            memset(slot, 0, sizeof(*slot));
            s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
            s_tx_count--;
            conn_close_local(cid, true);
        }
        return;
    }
    if (slot->has_retry && now < slot->next_try_us) return;
    slot->has_retry = false;
    size_t remain = (size_t)slot->len - slot->offset;
    if (!remain) {
        bool close_after = slot->close_after;
        uint8_t cid = slot->conn_id;
        memset(slot, 0, sizeof(*slot));
        s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
        s_tx_count--;
        if (close_after) conn_close_local(cid, true);
        return;
    }
    if (now - s_tx_last_try_us < 20000LL) return;
    s_tx_last_try_us = now;
    uint16_t chunk = remain > LINK_DSH_DATA_MAX
                         ? (uint16_t)LINK_DSH_DATA_MAX : (uint16_t)remain;
    uint16_t seq = ++s_tx_seq;
    esp_err_t err = bt_link_dsh_send(slot->conn_id, seq,
                                     (const uint8_t *)slot->data + slot->offset,
                                     chunk);
    if (err == ESP_OK) {
        slot->in_flight = true;
        slot->seq = seq;
        slot->inflight_chunk = chunk;
        slot->sent_us = now;
    } else if (err == ESP_ERR_INVALID_STATE) {
        /* Link not ready yet: retry later without closing the connection. */
    } else if (err == ESP_ERR_TIMEOUT) {
        slot->has_retry = true;
        slot->next_try_us = now + 50000LL;
    } else {
        ESP_LOGW(TAG, "DSH TX send failed: %s", esp_err_to_name(err));
        uint8_t cid = slot->conn_id;
        memset(slot, 0, sizeof(*slot));
        s_tx_head = (uint8_t)((s_tx_head + 1U) % DSH_TX_SLOTS);
        s_tx_count--;
        conn_close_local(cid, true);
    }
}

/* ============================ UI 刷新 ============================ */

static void compute_ui(char *title, size_t title_size, char *status,
                       size_t status_size, bool *stop_enabled)
{
    snprintf(title, title_size, "%s", "未连接");
    snprintf(status, status_size, "%s", "等待连接");
    *stop_enabled = false;
    if (!s_wifi_connected) {
        snprintf(status, status_size, "%s",
                 wifi_audio_is_enabled() ? "请先连接Wi-Fi"
                                         : "请先打开Wi-Fi并连接");
        return;
    }
    bool authed = s_active_conn >= 0 &&
                  conn_is_active((uint8_t)s_active_conn) && s_model;
    if (!authed) {
        if (s_pair_pending)
            snprintf(status, status_size, "%s", "等待配对确认");
        else if (s_paired)
            snprintf(status, status_size, "%s", "等待电脑连接");
        else
            snprintf(status, status_size, "%s", "等待电脑配对");
        return;
    }
    snprintf(title, title_size, "%s",
             (s_model->has_session && s_model->title[0])
                 ? s_model->title : "无活动会话");
    if (s_stop_pending) {
        snprintf(status, status_size, "%s", "正在停止");
    } else if (!s_model->running) {
        snprintf(status, status_size, "%s", "空闲");
    } else {
        const char *task = NULL;
        for (int i = (int)s_model->step_count - 1; i >= 0; --i) {
            const dsh_step_t *st = &s_model->steps[i];
            if (st->state == DSH_STEP_RUNNING && st->label[0]) {
                task = st->label;
                break;
            }
        }
        if (!task) {
            snprintf(status, status_size, "%s", "思考中");
        } else if (strcmp(task, "思考") == 0) {
            snprintf(status, status_size, "%s", "思考中");
        } else {
            snprintf(status, status_size, "%s", task);
        }
    }
    *stop_enabled = s_model->running && s_model->has_binding &&
                    !s_stop_pending;
}

static void apply_ui(void)
{
    if (!s_ui_dirty && s_applied_ui_valid) return;
    char title[DSH_TITLE_MAX + 1];
    char status[128];
    bool stop_enabled = false;
    compute_ui(title, sizeof(title), status, sizeof(status), &stop_enabled);

    if (!lvgl_port_lock(50)) return; /* retry next loop */

    if (!s_applied_ui_valid || strcmp(s_applied_title, title) != 0) {
        ui_dsh_monitor_set_session_title(title);
        snprintf(s_applied_title, sizeof(s_applied_title), "%s", title);
    }
    if (!s_applied_ui_valid || strcmp(s_applied_status, status) != 0) {
        ui_dsh_monitor_set_task_status(status);
        snprintf(s_applied_status, sizeof(s_applied_status), "%s", status);
    }

    /* 当前轮步骤与最终回答：仅在已认证活动连接时显示。reset/断线清空模型
     * 时先显式清空 UI 内容与滚动位置，再发布可能已到达的新一轮快照。 */
    bool authed = s_active_conn >= 0 &&
                  conn_is_active((uint8_t)s_active_conn);
    if (s_ui_reset_pending) {
        ui_dsh_monitor_set_final_answer(NULL, 0, false);
        ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
        s_ui_reset_pending = false;
    }
    size_t ui_step_count = 0;
    if (authed && s_model && s_ui_steps) {
        ui_step_count = s_model->step_count;
        if (ui_step_count > DSH_STEPS_MAX) ui_step_count = DSH_STEPS_MAX;
        int64_t now = now_us();
        for (size_t i = 0; i < ui_step_count; ++i) {
            const dsh_step_t *src = &s_model->steps[i];
            ui_dsh_step_t *dst = &s_ui_steps[i];
            dst->label = src->label;
            dst->state = (ui_dsh_step_state_t)src->state;
            dst->duration_ms = step_elapsed_ms(src, now);
        }
    }
    ui_dsh_monitor_set_turn_steps(ui_step_count ? s_ui_steps : NULL,
                                  ui_step_count,
                                  (authed && s_model)
                                      ? s_model->omitted_steps : 0U);
    if (s_ui_answer_dirty) {
        if (authed && s_model && s_model->answer_visible &&
            s_answer_buf && s_model->answer_len > 0)
            ui_dsh_monitor_set_final_answer(s_answer_buf,
                                            s_model->answer_len,
                                            s_model->answer_truncated);
        else
            ui_dsh_monitor_set_final_answer(NULL, 0, false);
        s_ui_answer_dirty = false;
    }

    if (!s_applied_ui_valid || s_applied_stop_enabled != stop_enabled) {
        ui_dsh_monitor_set_stop_enabled(stop_enabled);
        s_applied_stop_enabled = stop_enabled;
    }

    /* 配对确认弹窗：仅在后端 pending 且页面在前台/亮屏时显示。 */
    bool show_pair = s_pair_pending && s_ui_visible;
    if (show_pair) {
        if (!s_applied_pair_shown ||
            strcmp(s_applied_pair_pc, s_pair_pc) != 0 ||
            strcmp(s_applied_pair_ip, s_pair_ip) != 0 ||
            !ui_dsh_monitor_is_pair_request_visible()) {
            ui_dsh_monitor_show_pair_request(s_pair_pc, s_pair_ip);
            s_applied_pair_shown = true;
            snprintf(s_applied_pair_pc, sizeof(s_applied_pair_pc), "%s",
                     s_pair_pc);
            snprintf(s_applied_pair_ip, sizeof(s_applied_pair_ip), "%s",
                     s_pair_ip);
        }
    } else if (s_applied_pair_shown) {
        ui_dsh_monitor_hide_pair_request();
        s_applied_pair_shown = false;
        s_applied_pair_pc[0] = '\0';
        s_applied_pair_ip[0] = '\0';
    }

    /* 权限审批弹窗：只在已认证活动连接且模型有审批时显示。 */
    bool show_ap = authed && s_model && s_model->approval_active;
    if (show_ap) {
        if (!s_applied_ap_shown ||
            strcmp(s_applied_ap_id, s_model->approval.id) != 0 ||
            !ui_dsh_monitor_is_approval_visible()) {
            if (!s_model->approval_decision_sent) {
                ui_dsh_approval_t info = {
                    .tool = s_model->approval.tool,
                    .text = s_model->approval.text,
                    .reason = s_model->approval.reason,
                    .cwd = s_model->approval.cwd,
                };
                ui_dsh_monitor_show_approval(&info);
                s_applied_ap_shown = true;
                snprintf(s_applied_ap_id, sizeof(s_applied_ap_id), "%s",
                         s_model->approval.id);
            }
        }
    } else if (s_applied_ap_shown) {
        ui_dsh_monitor_hide_approval();
        s_applied_ap_shown = false;
        s_applied_ap_id[0] = '\0';
    }

    lvgl_port_unlock();
    s_applied_ui_valid = true;
    s_ui_dirty = false;
}

static bool refresh_ui_visible(void)
{
    bool visible = false;
    if (!lvgl_port_lock(100)) return s_ui_visible; /* keep last state on busy */
    visible = (ui_manager_get_current_mode() == UI_MODE_DSH) &&
              !ui_lockscreen_is_visible() &&
              !ui_settings_is_visible() &&
              !ui_power_dialog_is_visible();
    lvgl_port_unlock();
    if (screen_power_is_dark() || screen_power_display_suspended())
        visible = false;
    return visible;
}

static void service_state_to_u4(int64_t now, bool active)
{
    bool pairing_open = active && !s_paired && !s_pair_pending;
    bool changed = !s_state_sent_valid ||
                   active != s_state_sent_active ||
                   s_paired != s_state_sent_paired ||
                   pairing_open != s_state_sent_pairing;
    bool periodic = active && (now - s_last_state_tx_us >= DSH_STATE_PERIOD_US);
    if (!changed && !periodic) return;
    if (!active && s_state_sent_valid && !s_state_sent_active) return;
    if (now < s_next_state_try_us) return;
    esp_err_t err = bt_link_dsh_state(active, s_paired, pairing_open,
                                      DSH_TCP_PORT, s_device_id, s_device_name);
    if (err == ESP_OK) {
        s_state_sent_valid = true;
        s_state_sent_active = active;
        s_state_sent_paired = s_paired;
        s_state_sent_pairing = pairing_open;
        s_last_state_tx_us = now;
    } else {
        s_next_state_try_us = now + DSH_STATE_RETRY_US;
    }
}

/* ============================ 周期超时/事件驱动 ============================ */

static void service_timers(int64_t now)
{
    if (!s_conns) return;
    for (uint8_t i = 0; i < DSH_CONN_COUNT; ++i) {
        dsh_conn_t *c = &s_conns[i];
        if (c->state == CONN_FREE) continue;
        if (c->closing) continue;
        if (c->state == CONN_PAIR_PENDING && s_pair_pending &&
            s_pair_conn == i && c->deadline_us && now >= c->deadline_us) {
            timeout_pair_pending();
            continue;
        }
        if (c->state == CONN_HANDSHAKE && c->deadline_us &&
            now >= c->deadline_us) {
            ESP_LOGI(TAG, "conn %u handshake timeout", i);
            (void)send_error_json(i, "auth_required", "handshake timeout", true);
            continue;
        }
        if (c->state == CONN_AUTH_WAIT_WELCOME && c->deadline_us &&
            now >= c->deadline_us) {
            ESP_LOGI(TAG, "conn %u welcome timeout", i);
            (void)send_error_json(i, "auth_required", "welcome timeout", true);
            continue;
        }
        if (c->state == CONN_AUTHED && (int)i == s_active_conn &&
            now - c->last_rx_us >= DSH_RX_TIMEOUT_US) {
            ESP_LOGW(TAG, "DSH receive timeout (conn %u)", i);
            conn_close_local(i, true);
        }
    }
    if (s_stop_pending && s_stop_ack_until_us &&
        now >= s_stop_ack_until_us) {
        s_stop_pending = false;
        s_stop_ack_until_us = 0;
        s_ui_dirty = true;
    }
}

static void service_events(void)
{
    if (!s_evt_q || !s_evt_slots) return;
    uint8_t idx;
    while (xQueueReceive(s_evt_q, &idx, 0) == pdTRUE) {
        if (idx < DSH_EVT_SLOTS) {
            dsh_evt_slot_t evt;
            /* Copy header+payload out of the slot before freeing it; data
             * needed only during processing, so process while slot reserved. */
            memcpy(&evt, &s_evt_slots[idx], sizeof(evt));
            evt_free(idx);
            process_event(&evt);
        }
    }
    if (atomic_exchange(&s_evt_overflow, false)) {
        ESP_LOGW(TAG, "DSH event queue overflow; dropping connections");
        drop_all_connections(true);
    }
    if (atomic_exchange(&s_link_reset_req, false)) {
        ESP_LOGI(TAG, "DSH link reset; dropping local connections");
        drop_all_connections(false);
    }
}

/* ============================ worker ============================ */

static void drain_actions(void)
{
    if (!s_action_q) return;
    uint8_t action;
    while (xQueueReceive(s_action_q, &action, 0) == pdTRUE)
        handle_ui_action(action);
}

static void dsh_task(void *arg)
{
    (void)arg;
    int64_t last_ui_poll = 0;
    for (;;) {
        int64_t now = now_us();

        if (now - last_ui_poll >= DSH_UI_POLL_US) {
            last_ui_poll = now;
            bool visible = refresh_ui_visible();
            bool wifi = wifi_audio_is_connected();
            if (visible != s_ui_visible || wifi != s_wifi_connected) {
                s_ui_visible = visible;
                s_wifi_connected = wifi;
                s_ui_dirty = true;
            }
        } else {
            s_wifi_connected = wifi_audio_is_connected();
        }

        bool want_active = s_ui_visible && s_wifi_connected;
        bool any_conn = false;
        if (s_conns) {
            for (uint8_t i = 0; i < DSH_CONN_COUNT; ++i) {
                if (conn_by_id(i)) { any_conn = true; break; }
            }
        }
        if (!want_active && (s_net_active || any_conn ||
                             s_active_conn >= 0 || s_pair_pending ||
                             s_tx_count > 0)) {
            drop_all_connections(true);
            s_state_sent_valid = false; /* force active=0 state update */
            s_ui_dirty = true;
        }
        s_net_active = want_active;

        drain_actions();
        service_events();
        now = now_us();
        service_timers(now);
        service_tx(now);

        want_active = s_ui_visible && s_wifi_connected;
        s_net_active = want_active;
        service_state_to_u4(now, want_active);
        apply_ui();

        uint8_t idx;
        if (xQueueReceive(s_evt_q, &idx, pdMS_TO_TICKS(DSH_POLL_MS)) == pdTRUE) {
            if (idx < DSH_EVT_SLOTS) {
                dsh_evt_slot_t evt;
                memcpy(&evt, &s_evt_slots[idx], sizeof(evt));
                evt_free(idx);
                process_event(&evt);
            }
        }
    }
}

/* ============================ init ============================ */

static void make_device_id(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_BASE) != ESP_OK) {
        memset(mac, 0, sizeof(mac));
    }
    snprintf(s_device_id, sizeof(s_device_id), "HMP-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_device_name, sizeof(s_device_name), "%s", "HEI MAO POD");
}

esp_err_t dsh_monitor_init(void)
{
    if (s_initialized) return ESP_OK;
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = psram_free};
    cJSON_InitHooks(&hooks);

    s_model = heap_caps_calloc(1, sizeof(*s_model), DSH_PSRAM_CAPS);
    s_conns = heap_caps_calloc(DSH_CONN_COUNT, sizeof(*s_conns), DSH_PSRAM_CAPS);
    s_tx_slots = heap_caps_calloc(DSH_TX_SLOTS, sizeof(*s_tx_slots), DSH_PSRAM_CAPS);
    s_evt_slots = heap_caps_calloc(DSH_EVT_SLOTS, sizeof(*s_evt_slots), DSH_PSRAM_CAPS);
    s_ui_steps = heap_caps_calloc(DSH_STEPS_MAX, sizeof(*s_ui_steps), DSH_PSRAM_CAPS);
    s_answer_buf = heap_caps_calloc(DSH_FINAL_ANSWER_MAX + 1U, 1, DSH_PSRAM_CAPS);
    if (!s_model || !s_conns || !s_tx_slots || !s_evt_slots || !s_ui_steps ||
        !s_answer_buf) {
        ESP_LOGE(TAG, "PSRAM allocation failed");
        if (s_model) heap_caps_free(s_model);
        if (s_conns) heap_caps_free(s_conns);
        if (s_tx_slots) heap_caps_free(s_tx_slots);
        if (s_evt_slots) heap_caps_free(s_evt_slots);
        if (s_ui_steps) heap_caps_free(s_ui_steps);
        if (s_answer_buf) heap_caps_free(s_answer_buf);
        s_model = NULL;
        s_conns = NULL;
        s_tx_slots = NULL;
        s_evt_slots = NULL;
        s_ui_steps = NULL;
        s_answer_buf = NULL;
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&s_evt_used, 0);
    atomic_init(&s_evt_overflow, false);
    atomic_init(&s_link_reset_req, false);

    make_device_id();
    bool paired = false;
    esp_err_t load = player_settings_load_dsh_pair(
        &paired, s_token, sizeof(s_token), s_pc_name, sizeof(s_pc_name),
        s_pc_ip, sizeof(s_pc_ip));
    if (load == ESP_OK && paired) {
        s_paired = true;
        ESP_LOGI(TAG, "Loaded DSH pairing for %s", s_pc_name);
    } else {
        s_paired = false;
        s_token[0] = '\0';
        s_pc_name[0] = '\0';
        s_pc_ip[0] = '\0';
        if (load != ESP_ERR_NOT_FOUND && load != ESP_OK)
            ESP_LOGW(TAG, "DSH pairing load failed: %s", esp_err_to_name(load));
    }

    s_evt_q = xQueueCreate(DSH_EVT_SLOTS, sizeof(uint8_t));
    s_action_q = xQueueCreate(8, sizeof(uint8_t));
    if (!s_evt_q || !s_action_q) {
        ESP_LOGE(TAG, "DSH queue allocation failed");
        return ESP_ERR_NO_MEM;
    }
    if (lvgl_port_lock(50)) {
        ui_dsh_monitor_set_action_callback(dsh_ui_action_cb);
        ui_dsh_monitor_set_session_title("未连接");
        ui_dsh_monitor_set_task_status("等待连接");
        ui_dsh_monitor_set_stop_enabled(false);
        lvgl_port_unlock();
    }
    snprintf(s_applied_title, sizeof(s_applied_title), "%s", "未连接");
    snprintf(s_applied_status, sizeof(s_applied_status), "%s", "等待连接");
    s_applied_stop_enabled = false;
    s_applied_ui_valid = true;
    s_ui_dirty = false;

    s_initialized = true;
    BaseType_t ok = xTaskCreate(dsh_task, "dsh_monitor", DSH_TASK_STACK, NULL,
                                DSH_TASK_PRIO, &s_task);
    if (ok != pdPASS) {
        s_initialized = false;
        s_task = NULL;
        ESP_LOGE(TAG, "DSH task creation failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "DSH monitor initialized: id=%s name=%s paired=%d",
             s_device_id, s_device_name, s_paired ? 1 : 0);
    return ESP_OK;
}
