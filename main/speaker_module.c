/**
 * @file speaker_module.c
 * @brief 组合模块 MAX98357A 扬声器的存在状态（SD_MODE 固定常使能）。
 *
 * IO30/IO31 已改作 PDM 麦克风 DATA/CLK，本文件不配置任何 GPIO；I2S 通道/
 * DMA 仍由 audio_output 统一管理并与 CS43131 复用同一 TX channel。静音由
 * audio_output 的数字 PCM 增益和停止 BCLK 完成。
 */
#include "speaker_module.h"

#include <stdatomic.h>

#include "esp_log.h"

static const char *TAG = "speaker_module";

static atomic_bool s_present;
static atomic_bool s_enabled;

esp_err_t speaker_module_init(void)
{
    /* SD_MODE 由模块侧 634 kΩ 固定上拉到 3.3 V；MAX98357A 内部约 100 kΩ
     * 下拉，分压约 0.45 V，处于 B0~B1 门限之间，固定选择 (L/2+R/2) 常使能。
     * IO30(PDM DATA)/IO31(PDM CLK) 绝不能在这里配置为输出。 */
    atomic_store(&s_enabled, false);
    atomic_store(&s_present, true);
    ESP_LOGI(TAG, "MAX98357A combined speaker ready: DIN=IO27 BCLK=IO28(10k pull-up) "
                  "LRCLK=IO29, SD_MODE fixed 634k->3.3V (L/2+R/2, always enabled), "
                  "IO30/31 reserved for PDM mic, max 96kHz");
    return ESP_OK;
}

bool speaker_module_is_present(void)
{
    return atomic_load(&s_present);
}

esp_err_t speaker_module_set_enabled(bool enable)
{
    if (!atomic_load(&s_present)) return ESP_ERR_INVALID_STATE;
    /* 组合模块无 SD_MODE 控制脚：只更新逻辑状态，避免 audio_output 的
     * speaker_amp_set() 缓存误判；实际静音由 PCM 增益 0 + 停止 BCLK 完成。 */
    atomic_store(&s_enabled, enable);
    return ESP_OK;
}
