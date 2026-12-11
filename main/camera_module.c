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
 * IO27/IO29：模块 CLK 与 GPIO1（使能脚）现在都由硬件上拉，且已断开与
 * P4 的连接。固件不再配置、上拉/下拉或驱动这两个脚，保持芯片复位后的
 * 默认输入状态，避免内部上下拉再次干扰模块时钟/使能。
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
/* ---- DW9714P 自动对焦 VCM（与 OV5647 共用 I2C1） ---- */
#define DW9714P_ADDR_PRIMARY      0x0C
#define DW9714P_ADDR_ALT          0x18
#define DW9714P_DAC_MAX           1023
#define DW9714P_I2C_TIMEOUT_MS    50
static i2c_master_dev_handle_t s_vcm_dev;
static atomic_bool s_vcm_initialized;
static atomic_bool s_vcm_present;
static atomic_int s_vcm_position;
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

/* -------------------------------------------------------------------------
 * DW9714P AF VCM（FM50AF 镜头）
 *
 * 参考 DW9714P 数据手册 Rev.0.07 与商家 MTK 平台示例 FM50AF.c：
 *  - 普通模式每次写 2 字节，没有寄存器地址；
 *    Byte1 = PD(0) FLAG(0) D9..D4，Byte2 = D3..D0 S3..S0；
 *  - S[3:2]=00 为 direct driving，上电后不需要 DLC/LSC 初始化；
 *    MTK 示例固定 S[3:0]=0b0011，这里保持一致；
 *  - 输出电流 = DAC * 120mA / 1023，线性保证 32..992 code。
 *
 * 实测确认 XSD 接在 OV5647 GPIO0 上；这里按 esp_cam_sensor 的
 * CONFIG_CAMERA_OV5647_ENABLE_MOTOR_BY_GPIO0 做法，在探测前把
 * 0x3002/0x3010/0x300D 写 1 把 GPIO0 拉高，并等 12 ms。
 * 每次 set_format 后格式表会把 0x3002 写回 0，camera_preview 会再调用
 * camera_module_af_pad_high() 并写回上次的 DAC 位置。
 * ---------------------------------------------------------------------- */
esp_err_t camera_module_af_pad_high(void)
{
    if (!s_sensor) return ESP_ERR_INVALID_STATE;

    static const uint16_t regs[] = {0x3002, 0x3010, 0x300D};
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        esp_cam_sensor_reg_val_t r = {.regaddr = regs[i], .value = 1};
        esp_err_t ret = esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_REG, &r);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "GPIO0 pad write 0x%04X failed: %s",
                     regs[i], esp_err_to_name(ret));
            return ret;
        }
    }
    /* XSD 拉高后 DW9714P 需要 tOPR >= 1 ms，12 ms 与驱动实现一致。 */
    vTaskDelay(pdMS_TO_TICKS(12));
    return ESP_OK;
}

static int vcm_read_position(void)
{
    if (!s_vcm_dev) return -1;

    /* 普通模式读操作：直接读 2 字节，不需要寄存器地址。
     * 该芯片第一次读可能 NACK 或返回全 0，失败后重试一次即可。 */
    uint8_t buf[2] = {0};
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (i2c_master_receive(s_vcm_dev, buf, sizeof(buf),
                               DW9714P_I2C_TIMEOUT_MS) == ESP_OK) {
            return (int)(((unsigned)buf[0] << 4 | (buf[1] >> 4)) & 0x3FF);
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return -1;
}

esp_err_t camera_module_af_set_position(int position)
{
    if (!atomic_load(&s_vcm_present) || !s_vcm_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    if (position < 0) position = 0;
    if (position > DW9714P_DAC_MAX) position = DW9714P_DAC_MAX;

    /* direct write：PD=0、FLAG=0、D9..D4 / D3..D0、S=0b0011。
     * 与 MTK 示例的 {(data >> 4), ((data & 0xF) << 4) | 3} 完全一致。 */
    const uint8_t cmd[2] = {
        (uint8_t)((position >> 4) & 0x3F),
        (uint8_t)(((position & 0x0F) << 4) | 0x03),
    };
    esp_err_t ret = i2c_master_transmit(s_vcm_dev, cmd, sizeof(cmd),
                                        DW9714P_I2C_TIMEOUT_MS);
    if (ret == ESP_OK) atomic_store(&s_vcm_position, position);
    return ret;
}

int camera_module_af_get_position(void)
{
    return atomic_load(&s_vcm_position);
}

bool camera_module_af_supported(void)
{
    return atomic_load(&s_vcm_present);
}

static void vcm_init_once(void)
{
    if (atomic_exchange(&s_vcm_initialized, true)) return;
    if (!s_bus) return;

    /* XSD 已确认接在 OV5647 GPIO0：必须先拉高再探测，否则 VCM 处于
     * shutdown，0x0C/0x18 都不会应答。 */
    esp_err_t pad_ret = camera_module_af_pad_high();
    if (pad_ret != ESP_OK) {
        ESP_LOGW(TAG, "OV5647 GPIO0 high failed: %s", esp_err_to_name(pad_ret));
    }

    /* 手册写 “I2C address 0x18”，通常是 8-bit 写地址；7-bit 为 0x0C。
     * MTK 示例按 0x18 访问，Espressif 组件/示例按 0x0C 访问，因此两个
     * 7-bit 地址都探测一次，先 0x0C。I2C1 上 0x0C/0x18 没有其他器件。 */
    uint16_t addr = DW9714P_ADDR_PRIMARY;
    esp_err_t ret = i2c_master_probe(s_bus, addr, 50);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "DW9714P not found at 0x%02X; probing 0x%02X",
                 DW9714P_ADDR_PRIMARY, DW9714P_ADDR_ALT);
        addr = DW9714P_ADDR_ALT;
        ret = i2c_master_probe(s_bus, addr, 50);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "No DW9714P AF VCM on I2C1 (0x0C/0x18)");
        return;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(s_bus, &dev_cfg, &s_vcm_dev) != ESP_OK) {
        ESP_LOGE(TAG, "Add DW9714P I2C device failed");
        return;
    }

    atomic_store(&s_vcm_present, true);
    const int pos = vcm_read_position();
    if (pos >= 0) {
        atomic_store(&s_vcm_position, pos);
        ESP_LOGI(TAG, "DW9714P AF VCM at 0x%02X, DAC=%d", addr, pos);
    } else {
        atomic_store(&s_vcm_position, 0);
        ESP_LOGI(TAG, "DW9714P AF VCM at 0x%02X (position read failed)", addr);
    }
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
    /* IO27/IO29 已由硬件上拉并断开，模块上电后保持使能；这里只留
     * 100 ms 让板载振荡器/电源稳定，再做唯一一次 SCCB 初始化。 */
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
            /* sensor 的预览格式已经写好，I2C1 也稳定；此时再探测 VCM。
             * 没有 VCM 不影响拍照，只是点击对焦会提示不支持。 */
            vcm_init_once();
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

/* SCCB 偶发无响应（NACK/总线卡住）时复位 I2C 总线并重新确认 PID。
 * IO27/IO29 现在都是硬件上拉、P4 不控制的常使能，固件不再通过拉使能脚
 * 给模块重新上电；这里只做软件总线恢复。 */
esp_err_t camera_module_recover(void)
{
    if (!atomic_load(&s_present) || !s_sensor || !s_bus) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "Camera SCCB unresponsive; clearing I2C bus");
    if (i2c_master_bus_reset(s_bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus reset failed");
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    esp_err_t ret = camera_module_ping();
    if (ret != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(5));
        ret = camera_module_ping();
    }

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Camera module responding again");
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
