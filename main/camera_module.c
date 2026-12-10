/**
 * @file camera_module.c
 * @brief 摄像头模块开机检测/初始化（一次性）。
 *
 * 该版本取消运行中热插拔：上电后读取 IO28 一次；只有低电平才通过现有
 * I2C1 做 OV5647 检测。检测成功后 sensor/SCCB 句柄常驻，camera_preview
 * 直接复用，不再重复 ov5647_detect()，避免裸 I2C 探测与 SCCB 驱动交错。
 *
 * IO28：模块 10 kΩ 下拉，P4 内部约 45 kΩ 上拉，插入约 0.6 V。不要加
 * 4.7–10 kΩ 外部上拉，否则分压会进入不确定区。
 * IO27：已确认是模块的时钟输入相关引脚，外部上拉/下拉会改变模块状态；
 * 硬件已断开该脚与系统的连接。固件不再配置、上拉/下拉或驱动 IO27，
 * 保持芯片复位后的默认输入状态，避免再次干扰模块时钟。
 * IO29：模块 GPIO1，已确认为模块使能脚（高=使能，低=关闭），外部
 * 10 kΩ 上拉。开机和 SCCB 恢复时用开漏输出拉低 10 ms 再释放，释放后
 * 等待 20 ms（再加 100 ms 上电余量）才访问 SCCB。
 * IO30/31：PDM 麦克风，留给后续阶段。
 */
#include "camera_module.h"
#include "camera_module_private.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_cam_sensor_detect.h"
#include "esp_log.h"
#include "esp_sccb_intf.h"
#include "esp_sccb_io_interface.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "camera_module";

#define CAMERA_DETECT_GPIO        GPIO_NUM_28
#define CAMERA_RESET_GPIO         GPIO_NUM_29
#define CAMERA_RESET_LOW_MS       10U
#define CAMERA_RESET_SETTLE_MS    20U
/* ov5647_set_format() 的 reset 表在软件复位后只等 10 ms 就开始写整张
 * 格式表；偶发传感器还没准备好就 NACK。这里再补 10 ms。 */
#define CAMERA_SW_RESET_EXTRA_MS  10U
#define CAMERA_PREVIEW_FMT_NAME   "MIPI_2lane_24Minput_RAW8_800x800_50fps"
#define CAMERA_STILL_FMT_NAME     "MIPI_2lane_24Minput_RAW10_1920x1080_30fps"

static atomic_bool s_initialized;
static atomic_bool s_present;
static atomic_int s_type;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_sensor_dev;
static esp_cam_sensor_device_t *s_sensor;
static const esp_cam_sensor_format_t *s_preview_fmt;
static const esp_cam_sensor_format_t *s_still_fmt;
/* 模块板载 25 MHz 晶振；组件格式表名为 24Minput，但 0x3036 的
 * 计算公式本身除以 25 MHz，PLL 寄存器无需改。这里只把驱动用于
 * banding/AE 时序计算的 xclk 字段修正为 25 MHz。 */
static esp_cam_sensor_format_t s_preview_fmt_25m;
static esp_cam_sensor_format_t s_still_fmt_25m;

/* -------------------------------------------------------------------------
 * 最小 SCCB-over-I2C 适配器。
 *
 * 现场反馈：裸 i2c_master_transmit_receive 能读到 PID，但 esp_sccb_i2c
 * 的 1 字节读在同一块板上 NACK。这里直接复用已经验证可工作的裸 I2C：
 *  - 写寄存器：i2c_master_transmit；
 *  - 读寄存器：先按 1 字节读；若失败再按 2 字节读并取首字节。
 * ov5647.c 只使用 a16v8 读写，因此只需实现这组接口。
 * ---------------------------------------------------------------------- */
typedef struct {
    esp_sccb_io_t base;
} camera_raw_sccb_t;

static camera_raw_sccb_t s_raw_sccb;

static esp_err_t raw_sccb_transmit(esp_sccb_io_t *handle, const uint8_t *write_buffer,
                                   size_t write_size, int xfer_timeout_ms)
{
    (void)handle;
    if (!s_sensor_dev) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = i2c_master_transmit(s_sensor_dev, write_buffer, write_size, xfer_timeout_ms);
    /* 软件复位 0x0103=1 成功后额外等待，给 OV5647 内部复位留足时间；
     * 驱动 reset 表随后还有自己的 10 ms delay，合计约 20 ms。 */
    if (ret == ESP_OK && write_buffer && write_size >= 3 &&
        write_buffer[0] == 0x01 && write_buffer[1] == 0x03 && write_buffer[2] == 0x01) {
        vTaskDelay(pdMS_TO_TICKS(CAMERA_SW_RESET_EXTRA_MS));
    }
    return ret;
}

static esp_err_t raw_sccb_receive_v16(esp_sccb_io_t *handle, uint8_t *read_buffer,
                                      size_t read_size, int xfer_timeout_ms)
{
    (void)handle;
    if (!s_sensor_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_receive(s_sensor_dev, read_buffer, read_size, xfer_timeout_ms);
}

static esp_err_t raw_sccb_transmit_receive(esp_sccb_io_t *handle,
                                           const uint8_t *write_buffer, size_t write_size,
                                           uint8_t *read_buffer, size_t read_size,
                                           int xfer_timeout_ms)
{
    (void)handle;
    if (!s_sensor_dev) return ESP_ERR_INVALID_STATE;
    if (read_size != 1) {
        return i2c_master_transmit_receive(s_sensor_dev, write_buffer, write_size,
                                           read_buffer, read_size, xfer_timeout_ms);
    }

    /* 优先 1 字节；某些 OV5647 模组/电平转换组合对单字节读回的 STOP
     * 时序敏感，失败时按 2 字节读并返回首字节（实测裸 2 字节读可用）。 */
    esp_err_t ret = i2c_master_transmit_receive(s_sensor_dev, write_buffer, write_size,
                                                read_buffer, 1, xfer_timeout_ms);
    if (ret == ESP_OK) return ESP_OK;
    /* 超时说明从机/总线根本没响应，再读 2 字节只会多等一个超时；只有
     * NACK 等“地址已应答但单字节读 STOP 时序敏感”的情况才值得回退。 */
    if (ret == ESP_ERR_TIMEOUT) return ret;
    static bool logged_pair_read;
    uint8_t pair[2] = {0};
    ret = i2c_master_transmit_receive(s_sensor_dev, write_buffer, write_size,
                                      pair, sizeof(pair), xfer_timeout_ms);
    if (ret == ESP_OK) {
        read_buffer[0] = pair[0];
        if (!logged_pair_read) {
            ESP_LOGW(TAG, "SCCB 1-byte read NACK; using 2-byte read fallback");
            logged_pair_read = true;
        }
    }
    return ret;
}

static esp_err_t raw_sccb_delete(esp_sccb_io_t *handle)
{
    (void)handle;
    if (s_sensor_dev) {
        (void)i2c_master_bus_rm_device(s_sensor_dev);
        s_sensor_dev = NULL;
    }
    return ESP_OK;
}

static void raw_sccb_init(void)
{
    memset(&s_raw_sccb, 0, sizeof(s_raw_sccb));
    s_raw_sccb.base.transmit_reg_a8v8 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_reg_a16v8 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_reg_a8v16 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_reg_a16v16 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_reg_a16v32 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_reg_a16 = raw_sccb_transmit;
    s_raw_sccb.base.transmit_receive_reg_a8v8 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_receive_reg_a16v8 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_receive_reg_a8v16 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_receive_reg_a16v16 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_receive_reg_a16v32 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_receive_reg_a16 = raw_sccb_transmit_receive;
    s_raw_sccb.base.transmit_v16 = raw_sccb_transmit;
    s_raw_sccb.base.receive_v16 = raw_sccb_receive_v16;
    s_raw_sccb.base.del = raw_sccb_delete;
}

static void sensor_cleanup_partial(void)
{
    if (s_sensor) {
        (void)esp_cam_sensor_del_dev(s_sensor);
        s_sensor = NULL;
    }
    if (s_sensor_dev) {
        (void)i2c_master_bus_rm_device(s_sensor_dev);
        s_sensor_dev = NULL;
    }
    s_preview_fmt = NULL;
    s_still_fmt = NULL;
}

static esp_err_t sensor_init_once(uint32_t scl_hz, bool require_probe)
{
    esp_err_t ret = i2c_master_get_bus_handle(I2C_NUM_1, &s_bus);
    if (ret != ESP_OK || !s_bus) return ret == ESP_OK ? ESP_ERR_INVALID_STATE : ret;

    esp_cam_sensor_config_t cfg = {
        .reset_pin = -1,
        .pwdn_pin = -1,
        .xclk_pin = -1, /* 模块板载 25 MHz 晶振，XCLK 由模块提供 */
    };
    for (esp_cam_sensor_detect_fn_t *p = &__esp_cam_sensor_detect_fn_array_start;
         p < &__esp_cam_sensor_detect_fn_array_end; ++p) {
        /* i2c_master_probe() 的速率固定为 100 kHz，这里只用它做地址 ACK
         * 诊断；真正的 SCCB 通信按 scl_hz 创建的设备句柄进行。 */
        esp_err_t probe_ret = i2c_master_probe(s_bus, p->sccb_addr, 50);
        if (probe_ret != ESP_OK) {
            ESP_LOGW(TAG, "SCCB probe 0x%02X failed: %s", p->sccb_addr,
                     esp_err_to_name(probe_ret));
            /* 降速重试时 probe 失败不直接放弃，交给驱动按 50 kHz 真正
             * 读一次 PID 来判定，否则降速分支永远不会被执行。 */
            if (require_probe) continue;
        }
        /* 100 kHz probe 成功时保持 100 kHz；只有 probe NACK 才降速。 */
        const uint32_t dev_hz = (probe_ret == ESP_OK) ? 100000 : scl_hz;
        const i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = p->sccb_addr,
            .scl_speed_hz = dev_hz,
        };
        if (i2c_master_bus_add_device(s_bus, &dev_cfg, &s_sensor_dev) != ESP_OK) continue;
        raw_sccb_init();
        cfg.sccb_handle = &s_raw_sccb.base;
        cfg.sensor_port = p->port;
        s_sensor = (*(p->detect))(&cfg);
        if (s_sensor) {
            if (dev_hz != 100000) {
                ESP_LOGW(TAG, "OV5647 answered only at %u Hz SCCB",
                         (unsigned)dev_hz);
            }
            break;
        }
        (void)i2c_master_bus_rm_device(s_sensor_dev);
        s_sensor_dev = NULL;
    }
    if (!s_sensor) {
        ESP_LOGE(TAG, "OV5647 SCCB detect failed at 0x36");
        return ESP_ERR_NOT_FOUND;
    }

    esp_cam_sensor_format_array_t formats = {0};
    ret = esp_cam_sensor_query_format(s_sensor, &formats);
    if (ret != ESP_OK) goto fail;
    const esp_cam_sensor_format_t *preview = NULL;
    const esp_cam_sensor_format_t *still = NULL;
    for (int i = 0; i < formats.count; ++i) {
        const esp_cam_sensor_format_t *f = &formats.format_array[i];
        if (!strcmp(f->name, CAMERA_PREVIEW_FMT_NAME)) preview = f;
        if (!strcmp(f->name, CAMERA_STILL_FMT_NAME)) still = f;
    }
    if (!preview || !still) {
        ESP_LOGE(TAG, "Required OV5647 formats missing (preview=%p still=%p)",
                 (void *)preview, (void *)still);
        ret = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }

    /* 只改驱动用于时序计算的 xclk；regs/mipi_clk 保持组件原值。
     * 0x3036=0x80 本身已经是 25 MHz 参考的 PLL 值。 */
    s_preview_fmt_25m = *preview;
    s_preview_fmt_25m.xclk = 25000000;
    s_still_fmt_25m = *still;
    s_still_fmt_25m.xclk = 25000000;
    s_preview_fmt = &s_preview_fmt_25m;
    s_still_fmt = &s_still_fmt_25m;

    ret = esp_cam_sensor_set_format(s_sensor, s_preview_fmt);
    if (ret != ESP_OK) goto fail;
    ESP_LOGI(TAG, "OV5647 initialized once at boot: %s (XCLK 25 MHz)",
             esp_cam_sensor_get_name(s_sensor));
    return ESP_OK;

fail:
    sensor_cleanup_partial();
    return ret;
}

/* 模块 GPIO1 已确认为使能脚（高=使能），经 IO29 控制，线路上有 10 kΩ
 * 外部上拉。这里用开漏输出断言低电平关闭模块：即使该脚实际由模块驱动，
 * P4 也不会主动输出高电平与它对推；释放后改回输入，由外部上拉重新
 * 使能模块。释放后等待 20 ms 让模块上电，再由上层补充 100 ms 余量。 */
static void camera_module_enable_cycle(void)
{
    const gpio_config_t assert_cfg = {
        .pin_bit_mask = 1ULL << CAMERA_RESET_GPIO,
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = gpio_config(&assert_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera reset GPIO assert config failed: %s",
                 esp_err_to_name(ret));
        return;
    }
    gpio_set_level(CAMERA_RESET_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(CAMERA_RESET_LOW_MS));
    /* 开漏输出 1 = 高阻释放，由外部 10 kΩ 上拉拉高。 */
    gpio_set_level(CAMERA_RESET_GPIO, 1);

    const gpio_config_t release_cfg = {
        .pin_bit_mask = 1ULL << CAMERA_RESET_GPIO,
        .mode = GPIO_MODE_INPUT,
        /* 外部 10 kΩ 已上拉；内部上下拉都关掉，避免和外部电阻分压。 */
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ret = gpio_config(&release_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera reset GPIO release config failed: %s",
                 esp_err_to_name(ret));
    }
    vTaskDelay(pdMS_TO_TICKS(CAMERA_RESET_SETTLE_MS));
    ESP_LOGI(TAG, "Camera enable cycle on IO29: %u ms low, released, IO29=%d",
             (unsigned)CAMERA_RESET_LOW_MS,
             gpio_get_level(CAMERA_RESET_GPIO));
}

esp_err_t camera_module_init(void)
{
    if (atomic_exchange(&s_initialized, true)) return ESP_OK;

    const gpio_config_t detect_cfg = {
        .pin_bit_mask = 1ULL << CAMERA_DETECT_GPIO,
        .mode = GPIO_MODE_INPUT,
        /* 10 kΩ 模块下拉 + 内部上拉，插入约 0.6 V；不要加强外部上拉。 */
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = gpio_config(&detect_cfg);
    if (ret != ESP_OK) return ret;

    /* IO27（模块 CLK 输入）硬件已断开，固件不再对它做任何配置或驱动，
     * 保持复位默认的输入状态，避免内部上下拉再次影响模块时钟状态。 */
    const int detect_level = gpio_get_level(CAMERA_DETECT_GPIO);
    ESP_LOGI(TAG, "Boot level: IO28=%d", detect_level);

    /* 开机只读一次；模块插入/拔出后不再重新检测。 */
    if (detect_level != 0) {
        ESP_LOGI(TAG, "No camera module at boot; camera entry stays hidden");
        atomic_store(&s_present, false);
        atomic_store(&s_type, CAMERA_MODULE_NONE);
        return ESP_OK;
    }
    /* 模块 GPIO1→IO29 是使能脚：先做一次使能周期（低 10 ms 后释放，
     * 已在上方等待 20 ms settle），再等板载振荡器/电源稳定，最后做唯一
     * 一次 SCCB 初始化。 */
    camera_module_enable_cycle();
    vTaskDelay(pdMS_TO_TICKS(100));

    /* 一次开机内允许有限重试：模块 3.3 V/板载稳压器/晶振从冷启动到
     * SCCB 可响应可能明显慢于 100 ms。前 8 次按 100 kHz，最后 2 次降
     * 到 50 kHz，用来区分“模块未上电/未退出复位”与“BTB/电平转换带来
     * 的边沿余量不足”。整个过程仍只在开机阶段，运行中不再轮询。 */
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        const bool slow_scl = attempt >= 8;
        if (attempt == 8) {
            ESP_LOGW(TAG, "100 kHz SCCB never ACKed; retrying at 50 kHz to rule out signal integrity");
        }
        ret = sensor_init_once(slow_scl ? 50000 : 100000, !slow_scl);
        if (ret == ESP_OK) {
            atomic_store(&s_type, CAMERA_MODULE_OV5647);
            atomic_store(&s_present, true);
            return ESP_OK;
        }
        if (attempt + 1 < 10) vTaskDelay(pdMS_TO_TICKS(200));
    }

    ESP_LOGE(TAG, "Camera module present but initialization failed: %s",
             esp_err_to_name(ret));
    atomic_store(&s_present, false);
    atomic_store(&s_type, CAMERA_MODULE_NONE);
    return ret;
}

/* 用读 PID 高字节确认 SCCB 真正恢复；走 sensor 自己的设备句柄，保持
 * 原有 100 kHz/50 kHz 速率，不依赖 i2c_master_probe() 固定的 100 kHz。 */
static esp_err_t camera_module_ping(void)
{
    esp_cam_sensor_reg_val_t pid_h = {.regaddr = 0x300A, .value = 0};
    return esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_G_REG, &pid_h);
}

/* 预览/停流过程中若 SCCB 突然无响应（传感器挂死或把 SDA 留在低电平），
 * 软件复位写不进去，只能先做一次硬件使能周期。恢复后确认 PID 可读；
 * 必要时再补一次 I2C 总线 clear（9 clocks + STOP）。 */
esp_err_t camera_module_recover(void)
{
    if (!atomic_load(&s_present) || !s_sensor || !s_bus) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "Camera SCCB unresponsive; performing module enable cycle");
    camera_module_enable_cycle();
    vTaskDelay(pdMS_TO_TICKS(100)); /* 与开机相同，脉冲后共约 120 ms 余量 */

    esp_err_t ret = camera_module_ping();
    if (ret != ESP_OK) {
        /* 使能周期后仍读不到 PID：传感器可能把 SDA 留在了低电平。驱动
         * 的超时路径会自行 clear 总线，但 NACK 路径不会；这里补一次。 */
        ESP_LOGW(TAG, "Still no SCCB response (%s); clearing I2C bus",
                 esp_err_to_name(ret));
        if (i2c_master_bus_reset(s_bus) == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            ret = camera_module_ping();
        }
    }

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Camera module recovered and responding again");
    } else {
        ESP_LOGE(TAG, "Camera module recovery failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

bool camera_module_is_present(void)
{
    return atomic_load(&s_present);
}

camera_module_type_t camera_module_get_type(void)
{
    return (camera_module_type_t)atomic_load(&s_type);
}

esp_cam_sensor_device_t *camera_module_sensor(void)
{
    return s_sensor;
}

const esp_cam_sensor_format_t *camera_module_preview_format(void)
{
    return s_preview_fmt;
}

const esp_cam_sensor_format_t *camera_module_still_format(void)
{
    return s_still_fmt;
}
