/**
 * @file speaker_module.h
 * @brief 麦克风+扬声器组合模块上的 MAX98357A I2S 扬声器部分。
 *
 * 组合模块由 module_manager 通过 IO28(BCLK) 上的 10 kΩ 上拉完成识别；
 * IO30/IO31 已改作 PDM 麦克风 DATA/CLK，因此本模块不再占用任何 GPIO：
 *   - IO27 = DIN，IO28 = BCLK，IO29 = LRCLK，P4 作为 I2S master；
 *   - SD_MODE 在模块上用 634 kΩ 固定上拉到 3.3 V，按 MAX98357A 手册
 *     选择 (Left/2 + Right/2) 单声道混合并保持常使能（内部 100 kΩ 下拉
 *     分压约 0.45 V，处于 B0~B1 门限之间）；没有软件硬件关断脚；
 *   - 静音/待机由 I2S 路径负责：PCM 数字增益设为 0，停止/切换路由时停止
 *     BCLK（MAX98357A 检测无时钟后自动进入 standby，输出高阻）。
 *
 * 本文件只维护存在/逻辑使能状态、引脚常量与采样率上限，不处理 PCM 解码、
 * 音量或 UI。
 */
#ifndef SPEAKER_MODULE_H
#define SPEAKER_MODULE_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 组合模块插座引脚：audio_output 仅在组合模块识别成功后配置 IO27~29 为
 * I2S 输出；摄像头模块下严禁触碰 IO27/IO29。IO28 同时是组合模块识别脚
 * （模块侧 10 kΩ 上拉）和 BCLK。IO30/IO31 属于麦克风 PDM DATA/CLK，本模块
 * 绝不配置。 */
#define SPEAKER_MODULE_I2S_DOUT_GPIO  27
#define SPEAKER_MODULE_I2S_BCLK_GPIO  28
#define SPEAKER_MODULE_I2S_LRCLK_GPIO 29
/* MAX98357A 支持的 LRCLK 上限为 96 kHz；176.4/192 kHz WAV 不能走扬声器，
 * 按项目“不静默重采样”原则由 audio_output 明确拒绝。 */
#define SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ 96000U

/**
 * @brief 初始化已由 module_manager 识别到的组合扬声器部分。
 *
 * 仅登记存在状态，不配置 IO27~IO31 任何 GPIO（IO27~29 留给 audio_output
 * 在创建/切换 I2S 通道时配置，IO30/31 留给 PDM 麦克风）。SD_MODE 由模块
 * 硬件固定为常使能；成功后 speaker_module_is_present() 返回 true，I2S 资源
 * 仍在首次播放时懒分配。
 */
esp_err_t speaker_module_init(void);

/** @brief 本次开机是否检测并成功初始化了组合扬声器部分（常量快照）。 */
bool speaker_module_is_present(void);

/**
 * @brief 记录逻辑输出使能状态（不再驱动 SD_MODE GPIO）。
 *
 * 组合模块 SD_MODE 已由 634 kΩ 固定上拉为 (L/2+R/2) 常使能，本函数只更新
 * 软件状态以兼容 audio_output 的增益/静音流程；真实静音由 audio_output 把
 * PCM 数字增益设为 0 并在停止时关闭 I2S BCLK（MAX98357A 自动 standby）。
 * 只能在 audio_output worker 中调用，不得在 ISR/LVGL 锁内调用。
 * 未检测到组合扬声器时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t speaker_module_set_enabled(bool enable);

#ifdef __cplusplus
}
#endif

#endif /* SPEAKER_MODULE_H */
