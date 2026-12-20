/**
 * @file thumb_cache.c
 * @brief 缩略图 PSRAM 内存缓存（替代原 SD .hmcache/thumbs 磁盘缓存）。
 *
 * 设计目标：
 * - 不再创建/写入任何 .hmcache 文件，SD 卡对缩略图只做源文件 stat 元数据
 *   读取，避免小文件/FAT 反复写入消耗 SD 寿命；
 * - 保留原 API、槽位映射思想与源文件大小/修改时间校验，所有像素缓冲按需
 *   从 PSRAM 分配：只有真正存过缩略图的槽位才占用内存；
 * - 槽数相比原磁盘缓存适当减小（img 256、home 8、video 64），最大占用约
 *   9.5 MiB PSRAM；普通小图库实际占用远低于上限；
 * - 调用者仍不能持有 sd_card_io_lock：本模块内部短暂取锁完成源文件 stat
 *   与 PSRAM 槽位更新，锁内没有慢速 SD 文件读写。
 */
#include "thumb_cache.h"

#include "sd_card.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "thumb_cache";

/* 槽数量决定 PSRAM 缓存上限：
 *   img  256 x 100*100*2 = 约 5.0 MiB
 *   home   8 x 148*148*2 = 约 0.34 MiB
 *   video 64 x 176*176*2 = 约 3.8 MiB
 * 像素缓冲在第一次写入对应槽位时才分配，不预先占满。 */
#define THUMB_CACHE_IMG_SLOTS   256U
#define THUMB_CACHE_HOME_SLOTS  8U
#define THUMB_CACHE_VIDEO_SLOTS 64U
#define THUMB_CACHE_LOCK_MS     100U

typedef struct {
    uint16_t slots;
    uint16_t width;
    uint16_t height;
    uint32_t data_bytes;
} thumb_kind_info_t;

static const thumb_kind_info_t s_kinds[THUMB_CACHE_KIND_COUNT] = {
    [THUMB_CACHE_IMG] = {
        THUMB_CACHE_IMG_SLOTS, 100, 100, 100U * 100U * 2U,
    },
    [THUMB_CACHE_HOME] = {
        THUMB_CACHE_HOME_SLOTS, 148, 148, 148U * 148U * 2U,
    },
    [THUMB_CACHE_VIDEO] = {
        THUMB_CACHE_VIDEO_SLOTS, 176, 176, 176U * 176U * 2U,
    },
};

/* 直接映射槽位：key 非 0 表示有效；pixels 按需从 PSRAM 分配并在槽位
 * 覆盖时复用，同一槽位永远保存同一 kind 的固定尺寸图像。 */
typedef struct {
    uint64_t key;
    uint8_t *pixels;
} thumb_ram_slot_t;

static thumb_ram_slot_t *s_slots[THUMB_CACHE_KIND_COUNT];

static bool source_info(const char *path, uint32_t *size, uint32_t *mtime)
{
    struct stat st;
    if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size == 0)
        return false;
    *size = (uint32_t)st.st_size;
    *mtime = (uint32_t)st.st_mtime;
    return true;
}

static uint64_t hash_bytes(uint64_t hash, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= p[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

/* 源路径 + 大小 + 修改时间 + SD 挂载代次的 FNV-1a 64 位键。 */
static uint64_t make_key(const char *path, uint32_t size, uint32_t mtime,
                         uint32_t generation)
{
    uint64_t hash = 1469598103934665603ULL;
    hash = hash_bytes(hash, path, strlen(path));
    uint8_t bytes[4];
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(size >> (i * 8));
    hash = hash_bytes(hash, bytes, sizeof(bytes));
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(mtime >> (i * 8));
    hash = hash_bytes(hash, bytes, sizeof(bytes));
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(generation >> (i * 8));
    hash = hash_bytes(hash, bytes, sizeof(bytes));
    return hash ? hash : 1U;
}

/* 首次使用某个 kind 时在 PSRAM 分配槽位目录；失败时静默禁用该类缓存。 */
static bool ensure_slots(thumb_cache_kind_t kind)
{
    if (s_slots[kind]) return true;
    const size_t bytes = (size_t)s_kinds[kind].slots * sizeof(thumb_ram_slot_t);
    thumb_ram_slot_t *slots = heap_caps_malloc(bytes,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!slots) {
        ESP_LOGW(TAG, "PSRAM thumbnail slots unavailable (%u bytes)",
                 (unsigned)bytes);
        return false;
    }
    memset(slots, 0, bytes);
    s_slots[kind] = slots;
    return true;
}

/* ============================ 公共接口 ============================ */

bool thumb_cache_load(thumb_cache_kind_t kind, const char *source_path,
                      uint16_t width, uint16_t height, uint8_t *pixels)
{
    if (!pixels || !source_path || kind >= THUMB_CACHE_KIND_COUNT) return false;
    const thumb_kind_info_t *info = &s_kinds[kind];
    if (width != info->width || height != info->height) return false;
    if (!sd_card_is_mounted() || !sd_card_is_present()) return false;
    if (!sd_card_io_lock(pdMS_TO_TICKS(THUMB_CACHE_LOCK_MS))) return false;

    bool hit = false;
    uint32_t size = 0, mtime = 0;
    if (source_info(source_path, &size, &mtime) && ensure_slots(kind)) {
        const uint32_t generation = sd_card_get_generation();
        const uint64_t key = make_key(source_path, size, mtime, generation);
        const thumb_ram_slot_t *slot =
            &s_slots[kind][(unsigned)(key % info->slots)];
        if (slot->key == key && slot->pixels) {
            memcpy(pixels, slot->pixels, info->data_bytes);
            hit = true;
        }
    }
    sd_card_io_unlock();
    return hit;
}

void thumb_cache_store(thumb_cache_kind_t kind, const char *source_path,
                       uint16_t width, uint16_t height, const uint8_t *pixels)
{
    if (!pixels || !source_path || kind >= THUMB_CACHE_KIND_COUNT) return;
    const thumb_kind_info_t *info = &s_kinds[kind];
    if (width != info->width || height != info->height) return;
    if (!sd_card_is_mounted() || !sd_card_is_present()) return;
    if (!sd_card_io_lock(pdMS_TO_TICKS(THUMB_CACHE_LOCK_MS))) return;

    uint32_t size = 0, mtime = 0;
    if (source_info(source_path, &size, &mtime) && ensure_slots(kind)) {
        const uint32_t generation = sd_card_get_generation();
        const uint64_t key = make_key(source_path, size, mtime, generation);
        thumb_ram_slot_t *slot = &s_slots[kind][(unsigned)(key % info->slots)];
        if (!slot->pixels) {
            slot->pixels = heap_caps_malloc(info->data_bytes,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!slot->pixels) {
                slot->key = 0;
                sd_card_io_unlock();
                return;
            }
        }
        memcpy(slot->pixels, pixels, info->data_bytes);
        slot->key = key;
    }
    sd_card_io_unlock();
}
