/**
 * @file microphone_module.h
 * @brief 组合模块上的 SPK0838HT4H-1 PDM 数字 MEMS 麦克风驱动。
 *
 * 当前扩展模块是 MAX98357A 扬声器 + SPK0838HT4H-1 麦克风组合模块；
 * 本文件负责其中的 PDM RX 驱动（ESP32-P4 硬件 PDM-to-PCM 转换）。当前
 * 阶段不实现录音业务、UI 或音频路由，仅提供已初始化好的驱动入口。
 *
 * 模块引脚（与 MAX98357A 共用插座/同一模块）：
 *   - IO30 = DATA（麦克风输出，接 P4 I2S PDM RX 数据输入）；
 *   - IO31 = CLK（P4 输出 PDM 时钟）；
 *   - SELECT 在模块上直接接地 -> 左声道（PDM clock 下降沿更新数据）；
 *   - IO28 是扬声器 BCLK，同时模块侧 10 kΩ 上拉用于开机识别；由
 *     module_manager 临时内部下拉读取高电平判定为组合模块。
 *
 * 乐鑫 ESP-IDF v5.5.4 的 PDM RX 示例（peripherals/i2s/i2s_basic/i2s_pdm）
 * 说明非 ESP32-S3 芯片的 PDM 麦克风正是 SELECT 下拉、CLK/DATA 接对应引脚，
 * 单声道模式选择 LEFT slot。SPK0838HT4H-1 数据手册要求外部提供 PDM 时钟；
 * 本驱动按 16 kHz 单声道 16-bit PCM 配置，硬件 PDM 时钟为 1.024 MHz。
 *
 * 资源说明：I2S PDM RX 硬件只能注册在 I2S_NUM_0（ESP-IDF 驱动限制），
 * 因此组合模块检测成功后 audio_output 的播放 TX 会固定使用 I2S_NUM_1，
 * 预先让出 I2S0；MAX98357A 播放（I2S1）与 PDM 录音（I2S0）可在不同控制器
 * 上同时工作。PDM RX 通道在首次 microphone_module_start() 时懒创建，
 * 开机识别阶段不分配内部 DMA；stop() 会释放通道和 DMA。
 */
#ifndef MICROPHONE_MODULE_H
#define MICROPHONE_MODULE_H

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 插座复用引脚（麦克风模块方案）。 */
#define MICROPHONE_MODULE_DATA_GPIO      30
#define MICROPHONE_MODULE_CLK_GPIO       31
#define MICROPHONE_MODULE_DETECT_GPIO    28

/* 当前驱动默认格式：16 kHz 单声道 16-bit PCM（硬件 PDM2PCM + 默认 HPF）。 */
#define MICROPHONE_MODULE_SAMPLE_RATE_HZ 16000U
#define MICROPHONE_MODULE_BITS           16U
#define MICROPHONE_MODULE_CHANNELS       1U

/**
 * @brief 初始化已由 module_manager 识别到的麦克风模块。
 *
 * 只记录模块存在并打印配置信息，不创建 I2S 通道、不输出 PDM 时钟、不占用
 * 内部 DMA；真正的 PDM RX 驱动在 microphone_module_start() 中懒初始化。
 * 重复调用安全。
 */
esp_err_t microphone_module_init(void);

/** @brief 本次开机是否检测并成功初始化了麦克风模块（常量快照）。 */
bool microphone_module_is_present(void);

/** @brief PDM RX 通道是否已启动并正在输出采样时钟。 */
bool microphone_module_is_running(void);

/**
 * @brief 创建并启动 PDM RX 通道（I2S0、IO31 输出 CLK、IO30 输入 DATA）。
 *
 * 输出 16 kHz 单声道 16-bit PCM，使用硬件 PDM2PCM 和默认 35.5 Hz 高通
 * 滤波。首次调用分配 I2S0 RX 通道与少量内部 DMA；重复调用在已启动时返回
 * ESP_OK。调用方应保证同一时间只有一个任务操作 start/read/stop。
 *
 * @return ESP_OK，或未检测到模块/驱动初始化失败的错误码。
 */
esp_err_t microphone_module_start(void);

/**
 * @brief 读取已转换的 PCM 数据（有符号 16-bit 单声道）。
 *
 * 必须先调用 microphone_module_start()。缓冲区和长度按字节给出，长度必须
 * 是 2 字节的整数倍。timeout_ms 为等待数据的最长时间；超时返回
 * ESP_ERR_TIMEOUT。
 */
esp_err_t microphone_module_read(void *pcm, size_t max_bytes, size_t *bytes_read,
                                 uint32_t timeout_ms);

/**
 * @brief 停止 PDM RX 并释放 I2S0 通道与 DMA。
 *
 * 关闭后 IO31 时钟停止，下次 start() 会重新创建通道。未启动时返回 ESP_OK。
 */
esp_err_t microphone_module_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* MICROPHONE_MODULE_H */
