/**
 * @file module_manager.h
 * @brief 可插拔扩展模块插座的开机识别与统一初始化入口。
 *
 * 插座引脚（IO27~IO31）复用于麦克风+扬声器组合模块和摄像头模块，同一时间
 * 硬件上只可能插入一个模块。上电后由 module_manager_init() 读取识别引脚
 * 一次，判定模块类型并调用对应模块自己的初始化函数；运行期间不再重新
 * 探测（无热插拔）。
 *
 * 当前硬件为 MAX98357A + SPK0838HT4H-1 组合模块：
 *   IO27=DIN, IO28=BCLK, IO29=LRCLK, IO30=PDM DATA, IO31=PDM CLK。
 *   SD_MODE 在模块上用 634 kΩ 固定上拉到 3.3 V 选择 (L/2+R/2) 常使能，
 *   不再占用 GPIO；IO28 的 10 kΩ 上拉同时作为组合模块识别（原独立模块的
 *   IO31 扬声器上拉已移除，避免占用 PDM CLK）。
 *
 * 识别顺序：
 *   1. IO28 配为输入并打开内部下拉，读到高电平（组合模块 BCLK 上拉）
 *      -> MODULE_TYPE_SPEAKER_MIC_COMBINED；
 *   2. 否则 IO28 配为输入并打开内部上拉，读到低电平（摄像头模块 10 kΩ
 *      下拉）-> MODULE_TYPE_CAMERA_OV5647；
 *   3. 否则 MODULE_TYPE_NONE。
 * 判定完成后释放临时上下拉；IO31/IO30 不由识别流程配置，分别留给 PDM
 * CLK/DATA；摄像头模块下 IO27/IO29 仍保持完全不触碰。
 *
 * 本管理器只做识别和分发，不访问 LVGL/音频/DMA；UI 图标和音频路由由
 * main.c / audio_output.c 根据 module_manager_get_type() 决定。
 */
#ifndef MODULE_MANAGER_H
#define MODULE_MANAGER_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MODULE_TYPE_NONE = 0,
    MODULE_TYPE_CAMERA_OV5647,
    /* MAX98357A 扬声器 + SPK0838HT4H-1 PDM 麦克风组合模块（取代旧的两个
     * 独立扬声器/麦克风模块；旧麦克风模块与新组合模块 ID 电平相同，不再
     * 单独区分；旧扬声器模块的 IO31 上拉已取消）。 */
    MODULE_TYPE_SPEAKER_MIC_COMBINED,
} module_type_t;

/**
 * @brief 开机识别一次扩展模块并初始化对应驱动。
 *
 * 必须在 PMIC/I2C1 初始化之后调用（摄像头 OV5647 使用现有 I2C1 总线），
 * 且在 UI 发布状态、创建摄像头预览 worker、启动音频播放之前调用。
 * 无模块时返回 ESP_OK 且类型为 MODULE_TYPE_NONE；识别到模块但驱动初始化
 * 失败时类型保持 NONE 并返回该模块的错误，调用方记录日志后按无模块降级。
 * 可重复调用，只有第一次执行识别。
 */
esp_err_t module_manager_init(void);

/** @brief 本次开机识别到的扩展模块类型（原子快照，可在任意任务读取）。 */
module_type_t module_manager_get_type(void);

/** @brief 便捷判断本次开机是否为指定模块类型。 */
bool module_manager_is(module_type_t type);

/** @brief 日志用模块类型名称。 */
const char *module_manager_type_name(module_type_t type);

#ifdef __cplusplus
}
#endif

#endif /* MODULE_MANAGER_H */
