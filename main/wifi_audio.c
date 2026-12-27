/**
 * @file wifi_audio.c
 * @brief P4 Wi-Fi 应用层状态机：互斥、扫描结果、单网络记忆与自动连接。
 *
 * 分工：
 * - 本文件不包含 SDIO/协议栈代码；开关/请求向 bt_link 投递，U4 事件由
 *   bt_link worker 通过 wifi_audio_link_* 发布；
 * - 与 bt_audio 一样使用原子量+短互斥量保护 RAM 数据，不访问 LVGL/Flash；
 * - 已保存网络只在 U4 确认获得 IP（LINK_EVT_WIFI_CONNECTED）后由本次
 *   连接参数更新，随后由 player_settings 3 秒合并快照写入 NVS。
 */
#include "wifi_audio.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "bt_audio.h"
#include "bt_link.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "link_protocol.h"

static const char *TAG = "wifi_audio";

static atomic_int s_state = WIFI_AUDIO_STATE_OFF;
static atomic_bool s_enabled = false;
static atomic_bool s_link_ready = false;
static atomic_bool s_connected = false;
static atomic_bool s_scan_requested = false;
static atomic_bool s_initialized = false;

static SemaphoreHandle_t s_lock;
static wifi_audio_device_t s_devices[WIFI_AUDIO_MAX_DEVICES];
static size_t s_device_count;
static char s_connected_ssid[WIFI_AUDIO_SSID_MAX];

/* 已保存网络（单个）与本次连接目标。密码只保存在 RAM/NVS，不写日志。 */
static bool s_saved_valid;
static char s_saved_ssid[WIFI_AUDIO_SSID_MAX];
static char s_saved_pass[WIFI_AUDIO_PASS_MAX];
static bool s_pending_valid;
static char s_pending_ssid[WIFI_AUDIO_SSID_MAX];
static char s_pending_pass[WIFI_AUDIO_PASS_MAX];

static bool lock_data(void)
{
    return s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE;
}

static void unlock_data(void)
{
    xSemaphoreGive(s_lock);
}

static bool valid_ssid(const char *ssid)
{
    if (!ssid) return false;
    size_t n = strnlen(ssid, WIFI_AUDIO_SSID_MAX);
    return n > 0 && n <= WIFI_AUDIO_SSID_LEN;
}

static bool valid_pass(const char *pass)
{
    if (!pass) return false;
    return strnlen(pass, WIFI_AUDIO_PASS_MAX) <= WIFI_AUDIO_PASS_LEN;
}

/* ------------------------- 自动连接 ------------------------- */

static void try_auto_connect(void)
{
    if (!atomic_load(&s_enabled) || !atomic_load(&s_link_ready)) return;
    wifi_audio_state_t state = (wifi_audio_state_t)atomic_load(&s_state);
    if (state == WIFI_AUDIO_STATE_CONNECTED ||
        state == WIFI_AUDIO_STATE_CONNECTING)
        return;

    char ssid[WIFI_AUDIO_SSID_MAX] = {0};
    char pass[WIFI_AUDIO_PASS_MAX] = {0};
    bool valid = false;
    if (lock_data()) {
        valid = s_saved_valid;
        if (valid) {
            memcpy(ssid, s_saved_ssid, sizeof(ssid));
            memcpy(pass, s_saved_pass, sizeof(pass));
        }
        unlock_data();
    }
    if (!valid) return;

    if (lock_data()) {
        s_pending_valid = true;
        memcpy(s_pending_ssid, ssid, sizeof(s_pending_ssid));
        memcpy(s_pending_pass, pass, sizeof(s_pending_pass));
        unlock_data();
    }
    esp_err_t err = bt_link_wifi_connect(ssid, pass);
    if (err == ESP_OK) {
        atomic_store(&s_state, WIFI_AUDIO_STATE_CONNECTING);
        ESP_LOGI(TAG, "Auto-connecting saved Wi-Fi %s", ssid);
    } else {
        if (lock_data()) {
            s_pending_valid = false;
            unlock_data();
        }
        ESP_LOGW(TAG, "Auto-connect not started: %s", esp_err_to_name(err));
    }
}

/* ========================= 公共 UI 接口 ========================= */

esp_err_t wifi_audio_init(void)
{
    if (atomic_exchange(&s_initialized, true)) return ESP_OK;
    atomic_store(&s_state, WIFI_AUDIO_STATE_OFF);
    atomic_store(&s_enabled, false);
    atomic_store(&s_link_ready, false);
    atomic_store(&s_connected, false);
    atomic_store(&s_scan_requested, false);

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        atomic_store(&s_initialized, false);
        return ESP_ERR_NO_MEM;
    }
    s_device_count = 0;
    s_connected_ssid[0] = '\0';
    s_saved_valid = false;
    s_saved_ssid[0] = '\0';
    s_saved_pass[0] = '\0';
    s_pending_valid = false;
    s_pending_ssid[0] = '\0';
    s_pending_pass[0] = '\0';
    ESP_LOGI(TAG, "Wi-Fi facade initialized (off by default)");
    return ESP_OK;
}

void wifi_audio_set_enabled(bool enabled)
{
    if (!enabled) {
        atomic_store(&s_enabled, false);
        atomic_store(&s_state, WIFI_AUDIO_STATE_OFF);
        atomic_store(&s_scan_requested, false);
        atomic_store(&s_connected, false);
        bt_link_set_wifi_enabled(false);
        if (lock_data()) {
            s_device_count = 0;
            s_connected_ssid[0] = '\0';
            s_pending_valid = false;
            unlock_data();
        }
        ESP_LOGI(TAG, "Wi-Fi disabled by user");
        return;
    }
    if (atomic_load(&s_enabled)) return;

    /* 射频互斥：打开 Wi-Fi 前先关闭蓝牙（后端立即更新意图与 UI 状态，
     * U4 侧由 bt_link worker 发送断开/停扫命令并切换 Wi-Fi）。 */
    if (bt_audio_is_enabled()) bt_audio_set_enabled(false);
    if (atomic_exchange(&s_enabled, true)) return;

    atomic_store(&s_state, WIFI_AUDIO_STATE_ON);
    atomic_store(&s_scan_requested, false);
    if (lock_data()) {
        s_device_count = 0;
        s_connected_ssid[0] = '\0';
        s_pending_valid = false;
        unlock_data();
    }
    bt_link_set_wifi_enabled(true);
    ESP_LOGI(TAG, "Wi-Fi enabled by user");
    try_auto_connect();
    if (atomic_load(&s_scan_requested) && atomic_load(&s_link_ready)) {
        bt_link_wifi_scan_start();
        if (atomic_load(&s_state) == WIFI_AUDIO_STATE_ON)
            atomic_store(&s_state, WIFI_AUDIO_STATE_SCANNING);
    }
}

bool wifi_audio_is_enabled(void)
{
    return atomic_load(&s_enabled);
}

bool wifi_audio_link_ready(void)
{
    return atomic_load(&s_link_ready);
}

wifi_audio_state_t wifi_audio_get_state(void)
{
    return (wifi_audio_state_t)atomic_load(&s_state);
}

void wifi_audio_scan_start(void)
{
    if (!atomic_load(&s_enabled)) return;
    atomic_store(&s_scan_requested, true);
    if (lock_data()) {
        s_device_count = 0;
        unlock_data();
    }
    bt_link_wifi_scan_start();
    wifi_audio_state_t state = (wifi_audio_state_t)atomic_load(&s_state);
    if (atomic_load(&s_link_ready) && state != WIFI_AUDIO_STATE_CONNECTED &&
        state != WIFI_AUDIO_STATE_CONNECTING)
        atomic_store(&s_state, WIFI_AUDIO_STATE_SCANNING);
}

void wifi_audio_scan_stop(void)
{
    atomic_store(&s_scan_requested, false);
    bt_link_wifi_scan_stop();
    if (atomic_load(&s_state) == WIFI_AUDIO_STATE_SCANNING)
        atomic_store(&s_state, WIFI_AUDIO_STATE_ON);
}

size_t wifi_audio_get_devices(wifi_audio_device_t *out, size_t max)
{
    if (!out || !max) return 0;
    if (!lock_data()) return 0;
    size_t count = s_device_count < max ? s_device_count : max;
    if (count) memcpy(out, s_devices, count * sizeof(out[0]));
    unlock_data();
    return count;
}

esp_err_t wifi_audio_connect(const char *ssid, const char *password)
{
    if (!valid_ssid(ssid) || !valid_pass(password ? password : ""))
        return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&s_enabled)) return ESP_ERR_INVALID_STATE;
    if (!atomic_load(&s_link_ready)) return ESP_ERR_INVALID_STATE;
    if (!password) password = "";

    if (lock_data()) {
        s_pending_valid = true;
        snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%s", ssid);
        snprintf(s_pending_pass, sizeof(s_pending_pass), "%s", password);
        unlock_data();
    }
    esp_err_t err = bt_link_wifi_connect(ssid, password);
    if (err != ESP_OK) {
        if (lock_data()) {
            s_pending_valid = false;
            unlock_data();
        }
        return err;
    }
    atomic_store(&s_connected, false);
    if (lock_data()) {
        s_connected_ssid[0] = '\0';
        unlock_data();
    }
    atomic_store(&s_state, WIFI_AUDIO_STATE_CONNECTING);
    return ESP_OK;
}

esp_err_t wifi_audio_connect_saved(void)
{
    char ssid[WIFI_AUDIO_SSID_MAX];
    char pass[WIFI_AUDIO_PASS_MAX];
    if (!wifi_audio_get_saved(ssid, sizeof(ssid), pass, sizeof(pass)))
        return ESP_ERR_NOT_FOUND;
    return wifi_audio_connect(ssid, pass);
}

bool wifi_audio_is_connected(void)
{
    return atomic_load(&s_connected);
}

size_t wifi_audio_get_connected_ssid(char *out, size_t size)
{
    if (!out || !size) return 0;
    out[0] = '\0';
    if (!lock_data()) return 0;
    size_t len = strnlen(s_connected_ssid, sizeof(s_connected_ssid));
    if (len >= size) len = size - 1;
    memcpy(out, s_connected_ssid, len);
    out[len] = '\0';
    unlock_data();
    return len;
}

bool wifi_audio_get_saved(char *ssid, size_t ssid_size,
                          char *password, size_t pass_size)
{
    if (ssid && ssid_size) ssid[0] = '\0';
    if (password && pass_size) password[0] = '\0';
    if (!lock_data()) return false;
    bool valid = s_saved_valid;
    if (valid) {
        if (ssid && ssid_size)
            snprintf(ssid, ssid_size, "%s", s_saved_ssid);
        if (password && pass_size)
            snprintf(password, pass_size, "%s", s_saved_pass);
    }
    unlock_data();
    return valid;
}

void wifi_audio_set_saved(const char *ssid, const char *password)
{
    if (!ssid || !valid_ssid(ssid) || !valid_pass(password ? password : "")) {
        if (lock_data()) {
            s_saved_valid = false;
            s_saved_ssid[0] = '\0';
            s_saved_pass[0] = '\0';
            unlock_data();
        }
        return;
    }
    if (!password) password = "";
    if (lock_data()) {
        s_saved_valid = true;
        snprintf(s_saved_ssid, sizeof(s_saved_ssid), "%s", ssid);
        snprintf(s_saved_pass, sizeof(s_saved_pass), "%s", password);
        unlock_data();
    }
}

void wifi_audio_forget_saved(void)
{
    if (lock_data()) {
        s_saved_valid = false;
        s_saved_ssid[0] = '\0';
        s_saved_pass[0] = '\0';
        s_pending_valid = false;
        s_pending_ssid[0] = '\0';
        s_pending_pass[0] = '\0';
        unlock_data();
    }
    atomic_store(&s_connected, false);
    if (lock_data()) {
        s_connected_ssid[0] = '\0';
        unlock_data();
    }
    if (atomic_load(&s_enabled) && atomic_load(&s_link_ready)) {
        bt_link_wifi_forget();
        if (atomic_load(&s_state) == WIFI_AUDIO_STATE_CONNECTED ||
            atomic_load(&s_state) == WIFI_AUDIO_STATE_CONNECTING)
            atomic_store(&s_state, WIFI_AUDIO_STATE_ON);
    }
    ESP_LOGI(TAG, "Saved Wi-Fi forgotten");
}

/* ========================= U4 link 发布接口 ========================= */

void wifi_audio_link_set_ready(bool ready)
{
    atomic_store(&s_link_ready, ready);
    if (!ready) {
        /* 链路断开/U4 复位：旧连接不可信，清连接标志；用户意图保持打开，
         * 链路恢复后由 try_auto_connect 重新连接已保存网络。 */
        if (atomic_load(&s_enabled)) {
            atomic_store(&s_connected, false);
            if (lock_data()) {
                s_connected_ssid[0] = '\0';
                s_pending_valid = false;
                unlock_data();
            }
            if (atomic_load(&s_state) != WIFI_AUDIO_STATE_OFF)
                atomic_store(&s_state, WIFI_AUDIO_STATE_ON);
        }
        return;
    }
    if (!atomic_load(&s_enabled)) return;
    try_auto_connect();
    if (atomic_load(&s_scan_requested)) {
        bt_link_wifi_scan_start();
        wifi_audio_state_t state = (wifi_audio_state_t)atomic_load(&s_state);
        if (state == WIFI_AUDIO_STATE_ON)
            atomic_store(&s_state, WIFI_AUDIO_STATE_SCANNING);
    }
}

void wifi_audio_link_scan_clear(void)
{
    if (lock_data()) {
        s_device_count = 0;
        unlock_data();
    }
}

void wifi_audio_link_scan_add(const char *ssid, size_t ssid_len,
                              int8_t rssi, uint8_t authmode)
{
    if (!ssid || ssid_len == 0 || ssid_len > WIFI_AUDIO_SSID_LEN) return;
    char name[WIFI_AUDIO_SSID_MAX];
    memcpy(name, ssid, ssid_len);
    name[ssid_len] = '\0';
    if (!lock_data()) return;
    /* 同一 SSID 多个 AP：保留信号更强的 RSSI，不重复显示行。 */
    for (size_t i = 0; i < s_device_count; ++i) {
        if (strcmp(s_devices[i].ssid, name) == 0) {
            if (rssi > s_devices[i].rssi) s_devices[i].rssi = rssi;
            if (authmode) s_devices[i].authmode = authmode;
            unlock_data();
            return;
        }
    }
    if (s_device_count < WIFI_AUDIO_MAX_DEVICES) {
        wifi_audio_device_t *d = &s_devices[s_device_count++];
        memset(d, 0, sizeof(*d));
        memcpy(d->ssid, name, ssid_len);
        d->rssi = rssi;
        d->authmode = authmode;
    }
    unlock_data();
}

void wifi_audio_link_state(uint8_t state, uint8_t reason)
{
    (void)reason;
    if (!atomic_load(&s_enabled)) return;
    wifi_audio_state_t mapped = WIFI_AUDIO_STATE_ON;
    switch (state) {
    case LINK_WIFI_IDLE:     mapped = WIFI_AUDIO_STATE_OFF; break;
    case LINK_WIFI_ON:       mapped = WIFI_AUDIO_STATE_ON; break;
    case LINK_WIFI_SCANNING:
        /* 已连接时扫描只刷新列表，不把连接状态降级为“搜索中”。 */
        mapped = atomic_load(&s_connected) ? WIFI_AUDIO_STATE_CONNECTED
                                           : WIFI_AUDIO_STATE_SCANNING;
        break;
    case LINK_WIFI_CONNECTING: mapped = WIFI_AUDIO_STATE_CONNECTING; break;
    case LINK_WIFI_CONNECTED:  mapped = WIFI_AUDIO_STATE_CONNECTED; break;
    case LINK_WIFI_ERROR:      mapped = WIFI_AUDIO_STATE_ERROR; break;
    default: break;
    }
    if (mapped == WIFI_AUDIO_STATE_ERROR) {
        atomic_store(&s_connected, false);
        if (lock_data()) {
            s_connected_ssid[0] = '\0';
            unlock_data();
        }
    }
    atomic_store(&s_state, mapped);
}

void wifi_audio_link_connected(const char *ssid, size_t ssid_len)
{
    if (!ssid || ssid_len > WIFI_AUDIO_SSID_LEN) return;
    char name[WIFI_AUDIO_SSID_MAX];
    memcpy(name, ssid, ssid_len);
    name[ssid_len] = '\0';

    if (lock_data()) {
        memcpy(s_connected_ssid, name, ssid_len + 1);
        /* 连接成功后保存本次使用的网络信息（包含密码），供下次打开
         * Wi-Fi 自动连接；由 player_settings 快照写入 NVS。 */
        if (s_pending_valid) {
            s_saved_valid = true;
            memcpy(s_saved_ssid, s_pending_ssid, sizeof(s_saved_ssid));
            memcpy(s_saved_pass, s_pending_pass, sizeof(s_saved_pass));
            s_pending_valid = false;
        } else if (!s_saved_valid) {
            s_saved_valid = true;
            memcpy(s_saved_ssid, name, ssid_len + 1);
            s_saved_pass[0] = '\0';
        }
        unlock_data();
    }
    atomic_store(&s_connected, true);
    atomic_store(&s_state, WIFI_AUDIO_STATE_CONNECTED);
    ESP_LOGI(TAG, "Wi-Fi connected: %s", name);
}

void wifi_audio_link_disconnected(uint8_t reason)
{
    (void)reason;
    atomic_store(&s_connected, false);
    if (lock_data()) {
        s_connected_ssid[0] = '\0';
        unlock_data();
    }
    if (atomic_load(&s_state) == WIFI_AUDIO_STATE_CONNECTED)
        atomic_store(&s_state, WIFI_AUDIO_STATE_ON);
}
