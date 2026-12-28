/**
 * @file module_manager.c
 * @brief 扩展模块插座开机识别：IO28 组合模块上拉 / IO28 摄像头下拉。
 *
 * 识别只做一次，结果以原子变量保存。当前插座上的音频模块是
 * MAX98357A + SPK0838HT4H-1 组合模块：IO27/28/29 为功放 DIN/BCLK/LRCLK
 * （由 audio_output 使用），IO30/31 为 PDM DATA/CLK（由 microphone_module
 * 在录音时使用），SD_MODE 由模块侧 634 kΩ 固定拉高，不再占用 GPIO。
 * 摄像头模块下 IO27/IO29 保持完全不配置，IO28 只用于本次识别后释放。
 */
#include "module_manager.h"

#include <stdatomic.h>

#include "camera_module.h"
#include "microphone_module.h"
#include "speaker_module.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "module_manager";

#define MODULE_ID_CAMERA_GPIO GPIO_NUM_28

static atomic_bool s_initialized;
static atomic_int s_type = MODULE_TYPE_NONE;

static esp_err_t config_input_pull(gpio_num_t pin, bool pull_up, bool pull_down)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = pull_down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&cfg);
}

/* 识别结束后释放临时上下拉，避免与模块外部的上/下拉电阻形成持续分压。 */
static void release_input(gpio_num_t pin)
{
    if (config_input_pull(pin, false, false) != ESP_OK)
        ESP_LOGW(TAG, "IO%d release failed", (int)pin);
}

static esp_err_t probe_module(module_type_t *type)
{
    *type = MODULE_TYPE_NONE;

    /* 1) IO28 同时是组合模块的功放 BCLK 和识别脚：模块侧 10 kΩ 上拉
     * 到 3.3 V 会压过 P4 内部下拉，读到高电平即判定为组合模块。
     * 不再探测 IO31（原独立扬声器模块的上拉已取消，IO31 现为 PDM CLK）；
     * 摄像头模块的 IO28 有 10 kΩ 下拉，此阶段读到低电平。 */
    const gpio_num_t combo_id = (gpio_num_t)SPEAKER_MODULE_I2S_BCLK_GPIO;
    esp_err_t ret = config_input_pull(combo_id, false, true);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2)); /* 等内部下拉给悬空引脚放电稳定 */
    const int combo_level = gpio_get_level(combo_id);
    ESP_LOGI(TAG, "Boot ID: IO%d=%d (combined module BCLK pull-up)",
             (int)combo_id, combo_level);
    if (combo_level != 0) {
        release_input(combo_id);
        /* 先初始化两个子驱动：speaker_module_init 不再配置 IO30（现为
         * 麦克风 DATA 输入），microphone_module_init 只登记存在状态。 */
        ret = speaker_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Combined speaker init failed: %s",
                     esp_err_to_name(ret));
            return ret;
        }
        ret = microphone_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Combined microphone init failed: %s",
                     esp_err_to_name(ret));
            return ret;
        }
        *type = MODULE_TYPE_SPEAKER_MIC_COMBINED;
        return ESP_OK;
    }
    release_input(combo_id);

    /* 2) 最后测 IO28：摄像头模块 10 kΩ 下拉会压过 P4 内部上拉。 */
    ret = config_input_pull(MODULE_ID_CAMERA_GPIO, true, false);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2));
    const int camera_level = gpio_get_level(MODULE_ID_CAMERA_GPIO);
    ESP_LOGI(TAG, "Boot ID: IO%d=%d (camera pull-down)",
             (int)MODULE_ID_CAMERA_GPIO, camera_level);
    release_input(MODULE_ID_CAMERA_GPIO);
    if (camera_level == 0) {
        /* 摄像头模块不再自行检测 IO28，直接初始化 OV5647/VCM。 */
        ret = camera_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Camera module present but init failed: %s",
                     esp_err_to_name(ret));
            return ret;
        }
        if (camera_module_is_present()) {
            *type = MODULE_TYPE_CAMERA_OV5647;
        } else {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t module_manager_init(void)
{
    if (atomic_exchange(&s_initialized, true)) return ESP_OK;

    module_type_t type = MODULE_TYPE_NONE;
    esp_err_t ret = probe_module(&type);
    if (ret != ESP_OK) type = MODULE_TYPE_NONE;
    atomic_store(&s_type, (int)type);
    if (ret == ESP_OK) {
        if (type == MODULE_TYPE_NONE)
            ESP_LOGI(TAG, "No expansion module detected (ID pins idle)");
        else
            ESP_LOGI(TAG, "Expansion module detected: %s", module_manager_type_name(type));
    }
    return ret;
}

module_type_t module_manager_get_type(void)
{
    return (module_type_t)atomic_load(&s_type);
}

bool module_manager_is(module_type_t type)
{
    return module_manager_get_type() == type;
}

const char *module_manager_type_name(module_type_t type)
{
    switch (type) {
    case MODULE_TYPE_CAMERA_OV5647:
        return "camera OV5647";
    case MODULE_TYPE_SPEAKER_MIC_COMBINED:
        return "combined MAX98357A + SPK0838HT4H-1";
    default:
        return "none";
    }
}
