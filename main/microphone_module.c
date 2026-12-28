/**
 * @file microphone_module.c
 * @brief SPK0838HT4H-1 PDM 麦克风驱动（PDM RX -> 硬件 PDM2PCM）。
 *
 * 参考 ESP-IDF v5.5.4 examples/peripherals/i2s/i2s_basic/i2s_pdm 与
 * driver/i2s_pdm.h：
 *   - SELECT 在模块上接地 -> 麦克风占用左声道，驱动使用 MONO + LEFT slot；
 *   - ESP32-P4 支持 PDM2PCM（SOC_I2S_SUPPORTS_PDM2PCM=1），可直接读取 16-bit
 *     PCM，无需软件位流滤波；
 *   - PDM RX 硬件只能注册在 I2S_NUM_0，不能使用 I2S_NUM_AUTO（避免分配到
 *     I2S1/I2S2 后初始化失败）。
 *
 * 本文件属于 MAX98357A + SPK0838HT4H-1 组合模块：IO28(BCLK) 上 10 kΩ 上拉
 * 兼作组合模块识别，IO31(CLK)/IO30(DATA) 由本驱动使用；不触碰扬声器
 * DIN/LRCLK 或 SD_MODE。不处理录音业务/UI/文件写入。
 */
#include "microphone_module.h"

#include <stdatomic.h>

#include "driver/i2s_pdm.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "microphone_module";

/* PDM 时钟 = 采样率 * 64（I2S_PDM_DSR_8S 下采样因子）；16 kHz 对应
 * 1.024 MHz。若后续更改采样率，需保持在 SPK0838HT4H-1 手册允许范围内。 */
static i2s_chan_handle_t s_rx;
static atomic_bool s_initialized;
static atomic_bool s_present;
static atomic_bool s_running;

esp_err_t microphone_module_init(void)
{
    if (atomic_exchange(&s_initialized, true)) {
        return ESP_OK;
    }
    atomic_store(&s_running, false);
    atomic_store(&s_present, true);
    ESP_LOGI(TAG, "SPK0838HT4H-1 PDM microphone module ready: DATA=IO%d CLK=IO%d "
                  "SELECT=GND (left), %u Hz mono %u-bit; PDM RX on I2S0 starts on demand",
             MICROPHONE_MODULE_DATA_GPIO, MICROPHONE_MODULE_CLK_GPIO,
             (unsigned)MICROPHONE_MODULE_SAMPLE_RATE_HZ,
             (unsigned)MICROPHONE_MODULE_BITS);
    return ESP_OK;
}

bool microphone_module_is_present(void)
{
    return atomic_load(&s_present);
}

bool microphone_module_is_running(void)
{
    return atomic_load(&s_running);
}

esp_err_t microphone_module_start(void)
{
    if (!atomic_load(&s_present)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_rx) {
        if (atomic_load(&s_running)) {
            return ESP_OK;
        }
        esp_err_t ret = i2s_channel_enable(s_rx);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "PDM RX enable failed: %s", esp_err_to_name(ret));
            return ret;
        }
        atomic_store(&s_running, true);
        return ESP_OK;
    }

    /* PDM RX 仅硬件支持 I2S0；显式指定端口，不交由 AUTO 选择。 */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* 4 x 240 帧（16 kHz 下共 60 ms）足够吸收读取调度抖动，同时比默认
     * 6 个描述符少占约 1 KiB 内部 DMA（项目内部 DMA 余量较紧）。 */
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 240;

    esp_err_t ret = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PDM RX channel create on I2S0 failed: %s", esp_err_to_name(ret));
        s_rx = NULL;
        return ret;
    }

    const i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(MICROPHONE_MODULE_SAMPLE_RATE_HZ),
        /* SELECT 接地 -> 左声道；宏选择 I2S_PDM_SLOT_LEFT，PCM 16-bit，
         * 默认开启 35.5 Hz 高通滤波，放大倍数 1。 */
        .slot_cfg = I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                           I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = (gpio_num_t)MICROPHONE_MODULE_CLK_GPIO,
            .dins = {
                (gpio_num_t)MICROPHONE_MODULE_DATA_GPIO,
                I2S_GPIO_UNUSED,
                I2S_GPIO_UNUSED,
                I2S_GPIO_UNUSED,
            },
            .invert_flags = {
                .clk_inv = false,
            },
        },
    };

    ret = i2s_channel_init_pdm_rx_mode(s_rx, &pdm_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PDM RX init failed: %s", esp_err_to_name(ret));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return ret;
    }

    ret = i2s_channel_enable(s_rx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PDM RX enable failed: %s", esp_err_to_name(ret));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return ret;
    }

    atomic_store(&s_running, true);
    ESP_LOGI(TAG, "PDM RX started: I2S0 CLK=IO%d DATA=IO%d, %u Hz mono 16-bit "
                  "(SELECT=GND left slot)",
             MICROPHONE_MODULE_CLK_GPIO, MICROPHONE_MODULE_DATA_GPIO,
             (unsigned)MICROPHONE_MODULE_SAMPLE_RATE_HZ);
    return ESP_OK;
}

esp_err_t microphone_module_read(void *pcm, size_t max_bytes, size_t *bytes_read,
                                 uint32_t timeout_ms)
{
    if (!atomic_load(&s_present) || !s_rx || !atomic_load(&s_running)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pcm || !bytes_read || max_bytes == 0 ||
        (max_bytes % sizeof(int16_t)) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *bytes_read = 0;
    return i2s_channel_read(s_rx, pcm, max_bytes, bytes_read,
                            pdMS_TO_TICKS(timeout_ms));
}

esp_err_t microphone_module_stop(void)
{
    if (!s_rx) {
        atomic_store(&s_running, false);
        return ESP_OK;
    }

    esp_err_t first_err = ESP_OK;
    if (atomic_load(&s_running)) {
        esp_err_t ret = i2s_channel_disable(s_rx);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "PDM RX disable failed: %s", esp_err_to_name(ret));
            first_err = ret;
        }
        atomic_store(&s_running, false);
    }

    esp_err_t ret = i2s_del_channel(s_rx);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "PDM RX channel delete failed: %s", esp_err_to_name(ret));
        if (first_err == ESP_OK) first_err = ret;
    }
    s_rx = NULL;
    ESP_LOGI(TAG, "PDM RX stopped (I2S0 channel/DMA released)");
    return first_err;
}
