/**
 * @file u4_wifi.c
 * @brief U4 Wi-Fi STA manager (scan / connect / DHCP / events over SDIO).
 *
 * The P4 has no Wi-Fi radio; the ESP32-U4WDH coprocessor owns the 2.4 GHz
 * radio shared by Classic Bluetooth and Wi-Fi. The P4 application enforces
 * mutual exclusion between Bluetooth and Wi-Fi; this manager additionally
 * stops/deinitializes Wi-Fi on LINK_CMD_WIFI_DISABLE so only one radio is
 * active at a time. Command handling and Wi-Fi/IP event handling both run in
 * the U4 application task (events are dispatched through bt_app_work_dispatch)
 * to avoid cross-task state races.
 */
#include "u4_wifi.h"

#include <stdatomic.h>
#include <string.h>

#include "bt_app_core.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "link_protocol.h"
#include "sdio_link.h"

static const char *TAG = "u4_wifi";

/* Limit TX power to 10 dBm (units 0.25 dBm): U4 is supplied by ALDO3 whose
 * rated current is modest and the Wi-Fi peak must not brown out the chip. */
#define U4_WIFI_MAX_TX_POWER_QDBM 40

#define U4_WIFI_SCAN_MAX 16

enum {
    U4_WIFI_EVT_KIND_WIFI = 0,
    U4_WIFI_EVT_KIND_IP = 1,
};

typedef struct {
    uint16_t kind;
    int32_t event_id;
    int32_t reason;
    uint32_t generation;
} u4_wifi_event_msg_t;

/* Runtime state, touched only by the U4 application task. */
static atomic_uint s_generation;
static atomic_bool s_connected_flag;
static esp_netif_t *s_sta_netif;
static bool s_env_ready;
static volatile bool s_wifi_inited;
static bool s_wifi_started;
static bool s_assoc;       /* STA associated (may not have IP yet) */
static bool s_got_ip;      /* DHCP complete; UI "connected" */
static bool s_session_active; /* a CONNECT command is being pursued */
static bool s_connecting;  /* trying to connect / waiting for IP */
static bool s_expect_disconnect_before_connect;
static bool s_scanning;
static bool s_scan_want_results;
static bool s_pending_scan;
static uint8_t s_retries;
static char s_target_ssid[LINK_WIFI_SSID_MAX + 1];
static uint8_t s_target_ssid_len;

/* Pending credentials: used while waiting for STA_START or after stopping an
 * in-progress scan before connecting. */
static bool s_pending_connect;
static char s_pending_ssid[LINK_WIFI_SSID_MAX + 1];
static uint8_t s_pending_ssid_len;
static char s_pending_pass[LINK_WIFI_PASS_MAX + 1];
static uint8_t s_pending_pass_len;

static esp_event_handler_instance_t s_wifi_handler;
static esp_event_handler_instance_t s_ip_handler;

static void wifi_event_task_cb(uint16_t event, void *param);
static void wifi_start_pending_connect(void);

static uint8_t current_state(void)
{
    if (s_got_ip) return LINK_WIFI_CONNECTED;
    if (s_connecting) return LINK_WIFI_CONNECTING;
    if (s_scanning) return LINK_WIFI_SCANNING;
    return LINK_WIFI_ON;
}

static void send_state(uint8_t state, uint8_t reason)
{
    link_send_wifi_state(state, reason);
}

static void report_current_state(uint8_t reason)
{
    send_state(current_state(), reason);
}

/* ------------------------------------------------------------------ */
/* Event callbacks: only snapshot the event and dispatch to app task. */
/* ------------------------------------------------------------------ */

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (base != WIFI_EVENT || !s_wifi_inited) return;
    u4_wifi_event_msg_t msg = {
        .kind = U4_WIFI_EVT_KIND_WIFI,
        .event_id = event_id,
        .reason = 0,
        .generation = atomic_load(&s_generation),
    };
    if (event_id == WIFI_EVENT_STA_DISCONNECTED && event_data) {
        const wifi_event_sta_disconnected_t *d =
            (const wifi_event_sta_disconnected_t *)event_data;
        msg.reason = d->reason;
    }
    (void)bt_app_work_dispatch(wifi_event_task_cb, 0, &msg,
                               sizeof(msg), NULL);
}

static void ip_event_handler(void *arg, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (base != IP_EVENT || event_id != IP_EVENT_STA_GOT_IP || !s_wifi_inited)
        return;
    u4_wifi_event_msg_t msg = {
        .kind = U4_WIFI_EVT_KIND_IP,
        .event_id = event_id,
        .reason = 0,
        .generation = atomic_load(&s_generation),
    };
    (void)bt_app_work_dispatch(wifi_event_task_cb, 0, &msg,
                               sizeof(msg), NULL);
}

/* ------------------------------------------------------------------ */
/* Application-task helpers */
/* ------------------------------------------------------------------ */

static void wifi_start_pending_connect(void)
{
    if (!s_pending_connect || !s_wifi_inited || !s_wifi_started) return;

    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    size_t sl = s_pending_ssid_len;
    size_t pl = s_pending_pass_len;
    if (sl > LINK_WIFI_SSID_MAX) sl = LINK_WIFI_SSID_MAX;
    if (pl > LINK_WIFI_PASS_MAX) pl = LINK_WIFI_PASS_MAX;
    memcpy(cfg.sta.ssid, s_pending_ssid, sl);
    memcpy(cfg.sta.password, s_pending_pass, pl);
    /* Open network has an empty password; otherwise accept WPA and newer
     * (threshold WPA_PSK) and allow PMF capable for WPA2/WPA3 APs. */
    cfg.sta.threshold.authmode = pl ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    memcpy(s_target_ssid, s_pending_ssid, sl);
    s_target_ssid[sl] = '\0';
    s_target_ssid_len = (uint8_t)sl;
    s_pending_connect = false;
    s_retries = 0;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config failed: %s", esp_err_to_name(err));
        s_session_active = false;
        s_connecting = false;
        send_state(LINK_WIFI_ERROR, 1);
        return;
    }
    s_session_active = true;
    s_connecting = true;
    bool was_connected = s_assoc || s_got_ip;
    s_got_ip = false;
    send_state(LINK_WIFI_CONNECTING, 0);

    if (was_connected) {
        /* Disconnect from the old AP first; STA_DISCONNECTED resumes. */
        s_expect_disconnect_before_connect = true;
        esp_err_t derr = esp_wifi_disconnect();
        if (derr != ESP_OK && derr != ESP_ERR_WIFI_NOT_CONNECT) {
            ESP_LOGW(TAG, "disconnect before connect: %s",
                     esp_err_to_name(derr));
            s_expect_disconnect_before_connect = false;
            err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "connect failed: %s", esp_err_to_name(err));
                s_session_active = false;
                s_connecting = false;
                send_state(LINK_WIFI_ERROR, 2);
            }
        }
    } else {
        err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "connect failed: %s", esp_err_to_name(err));
            s_session_active = false;
            s_connecting = false;
            send_state(LINK_WIFI_ERROR, 2);
        }
    }
}

static void report_scan_results(void)
{
    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) {
        esp_wifi_clear_ap_list();
        return;
    }
    uint16_t limit = num > U4_WIFI_SCAN_MAX ? U4_WIFI_SCAN_MAX : num;
    for (uint16_t i = 0; i < limit; ++i) {
        wifi_ap_record_t rec;
        if (esp_wifi_scan_get_ap_record(&rec) != ESP_OK) break;
        size_t len = strnlen((const char *)rec.ssid, LINK_WIFI_SSID_MAX);
        if (len == 0) continue; /* hide hidden/empty SSID entries */
        link_send_wifi_scan_result((const char *)rec.ssid, (uint8_t)len,
                                   rec.rssi, (uint8_t)rec.authmode);
    }
    /* esp_wifi_scan_get_ap_record() frees records one by one; release any
     * remaining records beyond our 16-entry UI limit. */
    if (num > limit) esp_wifi_clear_ap_list();
}

static void handle_scan_done(void)
{
    if (!s_wifi_inited) return;
    s_scanning = false;
    if (s_pending_connect) {
        wifi_start_pending_connect();
        return;
    }
    if (s_scan_want_results) {
        s_scan_want_results = false;
        report_scan_results();
    }
    report_current_state(0);
    if (s_pending_scan) {
        s_pending_scan = false;
        (void)u4_wifi_scan_start();
    }
}

static void handle_sta_disconnected(int32_t reason)
{
    s_assoc = false;
    s_got_ip = false;
    atomic_store(&s_connected_flag, false);
    if (!s_wifi_inited) return;

    if (s_expect_disconnect_before_connect && s_connecting) {
        s_expect_disconnect_before_connect = false;
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "reconnect after switch failed: %s",
                     esp_err_to_name(err));
            s_session_active = false;
            s_connecting = false;
            link_send_wifi_disconnected((uint8_t)reason);
            send_state(LINK_WIFI_ERROR, 3);
        }
        return;
    }

    if (!s_session_active) {
        s_connecting = false;
        link_send_wifi_disconnected((uint8_t)reason);
        report_current_state((uint8_t)reason);
        return;
    }

    link_send_wifi_disconnected((uint8_t)reason);
    bool retry = s_retries < 2 &&
                 reason != WIFI_REASON_AUTH_FAIL &&
                 reason != WIFI_REASON_NO_AP_FOUND &&
                 reason != WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT;
    if (retry) {
        ++s_retries;
        s_connecting = true;
        report_current_state((uint8_t)reason);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "retry connect failed: %s", esp_err_to_name(err));
            s_session_active = false;
            s_connecting = false;
            send_state(LINK_WIFI_ERROR, 4);
        }
        return;
    }
    s_session_active = false;
    s_connecting = false;
    s_pending_scan = false;
    ESP_LOGW(TAG, "Wi-Fi connect failed (reason %ld)", (long)reason);
    send_state(LINK_WIFI_ERROR, (uint8_t)reason);
}

static void handle_sta_start(void)
{
    s_wifi_started = true;
    ESP_LOGI(TAG, "Wi-Fi STA started");
    esp_err_t tx = esp_wifi_set_max_tx_power(U4_WIFI_MAX_TX_POWER_QDBM);
    if (tx != ESP_OK)
        ESP_LOGW(TAG, "set max tx power failed: %s", esp_err_to_name(tx));
    if (s_pending_connect) {
        wifi_start_pending_connect();
    } else if (s_pending_scan) {
        s_pending_scan = false;
        (void)u4_wifi_scan_start();
    }
}

static void handle_got_ip(void)
{
    if (!s_wifi_inited) return;
    s_assoc = true;
    s_got_ip = true;
    atomic_store(&s_connected_flag, true);
    s_connecting = false;
    s_session_active = true;
    s_expect_disconnect_before_connect = false;
    s_retries = 0;
    if (s_target_ssid_len == 0) {
        /* Fall back to the configured SSID if START race lost target copy. */
        wifi_config_t cfg;
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
            size_t n = strnlen((const char *)cfg.sta.ssid, LINK_WIFI_SSID_MAX);
            memcpy(s_target_ssid, cfg.sta.ssid, n);
            s_target_ssid[n] = '\0';
            s_target_ssid_len = (uint8_t)n;
        }
    }
    ESP_LOGI(TAG, "Wi-Fi connected to %s", s_target_ssid);
    link_send_wifi_connected(s_target_ssid, s_target_ssid_len);
    send_state(LINK_WIFI_CONNECTED, 0);
    if (s_pending_scan) {
        s_pending_scan = false;
        (void)u4_wifi_scan_start();
    }
}

static void wifi_event_task_cb(uint16_t event, void *param)
{
    (void)event;
    const u4_wifi_event_msg_t *msg = (const u4_wifi_event_msg_t *)param;
    if (!msg) return;
    if (msg->generation != atomic_load(&s_generation)) return;
    if (!s_wifi_inited) return;

    if (msg->kind == U4_WIFI_EVT_KIND_IP) {
        if (msg->event_id == IP_EVENT_STA_GOT_IP) handle_got_ip();
        return;
    }
    switch (msg->event_id) {
    case WIFI_EVENT_STA_START:
        handle_sta_start();
        break;
    case WIFI_EVENT_STA_CONNECTED:
        s_assoc = true;
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        handle_sta_disconnected(msg->reason);
        break;
    case WIFI_EVENT_SCAN_DONE:
        handle_scan_done();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Public command API (called from U4 app task) */
/* ------------------------------------------------------------------ */

static esp_err_t wifi_init_env_once(void)
{
    if (s_env_ready) return ESP_OK;
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop create: %s", esp_err_to_name(err));
        return err;
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_sta_netif) {
        ESP_LOGE(TAG, "create default STA netif failed");
        return ESP_FAIL;
    }
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL,
                                              &s_wifi_handler);
    if (err != ESP_OK) return err;
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              ip_event_handler, NULL,
                                              &s_ip_handler);
    if (err != ESP_OK) return err;
    s_env_ready = true;
    return ESP_OK;
}

esp_err_t u4_wifi_enable(void)
{
    if (s_wifi_inited) return ESP_OK;
    esp_err_t err = wifi_init_env_once();
    if (err != ESP_OK) {
        send_state(LINK_WIFI_ERROR, 0x10);
        return err;
    }
    atomic_fetch_add(&s_generation, 1);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        send_state(LINK_WIFI_ERROR, 0x11);
        return err;
    }
    s_wifi_inited = true;
    s_wifi_started = false;
    s_assoc = false;
    s_got_ip = false;
    atomic_store(&s_connected_flag, false);
    s_session_active = false;
    s_connecting = false;
    s_expect_disconnect_before_connect = false;
    s_scanning = false;
    s_scan_want_results = false;
    s_pending_scan = false;
    s_pending_connect = false;
    s_retries = 0;
    s_target_ssid[0] = '\0';
    s_target_ssid_len = 0;

    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set mode STA failed: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        s_wifi_inited = false;
        send_state(LINK_WIFI_ERROR, 0x12);
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        s_wifi_inited = false;
        send_state(LINK_WIFI_ERROR, 0x13);
        return err;
    }
    err = esp_wifi_set_max_tx_power(U4_WIFI_MAX_TX_POWER_QDBM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set max tx power failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Wi-Fi STA enabled (max TX %d dBm)",
             U4_WIFI_MAX_TX_POWER_QDBM / 4);
    send_state(LINK_WIFI_ON, 0);
    return ESP_OK;
}

void u4_wifi_disable(void)
{
    atomic_fetch_add(&s_generation, 1);
    if (s_wifi_inited) {
        if (s_scanning) {
            s_scan_want_results = false;
            (void)esp_wifi_scan_stop();
        }
        (void)esp_wifi_disconnect();
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED)
            ESP_LOGW(TAG, "esp_wifi_stop: %s", esp_err_to_name(err));
        err = esp_wifi_deinit();
        if (err != ESP_OK)
            ESP_LOGW(TAG, "esp_wifi_deinit: %s", esp_err_to_name(err));
    }
    s_wifi_inited = false;
    s_wifi_started = false;
    s_assoc = false;
    s_got_ip = false;
    atomic_store(&s_connected_flag, false);
    s_session_active = false;
    s_connecting = false;
    s_expect_disconnect_before_connect = false;
    s_scanning = false;
    s_scan_want_results = false;
    s_pending_scan = false;
    s_pending_connect = false;
    s_retries = 0;
    s_target_ssid[0] = '\0';
    s_target_ssid_len = 0;
    ESP_LOGI(TAG, "Wi-Fi STA disabled and deinitialized");
}

esp_err_t u4_wifi_scan_start(void)
{
    if (!s_wifi_inited) return ESP_ERR_INVALID_STATE;
    if (!s_wifi_started || s_connecting) {
        s_pending_scan = true;
        return ESP_OK;
    }
    if (s_scanning) return ESP_OK;
    /* NULL selects the driver defaults: active scan, hidden SSIDs off,
     * 120 ms active dwell per channel. */
    s_scan_want_results = true;
    s_pending_scan = false;
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) {
        s_scan_want_results = false;
        ESP_LOGW(TAG, "scan start failed: %s", esp_err_to_name(err));
        return err;
    }
    s_scanning = true;
    send_state(LINK_WIFI_SCANNING, 0);
    return ESP_OK;
}

void u4_wifi_scan_stop(void)
{
    s_pending_scan = false;
    if (!s_wifi_inited || !s_scanning) return;
    s_scan_want_results = false;
    s_scanning = false;
    (void)esp_wifi_scan_stop();
    report_current_state(0);
}

esp_err_t u4_wifi_connect(const char *ssid, uint8_t ssid_len,
                          const char *password, uint8_t pass_len)
{
    if (!ssid || ssid_len == 0 || ssid_len > LINK_WIFI_SSID_MAX ||
        pass_len > LINK_WIFI_PASS_MAX || (pass_len && !password))
        return ESP_ERR_INVALID_ARG;
    if (!s_wifi_inited) return ESP_ERR_INVALID_STATE;

    memcpy(s_pending_ssid, ssid, ssid_len);
    s_pending_ssid[ssid_len] = '\0';
    s_pending_ssid_len = ssid_len;
    if (pass_len) memcpy(s_pending_pass, password, pass_len);
    s_pending_pass[pass_len] = '\0';
    s_pending_pass_len = pass_len;
    s_pending_connect = true;

    if (s_scanning) {
        /* Stop the scan first; SCAN_DONE will start the pending connect. If
         * stopping fails (no scan active) start immediately instead. */
        s_scan_want_results = false;
        s_scanning = false;
        esp_err_t serr = esp_wifi_scan_stop();
        send_state(LINK_WIFI_CONNECTING, 0);
        if (serr != ESP_OK) wifi_start_pending_connect();
        return ESP_OK;
    }
    wifi_start_pending_connect();
    return ESP_OK;
}

bool u4_wifi_is_connected(void)
{
    return atomic_load(&s_connected_flag);
}

bool u4_wifi_is_enabled(void)
{
    return s_wifi_inited && s_wifi_started;
}

void *u4_wifi_get_netif(void)
{
    return s_sta_netif;
}

void u4_wifi_forget(void)
{
    bool active = s_assoc || s_got_ip || s_connecting;
    s_pending_connect = false;
    s_pending_scan = false;
    s_session_active = false;
    s_connecting = false;
    s_expect_disconnect_before_connect = false;
    s_retries = 0;
    if (!s_wifi_inited) return;
    if (s_wifi_started) {
        wifi_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        (void)esp_wifi_set_config(WIFI_IF_STA, &cfg);
    }
    if (active) {
        (void)esp_wifi_disconnect();
    } else {
        link_send_wifi_disconnected(0);
        send_state(LINK_WIFI_ON, 0);
    }
}
