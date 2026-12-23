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

#ifdef __cplusplus
}
#endif

#endif /* U4_WIFI_H */
