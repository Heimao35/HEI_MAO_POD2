/**
 * @file u4_wifi.h
 * @brief U4 Wi-Fi STA manager for the P4 SDIO link.
 *
 * All entry points are called from the U4 Bluetooth application task (the
 * link command handler); Wi-Fi event callbacks are forwarded to the same task
 * through bt_app_work_dispatch so Wi-Fi state has a single owner. The manager
 * initializes Wi-Fi lazily on LINK_CMD_WIFI_ENABLE and deinitializes it on
 * LINK_CMD_WIFI_DISABLE to keep RAM/radio available for Classic Bluetooth.
 */
#ifndef U4_WIFI_H
#define U4_WIFI_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t u4_wifi_enable(void);
void u4_wifi_disable(void);
esp_err_t u4_wifi_scan_start(void);
void u4_wifi_scan_stop(void);
esp_err_t u4_wifi_connect(const char *ssid, uint8_t ssid_len,
                          const char *password, uint8_t pass_len);
void u4_wifi_forget(void);

/** 当前 STA 是否已获取 IP（供 U4 DSH 网络服务判断是否可用）。 */
bool u4_wifi_is_connected(void);

/** Wi-Fi 驱动是否处于已启用/已启动状态（用于内存诊断日志门控）。 */
bool u4_wifi_is_enabled(void);

/** U4 内部拿到 STA netif 句柄（仅供同 Wi-Fi 栈任务查询；未初始化返回 NULL）。 */
void *u4_wifi_get_netif(void);

#ifdef __cplusplus
}
#endif

#endif /* U4_WIFI_H */
