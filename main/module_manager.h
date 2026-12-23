/**
 * @file module_manager.h
 * @brief 可插拔扩展模块插座的开机识别与统一初始化入口。
 *
 * 插座引脚（IO27~IO31）在不同模块间复用，同一时间硬件上只可能插入一个
 * 模块。上电后由 module_manager_init() 读取识别引脚一次，判定模块类型并
 * 调用对应模块自己的初始化函数；运行期间不再重新探测（无热插拔）。
 *
 * 识别顺序（先判断扬声器，避免摄像头模块的 IO27/IO29 规定被破坏）：
 *   1. IO31 配为输入并打开内部下拉，读到高电平（扬声器模块外部上拉）
 *      -> MODULE_TYPE_SPEAKER_MAX98357；
 *   2. 否则 IO28 配为输入并打开内部下拉，读到高电平（麦克风模块外部上拉）
 *      -> MODULE_TYPE_MICROPHONE_SPK0838；
 *   3. 否则 IO28 配为输入并打开内部上拉，读到低电平（摄像头模块 10 kΩ
 *      下拉）-> MODULE_TYPE_CAMERA_OV5647；
 *   4. 否则 MODULE_TYPE_NONE。
 * 判定完成后释放临时上下拉，未选中的模块代码不会配置其功能引脚。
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
    MODULE_TYPE_SPEAKER_MAX98357,
    MODULE_TYPE_MICROPHONE_SPK0838,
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
