/**
 * @file bt_link.c
 * @brief P4 SDMMC slot1 + ESSL 板间链路 worker。
 *
 * 硬件连接（与 docs/BLUETOOTH_U4.md 一致）：
 *   P4 GPIO18 -> U4 CLK,  GPIO19 -> CMD,
 *   GPIO14/15/16/17 -> DAT0/1/2/3（P4 侧矩阵路由，slot0 的 SD 卡不受影响）。
 * U4 已烧写 XPD_SDIO_* eFuse 固定 VDD_SDIO=3.3 V，因此 DAT2 上拉可保留，
 * 链路按 4-bit 初始化。U4 由 ALDO3 常供电；CHIP_PU 由 u4_power 控制，
 * 蓝牙关闭时保持复位，打开时才释放并重新初始化 SDIO。
 *
 * 协议：
 * - 主机 -> U4：LINK_MSG_CMD / LINK_MSG_PCM，经 essl_send_packet 写入 U4
 *   sdio_slave 接收缓冲区；单包不超过 1024 字节（两个 SDIO 块）。
 * - U4 -> 主机：LINK_MSG_EVENT 经 slave 发送 FIFO 到达；U4 在入队后拉
 *   host interrupt 0。ESSL 只提供字节流，因此这里维护 8 字节头 + CRC8
 *   的流式解析器和 4 字节对齐填充。
 * - HELLO 在链路打开后发送；U4 的 BT 协议栈尚未就绪时可能返回错误，
 *   worker 每秒重试，直到收到 LINK_EVT_READY。
 *
 * PCM 由 bt_audio_stream 重采样为 U4 当前 SBC 采样率后，按 credit 通过
 * LINK_MSG_PCM 发送；A2DP 媒体流只在有 PCM 时自动启动，空闲 5 秒后发
 * MEDIA_STOP 暂停，以便 U4 的 Bluedroid 空闲策略进入 sniff。
 */

#include "bt_link.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#include "bt_audio.h"
#include "bt_audio_stream.h"
#include "wifi_audio.h"
#include "dsh_monitor.h"
#include "link_protocol.h"
#include "sd_card.h"
#include "u4_power.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_serial_slave_link/essl_sdio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "worker_task.h"

static const char *TAG = "bt_link";

/* ============================ 硬件配置 ============================ */

#define BT_LINK_PIN_CLK GPIO_NUM_18
#define BT_LINK_PIN_CMD GPIO_NUM_19
#define BT_LINK_PIN_D0  GPIO_NUM_14
#define BT_LINK_PIN_D1  GPIO_NUM_15
#define BT_LINK_PIN_D2  GPIO_NUM_16
#define BT_LINK_PIN_D3  GPIO_NUM_17

/* 与 U4 sdio_slave_recv 的 buffer 大小一致；ESSL 用它计算 TX buffer 数。 */
#define BT_LINK_RECV_BUFFER BT_LINK_RECV_BUFFER_SIZE

#define BT_LINK_TASK_STACK  6144
#define BT_LINK_TASK_PRIO   5
#define BT_LINK_WAIT_MS     20
/* U4 由 ALDO3（额定 300 mA）供电，蓝牙 PHY 校准/发射峰值可能触发
 * brownout。启动和重开链路都留出 3 秒，让 U4 完成 BT 初始化；SDIO
 * 失败时也先完全松开总线，避免持续轮询叠加负载。 */
#define BT_LINK_OPEN_RETRY_MS 3000
#define BT_LINK_HELLO_RETRY_MS 1000
#define BT_LINK_REG_POLL_MS 500
#define BT_LINK_REG_FAIL_LIMIT 3
#define BT_LINK_MAX_SEND_FAILS 20
/* SDMMC 主机重配置锁的等待上限；仅在 SD 卡挂载/卸载重配置期间短暂竞争。 */
#define BT_LINK_SDMMC_BUS_TIMEOUT_MS 500

/* A2DP 媒体流空闲停流策略。
 *
 * 连接耳机后如果一直保持 AVDTP 流，U4 必须持续编码/发送静音，实测整机
 * 与播放音乐一样约 100 mA。这里在 PCM 队列连续 5 秒为空时挂起媒体流；
 * U4 收到 MEDIA_STOP 后只暂停 AVDTP、保留 ACL，Bluedroid 的 A2DP idle
 * 策略随后可以请求 sniff，从而降低空闲功耗。
 *
 * 5 秒比单曲间隙长，避免正常切歌时反复 suspend/resume；播放中 PCM 持续
 * 到达，计时不断刷新，不会触发停流。 */
#define BT_LINK_MEDIA_IDLE_STOP_US   (5LL * 1000 * 1000)

/* 启动阈值：约 5 ms 的 48 kHz/16-bit 立体声。音频解码/视频 worker 通常
 * 一次写入数 KB，积累到该阈值再发 MEDIA_START，避免单个小包或抖动造成
 * start/stop 反复切换。 */
#define BT_LINK_MEDIA_START_BYTES    1024U

/* MEDIA_START 重试间隔：前 6 次 700 ms（覆盖 A2DP 刚连接时的
 * CHECK_SRC_RDY 窗口），之后退到 2 秒。重试只在仍有 PCM 时进行，
 * 空闲时不会产生持续射频活动。 */
#define BT_LINK_MEDIA_START_RETRY_US (700LL * 1000)
#define BT_LINK_MEDIA_SLOW_RETRY_US  (2LL * 1000 * 1000)
#define BT_LINK_MEDIA_FAST_RETRIES   6U

/* ============================ 命令队列 ============================ */

enum {
    BT_LINK_MSG_SCAN_START = 1,
    BT_LINK_MSG_SCAN_STOP,
    BT_LINK_MSG_CONNECT,
    BT_LINK_MSG_DISCONNECT,
    BT_LINK_MSG_MEDIA_START,
    BT_LINK_MSG_MEDIA_STOP,
    BT_LINK_MSG_VOLUME,
    BT_LINK_MSG_FORGET,
    BT_LINK_MSG_WIFI_SCAN_START,
    BT_LINK_MSG_WIFI_SCAN_STOP,
    BT_LINK_MSG_WIFI_CONNECT,
    BT_LINK_MSG_WIFI_FORGET,
    BT_LINK_MSG_DSH_TX_WAKE,
};

#define BT_LINK_CMD_DATA_MAX 100
/* DSH relay TX: 4 PSRAM slots so large (~1 KB) TCP chunks do not consume
 * internal RAM; the worker copies each slot into the DRAM s_tx_buf before
 * sending. arg_len max: 8 header + 1 opcode + arg <= s_tx_buf 1024 padded. */
#define BT_LINK_DSH_TX_SLOTS   4
#define BT_LINK_DSH_ARG_MAX    1015
typedef struct {
    uint8_t opcode;
    uint16_t len;
    uint8_t data[BT_LINK_DSH_ARG_MAX];
} bt_link_dsh_tx_t;
typedef struct {
    uint8_t cmd;
    uint8_t len;
    /* BT uses the first 6 bytes as BDA/volume; Wi-Fi CONNECT stores
     * [ssid_len][pass_len][ssid][pass] (max 2+32+64=98). */
    uint8_t data[BT_LINK_CMD_DATA_MAX];
} bt_link_msg_t;

/* ============================ worker 状态 ============================ */

static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static QueueHandle_t s_dsh_tx_q;
static bt_link_dsh_tx_t *s_dsh_tx;
static atomic_uint s_dsh_tx_used;
static atomic_bool s_ready;      /**< 已收到 U4 的 READY 事件 */
static atomic_bool s_enabled;    /**< 蓝牙用户开关意图（由 bt_audio 设置） */
static atomic_bool s_wifi_enabled; /**< Wi-Fi 开关意图（由 wifi_audio 设置） */
static atomic_bool s_u4_ota_active;

static sdmmc_card_t *s_card;
static sdmmc_host_t s_host;
static essl_handle_t s_essl;
static bool s_slot_inited;
static bool s_hello_confirmed;
static bool s_applied_radio;     /**< 上次应用的 U4 上电/链路请求 */
static bool s_applied_bt;        /**< 上次应用的蓝牙开关状态 */
static bool s_wifi_cmd_sent;     /**< 当前链路是否已发送 WIFI_ENABLE */
static bool s_wifi_scan_req;     /**< P4 已请求 Wi-Fi 扫描 */
/* 扫描/连接时序：U4 的 CONNECT 处理会 cancel_discovery() 后立即 connect，
 * 询问尚未停止时容易导致 SDP/AVDTP 超时。这里先发 SCAN_STOP，等 U4 的
 * STATE 事件确认已离开 DISCOVERING 后再发 CONNECT；事件丢失时 2 秒兜底。 */
static bool s_scan_active;
static int s_bt_state = LINK_BT_IDLE;
static bool s_connect_pending;
static bool s_stop_seen;
static uint8_t s_pending_bda[6];
static int64_t s_connect_not_before_us;
static int64_t s_connect_deadline_us;
static int64_t s_last_hello_us;
static int64_t s_last_reg_us;
static int64_t s_last_u4_heap_us;
static int64_t s_last_open_log_us;
static int64_t s_u4_reset_us;
static uint16_t s_tx_seq;
static int s_proto_version;
static bool s_fw_info_requested;
static unsigned s_send_failures;
static unsigned s_reg_failures;
static uint16_t s_audio_rate;
/* s_media_streaming 表示 P4 已经请求并希望保持 A2DP 媒体流；它不等同于
 * U4 上报的 s_media_state（U4 可能还在 STARTING/STOPPING）。空闲停流后
 * 这里清 false，但 s_media_state 可能仍是 STARTED，直到 U4 处理完
 * MEDIA_STOP；send_pcm() 用 s_media_stop_retry_us 补发丢失的停止命令。 */
static bool s_media_streaming;
static int64_t s_last_pcm_us;
static int64_t s_pcm_diag_us;
/* 用户开关同时控制 U4 CHIP_PU：关闭时在断开 A2DP 后拉低 EN，打开时
 * 释放 EN 并等待 U4 启动，再重新初始化 SDIO 链路。 */
static bool s_u4_powered;
static int64_t s_link_open_after_us;
static int64_t s_power_off_at_us;
static int s_media_state = LINK_MEDIA_IDLE;
static int64_t s_media_retry_us;
static int64_t s_media_stop_retry_us;
static unsigned s_media_retry_count;
static uint8_t s_volume_127 = 127;

/* U4 发送的事件包 ≤ 128 字节；4 KiB 足够吸收一次扫描结果突发。 */
static uint8_t s_rx_stream[4096];
static size_t s_rx_len;

/* SDMMC DMA 要求缓冲区在 DRAM 且满足缓存行/字对齐。使用
 * DRAM_DMA_ALIGNED_ATTR 与官方 SDIO host 示例一致，避免 P4 上缓存行
 * 未对齐时频繁走 bounce buffer。 */
static DRAM_DMA_ALIGNED_ATTR uint8_t s_tx_buf[BT_LINK_TX_MAX];
static DRAM_DMA_ALIGNED_ATTR uint8_t s_rx_chunk[256];

/* ============================ SDMMC 共享主机串行化 ============================ */

/* slot0（SD 卡）与 slot1（U4 SDIO）共享同一 SDMMC 控制器的时钟/位宽/
 * 活动槽状态。普通事务由 IDF 内部互斥量串行化，但 init_slot/deinit_slot/
 * sdmmc_card_init 以及它们内部的时钟更新不经过该事务锁。这里用
 * sd_card_sdmmc_bus_lock 包住 slot1 的每次 ESSL 事务，SD 卡的挂载/卸载
 * 也在该锁内完成重配置，避免链路重开或 SD 卡重挂载时互相破坏时序，
 * 出现 SDIO 超时与 SD 卡读取失败/掉线。 */
static bool bt_essl_bus_lock(void)
{
    return sd_card_sdmmc_bus_lock(
        pdMS_TO_TICKS(BT_LINK_SDMMC_BUS_TIMEOUT_MS));
}

static void bt_essl_bus_unlock(void)
{
    sd_card_sdmmc_bus_unlock();
}

static esp_err_t bt_essl_send_packet(essl_handle_t handle, const void *data,
                                     size_t len, uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_send_packet(handle, data, len, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

static esp_err_t bt_essl_read_reg(essl_handle_t handle, uint8_t addr,
                                  uint8_t *out, uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_read_reg(handle, addr, out, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

static esp_err_t bt_essl_get_rx_data_size(essl_handle_t handle,
                                          uint32_t *out, uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_get_rx_data_size(handle, out, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

static esp_err_t bt_essl_get_packet(essl_handle_t handle, void *out,
                                    size_t size, size_t *out_len,
                                    uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_get_packet(handle, out, size, out_len, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

static esp_err_t bt_essl_get_intr(essl_handle_t handle, uint32_t *raw,
                                  uint32_t *st, uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_get_intr(handle, raw, st, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

static esp_err_t bt_essl_clear_intr(essl_handle_t handle, uint32_t mask,
                                    uint32_t wait_ms)
{
    if (!handle) return ESP_ERR_INVALID_STATE;
    if (!bt_essl_bus_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = essl_clear_intr(handle, mask, wait_ms);
    bt_essl_bus_unlock();
    return err;
}

/* ============================ 小工具 ============================ */

static void send_cmd(uint8_t opcode, const void *arg, size_t arg_len)
{
    if (!s_essl || arg_len > BT_LINK_CMD_DATA_MAX) return;

    uint8_t payload[1 + BT_LINK_CMD_DATA_MAX];
    payload[0] = opcode;
    if (arg_len) memcpy(payload + 1, arg, arg_len);

    link_header_t *hdr = (link_header_t *)s_tx_buf;
    size_t len = 1 + arg_len;
    hdr->magic = LINK_MAGIC;
    hdr->type = LINK_MSG_CMD;
    hdr->len = (uint16_t)len;
    hdr->seq = s_tx_seq++;
    hdr->flags = 0;
    memcpy(s_tx_buf + LINK_HEADER_BYTES, payload, len);
    hdr->crc = link_crc_packet(s_tx_buf, s_tx_buf + LINK_HEADER_BYTES, len);

    size_t total = LINK_HEADER_BYTES + len;
    size_t padded = (total + 3U) & ~(size_t)3U;
    if (padded > total) memset(s_tx_buf + total, 0, padded - total);
    if (padded > sizeof(s_tx_buf)) return;

    esp_err_t err = bt_essl_send_packet(s_essl, s_tx_buf, padded, 100);
    if (err == ESP_OK) {
        s_send_failures = 0;
    } else {
        ++s_send_failures;
        ESP_LOGW(TAG, "send cmd %u failed: %s", (unsigned)opcode,
                 esp_err_to_name(err));
        /* 连接命令失败时不能让 UI 永远停在 CONNECTING。 */
        if (opcode == LINK_CMD_CONNECT)
            bt_audio_link_error(0xFF);
    }
}

/* ---- DSH relay TX slots (PSRAM-backed, drained by link_task) ---- */

static int dsh_tx_alloc(uint8_t opcode)
{
    if (!s_dsh_tx || !s_dsh_tx_q) return -1;
    unsigned used = atomic_load(&s_dsh_tx_used);
    for (;;) {
        for (int i = 0; i < BT_LINK_DSH_TX_SLOTS; ++i) {
            unsigned bit = 1U << i;
            if (!(used & bit)) {
                unsigned next = used | bit;
                if (atomic_compare_exchange_weak(&s_dsh_tx_used, &used, next)) {
                    s_dsh_tx[i].opcode = opcode;
                    s_dsh_tx[i].len = 0;
                    return i;
                }
                break;
            }
        }
        if (used == (1U << BT_LINK_DSH_TX_SLOTS) - 1U) return -1;
    }
}

static void dsh_tx_free(int slot)
{
    if (slot >= 0 && slot < BT_LINK_DSH_TX_SLOTS)
        atomic_fetch_and(&s_dsh_tx_used, ~(1U << slot));
}

static esp_err_t dsh_tx_submit(int slot, size_t len)
{
    if (slot < 0 || !s_dsh_tx || !s_dsh_tx_q || !s_queue)
        return ESP_ERR_INVALID_STATE;
    if (len > BT_LINK_DSH_ARG_MAX) {
        dsh_tx_free(slot);
        return ESP_ERR_INVALID_ARG;
    }
    s_dsh_tx[slot].len = (uint16_t)len;
    uint8_t idx = (uint8_t)slot;
    if (xQueueSend(s_dsh_tx_q, &idx, 0) != pdTRUE) {
        dsh_tx_free(slot);
        return ESP_ERR_TIMEOUT;
    }
    bt_link_msg_t wake = {.cmd = BT_LINK_MSG_DSH_TX_WAKE, .len = 0};
    (void)xQueueSend(s_queue, &wake, 0);
    return ESP_OK;
}

static void dsh_tx_clear(void)
{
    if (!s_dsh_tx_q) return;
    uint8_t idx;
    while (xQueueReceive(s_dsh_tx_q, &idx, 0) == pdTRUE) {
        (void)idx;
    }
    atomic_store(&s_dsh_tx_used, 0);
}

static void dsh_tx_send_slot(uint8_t slot)
{
    if (slot >= BT_LINK_DSH_TX_SLOTS || !s_dsh_tx) return;
    bt_link_dsh_tx_t *t = &s_dsh_tx[slot];
    if (!s_essl) {
        dsh_tx_free(slot);
        return;
    }
    size_t payload_len = 1U + (size_t)t->len;
    size_t total = LINK_HEADER_BYTES + payload_len;
    size_t padded = (total + 3U) & ~(size_t)3U;
    if (padded > sizeof(s_tx_buf)) {
        ESP_LOGW(TAG, "DSH TX too large (%u)", (unsigned)payload_len);
        dsh_tx_free(slot);
        return;
    }
    link_header_t *hdr = (link_header_t *)s_tx_buf;
    hdr->magic = LINK_MAGIC;
    hdr->type = LINK_MSG_CMD;
    hdr->len = (uint16_t)payload_len;
    hdr->seq = s_tx_seq++;
    hdr->flags = 0;
    s_tx_buf[LINK_HEADER_BYTES] = t->opcode;
    if (t->len) memcpy(s_tx_buf + LINK_HEADER_BYTES + 1, t->data, t->len);
    hdr->crc = link_crc_packet(s_tx_buf, s_tx_buf + LINK_HEADER_BYTES,
                               payload_len);
    if (padded > total) memset(s_tx_buf + total, 0, padded - total);
    esp_err_t err = bt_essl_send_packet(s_essl, s_tx_buf, padded, 100);
    if (err != ESP_OK) {
        ++s_send_failures;
        ESP_LOGW(TAG, "send DSH cmd %u failed: %s", (unsigned)t->opcode,
                 esp_err_to_name(err));
    }
    dsh_tx_free(slot);
}

static void drain_dsh_tx(void)
{
    if (!s_dsh_tx_q) return;
    uint8_t slot;
    while (xQueueReceive(s_dsh_tx_q, &slot, 0) == pdTRUE)
        dsh_tx_send_slot(slot);
}

static void send_hello(void)
{
    send_cmd(LINK_CMD_HELLO, NULL, 0);
    s_last_hello_us = esp_timer_get_time();
    s_hello_confirmed = false;
    /* READY 到达后会按当前模式重新下发 WIFI_ENABLE。 */
    s_wifi_cmd_sent = false;
}

/* ============================ 事件解析 ============================ */

static void handle_event(const uint8_t *payload, size_t len)
{
    if (len < 1) return;

    switch (payload[0]) {
    case LINK_EVT_READY: {
        uint8_t version = len >= 2 ? payload[1] : 0;
        /* Accept v1 for backward compatibility: an old U4 does not know
         * FW_INFO/OTA, but normal A2DP must keep working. */
        if (version < 1 || version > LINK_PROTO_VERSION) {
            ESP_LOGW(TAG, "protocol version %u unsupported (host v%u)",
                     (unsigned)version, (unsigned)LINK_PROTO_VERSION);
            break;
        }
        if (!s_hello_confirmed) {
            s_hello_confirmed = true;
            ESP_LOGI(TAG, "U4 link ready (protocol v%u)", (unsigned)version);
        }
        atomic_store(&s_ready, true);
        s_proto_version = version;
        /* Wi-Fi 模式：先让 U4 关闭蓝牙扫描/连接并启动 Wi-Fi STA，再通知
         * wifi_audio 自动连接/补发扫描，保证 WIFI_ENABLE 先于后续 Wi-Fi
         * 命令到达 U4。蓝牙模式不需要额外使能命令。 */
        bool wifi_on = atomic_load(&s_wifi_enabled);
        if (wifi_on && !s_wifi_cmd_sent) {
            send_cmd(LINK_CMD_WIFI_ENABLE, NULL, 0);
            s_wifi_cmd_sent = true;
        } else if (!wifi_on) {
            s_wifi_cmd_sent = false;
        }
        s_applied_bt = atomic_load(&s_enabled);
        /* 由 bt_audio/wifi_audio 在 ready 回调里决定“自动连接”或“补发
         * 扫描”：若这里直接开始搜索，会与紧接着的 CONNECT 命令冲突。 */
        bt_audio_link_set_ready(true);
        wifi_audio_link_set_ready(true);
        if (wifi_on && s_wifi_scan_req)
            send_cmd(LINK_CMD_WIFI_SCAN_START, NULL, 0);
        /* v2 query; never send it to a v1 U4 (it would answer error 4 and
         * be mistaken for a Bluetooth error). The cached version is only
         * for display/U4-update checks. */
        if (version >= 2 && !s_fw_info_requested) {
            s_fw_info_requested = true;
            send_cmd(LINK_CMD_FW_INFO, NULL, 0);
        }
        break;
    }
    case LINK_EVT_STATE:
        if (len >= 3) {
            s_bt_state = payload[1];
            if (s_bt_state == LINK_BT_DISCOVERING) {
                s_scan_active = true;
            } else {
                s_scan_active = false;
                s_stop_seen = true; /* 只有离开 DISCOVERING 才算停止完成 */
                if (s_bt_state == LINK_BT_CONNECTED)
                    s_connect_pending = false; /* 已连接就不再补发 CONNECT */
            }
            /* 先更新本地时序标志，再让 bt_audio 决定 UI 状态。 */
            bt_audio_link_bt_state(payload[1]);
            ESP_LOGD(TAG, "U4 state bt=%u media=%u",
                     (unsigned)payload[1], (unsigned)payload[2]);
        }
        break;
    case LINK_EVT_SCAN_RESULT: {
        if (len < 1 + 6 + 1 + 4 + 1) break;
        const uint8_t *p = payload + 1;
        int8_t rssi = (int8_t)p[6];
        uint8_t name_len = p[11];
        if (1 + 6 + 1 + 4 + 1 + name_len > len)
            name_len = (uint8_t)(len - (1 + 6 + 1 + 4 + 1));
        char name[BT_AUDIO_NAME_MAX];
        size_t copy = name_len < sizeof(name) - 1 ? name_len : sizeof(name) - 1;
        memcpy(name, p + 12, copy);
        name[copy] = '\0';
        bt_audio_link_scan_add(p, rssi, name);
        break;
    }
    case LINK_EVT_CONNECTED: {
        /* 新连接从干净的 PCM 缓冲开始，避免重连时发送上一次会话残留。 */
        s_media_streaming = false;
        bt_stream_reset();
        if (len >= 7) bt_audio_link_connected(payload + 1);

        /* 连接成功只建立 A2DP/AVRCP 链路，不主动启动媒体流。
         *
         * 旧实现会立即发 MEDIA_START，并在没有音乐时由 U4 持续发送静音
         * 保活，导致空闲功耗与播放音乐一样高。现在等到 send_pcm() 看到
         * 真实 PCM 后才启动；空闲连接由 Bluedroid 的 A2DP idle 策略进入
         * sniff。注意：部分耳机可能在 AVDTP 长时间无流后主动断开，需要
         * 实机确认；若发生，可改用“空闲断开 + 播放时重连”。 */
        s_media_state = LINK_MEDIA_IDLE;
        s_media_retry_us = 0;
        s_media_retry_count = 0;
        s_media_stop_retry_us = 0;
        int64_t now = esp_timer_get_time();
        s_last_pcm_us = now;
        if (atomic_load(&s_enabled)) {
            /* PCM 响度由 P4 侧数字增益控制；音箱端 AVRCP 固定在最大，
             * 避免同时衰减。命令失败会由 U4 打印。 */
            uint8_t sink_max = 127;
            s_volume_127 = sink_max;
            send_cmd(LINK_CMD_VOLUME, &sink_max, 1);
            ESP_LOGI(TAG, "AVRCP sink volume -> 127 (P4 PCM gain controls loudness)");
        }
        ESP_LOGI(TAG, "A2DP connected; media starts only when PCM arrives");
        break;
    }
    case LINK_EVT_DISCONNECTED:
        ESP_LOGW(TAG, "U4 disconnected: media_state=%d streaming=%d queued=%u dropped=%u",
                 s_media_state, s_media_streaming ? 1 : 0,
                 (unsigned)bt_stream_queued(),
                 (unsigned)bt_stream_dropped_bytes());
        s_media_streaming = false;
        s_media_state = LINK_MEDIA_IDLE;
        s_media_retry_us = 0;
        s_media_stop_retry_us = 0;
        s_media_retry_count = 0;
        s_last_pcm_us = 0;
        bt_stream_reset();
        bt_audio_link_disconnected();
        break;
    case LINK_EVT_MEDIA:
        if (len >= 2) {
            s_media_state = payload[1];
            if (payload[1] == LINK_MEDIA_STARTED) {
                s_media_streaming = true;
                s_media_retry_count = 0;
                s_media_retry_us = 0;
                s_media_stop_retry_us = 0;
                ESP_LOGI(TAG, "U4 media STARTED");
            } else if (payload[1] == LINK_MEDIA_IDLE ||
                       payload[1] == LINK_MEDIA_STOPPING) {
                /* 停流是预期路径（空闲 5 秒后 P4 主动发 MEDIA_STOP），也
                 * 可能是 A2DP start 失败后 U4 自己回到 IDLE。
                 *
                 * 预期停流时 s_media_streaming 已经在 send_pcm() 里清
                 * false，此时保留 retry_us=0，下一次真实 PCM 可以立即
                 * 启动。若 U4 在我们仍希望推流时回到 IDLE，则必须设一个
                 * 退避，否则 send_pcm() 会在每 20 ms 轮询里立即重发
                 * MEDIA_START，形成高频 start/IDLE 循环。 */
                bool was_streaming = s_media_streaming;
                s_media_streaming = false;
                s_media_stop_retry_us = 0;
                if (was_streaming) {
                    ++s_media_retry_count;
                    s_media_retry_us = esp_timer_get_time() +
                        (s_media_retry_count < BT_LINK_MEDIA_FAST_RETRIES
                             ? BT_LINK_MEDIA_START_RETRY_US
                             : BT_LINK_MEDIA_SLOW_RETRY_US);
                }
                if (payload[1] == LINK_MEDIA_IDLE)
                    ESP_LOGI(TAG, "U4 media IDLE (stream stopped)");
                else
                    ESP_LOGI(TAG, "U4 media STOPPING");
            }
        }
        break;
    case LINK_EVT_ERROR:
        if (len >= 2) {
            /* 1/5 表示 U4 的蓝牙任务尚未就绪/命令队列满：HELLO 会自动
             * 重试，属于启动早期正常现象，不把 UI 拉进错误态。 */
            if (payload[1] == 1 || payload[1] == 5) {
                ESP_LOGD(TAG, "U4 early error %u, HELLO will retry",
                         (unsigned)payload[1]);
            } else {
                bt_audio_link_error(payload[1]);
            }
        }
        break;
    case LINK_EVT_AUDIO_RATE:
        if (len >= 3) {
            s_audio_rate = (uint16_t)(payload[1] | (payload[2] << 8));
            bt_stream_set_target_rate(s_audio_rate);
            ESP_LOGI(TAG, "A2DP rate %u Hz", (unsigned)s_audio_rate);
        }
        break;
    case LINK_EVT_FW_INFO:
        /* payload[0]=event, [1]=slot, [2]=flags, [3..34]=version. */
        if (len >= 3 + BT_AUDIO_U4_VERSION_MAX) {
            char version[BT_AUDIO_U4_VERSION_MAX];
            size_t n = strnlen((const char *)payload + 3,
                               BT_AUDIO_U4_VERSION_MAX);
            if (n >= sizeof(version)) n = sizeof(version) - 1;
            memcpy(version, payload + 3, n);
            version[n] = '\0';
            if (version[0]) {
                bt_audio_set_u4_version(version);
                ESP_LOGI(TAG, "U4 firmware %s (slot %u, flags 0x%02x)",
                         version, (unsigned)payload[1],
                         (unsigned)payload[2]);
            }
        }
        break;
    case LINK_EVT_WIFI_STATE:
        if (len >= 3)
            wifi_audio_link_state(payload[1], payload[2]);
        break;
    case LINK_EVT_WIFI_SCAN_RESULT: {
        /* [event][ssid_len][ssid 32][rssi][authmode] */
        if (len < 1 + 1 + LINK_WIFI_SSID_MAX + 2) break;
        const uint8_t *p = payload + 1;
        uint8_t ssid_len = p[0];
        if (ssid_len > LINK_WIFI_SSID_MAX) ssid_len = LINK_WIFI_SSID_MAX;
        char ssid[LINK_WIFI_SSID_MAX + 1];
        memcpy(ssid, p + 1, ssid_len);
        ssid[ssid_len] = '\0';
        int8_t rssi = (int8_t)p[1 + LINK_WIFI_SSID_MAX];
        uint8_t auth = p[2 + LINK_WIFI_SSID_MAX];
        wifi_audio_link_scan_add(ssid, ssid_len, rssi, auth);
        break;
    }
    case LINK_EVT_WIFI_CONNECTED: {
        if (len < 2) break;
        const uint8_t *p = payload + 1;
        uint8_t ssid_len = p[0];
        if (ssid_len > LINK_WIFI_SSID_MAX) ssid_len = LINK_WIFI_SSID_MAX;
        if (1 + 1 + ssid_len > len) ssid_len = (uint8_t)(len - 2);
        char ssid[LINK_WIFI_SSID_MAX + 1];
        memcpy(ssid, p + 1, ssid_len);
        ssid[ssid_len] = '\0';
        wifi_audio_link_connected(ssid, ssid_len);
        break;
    }
    case LINK_EVT_WIFI_DISCONNECTED:
        if (len >= 2) wifi_audio_link_disconnected(payload[1]);
        break;
    case LINK_EVT_DSH_CONNECTED:
        /* [event][conn][ip 4][port LE 2] */
        if (len >= 8) {
            uint16_t port = (uint16_t)(payload[6] | (payload[7] << 8));
            dsh_monitor_link_connected(payload[1], payload + 2, port);
        }
        break;
    case LINK_EVT_DSH_DATA:
        /* [event][conn][data...] */
        if (len >= 2)
            dsh_monitor_link_data(payload[1], payload + 2, len - 2);
        break;
    case LINK_EVT_DSH_CLOSED:
        if (len >= 3) dsh_monitor_link_closed(payload[1], payload[2]);
        break;
    case LINK_EVT_DSH_ACK:
        /* [event][conn][seq LE 2][status] */
        if (len >= 5) {
            uint16_t seq = (uint16_t)(payload[2] | (payload[3] << 8));
            dsh_monitor_link_ack(payload[1], seq, payload[4]);
        }
        break;
    case LINK_EVT_DSH_ERROR:
        if (len >= 2) dsh_monitor_link_error(payload[1]);
        break;
    default:
        ESP_LOGW(TAG, "unknown event %u", (unsigned)payload[0]);
        break;
    }
}

/**
 * @brief 把接收字节追加到流缓冲；溢出时丢弃整段并重新同步。
 *
 * 事件突发很小，正常不会触发。丢弃而不是覆盖前半段，避免把半个包
 * 当成下一包继续解析。
 */
static void rx_append(const uint8_t *data, size_t len)
{
    if (len > sizeof(s_rx_stream) - s_rx_len) {
        ESP_LOGW(TAG, "RX stream overflow, dropping %u bytes",
                 (unsigned)s_rx_len);
        s_rx_len = 0;
    }
    memcpy(s_rx_stream + s_rx_len, data, len);
    s_rx_len += len;
}

/**
 * @brief 从字节流中提取完整事件包。
 *
 * 每个 U4 包在 SDIO 上按 4 字节对齐填充，因此流中包起点始终对齐；
 * 但为了从丢字节/复位中恢复，遇到非法 magic/CRC 时逐字节前移重新
 * 寻找下一个 0xA5。
 */
static void rx_parse(void)
{
    size_t off = 0;
    while (s_rx_len - off >= LINK_HEADER_BYTES) {
        const uint8_t *p = s_rx_stream + off;
        if (p[0] != LINK_MAGIC) {
            ++off;
            continue;
        }
        uint16_t payload_len = (uint16_t)(p[2] | (p[3] << 8));
        if (payload_len > LINK_MAX_PAYLOAD) {
            ++off;
            continue;
        }
        size_t need = LINK_HEADER_BYTES + payload_len;
        size_t padded = (need + 3U) & ~(size_t)3U;
        if (s_rx_len - off < padded) break; /* 等下一个 SDIO 包补齐 */
        if (p[6] != link_crc_packet(p, p + LINK_HEADER_BYTES, payload_len)) {
            ++off;
            continue;
        }
        if (p[1] == LINK_MSG_EVENT)
            handle_event(p + LINK_HEADER_BYTES, payload_len);
        else
            ESP_LOGW(TAG, "unexpected RX type %u", (unsigned)p[1]);
        off += padded;
    }

    if (off) {
        memmove(s_rx_stream, s_rx_stream + off, s_rx_len - off);
        s_rx_len -= off;
    }
}

/** 取走 U4 当前已加载的全部事件字节。 */
static void rx_poll(void)
{
    for (;;) {
        uint32_t available = 0;
        if (bt_essl_get_rx_data_size(s_essl, &available, 0) != ESP_OK) return;
        if (!available) break;

        size_t want = available < sizeof(s_rx_chunk) ? available : sizeof(s_rx_chunk);
        size_t got = 0;
        esp_err_t err = bt_essl_get_packet(s_essl, s_rx_chunk, want, &got, 0);
        if ((err != ESP_OK && err != ESP_ERR_NOT_FINISHED) || got == 0) {
            if (err != ESP_ERR_NOT_FOUND)
                ESP_LOGW(TAG, "essl_get_packet: %s", esp_err_to_name(err));
            break;
        }
        rx_append(s_rx_chunk, got);
        /* Large DSH data events up to ~1 KB can arrive back-to-back; parse
         * after every chunk so s_rx_stream (4 KiB) never accumulates
         * multiple whole events before being drained. */
        rx_parse();
        if (got < want) break;
    }
}

/* ============================ 链路初始化 ============================ */

/* 释放 slot1 的 SDIO 资源。注意 sdmmc_card_init() 在
 * SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF 下会为 card->host.dma_aligned_buffer
 * 分配 512B 内部 DMA 缓冲；该缓冲既不会随 sdmmc_host_deinit_slot() 释放，
 * 也不会在释放 card 结构时自动回收。若不显式释放，每次链路关闭或打开
 * 失败重试都会永久泄漏 512B 内部 DMA 内存，长时间运行后导致 SD 卡读取
 * 与 U4 SDIO 同时因 sdmmc_allocate_aligned_buf/读缓冲 NO_MEM 而失效。 */
static void sdio_release_resources(void)
{
    if (s_essl) {
        essl_sdio_deinit_dev(s_essl);
        s_essl = NULL;
    }
    if (s_slot_inited) {
        sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_1);
        s_slot_inited = false;
    }
    if (s_card) {
        if (s_card->host.dma_aligned_buffer) {
            heap_caps_free(s_card->host.dma_aligned_buffer);
            s_card->host.dma_aligned_buffer = NULL;
        }
        heap_caps_free(s_card);
        s_card = NULL;
    }
}

static void link_close(void)
{
    atomic_store(&s_ready, false);
    bt_audio_link_set_ready(false);
    wifi_audio_link_set_ready(false);
    dsh_monitor_link_reset();
    dsh_tx_clear();
    s_hello_confirmed = false;
    s_wifi_cmd_sent = false;
    s_wifi_scan_req = false;
    s_applied_bt = false;
    s_scan_active = false;
    s_bt_state = LINK_BT_IDLE;
    s_connect_pending = false;
    s_media_streaming = false;
    s_media_state = LINK_MEDIA_IDLE;
    s_media_retry_us = 0;
    s_media_stop_retry_us = 0;
    s_media_retry_count = 0;
    s_last_pcm_us = 0;
    bt_stream_reset();
    s_rx_len = 0;
    s_proto_version = 0;
    s_fw_info_requested = false;
    s_send_failures = 0;
    s_reg_failures = 0;

    /* slot1 deinit 会改写共享 SDMMC 主机状态；与 slot0 的挂载/卸载和
     * 文件事务串行化，避免链路关闭时把正在进行的 SD 卡读取打断。 */
    if (sd_card_io_lock(portMAX_DELAY)) {
        sdio_release_resources();
        sd_card_io_unlock();
    } else {
        sdio_release_resources();
    }
}

/**
 * @brief 初始化 SDMMC slot1 与 ESSL；失败返回错误，由 worker 重试。
 *
 * 20 MHz 与 SD 卡使用的频率一致，避免共享 SDMMC 时钟被重新配置。
 * 4-bit、无卡检测，使用板上的外部上拉；GPIO 矩阵仅配置实际使用的
 * 6 根线，d4..d7 设为 NC，避免与 slot0 的 SD 卡引脚冲突。
 */
static esp_err_t link_open_inner(void)
{
    esp_err_t err;

    if (!s_card) {
        s_host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
        s_host.slot = SDMMC_HOST_SLOT_1;
        s_host.flags = SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;
        /* 10 MHz 对 PCM（约 1.5 Mbps）绰绰有余，同时降低 U4 SDIO
         * 引脚翻转电流，给 ALDO3 留出蓝牙峰值余量。 */
        s_host.max_freq_khz = 10000;

        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot.clk = BT_LINK_PIN_CLK;
        slot.cmd = BT_LINK_PIN_CMD;
        slot.d0 = BT_LINK_PIN_D0;
        slot.d1 = BT_LINK_PIN_D1;
        slot.d2 = BT_LINK_PIN_D2;
        slot.d3 = BT_LINK_PIN_D3;
        slot.d4 = GPIO_NUM_NC;
        slot.d5 = GPIO_NUM_NC;
        slot.d6 = GPIO_NUM_NC;
        slot.d7 = GPIO_NUM_NC;
        slot.cd = SDMMC_SLOT_NO_CD;
        slot.wp = SDMMC_SLOT_NO_WP;
        slot.width = 4;
        /* 板上应已有 10–90 kΩ SDIO 上拉；同时打开内部弱上拉作为调试
         * 兜底，不会改变 4-bit 选择或 U4 的 strapping（eFuse 已固定
         * VDD_SDIO=3.3 V）。 */
        slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        err = sdmmc_host_init();
        if (err != ESP_OK) return err;
        err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot);
        if (err != ESP_OK) return err;
        s_slot_inited = true;

        s_card = heap_caps_calloc(1, sizeof(*s_card),
                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_card) {
            sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_1);
            s_slot_inited = false;
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "SDIO host on slot1: CLK=18 CMD=19 D0..D3=14..17, 20 MHz 4-bit");
    }

    /* 任何一步失败都完整回滚 slot/card/DMA 缓冲，下一次重试从干净的
     * SDMMC 状态重新初始化，避免残留 card->host.dma_aligned_buffer。 */
    err = sdmmc_card_init(&s_host, s_card);
    if (err != ESP_OK) {
        sdio_release_resources();
        return err;
    }

    essl_sdio_config_t config = {
        .card = s_card,
        .recv_buffer_size = BT_LINK_RECV_BUFFER,
    };
    essl_handle_t handle = NULL;
    err = essl_sdio_init_dev(&handle, &config);
    if (err != ESP_OK) {
        sdio_release_resources();
        return err;
    }

    err = essl_init(handle, 1000);
    if (err != ESP_OK) {
        essl_sdio_deinit_dev(handle);
        sdio_release_resources();
        return err;
    }

    s_essl = handle;
    s_rx_len = 0;
    s_tx_seq = 1;
    s_scan_active = false;
    s_bt_state = LINK_BT_IDLE;
    s_connect_pending = false;
    s_send_failures = 0;
    s_reg_failures = 0;
    s_audio_rate = 0;
    s_media_streaming = false;
    s_media_state = LINK_MEDIA_IDLE;
    s_media_retry_us = 0;
    s_media_stop_retry_us = 0;
    s_media_retry_count = 0;
    s_last_pcm_us = 0;
    bt_stream_reset();
    s_last_hello_us = 0;
    s_last_reg_us = 0;
    s_last_u4_heap_us = 0;
    s_proto_version = 0;
    s_fw_info_requested = false;
    s_wifi_cmd_sent = false;
    s_wifi_scan_req = false;
    s_applied_bt = atomic_load(&s_enabled);
    dsh_tx_clear();

    /* 先读协议版本；U4 的 link_init 在 BT 初始化之前完成，正常情况下
     * 此时应为 1。版本不对不立即关闭链路，交给后续 HELLO/周期检查。 */
    uint8_t version = 0;
    esp_err_t verr = bt_essl_read_reg(handle, LINK_REG_VERSION, &version, 100);
    if (verr == ESP_OK && version == LINK_PROTO_VERSION)
        ESP_LOGI(TAG, "U4 SDIO slave detected, protocol v%u", (unsigned)version);
    else
        ESP_LOGW(TAG, "U4 version read failed/unexpected (%s, v%u)",
                 esp_err_to_name(verr), (unsigned)version);

    ESP_LOGI(TAG, "SDIO link open: int=%u/%u/%u dma=%u/%u psram=%u",
             (unsigned)heap_caps_get_free_size(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    send_hello();
    return ESP_OK;
}

/* 包住整个 slot1 初始化过程：sdmmc_host_init_slot()/sdmmc_card_init()/
 * essl_init() 中的时钟、位宽和命令不全部受 IDF 事务锁保护，必须与
 * slot0（SD 卡）文件访问及重挂载互斥。拿不到 SD 锁时返回 TIMEOUT，
 * 由 link_task 在后续重试，绝不能一边传 SD 卡数据一边重配 slot1。 */
static esp_err_t link_open(void)
{
    if (!sd_card_io_lock(pdMS_TO_TICKS(2000))) return ESP_ERR_TIMEOUT;
    esp_err_t err = link_open_inner();
    sd_card_io_unlock();
    return err;
}

/* ============================ 周期寄存器检查 ============================ */

/**
 * @brief 定期读版本/标志，发现 U4 复位或链路失效时退化为未就绪。
 *
 * 单次 CMD52 失败不关闭链路（可能只是瞬时 CRC），连续多次失败或版本
 * 变回 0 才认为 U4 重启，并重新握手。读取 flags 主要用于日志确认
 * HELLO 已让 U4 关闭测试音。
 */
static void link_mark_lost(const char *reason)
{
    if (!s_hello_confirmed && !atomic_load(&s_ready)) return;
    ESP_LOGW(TAG,
             "U4 link lost (%s); heap int=%u dma=%u psram=%u",
             reason ? reason : "unknown",
             (unsigned)heap_caps_get_free_size(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    atomic_store(&s_ready, false);
    bt_audio_link_set_ready(false);
    wifi_audio_link_set_ready(false);
    s_hello_confirmed = false;
    s_wifi_cmd_sent = false;
}

static void poll_registers(int64_t now)
{
    if (now - s_last_reg_us < (int64_t)BT_LINK_REG_POLL_MS * 1000) return;
    s_last_reg_us = now;

    uint8_t version = 0;
    esp_err_t err = bt_essl_read_reg(s_essl, LINK_REG_VERSION, &version, 100);
    if (err != ESP_OK || version != LINK_PROTO_VERSION) {
        ++s_reg_failures;
        ESP_LOGW(TAG, "U4 version read failed (%u/%u, v%u, %s)",
                 s_reg_failures, BT_LINK_REG_FAIL_LIMIT,
                 (unsigned)version, esp_err_to_name(err));
        /* 单次 CMD52 失败可能只是瞬时 CRC/总线切换；连续 3 次（约 1.5 秒）
         * 失败才认为 U4 复位/链路丢失。旧实现首次失败就清掉 Wi-Fi ready，
         * 会触发 DSH 断线、Wi-Fi 自动重连和 U4 套接字重建的连锁反应。 */
        if (s_reg_failures >= BT_LINK_REG_FAIL_LIMIT) {
            link_mark_lost("version read failed");
            /* 把重试基准设为当前时刻：主循环 1 秒后重发 HELLO，避免 0 值
             * 让重发条件永远不成立。 */
            s_last_hello_us = now;
        }
        return;
    }

    if (s_hello_confirmed) {
        uint8_t flags = 0;
        err = bt_essl_read_reg(s_essl, LINK_REG_FLAGS, &flags, 100);
        if (err != ESP_OK) {
            ++s_reg_failures;
            ESP_LOGW(TAG, "U4 flags read failed (%u/%u, %s)",
                     s_reg_failures, BT_LINK_REG_FAIL_LIMIT,
                     esp_err_to_name(err));
            if (s_reg_failures >= BT_LINK_REG_FAIL_LIMIT) {
                link_mark_lost("flags read failed");
                s_last_hello_us = now;
            }
            return;
        }
        if (!(flags & LINK_FLAG_HOST_PRESENT)) {
            /* host present 未置位说明 U4 没收到合法 HELLO，重试。 */
            s_hello_confirmed = false;
            s_last_hello_us = now;
        }
    }
    s_reg_failures = 0;

    /* U4 堆诊断每 5 秒读取一次（可选寄存器，旧 U4 固件全 0）。读取失败
     * 不计入版本/链路失败计数，避免额外诊断拖垮正常链路判定。 */
    if (now - s_last_u4_heap_us >= 5000000LL) {
        s_last_u4_heap_us = now;
        uint8_t free_kb = 0, min_kb = 0, largest_kb = 0;
        if (bt_essl_read_reg(s_essl, LINK_REG_U4_HEAP_FREE_KB, &free_kb, 100) == ESP_OK &&
            bt_essl_read_reg(s_essl, LINK_REG_U4_HEAP_MIN_KB, &min_kb, 100) == ESP_OK &&
            bt_essl_read_reg(s_essl, LINK_REG_U4_HEAP_LARGEST_KB, &largest_kb, 100) == ESP_OK) {
            if (free_kb || min_kb || largest_kb) {
                ESP_LOGI(TAG, "U4 heap free=%uKB min=%uKB largest=%uKB",
                         (unsigned)free_kb, (unsigned)min_kb,
                         (unsigned)largest_kb);
            }
        }
    }
}

/* ============================ 命令处理 ============================ */

static void handle_msg(const bt_link_msg_t *msg)
{
    bool enabled = atomic_load(&s_enabled);
    bool wifi_on = atomic_load(&s_wifi_enabled);

    switch (msg->cmd) {
    case BT_LINK_MSG_SCAN_START:
        if (!enabled) break;
        s_scan_active = true;
        if (s_hello_confirmed)
            send_cmd(LINK_CMD_SCAN_START, NULL, 0);
        break;
    case BT_LINK_MSG_SCAN_STOP:
        s_scan_active = false;
        if (s_hello_confirmed)
            send_cmd(LINK_CMD_SCAN_STOP, NULL, 0);
        break;
    case BT_LINK_MSG_CONNECT:
        if (!enabled) break;
        if (s_scan_active || s_bt_state == LINK_BT_DISCOVERING) {
            /* 不要在询问停止前发起 A2DP 连接；先停扫描并等待 U4 的
             * 非 DISCOVERING 状态事件，最多等 2 秒。 */
            if (s_hello_confirmed)
                send_cmd(LINK_CMD_SCAN_STOP, NULL, 0);
            s_scan_active = false;
            s_connect_pending = true;
            memcpy(s_pending_bda, msg->data, 6);
            s_stop_seen = false;
            int64_t now = esp_timer_get_time();
            s_connect_not_before_us = now + 100000;      /* 100 ms */
            s_connect_deadline_us = now + 2000000;       /* 2 s 兜底 */
        } else if (s_hello_confirmed) {
            send_cmd(LINK_CMD_CONNECT, msg->data, 6);
        }
        break;
    case BT_LINK_MSG_DISCONNECT:
        if (s_hello_confirmed)
            send_cmd(LINK_CMD_DISCONNECT, NULL, 0);
        break;
    case BT_LINK_MSG_MEDIA_START:
        if (!enabled) break;
        if (s_hello_confirmed) {
            send_cmd(LINK_CMD_MEDIA_START, NULL, 0);
            s_media_streaming = true;
            s_media_stop_retry_us = 0;
            s_media_retry_us = esp_timer_get_time() +
                               BT_LINK_MEDIA_START_RETRY_US;
        }
        break;
    case BT_LINK_MSG_MEDIA_STOP:
        if (s_hello_confirmed) {
            s_media_streaming = false;
            s_media_retry_us = 0;
            s_media_retry_count = 0;
            s_media_stop_retry_us = esp_timer_get_time() + 1000000LL;
            send_cmd(LINK_CMD_MEDIA_STOP, NULL, 0);
        }
        break;
    case BT_LINK_MSG_FORGET:
        if (s_hello_confirmed)
            send_cmd(LINK_CMD_FORGET, msg->data, 6);
        break;
    case BT_LINK_MSG_VOLUME: {
        uint8_t volume = msg->data[0] > 127 ? 127 : msg->data[0];
        s_volume_127 = volume;
        /* 没有 A2DP 连接时 AVRCP 音量命令无意义，等连接/推流时补发。 */
        if (enabled && s_hello_confirmed && bt_audio_is_connected()) {
            ESP_LOGI(TAG, "AVRCP volume %u", (unsigned)volume);
            send_cmd(LINK_CMD_VOLUME, &volume, 1);
        }
        break;
    }
    case BT_LINK_MSG_WIFI_SCAN_START:
        if (!wifi_on) break;
        s_wifi_scan_req = true;
        if (s_hello_confirmed && s_wifi_cmd_sent)
            send_cmd(LINK_CMD_WIFI_SCAN_START, NULL, 0);
        break;
    case BT_LINK_MSG_WIFI_SCAN_STOP:
        s_wifi_scan_req = false;
        if (s_hello_confirmed && s_wifi_cmd_sent)
            send_cmd(LINK_CMD_WIFI_SCAN_STOP, NULL, 0);
        break;
    case BT_LINK_MSG_WIFI_CONNECT:
        if (!wifi_on || !s_hello_confirmed || !s_wifi_cmd_sent) break;
        if (msg->len > BT_LINK_CMD_DATA_MAX) break;
        send_cmd(LINK_CMD_WIFI_CONNECT, msg->data, msg->len);
        break;
    case BT_LINK_MSG_WIFI_FORGET:
        if (s_hello_confirmed && s_wifi_cmd_sent)
            send_cmd(LINK_CMD_WIFI_FORGET, NULL, 0);
        break;
    case BT_LINK_MSG_DSH_TX_WAKE:
        drain_dsh_tx();
        break;
    default:
        break;
    }
}

/** 用户关闭蓝牙：停止搜索、断开连接和媒体流，但保持 SDIO 链路。 */
static void apply_disabled(void)
{
    s_scan_active = false;
    s_connect_pending = false;
    s_media_streaming = false;
    s_media_state = LINK_MEDIA_IDLE;
    s_media_retry_us = 0;
    s_media_stop_retry_us = 0;
    s_media_retry_count = 0;
    s_last_pcm_us = 0;
    bt_stream_reset();
    if (!s_hello_confirmed) return;
    send_cmd(LINK_CMD_SCAN_STOP, NULL, 0);
    send_cmd(LINK_CMD_MEDIA_STOP, NULL, 0);
    send_cmd(LINK_CMD_DISCONNECT, NULL, 0);
}

/**
 * @brief 按 U4 的 PCM credit 发送已重采样的 16-bit 立体声数据。
 *
 * credit 以 256 字节为单位，表示 U4 16 KiB PCM ring 的空闲空间。每轮
 * 最多读一次寄存器，然后连续发送到本次 credit 用完；下一轮再读。
 *
 * 媒体流启停也在这里统一管理：
 * - 连接后不主动推流；bt_stream 中积累到启动阈值才发 MEDIA_START。
 * - 连续 BT_LINK_MEDIA_IDLE_STOP_US 没有待发 PCM 时发 MEDIA_STOP，
 *   让 U4 暂停 AVDTP、保留 ACL，随后由 Bluedroid 的 A2DP idle 策略
 *   请求 sniff。
 * - U4 未确认 STARTED 时只在仍有 PCM 时重试；队列为空时不会无限重发
 *   MEDIA_START。
 */
static void send_pcm(int64_t now)
{
    if (!s_essl || !s_hello_confirmed || !bt_audio_is_connected()) {
        if (s_media_streaming) {
            send_cmd(LINK_CMD_MEDIA_STOP, NULL, 0);
            s_media_streaming = false;
            s_media_retry_us = 0;
            s_media_stop_retry_us = 0;
            s_media_retry_count = 0;
        }
        return;
    }

    size_t queued = bt_stream_queued();
    /* 队列里有数据就认为音频仍活跃。不能用“最近一次真正发送”计时：
     * U4 credit 短暂为 0 时数据会留在队列里，误停正在播放的流。 */
    if (queued) s_last_pcm_us = now;

    /* 空闲停流：PCM 队列耗尽并持续超过阈值后挂起 A2DP。U4 收到
     * LINK_CMD_MEDIA_STOP 会走 ESP_A2D_MEDIA_CTRL_SUSPEND，保留 ACL；
     * 之后 Bluedroid 的 A2DP idle 策略可以请求 sniff。 */
    if (s_media_streaming && queued == 0 &&
        now - s_last_pcm_us >= BT_LINK_MEDIA_IDLE_STOP_US) {
        send_cmd(LINK_CMD_MEDIA_STOP, NULL, 0);
        s_media_streaming = false;
        s_media_retry_us = 0;
        s_media_retry_count = 0;
        /* 停止命令可能丢失；1 秒后若 U4 仍报 STARTED 再补发一次。 */
        s_media_stop_retry_us = now + 1000000LL;
        ESP_LOGI(TAG, "A2DP media idle %lld ms; suspended (PCM queue empty)",
                 (long long)((now - s_last_pcm_us) / 1000));
    }

    /* 新音频到达：积累到最小块后再启动，避免单个小包造成 start/stop
     * 抖动。s_media_retry_us 同时承担“启动失败后至少等 700 ms 再试”的
     * 退避；空闲停流后它被清零，下一次播放可以立即启动。 */
    if (!s_media_streaming && queued >= BT_LINK_MEDIA_START_BYTES &&
        now >= s_media_retry_us) {
        send_cmd(LINK_CMD_MEDIA_START, NULL, 0);
        s_media_streaming = true;
        s_media_stop_retry_us = 0;
        s_media_retry_us = now + BT_LINK_MEDIA_START_RETRY_US;
        ESP_LOGI(TAG, "PCM pending (%u bytes); starting A2DP media",
                 (unsigned)queued);
    }

    /* U4 尚未确认 STARTED：只在仍有 PCM 时重试。无 PCM 时上面的空闲
     * 分支会停流，因此不会出现旧实现那种连接空闲时每 2 秒重发
     * MEDIA_START 的持续射频活动。 */
    if (s_media_streaming && s_media_state != LINK_MEDIA_STARTED &&
        queued && now >= s_media_retry_us) {
        send_cmd(LINK_CMD_MEDIA_START, NULL, 0);
        ++s_media_retry_count;
        s_media_retry_us = now +
            (s_media_retry_count < BT_LINK_MEDIA_FAST_RETRIES
                 ? BT_LINK_MEDIA_START_RETRY_US
                 : BT_LINK_MEDIA_SLOW_RETRY_US);
        ESP_LOGI(TAG, "media start retry %u (U4 state %d, queued=%u)",
                 s_media_retry_count, s_media_state, (unsigned)queued);
    }

    /* 停止命令可能因 SDIO 瞬时错误丢失；若 U4 仍报 STARTED 且队列持续
     * 为空，隔 1~2 秒补发一次，避免它继续编码静音。 */
    if (!s_media_streaming && queued == 0 &&
        s_media_state == LINK_MEDIA_STARTED && s_media_stop_retry_us &&
        now >= s_media_stop_retry_us) {
        send_cmd(LINK_CMD_MEDIA_STOP, NULL, 0);
        s_media_stop_retry_us = now + BT_LINK_MEDIA_SLOW_RETRY_US;
        ESP_LOGW(TAG, "A2DP media still STARTED with empty queue; stop retry");
    }

    if (queued >= 4U) {
        uint8_t credit = 0;
        if (bt_essl_read_reg(s_essl, LINK_REG_PCM_CREDIT, &credit, 50) == ESP_OK) {
            size_t allow = (size_t)credit * 256U;
            while (allow >= 16U) {
                size_t want = allow - LINK_HEADER_BYTES;
                if (want > 1016U) want = 1016U;
                want &= ~(size_t)3U;
                if (!want) break;

                size_t got = bt_stream_read(s_tx_buf + LINK_HEADER_BYTES, want);
                if (!got) break;

                link_header_t *hdr = (link_header_t *)s_tx_buf;
                hdr->magic = LINK_MAGIC;
                hdr->type = LINK_MSG_PCM;
                hdr->len = (uint16_t)got;
                hdr->seq = s_tx_seq++;
                hdr->flags = 0;
                hdr->crc = link_crc_packet(s_tx_buf,
                                           s_tx_buf + LINK_HEADER_BYTES, got);
                size_t total = LINK_HEADER_BYTES + got;
                size_t padded = (total + 3U) & ~(size_t)3U;
                if (padded > total) memset(s_tx_buf + total, 0, padded - total);

                if (bt_essl_send_packet(s_essl, s_tx_buf, padded, 50) != ESP_OK) {
                    ++s_send_failures;
                    break;
                }
                s_send_failures = 0;
                allow -= got;
                s_last_pcm_us = now;

            }
        }
    }

    /* 5 秒诊断：帮助区分“没有 PCM 生产者”和“U4 不消费导致丢帧”。 */
    if (now - s_pcm_diag_us > 5000000LL) {
        s_pcm_diag_us = now;
        if (s_media_streaming || bt_stream_queued())
            ESP_LOGI(TAG, "PCM queued=%u dropped=%u streaming=%d",
                     (unsigned)bt_stream_queued(),
                     (unsigned)bt_stream_dropped_bytes(),
                     s_media_streaming ? 1 : 0);
    }
}

static void link_task(void *arg)
{
    (void)arg;
    int64_t last_open_attempt = 0;

    /* P4 启动时 main 已经拉低 CHIP_PU。蓝牙默认关闭，因此 U4 保持
     * 复位；只有用户打开蓝牙后才释放 EN、等待其启动并重新初始化
     * SDIO。U4 的 VDD 仍由 ALDO3 供电，这里只控制 EN。 */
    s_u4_reset_us = esp_timer_get_time();
    s_u4_powered = false;
    s_link_open_after_us = 0;
    s_power_off_at_us = 0;
    if (!atomic_load(&s_enabled) && !atomic_load(&s_wifi_enabled) &&
        !atomic_load(&s_u4_ota_active))
        u4_power_hold_reset();

    for (;;) {
        bool bt_on = atomic_load(&s_enabled);
        bool wifi_on = atomic_load(&s_wifi_enabled);
        bool radio_on = bt_on || wifi_on;
        int64_t now = esp_timer_get_time();

        if (radio_on != s_applied_radio) {
            s_applied_radio = radio_on;
            if (radio_on) {
                /* 快速 off→on 时取消仍在等待的断电，链路无需重建。 */
                s_power_off_at_us = 0;
                if (!s_u4_powered) {
                    u4_power_release();
                    s_u4_powered = true;
                    /* U4 刚释放 CHIP_PU 时要经历 ROM/应用启动和 RF
                     * 初始化，先等它完成启动再探测 SDIO。 */
                    s_link_open_after_us = now + 1500000;
                    s_u4_reset_us = now;
                    last_open_attempt = 0;
                    ESP_LOGI(TAG, "U4 powered on; waiting for boot");
                }
            } else {
                /* 先在链路仍可用时通知 U4 停止媒体并断开 A2DP/AVRCP、
                 * 关闭 Wi-Fi，留 600ms 处理事件；之后关闭 SDIO 并拉低
                 * CHIP_PU。只动 EN，不关闭 ALDO3。 */
                apply_disabled();
                if (s_hello_confirmed && s_wifi_cmd_sent)
                    send_cmd(LINK_CMD_WIFI_DISABLE, NULL, 0);
                s_wifi_cmd_sent = false;
                s_wifi_scan_req = false;
                s_power_off_at_us = now + 600000;
                ESP_LOGI(TAG, "Radio off; U4 power-off in 600 ms");
            }
        }

        if (!radio_on) {
            /* 断电等待窗口内链路仍打开，继续处理事件；到期后关闭
             * SDIO 再把 U4 拉回复位。 */
            if (s_power_off_at_us && now >= s_power_off_at_us) {
                if (s_essl) link_close();
                if (s_u4_powered) {
                    u4_power_hold_reset();
                    s_u4_powered = false;
                }
                s_power_off_at_us = 0;
                s_link_open_after_us = 0;
                ESP_LOGI(TAG, "U4 powered off (CHIP_PU low)");
            }
            if (!s_essl) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }

        if (!s_essl) {
            /* 关闭状态或 U4 尚未释放时绝不探测 SDIO。 */
            if (!radio_on || !s_u4_powered) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            now = esp_timer_get_time();
            if (now < s_link_open_after_us) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (now - last_open_attempt >= (int64_t)BT_LINK_OPEN_RETRY_MS * 1000) {
                last_open_attempt = now;
                esp_err_t err = link_open();
                if (err != ESP_OK) {
                    if (now - s_last_open_log_us > 10000000LL) {
                        s_last_open_log_us = now;
                        ESP_LOGW(TAG, "Open U4 SDIO link failed: %s (retrying)",
                                 esp_err_to_name(err));
                    }
                    /* U4 持续无响应（典型为蓝牙初始化 Brownout 反复重启）
                     * 时给一次干净的 CHIP_PU 复位。1 秒低电平只复位 U4，
                     * 不关闭 ALDO3；复位后重新等待启动。 */
                    if (now - s_u4_reset_us > 10000000LL) {
                        ESP_LOGW(TAG, "U4 unresponsive for 10 s; pulsing CHIP_PU");
                        u4_power_pulse_reset(1000);
                        s_u4_reset_us = esp_timer_get_time();
                        s_link_open_after_us = s_u4_reset_us + 1500000;
                        last_open_attempt = s_u4_reset_us;
                    }
                } else {
                    s_u4_reset_us = now;
                    ESP_LOGI(TAG, "U4 SDIO link opened");
                }
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        /* 链路保持打开时的蓝牙/Wi-Fi 模式切换：先下发模式命令，再处理
         * 用户命令队列，保证 WIFI_DISABLE / WIFI_ENABLE 的顺序早于后续
         * SCAN_START / CONNECT，避免两套射频同时活动。 */
        if (s_hello_confirmed) {
            if (!bt_on && s_applied_bt) {
                apply_disabled();
                ESP_LOGI(TAG, "Bluetooth disabled; link kept for Wi-Fi");
            }
            if (!wifi_on && s_wifi_cmd_sent) {
                send_cmd(LINK_CMD_WIFI_DISABLE, NULL, 0);
                s_wifi_cmd_sent = false;
                s_wifi_scan_req = false;
                ESP_LOGI(TAG, "Wi-Fi disabled; radio released for Bluetooth");
            }
            if (wifi_on && !s_wifi_cmd_sent) {
                send_cmd(LINK_CMD_WIFI_ENABLE, NULL, 0);
                s_wifi_cmd_sent = true;
                if (s_wifi_scan_req)
                    send_cmd(LINK_CMD_WIFI_SCAN_START, NULL, 0);
                ESP_LOGI(TAG, "Wi-Fi enabled; Bluetooth stopped");
            }
            s_applied_bt = bt_on;
        }

        /* 先处理主机命令，减少打开设置页/点击设备后的延迟。 */
        bt_link_msg_t msg;
        while (xQueueReceive(s_queue, &msg, 0) == pdTRUE) handle_msg(&msg);
        drain_dsh_tx();

        esp_err_t err = essl_wait_int(s_essl, BT_LINK_WAIT_MS);
        if (err == ESP_OK) {
            uint32_t raw = 0, st = 0;
            if (bt_essl_get_intr(s_essl, &raw, &st, 0) == ESP_OK && raw)
                bt_essl_clear_intr(s_essl, raw, 0);
        }
        /* 即使没有中断也轮询一次，防止漏中断后事件滞留。 */
        rx_poll();

        now = esp_timer_get_time();

        /* 扫描停止后的待连接：优先等 U4 的非 DISCOVERING 状态事件，
         * 事件丢失则 2 秒后仍然尝试，避免 UI 永远停在 CONNECTING。 */
        if (s_connect_pending && s_hello_confirmed &&
            now >= s_connect_not_before_us &&
            (s_stop_seen || now >= s_connect_deadline_us)) {
            send_cmd(LINK_CMD_CONNECT, s_pending_bda, 6);
            s_connect_pending = false;
            ESP_LOGI(TAG, "discovery stopped, connecting now");
        }

        send_pcm(now);
        poll_registers(now);

        if (!s_hello_confirmed && s_last_hello_us &&
            now - s_last_hello_us > (int64_t)BT_LINK_HELLO_RETRY_MS * 1000) {
            send_hello();
        }

        if (s_reg_failures >= BT_LINK_MAX_SEND_FAILS ||
            s_send_failures >= BT_LINK_MAX_SEND_FAILS) {
            ESP_LOGW(TAG, "Too many SDIO errors, reopening link");
            link_close();
            last_open_attempt = 0;
        }
    }
}

/* ============================ 公共接口 ============================ */

esp_err_t bt_link_init(void)
{
    if (s_task) return ESP_OK;

    s_queue = xQueueCreate(8, sizeof(bt_link_msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    s_dsh_tx_q = xQueueCreate(BT_LINK_DSH_TX_SLOTS, sizeof(uint8_t));
    s_dsh_tx = heap_caps_calloc(BT_LINK_DSH_TX_SLOTS, sizeof(*s_dsh_tx),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    atomic_init(&s_dsh_tx_used, 0);
    if (!s_dsh_tx_q || !s_dsh_tx) {
        ESP_LOGW(TAG, "DSH link TX slots unavailable");
    }

    esp_err_t stream_ret = bt_stream_init();
    if (stream_ret != ESP_OK)
        ESP_LOGW(TAG, "Bluetooth PCM stream unavailable: %s",
                 esp_err_to_name(stream_ret));

    /* 栈放 PSRAM（TCB 仍在内部 RAM）：bt_link worker 只做 SDIO/ESSL、
     * 队列与转发，不访问 NVS/Flash/OTA；任务开机创建后常驻，不会退出。
     * 这样可释放 6 KiB 内部 RAM，并避免内部堆出现大块任务栈分配。 */
    BaseType_t ok = worker_task_create(link_task, "bt_link",
                                       BT_LINK_TASK_STACK, NULL,
                                       BT_LINK_TASK_PRIO, &s_task,
                                       tskNO_AFFINITY);
    if (ok != pdPASS) {
        worker_task_log_create_failure(TAG, "bt_link");
        vQueueDelete(s_queue);
        s_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void bt_link_set_enabled(bool enabled)
{
    atomic_store(&s_enabled, enabled);
}

void bt_link_set_wifi_enabled(bool enabled)
{
    atomic_store(&s_wifi_enabled, enabled);
}

bool bt_link_is_ready(void)
{
    return atomic_load(&s_ready);
}

void bt_link_u4_ota_set_active(bool active)
{
    atomic_store(&s_u4_ota_active, active);
}

static bool push_msg_ex(uint8_t cmd, const void *arg, uint8_t arg_len)
{
    if (!s_queue) return false;
    if (arg_len > BT_LINK_CMD_DATA_MAX) return false;
    bt_link_msg_t msg = {.cmd = cmd, .len = arg_len};
    if (arg && arg_len) memcpy(msg.data, arg, arg_len);
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, cmd %u dropped", (unsigned)cmd);
        return false;
    }
    return true;
}

static bool push_msg(uint8_t cmd, const uint8_t *bda)
{
    return push_msg_ex(cmd, bda, bda ? 6 : 0);
}

void bt_link_scan_start(void)
{
    (void)push_msg(BT_LINK_MSG_SCAN_START, NULL);
}

void bt_link_scan_stop(void)
{
    (void)push_msg(BT_LINK_MSG_SCAN_STOP, NULL);
}

esp_err_t bt_link_connect(const uint8_t bda[6])
{
    if (!bda) return ESP_ERR_INVALID_ARG;
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    if (!atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
    if (!push_msg(BT_LINK_MSG_CONNECT, bda)) return ESP_ERR_TIMEOUT;
    return ESP_OK;
}

void bt_link_disconnect(void)
{
    push_msg(BT_LINK_MSG_DISCONNECT, NULL);
}

void bt_link_media_start(void)
{
    push_msg(BT_LINK_MSG_MEDIA_START, NULL);
}

void bt_link_media_stop(void)
{
    push_msg(BT_LINK_MSG_MEDIA_STOP, NULL);
}

void bt_link_forget(const uint8_t bda[6])
{
    if (!bda) return;
    (void)push_msg(BT_LINK_MSG_FORGET, bda);
}

void bt_link_set_volume(uint8_t volume)
{
    if (!s_queue) return;
    uint8_t v = volume > 127 ? 127 : volume;
    (void)push_msg_ex(BT_LINK_MSG_VOLUME, &v, 1);
}

void bt_link_wifi_scan_start(void)
{
    (void)push_msg_ex(BT_LINK_MSG_WIFI_SCAN_START, NULL, 0);
}

void bt_link_wifi_scan_stop(void)
{
    (void)push_msg_ex(BT_LINK_MSG_WIFI_SCAN_STOP, NULL, 0);
}

esp_err_t bt_link_wifi_connect(const char *ssid, const char *password)
{
    if (!ssid) return ESP_ERR_INVALID_ARG;
    size_t sl = strnlen(ssid, LINK_WIFI_SSID_MAX + 1);
    size_t pl = password ? strnlen(password, LINK_WIFI_PASS_MAX + 1) : 0;
    if (sl == 0 || sl > LINK_WIFI_SSID_MAX || pl > LINK_WIFI_PASS_MAX)
        return ESP_ERR_INVALID_ARG;
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    if (!atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2 + LINK_WIFI_SSID_MAX + LINK_WIFI_PASS_MAX];
    buf[0] = (uint8_t)sl;
    buf[1] = (uint8_t)pl;
    memcpy(buf + 2, ssid, sl);
    if (pl) memcpy(buf + 2 + sl, password, pl);
    if (!push_msg_ex(BT_LINK_MSG_WIFI_CONNECT, buf, (uint8_t)(2 + sl + pl)))
        return ESP_ERR_TIMEOUT;
    return ESP_OK;
}

void bt_link_wifi_forget(void)
{
    (void)push_msg_ex(BT_LINK_MSG_WIFI_FORGET, NULL, 0);
}

esp_err_t bt_link_dsh_state(bool active, bool paired, bool pairing_open,
                            uint16_t tcp_port, const char *device_id,
                            const char *device_name)
{
    if (!atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
    if (!s_dsh_tx || !s_dsh_tx_q) return ESP_ERR_NO_MEM;
    size_t id_len = device_id ? strnlen(device_id, LINK_DSH_DEVICE_ID_MAX) : 0;
    size_t name_len = device_name ? strnlen(device_name, LINK_DSH_DEVICE_NAME_MAX) : 0;
    if (id_len > 255 || name_len > 255) return ESP_ERR_INVALID_ARG;
    size_t arg_len = 4 + id_len + 1 + name_len;
    if (arg_len > BT_LINK_DSH_ARG_MAX) return ESP_ERR_INVALID_ARG;
    int slot = dsh_tx_alloc(LINK_CMD_DSH_STATE);
    if (slot < 0) return ESP_ERR_TIMEOUT;
    bt_link_dsh_tx_t *t = &s_dsh_tx[slot];
    uint8_t flags = (active ? LINK_DSH_STATE_ACTIVE : 0) |
                    (paired ? LINK_DSH_STATE_PAIRED : 0) |
                    (pairing_open ? LINK_DSH_STATE_PAIRING_OPEN : 0);
    t->data[0] = flags;
    t->data[1] = (uint8_t)(tcp_port & 0xFF);
    t->data[2] = (uint8_t)(tcp_port >> 8);
    t->data[3] = (uint8_t)id_len;
    size_t off = 4;
    if (id_len) memcpy(t->data + off, device_id, id_len);
    off += id_len;
    t->data[off++] = (uint8_t)name_len;
    if (name_len) memcpy(t->data + off, device_name, name_len);
    off += name_len;
    esp_err_t err = dsh_tx_submit(slot, off);
    if (err != ESP_OK) return err;
    return ESP_OK;
}

esp_err_t bt_link_dsh_send(uint8_t conn_id, uint16_t seq,
                           const uint8_t *data, size_t len)
{
    if (!atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    if (len > LINK_DSH_DATA_MAX) return ESP_ERR_INVALID_ARG;
    if (!s_dsh_tx || !s_dsh_tx_q) return ESP_ERR_NO_MEM;
    int slot = dsh_tx_alloc(LINK_CMD_DSH_SEND);
    if (slot < 0) return ESP_ERR_TIMEOUT;
    bt_link_dsh_tx_t *t = &s_dsh_tx[slot];
    t->data[0] = conn_id;
    t->data[1] = (uint8_t)(seq & 0xFF);
    t->data[2] = (uint8_t)(seq >> 8);
    memcpy(t->data + 3, data, len);
    return dsh_tx_submit(slot, 3 + len);
}

esp_err_t bt_link_dsh_close(uint8_t conn_id)
{
    if (!atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
    if (!s_dsh_tx || !s_dsh_tx_q) return ESP_ERR_NO_MEM;
    int slot = dsh_tx_alloc(LINK_CMD_DSH_CLOSE);
    if (slot < 0) return ESP_ERR_TIMEOUT;
    s_dsh_tx[slot].data[0] = conn_id;
    return dsh_tx_submit(slot, 1);
}
