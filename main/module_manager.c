/**
 * @file module_manager.c
 * @brief 扩展模块插座开机识别：IO31 扬声器上拉 / IO28 麦克风上拉 / IO28 摄像头下拉。
 *
 * 识别只做一次，结果以原子变量保存。IO27/IO28/IO29/IO30 在扬声器模块下
 * 由 audio_output/speaker_module 使用；摄像头模块下 IO27/IO29 保持完全不
 * 配置（模块硬件已断开并本地固定），IO28 只用于本次识别后释放；麦克风
 * 模块下 IO30/IO31 由 microphone_module 的 PDM RX 驱动在启动录音时使用，
 * IO28 只用于本次识别后释放。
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
    const gpio_num_t speaker_id = (gpio_num_t)SPEAKER_MODULE_DETECT_GPIO;

    /* 1) 先测扬声器识别脚 IO31：内部下拉提供默认低电平，模块外部上拉
     * 必须能够压过内部下拉，否则说明上拉过弱/模块未插入。先判扬声器可
     * 保证不会把 IO28 当摄像头检测脚配置时误判扬声器模块的 BCLK。 */
    esp_err_t ret = config_input_pull(speaker_id, false, true);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2)); /* 等内部下拉给悬空引脚放电稳定 */
    const int speaker_level = gpio_get_level(speaker_id);
    ESP_LOGI(TAG, "Boot ID: IO%d=%d (speaker pull-up)", SPEAKER_MODULE_DETECT_GPIO, speaker_level);
    if (speaker_level != 0) {
        release_input(speaker_id);
        ret = speaker_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Speaker module present but init failed: %s", esp_err_to_name(ret));
            return ret;
        }
        *type = MODULE_TYPE_SPEAKER_MAX98357;
        return ESP_OK;
    }
    release_input(speaker_id);

    /* 2) 再测麦克风识别脚 IO28：麦克风模块外部上拉会压过 P4 内部下拉。
     * 悬空/摄像头模块（10 kΩ 下拉）在内部下拉下都读到低电平；扬声器模块
     * 已在上一步返回，其 IO28(BCLK) 不会被这里误判。 */
    const gpio_num_t mic_id = (gpio_num_t)MICROPHONE_MODULE_DETECT_GPIO;
    ret = config_input_pull(mic_id, false, true);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2));
    const int mic_level = gpio_get_level(mic_id);
    ESP_LOGI(TAG, "Boot ID: IO%d=%d (microphone pull-up)", MICROPHONE_MODULE_DETECT_GPIO, mic_level);
    if (mic_level != 0) {
        release_input(mic_id);
        ret = microphone_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Microphone module present but init failed: %s", esp_err_to_name(ret));
            return ret;
        }
        *type = MODULE_TYPE_MICROPHONE_SPK0838;
        return ESP_OK;
    }
    release_input(mic_id);

    /* 3) 最后测 IO28：摄像头模块 10 kΩ 下拉会压过 P4 内部上拉。 */
    ret = config_input_pull(MODULE_ID_CAMERA_GPIO, true, false);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2));
    const int camera_level = gpio_get_level(MODULE_ID_CAMERA_GPIO);
    ESP_LOGI(TAG, "Boot ID: IO%d=%d (camera pull-down)", (int)MODULE_ID_CAMERA_GPIO, camera_level);
    release_input(MODULE_ID_CAMERA_GPIO);
    if (camera_level == 0) {
        /* 摄像头模块不再自行检测 IO28，直接初始化 OV5647/VCM。 */
        ret = camera_module_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Camera module present but init failed: %s", esp_err_to_name(ret));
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
    case MODULE_TYPE_CAMERA_OV5647:      return "camera OV5647";
    case MODULE_TYPE_SPEAKER_MAX98357:   return "speaker MAX98357A";
    case MODULE_TYPE_MICROPHONE_SPK0838: return "microphone SPK0838HT4H-1";
    default:                             return "none";
    }
}
