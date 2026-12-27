#ifndef SD_CARD_H
#define SD_CARD_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SD_MOUNT_POINT
#define SD_MOUNT_POINT "/sdcard"
#endif
#define SD_SYS_DIR     SD_MOUNT_POINT "/HEI_MAO_POD_SYS"

esp_err_t sd_card_init(void);
bool      sd_card_is_mounted(void);
bool      sd_card_is_present(void);
uint32_t  sd_card_get_generation(void);
/* Media worker must hold this lock across ALL fopen/read/close operations.
 * Never acquire it from the LVGL task. Unmount waits until handles are closed. */
bool      sd_card_io_lock(TickType_t timeout);
void      sd_card_io_unlock(void);
/*
 * SDMMC 主机硬件同时服务 slot0（SD 卡）与 slot1（U4 SDIO）。ESP-IDF 的
 * 普通事务由驱动内部事务锁串行化，但 sdmmc_host_init_slot/deinit_slot、
 * sdmmc_card_init 内部的时钟/位宽配置不经过该事务锁。本锁用于把这些
 * 重配置路径与另一槽的普通事务隔开：SD 卡挂载/卸载与 bt_link 的每次
 * ESSl 事务都需持有它。不要在持有本锁时等待 SD 卡 IO 锁（既有顺序为
 * sd_card_io_lock -> sd_card_sdmmc_bus_lock）。
 */
bool      sd_card_sdmmc_bus_lock(TickType_t timeout);
void      sd_card_sdmmc_bus_unlock(void);
void      sd_card_poll_detect(void);
/* Request a detect-task-owned remount after an SD I/O timeout.
 * The next mount uses the conservative SD clock. */
void      sd_card_request_safe_remount(void);
/* 一次注册；卸载持有SD锁时关闭音频流。回调内不可重新取锁或访问UI。 */
esp_err_t sd_card_set_audio_detach_callback(void (*callback)(void));
/* 视频文件同样必须在 VFS 卸载前关闭；回调在 SD 锁内执行，只可关闭 FILE。 */
esp_err_t sd_card_set_video_detach_callback(void (*callback)(void));
/* 分块读取（sd_bulk_read）的 FILE 会跨放锁存活，卸载前同样要关闭；
 * 回调在 SD 锁内执行，只可关闭 FILE 和发布原子失效标志。 */
esp_err_t sd_card_set_bulk_detach_callback(void (*callback)(void));

#ifdef __cplusplus
}
#endif

#endif /* SD_CARD_H */
