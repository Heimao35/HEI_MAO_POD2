/**
 * @file camera_preview.c
 * @brief OV5647 预览/单张拍照后台管线实现。
 *
 * 预览链路：
 *   OV5647 RAW8 800x800@50 -> MIPI CSI 2-lane -> CSI DMA/ISP 800x800
 *   -> PPA 中心 736x736 精确缩放 460x460 -> LVGL canvas（只切换缓冲指针）。
 *
 * 拍照链路：
 *   OV5647 RAW10 1920x1080@30 -> CSI DMA/ISP 1920x1080
 *   -> P4 硬件 JPEG -> SD 分块写入。
 *
 * 音视频策略：进入拍照页时复用视频播放的 music_player_adapter_pause()
 * 屏障，停止音乐解码并释放解码器/文件；拍照模式不需要 I2S，因此不释放
 * audio_output 的静默屏障。退出拍照页时在 system_power 不活跃时恢复。
 */
#include "camera_preview.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_output.h"
#include "camera_controls.h"
#include "camera_module.h"
#include "camera_module_private.h"
#include "image_viewer.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_cam_sensor.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "ff.h"
#include "hal/color_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/isp.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "music_player_adapter.h"
#include "rtc_clock.h"
#include "sd_card.h"
#include "sd_path.h"
#include "system_power.h"
#include "worker_task.h"

static const char *TAG = "camera_preview";

/* ---- 预览几何 --------------------------------------------------------- */
/* OV5647 使用 800x800 RAW8。注意 PPA 的缩放因子只有 1/16 精度：
 * ppa_srm.c 会把 float scale 截成 int+frag（`& 0xF`），
 *   460/800 = 0.575 → 9/16 = 0.5625 → 硬件只写出 450x450，
 * 右侧/下侧就会留下 10 px 黑边（旧的 640 裁切是 11/16，会留 20 px）。
 * 这里取中心 736x736：736 * 10/16 = 460 恰好整数，0.625 可精确表示，
 * PPA 输出正好铺满 460x460；736/800 仍保留 92% 的取景视野。 */
#define PREVIEW_SENSOR_W          800
#define PREVIEW_SENSOR_H          800
#define PREVIEW_CROP_W            736
#define PREVIEW_CROP_H            736
#define PREVIEW_CROP_X            ((PREVIEW_SENSOR_W - PREVIEW_CROP_W) / 2)
#define PREVIEW_CROP_Y            ((PREVIEW_SENSOR_H - PREVIEW_CROP_H) / 2)
#define PREVIEW_RAW_W             PREVIEW_SENSOR_W
#define PREVIEW_RAW_H             PREVIEW_SENSOR_H
#define PREVIEW_OUT_W             460
#define PREVIEW_OUT_H             460
#define PREVIEW_FPS               90
#define PREVIEW_RAW_BUFFERS       3
#define PREVIEW_OUT_BUFFERS       3
/* 800x800（2x2 binning）与 1920x1080 的读窗/输出映射不同：两个模式都
 * 开水平镜像，预览中心会落在照片中心左侧。按窗口中心差 250 调整后实机
 * 仍有偏差，用户实测把预览 X 读窗左移 500 后取景中心对齐效果可接受。
 * 若更换模块/镜头后再次偏移，只调整 PREVIEW_WINDOW_X_SHIFT。 */
#define PREVIEW_WINDOW_X_SHIFT    500
#define PREVIEW_WINDOW_X_START    (500 - PREVIEW_WINDOW_X_SHIFT)
#define PREVIEW_WINDOW_X_END      (2623 - PREVIEW_WINDOW_X_SHIFT)

/* ---- 拍照几何 --------------------------------------------------------- */
/* 照片保存整幅 1920x1080（不再裁成 1080x1080）；预览与照片构图不要求
 * 一致，屏幕只负责取景参考，优先保证照片分辨率和画质。 */
#define STILL_SENSOR_W            1920
#define STILL_SENSOR_H            1080
#define STILL_JPEG_QUALITY        85
#define STILL_JPEG_BUF_BYTES      (2U * 1024U * 1024U)
/* 从 800x800 预览切到 1920x1080 拍照时，set_format 会软件复位传感器，
 * AE/增益需要若干帧才收敛；直接取第一帧会得到全黑照片。先跳过约 20 帧
 * （30fps 下约 0.67 s）再取图。 */
#define STILL_SKIP_FRAMES         20U

/* PPA 方向/颜色修正：实物方向确认后只改这里。 */
#define CAMERA_PREVIEW_ROTATION   PPA_SRM_ROTATION_ANGLE_0
#define CAMERA_PREVIEW_MIRROR_X   0
#define CAMERA_PREVIEW_MIRROR_Y   0
#define CAMERA_PREVIEW_RGB_SWAP   0
#define CAMERA_PREVIEW_BYTE_SWAP  0

/* ---- 点击对焦（DW9714P + FM50AF） ------------------------------------- */
/* 评分直接使用 PPA 输出的 460x460 RGB565：点击坐标就是输出坐标，ROI 不
 * 需要再做 sensor/PPA 坐标映射；评分和显示使用同一块缓冲，所见即所评。
 *
 * 实机日志确认有效焦段与 MTK FM50AF 示例一致：0..350 内出现峰值，
 * 420 以后评分骤降。因此粗扫直接采用示例的 11 个位置：
 *   {0, 15, 30, 50, 95, 140, 184, 224, 262, 300, 350}
 * 细扫在粗扫峰值附近 ±32、步长 8。粗扫 11 点 + 细扫 9 点约 1.1 s，
 * 预览在评分期间继续刷新。 */
#define FOCUS_ROI_W               120
#define FOCUS_ROI_H               120
#define FOCUS_SETTLE_US           50000
#define FOCUS_TIMEOUT_US          5000000   /* 一轮对焦的兜底上限 */
#define FOCUS_EDGE_MIN            2
#define FOCUS_MIN_SCORE           1500U
#define FOCUS_MIN_MEAN            4U
#define FOCUS_DAC_MAX             1023

static const int16_t k_focus_coarse[] = {
    /* 实机确认 FM50AF 有效焦段；峰值在 200..260 附近，350 后明显下降。 */
    0, 15, 30, 50, 95, 140, 184, 224, 262, 300, 350,
};
#define FOCUS_COARSE_COUNT (sizeof(k_focus_coarse) / sizeof(k_focus_coarse[0]))
#define FOCUS_FINE_COUNT   9


typedef enum {
    CAM_EVT_START = 0,
    CAM_EVT_STOP,
    CAM_EVT_CAPTURE,
    CAM_EVT_FOCUS,
} cam_event_t;

static QueueHandle_t s_events;
static TaskHandle_t s_task;
static atomic_int s_state;
static atomic_bool s_stop_requested;
static atomic_bool s_music_paused;
/* 一次拍照请求从入队到预览恢复完成的独占标志；期间拒绝新的快门，
 * 防止连击排队第二个 CAPTURE 事件。 */
static atomic_bool s_capture_busy;
static atomic_uint s_frame_count;
static atomic_int s_capture_result;
static camera_frame_cb_t s_frame_cb;

/* ---- 点击对焦状态 ---- */
static atomic_bool s_focus_busy;      /* UI 与 worker 共享 */
static atomic_int s_focus_result;     /* 0=无/中止，1=成功，<0=失败 */
static atomic_uint s_focus_x;         /* 点击点（460x460 预览坐标） */
static atomic_uint s_focus_y;
/* 以下只在 camera worker 中读写。 */
static bool s_focus_active;
static uint16_t s_focus_roi_x;
static uint16_t s_focus_roi_y;
static int s_focus_phase;             /* 0=粗扫，1=细扫 */
static int s_focus_index;
static int s_focus_pos;
static int s_focus_prev_pos;
static int64_t s_focus_settle_until_us;
static int64_t s_focus_deadline_us;
static uint32_t s_focus_coarse_score[FOCUS_COARSE_COUNT];
static int16_t s_focus_fine_pos[FOCUS_FINE_COUNT];
static uint32_t s_focus_fine_score[FOCUS_FINE_COUNT];
static uint32_t s_focus_fine_mean[FOCUS_FINE_COUNT];
static int s_focus_fine_count;

/* 在 pipeline close / 帧发布路径中调用，定义在文件后半部分。 */
static void camera_focus_abort(void);
static void camera_focus_on_frame(const uint8_t *rgb565);

/* 预览链路诊断：ISR 只累加，worker 每秒打印一次。 */
static atomic_uint s_csi_get_count;
static atomic_uint s_csi_done_count;
static atomic_uint s_ppa_ok_count;
static atomic_uint s_ppa_err_count;
static atomic_uint s_frame_cb_count;

/* ---- 传感器（句柄由 camera_module 开机初始化后常驻） ---- */
static esp_cam_sensor_device_t *s_sensor;
static const esp_cam_sensor_format_t *s_preview_fmt;
static const esp_cam_sensor_format_t *s_still_fmt;

/* ---- CSI 回调共享上下文 ---- */
static QueueHandle_t s_csi_free_q;
static QueueHandle_t s_csi_done_q;
static void *s_csi_bufs[PREVIEW_RAW_BUFFERS];
static unsigned s_csi_buf_count;
static size_t s_csi_buf_bytes;
/* 拍照切到 1920x1080 后跳过前若干帧（AE/增益收敛）。只在 ISR 里递减，
 * worker 启动前设置；使用 volatile 避免在 ISR 中调用非 IRAM 的原子库。 */
static volatile uint32_t s_still_skip_frames;

/* ---- 预览管线 ---- */
static esp_cam_ctlr_handle_t s_csi;
static isp_proc_handle_t s_isp;
/* 只有真正 enable 过 crop 才调用 disable，避免 ISP 驱动反复打印
 * "crop isn't enabled yet"（预览已不使用 ISP crop）。 */
static bool s_isp_crop_enabled;
static ppa_client_handle_t s_ppa;
static esp_ldo_channel_handle_t s_mipi_ldo;
static size_t s_alloc_align = 128;
static uint8_t *s_raw_bufs[PREVIEW_RAW_BUFFERS];
static size_t s_raw_bytes;
static uint8_t *s_out_bufs[PREVIEW_OUT_BUFFERS];
static size_t s_out_bytes;
static size_t s_out_alloc_bytes;
static unsigned s_out_index;
static int64_t s_last_frame_us;

static bool camera_pause_music(void)
{
    if (atomic_load(&s_music_paused)) return true;

    /* 与 video_player.c 的 pause_music_for_video() 相同的媒体暂停路径：
     * 先清除播放意图，再等待媒体 worker 空闲，audio_output 会关闭解码器
     * 和 SD 文件。不同点：拍照模式不使用 I2S，因此保留 QUIESCE_REQUEST
     * 屏障，不让 audio worker 在此期间重新打开任何会话。 */
    audio_output_set_playing(false);
    bool called = false;
    bool paused = false;
    for (unsigned i = 0; i < 150; ++i) {
        /* 用户在准备阶段退出/锁屏时，不再等满 3 秒。 */
        if (atomic_load(&s_stop_requested)) break;
        called = true;
        if (music_player_adapter_pause(true)) {
            paused = true;
            if (i) ESP_LOGI(TAG, "Music paused after %u ms", i * 20U);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!called) return false;
    /* 只要调用过 pause(true)，退出时就必须配对 pause(false)，即使
     * media worker 尚未空闲；避免把别人的暂停位误当成自己的。 */
    atomic_store(&s_music_paused, true);
    if (atomic_load(&s_stop_requested)) return false;
    if (!paused)
        ESP_LOGW(TAG, "Music media worker still busy after 3s; camera continues");
    ESP_LOGI(TAG, "Camera media mode: PSRAM free %u B, internal free %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

static void camera_resume_music(void)
{
    if (!atomic_exchange(&s_music_paused, false)) return;
    /* 关机/低电流程自己持有媒体暂停位，相机退出不能解除。 */
    if (!system_power_is_active()) music_player_adapter_pause(false);
}

static size_t cache_align(void)
{
    size_t align = 128;
    if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &align) != ESP_OK ||
        align < 4) {
        align = 128;
    }
    return align;
}

static size_t align_up(size_t value, size_t align)
{
    return (value + align - 1U) & ~(align - 1U);
}

static void *alloc_psram(size_t bytes)
{
    return heap_caps_aligned_calloc(s_alloc_align, 1, align_up(bytes, s_alloc_align),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static int lane_bit_rate_mbps(const esp_cam_sensor_format_t *fmt)
{
    /* 参考工程 esp_video 直接把 mipi_info->mipi_clk / 1e6 传给 CSI
     * 驱动的 lane_bit_rate_mbps，不能再除以 lane_num。OV5647 的
     * mipi_clk 宏本身已经是该字段需要的值（800x800 为 400）。 */
    if (fmt && fmt->mipi_info.mipi_clk) {
        int mbps = (int)(fmt->mipi_info.mipi_clk / 1000000ULL);
        return mbps > 0 ? mbps : 400;
    }
    return 400;
}

static bool csi_buffer_is_ours(const void *buf)
{
    for (unsigned i = 0; i < s_csi_buf_count; ++i) {
        if (s_csi_bufs[i] == buf) return true;
    }
    return false;
}

static bool IRAM_ATTR camera_get_new_trans(esp_cam_ctlr_handle_t handle,
                                           esp_cam_ctlr_trans_t *trans,
                                           void *user_data)
{
    (void)handle;
    (void)user_data;
    if (!s_csi_free_q || !trans) return false;
    void *buf = NULL;
    if (xQueueReceiveFromISR(s_csi_free_q, &buf, NULL) != pdTRUE || !buf) return false;
    trans->buffer = buf;
    trans->buflen = s_csi_buf_bytes;
    atomic_fetch_add(&s_csi_get_count, 1);
    return false;
}

static bool IRAM_ATTR camera_trans_finished(esp_cam_ctlr_handle_t handle,
                                            esp_cam_ctlr_trans_t *trans,
                                            void *user_data)
{
    (void)handle;
    (void)user_data;
    BaseType_t woken = pdFALSE;
    if (!s_csi_done_q || !trans || !trans->buffer) return false;
    /* 驱动在应用缓冲耗尽时会写内部 backup buffer；那不是我们的内存，
     * 不能送进 PPA/JPEG，也不能回收到 free 队列。 */
    if (!csi_buffer_is_ours(trans->buffer)) return false;
    atomic_fetch_add(&s_csi_done_count, 1);
    /* 1920x1080 拍照启动初期丢弃若干帧，等 AE/增益稳定后再把帧交给
     * JPEG；否则第一帧通常是全黑。缓冲立即归还，CSI 可以继续下一帧。 */
    if (s_still_skip_frames) {
        --s_still_skip_frames;
        if (s_csi_free_q) xQueueSendFromISR(s_csi_free_q, &trans->buffer, &woken);
        return woken == pdTRUE;
    }
    if (xQueueSendFromISR(s_csi_done_q, &trans->buffer, &woken) != pdTRUE) {
        /* done 队列满：直接丢弃这一帧并归还缓冲，避免阻塞 CSI。 */
        if (s_csi_free_q) xQueueSendFromISR(s_csi_free_q, &trans->buffer, &woken);
    }
    return woken == pdTRUE;
}

/* OV5647 的格式表/软复位会把 0x3002 写回 0，GPIO0 会停止驱动 DW9714P
 * 的 XSD（已实测确认 XSD 接在 GPIO0）。每次 set_format 成功后重新拉高
 * GPIO0，并把上次的 DAC 位置写回，保证预览/1080p 切换和拍照后镜头
 * 供电与焦点都不丢。 */
static void camera_af_restore_after_format(void)
{
    if (!camera_module_af_supported()) return;
    esp_err_t ret = camera_module_af_pad_high();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "OV5647 GPIO0 high failed: %s", esp_err_to_name(ret));
        return;
    }
    (void)camera_module_af_set_position(camera_module_af_get_position());
}

static esp_err_t sensor_open(void)
{
    if (!s_sensor) {
        /* camera_module 已在上电时完成一次 ov5647_detect；这里只取句柄，
         * 不再添加/删除 SCCB 设备，避免二次探测与裸 I2C 交错。 */
        s_sensor = camera_module_sensor();
        s_preview_fmt = camera_module_preview_format();
        s_still_fmt = camera_module_still_format();
    }
    if (!s_sensor || !s_preview_fmt || !s_still_fmt) return ESP_ERR_NOT_FOUND;
    esp_err_t ret = esp_cam_sensor_set_format(s_sensor, s_preview_fmt);
    if (ret == ESP_OK) camera_af_restore_after_format();
    return ret;
}

static esp_err_t sensor_close(void)
{
    esp_err_t ret = ESP_OK;
    /* sensor 句柄由 camera_module 持有到本轮开机结束；停止预览只停流。 */
    if (s_sensor) {
        int off = 0;
        ret = esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &off);
    }
    s_sensor = NULL;
    s_preview_fmt = NULL;
    s_still_fmt = NULL;
    return ret;
}

static esp_err_t alloc_preview_outputs(void)
{
    if (s_out_bufs[0]) return ESP_OK;
    s_out_bytes = PREVIEW_OUT_W * PREVIEW_OUT_H * 2U;
    s_out_alloc_bytes = align_up(s_out_bytes, s_alloc_align);
    for (unsigned i = 0; i < PREVIEW_OUT_BUFFERS; ++i) {
        s_out_bufs[i] = alloc_psram(s_out_bytes);
        if (!s_out_bufs[i]) {
            for (unsigned j = 0; j < i; ++j) {
                heap_caps_free(s_out_bufs[j]);
                s_out_bufs[j] = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
    }
    s_out_index = 0;
    return ESP_OK;
}

static esp_err_t register_ppa(void)
{
    if (s_ppa) return ESP_OK;
    const ppa_client_config_t cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    return ppa_register_client(&cfg, &s_ppa);
}

static void isp_release(void)
{
    if (!s_isp) return;
    /* 先撤销子模块，再复位 ISP FSM。未启用的子模块返回错误可忽略。 */
    if (s_isp_crop_enabled) {
        (void)esp_isp_crop_disable(s_isp);
        s_isp_crop_enabled = false;
    }
    (void)esp_isp_color_disable(s_isp);
    (void)esp_isp_ccm_disable(s_isp);
    (void)esp_isp_demosaic_disable(s_isp);
    (void)esp_isp_bf_disable(s_isp);
    esp_err_t ret = esp_isp_disable(s_isp);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
        ESP_LOGW(TAG, "ISP disable before release: %s", esp_err_to_name(ret));
    ret = esp_isp_del_processor(s_isp);
    if (ret == ESP_OK) {
        s_isp = NULL;
    } else {
        /* 保留指针，下一次 close/start 还能继续重试；绝不能覆盖后丢句柄。 */
        ESP_LOGE(TAG, "ISP delete failed: %s", esp_err_to_name(ret));
    }
}

static esp_err_t isp_configure_pipeline(uint32_t width, uint32_t height)
{
    /* esp_video 参考工程在 enable ISP 之前会启动 demosaic/CCM/color
     * 等子模块。只 new+enable ISP 并不会让 RAW 数据走完处理管线。 */
    const esp_isp_bf_config_t bf = {
        .denoising_level = 5,
        .padding_mode = ISP_BF_EDGE_PADDING_MODE_SRND_DATA,
        .bf_template = {
            {1, 2, 1},
            {2, 4, 2},
            {1, 2, 1},
        },
        .padding_line_tail_valid_start_pixel = 0,
        .padding_line_tail_valid_end_pixel = 0,
    };
    esp_err_t ret = esp_isp_bf_configure(s_isp, &bf);
    if (ret == ESP_OK) ret = esp_isp_bf_enable(s_isp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ISP BF setup failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const esp_isp_demosaic_config_t demosaic = {
        .grad_ratio = {.integer = 2, .decimal = 5},
    };
    ret = esp_isp_demosaic_configure(s_isp, &demosaic);
    if (ret == ESP_OK) ret = esp_isp_demosaic_enable(s_isp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ISP demosaic setup failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const esp_isp_ccm_config_t ccm = {
        .matrix = {
            {1.0f, 0.0f, 0.0f},
            {0.0f, 1.0f, 0.0f},
            {0.0f, 0.0f, 1.0f},
        },
        .saturation = false,
    };
    ret = esp_isp_ccm_configure(s_isp, &ccm);
    if (ret == ESP_OK) ret = esp_isp_ccm_enable(s_isp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ISP CCM setup failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const esp_isp_color_config_t color = {
        .color_contrast = {.integer = 1, .decimal = 0},
        .color_saturation = {.integer = 1, .decimal = 0},
        .color_hue = 0,
        .color_brightness = 0,
    };
    ret = esp_isp_color_configure(s_isp, &color);
    if (ret == ESP_OK) ret = esp_isp_color_enable(s_isp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ISP color setup failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "ISP pipeline ready (%ux%u)", (unsigned)width, (unsigned)height);
    return ESP_OK;
}

static esp_err_t csi_isp_start(const esp_cam_sensor_format_t *fmt,
                               uint32_t csi_w, uint32_t csi_h,
                               uint32_t isp_w, uint32_t isp_h,
                               uint32_t crop_x, uint32_t crop_y,
                               uint32_t crop_w, uint32_t crop_h,
                               bool enable_crop,
                               isp_color_t input_color)
{
    /* 上一轮预览若因错误路径留下 CSI/ISP，先释放；不能直接覆盖句柄。 */
    if (s_csi) {
        esp_err_t stop_ret = esp_cam_ctlr_stop(s_csi);
        if (stop_ret != ESP_OK && stop_ret != ESP_ERR_INVALID_STATE)
            ESP_LOGW(TAG, "CSI retry stop: %s", esp_err_to_name(stop_ret));
        (void)esp_cam_ctlr_disable(s_csi);
        if (esp_cam_ctlr_del(s_csi) == ESP_OK) s_csi = NULL;
        if (s_csi) return ESP_ERR_INVALID_STATE;
    }
    if (s_isp) {
        isp_release();
        if (s_isp) return ESP_ERR_INVALID_STATE;
    }
    const esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .h_res = csi_w,
        .v_res = csi_h,
        .lane_bit_rate_mbps = lane_bit_rate_mbps(fmt),
        .input_data_color_type = input_color == ISP_COLOR_RAW10 ? CAM_CTLR_COLOR_RAW10
                                                                : CAM_CTLR_COLOR_RAW8,
        .output_data_color_type = CAM_CTLR_COLOR_RGB565,
        .data_lane_num = 2,
        .byte_swap_en = false,
        .queue_items = 1,
    };
    esp_err_t ret = esp_cam_new_csi_ctlr(&csi_cfg, &s_csi);
    if (ret != ESP_OK) return ret;
    const esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = camera_get_new_trans,
        .on_trans_finished = camera_trans_finished,
    };
    ret = esp_cam_ctlr_register_event_callbacks(s_csi, &cbs, NULL);
    if (ret != ESP_OK) return ret;

    const esp_isp_processor_cfg_t isp_cfg = {
        /* IDF 5.5.4 的 ISP_CLK_SRC_DEFAULT 是 PLL160，240 MHz 会
         * 报 “clk hz not supported”。参考工程实际运行在 PLL240，
         * 这里显式选择 PLL240。 */
        .clk_src = ISP_CLK_SRC_PLL240,
        .clk_hz = 240 * 1000 * 1000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = input_color,
        .output_data_color_type = ISP_COLOR_RGB565,
        /* 与已验证的 esp-who/esp_video 工程一致：OV5647 使用 MIPI
         * line sync short packet。sensor 的 0x4800 也在开流后强制为
         * 0x14（见 camera_sensor_enable_line_sync）。 */
        .has_line_start_packet = true,
        .has_line_end_packet = true,
        .h_res = isp_w,
        .v_res = isp_h,
        .bayer_order = COLOR_RAW_ELEMENT_ORDER_GBRG,
    };
    ret = esp_isp_new_processor(&isp_cfg, &s_isp);
    if (ret != ESP_OK) return ret;
    ret = isp_configure_pipeline(isp_w, isp_h);
    if (ret != ESP_OK) return ret;

    if (enable_crop) {
        const esp_isp_crop_config_t crop = {
            .window = {
                .top_left = {.x = crop_x, .y = crop_y},
                .btm_right = {.x = crop_x + crop_w - 1, .y = crop_y + crop_h - 1},
            },
        };
        ret = esp_isp_crop_configure(s_isp, &crop);
        if (ret == ESP_OK) ret = esp_isp_crop_enable(s_isp);
        if (ret != ESP_OK) return ret;
        s_isp_crop_enabled = true;
    }

    ret = esp_isp_enable(s_isp);
    if (ret != ESP_OK) return ret;

    ret = esp_cam_ctlr_enable(s_csi);
    if (ret != ESP_OK) return ret;
    ret = esp_cam_ctlr_start(s_csi);
    if (ret != ESP_OK) return ret;
    ESP_LOGI(TAG, "Pipeline started: CSI %ux%u, ISP %ux%u, crop=%d (%u,%u %ux%u)",
             (unsigned)csi_w, (unsigned)csi_h, (unsigned)isp_w, (unsigned)isp_h,
             (int)enable_crop, (unsigned)crop_x, (unsigned)crop_y,
             (unsigned)crop_w, (unsigned)crop_h);
    return ESP_OK;
}

/* @return true 表示 CSI 控制器已删除；false 表示句柄仍保留，控制器可能
 *         还在访问 DMA 目标缓冲，调用方此时不得释放 raw/capture 缓冲。 */
static bool csi_isp_stop(void)
{
    if (s_sensor) {
        int off = 0;
        esp_err_t stream_ret =
            esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &off);
        if (stream_ret != ESP_OK)
            ESP_LOGW(TAG, "Sensor stream off failed: %s",
                     esp_err_to_name(stream_ret));
    }
    if (s_csi) {
        esp_err_t ret = esp_cam_ctlr_stop(s_csi);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
            ESP_LOGW(TAG, "CSI stop: %s", esp_err_to_name(ret));
        ret = esp_cam_ctlr_disable(s_csi);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
            ESP_LOGW(TAG, "CSI disable: %s", esp_err_to_name(ret));
        ret = esp_cam_ctlr_del(s_csi);
        if (ret == ESP_OK) {
            s_csi = NULL;
        } else {
            /* 保留句柄，下一轮 close/start 继续重试；否则会丢失 CSI
             * 对共享 CSI bridge 的声明，导致 ISP 也无法释放。 */
            ESP_LOGE(TAG, "CSI delete failed: %s", esp_err_to_name(ret));
        }
    }
    isp_release();
    s_csi_free_q = NULL;
    s_csi_done_q = NULL;
    return s_csi == NULL;
}

static esp_err_t camera_sensor_write_reg(uint16_t addr, uint8_t value)
{
    if (!s_sensor) return ESP_ERR_INVALID_STATE;
    esp_cam_sensor_reg_val_t reg = {.regaddr = addr, .value = value};
    return esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_REG, &reg);
}

static esp_err_t camera_sensor_enable_line_sync(void)
{
    if (!s_sensor) return ESP_ERR_INVALID_STATE;
    /* 2.7.0 OV5647 驱动写 0x4800=0x24（no-line-sync）。参考工程使用
     * line sync，且写入顺序是先用 0x4800=0x14 再 0x0100=1。这里先
     * 停流、写 0x4800、再开流，确保顺序与参考工程一致。 */
    esp_err_t ret = camera_sensor_write_reg(0x0100, 0x00);
    if (ret == ESP_OK) ret = camera_sensor_write_reg(0x4800, 0x14);
    if (ret == ESP_OK) ret = camera_sensor_write_reg(0x0100, 0x01);
    if (ret == ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
    return ret;
}

/* 把预览 800x800 模式的 X 读窗左移到与 1920x1080 拍照读窗中心对齐。
 * set_format() 已写好原始窗口且当前处于停流状态；这里直接覆盖窗口
 * 起止寄存器（0x3800/01/0x3804/05），不改组件内的格式表。 */
static esp_err_t camera_sensor_apply_preview_window(void)
{
    if (!s_sensor) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = camera_sensor_write_reg(0x3800, (PREVIEW_WINDOW_X_START >> 8) & 0x0F);
    if (ret == ESP_OK)
        ret = camera_sensor_write_reg(0x3801, PREVIEW_WINDOW_X_START & 0xFF);
    if (ret == ESP_OK)
        ret = camera_sensor_write_reg(0x3804, (PREVIEW_WINDOW_X_END >> 8) & 0x0F);
    if (ret == ESP_OK)
        ret = camera_sensor_write_reg(0x3805, PREVIEW_WINDOW_X_END & 0xFF);
    return ret;
}

static void log_sensor_state(void)
{
    if (!s_sensor) return;
    static const uint16_t regs[] = {
        0x0100, /* stream enable */
        0x4800, /* MIPI control */
        0x3018, /* lane count */
        0x3034, 0x3035, 0x3036, /* PLL */
        0x3800, 0x3801, 0x3804, 0x3805, /* X readout window */
        0x3808, 0x3809, 0x380A, 0x380B, /* output width/height */
    };
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        esp_cam_sensor_reg_val_t r = {.regaddr = regs[i], .value = 0};
        if (esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_G_REG, &r) == ESP_OK)
            ESP_LOGI(TAG, "Sensor reg[0x%04X]=0x%02X", regs[i], (unsigned)r.value);
        else
            ESP_LOGW(TAG, "Sensor reg[0x%04X] read failed", regs[i]);
    }
}

static esp_err_t preview_pipeline_open(void)
{
    if (!s_preview_fmt) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = esp_cam_sensor_set_format(s_sensor, s_preview_fmt);
    if (ret != ESP_OK) return ret;
    /* set_format 会把 0x3002 写回 0；VCM 的 XSD 接在 GPIO0，必须马上
     * 重新拉高并恢复上次焦点，否则预览打开时镜头会掉电失焦。 */
    camera_af_restore_after_format();

    /* 预览窗口左移，使预览中心与 1920x1080 照片中心一致。失败只告警，
     * 后续开流/取帧仍可给出诊断日志。 */
    ret = camera_sensor_apply_preview_window();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Preview window override failed: %s",
                 esp_err_to_name(ret));
    }

    /* DSI 已在 main 中占用 LDO_VO3（2.5 V）供 VDD_MIPI_DPHY；这里用
     * 完全相同的非可调配置再加一次引用，明确保证 CSI PHY 与 DSI 共用
     * 的 MIPI PHY 电源处于开启状态。停止预览时只释放自己这一份。 */
    if (!s_mipi_ldo) {
        const esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = 3,
            .voltage_mv = 2500,
        };
        esp_err_t ldo_ret = esp_ldo_acquire_channel(&ldo_cfg, &s_mipi_ldo);
        if (ldo_ret != ESP_OK) {
            s_mipi_ldo = NULL;
            ESP_LOGW(TAG, "MIPI PHY LDO acquire failed: %s", esp_err_to_name(ldo_ret));
        }
    }

    s_alloc_align = cache_align();
    s_raw_bytes = PREVIEW_RAW_W * PREVIEW_RAW_H * 2U;
    for (unsigned i = 0; i < PREVIEW_RAW_BUFFERS; ++i) {
        if (!s_raw_bufs[i]) s_raw_bufs[i] = alloc_psram(s_raw_bytes);
        if (!s_raw_bufs[i]) return ESP_ERR_NO_MEM;
    }
    ret = alloc_preview_outputs();
    if (ret != ESP_OK) return ret;
    ret = register_ppa();
    if (ret != ESP_OK) return ret;

    s_csi_free_q = xQueueCreate(PREVIEW_RAW_BUFFERS, sizeof(void *));
    s_csi_done_q = xQueueCreate(PREVIEW_RAW_BUFFERS, sizeof(void *));
    if (!s_csi_free_q || !s_csi_done_q) return ESP_ERR_NO_MEM;
    for (unsigned i = 0; i < PREVIEW_RAW_BUFFERS; ++i) {
        s_csi_bufs[i] = s_raw_bufs[i];
        xQueueSend(s_csi_free_q, &s_raw_bufs[i], 0);
    }
    s_csi_buf_count = PREVIEW_RAW_BUFFERS;
    s_csi_buf_bytes = s_raw_bytes;

    ret = csi_isp_start(s_preview_fmt,
                        PREVIEW_RAW_W, PREVIEW_RAW_H,
                        PREVIEW_RAW_W, PREVIEW_RAW_H,
                        0, 0, 0, 0,
                        false,
                        ISP_COLOR_RAW8);
    if (ret != ESP_OK) return ret;

    int on = 1;
    ret = esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &on);
    if (ret != ESP_OK) return ret;
    ret = camera_sensor_enable_line_sync();
    if (ret != ESP_OK) ESP_LOGW(TAG, "Line sync enable failed: %s", esp_err_to_name(ret));
    log_sensor_state();
    s_last_frame_us = 0;
    return ESP_OK;
}

static void preview_pipeline_close(void)
{
    /* 停流/切 1080p/退出页面前先结束对焦，恢复对焦前 VCM 位置，避免
     * 镜头停在粗扫中间位置。正常拍照路径也会在这里兜底一次。 */
    camera_focus_abort();
    const bool csi_released = csi_isp_stop();
    if (s_mipi_ldo) {
        (void)esp_ldo_release_channel(s_mipi_ldo);
        s_mipi_ldo = NULL;
    }
    if (s_csi_free_q) {
        vQueueDelete(s_csi_free_q);
        s_csi_free_q = NULL;
    }
    if (s_csi_done_q) {
        vQueueDelete(s_csi_done_q);
        s_csi_done_q = NULL;
    }
    if (!csi_released) {
        /* CSI 删除失败时控制器可能仍在往 raw 缓冲写数据。这里只保留
         * 缓冲，等下一轮 csi_isp_start() 重试删除成功后再回收，避免
         * use-after-free；队列指针已清空，回调不会再访问已删队列。 */
        ESP_LOGE(TAG, "CSI still active; raw buffers retained until next close");
        return;
    }
    for (unsigned i = 0; i < PREVIEW_RAW_BUFFERS; ++i) {
        if (s_raw_bufs[i]) {
            heap_caps_free(s_raw_bufs[i]);
            s_raw_bufs[i] = NULL;
        }
        s_csi_bufs[i] = NULL;
    }
    s_csi_buf_count = 0;
    s_csi_buf_bytes = 0;
}

static void publish_preview_frame(void *raw)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_frame_us && now - s_last_frame_us < 1000000 / PREVIEW_FPS) {
        xQueueSend(s_csi_free_q, &raw, 0);
        return;
    }

    const unsigned idx = s_out_index;
    s_out_index = (s_out_index + 1U) % PREVIEW_OUT_BUFFERS;
    const ppa_srm_oper_config_t srm = {
        .in = {
            .buffer = raw,
            .pic_w = PREVIEW_RAW_W,
            .pic_h = PREVIEW_RAW_H,
            .block_w = PREVIEW_CROP_W,
            .block_h = PREVIEW_CROP_H,
            .block_offset_x = PREVIEW_CROP_X,
            .block_offset_y = PREVIEW_CROP_Y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = s_out_bufs[idx],
            .buffer_size = s_out_alloc_bytes,
            .pic_w = PREVIEW_OUT_W,
            .pic_h = PREVIEW_OUT_H,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = CAMERA_PREVIEW_ROTATION,
        .scale_x = (float)PREVIEW_OUT_W / (float)PREVIEW_CROP_W,
        .scale_y = (float)PREVIEW_OUT_H / (float)PREVIEW_CROP_H,
        .mirror_x = CAMERA_PREVIEW_MIRROR_X,
        .mirror_y = CAMERA_PREVIEW_MIRROR_Y,
        .rgb_swap = CAMERA_PREVIEW_RGB_SWAP,
        .byte_swap = CAMERA_PREVIEW_BYTE_SWAP,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    const esp_err_t ret = ppa_do_scale_rotate_mirror(s_ppa, &srm);
    /* 先归还 raw 缓冲，再回调 UI；UI 可能在 LVGL 锁上等待。 */
    xQueueSend(s_csi_free_q, &raw, 0);
    if (ret == ESP_OK) {
        atomic_fetch_add(&s_ppa_ok_count, 1);
        s_last_frame_us = now;
        /* 评分使用刚完成的 PPA 输出；放在 frame callback 之前，避免 UI
         * 等 LVGL 锁拖慢对焦节奏。 */
        camera_focus_on_frame(s_out_bufs[idx]);
        const uint32_t seq = atomic_fetch_add(&s_frame_count, 1) + 1;
        if (s_frame_cb) {
            atomic_fetch_add(&s_frame_cb_count, 1);
            s_frame_cb(s_out_bufs[idx], seq);
        }
    } else {
        const unsigned errors = atomic_fetch_add(&s_ppa_err_count, 1) + 1;
        if (errors <= 3)
            ESP_LOGE(TAG, "PPA frame failed: %s", esp_err_to_name(ret));
    }
}

/* -------------------------------------------------------------------------
 * 点击对焦实现
 *
 * 使用 460x460 PPA 输出上的绿色通道梯度（Tenengrad 思路）作为清晰度
 * 评分。选择 CPU 评分而不是 ISP AF controller 的原因：
 *  - ISP AF controller 的窗口只能在创建时固定，点击 ROI 需要在一轮对焦
 *    开始时删/建 controller，流中生命周期风险较大；
 *  - 这里的评分直接读取用户看到的 460x460 缓冲，点击坐标就是 ROI 坐标，
 *    不需要再映射到 800x800/PPA crop；
 *  - ROI 只有 120x120，每个位姿算一次，CPU 开销可以忽略。
 * 如果后续需要硬件 AF 统计，可替换 focus_compute_score() 的数据来源，
 * 状态机不变。
 * ---------------------------------------------------------------------- */
static int focus_clamp_int(int value, int lo, int hi)
{
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

/* 绿色通道梯度评分。忽略幅度小于 FOCUS_EDGE_MIN 的差值以抑制弱光噪声；
 * 返回平方梯度和，mean_out 返回 ROI 的平均绿色值（0..63）。 */
static uint32_t focus_compute_score(const uint8_t *buf, uint16_t roi_x,
                                    uint16_t roi_y, uint32_t *mean_out)
{
    const uint16_t *pixels = (const uint16_t *)buf;
    uint32_t grad = 0;
    uint32_t luma = 0;
    uint32_t count = 0;

    for (int y = roi_y; y < roi_y + FOCUS_ROI_H - 1; ++y) {
        const uint16_t *row = pixels + (size_t)y * PREVIEW_OUT_W + roi_x;
        const uint16_t *next = row + PREVIEW_OUT_W;
        for (int x = 0; x < FOCUS_ROI_W - 1; ++x) {
            const uint32_t g0 = (row[x] >> 5) & 0x3F;
            const uint32_t gx = (row[x + 1] >> 5) & 0x3F;
            const uint32_t gy = (next[x] >> 5) & 0x3F;
            const int dx = (int)gx - (int)g0;
            const int dy = (int)gy - (int)g0;
            if (dx >= FOCUS_EDGE_MIN || dx <= -FOCUS_EDGE_MIN)
                grad += (uint32_t)(dx * dx);
            if (dy >= FOCUS_EDGE_MIN || dy <= -FOCUS_EDGE_MIN)
                grad += (uint32_t)(dy * dy);
            luma += g0;
            ++count;
        }
    }
    if (mean_out) *mean_out = count ? luma / count : 0;
    return grad;
}

/* 把 VCM 移到 position 并重新开始 settle 计时。失败时结束本轮对焦。 */
static bool camera_focus_move(int position, int64_t now_us)
{
    if (camera_module_af_set_position(position) != ESP_OK) {
        ESP_LOGW(TAG, "AF VCM write failed at DAC %d", position);
        return false;
    }
    s_focus_pos = position;
    s_focus_settle_until_us = now_us + FOCUS_SETTLE_US;
    return true;
}

/* 在粗扫最优点附近生成细扫位置（±32，步长 8）；夹在 0..1023 并去重。 */
static int camera_focus_build_fine(int center, int16_t *out)
{
    static const int offsets[] = {-32, -24, -16, -8, 0, 8, 16, 24, 32};
    int count = 0;
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        int pos = focus_clamp_int(center + offsets[i], 0, FOCUS_DAC_MAX);
        if (count == 0 || out[count - 1] != pos) {
            out[count++] = (int16_t)pos;
        }
    }
    return count;
}

/* 对焦被停止/锁屏/拍照中止：恢复对焦前位置，不向 UI 报结果。 */
static void camera_focus_abort(void)
{
    if (!atomic_load(&s_focus_busy) && !s_focus_active) return;

    if (s_focus_active && camera_module_af_supported()) {
        (void)camera_module_af_set_position(s_focus_prev_pos);
    }
    s_focus_active = false;
    atomic_store(&s_focus_result, 0);
    atomic_store(&s_focus_busy, false);
    ESP_LOGI(TAG, "AF aborted");
}

/* 对焦失败：恢复对焦前位置，向 UI 报负结果。 */
static void camera_focus_fail(int err)
{
    if (camera_module_af_supported()) {
        (void)camera_module_af_set_position(s_focus_prev_pos);
    }
    s_focus_active = false;
    atomic_store(&s_focus_result, err < 0 ? err : -(int)ESP_FAIL);
    atomic_store(&s_focus_busy, false);
    ESP_LOGW(TAG, "AF failed (%d); restored DAC=%d", err, s_focus_prev_pos);
}

/* 开始一轮点击对焦。调用时 s_focus_busy 已由 request_focus 置位。 */
static void camera_focus_start(void)
{
    if (atomic_load(&s_state) != CAMERA_PREVIEW_STREAMING ||
        !camera_module_af_supported() || atomic_load(&s_capture_busy)) {
        atomic_store(&s_focus_result, -(int)ESP_ERR_INVALID_STATE);
        atomic_store(&s_focus_busy, false);
        return;
    }

    s_focus_prev_pos = camera_module_af_get_position();
    const int tap_x = focus_clamp_int((int)atomic_load(&s_focus_x), 0,
                                      PREVIEW_OUT_W - 1);
    const int tap_y = focus_clamp_int((int)atomic_load(&s_focus_y), 0,
                                      PREVIEW_OUT_H - 1);
    s_focus_roi_x = (uint16_t)focus_clamp_int(tap_x - FOCUS_ROI_W / 2, 0,
                                              PREVIEW_OUT_W - FOCUS_ROI_W);
    s_focus_roi_y = (uint16_t)focus_clamp_int(tap_y - FOCUS_ROI_H / 2, 0,
                                              PREVIEW_OUT_H - FOCUS_ROI_H);
    s_focus_phase = 0;
    s_focus_index = 0;
    s_focus_active = true;

    const int64_t now = esp_timer_get_time();
    s_focus_deadline_us = now + FOCUS_TIMEOUT_US;
    ESP_LOGI(TAG, "AF start tap=(%d,%d) roi=(%u,%u) prev_dac=%d",
             tap_x, tap_y, (unsigned)s_focus_roi_x, (unsigned)s_focus_roi_y,
             s_focus_prev_pos);
    if (!camera_focus_move(k_focus_coarse[0], now)) {
        camera_focus_fail(-(int)ESP_FAIL);
    }
}

/* 每个成功的 PPA 输出帧调用一次；settle 到期后评分并推进搜索。 */
static void camera_focus_on_frame(const uint8_t *rgb565)
{
    if (!s_focus_active) return;
    const int64_t now = esp_timer_get_time();
    if (now < s_focus_settle_until_us) return;

    uint32_t mean = 0;
    const uint32_t score = focus_compute_score(rgb565, s_focus_roi_x,
                                               s_focus_roi_y, &mean);

    if (s_focus_phase == 0) {
        s_focus_coarse_score[s_focus_index] = score;
        ESP_LOGI(TAG, "AF coarse pos=%d score=%u mean=%u",
                 s_focus_pos, (unsigned)score, (unsigned)mean);

        if (s_focus_index + 1 < (int)FOCUS_COARSE_COUNT) {
            ++s_focus_index;
            if (!camera_focus_move(k_focus_coarse[s_focus_index], now)) {
                camera_focus_fail(-(int)ESP_FAIL);
            }
            return;
        }

        int best = 0;
        for (int i = 1; i < (int)FOCUS_COARSE_COUNT; ++i) {
            if (s_focus_coarse_score[i] > s_focus_coarse_score[best]) best = i;
        }
        const int center = k_focus_coarse[best];
        s_focus_fine_count = camera_focus_build_fine(center, s_focus_fine_pos);
        s_focus_phase = 1;
        s_focus_index = 0;
        ESP_LOGI(TAG, "AF coarse best pos=%d score=%u; fine from %d",
                 center, (unsigned)s_focus_coarse_score[best],
                 s_focus_fine_pos[0]);
        if (!camera_focus_move(s_focus_fine_pos[0], now)) {
            camera_focus_fail(-(int)ESP_FAIL);
        }
        return;
    }

    s_focus_fine_score[s_focus_index] = score;
    s_focus_fine_mean[s_focus_index] = mean;
    ESP_LOGI(TAG, "AF fine pos=%d score=%u mean=%u",
             s_focus_pos, (unsigned)score, (unsigned)mean);

    if (s_focus_index + 1 < s_focus_fine_count) {
        ++s_focus_index;
        if (!camera_focus_move(s_focus_fine_pos[s_focus_index], now)) {
            camera_focus_fail(-(int)ESP_FAIL);
        }
        return;
    }

    int best = 0;
    for (int i = 1; i < s_focus_fine_count; ++i) {
        if (s_focus_fine_score[i] > s_focus_fine_score[best]) best = i;
    }
    const int best_pos = s_focus_fine_pos[best];
    const uint32_t best_score = s_focus_fine_score[best];
    const uint32_t best_mean = s_focus_fine_mean[best];
    const bool dark = best_mean < FOCUS_MIN_MEAN;
    const bool ok = !dark && best_score >= FOCUS_MIN_SCORE;

    ESP_LOGI(TAG, "AF done pos=%d score=%u mean=%u %s", best_pos,
             (unsigned)best_score, (unsigned)best_mean,
             ok ? "ok" : (dark ? "too-dark" : "low-contrast"));
    if (!ok) {
        camera_focus_fail(dark ? -(int)ESP_ERR_INVALID_STATE
                               : -(int)ESP_ERR_NOT_FOUND);
        return;
    }
    if (camera_module_af_set_position(best_pos) != ESP_OK) {
        camera_focus_fail(-(int)ESP_FAIL);
        return;
    }
    s_focus_active = false;
    atomic_store(&s_focus_result, 1);
    atomic_store(&s_focus_busy, false);
}

static void process_preview_frames(void)
{
    void *raw = NULL;
    while (s_csi_done_q && xQueueReceive(s_csi_done_q, &raw, 0) == pdTRUE) {
        if (!csi_buffer_is_ours(raw)) continue;
        publish_preview_frame(raw);
    }
}

static bool still_capture_frame(void **frame_out)
{
    *frame_out = NULL;
    const size_t bytes = STILL_SENSOR_W * STILL_SENSOR_H * 2U;
    uint8_t *frame = alloc_psram(bytes);
    if (!frame) return false;

    QueueHandle_t free_q = xQueueCreate(1, sizeof(void *));
    QueueHandle_t done_q = xQueueCreate(1, sizeof(void *));
    if (!free_q || !done_q) {
        if (free_q) vQueueDelete(free_q);
        if (done_q) vQueueDelete(done_q);
        heap_caps_free(frame);
        return false;
    }
    xQueueSend(free_q, &frame, 0);
    s_csi_free_q = free_q;
    s_csi_done_q = done_q;
    s_csi_bufs[0] = frame;
    s_csi_buf_count = 1;
    s_csi_buf_bytes = bytes;

    /* 切到 1920x1080 后先丢帧，等 AE/增益收敛；否则第一帧全黑。 */
    s_still_skip_frames = STILL_SKIP_FRAMES;
    esp_err_t ret = esp_cam_sensor_set_format(s_sensor, s_still_fmt);
    if (ret == ESP_OK) {
        /* 切 1080p 的格式表同样会写 0x3002=0；重新拉高 GPIO0 并写回
         * 拍照前的焦点位置。后面的 20 帧 AE 等待也覆盖了镜头 settle。 */
        camera_af_restore_after_format();
        ret = csi_isp_start(s_still_fmt,
                            STILL_SENSOR_W, STILL_SENSOR_H,
                            STILL_SENSOR_W, STILL_SENSOR_H,
                            0, 0, 0, 0,
                            false,
                            ISP_COLOR_RAW10);
    }
    if (ret == ESP_OK) {
        int on = 1;
        ret = esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &on);
        if (ret == ESP_OK) ret = camera_sensor_enable_line_sync();
    }
    bool got = false;
    if (ret == ESP_OK) {
        void *done = NULL;
        got = xQueueReceive(done_q, &done, pdMS_TO_TICKS(2000)) == pdTRUE && done == frame;
    }
    const bool csi_released = csi_isp_stop();
    /* CSI 已停止，清掉可能剩余的丢帧计数，避免影响随后恢复的预览。 */
    s_still_skip_frames = 0;
    vQueueDelete(free_q);
    vQueueDelete(done_q);
    s_csi_bufs[0] = NULL;
    s_csi_buf_count = 0;
    s_csi_buf_bytes = 0;

    if (!csi_released) {
        /* CSI 控制器可能仍在写这块 frame；既不能释放也不能交给调用方。
         * 这里泄漏这一块（1920x1080x2 ≈ 4.15 MB），等 start_preview()
         * 重试删除 CSI 成功后再恢复正常流程，优先保证不出现
         * use-after-free。 */
        ESP_LOGE(TAG, "CSI still active after still capture; frame buffer retained");
        return false;
    }
    if (!got) {
        heap_caps_free(frame);
        return false;
    }
    *frame_out = frame;
    return true;
}

static void make_photo_stem(char *out, size_t cap)
{
    rtc_clock_snapshot_t now = {0};
    rtc_clock_get_snapshot(&now);
    if (now.valid) {
        snprintf(out, cap, "IMG_%04u%02u%02u_%02u%02u%02u",
                 (unsigned)now.time.year, (unsigned)now.time.month,
                 (unsigned)now.time.day, (unsigned)now.time.hour,
                 (unsigned)now.time.minute, (unsigned)now.time.second);
    } else {
        snprintf(out, cap, "IMG_BOOT_%010u",
                 (unsigned)(esp_timer_get_time() / 1000000LL));
    }
}

/* FatFs 的磁盘级错误（区别于文件不存在/重名等逻辑错误）。写照片时一旦
 * 出现，说明 SD 卡/主机链路已经不可靠，继续操作只会连累其它读写。 */
static bool fatfs_is_disk_error(FRESULT fr)
{
    return fr == FR_DISK_ERR || fr == FR_INT_ERR ||
           fr == FR_NOT_READY || fr == FR_TIMEOUT;
}

static esp_err_t write_photo(const uint8_t *data, size_t size)
{
    if (!sd_card_is_mounted()) return ESP_ERR_INVALID_STATE;
    if (!sd_card_io_lock(pdMS_TO_TICKS(1500))) return ESP_ERR_TIMEOUT;

    FIL *fil = heap_caps_calloc(1, sizeof(FIL), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fil) {
        sd_card_io_unlock();
        return ESP_ERR_NO_MEM;
    }
    /* 当前 1920x1080 JPEG 用整段 f_write 时，FatFs 会把多个 512 字节扇区
     * 合并成一次多块 CMD25；在本板（两张不同 SD 卡都复现）该路径会在数据
     * 阶段等满 SDMMC 的 5 s 写超时。改用片内 512B 暂存并每次 f_write
     * 512B，强制走单块 CMD24，先保证照片能保存；后续再单独查多块写/PSRAM
     * 源缓冲的问题。 */
    uint8_t *stage = heap_caps_malloc(512, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    if (!stage) {
        heap_caps_free(fil);
        sd_card_io_unlock();
        return ESP_ERR_NO_MEM;
    }

    char stem[48];
    make_photo_stem(stem, sizeof(stem));
    char vfs[256];
    char fat[256];
    char tmp_vfs[256];
    char tmp_fat[256];
    FRESULT fr = FR_INT_ERR;
    bool disk_error = false;
    unsigned suffix = 0;
    FILINFO fi;
    for (; suffix < 100; ++suffix) {
        if (suffix) {
            snprintf(vfs, sizeof(vfs), "%s/MEDIA/cam/%s_%u.jpg", SD_SYS_DIR, stem, suffix);
            snprintf(tmp_vfs, sizeof(tmp_vfs), "%s/MEDIA/cam/%s_%u.tmp", SD_SYS_DIR, stem, suffix);
        } else {
            snprintf(vfs, sizeof(vfs), "%s/MEDIA/cam/%s.jpg", SD_SYS_DIR, stem);
            snprintf(tmp_vfs, sizeof(tmp_vfs), "%s/MEDIA/cam/%s.tmp", SD_SYS_DIR, stem);
        }
        if (!sd_path_to_fatfs(tmp_vfs, tmp_fat, sizeof(tmp_fat)) ||
            !sd_path_to_fatfs(vfs, fat, sizeof(fat))) {
            fr = FR_INVALID_NAME;
            break;
        }
        FRESULT stat_fr = f_stat(fat, &fi);
        if (stat_fr == FR_OK) continue; /* 同一秒已有照片 */
        if (fatfs_is_disk_error(stat_fr)) disk_error = true;
        fr = f_open(fil, tmp_fat, FA_WRITE | FA_CREATE_NEW);
        if (fr == FR_OK) break;
        if (fatfs_is_disk_error(fr)) disk_error = true;
        if (fr != FR_EXIST) break;
    }

    esp_err_t ret = ESP_OK;
    if (fr != FR_OK) {
        ret = ESP_FAIL;
    } else {
        size_t off = 0;
        while (off < size) {
            size_t chunk = size - off;
            if (chunk > 512U) chunk = 512U;
            memcpy(stage, data + off, chunk);
            UINT written = 0;
            fr = f_write(fil, stage, (UINT)chunk, &written);
            if (fr != FR_OK || written != (UINT)chunk) {
                ESP_LOGE(TAG, "Photo write failed at %u/%u: fr=%d written=%u",
                         (unsigned)off, (unsigned)size, (int)fr, (unsigned)written);
                if (fatfs_is_disk_error(fr)) disk_error = true;
                ret = ESP_FAIL;
                break;
            }
            off += chunk;
        }
        if (ret == ESP_OK) {
            FRESULT sync_fr = f_sync(fil);
            if (sync_fr != FR_OK) {
                if (fatfs_is_disk_error(sync_fr)) disk_error = true;
                ret = ESP_FAIL;
            }
        }
        FRESULT close_fr = f_close(fil);
        if (close_fr != FR_OK && ret == ESP_OK) {
            if (fatfs_is_disk_error(close_fr)) disk_error = true;
            ret = ESP_FAIL;
        }
        if (ret == ESP_OK) {
            FRESULT rename_fr = f_rename(tmp_fat, fat);
            if (rename_fr != FR_OK) {
                if (fatfs_is_disk_error(rename_fr)) disk_error = true;
                ret = ESP_FAIL;
            }
        }
        if (ret != ESP_OK) {
            if (fatfs_is_disk_error(f_unlink(tmp_fat))) disk_error = true;
        }
    }
    heap_caps_free(stage);
    heap_caps_free(fil);
    sd_card_io_unlock();
    if (ret != ESP_OK && disk_error) {
        /* 卡/host 已经卡住；只重试这张照片没有意义，先让 sd_det 任务
         * 在 SD 锁外卸载并重新挂载（会重新初始化 SDMMC 主机）。 */
        ESP_LOGW(TAG, "Photo save hit SD disk error; requesting safe remount");
        sd_card_request_safe_remount();
    }
    if (ret == ESP_OK) ESP_LOGI(TAG, "Photo saved: %s (%u bytes)", vfs, (unsigned)size);
    return ret;
}

static esp_err_t encode_and_save(const uint8_t *frame)
{
    jpeg_encoder_handle_t enc = NULL;
    const jpeg_encode_engine_cfg_t eng_cfg = {.timeout_ms = 2000};
    esp_err_t ret = jpeg_new_encoder_engine(&eng_cfg, &enc);
    if (ret != ESP_OK) return ret;

    jpeg_encode_memory_alloc_cfg_t mem_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t jpg_cap = 0;
    uint8_t *jpg = jpeg_alloc_encoder_mem(STILL_JPEG_BUF_BYTES, &mem_cfg, &jpg_cap);
    if (!jpg) {
        (void)jpeg_del_encoder_engine(enc);
        return ESP_ERR_NO_MEM;
    }

    const jpeg_encode_cfg_t cfg = {
        .width = STILL_SENSOR_W,
        .height = STILL_SENSOR_H,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = STILL_JPEG_QUALITY,
    };
    uint32_t jpg_size = 0;
    ret = jpeg_encoder_process(enc, &cfg, frame,
                               STILL_SENSOR_W * STILL_SENSOR_H * 2U,
                               jpg, (uint32_t)jpg_cap, &jpg_size);
    (void)jpeg_del_encoder_engine(enc);
    if (ret == ESP_OK) ret = write_photo(jpg, jpg_size);
    heap_caps_free(jpg);
    return ret;
}

static void capture_still(void)
{
    if (!s_sensor || !s_still_fmt) {
        atomic_store(&s_capture_result, -(int)ESP_ERR_INVALID_STATE);
        return;
    }
    if (atomic_load(&s_stop_requested)) return;
    atomic_store(&s_state, CAMERA_PREVIEW_CAPTURING);
    preview_pipeline_close();

    void *frame = NULL;
    bool got = still_capture_frame(&frame);
    if (!got && !atomic_load(&s_stop_requested)) {
        /* 切 1920x1080 时传感器偶发 SCCB NACK/挂死；做一次 I2C 总线恢复
         * 后重试整次拍照，避免快门偶尔直接变成“相机不可用”。 */
        ESP_LOGW(TAG, "Still capture failed; attempting camera recovery and retry");
        if (camera_module_recover() == ESP_OK && !atomic_load(&s_stop_requested)) {
            got = still_capture_frame(&frame);
        }
    }
    /* 如果锁屏/退出发生在取景阶段，取消编码，避免硬件 JPEG 与锁屏
     * MJPEG 同时启动；已经进入编码的短窗口由后续 stop 等待收尾。 */
    esp_err_t ret;
    if (got && atomic_load(&s_stop_requested)) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ret = got ? encode_and_save((const uint8_t *)frame) : ESP_FAIL;
    }
    if (frame) heap_caps_free(frame);
    if (ret == ESP_OK) {
        /* 新照片已落盘：通知图片查看器/壁纸选择页下次打开时重扫相机
         * 目录。这里只递增原子计数，不访问 SD/JPEG/UI。 */
        image_viewer_note_camera_changed();
    }
    atomic_store(&s_capture_result, ret == ESP_OK ? 1 : -(int)ret);

    /* 恢复预览；若期间收到停止请求，下面的主循环会立即处理 STOP。 */
    atomic_store(&s_state, CAMERA_PREVIEW_STARTING);
    if (!atomic_load(&s_stop_requested)) {
        esp_err_t restore = esp_cam_sensor_set_format(s_sensor, s_preview_fmt);
        if (restore == ESP_OK) restore = preview_pipeline_open();
        if (restore != ESP_OK && !atomic_load(&s_stop_requested)) {
            /* 拍照过程中的 SCCB 挂死可能连带让预览恢复失败；同样先做
             * 一次 I2C 总线恢复，再重试一次恢复。 */
            ESP_LOGW(TAG, "Preview restore failed (%s); attempting camera recovery",
                     esp_err_to_name(restore));
            preview_pipeline_close();
            if (camera_module_recover() == ESP_OK &&
                !atomic_load(&s_stop_requested)) {
                restore = esp_cam_sensor_set_format(s_sensor, s_preview_fmt);
                if (restore == ESP_OK) restore = preview_pipeline_open();
            }
        }
        if (restore == ESP_OK) {
            atomic_store(&s_state, CAMERA_PREVIEW_STREAMING);
        } else {
            ESP_LOGE(TAG, "Preview restore failed: %s", esp_err_to_name(restore));
            preview_pipeline_close();
            atomic_store(&s_state, CAMERA_PREVIEW_ERROR);
        }
    } else {
        atomic_store(&s_state, CAMERA_PREVIEW_IDLE);
    }
}

static void start_preview(void)
{
    if (atomic_load(&s_state) == CAMERA_PREVIEW_STREAMING ||
        atomic_load(&s_state) == CAMERA_PREVIEW_STARTING ||
        atomic_load(&s_state) == CAMERA_PREVIEW_CAPTURING) return;
    if (!camera_module_is_present()) {
        atomic_store(&s_state, CAMERA_PREVIEW_ERROR);
        return;
    }

    atomic_store(&s_state, CAMERA_PREVIEW_STARTING);
    atomic_store(&s_capture_result, 0);
    /* 清理上一轮可能残留的 CSI/ISP/队列；失败重试时尤为重要。 */
    preview_pipeline_close();
    if (!camera_pause_music()) goto abort;
    if (atomic_load(&s_stop_requested)) goto abort;

    esp_err_t open_ret = sensor_open();
    if (open_ret != ESP_OK) goto fail;
    open_ret = preview_pipeline_open();
    if (open_ret != ESP_OK) goto fail;

    atomic_store(&s_state, CAMERA_PREVIEW_STREAMING);
    ESP_LOGI(TAG, "Preview streaming: PSRAM free %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return;

fail:
    preview_pipeline_close();
    sensor_close();
    /* 传感器可能在流式传输期间 SCCB 挂死，软件复位写不进去。IO27/IO29
     * 已由硬件固定，这里做一次 I2C 总线复位 + 重新确认 PID 可读，然后
     * 重试一次完整打开；避免退出再进入拍照页就永久“相机不可用”。
     * 纯内存/CSI 资源失败（NO_MEM）不做总线恢复，重试也没有意义。 */
    if (open_ret != ESP_ERR_NO_MEM &&
        !atomic_load(&s_stop_requested) &&
        camera_module_recover() == ESP_OK &&
        !atomic_load(&s_stop_requested)) {
        ESP_LOGW(TAG, "Retrying preview start after camera recovery");
        if (sensor_open() == ESP_OK && preview_pipeline_open() == ESP_OK) {
            atomic_store(&s_state, CAMERA_PREVIEW_STREAMING);
            ESP_LOGI(TAG, "Preview streaming after recovery: PSRAM free %u B",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            return;
        }
        preview_pipeline_close();
        sensor_close();
    }
    atomic_store(&s_state, CAMERA_PREVIEW_ERROR);
abort:
    camera_resume_music();
    if (atomic_load(&s_state) != CAMERA_PREVIEW_ERROR)
        atomic_store(&s_state, CAMERA_PREVIEW_IDLE);
}

static void stop_preview(void)
{
    preview_pipeline_close();
    esp_err_t stream_ret = sensor_close();
    if (stream_ret != ESP_OK) {
        /* 停流失败说明传感器 SCCB 已不响应；主动做一次 I2C 总线恢复，
         * 让下次进入拍照模式时可以重新初始化，而不是一直停在“相机不可用”。 */
        ESP_LOGW(TAG, "Sensor stream off failed on exit: %s",
                 esp_err_to_name(stream_ret));
        (void)camera_module_recover();
    }
    camera_resume_music();
    atomic_store(&s_state, CAMERA_PREVIEW_IDLE);
    atomic_store(&s_stop_requested, false);
}

static void camera_task(void *arg)
{
    (void)arg;
    for (;;) {
        cam_event_t ev;
        /* STOP 请求可能因队列满而未能入队；原子标志是最终兜底。 */
        if (atomic_load(&s_stop_requested) &&
            atomic_load(&s_state) != CAMERA_PREVIEW_IDLE) {
            stop_preview();
        }
        if (xQueueReceive(s_events, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            switch (ev) {
            case CAM_EVT_START:
                start_preview();
                break;
            case CAM_EVT_STOP:
                stop_preview();
                break;
            case CAM_EVT_CAPTURE:
                if (atomic_load(&s_state) == CAMERA_PREVIEW_STREAMING &&
                    !atomic_load(&s_focus_busy)) {
                    capture_still();
                } else if (atomic_load(&s_focus_busy)) {
                    /* 对焦在途时拒绝拍照，避免镜头运动与传感器切模式冲突。
                     * UI 正常会在按键层拦截，这里只是 worker 兜底。 */
                    atomic_store(&s_capture_result, -(int)ESP_ERR_INVALID_STATE);
                }
                /* capture_still 已包含取图/编码/保存/预览恢复；到这里才算
                 * 一轮拍照动作完成，释放快门。 */
                atomic_store(&s_capture_busy, false);
                break;
            case CAM_EVT_FOCUS:
                if (atomic_load(&s_state) == CAMERA_PREVIEW_STREAMING) {
                    camera_focus_start();
                } else {
                    atomic_store(&s_focus_result, -(int)ESP_ERR_INVALID_STATE);
                    atomic_store(&s_focus_busy, false);
                }
                break;
            default:
                break;
            }
        }
        /* 预览帧卡住时对焦状态机也不会推进；5 s 兜底结束并恢复原位。 */
        if (s_focus_active && esp_timer_get_time() > s_focus_deadline_us) {
            ESP_LOGW(TAG, "AF timeout");
            camera_focus_fail(-(int)ESP_ERR_TIMEOUT);
        }
        if (atomic_load(&s_state) == CAMERA_PREVIEW_STREAMING)
            process_preview_frames();

        static int64_t last_diag_us;
        if (atomic_load(&s_state) == CAMERA_PREVIEW_STREAMING) {
            const int64_t now = esp_timer_get_time();
            if (!last_diag_us || now - last_diag_us >= 1000000) {
                last_diag_us = now;
                ESP_LOGI(TAG,
                         "Preview diag: csi_get=%u csi_done=%u ppa_ok=%u ppa_err=%u cb=%u",
                         (unsigned)atomic_load(&s_csi_get_count),
                         (unsigned)atomic_load(&s_csi_done_count),
                         (unsigned)atomic_load(&s_ppa_ok_count),
                         (unsigned)atomic_load(&s_ppa_err_count),
                         (unsigned)atomic_load(&s_frame_cb_count));
            }
        } else {
            last_diag_us = 0;
        }
    }
}

esp_err_t camera_preview_init(void)
{
    if (s_task) return ESP_OK;
    s_alloc_align = cache_align();
    s_events = xQueueCreate(8, sizeof(cam_event_t));
    if (!s_events) {
        /* 没有事件队列时 request_start() 会静默丢弃请求；把状态置为
         * ERROR，UI 才能显示“相机不可用”而不是永远停在“正在启动”。 */
        atomic_store(&s_state, CAMERA_PREVIEW_ERROR);
        return ESP_ERR_NO_MEM;
    }
    if (worker_task_create(camera_task, "camera_preview", 16384, NULL,
                           4, &s_task, 0) != pdPASS) {
        s_task = NULL;
        vQueueDelete(s_events);
        s_events = NULL;
        atomic_store(&s_state, CAMERA_PREVIEW_ERROR);
        worker_task_log_create_failure(TAG, "camera_preview");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void camera_preview_set_frame_callback(camera_frame_cb_t cb)
{
    s_frame_cb = cb;
}

void camera_preview_request_start(void)
{
    if (!s_events) return;
    atomic_store(&s_stop_requested, false);
    const cam_event_t ev = CAM_EVT_START;
    xQueueSend(s_events, &ev, 0);
}

void camera_preview_request_stop(void)
{
    atomic_store(&s_stop_requested, true);
    if (s_events) {
        const cam_event_t ev = CAM_EVT_STOP;
        xQueueSend(s_events, &ev, 0);
    }
}

void camera_preview_request_capture(void)
{
    if (!s_events) return;
    if (atomic_load(&s_state) != CAMERA_PREVIEW_STREAMING) return;
    /* 对焦在途时不允许拍照：镜头正在移动，且拍照会切 ISP/传感器模式。 */
    if (atomic_load(&s_focus_busy)) return;
    /* 一轮拍照动作（取图/编码/保存/预览恢复）结束前拒绝新的快门，
     * 避免连击把第二个 CAPTURE 事件排进队列后再次拍照。 */
    if (atomic_exchange(&s_capture_busy, true)) return;
    const cam_event_t ev = CAM_EVT_CAPTURE;
    if (xQueueSend(s_events, &ev, 0) != pdTRUE) {
        atomic_store(&s_capture_busy, false);
    }
}

camera_preview_state_t camera_preview_get_state(void)
{
    return (camera_preview_state_t)atomic_load(&s_state);
}

bool camera_preview_is_active(void)
{
    const camera_preview_state_t st = camera_preview_get_state();
    return st == CAMERA_PREVIEW_STARTING || st == CAMERA_PREVIEW_STREAMING ||
           st == CAMERA_PREVIEW_CAPTURING;
}

bool camera_preview_is_idle(void)
{
    const camera_preview_state_t st = camera_preview_get_state();
    return st == CAMERA_PREVIEW_IDLE || st == CAMERA_PREVIEW_ERROR;
}

bool camera_preview_capture_busy(void)
{
    return atomic_load(&s_capture_busy);
}

int camera_preview_take_capture_result(void)
{
    return atomic_exchange(&s_capture_result, 0);
}

bool camera_preview_focus_supported(void)
{
    return camera_module_af_supported();
}

bool camera_preview_request_focus(uint16_t x, uint16_t y)
{
    if (!s_events) return false;
    if (atomic_load(&s_state) != CAMERA_PREVIEW_STREAMING) return false;
    if (atomic_load(&s_capture_busy)) return false;
    if (!camera_module_af_supported()) return false;

    /* 先原子占用 busy，再投递事件；连击/重复点击不会排队第二轮。 */
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_focus_busy, &expected, true)) {
        return false;
    }
    atomic_store(&s_focus_x, x);
    atomic_store(&s_focus_y, y);
    const cam_event_t ev = CAM_EVT_FOCUS;
    if (xQueueSend(s_events, &ev, 0) != pdTRUE) {
        atomic_store(&s_focus_busy, false);
        return false;
    }
    return true;
}

bool camera_preview_focus_busy(void)
{
    return atomic_load(&s_focus_busy);
}

int camera_preview_take_focus_result(void)
{
    return atomic_exchange(&s_focus_result, 0);
}

uint32_t camera_preview_frame_count(void)
{
    return atomic_load(&s_frame_count);
}
