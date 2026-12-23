/**
 * @file wifi_audio.h
 * @brief P4 侧 Wi-Fi 应用层接口（UI / 设置与 U4 Wi-Fi 控制面的唯一接触面）。
 *
 * ESP32-P4 本身没有 Wi-Fi 射频，联网由 U4 协处理器通过现有 SDIO 链路
 * 完成；本模块只维护用户意图、扫描结果、连接状态和单个已保存网络，
 * 不直接调用 esp_wifi，也不访问 LVGL/Flash。
 *
 * 互斥：
 * - 蓝牙与 Wi-Fi 共用 U4 的 2.4 GHz 射频，应用层强制互斥：
 *   wifi_audio_set_enabled(true) 会先关闭蓝牙；
 *   bt_audio_set_enabled(true) 会先关闭 Wi-Fi。
 * - 两者都关闭时 bt_link worker 才会拉低 U4 CHIP_PU；任一打开都会保持
 *   U4 上电与 SDIO 链路。
 *
 * 持久化：
 * - 只保存最近一次成功连接的网络（SSID+密码），由现有 player_settings
 *   快照写入 NVS；连接成功（U4 报告获得 IP）后才更新保存记录。
 * - Wi-Fi 开关状态不持久化，上电默认关闭；打开后若已保存网络存在且
 *   链路就绪则自动连接。
 *
 * 线程模型：接口可从 LVGL 任务调用，内部用原子量+短临界区保护；返回
 * 设备/名称时复制到调用方缓冲区。UI 用 250ms 定时器轮询，不提供回调。
 */
#ifndef WIFI_AUDIO_H
#define WIFI_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_AUDIO_MAX_DEVICES 16
#define WIFI_AUDIO_SSID_LEN    32
#define WIFI_AUDIO_SSID_MAX    (WIFI_AUDIO_SSID_LEN + 1)
#define WIFI_AUDIO_PASS_LEN    64
#define WIFI_AUDIO_PASS_MAX    (WIFI_AUDIO_PASS_LEN + 1)

typedef enum {
    WIFI_AUDIO_STATE_OFF = 0,
    WIFI_AUDIO_STATE_ON,
    WIFI_AUDIO_STATE_SCANNING,
    WIFI_AUDIO_STATE_CONNECTING,
    WIFI_AUDIO_STATE_CONNECTED,
    WIFI_AUDIO_STATE_ERROR,
} wifi_audio_state_t;

typedef struct {
    char ssid[WIFI_AUDIO_SSID_MAX];
    int8_t rssi;
    uint8_t authmode;
} wifi_audio_device_t;

/** 初始化应用层状态机（不访问 SDIO/Wi-Fi）。上电默认关闭。 */
esp_err_t wifi_audio_init(void);

/** 记录 Wi-Fi 开关意图；打开时自动关闭蓝牙，关闭时保留已保存网络。 */
void wifi_audio_set_enabled(bool enabled);
bool wifi_audio_is_enabled(void);

/** 与 U4 的 SDIO 链路是否完成握手。 */
bool wifi_audio_link_ready(void);

/** 当前应用层状态（原子读取）。 */
wifi_audio_state_t wifi_audio_get_state(void);

/** 请求开始/停止扫描（仅打开且链路就绪时生效）。 */
void wifi_audio_scan_start(void);
void wifi_audio_scan_stop(void);

/** 复制扫描结果；返回实际数量。 */
size_t wifi_audio_get_devices(wifi_audio_device_t *out, size_t max);

/** 请求连接指定网络（SSID 1..32 字节，密码 0..64 字节）。 */
esp_err_t wifi_audio_connect(const char *ssid, const char *password);

/** 连接已保存网络；没有保存记录时返回 ESP_ERR_NOT_FOUND。 */
esp_err_t wifi_audio_connect_saved(void);

/** 当前是否已连接并获得 IP（状态栏/UI 只信该标志）。 */
bool wifi_audio_is_connected(void);

/** 复制当前已连接 SSID；未连接时写入空字符串。 */
size_t wifi_audio_get_connected_ssid(char *out, size_t size);

/** 读取/设置/清除已保存的唯一网络记录（仅 RAM；持久化由 player_settings）。 */
bool wifi_audio_get_saved(char *ssid, size_t ssid_size,
                          char *password, size_t pass_size);
void wifi_audio_set_saved(const char *ssid, const char *password);
void wifi_audio_forget_saved(void);

/* 以下由 bt_link worker 调用，只更新 RAM，不访问 LVGL/Flash。 */
void wifi_audio_link_set_ready(bool ready);
void wifi_audio_link_scan_clear(void);
void wifi_audio_link_scan_add(const char *ssid, size_t ssid_len,
                              int8_t rssi, uint8_t authmode);
void wifi_audio_link_state(uint8_t state, uint8_t reason);
void wifi_audio_link_connected(const char *ssid, size_t ssid_len);
void wifi_audio_link_disconnected(uint8_t reason);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_AUDIO_H */
