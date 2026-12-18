/**
 * @file speaker_module.c
 * @brief MAX98357A 扬声器模块的 SD_MODE 控制与存在状态。
 *
 * 本文件不访问 I2S、DMA 或 SD：I2S 通道复用由 audio_output 统一管理，
 * 这样扬声器与 CS43131 共用同一 TX channel/DMA，不额外占用内部 DMA 内存。
 */
#include "speaker_module.h"

#include <stdatomic.h>

#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "speaker_module";

static atomic_bool s_present;
static atomic_bool s_enabled;

esp_err_t speaker_module_init(void)
{
    /* IO30 -> 634 kΩ -> SD_MODE；模块侧 SD_MODE 内部约 100 kΩ 下拉。
     * 先由 P4 输出低电平，确保识别后功放保持关闭，直到音频路由选中它。 */
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << SPEAKER_MODULE_SD_MODE_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = gpio_config(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD_MODE GPIO30 config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = gpio_set_level(SPEAKER_MODULE_SD_MODE_GPIO, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD_MODE GPIO30 low failed: %s", esp_err_to_name(ret));
        return ret;
    }
    atomic_store(&s_enabled, false);
    atomic_store(&s_present, true);
    ESP_LOGI(TAG, "MAX98357A speaker module ready: DIN=IO27 BCLK=IO28 LRCLK=IO29 "
                  "SD_MODE=IO30 (634k -> L/2+R/2, max 96kHz), amp shutdown");
    return ESP_OK;
}

bool speaker_module_is_present(void)
{
    return atomic_load(&s_present);
}

esp_err_t speaker_module_set_enabled(bool enable)
{
    if (!atomic_load(&s_present)) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = gpio_set_level(SPEAKER_MODULE_SD_MODE_GPIO, enable ? 1 : 0);
    if (ret == ESP_OK) {
        atomic_store(&s_enabled, enable);
        ESP_LOGI(TAG, "MAX98357A SD_MODE -> %s", enable ? "enabled (L/2+R/2)" : "shutdown");
    } else {
        ESP_LOGW(TAG, "SD_MODE GPIO30 -> %d failed: %s", enable ? 1 : 0,
                 esp_err_to_name(ret));
    }
    return ret;
}
