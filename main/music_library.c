#include "music_library.h"
#include "sd_card.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

#define MUSIC_DIR SD_SYS_DIR "/MUSIC"
/* 曲库元数据全部放在 PSRAM，不再写 SD 卡上的 .hmcache/music.idx。
 * 每条 music_item_t 1024 B；8192 首约 8 MiB，足够普通曲库且为 PSRAM
 * 留出余量。达到上限标记 truncated，不写 SD。 */
#define MUSIC_RAM_MAX_ITEMS 8192U
static const char *TAG = "music_library";
static music_item_t *s_items;
static uint32_t s_capacity;
static uint32_t s_count;
static bool s_truncated;

static bool copy_name(char *dst, const char *src)
{
    size_t n = strlen(src);
    if (n >= MUSIC_NAME_MAX) return false;
    memcpy(dst, src, n + 1);
    return true;
}

esp_err_t music_library_make_path(const music_item_t *item, const char *file,
                                  char *out, size_t size)
{
    if (!item || !file || !file[0] || !out) return ESP_ERR_INVALID_ARG;
    int n = snprintf(out, size, "%s/%s/%s", MUSIC_DIR, item->name, file);
    return n >= 0 && (size_t)n < size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static bool is_type(const char *parent, const struct dirent *entry, bool directory)
{
#ifndef _WIN32
    if (entry->d_type == (directory ? DT_DIR : DT_REG)) return true;
    if (entry->d_type != DT_UNKNOWN) return false;
#endif
    char path[MUSIC_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", parent, entry->d_name);
    struct stat st;
    return n > 0 && n < sizeof(path) && stat(path, &st) == 0 &&
           (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
}

static bool audio_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".flac") || !strcasecmp(dot, ".mp3") ||
                   !strcasecmp(dot, ".wav"));
}

static bool matching_stem(const char *audio, const char *sidecar)
{
    const char *a = strrchr(audio, '.');
    const char *b = strrchr(sidecar, '.');
    return a && b && (a - audio == b - sidecar) &&
           !strncasecmp(audio, sidecar, a - audio);
}

static bool scan_folder(music_item_t *item)
{
    char folder[MUSIC_PATH_MAX];
    int n = snprintf(folder, sizeof(folder), "%s/%s", MUSIC_DIR, item->name);
    if (n < 0 || n >= sizeof(folder)) return false;
    DIR *dir = opendir(folder);
    if (!dir) return false;
    struct dirent *e;
    unsigned visited = 0;
    /* A folder represents ONE song. Deterministic lexical choice if malformed
     * folders contain multiple audio files; sidecars must match the chosen stem. */
    while (sd_card_is_present() && (e = readdir(dir))) {
        if (!(++visited % 32)) vTaskDelay(1);
        if (!audio_ext(e->d_name) || !is_type(folder, e, false) ||
            strlen(e->d_name) >= MUSIC_NAME_MAX) continue;
        if (!item->audio[0] || strcmp(e->d_name, item->audio) < 0)
            copy_name(item->audio, e->d_name);
    }
    if (!item->audio[0]) { closedir(dir); return false; }
    rewinddir(dir);
    while (sd_card_is_present() && (e = readdir(dir))) {
        if (!(++visited % 32)) vTaskDelay(1);
        if (!matching_stem(item->audio, e->d_name) || !is_type(folder, e, false)) continue;
        const char *ext = strrchr(e->d_name, '.');
        if (!strcasecmp(ext, ".jpg")) copy_name(item->cover, e->d_name);
        if (!strcasecmp(ext, ".lrc")) copy_name(item->lyric, e->d_name);
    }
    closedir(dir);
    return sd_card_is_present();
}

void music_library_reset(void)
{
    if (s_items) {
        heap_caps_free(s_items);
        s_items = NULL;
    }
    s_capacity = 0;
    s_count = 0;
    s_truncated = false;
}
uint32_t music_library_get_count(void) { return s_count; }
bool music_library_is_truncated(void) { return s_truncated; }

/* 按需扩增 PSRAM 曲目数组；使用 heap_caps_realloc 尽量原地扩展，失败时
 * 保留旧数组不变。旧实现先 malloc 新块再拷贝并释放旧块，扩容到 8192 首
 * 的瞬间会同时占用 4 MiB + 8 MiB = 12 MiB PSRAM，在 DSH/字体/封面等
 * 共享 PSRAM 的场景下容易因临时峰值而 OOM。 */
static bool music_items_reserve(void)
{
    if (s_count < s_capacity) return true;
    uint32_t cap = s_capacity ? s_capacity * 2U : 64U;
    if (cap > MUSIC_RAM_MAX_ITEMS) cap = MUSIC_RAM_MAX_ITEMS;
    if (cap <= s_count) return false;
    const size_t bytes = (size_t)cap * sizeof(*s_items);
    music_item_t *grown = s_items
        ? heap_caps_realloc(s_items, bytes,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
        : heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!grown) {
        ESP_LOGW(TAG, "Cannot allocate %lu music entries in PSRAM "
                 "(free=%u largest=%u)",
                 (unsigned long)cap,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(
                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        return false;
    }
    s_items = grown;
    s_capacity = cap;
    return true;
}

esp_err_t music_library_scan(void)
{
    music_library_reset();
    DIR *dir = opendir(MUSIC_DIR);
    if (!dir) { ESP_LOGW(TAG, "Cannot open %s: errno=%d", MUSIC_DIR, errno); return ESP_FAIL; }
    struct dirent *e;
    music_item_t item;
    esp_err_t result = ESP_OK;
    unsigned visited = 0;
    while (sd_card_is_present()) {
        errno = 0;
        e = readdir(dir);
        if (!e) {
            if (errno) {
                ESP_LOGW(TAG, "Music directory read failed: errno=%d", errno);
                result = ESP_FAIL;
            }
            break;
        }
        if (!(++visited % 16)) vTaskDelay(1);
        if (e->d_name[0] == '.' || !is_type(MUSIC_DIR, e, true)) continue;
        memset(&item, 0, sizeof(item));
        if (!copy_name(item.name, e->d_name) || !scan_folder(&item)) continue;
        if (s_count >= MUSIC_RAM_MAX_ITEMS) {
            s_truncated = true;
            ESP_LOGW(TAG, "Music library reached PSRAM entry limit %u", MUSIC_RAM_MAX_ITEMS);
            break;
        }
        if (!music_items_reserve()) {
            result = ESP_ERR_NO_MEM;
            break;
        }
        s_items[s_count++] = item;
        if (!(s_count % 128)) ESP_LOGI(TAG, "Indexed %lu songs in PSRAM", (unsigned long)s_count);
    }
    if (!sd_card_is_present()) result = ESP_ERR_INVALID_STATE;
    closedir(dir);
    if (result != ESP_OK) music_library_reset();
    ESP_LOGI(TAG, "Scan: %lu songs, capped=%d, result=%s", (unsigned long)s_count,
             s_truncated, esp_err_to_name(result));
    return result;
}

static bool valid_item(const music_item_t *item)
{
    /* 名称来自目录项扫描；仍保留路径字段边界校验，防止后续逻辑误用。 */
    const char *fields[] = {item->name, item->audio, item->cover, item->lyric};
    for (unsigned i = 0; i < 4; ++i) {
        if (!memchr(fields[i], 0, MUSIC_NAME_MAX) || strchr(fields[i], '/') ||
            strchr(fields[i], '\\') || !strcmp(fields[i], "..")) return false;
    }
    return item->name[0] && audio_ext(item->audio);
}

esp_err_t music_library_get_item(uint32_t index, music_item_t *out)
{
    if (!out || !s_items || index >= s_count) return ESP_ERR_INVALID_ARG;
    const music_item_t *item = &s_items[index];
    if (!valid_item(item)) return ESP_FAIL;
    *out = *item;
    return ESP_OK;
}

esp_err_t music_library_get_page(uint32_t first, music_page_t *out)
{
    if (!out || !s_items || first >= s_count) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->first = first;
    /* 直接顺序读取 PSRAM 中的曲目数组；不做任何 SD 索引读写。 */
    for (uint32_t i = first; i < s_count && out->count < MUSIC_PAGE_SIZE; ++i) {
        const music_item_t *item = &s_items[i];
        if (!valid_item(item)) return ESP_FAIL;
        memcpy(out->names[out->count++], item->name, MUSIC_NAME_MAX);
    }
    return ESP_OK;
}
