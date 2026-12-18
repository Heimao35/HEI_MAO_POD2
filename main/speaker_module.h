/**
 * @file speaker_module.h
 * @brief 可插拔插座上的 MAX98357A I2S 扬声器模块。
 *
 * 模块识别由 module_manager 通过 IO31 上拉完成；本文件只负责已识别模块的
 * SD_MODE 使能脚控制、引脚常量与采样率上限，不处理 PCM 解码、音量或 UI。
 * MAX98357A 无 I2C 接口：
 *   - IO30 -> 634 kΩ -> SD_MODE：高电平且 3.3 V VDDIO 时位于 B1~B2 门限
 *     之间，选择 (Left/2 + Right/2) 单声道混合；低电平为 shutdown。
 *   - IO27 = DIN，IO28 = BCLK，IO29 = LRCLK，P4 作为 I2S master。
 */
#ifndef SPEAKER_MODULE_H
#define SPEAKER_MODULE_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 插座复用引脚（扬声器模块方案）；仅在 module_manager 判定为扬声器模块后
 * 才由 audio_output 配置为 I2S 输出，摄像头模块下严禁触碰 IO27/IO29。 */
#define SPEAKER_MODULE_I2S_DOUT_GPIO  27
#define SPEAKER_MODULE_I2S_BCLK_GPIO  28
#define SPEAKER_MODULE_I2S_LRCLK_GPIO 29
#define SPEAKER_MODULE_SD_MODE_GPIO   30
#define SPEAKER_MODULE_DETECT_GPIO    31
/* MAX98357A 支持的 LRCLK 上限为 96 kHz；176.4/192 kHz WAV 不能走扬声器，
 * 按项目“不静默重采样”原则由 audio_output 明确拒绝。 */
#define SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ 96000U

/**
 * @brief 初始化已由 module_manager 识别到的扬声器模块。
 *
 * 先把 SD_MODE(IO30) 配置为输出并拉低，保持功放 shutdown，等待真正需要
 * 扬声器输出时再使能，避免开机/切换时的爆音。IO27~IO29 留给 audio_output
 * 在创建/切换 I2S 通道时配置，本函数不驱动它们。
 * 成功后 speaker_module_is_present() 返回 true；I2S 资源仍在首次播放时懒分配。
 */
esp_err_t speaker_module_init(void);

/** @brief 本次开机是否检测并成功初始化了扬声器模块（常量快照）。 */
bool speaker_module_is_present(void);

/**
 * @brief 控制 MAX98357A 输出使能（SD_MODE 电平）。
 *
 * enable=true 拉高 IO30 选择 (L/2+R/2) 模式；enable=false 拉低进入 shutdown。
 * 只能在 audio_output worker 中调用，不得在 ISR/LVGL 锁内调用。
 * 未检测到模块时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t speaker_module_set_enabled(bool enable);

#ifdef __cplusplus
}
#endif

#endif /* SPEAKER_MODULE_H */
