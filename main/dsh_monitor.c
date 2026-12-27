/**
 * @file dsh_monitor.c
 * @brief DSH 监控后端（协议 v5 分页状态机 + U4 网络转发对接 + UI 驱动）。
 *
 * 数据流：
 *   U4 UDP/TCP 网络 <-> SDIO 分片 <-> bt_link worker <-> PSRAM 事件槽
 *   -> dsh worker(本文件) -> ui_dsh_monitor (LVGL 锁) / bt_link TX 槽。
 *
 * v5 只维护当前最新一轮的分页转录：设备最多缓存两页（含正在接收的页），
 * reset/view_meta 驱动 pageCount/latestPage，设备按需发送 page_request，
 * 收齐 page_begin/page_items/page_end 后原子替换缓存页。步骤状态通过
 * upsert_step 更新已缓存页；命令摘要 detail 随步骤保存。除配对凭据
 * （token/pcName/来源 IP，存既有 NVS "player" 命名空间小 key）外，页面、
 * 步骤、摘要、审批文本只保存在 PSRAM，断线/退出模式/复位即清空，不写 Flash。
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
#include "haptic.h"
#include "link_protocol.h"
#include "microphone_module.h"
#include "player_settings.h"
#include "screen_power.h"
#include "ui_dsh_monitor.h"
#include "ui_lockscreen.h"
#include "ui_manager.h"
#include "ui_power_dialog.h"
#include "ui_settings.h"
#include "wifi_audio.h"
#include "worker_task.h"

static const char *TAG = "dsh_monitor";

#define DSH_PSRAM_CAPS        (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define DSH_TASK_STACK        6144U
#define DSH_TASK_PRIO         4U
#define DSH_POLL_MS           20U
#define DSH_UI_POLL_US        (100LL * 1000)

#define DSH_PROTOCOL_VERSION  5
#define DSH_PROTOCOL_ID       "dsh-device-bridge/5"
#define DSH_CONN_COUNT        LINK_DSH_CONN_MAX
#define DSH_FRAME_MAX         8192U
/* 接收缓冲需容纳“一帧最大值 + 下一块 U4 转发数据”：同一块里可能同时包含
 * 上一帧的尾部与下一帧的开头，不能把暂时的总字节数误判为单帧超长。 */
#define DSH_RX_BUF_SIZE       (4U + DSH_FRAME_MAX + LINK_DSH_DATA_MAX + 1U)
#define DSH_TITLE_MAX         160U
#define DSH_BINDING_MAX       96U
#define DSH_STEP_ID_MAX       96U
#define DSH_STEP_LABEL_MAX    48U
#define DSH_STEP_DETAIL_MAX   200U
#define DSH_Q_MAX_QUESTIONS   8U
#define DSH_Q_MAX_OPTIONS     16U
#define DSH_Q_PROMPT_MAX_BYTES 6000U
#define DSH_Q_HEADER_MAX      160U
#define DSH_Q_TEXT_MAX        1000U
#define DSH_Q_DETAIL_MAX      2000U
#define DSH_Q_OPT_LABEL_MAX   240U
#define DSH_Q_OPT_DESC_MAX    600U
#define DSH_Q_POOL_MAX        8192U
#define DSH_Q_OFF_NONE        0xFFFFU
#define DSH_PAGE_SLOTS        2U
#define DSH_PAGE_MAX_STEPS    128U
#define DSH_PAGE_MAX_ITEMS    160U
#define DSH_PAGE_MAX_TEXT     8192U
#define DSH_TEXT_ITEM_MAX     1024U
/* 文本池：每页文本字节 <=8192，加每个文本条目一个 NUL（最多160项）。 */
#define DSH_PAGE_POOL_MAX     (DSH_PAGE_MAX_TEXT + DSH_PAGE_MAX_ITEMS + 1U)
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
#define DSH_PAGE_TX_TIMEOUT_US   (10LL * 1000 * 1000)
#define DSH_PAGE_RETRY_US        (1000LL * 1000)

/* ---- 语音输入（协议 v5 可选扩展，仅插入麦克风模块时启用） ----
 * 设备端把 16kHz/16-bit 单声道 PCM 即时编码为 G.711 mu-law 8-bit WAV
 * （16 KB/s，比 PCM16 减少一半上传时间；已用本机 faster-whisper sidecar
 * 验证可直接识别）。音频在 PSRAM 缓冲中完成后按 base64 分块通过现有 DSH
 * JSON 帧发送给电脑插件；插件调用本机 Whisper 后回传 voice_result。 */
#define DSH_VOICE_SAMPLE_RATE    16000U
#define DSH_VOICE_MAX_MS         15000U
#define DSH_VOICE_MIN_MS         300U
#define DSH_VOICE_MAX_BYTES      (DSH_VOICE_SAMPLE_RATE * (DSH_VOICE_MAX_MS / 1000U))
#define DSH_VOICE_MIN_BYTES      ((DSH_VOICE_SAMPLE_RATE * DSH_VOICE_MIN_MS) / 1000U)
#define DSH_VOICE_WAV_HEADER     44U
/* 5376 为 3 的倍数，base64 后 7168 字符，加 JSON 开销仍 < DSH_TX_JSON_MAX。 */
#define DSH_VOICE_CHUNK_RAW      5376U
#define DSH_VOICE_B64_MAX        ((((DSH_VOICE_CHUNK_RAW + 2U) / 3U) * 4U) + 1U)
#define DSH_VOICE_TEXT_MAX       UI_DSH_VOICE_TEXT_MAX
#define DSH_VOICE_ID_MAX         32U
#define DSH_VOICE_STATUS_MAX     128U
#define DSH_VOICE_ASR_TIMEOUT_US (30LL * 1000 * 1000)
#define DSH_VOICE_PROMPT_TIMEOUT_US (10LL * 1000 * 1000)
#define DSH_VOICE_WORKER_STACK   4096U
#define DSH_VOICE_WORKER_PRIO    4U
#define DSH_VOICE_CMD_START      1U

/* ============================ 数据结构 ============================ */

enum {
    DSH_STEP_RUNNING = 0,
    DSH_STEP_DONE,
    DSH_STEP_FAILED,
    DSH_STEP_CANCELLED,
};

enum {
    DSH_PITEM_TEXT = 0,
    DSH_PITEM_STEP = 1,
};

enum {
    DSH_TEXT_USER = 0,
    DSH_TEXT_ANSWER = 1,
};

enum {
    DSH_SLOT_FREE = 0,
    DSH_SLOT_RECEIVING,
    DSH_SLOT_COMPLETE,
};

/* 页内条目：文本条目把正文放在页 text pool；步骤内联保存 id/label/detail。 */
typedef struct {
    uint8_t kind;
    uint8_t role_or_state; /* text: role；step: DSH_STEP_* */
    bool has_diff;         /* step：成功编辑/写入的增删行数 */
    bool ui_dirty;         /* 增量 upsert_step 尚未同步到 UI */
    uint32_t diff_added;
    uint32_t diff_removed;
    int32_t page;
    uint16_t text_off;     /* text item 在页 pool 的偏移 */
    uint16_t text_len;
    uint32_t duration_ms;  /* step：running 种子 / 终态耗时 */
    int64_t anchor_us;     /* step running：now_us - duration_ms*1000 */
    char id[DSH_STEP_ID_MAX + 1];
    char label[DSH_STEP_LABEL_MAX + 1];
    char detail[DSH_STEP_DETAIL_MAX + 1];
} dsh_page_item_t;

/* 一页固定 PSRAM 槽位：完整或正在接收时占用；最多两槽。 */
typedef struct {
    uint8_t state; /* DSH_SLOT_* */
    int32_t page_index;
    uint32_t revision;
    uint16_t item_count;
    uint16_t step_count;
    uint32_t text_bytes; /* 文本片段字节 + 步骤 detail 字节，<=8192 */
    uint16_t pool_len;
    char pool[DSH_PAGE_POOL_MAX];
    dsh_page_item_t items[DSH_PAGE_MAX_ITEMS];
} dsh_page_slot_t;

typedef struct {
    uint16_t label_off; /* 页内文本池偏移 */
    uint16_t desc_off;  /* DSH_Q_OFF_NONE 表示无说明 */
} dsh_q_option_t;

typedef struct {
    char id[DSH_STEP_ID_MAX + 1];
    uint16_t header_off;
    uint16_t text_off;
    uint16_t detail_off;
    bool multi_select;
    uint8_t option_count;
    dsh_q_option_t options[DSH_Q_MAX_OPTIONS];
} dsh_question_entry_t;

typedef struct {
    bool active;
    bool answer_pending; /* 已发出 question_answer，等待 close/error */
    char id[DSH_STEP_ID_MAX + 1];
    uint8_t question_count;
    dsh_question_entry_t questions[DSH_Q_MAX_QUESTIONS];
    uint16_t pool_len;
    char pool[DSH_Q_POOL_MAX];
} dsh_question_data_t;

typedef struct {
    char id[DSH_STEP_ID_MAX + 1];
    uint8_t question_count;
    uint16_t selected_masks[DSH_Q_MAX_QUESTIONS];
} dsh_qans_msg_t;

/* 语音采集 worker -> dsh worker 的完成事件（PSRAM 栈任务，不访问 Flash）。 */
typedef struct {
    uint8_t type;
    uint32_t bytes;       /* mu-law 数据字节数（不含 WAV 头） */
    uint32_t duration_ms;
} dsh_voice_evt_t;
enum {
    DSH_VOICE_EVT_DONE = 1,
    DSH_VOICE_EVT_ERROR,
    DSH_VOICE_EVT_CANCELLED,
};

/* UI -> dsh worker 的发送文本队列项（队列深度 1，避免并发 prompt）。 */
typedef struct {
    char text[DSH_VOICE_TEXT_MAX + 1];
} dsh_prompt_msg_t;

typedef enum {
    DSH_VOICE_IDLE = 0,
    DSH_VOICE_RECORDING,
    DSH_VOICE_UPLOADING,
    DSH_VOICE_WAIT_RESULT,
    DSH_VOICE_SENDING_PROMPT,
} dsh_voice_state_t;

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
    uint32_t page_count;
    int32_t latest_page; /* -1 表示 latestPage=null */
    dsh_page_slot_t pages[DSH_PAGE_SLOTS];
    bool approval_active;
    bool approval_decision_sent;
    dsh_approval_data_t approval;
    dsh_question_data_t question;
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
static QueueHandle_t s_view_q;
static QueueHandle_t s_qans_q;
static dsh_model_t *s_model;
static dsh_question_data_t *s_question_scratch;
static dsh_conn_t *s_conns;
static dsh_tx_slot_t *s_tx_slots;
static dsh_evt_slot_t *s_evt_slots;
/* UI 页面快照组装用的固定 PSRAM 条目数组（最多 2 页 ×160 项）。 */
static ui_dsh_page_item_t *s_ui_page_items;
/* 传给问答弹窗的临时视图（仅在 LVGL 锁内构造/调用，最多 8 题 ×16 选项）。 */
static ui_dsh_question_t *s_ui_q_views;
static ui_dsh_option_t *s_ui_q_options;
static bool s_ui_reset_pending = true;
static bool s_ui_view_dirty = true;
static bool s_ui_pages_dirty = true;
static bool s_ui_hint_dirty = true;
static uint32_t s_question_model_rev;
static bool s_question_retry_ui;
static bool s_applied_q_shown;
static uint32_t s_applied_q_rev;

/* UI 回调 -> worker 的轻量事件（滚动请求页/跟随状态变化）。 */
typedef struct {
    uint8_t type;
    int32_t value;
} dsh_view_msg_t;

/* 页面请求与两页缓存调度状态（仅 worker 访问）。 */
static uint32_t s_page_rev_seq;
static bool s_following_latest = true;
static bool s_newest_indicator;
static int32_t s_pending_page = -1;
static int32_t s_retry_page = -1;
static int64_t s_retry_at_us;
static bool s_page_tx_active;
static int32_t s_tx_page = -1;
static int32_t s_tx_slot = -1;
static bool s_tx_started;
static bool s_tx_discard;
static int64_t s_tx_started_us;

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

/* 语音输入运行时状态（仅 dsh worker 访问；worker_busy 在采集任务结束时清零）。 */
static bool s_voice_present;       /* 开机检测到 SPK0838HT4H-1 麦克风模块 */
static TaskHandle_t s_voice_task;
static QueueHandle_t s_voice_cmd_q;
static QueueHandle_t s_voice_evt_q;
static QueueHandle_t s_prompt_q;
static uint8_t *s_voice_wav;       /* PSRAM：44B WAV 头 + max mu-law 数据 */
static char *s_voice_b64;          /* PSRAM：单个 chunk 的 base64 缓冲 */
static atomic_bool s_voice_stop_req;
static atomic_bool s_voice_cancel_req;
static atomic_bool s_prompt_drop;
static bool s_voice_worker_busy;
static uint8_t s_voice_state = DSH_VOICE_IDLE;
static char s_voice_id[DSH_VOICE_ID_MAX];
static uint32_t s_voice_counter;
static uint32_t s_voice_ulaw_bytes;
static uint32_t s_voice_wav_bytes;
static uint32_t s_voice_duration_ms;
static uint32_t s_voice_chunk_total;
static uint32_t s_voice_chunk_seq;
static bool s_voice_begin_sent;
static bool s_voice_end_sent;
static int64_t s_voice_deadline_us;
static char s_prompt_id[DSH_VOICE_ID_MAX];
static uint32_t s_prompt_counter;
static dsh_prompt_msg_t s_prompt_rx;

/* worker -> UI 待发布状态；只在 dsh worker 写，apply_ui 持 LVGL 锁消费。 */
static bool s_voice_ui_text_dirty;
static char s_voice_ui_text[DSH_VOICE_TEXT_MAX + 1];
static bool s_voice_ui_status_dirty;
static char s_voice_ui_status[DSH_VOICE_STATUS_MAX];
static bool s_voice_ui_status_error;
static bool s_voice_ui_busy_dirty;
static bool s_voice_ui_busy;
static bool s_voice_ui_result_dirty;
static bool s_voice_ui_result_ok;
static char s_voice_ui_result_msg[DSH_VOICE_STATUS_MAX];

/* 本轮任务计时：用户消息发出（新轮次 reset 或 idle→running）时从 0 开始，
 * runState 变为 idle 时冻结；显示保留最终用时，下一轮重新开始。只保存在
 * RAM；断线后保留最近一次计时，重连 reset 若仍是同一 binding/turn 则继续
 * 使用，否则按新视图重建/清除。 */
static bool s_timer_valid;
static bool s_timer_running;
static int64_t s_timer_start_us;
static int64_t s_timer_stop_us;
static int64_t s_timer_turn;
static char s_timer_binding[DSH_BINDING_MAX + 1];
static bool s_timer_has_view;
static bool s_applied_timer_visible;
static uint32_t s_applied_timer_secs;

/* ============================ 小工具 ============================ */

static atomic_uint s_psram_fail_logs;

static void *psram_malloc(size_t size)
{
    void *ptr = heap_caps_malloc(size ? size : 1U, DSH_PSRAM_CAPS);
    if (!ptr) {
        unsigned fails = atomic_fetch_add(&s_psram_fail_logs, 1U) + 1U;
        if (fails == 1U || (fails % 16U) == 0U) {
            ESP_LOGE(TAG,
                     "PSRAM allocation failed: %u B (#%u, free=%u, largest=%u)",
                     (unsigned)size, fails,
                     (unsigned)heap_caps_get_free_size(DSH_PSRAM_CAPS),
                     (unsigned)heap_caps_get_largest_free_block(DSH_PSRAM_CAPS));
        }
    }
    return ptr;
}

static void psram_free(void *ptr)
{
    heap_caps_free(ptr);
}

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

/* ============================ 本轮计时 ============================ */

/* 整秒向上取整前先截断到秒：计时最小单位为 1 秒，界面按与步骤相同的
 * format_duration(MmSSs/HhMMm) 显示（不足 60s 时整秒显示为 Ns）。 */
static uint32_t timer_elapsed_secs(int64_t now)
{
    if (!s_timer_valid) return 0U;
    int64_t end = s_timer_running ? now : s_timer_stop_us;
    int64_t delta = end - s_timer_start_us;
    if (delta <= 0) return 0U;
    uint64_t secs = (uint64_t)delta / 1000000ULL;
    return secs > UINT32_MAX ? UINT32_MAX : (uint32_t)secs;
}

static void timer_capture_view(void)
{
    s_timer_has_view = false;
    s_timer_binding[0] = '\0';
    s_timer_turn = 0;
    if (s_model && s_model->has_binding && s_model->has_turn) {
        snprintf(s_timer_binding, sizeof(s_timer_binding), "%s",
                 s_model->binding);
        s_timer_turn = s_model->turn;
        s_timer_has_view = true;
    }
}

static void timer_start(int64_t now)
{
    s_timer_valid = true;
    s_timer_running = true;
    s_timer_start_us = now;
    s_timer_stop_us = 0;
    timer_capture_view();
}

static void timer_stop(int64_t now)
{
    if (!s_timer_valid || !s_timer_running) return;
    s_timer_stop_us = now < s_timer_start_us ? s_timer_start_us : now;
    s_timer_running = false;
}

static void timer_clear(void)
{
    s_timer_valid = false;
    s_timer_running = false;
    s_timer_start_us = 0;
    s_timer_stop_us = 0;
    s_timer_turn = 0;
    s_timer_binding[0] = '\0';
    s_timer_has_view = false;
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

typedef struct {
    char id[DSH_STEP_ID_MAX + 1];
    char label[DSH_STEP_LABEL_MAX + 1];
    char detail[DSH_STEP_DETAIL_MAX + 1];
    uint8_t state;
    bool has_diff;
    uint32_t diff_added;
    uint32_t diff_removed;
    uint32_t duration_ms;
    int32_t page;
} dsh_parsed_step_t;

/* 解析 v5 step 对象：id/label/state/durationMs/page 必需，detail 可选。 */
static bool parse_step_obj(const cJSON *obj, dsh_parsed_step_t *out)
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
    if (!json_get_nonneg_u32(obj, "durationMs", &out->duration_ms))
        return false;
    const cJSON *page = cJSON_GetObjectItemCaseSensitive(obj, "page");
    if (!page || !cJSON_IsNumber(page)) return false;
    double pd = page->valuedouble;
    if (!(pd >= 0.0) || pd > 2147483647.0) return false;
    int32_t pv = (int32_t)pd;
    if ((double)pv != pd) return false;
    out->page = pv;
    const cJSON *detail = cJSON_GetObjectItemCaseSensitive(obj, "detail");
    if (detail && !cJSON_IsNull(detail)) {
        if (!cJSON_IsString(detail) || !detail->valuestring) return false;
        size_t dlen = strlen(detail->valuestring);
        if (dlen > DSH_STEP_DETAIL_MAX) return false;
        memcpy(out->detail, detail->valuestring, dlen);
        out->detail[dlen] = '\0';
    }
    const cJSON *diff = cJSON_GetObjectItemCaseSensitive(obj, "diff");
    if (diff && !cJSON_IsNull(diff)) {
        if (!cJSON_IsObject(diff)) return false;
        if (!json_get_nonneg_u32(diff, "added", &out->diff_added) ||
            !json_get_nonneg_u32(diff, "removed", &out->diff_removed))
            return false;
        out->has_diff = true;
    }
    return true;
}

/* ---- 设备选项问答解析（可选扩展 user-question-options） ---- */
static const char *q_pool_str(const dsh_question_data_t *q, uint16_t off)
{
    if (!q || off == DSH_Q_OFF_NONE || off >= q->pool_len) return NULL;
    return q->pool + off;
}

static bool q_pool_add(dsh_question_data_t *q, const char *s, uint16_t *off_out,
                       size_t *raw_bytes)
{
    if (!s || !s[0]) {
        if (off_out) *off_out = DSH_Q_OFF_NONE;
        return true;
    }
    size_t len = strlen(s);
    if (*raw_bytes + len > DSH_Q_PROMPT_MAX_BYTES) return false;
    if ((size_t)q->pool_len + len + 1U > sizeof(q->pool)) return false;
    if (off_out) *off_out = q->pool_len;
    memcpy(q->pool + q->pool_len, s, len);
    q->pool[q->pool_len + len] = '\0';
    q->pool_len = (uint16_t)(q->pool_len + len + 1U);
    *raw_bytes += len;
    return true;
}

/* 读取可选/必需 JSON 字符串指针，不复制到栈缓冲，避免大段问题文本占用
 * dsh worker 的 6 KiB 栈。空字符串按缺省处理。 */
static bool json_get_str_ptr(const cJSON *obj, const char *key, bool required,
                             size_t max_len, const char **out)
{
    if (out) *out = NULL;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || cJSON_IsNull(item)) return !required;
    if (!cJSON_IsString(item) || !item->valuestring) return false;
    size_t len = strlen(item->valuestring);
    if (len > max_len) return false;
    if (len > 0 && out) *out = item->valuestring;
    if (required && len == 0) return false;
    return true;
}

static bool parse_question_obj(const cJSON *obj, dsh_question_data_t *out)
{
    if (!cJSON_IsObject(obj) || !out) return false;
    memset(out, 0, sizeof(*out));
    size_t raw_bytes = 0;
    if (!json_get_string(obj, "id", out->id, sizeof(out->id),
                         DSH_STEP_ID_MAX, true) ||
        !out->id[0])
        return false;
    const cJSON *questions = cJSON_GetObjectItemCaseSensitive(obj, "questions");
    if (!questions || !cJSON_IsArray(questions)) return false;
    int qcount = cJSON_GetArraySize(questions);
    if (qcount < 1 || qcount > (int)DSH_Q_MAX_QUESTIONS) return false;
    out->question_count = (uint8_t)qcount;

    const cJSON *qel = NULL;
    int qi = 0;
    cJSON_ArrayForEach(qel, questions) {
        if (!cJSON_IsObject(qel)) return false;
        dsh_question_entry_t *entry = &out->questions[qi];
        memset(entry, 0, sizeof(*entry));
        entry->header_off = DSH_Q_OFF_NONE;
        entry->text_off = DSH_Q_OFF_NONE;
        entry->detail_off = DSH_Q_OFF_NONE;
        if (!json_get_string(qel, "id", entry->id, sizeof(entry->id),
                             DSH_STEP_ID_MAX, true) ||
            !entry->id[0])
            return false;
        for (int k = 0; k < qi; ++k) {
            if (strcmp(out->questions[k].id, entry->id) == 0) return false;
        }
        const char *header = NULL;
        const char *text = NULL;
        const char *detail = NULL;
        if (!json_get_str_ptr(qel, "header", false, DSH_Q_HEADER_MAX, &header) ||
            !json_get_str_ptr(qel, "question", true, DSH_Q_TEXT_MAX, &text) ||
            !json_get_str_ptr(qel, "detail", false, DSH_Q_DETAIL_MAX, &detail))
            return false;
        const cJSON *multi = cJSON_GetObjectItemCaseSensitive(qel, "multiSelect");
        if (multi && !cJSON_IsNull(multi)) {
            if (!cJSON_IsBool(multi)) return false;
            entry->multi_select = cJSON_IsTrue(multi);
        }
        if (!q_pool_add(out, header, &entry->header_off, &raw_bytes) ||
            !q_pool_add(out, text, &entry->text_off, &raw_bytes) ||
            !q_pool_add(out, detail, &entry->detail_off, &raw_bytes))
            return false;

        const cJSON *options = cJSON_GetObjectItemCaseSensitive(qel, "options");
        if (!options || !cJSON_IsArray(options)) return false;
        int ocount = cJSON_GetArraySize(options);
        if (ocount < 1 || ocount > (int)DSH_Q_MAX_OPTIONS) return false;
        entry->option_count = (uint8_t)ocount;
        const cJSON *oel = NULL;
        int oi = 0;
        cJSON_ArrayForEach(oel, options) {
            if (!cJSON_IsObject(oel)) return false;
            dsh_q_option_t *opt = &entry->options[oi];
            opt->label_off = DSH_Q_OFF_NONE;
            opt->desc_off = DSH_Q_OFF_NONE;
            const char *label = NULL;
            const char *desc = NULL;
            if (!json_get_str_ptr(oel, "label", true, DSH_Q_OPT_LABEL_MAX,
                                  &label) ||
                !json_get_str_ptr(oel, "description", false,
                                  DSH_Q_OPT_DESC_MAX, &desc))
                return false;
            for (int k = 0; k < oi; ++k) {
                const char *prev = q_pool_str(out, entry->options[k].label_off);
                if (prev && strcmp(prev, label) == 0) return false;
            }
            if (!q_pool_add(out, label, &opt->label_off, &raw_bytes) ||
                !q_pool_add(out, desc, &opt->desc_off, &raw_bytes))
                return false;
            oi++;
        }
        qi++;
    }
    return true;
}

/* 解析 pageCount/latestPage 组合：pageCount==0 时 latestPage 必须为 null，
 * 否则 latestPage 必须等于 pageCount-1。 */
static bool json_get_page_meta(const cJSON *root, uint32_t *page_count,
                               int32_t *latest_page)
{
    uint32_t pc = 0;
    if (!json_get_nonneg_u32(root, "pageCount", &pc) ||
        pc > 2147483647U)
        return false;
    const cJSON *lp = cJSON_GetObjectItemCaseSensitive(root, "latestPage");
    if (!lp) return false;
    if (pc == 0U) {
        if (!cJSON_IsNull(lp)) return false;
        if (page_count) *page_count = 0;
        if (latest_page) *latest_page = -1;
        return true;
    }
    if (!cJSON_IsNumber(lp)) return false;
    double d = lp->valuedouble;
    if (!(d >= 0.0) || d > 2147483647.0) return false;
    int32_t v = (int32_t)d;
    if ((double)v != d || v != (int32_t)(pc - 1U)) return false;
    if (page_count) *page_count = pc;
    if (latest_page) *latest_page = v;
    return true;
}

static uint32_t page_item_elapsed_ms(const dsh_page_item_t *it, int64_t now)
{
    if (!it) return 0;
    if (it->role_or_state != DSH_STEP_RUNNING ||
        it->kind != DSH_PITEM_STEP)
        return it->duration_ms;
    int64_t elapsed = (now - it->anchor_us) / 1000LL;
    if (elapsed < 0) elapsed = 0;
    if (elapsed > (int64_t)UINT32_MAX) elapsed = UINT32_MAX;
    return (uint32_t)elapsed;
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

static void voice_reset_on_disconnect(void);
static void voice_handle_action(ui_dsh_action_t action);
static void voice_handle_prompt_text(const char *text);
static void voice_service(int64_t now);
static void voice_service_events(void);
static void drain_prompt_msgs(void);

static void dsh_ui_action_cb(ui_dsh_action_t action)
{
    if (!s_action_q) return;
    uint8_t a = (uint8_t)action;
    (void)xQueueSend(s_action_q, &a, 0);
}

/* UI 滚动/页面请求回调：运行在 LVGL 任务，只投递轻量队列给 worker。 */
static void dsh_ui_view_cb(ui_dsh_view_event_t event, int32_t value)
{
    if (!s_view_q) return;
    dsh_view_msg_t msg = {.type = (uint8_t)event, .value = value};
    (void)xQueueSend(s_view_q, &msg, 0);
}

/* UI 问答提交回调（LVGL 任务上下文）：只复制到 worker 队列，不阻塞。 */
static void dsh_ui_question_answer_cb(const char *prompt_id,
                                      const uint16_t *selected_masks,
                                      size_t question_count)
{
    if (!s_qans_q || !prompt_id || !selected_masks || question_count == 0U ||
        question_count > DSH_Q_MAX_QUESTIONS)
        return;
    dsh_qans_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.id, sizeof(msg.id), "%s", prompt_id);
    msg.question_count = (uint8_t)question_count;
    for (size_t i = 0; i < question_count; ++i)
        msg.selected_masks[i] = selected_masks[i];
    (void)xQueueSend(s_qans_q, &msg, 0);
}

/* UI 发送文本回调（LVGL 任务上下文）：只复制到队列，不阻塞/不访问网络。 */
static void dsh_ui_send_text_cb(const char *text)
{
    if (!text || !text[0] || !s_prompt_q) return;
    size_t len = strnlen(text, DSH_VOICE_TEXT_MAX + 1);
    if (len == 0 || len > DSH_VOICE_TEXT_MAX) return;
    static dsh_prompt_msg_t msg;
    memcpy(msg.text, text, len);
    msg.text[len] = '\0';
    if (xQueueSend(s_prompt_q, &msg, 0) != pdTRUE)
        atomic_store(&s_prompt_drop, true);
}

/* ============================ 页面缓存/传输辅助 ============================ */

static void page_slot_clear(dsh_page_slot_t *slot)
{
    if (!slot) return;
    slot->state = DSH_SLOT_FREE;
    slot->page_index = -1;
    slot->revision = 0;
    slot->item_count = 0;
    slot->step_count = 0;
    slot->text_bytes = 0;
    slot->pool_len = 0;
    slot->pool[0] = '\0';
}

static void page_cancel_transfer(bool release_slot)
{
    if (release_slot && s_model && s_tx_slot >= 0 &&
        s_tx_slot < (int32_t)DSH_PAGE_SLOTS) {
        page_slot_clear(&s_model->pages[s_tx_slot]);
    }
    s_page_tx_active = false;
    s_tx_page = -1;
    s_tx_slot = -1;
    s_tx_started = false;
    s_tx_discard = false;
    s_tx_started_us = 0;
}

static dsh_page_slot_t *page_find_complete_slot(int32_t page)
{
    if (!s_model || page < 0) return NULL;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        dsh_page_slot_t *slot = &s_model->pages[i];
        if (slot->state == DSH_SLOT_COMPLETE &&
            slot->page_index == page)
            return slot;
    }
    return NULL;
}

static bool page_is_cached(int32_t page)
{
    return page_find_complete_slot(page) != NULL;
}

/* ============================ 模型/连接清理 ============================ */

static void dsh_clear_model(void)
{
    if (!s_model) return;
    memset(s_model, 0, sizeof(*s_model));
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i)
        s_model->pages[i].page_index = -1;
    s_pending_page = -1;
    s_retry_page = -1;
    s_retry_at_us = 0;
    page_cancel_transfer(false);
    s_following_latest = true;
    s_newest_indicator = false;
    s_question_model_rev++;
    s_question_retry_ui = false;
    s_ui_reset_pending = true;
    s_ui_view_dirty = true;
    s_ui_pages_dirty = true;
    s_ui_hint_dirty = true;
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
        voice_reset_on_disconnect();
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
    voice_reset_on_disconnect();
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

/* ============================ 语音输入：采集与协议 ============================ */

static inline uint8_t voice_linear_to_ulaw(int16_t pcm)
{
    /* ITU-T G.711 mu-law：16-bit 线性 PCM -> 8-bit 对数码，16kHz 单声道
     * 下数据率 16KB/s（原始 PCM16 的一半）。 */
    int32_t sample = pcm;
    uint8_t sign = 0;
    if (sample < 0) {
        sample = -sample;
        sign = 0x80;
    }
    if (sample > 32635) sample = 32635;
    sample += 0x84;
    int exponent = 7;
    for (int mask = 0x4000; (sample & mask) == 0 && exponent > 0; mask >>= 1)
        exponent--;
    int mantissa = (sample >> (exponent + 3)) & 0x0F;
    return (uint8_t)~(sign | (uint8_t)(exponent << 4) | (uint8_t)mantissa);
}

static void voice_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)(v >> 8);
}

static void voice_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* 标准 44 字节 RIFF/WAVE 头：format=7(mu-law)、1 声道、16000Hz、8-bit。 */
static void voice_build_wav_header(uint8_t *h, uint32_t data_bytes)
{
    memcpy(h, "RIFF", 4);
    voice_put_le32(h + 4, 36U + data_bytes);
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    voice_put_le32(h + 16, 16U);
    voice_put_le16(h + 20, 7U);        /* WAVE_FORMAT_MULAW */
    voice_put_le16(h + 22, 1U);        /* mono */
    voice_put_le32(h + 24, DSH_VOICE_SAMPLE_RATE);
    voice_put_le32(h + 28, DSH_VOICE_SAMPLE_RATE); /* 8-bit mono byte/s */
    voice_put_le16(h + 32, 1U);        /* block align */
    voice_put_le16(h + 34, 8U);        /* bits per sample */
    memcpy(h + 36, "data", 4);
    voice_put_le32(h + 40, data_bytes);
}

static size_t voice_base64_encode(const uint8_t *src, size_t len, char *dst)
{
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < len) v |= (uint32_t)src[i + 1] << 8;
        if (i + 2 < len) v |= src[i + 2];
        dst[out++] = table[(v >> 18) & 0x3FU];
        dst[out++] = table[(v >> 12) & 0x3FU];
        dst[out++] = (i + 1 < len) ? table[(v >> 6) & 0x3FU] : '=';
        dst[out++] = (i + 2 < len) ? table[v & 0x3FU] : '=';
    }
    dst[out] = '\0';
    return out;
}

/* PSRAM 栈采集任务：只访问 PDM 麦克风 I2S0 与队列/原子标志，不访问
 * NVS/Flash/OTA；任务常驻，正常路径不退出。持续读取 20ms PCM，即时编码
 * mu-law 写入 PSRAM WAV 数据区；松开（stop_req）或达到最长时长后结束
 * 并上报 dsh worker。 */
static void voice_capture_task(void *arg)
{
    (void)arg;
    uint8_t cmd;
    for (;;) {
        if (xQueueReceive(s_voice_cmd_q, &cmd, portMAX_DELAY) != pdTRUE)
            continue;
        if (cmd != DSH_VOICE_CMD_START) continue;
        dsh_voice_evt_t evt;
        memset(&evt, 0, sizeof(evt));
        if (!s_voice_wav || !microphone_module_is_present()) {
            evt.type = DSH_VOICE_EVT_ERROR;
            (void)xQueueSend(s_voice_evt_q, &evt, pdMS_TO_TICKS(100));
            continue;
        }
        if (microphone_module_start() != ESP_OK) {
            evt.type = DSH_VOICE_EVT_ERROR;
            (void)xQueueSend(s_voice_evt_q, &evt, pdMS_TO_TICKS(100));
            continue;
        }
        uint8_t *dst = s_voice_wav + DSH_VOICE_WAV_HEADER;
        uint32_t bytes = 0;
        bool canceled = false;
        bool read_failed = false;
        int16_t raw[320]; /* 20 ms @ 16 kHz，640 字节 */
        while (bytes < DSH_VOICE_MAX_BYTES) {
            if (atomic_load(&s_voice_cancel_req)) { canceled = true; break; }
            if (atomic_load(&s_voice_stop_req)) break;
            size_t got = 0;
            esp_err_t ret = microphone_module_read(raw, sizeof(raw), &got, 30);
            if (ret == ESP_OK && got >= sizeof(int16_t)) {
                size_t samples = got / sizeof(int16_t);
                uint32_t room = DSH_VOICE_MAX_BYTES - bytes;
                if (samples > room) samples = room;
                for (size_t i = 0; i < samples; ++i)
                    dst[bytes++] = voice_linear_to_ulaw(raw[i]);
            } else if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
                read_failed = true;
                break;
            }
        }
        microphone_module_stop();
        if (canceled) {
            evt.type = DSH_VOICE_EVT_CANCELLED;
        } else if (read_failed) {
            evt.type = DSH_VOICE_EVT_ERROR;
        } else {
            evt.type = DSH_VOICE_EVT_DONE;
            evt.bytes = bytes;
            evt.duration_ms = (uint32_t)(((uint64_t)bytes * 1000ULL) /
                                         DSH_VOICE_SAMPLE_RATE);
        }
        if (xQueueSend(s_voice_evt_q, &evt, pdMS_TO_TICKS(100)) != pdTRUE)
            ESP_LOGW(TAG, "Voice event queue full");
    }
}

static void voice_ui_set_text(const char *text)
{
    snprintf(s_voice_ui_text, sizeof(s_voice_ui_text), "%s",
             text ? text : "");
    s_voice_ui_text_dirty = true;
    s_ui_dirty = true;
}

static void voice_ui_set_status(const char *status, bool error)
{
    if (status && status[0])
        snprintf(s_voice_ui_status, sizeof(s_voice_ui_status), "%s", status);
    else
        s_voice_ui_status[0] = '\0';
    s_voice_ui_status_error = error;
    s_voice_ui_status_dirty = true;
    s_ui_dirty = true;
}

static void voice_ui_set_busy(bool busy)
{
    s_voice_ui_busy = busy;
    s_voice_ui_busy_dirty = true;
    s_ui_dirty = true;
}

static void voice_ui_set_result(bool ok, const char *message)
{
    s_voice_ui_result_ok = ok;
    if (message && message[0])
        snprintf(s_voice_ui_result_msg, sizeof(s_voice_ui_result_msg), "%s",
                 message);
    else
        s_voice_ui_result_msg[0] = '\0';
    s_voice_ui_result_dirty = true;
    s_ui_dirty = true;
}

static bool voice_is_authed(void)
{
    return s_active_conn >= 0 && conn_is_active((uint8_t)s_active_conn);
}

static void voice_reset_on_disconnect(void)
{
    if (s_voice_state == DSH_VOICE_RECORDING && s_voice_worker_busy)
        atomic_store(&s_voice_cancel_req, true);
    s_voice_state = DSH_VOICE_IDLE;
    s_voice_begin_sent = false;
    s_voice_end_sent = false;
    s_voice_chunk_seq = 0;
    s_voice_deadline_us = 0;
    voice_ui_set_busy(false);
    voice_ui_set_status(NULL, false);
}

static void voice_handle_start(void)
{
    if (!s_voice_present || !s_voice_task || !s_voice_cmd_q ||
        !s_voice_wav || !voice_is_authed() ||
        s_voice_state != DSH_VOICE_IDLE || s_voice_worker_busy)
        return;
    if (!s_model || s_model->running) return;
    /* 新录音重置停止/取消标志；上一轮采集已在 worker_busy 清空后结束。 */
    atomic_store(&s_voice_stop_req, false);
    atomic_store(&s_voice_cancel_req, false);
    ++s_voice_counter;
    if (!s_voice_counter) s_voice_counter = 1;
    snprintf(s_voice_id, sizeof(s_voice_id), "voice-%lu",
             (unsigned long)s_voice_counter);
    uint8_t cmd = DSH_VOICE_CMD_START;
    s_voice_worker_busy = true;
    if (xQueueSend(s_voice_cmd_q, &cmd, 0) != pdTRUE) {
        s_voice_worker_busy = false;
        voice_ui_set_status("麦克风忙", true);
        return;
    }
    s_voice_state = DSH_VOICE_RECORDING;
    ESP_LOGI(TAG, "Voice recording start (%s)", s_voice_id);
}

static void voice_handle_stop(void)
{
    if (s_voice_state != DSH_VOICE_RECORDING) {
        /* 采集可能已因最长时长自动结束；若确实仍在空闲，清掉 UI 本地的
         * “正在识别...”提示，避免启动失败后提示一直停留。 */
        if (s_voice_state == DSH_VOICE_IDLE)
            voice_ui_set_status(NULL, false);
        return;
    }
    atomic_store(&s_voice_stop_req, true);
    voice_ui_set_busy(true);
    voice_ui_set_status("正在识别...", false);
}

static void voice_handle_cancel(void)
{
    if (s_voice_state == DSH_VOICE_RECORDING) {
        atomic_store(&s_voice_cancel_req, true);
        s_voice_state = DSH_VOICE_IDLE;
    } else if (s_voice_state == DSH_VOICE_UPLOADING ||
               s_voice_state == DSH_VOICE_WAIT_RESULT ||
               s_voice_state == DSH_VOICE_SENDING_PROMPT) {
        s_voice_state = DSH_VOICE_IDLE;
    }
    s_voice_begin_sent = false;
    s_voice_end_sent = false;
    s_voice_chunk_seq = 0;
    s_voice_deadline_us = 0;
    voice_ui_set_busy(false);
    voice_ui_set_status(NULL, false);
}

static void voice_handle_action(ui_dsh_action_t action)
{
    switch (action) {
    case UI_DSH_ACTION_VOICE_START: voice_handle_start(); break;
    case UI_DSH_ACTION_VOICE_STOP: voice_handle_stop(); break;
    case UI_DSH_ACTION_VOICE_CANCEL: voice_handle_cancel(); break;
    default: break;
    }
}

static void voice_fail(const char *message)
{
    s_voice_state = DSH_VOICE_IDLE;
    s_voice_begin_sent = false;
    s_voice_end_sent = false;
    s_voice_chunk_seq = 0;
    s_voice_deadline_us = 0;
    voice_ui_set_busy(false);
    voice_ui_set_status(message, true);
}

static void voice_service_events(void)
{
    if (!s_voice_evt_q) return;
    dsh_voice_evt_t evt;
    while (xQueueReceive(s_voice_evt_q, &evt, 0) == pdTRUE) {
        s_voice_worker_busy = false;
        if (evt.type == DSH_VOICE_EVT_ERROR) {
            if (s_voice_state == DSH_VOICE_RECORDING) {
                s_voice_state = DSH_VOICE_IDLE;
                voice_ui_set_busy(false);
                voice_ui_set_status("麦克风启动失败", true);
            }
            continue;
        }
        if (s_voice_state != DSH_VOICE_RECORDING) continue;
        if (evt.type != DSH_VOICE_EVT_DONE ||
            evt.bytes < DSH_VOICE_MIN_BYTES) {
            s_voice_state = DSH_VOICE_IDLE;
            voice_ui_set_busy(false);
            voice_ui_set_status(evt.type == DSH_VOICE_EVT_CANCELLED
                                    ? NULL : "说话时间太短",
                                evt.type != DSH_VOICE_EVT_CANCELLED);
            continue;
        }
        if (evt.bytes > DSH_VOICE_MAX_BYTES) evt.bytes = DSH_VOICE_MAX_BYTES;
        s_voice_ulaw_bytes = evt.bytes;
        s_voice_duration_ms = evt.duration_ms;
        voice_build_wav_header(s_voice_wav, s_voice_ulaw_bytes);
        s_voice_wav_bytes = DSH_VOICE_WAV_HEADER + s_voice_ulaw_bytes;
        s_voice_chunk_total =
            (s_voice_wav_bytes + DSH_VOICE_CHUNK_RAW - 1U) /
            DSH_VOICE_CHUNK_RAW;
        s_voice_chunk_seq = 0;
        s_voice_begin_sent = false;
        s_voice_end_sent = false;
        s_voice_deadline_us = now_us() + DSH_VOICE_ASR_TIMEOUT_US;
        s_voice_state = DSH_VOICE_UPLOADING;
        voice_ui_set_busy(true);
        voice_ui_set_status("正在识别...", false);
        ESP_LOGI(TAG, "Voice recording done: %u ms, %u bytes (%u chunks)",
                 (unsigned)s_voice_duration_ms, (unsigned)s_voice_wav_bytes,
                 (unsigned)s_voice_chunk_total);
    }
}

/* 上传状态机：每个 dsh 主循环最多入队一帧，并保留至少 1 个 TX 槽给控制帧。 */
static void voice_service(int64_t now)
{
    if (!s_voice_present || s_voice_state == DSH_VOICE_IDLE) return;
    if (!voice_is_authed()) {
        voice_reset_on_disconnect();
        return;
    }
    if (s_voice_state == DSH_VOICE_UPLOADING) {
        if (now >= s_voice_deadline_us) {
            voice_fail("语音上传超时");
            return;
        }
        if (s_tx_count >= DSH_TX_SLOTS - 1U) return;
        uint8_t cid = (uint8_t)s_active_conn;
        if (!s_voice_begin_sent) {
            cJSON *root = cJSON_CreateObject();
            if (!root) { voice_fail("内存不足"); return; }
            cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
            cJSON_AddStringToObject(root, "type", "voice_begin");
            cJSON_AddStringToObject(root, "id", s_voice_id);
            cJSON_AddStringToObject(root, "format", "wav_mulaw");
            cJSON_AddNumberToObject(root, "sampleRate",
                                    DSH_VOICE_SAMPLE_RATE);
            cJSON_AddNumberToObject(root, "channels", 1);
            cJSON_AddNumberToObject(root, "bits", 8);
            cJSON_AddNumberToObject(root, "durationMs",
                                    (double)s_voice_duration_ms);
            cJSON_AddNumberToObject(root, "bytes",
                                    (double)s_voice_wav_bytes);
            cJSON_AddNumberToObject(root, "chunks",
                                    (double)s_voice_chunk_total);
            if (!dsh_send_json(cid, root, false)) return;
            s_voice_begin_sent = true;
            return;
        }
        if (s_voice_chunk_seq < s_voice_chunk_total) {
            uint32_t off = s_voice_chunk_seq * DSH_VOICE_CHUNK_RAW;
            uint32_t n = s_voice_wav_bytes - off;
            if (n > DSH_VOICE_CHUNK_RAW) n = DSH_VOICE_CHUNK_RAW;
            voice_base64_encode(s_voice_wav + off, n, s_voice_b64);
            cJSON *root = cJSON_CreateObject();
            if (!root) { voice_fail("内存不足"); return; }
            cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
            cJSON_AddStringToObject(root, "type", "voice_chunk");
            cJSON_AddStringToObject(root, "id", s_voice_id);
            cJSON_AddNumberToObject(root, "seq", (double)s_voice_chunk_seq);
            cJSON_AddStringToObject(root, "data", s_voice_b64);
            if (!dsh_send_json(cid, root, false)) return;
            s_voice_chunk_seq++;
            return;
        }
        if (!s_voice_end_sent) {
            cJSON *root = cJSON_CreateObject();
            if (!root) { voice_fail("内存不足"); return; }
            cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
            cJSON_AddStringToObject(root, "type", "voice_end");
            cJSON_AddStringToObject(root, "id", s_voice_id);
            cJSON_AddNumberToObject(root, "chunks",
                                    (double)s_voice_chunk_total);
            cJSON_AddNumberToObject(root, "bytes",
                                    (double)s_voice_wav_bytes);
            if (!dsh_send_json(cid, root, false)) return;
            s_voice_end_sent = true;
            s_voice_state = DSH_VOICE_WAIT_RESULT;
            s_voice_deadline_us = now + DSH_VOICE_ASR_TIMEOUT_US;
        }
        return;
    }
    if (s_voice_state == DSH_VOICE_WAIT_RESULT &&
        now >= s_voice_deadline_us) {
        voice_fail("识别超时");
        return;
    }
    if (s_voice_state == DSH_VOICE_SENDING_PROMPT &&
        now >= s_voice_deadline_us) {
        s_voice_state = DSH_VOICE_IDLE;
        voice_ui_set_result(false, "发送超时");
    }
}

static void handle_voice_result(const cJSON *root)
{
    if (!root) return;
    char id[DSH_VOICE_ID_MAX + 1];
    if (!json_get_string(root, "id", id, sizeof(id), DSH_VOICE_ID_MAX, true) ||
        !id[0])
        return;
    if (s_voice_state != DSH_VOICE_WAIT_RESULT ||
        strcmp(id, s_voice_id) != 0)
        return;
    bool ok = false;
    if (!json_get_bool(root, "ok", &ok)) return;
    char code[32] = "";
    char message[DSH_VOICE_STATUS_MAX] = "";
    (void)json_get_string(root, "code", code, sizeof(code),
                          sizeof(code) - 1, false);
    (void)json_get_string(root, "message", message, sizeof(message),
                          sizeof(message) - 1, false);
    s_voice_state = DSH_VOICE_IDLE;
    if (!ok) {
        const char *err = message[0] ? message
                                     : (code[0] ? code : "识别失败");
        voice_ui_set_busy(false);
        voice_ui_set_status(err, true);
        return;
    }
    const cJSON *txt = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!cJSON_IsString(txt) || !txt->valuestring) {
        voice_ui_set_busy(false);
        voice_ui_set_status("识别结果为空", true);
        return;
    }
    size_t len = strlen(txt->valuestring);
    if (len == 0 || len > DSH_VOICE_TEXT_MAX ||
        !utf8_valid(txt->valuestring, len)) {
        voice_ui_set_busy(false);
        voice_ui_set_status(len == 0 ? "识别结果为空" : "识别文本无效", true);
        return;
    }
    voice_ui_set_busy(false);
    voice_ui_set_status(NULL, false);
    voice_ui_set_text(txt->valuestring);
    ESP_LOGI(TAG, "DSH voice result received (%u bytes)", (unsigned)len);
}

static void handle_prompt_result(const cJSON *root)
{
    if (!root) return;
    char id[DSH_VOICE_ID_MAX + 1];
    if (!json_get_string(root, "id", id, sizeof(id), DSH_VOICE_ID_MAX, true) ||
        !id[0])
        return;
    if (s_voice_state != DSH_VOICE_SENDING_PROMPT ||
        strcmp(id, s_prompt_id) != 0)
        return;
    bool ok = false;
    if (!json_get_bool(root, "ok", &ok)) return;
    char code[32] = "";
    char message[DSH_VOICE_STATUS_MAX] = "";
    (void)json_get_string(root, "code", code, sizeof(code),
                          sizeof(code) - 1, false);
    (void)json_get_string(root, "message", message, sizeof(message),
                          sizeof(message) - 1, false);
    s_voice_state = DSH_VOICE_IDLE;
    if (ok) {
        voice_ui_set_result(true, NULL);
    } else {
        const char *err = message[0] ? message
                                     : (code[0] ? code : "发送失败");
        voice_ui_set_result(false, err);
    }
}

static void voice_handle_prompt_text(const char *text)
{
    if (!text || !text[0]) return;
    if (!voice_is_authed()) {
        voice_ui_set_result(false, "未连接电脑");
        return;
    }
    if (s_voice_state != DSH_VOICE_IDLE) {
        voice_ui_set_result(false, "语音处理中，请稍候");
        return;
    }
    if (s_model && s_model->running) {
        voice_ui_set_result(false, "任务运行中");
        return;
    }
    size_t len = strnlen(text, DSH_VOICE_TEXT_MAX + 1);
    if (len == 0 || len > DSH_VOICE_TEXT_MAX) {
        voice_ui_set_result(false, "文本过长");
        return;
    }
    ++s_prompt_counter;
    if (!s_prompt_counter) s_prompt_counter = 1;
    snprintf(s_prompt_id, sizeof(s_prompt_id), "prompt-%lu",
             (unsigned long)s_prompt_counter);
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        voice_ui_set_result(false, "内存不足");
        return;
    }
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "prompt");
    cJSON_AddStringToObject(root, "id", s_prompt_id);
    cJSON_AddStringToObject(root, "text", text);
    if (!dsh_send_json((uint8_t)s_active_conn, root, false)) {
        voice_ui_set_result(false, "发送失败");
        return;
    }
    s_voice_state = DSH_VOICE_SENDING_PROMPT;
    s_voice_deadline_us = now_us() + DSH_VOICE_PROMPT_TIMEOUT_US;
    ESP_LOGI(TAG, "DSH voice prompt sent (%s, %u bytes)",
             s_prompt_id, (unsigned)len);
}

static void drain_prompt_msgs(void)
{
    if (!s_prompt_q) return;
    while (xQueueReceive(s_prompt_q, &s_prompt_rx, 0) == pdTRUE)
        voice_handle_prompt_text(s_prompt_rx.text);
    if (atomic_exchange(&s_prompt_drop, false))
        voice_ui_set_result(false, "发送繁忙，请重试");
}

static esp_err_t voice_runtime_init(void)
{
    if (!s_voice_present || s_voice_task) return ESP_OK;
    s_voice_wav = heap_caps_malloc(DSH_VOICE_WAV_HEADER + DSH_VOICE_MAX_BYTES,
                                   DSH_PSRAM_CAPS);
    s_voice_b64 = heap_caps_malloc(DSH_VOICE_B64_MAX, DSH_PSRAM_CAPS);
    s_voice_cmd_q = xQueueCreate(1, sizeof(uint8_t));
    s_voice_evt_q = xQueueCreate(2, sizeof(dsh_voice_evt_t));
    s_prompt_q = xQueueCreate(1, sizeof(dsh_prompt_msg_t));
    if (!s_voice_wav || !s_voice_b64 || !s_voice_cmd_q ||
        !s_voice_evt_q || !s_prompt_q) {
        ESP_LOGW(TAG, "Voice runtime allocation failed");
        goto fail;
    }
    atomic_init(&s_voice_stop_req, false);
    atomic_init(&s_voice_cancel_req, false);
    atomic_init(&s_prompt_drop, false);
    if (worker_task_create(voice_capture_task, "dsh_voice",
                           DSH_VOICE_WORKER_STACK, NULL,
                           DSH_VOICE_WORKER_PRIO, &s_voice_task,
                           tskNO_AFFINITY) != pdPASS) {
        worker_task_log_create_failure(TAG, "DSH voice");
        s_voice_task = NULL;
        goto fail;
    }
    ESP_LOGI(TAG, "DSH voice capture ready (PDM mic, max %u ms)",
             (unsigned)DSH_VOICE_MAX_MS);
    return ESP_OK;
fail:
    if (s_voice_cmd_q) { vQueueDelete(s_voice_cmd_q); s_voice_cmd_q = NULL; }
    if (s_voice_evt_q) { vQueueDelete(s_voice_evt_q); s_voice_evt_q = NULL; }
    if (s_prompt_q) { vQueueDelete(s_prompt_q); s_prompt_q = NULL; }
    if (s_voice_wav) { heap_caps_free(s_voice_wav); s_voice_wav = NULL; }
    if (s_voice_b64) { heap_caps_free(s_voice_b64); s_voice_b64 = NULL; }
    return ESP_ERR_NO_MEM;
}

/* 在成功握手结果中声明设备支持的可选协议能力。 */
static void add_device_features(cJSON *root)
{
    if (!root) return;
    cJSON *features = cJSON_CreateArray();
    if (!features) return;
    cJSON *item = cJSON_CreateString("user-question-options");
    if (!item) {
        cJSON_Delete(features);
        return;
    }
    cJSON_AddItemToArray(features, item);
    if (s_voice_present) {
        item = cJSON_CreateString("voice-input");
        if (item) cJSON_AddItemToArray(features, item);
    }
    cJSON_AddItemToObject(root, "features", features);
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
        add_device_features(root);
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
    if (ok) add_device_features(root);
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

static bool view_binding_turn_match(const cJSON *root)
{
    if (!s_model) return false;
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(root, "binding");
    if (s_model->has_binding) {
        if (!b || !cJSON_IsString(b) || !b->valuestring) return false;
        if (strcmp(b->valuestring, s_model->binding) != 0) return false;
    } else {
        if (b && !cJSON_IsNull(b)) return false;
    }
    bool has_turn = false;
    int64_t turn = 0;
    if (!json_get_turn_value(root, "turn", false, &has_turn, &turn) ||
        !has_turn)
        return false;
    if (!s_model->has_turn || turn != s_model->turn) return false;
    return true;
}

static bool json_changed_contains(const cJSON *arr, int32_t page)
{
    if (!arr || !cJSON_IsArray(arr)) return false;
    const cJSON *el = NULL;
    cJSON_ArrayForEach(el, arr) {
        if (!cJSON_IsNumber(el)) continue;
        double d = el->valuedouble;
        if (d >= 0.0 && d <= 2147483647.0 && (int32_t)d == page &&
            (double)(int32_t)d == d)
            return true;
    }
    return false;
}

/* 向电脑发送 page_request；binding/turn 来自最近一次 reset。 */
static bool page_send_request_json(int32_t page)
{
    if (!s_model || s_active_conn < 0 ||
        !conn_is_active((uint8_t)s_active_conn))
        return false;
    if (!s_model->has_binding || !s_model->has_turn) return false;
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "page_request");
    cJSON_AddStringToObject(root, "binding", s_model->binding);
    cJSON_AddNumberToObject(root, "turn", (double)s_model->turn);
    cJSON_AddNumberToObject(root, "page", page);
    bool ok = dsh_send_json((uint8_t)s_active_conn, root, false);
    if (!ok) ESP_LOGW(TAG, "DSH page_request %d enqueue failed", (int)page);
    return ok;
}

/* 选择一个槽位并发出页面请求：缓存满时优先保留与目标页相邻的页，淘汰
 * 远处页；目标页与所有缓存页都不相邻时先清空，避免缓存/显示不连续页。 */
static bool page_prepare_and_start(int32_t page, int64_t now)
{
    if (!s_model || s_page_tx_active) return false;
    if (page < 0 || (uint32_t)page >= s_model->page_count) return false;
    if (page_is_cached(page)) return false;
    if (!s_model->has_binding || !s_model->has_turn) return false;

    /* 先入队 page_request；入队失败时不淘汰当前可显示页面，稍后重试。 */
    if (!page_send_request_json(page)) {
        s_retry_page = page;
        s_retry_at_us = now + DSH_PAGE_RETRY_US;
        return false;
    }

    int keep_slot = -1;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        dsh_page_slot_t *slot = &s_model->pages[i];
        if (slot->state == DSH_SLOT_COMPLETE &&
            (slot->page_index == page - 1 || slot->page_index == page + 1)) {
            if (keep_slot < 0) keep_slot = (int)i;
        }
    }
    bool evicted = false;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        dsh_page_slot_t *slot = &s_model->pages[i];
        if (slot->state == DSH_SLOT_COMPLETE && (int)i != keep_slot) {
            page_slot_clear(slot);
            evicted = true;
        } else if (slot->state == DSH_SLOT_RECEIVING) {
            page_slot_clear(slot);
            evicted = true;
        }
    }
    int free_slot = -1;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        if (s_model->pages[i].state == DSH_SLOT_FREE) {
            free_slot = (int)i;
            break;
        }
    }
    if (free_slot < 0) return false;
    if (evicted) {
        s_ui_pages_dirty = true;
        s_ui_dirty = true;
    }

    dsh_page_slot_t *slot = &s_model->pages[free_slot];
    page_slot_clear(slot);
    slot->state = DSH_SLOT_RECEIVING;
    slot->page_index = page;
    slot->revision = 0;
    s_page_tx_active = true;
    s_tx_page = page;
    s_tx_slot = free_slot;
    s_tx_started = false;
    s_tx_discard = false;
    s_tx_started_us = now;
    ESP_LOGI(TAG, "DSH page_request %d (%s)", (int)page,
             s_following_latest ? "follow" : "history");
    return true;
}

/* 仅允许一个页面传输在途；pending/retry 在服务循环中串行发出。 */
static void service_pages(int64_t now)
{
    if (!s_model) return;
    if (s_active_conn < 0 || !conn_is_active((uint8_t)s_active_conn)) return;
    if (!s_model->has_binding || !s_model->has_turn) return;

    if (s_page_tx_active) {
        if (s_tx_started_us && now - s_tx_started_us > DSH_PAGE_TX_TIMEOUT_US) {
            ESP_LOGW(TAG, "DSH page %d transfer timeout", (int)s_tx_page);
            int32_t failed = s_tx_page;
            page_cancel_transfer(true);
            if (failed >= 0 && (uint32_t)failed < s_model->page_count &&
                !page_is_cached(failed)) {
                s_retry_page = failed;
                s_retry_at_us = now + DSH_PAGE_RETRY_US;
            }
        }
        return;
    }
    if (s_retry_page >= 0 && now >= s_retry_at_us) {
        int32_t page = s_retry_page;
        s_retry_page = -1;
        if ((uint32_t)page < s_model->page_count && !page_is_cached(page))
            s_pending_page = page;
    }
    if (s_pending_page >= 0) {
        int32_t page = s_pending_page;
        s_pending_page = -1;
        if ((uint32_t)page < s_model->page_count && !page_is_cached(page)) {
            (void)page_prepare_and_start(page, now);
        }
    }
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
    bool question_active = false;
    dsh_approval_data_t *approval = NULL;
    dsh_approval_data_t *tmp_ap = NULL;
    bool has_turn = false;
    int64_t turn = 0;
    uint32_t page_count = 0;
    int32_t latest_page = -1;

    if (!json_get_turn_value(root, "turn", true, &has_turn, &turn)) {
        (void)send_error_json(conn_id, "invalid_message", "invalid turn", false);
        return;
    }
    if (!json_get_page_meta(root, &page_count, &latest_page)) {
        (void)send_error_json(conn_id, "invalid_message",
                              "invalid pageCount/latestPage", false);
        return;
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
    if (!has_session && page_count != 0U) {
        (void)send_error_json(conn_id, "invalid_message",
                              "session null requires pageCount 0", false);
        return;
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

    const cJSON *qo = cJSON_GetObjectItemCaseSensitive(root, "question");
    if (qo && !cJSON_IsNull(qo)) {
        if (!s_question_scratch ||
            !parse_question_obj(qo, s_question_scratch)) {
            (void)send_error_json(conn_id, "invalid_message",
                                  "invalid question", false);
            return;
        }
        question_active = true;
    }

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
    if (approval_active && question_active) {
        if (tmp_ap) psram_free(tmp_ap);
        (void)send_error_json(conn_id, "invalid_message",
                              "approval and question cannot both be active",
                              false);
        return;
    }

    /* reset 是当前轮的完整重建：清空两页缓存、正在接收的页、旧审批与
     * 所有页面队列状态，再应用新的元数据；内容必须随后用 page_request 拉取。 */
    dsh_clear_model();
    s_model->has_session = has_session;
    if (has_session) memcpy(s_model->title, title, strlen(title) + 1);
    s_model->has_binding = has_binding;
    if (has_binding) memcpy(s_model->binding, binding, strlen(binding) + 1);
    s_model->running = running;
    s_model->has_turn = has_turn;
    s_model->turn = turn;
    s_model->page_count = page_count;
    s_model->latest_page = latest_page;
    s_model->approval_active = approval_active;
    s_model->approval_decision_sent = false;
    if (approval_active && approval) {
        memcpy(&s_model->approval, approval, sizeof(*approval));
    }
    if (tmp_ap) psram_free(tmp_ap);
    if (question_active && s_question_scratch) {
        memcpy(&s_model->question, s_question_scratch,
               sizeof(s_model->question));
        s_model->question.active = true;
        s_model->question.answer_pending = false;
    }
    /* 同一 binding/turn 的重连/reset 保留之前的计时；新轮次 running 从 0
     * 开始（用户消息发出），新空闲视图清除旧计时。 */
    int64_t timer_now = now_us();
    bool same_view = s_timer_valid && s_timer_has_view &&
                     s_model->has_binding && s_model->has_turn &&
                     s_timer_turn == s_model->turn &&
                     strcmp(s_timer_binding, s_model->binding) == 0;
    if (running) {
        if (!(same_view && s_timer_running)) timer_start(timer_now);
    } else if (same_view) {
        timer_stop(timer_now);
    } else {
        timer_clear();
    }
    s_question_model_rev++;
    s_stop_pending = false;
    s_stop_ack_until_us = 0;
    dsh_conn_t *c = conn_by_id(conn_id);
    if (c) c->last_rx_us = now_us();
    s_ui_reset_pending = true;
    s_ui_view_dirty = true;
    s_ui_pages_dirty = true;
    s_ui_hint_dirty = true;
    s_ui_dirty = true;
    if (page_count > 0U && latest_page >= 0)
        s_pending_page = latest_page;
    ESP_LOGI(TAG, "DSH reset turn=%lld (has=%d) pages=%u latest=%d",
             (long long)turn, has_turn ? 1 : 0, (unsigned)page_count,
             (int)latest_page);
}

/* 把 upsert_step 应用到已缓存页面：先按 id 查找并保持原位置；未找到则
 * 追加到 step.page 页面末尾；step.page 未缓存时忽略。 */
static void page_apply_step_update(const dsh_parsed_step_t *ps, int64_t now)
{
    if (!s_model || !ps) return;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        dsh_page_slot_t *slot = &s_model->pages[i];
        if (slot->state != DSH_SLOT_COMPLETE) continue;
        for (uint16_t j = 0; j < slot->item_count; ++j) {
            dsh_page_item_t *it = &slot->items[j];
            if (it->kind != DSH_PITEM_STEP ||
                strcmp(it->id, ps->id) != 0)
                continue;
            size_t old_d = strlen(it->detail);
            size_t new_d = strlen(ps->detail);
            if (slot->text_bytes - old_d + new_d > DSH_PAGE_MAX_TEXT) {
                ESP_LOGW(TAG, "DSH step update detail exceeds page text limit");
                return;
            }
            slot->text_bytes = (uint32_t)(slot->text_bytes - old_d + new_d);
            memcpy(it->label, ps->label, strlen(ps->label) + 1);
            memcpy(it->detail, ps->detail, strlen(ps->detail) + 1);
            it->role_or_state = ps->state;
            it->duration_ms = ps->duration_ms;
            it->has_diff = ps->has_diff;
            it->diff_added = ps->diff_added;
            it->diff_removed = ps->diff_removed;
            if (ps->state == DSH_STEP_RUNNING)
                it->anchor_us = now - (int64_t)ps->duration_ms * 1000LL;
            else
                it->anchor_us = 0;
            it->ui_dirty = true;
            s_ui_dirty = true;
            return;
        }
    }

    dsh_page_slot_t *slot = NULL;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        if (s_model->pages[i].state == DSH_SLOT_COMPLETE &&
            s_model->pages[i].page_index == ps->page) {
            slot = &s_model->pages[i];
            break;
        }
    }
    if (!slot) return; /* 页面未缓存：请求该页时会得到当前完整快照 */
    size_t dlen = strlen(ps->detail);
    if (slot->item_count >= DSH_PAGE_MAX_ITEMS ||
        slot->step_count >= DSH_PAGE_MAX_STEPS ||
        slot->text_bytes + dlen > DSH_PAGE_MAX_TEXT) {
        ESP_LOGW(TAG, "DSH step append rejected on page %d (limits)",
                 (int)slot->page_index);
        return;
    }
    dsh_page_item_t *it = &slot->items[slot->item_count++];
    memset(it, 0, sizeof(*it));
    it->kind = DSH_PITEM_STEP;
    it->role_or_state = ps->state;
    it->has_diff = ps->has_diff;
    it->diff_added = ps->diff_added;
    it->diff_removed = ps->diff_removed;
    it->page = ps->page;
    it->duration_ms = ps->duration_ms;
    if (ps->state == DSH_STEP_RUNNING)
        it->anchor_us = now - (int64_t)ps->duration_ms * 1000LL;
    memcpy(it->id, ps->id, strlen(ps->id) + 1);
    memcpy(it->label, ps->label, strlen(ps->label) + 1);
    memcpy(it->detail, ps->detail, strlen(ps->detail) + 1);
    it->ui_dirty = true;
    slot->step_count++;
    slot->text_bytes += (uint32_t)dlen;
    s_ui_dirty = true;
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
            const cJSON *step_obj = cJSON_GetObjectItemCaseSensitive(op, "step");
            dsh_parsed_step_t ps;
            if (!parse_step_obj(step_obj, &ps)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid step", false);
                return;
            }
            page_apply_step_update(&ps, now_us());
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
            bool was_running = s_model->running;
            bool new_running = strcmp(state, "running") == 0;
            s_model->running = new_running;
            if (!new_running) {
                s_stop_pending = false;
                s_stop_ack_until_us = 0;
            }
            if (new_running != was_running) {
                int64_t state_now = now_us();
                if (new_running) {
                    /* 空闲→运行：若此前无 reset 计时，则以本轮为起点开始。 */
                    timer_start(state_now);
                } else {
                    /* 任务运行结束：冻结本轮计时，并播放与闹钟相同的
                     * “两短一长”一轮震动（非阻塞投递）。 */
                    timer_stop(state_now);
                    (void)haptic_start_alarm_rounds(1U);
                }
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
            /* 审批与设备问答共用提示队列：打开审批时关闭旧问答。 */
            if (s_model->question.active) {
                s_model->question.active = false;
                s_model->question.answer_pending = false;
                s_question_model_rev++;
            }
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
        } else if (strcmp(name, "open_question") == 0) {
            const cJSON *qo = cJSON_GetObjectItemCaseSensitive(op, "question");
            if (!s_question_scratch ||
                !parse_question_obj(qo, s_question_scratch)) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid question", false);
                return;
            }
            memcpy(&s_model->question, s_question_scratch,
                   sizeof(s_model->question));
            s_model->question.active = true;
            s_model->question.answer_pending = false;
            /* 与审批共用提示队列：打开问答时关闭旧审批。 */
            s_model->approval_active = false;
            s_model->approval_decision_sent = false;
            s_question_model_rev++;
        } else if (strcmp(name, "close_question") == 0) {
            char id[DSH_STEP_ID_MAX + 1];
            if (!json_get_string(op, "id", id, sizeof(id),
                                 DSH_STEP_ID_MAX, true) || !id[0]) {
                (void)send_error_json(conn_id, "invalid_message",
                                      "invalid question id", false);
                return;
            }
            if (s_model->question.active &&
                strcmp(id, s_model->question.id) == 0) {
                s_model->question.active = false;
                s_model->question.answer_pending = false;
                s_question_model_rev++;
            }
        } else {
            /* remove_step/set_omitted_steps/upsert_item 等旧 op 按未知忽略。 */
        }
    }
    dsh_conn_t *c = conn_by_id(conn_id);
    if (c) c->last_rx_us = now_us();
    s_ui_dirty = true;
}

/* view_meta：更新页数/最新页，作废 changedPages 中的缓存页，并根据用户
 * 是否跟随最新页决定请求最新页还是只显示“有新内容”。 */
static void handle_view_meta(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!view_binding_turn_match(root)) {
        ESP_LOGD(TAG, "DSH view_meta stale binding/turn ignored");
        return;
    }
    uint32_t new_pc = 0;
    int32_t new_latest = -1;
    if (!json_get_page_meta(root, &new_pc, &new_latest)) {
        ESP_LOGW(TAG, "DSH view_meta invalid page meta ignored");
        return;
    }
    const cJSON *changed = cJSON_GetObjectItemCaseSensitive(root, "changedPages");
    if (changed && !cJSON_IsNull(changed) && !cJSON_IsArray(changed)) {
        ESP_LOGW(TAG, "DSH view_meta changedPages not array ignored");
        return;
    }
    if (!changed || cJSON_IsNull(changed)) changed = NULL;
    bool has_changed = changed && cJSON_GetArraySize(changed) > 0;

    uint32_t old_pc = s_model->page_count;
    int32_t old_latest = s_model->latest_page;
    s_model->page_count = new_pc;
    s_model->latest_page = new_latest;
    s_ui_view_dirty = true;
    s_ui_dirty = true;

    bool invalidated_cached = false;
    bool invalidated_latest = false;
    int32_t first_invalidated = -1;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        dsh_page_slot_t *slot = &s_model->pages[i];
        if (slot->state != DSH_SLOT_COMPLETE) continue;
        bool out = (uint32_t)slot->page_index >= new_pc;
        bool ch = changed && json_changed_contains(changed, slot->page_index);
        if (out || ch) {
            if (slot->page_index == new_latest) invalidated_latest = true;
            if (first_invalidated < 0)
                first_invalidated = slot->page_index;
            page_slot_clear(slot);
            invalidated_cached = true;
        }
    }
    if (s_page_tx_active) {
        bool out = (uint32_t)s_tx_page >= new_pc;
        bool ch = changed && json_changed_contains(changed, s_tx_page);
        if (out || ch) {
            ESP_LOGI(TAG, "DSH cancel page %d transfer (changed/invalid)",
                     (int)s_tx_page);
            page_cancel_transfer(true);
        }
    }
    if (invalidated_cached) {
        s_ui_pages_dirty = true;
        s_ui_dirty = true;
    }
    if (s_pending_page >= 0 && (uint32_t)s_pending_page >= new_pc)
        s_pending_page = -1;
    if (s_retry_page >= 0 && (uint32_t)s_retry_page >= new_pc) {
        s_retry_page = -1;
        s_retry_at_us = 0;
    }

    bool latest_changed = (new_latest != old_latest);
    if (s_following_latest) {
        if (s_newest_indicator) {
            s_newest_indicator = false;
            s_ui_hint_dirty = true;
            s_ui_dirty = true;
        }
        if (new_pc > 0U && new_latest >= 0) {
            bool latest_cached = page_is_cached(new_latest);
            bool latest_inflight = s_page_tx_active &&
                                   s_tx_page == new_latest;
            if (!latest_cached && !latest_inflight &&
                (latest_changed || invalidated_latest || new_pc != old_pc)) {
                s_pending_page = new_latest;
            }
        }
    } else {
        if (has_changed || latest_changed) {
            if (!s_newest_indicator) {
                s_newest_indicator = true;
                s_ui_hint_dirty = true;
                s_ui_dirty = true;
            }
        }
        if (first_invalidated >= 0 && s_pending_page < 0) {
            if ((uint32_t)first_invalidated < new_pc &&
                !page_is_cached(first_invalidated))
                s_pending_page = first_invalidated;
        }
    }
    ESP_LOGI(TAG, "DSH view_meta pages=%u latest=%d changed=%d follow=%d",
             (unsigned)new_pc, (int)new_latest, has_changed ? 1 : 0,
             s_following_latest ? 1 : 0);
}

static void handle_page_begin(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!view_binding_turn_match(root)) return;
    uint32_t page = 0;
    if (!json_get_nonneg_u32(root, "page", &page) ||
        page > 2147483647U)
        return;
    if (!s_page_tx_active || !s_model || s_tx_slot < 0 ||
        (int32_t)page != s_tx_page)
        return;
    uint32_t pc = 0;
    int32_t lp = -1;
    if (!json_get_page_meta(root, &pc, &lp)) {
        ESP_LOGW(TAG, "DSH page_begin invalid pageCount/latestPage");
        s_tx_discard = true;
        return;
    }
    if (pc != s_model->page_count || lp != s_model->latest_page ||
        page >= pc) {
        ESP_LOGW(TAG, "DSH page_begin meta mismatch (got %u/%d want %u/%d)",
                 (unsigned)pc, (int)lp, (unsigned)s_model->page_count,
                 (int)s_model->latest_page);
        s_tx_discard = true;
        return;
    }
    dsh_page_slot_t *slot = &s_model->pages[s_tx_slot];
    if (slot->state != DSH_SLOT_RECEIVING ||
        slot->page_index != (int32_t)page) {
        s_tx_discard = true;
        return;
    }
    slot->item_count = 0;
    slot->step_count = 0;
    slot->text_bytes = 0;
    slot->pool_len = 0;
    slot->pool[0] = '\0';
    s_tx_started = true;
    s_tx_discard = false;
}

static void handle_page_items(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!view_binding_turn_match(root)) return;
    uint32_t page = 0;
    if (!json_get_nonneg_u32(root, "page", &page) ||
        page > 2147483647U)
        return;
    if (!s_page_tx_active || !s_model || s_tx_slot < 0 ||
        !s_tx_started || s_tx_discard || (int32_t)page != s_tx_page)
        return;
    dsh_page_slot_t *slot = &s_model->pages[s_tx_slot];
    if (slot->state != DSH_SLOT_RECEIVING ||
        slot->page_index != (int32_t)page) {
        s_tx_discard = true;
        return;
    }
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (!items || !cJSON_IsArray(items)) {
        ESP_LOGW(TAG, "DSH page_items items not array; discard page %d",
                 (int)page);
        s_tx_discard = true;
        return;
    }
    const cJSON *el = NULL;
    cJSON_ArrayForEach(el, items) {
        if (!cJSON_IsObject(el)) {
            s_tx_discard = true;
            return;
        }
        char kind[16];
        if (!json_get_string(el, "kind", kind, sizeof(kind),
                             sizeof(kind) - 1, true)) {
            s_tx_discard = true;
            return;
        }
        if (strcmp(kind, "text") == 0) {
            char role_s[16];
            if (!json_get_string(el, "role", role_s, sizeof(role_s),
                                 sizeof(role_s) - 1, true)) {
                s_tx_discard = true;
                return;
            }
            uint8_t role = 0;
            if (strcmp(role_s, "user") == 0) role = DSH_TEXT_USER;
            else if (strcmp(role_s, "answer") == 0) role = DSH_TEXT_ANSWER;
            else {
                s_tx_discard = true;
                return;
            }
            const cJSON *txt = cJSON_GetObjectItemCaseSensitive(el, "text");
            if (!txt || !cJSON_IsString(txt) || !txt->valuestring) {
                s_tx_discard = true;
                return;
            }
            size_t tlen = strlen(txt->valuestring);
            if (tlen > DSH_TEXT_ITEM_MAX ||
                slot->text_bytes + tlen > DSH_PAGE_MAX_TEXT ||
                slot->item_count >= DSH_PAGE_MAX_ITEMS ||
                !utf8_valid(txt->valuestring, tlen) ||
                slot->pool_len + tlen + 1U > sizeof(slot->pool)) {
                ESP_LOGW(TAG, "DSH page %d text item rejected (len=%u)",
                         (int)page, (unsigned)tlen);
                s_tx_discard = true;
                return;
            }
            dsh_page_item_t *it = &slot->items[slot->item_count++];
            memset(it, 0, sizeof(*it));
            it->kind = DSH_PITEM_TEXT;
            it->role_or_state = role;
            it->page = (int32_t)page;
            it->text_off = slot->pool_len;
            it->text_len = (uint16_t)tlen;
            memcpy(slot->pool + slot->pool_len, txt->valuestring, tlen);
            slot->pool[slot->pool_len + tlen] = '\0';
            slot->pool_len = (uint16_t)(slot->pool_len + tlen + 1U);
            slot->text_bytes += (uint32_t)tlen;
        } else if (strcmp(kind, "step") == 0) {
            dsh_parsed_step_t ps;
            if (!parse_step_obj(el, &ps) || ps.page != (int32_t)page) {
                ESP_LOGW(TAG, "DSH page %d invalid step item", (int)page);
                s_tx_discard = true;
                return;
            }
            size_t dlen = strlen(ps.detail);
            if (slot->item_count >= DSH_PAGE_MAX_ITEMS ||
                slot->step_count >= DSH_PAGE_MAX_STEPS ||
                slot->text_bytes + dlen > DSH_PAGE_MAX_TEXT) {
                ESP_LOGW(TAG, "DSH page %d step item rejected (limits)",
                         (int)page);
                s_tx_discard = true;
                return;
            }
            dsh_page_item_t *it = &slot->items[slot->item_count++];
            memset(it, 0, sizeof(*it));
            it->kind = DSH_PITEM_STEP;
            it->role_or_state = ps.state;
            it->has_diff = ps.has_diff;
            it->diff_added = ps.diff_added;
            it->diff_removed = ps.diff_removed;
            it->page = ps.page;
            it->duration_ms = ps.duration_ms;
            if (ps.state == DSH_STEP_RUNNING)
                it->anchor_us = now_us() - (int64_t)ps.duration_ms * 1000LL;
            memcpy(it->id, ps.id, strlen(ps.id) + 1);
            memcpy(it->label, ps.label, strlen(ps.label) + 1);
            memcpy(it->detail, ps.detail, strlen(ps.detail) + 1);
            slot->step_count++;
            slot->text_bytes += (uint32_t)dlen;
        } else {
            ESP_LOGW(TAG, "DSH page %d unknown item kind", (int)page);
            s_tx_discard = true;
            return;
        }
    }
}

static void handle_page_end(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!view_binding_turn_match(root)) return;
    uint32_t page = 0;
    if (!json_get_nonneg_u32(root, "page", &page) ||
        page > 2147483647U)
        return;
    if (!s_page_tx_active || !s_model || s_tx_slot < 0 ||
        (int32_t)page != s_tx_page)
        return;

    bool commit = false;
    dsh_page_slot_t *slot = NULL;
    if (s_tx_started && !s_tx_discard && s_tx_slot >= 0 &&
        s_tx_slot < (int32_t)DSH_PAGE_SLOTS) {
        slot = &s_model->pages[s_tx_slot];
        if (slot->state == DSH_SLOT_RECEIVING &&
            slot->page_index == (int32_t)page)
            commit = true;
    }
    if (commit && slot) {
        slot->state = DSH_SLOT_COMPLETE;
        uint32_t rev = ++s_page_rev_seq;
        if (rev == 0U) rev = ++s_page_rev_seq;
        slot->revision = rev;
        s_ui_pages_dirty = true;
        s_ui_dirty = true;
        ESP_LOGI(TAG,
                 "DSH page %d committed: items=%u steps=%u text=%u bytes",
                 (int)page, (unsigned)slot->item_count,
                 (unsigned)slot->step_count, (unsigned)slot->text_bytes);
    } else {
        if (s_model && s_tx_slot >= 0 &&
            s_tx_slot < (int32_t)DSH_PAGE_SLOTS)
            page_slot_clear(&s_model->pages[s_tx_slot]);
        ESP_LOGW(TAG, "DSH page %d transfer discarded", (int)page);
    }
    page_cancel_transfer(false);
    if (!commit && s_model) {
        if ((uint32_t)page < s_model->page_count &&
            !page_is_cached((int32_t)page)) {
            s_retry_page = (int32_t)page;
            s_retry_at_us = now_us() + DSH_PAGE_RETRY_US;
        }
        if (s_following_latest && s_model->page_count > 0U &&
            s_model->latest_page >= 0 &&
            !page_is_cached(s_model->latest_page)) {
            s_pending_page = s_model->latest_page;
        }
    }
}

static void handle_page_error(uint8_t conn_id, const cJSON *root)
{
    (void)conn_id;
    if (!s_model || !s_page_tx_active) return;
    if (!view_binding_turn_match(root)) return;
    char code[32] = {0};
    (void)json_get_string(root, "code", code, sizeof(code),
                          sizeof(code) - 1, false);
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "page");
    if (p && cJSON_IsNumber(p)) {
        double d = p->valuedouble;
        if (d >= 0.0 && d <= 2147483647.0 && (double)(int32_t)d == d &&
            (int32_t)d != s_tx_page)
            return;
    }
    int32_t failed = s_tx_page;
    bool retry = (strcmp(code, "send_failed") == 0 ||
                  strcmp(code, "invalid_request") == 0);
    ESP_LOGW(TAG, "DSH page_error page=%d code=%s", (int)failed,
             code[0] ? code : "(unknown)");
    page_cancel_transfer(true);
    if (retry && failed >= 0 && (uint32_t)failed < s_model->page_count &&
        !page_is_cached(failed)) {
        s_retry_page = failed;
        s_retry_at_us = now_us() + DSH_PAGE_RETRY_US;
    }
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
    if (s_model && s_model->question.active) {
        if (strcmp(code, "stale_question") == 0) {
            /* 问答已过期/关闭：移除弹窗，等待下一次 open/reset。 */
            s_model->question.active = false;
            s_model->question.answer_pending = false;
            s_question_retry_ui = false;
            s_question_model_rev++;
            s_ui_dirty = true;
        } else if (strcmp(code, "invalid_question_answer") == 0 ||
                   strcmp(code, "invalid_question") == 0) {
            /* 答案批次被拒绝但问答仍有效：允许用户在弹窗内修正重试。 */
            s_model->question.answer_pending = false;
            s_question_retry_ui = true;
            s_ui_dirty = true;
        }
    }
    ESP_LOGW(TAG, "DSH PC error: %s", code[0] ? code : "(unknown)");
}

/* 处理设备弹窗提交的完整答案批次：校验位图后发送 question_answer。 */
static void handle_question_answer_msg(const dsh_qans_msg_t *msg)
{
    if (!msg || !s_model || s_active_conn < 0 ||
        !conn_is_active((uint8_t)s_active_conn))
        return;
    dsh_question_data_t *q = &s_model->question;
    if (!q->active || q->answer_pending) return;
    if (strcmp(msg->id, q->id) != 0) return;
    if (msg->question_count != q->question_count) return;

    for (uint8_t i = 0; i < q->question_count; ++i) {
        const dsh_question_entry_t *entry = &q->questions[i];
        uint16_t mask = msg->selected_masks[i];
        uint16_t allowed = entry->option_count >= 16U
                               ? 0xFFFFU
                               : (uint16_t)((1U << entry->option_count) - 1U);
        if (mask & (uint16_t)~allowed) {
            ESP_LOGW(TAG, "DSH question answer invalid mask (q%u)", i);
            s_question_retry_ui = true;
            s_ui_dirty = true;
            return;
        }
        if (!entry->multi_select) {
            uint8_t bits = 0;
            for (uint16_t m = mask; m; m &= (uint16_t)(m - 1U)) bits++;
            if (bits > 1U) {
                ESP_LOGW(TAG, "DSH single-select answer has multiple bits");
                s_question_retry_ui = true;
                s_ui_dirty = true;
                return;
            }
        }
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *answers = root ? cJSON_CreateArray() : NULL;
    if (!root || !answers) {
        if (root) cJSON_Delete(root);
        s_question_retry_ui = true;
        s_ui_dirty = true;
        return;
    }
    cJSON_AddNumberToObject(root, "v", DSH_PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "type", "question_answer");
    cJSON_AddStringToObject(root, "id", q->id);
    for (uint8_t i = 0; i < q->question_count; ++i) {
        const dsh_question_entry_t *entry = &q->questions[i];
        cJSON *ans = cJSON_CreateObject();
        cJSON *sel = cJSON_CreateArray();
        if (!ans || !sel) {
            if (ans) cJSON_Delete(ans);
            if (sel) cJSON_Delete(sel);
            cJSON_Delete(root);
            s_question_retry_ui = true;
            s_ui_dirty = true;
            return;
        }
        cJSON_AddStringToObject(ans, "id", entry->id);
        uint16_t mask = msg->selected_masks[i];
        for (uint8_t oi = 0; oi < entry->option_count; ++oi) {
            if (!(mask & (uint16_t)(1U << oi))) continue;
            const char *label = q_pool_str(q, entry->options[oi].label_off);
            if (label) cJSON_AddItemToArray(sel, cJSON_CreateString(label));
        }
        cJSON_AddItemToObject(ans, "selected", sel);
        cJSON_AddItemToArray(answers, ans);
    }
    cJSON_AddItemToObject(root, "answers", answers);
    bool sent = dsh_send_json((uint8_t)s_active_conn, root, false);
    if (sent) {
        q->answer_pending = true;
        ESP_LOGI(TAG, "DSH question_answer sent (questions=%u)",
                 (unsigned)q->question_count);
    } else {
        ESP_LOGW(TAG, "DSH question_answer send failed");
        q->answer_pending = false;
        s_question_retry_ui = true;
        s_ui_dirty = true;
    }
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
                              "protocol version must be 5", true);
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
    } else if (strcmp(type, "view_meta") == 0) {
        handle_view_meta(conn_id, root);
    } else if (strcmp(type, "page_begin") == 0) {
        handle_page_begin(conn_id, root);
    } else if (strcmp(type, "page_items") == 0) {
        handle_page_items(conn_id, root);
    } else if (strcmp(type, "page_end") == 0) {
        handle_page_end(conn_id, root);
    } else if (strcmp(type, "page_error") == 0) {
        handle_page_error(conn_id, root);
    } else if (strcmp(type, "final_answer_begin") == 0 ||
               strcmp(type, "final_answer_chunk") == 0 ||
               strcmp(type, "final_answer_end") == 0) {
        /* v4 遗留消息：v5 不再使用，静默忽略。 */
    } else if (strcmp(type, "error") == 0) {
        handle_pc_error_msg(root);
    } else if (strcmp(type, "ack") == 0) {
        handle_ack_msg(conn_id, root);
    } else if (strcmp(type, "voice_result") == 0) {
        handle_voice_result(root);
    } else if (strcmp(type, "prompt_result") == 0) {
        handle_prompt_result(root);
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
    if (action == UI_DSH_ACTION_VOICE_START ||
        action == UI_DSH_ACTION_VOICE_STOP ||
        action == UI_DSH_ACTION_VOICE_CANCEL) {
        voice_handle_action((ui_dsh_action_t)action);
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

static unsigned collect_cached_slots(int out[DSH_PAGE_SLOTS])
{
    unsigned n = 0;
    if (!s_model) return 0;
    for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
        if (s_model->pages[i].state == DSH_SLOT_COMPLETE)
            out[n++] = (int)i;
    }
    if (n == 2U) {
        if (s_model->pages[out[0]].page_index >
            s_model->pages[out[1]].page_index) {
            int tmp = out[0];
            out[0] = out[1];
            out[1] = tmp;
        }
    }
    return n;
}

static void compute_ui(char *title, size_t title_size, char *status,
                       size_t status_size, bool *stop_enabled,
                       bool *stop_visible)
{
    snprintf(title, title_size, "%s", "未连接");
    snprintf(status, status_size, "%s", "等待连接");
    *stop_enabled = false;
    *stop_visible = false;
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
        int slot_idx[DSH_PAGE_SLOTS];
        unsigned n = collect_cached_slots(slot_idx);
        for (unsigned k = n; k > 0U && !task; --k) {
            dsh_page_slot_t *slot = &s_model->pages[slot_idx[k - 1U]];
            for (int j = (int)slot->item_count - 1; j >= 0; --j) {
                const dsh_page_item_t *it = &slot->items[j];
                if (it->kind == DSH_PITEM_STEP &&
                    it->role_or_state == DSH_STEP_RUNNING &&
                    it->label[0]) {
                    task = it->label;
                    break;
                }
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
    /* 停止键只在非空闲（runState=running）时出现；空闲/离线滑出隐藏。 */
    *stop_visible = s_model->running;
}

/* 将后端问答对象映射成 UI 视图（指针指向模型固定文本池，仅在锁内调用）。 */
static bool fill_question_views(const dsh_question_data_t *q, size_t *out_count)
{
    if (!q || !s_ui_q_views || !s_ui_q_options || !out_count) return false;
    size_t qn = q->question_count;
    if (qn == 0U) return false;
    if (qn > DSH_Q_MAX_QUESTIONS) qn = DSH_Q_MAX_QUESTIONS;
    size_t opt_pos = 0;
    const size_t max_opts = (size_t)DSH_Q_MAX_QUESTIONS * DSH_Q_MAX_OPTIONS;
    for (size_t i = 0; i < qn; ++i) {
        const dsh_question_entry_t *entry = &q->questions[i];
        uint8_t oc = entry->option_count;
        if (oc > DSH_Q_MAX_OPTIONS) oc = DSH_Q_MAX_OPTIONS;
        if (opt_pos + oc > max_opts) return false;
        ui_dsh_question_t *qv = &s_ui_q_views[i];
        qv->header = q_pool_str(q, entry->header_off);
        const char *text = q_pool_str(q, entry->text_off);
        qv->question = text ? text : "";
        qv->detail = q_pool_str(q, entry->detail_off);
        qv->multi_select = entry->multi_select;
        qv->options = &s_ui_q_options[opt_pos];
        qv->option_count = oc;
        for (uint8_t oi = 0; oi < oc; ++oi) {
            ui_dsh_option_t *ov = &s_ui_q_options[opt_pos++];
            const char *label =
                q_pool_str(q, entry->options[oi].label_off);
            ov->label = label ? label : "";
            ov->description = q_pool_str(q, entry->options[oi].desc_off);
        }
    }
    *out_count = qn;
    return true;
}

static bool timer_ui_changed(void)
{
    bool authed = s_active_conn >= 0 &&
                  conn_is_active((uint8_t)s_active_conn) && s_model;
    bool visible = authed && s_timer_valid && s_model->has_session;
    uint32_t secs = visible ? timer_elapsed_secs(now_us()) : 0U;
    return visible != s_applied_timer_visible ||
           (visible && secs != s_applied_timer_secs);
}

static void apply_ui(void)
{
    if (!s_ui_dirty && !s_ui_reset_pending && !s_ui_view_dirty &&
        !s_ui_pages_dirty && !s_ui_hint_dirty && s_applied_ui_valid &&
        !timer_ui_changed())
        return;
    char title[DSH_TITLE_MAX + 1];
    char status[128];
    bool stop_enabled = false;
    bool stop_visible = false;
    compute_ui(title, sizeof(title), status, sizeof(status), &stop_enabled,
               &stop_visible);

    if (!lvgl_port_lock(50)) return; /* retry next loop */

    if (!s_applied_ui_valid || strcmp(s_applied_title, title) != 0) {
        ui_dsh_monitor_set_session_title(title);
        snprintf(s_applied_title, sizeof(s_applied_title), "%s", title);
    }
    if (!s_applied_ui_valid || strcmp(s_applied_status, status) != 0) {
        ui_dsh_monitor_set_task_status(status);
        snprintf(s_applied_status, sizeof(s_applied_status), "%s", status);
    }

    bool authed = s_active_conn >= 0 &&
                  conn_is_active((uint8_t)s_active_conn);
    bool timer_visible = authed && s_timer_valid && s_model &&
                         s_model->has_session;
    uint32_t timer_secs =
        timer_visible ? timer_elapsed_secs(now_us()) : 0U;
    if (!s_applied_ui_valid || s_applied_timer_visible != timer_visible ||
        (timer_visible && s_applied_timer_secs != timer_secs)) {
        ui_dsh_monitor_set_turn_timer(timer_visible, timer_secs);
        s_applied_timer_visible = timer_visible;
        s_applied_timer_secs = timer_secs;
    }
    if (s_ui_reset_pending) {
        ui_dsh_monitor_reset_turn();
        s_ui_reset_pending = false;
    }
    if (s_ui_view_dirty) {
        uint32_t pc = 0;
        int32_t lp = -1;
        if (authed && s_model) {
            pc = s_model->page_count;
            lp = s_model->latest_page;
        }
        ui_dsh_monitor_set_view_info(pc, lp);
        s_ui_view_dirty = false;
    }

    if (s_ui_pages_dirty) {
        ui_dsh_page_view_t views[DSH_PAGE_SLOTS];
        size_t vcount = 0;
        if (authed && s_model && s_ui_page_items) {
            int slot_idx[DSH_PAGE_SLOTS];
            unsigned n = collect_cached_slots(slot_idx);
            int64_t now = now_us();
            size_t item_pos = 0;
            for (unsigned k = 0; k < n; ++k) {
                dsh_page_slot_t *slot = &s_model->pages[slot_idx[k]];
                size_t start = item_pos;
                for (uint16_t j = 0; j < slot->item_count; ++j) {
                    dsh_page_item_t *src = &slot->items[j];
                    ui_dsh_page_item_t *dst = &s_ui_page_items[item_pos++];
                    memset(dst, 0, sizeof(*dst));
                    if (src->kind == DSH_PITEM_TEXT) {
                        dst->kind = UI_DSH_PAGE_ITEM_TEXT;
                        dst->role = src->role_or_state == DSH_TEXT_ANSWER
                                        ? UI_DSH_TEXT_ROLE_ANSWER
                                        : UI_DSH_TEXT_ROLE_USER;
                        dst->page = slot->page_index;
                        dst->text = src->text_off < slot->pool_len
                                        ? slot->pool + src->text_off : "";
                    } else {
                        dst->kind = UI_DSH_PAGE_ITEM_STEP;
                        dst->state = src->role_or_state;
                        dst->has_diff = src->has_diff;
                        dst->diff_added = src->diff_added;
                        dst->diff_removed = src->diff_removed;
                        dst->duration_ms = page_item_elapsed_ms(src, now);
                        dst->page = src->page;
                        dst->id = src->id;
                        dst->label = src->label;
                        dst->detail = src->detail[0] ? src->detail : NULL;
                    }
                    src->ui_dirty = false;
                }
                if (item_pos > start) {
                    views[vcount].page_index = slot->page_index;
                    views[vcount].revision = slot->revision;
                    views[vcount].items = &s_ui_page_items[start];
                    views[vcount].item_count = item_pos - start;
                    vcount++;
                }
            }
        }
        ui_dsh_monitor_set_pages(vcount > 0 ? views : NULL, vcount);
        if (s_model) {
            for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
                dsh_page_slot_t *slot = &s_model->pages[i];
                if (slot->state != DSH_SLOT_COMPLETE) continue;
                for (uint16_t j = 0; j < slot->item_count; ++j)
                    slot->items[j].ui_dirty = false;
            }
        }
        s_ui_pages_dirty = false;
    } else if (authed && s_model) {
        int64_t now = now_us();
        for (unsigned i = 0; i < DSH_PAGE_SLOTS; ++i) {
            dsh_page_slot_t *slot = &s_model->pages[i];
            if (slot->state != DSH_SLOT_COMPLETE) continue;
            for (uint16_t j = 0; j < slot->item_count; ++j) {
                dsh_page_item_t *it = &slot->items[j];
                if (it->kind != DSH_PITEM_STEP || !it->ui_dirty) continue;
                ui_dsh_step_view_t view = {
                    .id = it->id,
                    .label = it->label,
                    .detail = it->detail[0] ? it->detail : NULL,
                    .state = (ui_dsh_step_state_t)it->role_or_state,
                    .has_diff = it->has_diff,
                    .diff_added = it->diff_added,
                    .diff_removed = it->diff_removed,
                    .duration_ms = page_item_elapsed_ms(it, now),
                    .page = slot->page_index,
                };
                ui_dsh_monitor_upsert_step(&view);
                it->ui_dirty = false;
            }
        }
    }
    if (s_ui_hint_dirty) {
        ui_dsh_monitor_set_new_content_hint(authed && s_model &&
                                             s_newest_indicator);
        s_ui_hint_dirty = false;
    }

    if (!s_applied_ui_valid || s_applied_stop_enabled != stop_enabled) {
        ui_dsh_monitor_set_stop_enabled(stop_enabled);
        s_applied_stop_enabled = stop_enabled;
    }
    /* 每次 UI 刷新都同步一次；UI 幂等处理，可修复熄屏暂停后冻结的滑入/滑出。
     * 麦克风键只在已认证且空闲（runState=idle）时显示；麦克风模块未插入时
     * UI 内部自动忽略 mic_visible。 */
    bool mic_visible = authed && s_model && !s_model->running;
    ui_dsh_monitor_set_controls(stop_visible, mic_visible);

    /* 语音输入状态/文本/发送结果：只在持 LVGL 锁时发布到 UI。 */
    if (s_voice_ui_text_dirty) {
        ui_dsh_monitor_append_voice_text(s_voice_ui_text);
        s_voice_ui_text_dirty = false;
    }
    if (s_voice_ui_status_dirty) {
        ui_dsh_monitor_set_voice_status(s_voice_ui_status,
                                        s_voice_ui_status_error);
        s_voice_ui_status_dirty = false;
    }
    if (s_voice_ui_busy_dirty) {
        ui_dsh_monitor_set_voice_busy(s_voice_ui_busy);
        s_voice_ui_busy_dirty = false;
    }
    if (s_voice_ui_result_dirty) {
        ui_dsh_monitor_voice_sent(s_voice_ui_result_ok,
                                  s_voice_ui_result_msg);
        s_voice_ui_result_dirty = false;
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

    /* 选项问答弹窗：与审批共用队列；内容/版本变化时重建，错误重试时仅解除忙碌。 */
    bool show_q = s_ui_visible && authed && s_model &&
                  s_model->question.active;
    if (show_q) {
        if (!s_applied_q_shown ||
            s_applied_q_rev != s_question_model_rev ||
            !ui_dsh_monitor_is_question_visible()) {
            size_t qn = 0;
            if (fill_question_views(&s_model->question, &qn)) {
                ui_dsh_monitor_show_question(s_model->question.id,
                                             s_ui_q_views, qn);
                if (s_model->question.answer_pending)
                    ui_dsh_monitor_question_set_busy(true);
                s_applied_q_shown = true;
                s_applied_q_rev = s_question_model_rev;
                s_question_retry_ui = false;
            }
        } else if (s_question_retry_ui) {
            ui_dsh_monitor_question_set_busy(false);
            s_question_retry_ui = false;
        }
    } else if (s_applied_q_shown) {
        ui_dsh_monitor_hide_question();
        s_applied_q_shown = false;
        s_applied_q_rev = 0;
        s_question_retry_ui = false;
    }

    /* 权限审批弹窗：只在已认证活动连接且模型有审批时显示（问答与审批互斥）。 */
    bool show_ap = s_ui_visible && authed && s_model &&
                   s_model->approval_active && !s_model->question.active;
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

static void drain_view_msgs(void)
{
    if (!s_view_q) return;
    dsh_view_msg_t msg;
    while (xQueueReceive(s_view_q, &msg, 0) == pdTRUE) {
        if (msg.type == UI_DSH_VIEW_EVENT_REQUEST_PAGE) {
            if (!s_model) continue;
            int32_t page = msg.value;
            if (page < 0 || (uint32_t)page >= s_model->page_count) continue;
            if (page_is_cached(page)) continue;
            if (s_page_tx_active && s_tx_page == page) continue;
            s_pending_page = page;
        } else if (msg.type == UI_DSH_VIEW_EVENT_FOLLOWING_LATEST) {
            bool follow = msg.value != 0;
            if (follow == s_following_latest) continue;
            s_following_latest = follow;
            if (follow) {
                if (s_newest_indicator) {
                    s_newest_indicator = false;
                    s_ui_hint_dirty = true;
                    s_ui_dirty = true;
                }
                if (s_model && s_model->page_count > 0U &&
                    s_model->latest_page >= 0 &&
                    !page_is_cached(s_model->latest_page) &&
                    !(s_page_tx_active &&
                      s_tx_page == s_model->latest_page)) {
                    s_pending_page = s_model->latest_page;
                }
            } else if (s_model &&
                       s_pending_page == s_model->latest_page) {
                /* 用户已离开底部：取消尚未发出的最新页请求，避免强制
                 * 覆盖正在阅读的历史缓存页。在途请求完成后由 UI 保锚。 */
                s_pending_page = -1;
            }
        }
    }
}

static void drain_question_answers(void)
{
    if (!s_qans_q) return;
    dsh_qans_msg_t msg;
    while (xQueueReceive(s_qans_q, &msg, 0) == pdTRUE)
        handle_question_answer_msg(&msg);
}

static void dsh_task(void *arg)
{
    (void)arg;
    int64_t last_ui_poll = 0;
    int64_t last_heap_log = 0;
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
        drain_view_msgs();
        drain_question_answers();
        drain_prompt_msgs();
        voice_service_events();
        voice_service(now);
        service_events();
        now = now_us();
        service_pages(now);
        service_timers(now);
        service_tx(now);

        want_active = s_ui_visible && s_wifi_connected;
        s_net_active = want_active;
        service_state_to_u4(now, want_active);
        apply_ui();

        /* 诊断日志：Wi-Fi/DSH 关注时段内每 10 秒打印一次堆余量与队列状态，
         * 便于在“内存溢出 + SD 卡掉线”复现时从串口区分内部堆/DMA/PSRAM
         * 紧张还是链路状态异常。无新增缓冲或后台定时器。 */
        if (now - last_heap_log >= 10000000LL) {
            last_heap_log = now;
            if (s_wifi_connected || s_net_active || s_ui_visible) {
                ESP_LOGI(TAG,
                         "heap int=%u/%u/%u dma=%u/%u psram=%u/%u/%u tx=%u conn=%d evt=0x%x",
                         (unsigned)heap_caps_get_free_size(
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_minimum_free_size(
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_largest_free_block(
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
                         (unsigned)heap_caps_get_free_size(DSH_PSRAM_CAPS),
                         (unsigned)heap_caps_get_minimum_free_size(DSH_PSRAM_CAPS),
                         (unsigned)heap_caps_get_largest_free_block(DSH_PSRAM_CAPS),
                         (unsigned)s_tx_count, s_active_conn,
                         (unsigned)atomic_load(&s_evt_used));
            }
        }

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
    /* 麦克风模块由 module_manager 在 dsh_monitor_init 之前完成开机识别；
     * 未插入时界面不显示话筒键、握手能力列表不声明 voice-input。 */
    s_voice_present = microphone_module_is_present();
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = psram_free};
    cJSON_InitHooks(&hooks);

    s_model = heap_caps_calloc(1, sizeof(*s_model), DSH_PSRAM_CAPS);
    s_conns = heap_caps_calloc(DSH_CONN_COUNT, sizeof(*s_conns), DSH_PSRAM_CAPS);
    s_tx_slots = heap_caps_calloc(DSH_TX_SLOTS, sizeof(*s_tx_slots), DSH_PSRAM_CAPS);
    s_evt_slots = heap_caps_calloc(DSH_EVT_SLOTS, sizeof(*s_evt_slots), DSH_PSRAM_CAPS);
    s_ui_page_items = heap_caps_calloc(DSH_PAGE_SLOTS * DSH_PAGE_MAX_ITEMS,
                                       sizeof(*s_ui_page_items), DSH_PSRAM_CAPS);
    s_question_scratch = heap_caps_calloc(1, sizeof(*s_question_scratch),
                                          DSH_PSRAM_CAPS);
    s_ui_q_views = heap_caps_calloc(DSH_Q_MAX_QUESTIONS,
                                    sizeof(*s_ui_q_views), DSH_PSRAM_CAPS);
    s_ui_q_options = heap_caps_calloc(
        DSH_Q_MAX_QUESTIONS * DSH_Q_MAX_OPTIONS, sizeof(*s_ui_q_options),
        DSH_PSRAM_CAPS);
    if (!s_model || !s_conns || !s_tx_slots || !s_evt_slots ||
        !s_ui_page_items || !s_question_scratch || !s_ui_q_views ||
        !s_ui_q_options) {
        ESP_LOGE(TAG, "PSRAM allocation failed");
        if (s_model) heap_caps_free(s_model);
        if (s_conns) heap_caps_free(s_conns);
        if (s_tx_slots) heap_caps_free(s_tx_slots);
        if (s_evt_slots) heap_caps_free(s_evt_slots);
        if (s_ui_page_items) heap_caps_free(s_ui_page_items);
        if (s_question_scratch) heap_caps_free(s_question_scratch);
        if (s_ui_q_views) heap_caps_free(s_ui_q_views);
        if (s_ui_q_options) heap_caps_free(s_ui_q_options);
        s_model = NULL;
        s_conns = NULL;
        s_tx_slots = NULL;
        s_evt_slots = NULL;
        s_ui_page_items = NULL;
        s_question_scratch = NULL;
        s_ui_q_views = NULL;
        s_ui_q_options = NULL;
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
    s_view_q = xQueueCreate(16, sizeof(dsh_view_msg_t));
    s_qans_q = xQueueCreate(8, sizeof(dsh_qans_msg_t));
    if (!s_evt_q || !s_action_q || !s_view_q || !s_qans_q) {
        ESP_LOGE(TAG, "DSH queue allocation failed");
        return ESP_ERR_NO_MEM;
    }
    if (s_voice_present && voice_runtime_init() != ESP_OK) {
        ESP_LOGW(TAG, "Voice input unavailable: runtime init failed");
        s_voice_present = false;
    }
    if (lvgl_port_lock(50)) {
        ui_dsh_monitor_set_action_callback(dsh_ui_action_cb);
        ui_dsh_monitor_set_view_callback(dsh_ui_view_cb);
        ui_dsh_monitor_set_question_answer_callback(
            dsh_ui_question_answer_cb);
        ui_dsh_monitor_set_send_text_callback(dsh_ui_send_text_cb);
        ui_dsh_monitor_set_microphone_present(s_voice_present);
        ui_dsh_monitor_set_controls(false, false);
        ui_dsh_monitor_set_session_title("未连接");
        ui_dsh_monitor_set_task_status("等待连接");
        ui_dsh_monitor_set_stop_enabled(false);
        ui_dsh_monitor_set_turn_timer(false, 0);
        ui_dsh_monitor_set_view_info(0, -1);
        ui_dsh_monitor_reset_turn();
        lvgl_port_unlock();
    }
    snprintf(s_applied_title, sizeof(s_applied_title), "%s", "未连接");
    snprintf(s_applied_status, sizeof(s_applied_status), "%s", "等待连接");
    s_applied_stop_enabled = false;
    s_applied_timer_visible = false;
    s_applied_timer_secs = 0;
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
