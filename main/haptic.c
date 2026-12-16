/**
 * @file haptic.c
 * @brief DA7280 LRA 触觉驱动（I2C0 + RTWM 预装波形）。
 *
 * 设计依据：docs/HAPTIC_DA7280.md、DA7280 Rev.3.0 数据手册 §5.6/§5.8/§6。
 *
 * 关键点：
 * - I2C0 是触摸 CST820 的总线，DA7280 地址 0x4A；驱动只在独立 worker
 *   中访问 I2C，绝不在 LVGL 回调/ISR/音频路径里做 I2C。
 * - DA7280 的 Waveform Memory 只有 100 字节，掉电后内容丢失；每次 P4
 *   启动都重新上传 click-down / click-up / switch 三个 RTWM sequence。
 *   DCDC1 3.3 V 是系统主供电，已由硬件/eFuse 配置，本驱动不操作 PMIC。
 * - 马达为 NFP-ELV081530（LRA0815，X 轴线性谐振）：谐振频率 170±8 Hz、
 *   额定 0.9 Vrms（工作范围 0.1~0.95 Vrms）、最大额定电流 130 mArms、
 *   阻抗 9±1 Ω、过驱动规格 7 Vp/1 周期正弦、上升/下降时间最大 50 ms。
 *   驱动目标取 170 Hz / 0.936 Vrms（工作范围上限内）/ 129.6 mA；
 *   ABSMAX 保留 2.808 Vp，由 Active Acceleration 做短时过驱动而不是
 *   持续超过额定电压。
 * - 所有波形都采用 FREQ_TRACK_EN + Active Acceleration + Rapid Stop；
 *   数据格式为 unsigned 0..15（TOP_CFG2.MEM_DATA_SIGNED=0）。170 Hz 下
 *   3 个半周期约 8.82 ms，点击/开关落位脉冲约 12.24 ms，Rapid Stop
 *   才会生效。另有一段约 206.72 ms 的三段渐强长震动用于开机/关机。
 */

#include "haptic.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "worker_task.h"

static const char *TAG = "haptic";

/* ============================ 硬件/任务配置 ============================ */

#define HAPTIC_I2C_PORT       I2C_NUM_0   /* CST820 触摸已在 main.c 创建 I2C0 */
#define HAPTIC_I2C_ADDR       0x4A
#define HAPTIC_I2C_SPEED_HZ   400000      /* 不因 DA7280 支持 1 MHz 而提高触摸总线 */
#define HAPTIC_I2C_TIMEOUT_MS 50
#define HAPTIC_QUEUE_LEN      8
#define HAPTIC_TASK_STACK     4096
#define HAPTIC_TASK_PRIO      5
#define HAPTIC_TASK_CORE      1           /* 与 LVGL/UI 同核，降低按键触发延迟 */
/* 长震动 Sequence 3 的标称时长 206.72 ms；关机等待加 20 ms 余量，确保
 * PMIC 断电前波形已经播放完毕。 */
#define HAPTIC_POWER_SEQ_MS       207U
#define HAPTIC_POWER_WAIT_MARGIN_MS 20U

/* DA7280 寄存器地址（Rev.3.0 寄存器表） */
#define DA7280_REG_CHIP_REV        0x00
#define DA7280_REG_IRQ_EVENT1      0x03
#define DA7280_REG_CIF_I2C1        0x08
#define DA7280_REG_FRQ_LRA_PER_H   0x0A
#define DA7280_REG_FRQ_LRA_PER_L   0x0B
#define DA7280_REG_ACTUATOR1       0x0C
#define DA7280_REG_ACTUATOR2       0x0D
#define DA7280_REG_ACTUATOR3       0x0E
#define DA7280_REG_TOP_CFG1        0x13
#define DA7280_REG_TOP_CFG2        0x14
#define DA7280_REG_TOP_CTL1        0x22
#define DA7280_REG_SEQ_CTL1        0x24
#define DA7280_REG_SEQ_CTL2        0x28
#define DA7280_REG_MEM_CTL1        0x2C
#define DA7280_REG_MEM_CTL2        0x2D
#define DA7280_REG_SNP_MEM_0       0x84
#define DA7280_REG_SNP_MEM_99      0xE7

/* TOP_CFG1 位定义 */
#define DA7280_CFG1_EMBEDDED_MODE  (1U << 7)
#define DA7280_CFG1_ACTUATOR_TYPE  (1U << 5) /* 0=LRA, 1=ERM */
#define DA7280_CFG1_BEMF_SENSE_EN  (1U << 4)
#define DA7280_CFG1_FREQ_TRACK_EN  (1U << 3)
#define DA7280_CFG1_ACCELERATION_EN (1U << 2)
#define DA7280_CFG1_RAPID_STOP_EN  (1U << 1)
#define DA7280_CFG1_AMP_PID_EN     (1U << 0)
#define DA7280_CFG1_VALUE_MASK     0xBFU /* bit6 保留，不触碰 */

/* TOP_CFG2 位定义：加速度使能时波形数据必须是无符号 0..15 */
#define DA7280_CFG2_MEM_DATA_SIGNED (1U << 4)

/* TOP_CTL1：bit4 SEQ_START，bit3 STANDBY_EN，bits2:0 OPERATION_MODE */
#define DA7280_CTL1_SEQ_START      (1U << 4)
#define DA7280_CTL1_STANDBY_EN     (1U << 3)
#define DA7280_CTL1_OP_MODE_MASK   0x07U
#define DA7280_OP_MODE_RTWM        0x03U

/* SEQ_CTL1：bit2 FREQ_WAVEFORM_TIMEBASE(1=快速时基)，bit1 WAVEGEN_MODE，
 * bit0 SEQ_CONTINUE */
#define DA7280_SEQ_CTL1_FAST_TIMEBASE (1U << 2)
#define DA7280_SEQ_CTL1_MASK          0x07U

/* CIF_I2C1：bit7 I2C_WR_MODE(0=自增，1=重复) */
#define DA7280_CIF_WR_MODE_BIT  (1U << 7)

/* MEM_CTL2：bit7 WAV_MEM_LOCK(1=解锁，0=锁定) */
#define DA7280_MEM_UNLOCK_BIT   (1U << 7)

/* ============================ LRA 参数（默认值） ============================ */

/* NFP-ELV081530 参数映射（数据手册 Rev1.1）：
 * - 额定电压 0.9 Vrms，工作范围 0.1~0.95 Vrms：
 *     ACTUATOR_NOMMAX 每步 23.4 mV，0x28=40 → 0.936 Vrms（范围内偏强起点；
 *     保守可用 0x26=0.889 Vrms 或 0x27=0.913 Vrms）。
 * - 过驱动规格 7 Vp/1 周期 @ f0：DA7280 由 3.3V 供电且默认 VDD_MARGIN
 *   562.5 mV 会把峰值限制在约 2.74 Vp，故 ABSMAX 保留 0x78=2.808 Vp，
 *   交给 Active Acceleration 做瞬态过驱动，而不是提高 NOMMAX 持续过压。
 * - 最大额定电流 130 mArms：IMAX 码 = I/7.2 - 4 → 0x0E=129.6 mA
 *     （0x0F=136.8 mA 会超过额定）。
 * - 谐振频率 170±8 Hz：周期计数 = 1/(170 × 1333.32e-9) ≈ 4412 →
 *     H=4412/128=34(0x22)，L=4412%128=60(0x3C)，对应 170.0 Hz。
 * V2I_FACTOR 由芯片第一次半周期自动测量阻抗后更新（§5.7.3），这里不覆盖。 */
#define HAPTIC_ACTUATOR_NOMMAX  0x28
#define HAPTIC_ACTUATOR_ABSMAX  0x78
#define HAPTIC_ACTUATOR_IMAX    0x0E
#define HAPTIC_LRA_PER_H        0x22
#define HAPTIC_LRA_PER_L        0x3C

/* TOP_CFG1 目标值：
 * EMBEDDED_MODE=1（无 nIRQ，自清事件/故障）
 * ACTUATOR_TYPE=0（LRA）、BEMF_SENSE_EN=1、FREQ_TRACK_EN=1、
 * ACCELERATION_EN=1、RAPID_STOP_EN=1、AMP_PID_EN=0。 */
#define HAPTIC_TOP_CFG1_VALUE \
    (DA7280_CFG1_EMBEDDED_MODE | DA7280_CFG1_BEMF_SENSE_EN | \
     DA7280_CFG1_FREQ_TRACK_EN | DA7280_CFG1_ACCELERATION_EN | \
     DA7280_CFG1_RAPID_STOP_EN)

/* ============================ 波形内存（100 字节） ============================ */

/*
 * Waveform Memory 布局（§5.8，指针是从 SNP_MEM_0 起的 0-based 字节下标）：
 *   Byte0 = snippet 数量（不含内置 silent snippet 0）
 *   Byte1 = sequence 数量
 *   Byte2.. = snippet1..N 的最后一个字节下标
 *   然后     = sequence0..M-1 的最后一个字节下标
 *   数据区   = snippets（PWL）后接 sequences（frames）
 *
 * 快速时基 FREQ_WAVEFORM_TIMEBASE=1 下，frame TIMEBASE 编码：
 *   00=1.36 ms, 01=5.44 ms, 10=21.76 ms, 11=43.52 ms
 * 每个 PWL 字节：bit7=RMP(1 ramp/0 step)，bits6:4=TIME(时基数-1)，
 * bits3:0=AMP(加速度使能时为无符号 0..15，15=100%)。
 *
 * Snippet 1 —— 点击按下 / 开关落位：较重/较实 (~12.24 ms，100%)
 *   ramp 0→15 over 2 tb  (0x9F)
 *   step hold 15 for 5 tb (0x4F)
 *   ramp 15→0 over 2 tb   (0x90)
 *   170 Hz 下 3 个半周期约 8.82 ms，12.24 ms 可触发 Rapid Stop；
 *   比上一版 10.88 ms 略长，补偿 0.936 Vrms 限幅后的力度下降。
 * Snippet 2 —— 点击松开：较轻 (~10.88 ms，AMP 12≈80%，约 0.75 Vrms)
 *   ramp 0→12 over 1 tb   (0x8C)
 *   step hold 12 for 6 tb (0x5C)
 *   ramp 12→0 over 1 tb   (0x80)
 * Snippet 3 —— 开关起始：轻拨动 (~5.44 ms，AMP 13≈87%，约 0.81 Vrms)
 *   ramp 0→13 over 1 tb   (0x8D)
 *   step hold 13 for 2 tb (0x1D)
 *   ramp 13→0 over 1 tb   (0x80)
 * Snippet 4 —— 开机/关机长震动：第一/第三段渐强 (~48.96 ms @5.44 ms 时基)
 *   AMP 12：ramp 0→12 over 3 tb (0xAC)
 *           hold 12 for 3 tb    (0x2C)
 *           ramp 12→0 over 3 tb (0xA0)
 * Snippet 5 —— 开机/关机长震动：中间主段 (~65.28 ms @5.44 ms 时基)
 *   AMP 15：ramp 0→15 over 4 tb (0xBF)
 *           hold 15 for 4 tb    (0x3F)
 *           ramp 15→0 over 4 tb (0xB0)
 * Snippet 6 —— 滚轮棘轮：“咔哒”单档短震动 (~10.88 ms，AMP 10≈67%)
 *   ramp 0→10 over 1 tb   (0x8A)
 *   step hold 10 for 6 tb (0x5A)
 *   ramp 10→0 over 1 tb   (0x80)
 *   10.88 ms > 170 Hz 的 3 个半周期(8.82 ms)，Rapid Stop 生效，手感干脆。
 *
 * Sequence 0 —— click down：frame SNP1，gain 0 dB，fast 1.36 ms → 0x01
 * Sequence 1 —— click up  ：frame SNP2，gain 0 dB，fast 1.36 ms → 0x02
 * Sequence 2 —— switch：与 LVGL 默认 switch 旋钮 120 ms 动画同步
 *   frame 0: SNP3，fast 1.36 ms → 0x03（起始轻脉冲 5.44 ms）
 *   frame 1: 内置 SNP0 静音（2 tb），5.44 ms 时基，循环 10 次：
 *            Byte1=0x08(COMMAND_TYPE=0, GAIN=0, TIMEBASE=01, SNP=0)
 *            Byte2=0xC8(COMMAND_TYPE=1, SNP_ID_LOOP=9 → 10 次)
 *            10 × 2 × 5.44 ms = 108.8 ms
 *   frame 2: 复用 SNP1，fast 1.36 ms → 0x01（落位脉冲 12.24 ms）
 *   起始 5.44 ms + 静音 108.8 ms 后开始落位脉冲，落位脉冲中心约
 *   120.4 ms，加上 I2C/worker 触发延迟正好落在 120 ms 动画末尾附近。
 * Sequence 3 —— 开机/关机长震动：三段“中—强—中”渐强波形，约 206.72 ms
 *   frame 0: SNP4，5.44 ms 时基 → 0x0C（48.96 ms）
 *   frame 1: 静音 SNP0，5.44 ms 时基，循环 2 次 → 0x08,0x88（21.76 ms）
 *   frame 2: SNP5，5.44 ms 时基 → 0x0D（65.28 ms）
 *   frame 3: 静音 SNP0，5.44 ms 时基，循环 2 次 → 0x08,0x88（21.76 ms）
 *   frame 4: SNP4，5.44 ms 时基 → 0x0C（48.96 ms）
 *   总时长 206.72 ms；与 HAPTIC_POWER_SEQ_MS 对应。
 * Sequence 4 —— 滚轮棘轮：frame SNP6，gain 0 dB，fast 1.36 ms → 0x06
 *   （10.88 ms 单个轻短“咔哒”，时钟滚轮跨档时触发）
 *
 * 总占用 45 字节（0..44），剩余字节填 0。
 */
static const uint8_t s_waveform_mem[100] = {
    /* header: 6 snippets, 5 sequences */
    0x06, 0x05,
    /* snippet end pointers: SNP1..SNP6 */
    0x0F, 0x12, 0x15, 0x18, 0x1B, 0x1E,
    /* sequence end pointers: SEQ0..SEQ4 */
    0x1F, 0x20, 0x24, 0x2B, 0x2C,
    /* index 0x0D..0x0F: SNP1 click-down / switch-end (12.24 ms) */
    0x9F, 0x4F, 0x90,
    /* index 0x10..0x12: SNP2 click-up (AMP 12) */
    0x8C, 0x5C, 0x80,
    /* index 0x13..0x15: SNP3 switch-start (AMP 13) */
    0x8D, 0x1D, 0x80,
    /* index 0x16..0x18: SNP4 long swell A (AMP 12 @5.44 ms) */
    0xAC, 0x2C, 0xA0,
    /* index 0x19..0x1B: SNP5 long swell B (AMP 15 @5.44 ms) */
    0xBF, 0x3F, 0xB0,
    /* index 0x1C..0x1E: SNP6 roller ratchet tick (AMP 10, 10.88 ms) */
    0x8A, 0x5A, 0x80,
    /* index 0x1F: SEQ0 click-down */
    0x01,
    /* index 0x20: SEQ1 click-up */
    0x02,
    /* index 0x21..0x24: SEQ2 switch (start + 108.8 ms silence + SNP1 end) */
    0x03, 0x08, 0xC8, 0x01,
    /* index 0x25..0x2B: SEQ3 boot/shutdown long pattern (206.72 ms) */
    0x0C, 0x08, 0x88, 0x0D, 0x08, 0x88, 0x0C,
    /* index 0x2C: SEQ4 roller ratchet tick */
    0x06,
};

_Static_assert(sizeof(s_waveform_mem) == 100, "DA7280 waveform memory is 100 bytes");

/* ============================ 运行时状态 ============================ */

enum {
    HAPTIC_SEQ_CLICK_DOWN = 0,
    HAPTIC_SEQ_CLICK_UP = 1,
    HAPTIC_SEQ_SWITCH = 2,
    HAPTIC_SEQ_POWER = 3, /* 开机/关机：约 207 ms 三段渐强长震动 */
    HAPTIC_SEQ_RATCHET = 4, /* 滚轮棘轮：单个轻短“咔哒” */
};

static i2c_master_dev_handle_t s_dev;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static atomic_bool s_ready;

/* ============================ I2C 辅助 ============================ */

static esp_err_t da7280_read_reg(uint8_t reg, uint8_t *value)
{
    if (!s_dev || !value) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, value, 1,
                                       HAPTIC_I2C_TIMEOUT_MS);
}

static esp_err_t da7280_write_reg(uint8_t reg, uint8_t value)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    const uint8_t bytes[2] = {reg, value};
    return i2c_master_transmit(s_dev, bytes, sizeof(bytes),
                               HAPTIC_I2C_TIMEOUT_MS);
}

/* 读改写指定字段并回读校验；已等于目标值时跳过写，避免无意义地重复
 * 触碰保留位或电源配置。 */
static esp_err_t da7280_update_reg(uint8_t reg, uint8_t mask, uint8_t target)
{
    uint8_t before = 0;
    esp_err_t ret = da7280_read_reg(reg, &before);
    if (ret != ESP_OK) return ret;
    if ((before & mask) == target) return ESP_OK;

    ret = da7280_write_reg(reg, (uint8_t)((before & (uint8_t)~mask) | target));
    if (ret != ESP_OK) return ret;

    uint8_t after = 0;
    ret = da7280_read_reg(reg, &after);
    if (ret != ESP_OK) return ret;
    if ((after & mask) != target) {
        ESP_LOGW(TAG, "reg 0x%02X readback mismatch: want 0x%02X got 0x%02X (mask 0x%02X)",
                 (unsigned)reg, (unsigned)target, (unsigned)after,
                 (unsigned)mask);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* ============================ DA7280 初始化/波形 ============================ */

static esp_err_t da7280_upload_waveform(void)
{
    uint8_t base = 0;
    esp_err_t ret = da7280_read_reg(DA7280_REG_MEM_CTL1, &base);
    if (ret != ESP_OK) return ret;
    if (base < DA7280_REG_SNP_MEM_0 ||
        (unsigned)base + sizeof(s_waveform_mem) - 1 > DA7280_REG_SNP_MEM_99) {
        ESP_LOGW(TAG, "unexpected waveform base 0x%02X", (unsigned)base);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ret = da7280_update_reg(DA7280_REG_MEM_CTL2, DA7280_MEM_UNLOCK_BIT,
                            DA7280_MEM_UNLOCK_BIT);
    if (ret != ESP_OK) return ret;

    uint8_t tx[1 + sizeof(s_waveform_mem)];
    tx[0] = base;
    memcpy(tx + 1, s_waveform_mem, sizeof(s_waveform_mem));
    ret = i2c_master_transmit(s_dev, tx, sizeof(tx), HAPTIC_I2C_TIMEOUT_MS);

    if (ret == ESP_OK) {
        uint8_t verify[sizeof(s_waveform_mem)];
        ret = i2c_master_transmit_receive(s_dev, &base, 1, verify,
                                          sizeof(verify), HAPTIC_I2C_TIMEOUT_MS);
        if (ret == ESP_OK && memcmp(verify, s_waveform_mem, sizeof(verify)) != 0) {
            ESP_LOGW(TAG, "waveform memory readback mismatch");
            ret = ESP_ERR_INVALID_RESPONSE;
        }
    }

    /* 即使写入/校验失败也尝试重新上锁，避免下次配置时内存处于解锁状态。 */
    esp_err_t lock_ret = da7280_update_reg(DA7280_REG_MEM_CTL2,
                                           DA7280_MEM_UNLOCK_BIT, 0);
    return ret == ESP_OK ? lock_ret : ret;
}

static esp_err_t da7280_init_device(void)
{
    if (!s_dev) {
        i2c_master_bus_handle_t bus = NULL;
        esp_err_t ret = i2c_master_get_bus_handle(HAPTIC_I2C_PORT, &bus);
        if (ret != ESP_OK || !bus)
            return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
        const i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = HAPTIC_I2C_ADDR,
            .scl_speed_hz = HAPTIC_I2C_SPEED_HZ,
        };
        ret = i2c_master_bus_add_device(bus, &cfg, &s_dev);
        if (ret != ESP_OK) {
            s_dev = NULL;
            return ret;
        }
    }

    uint8_t rev = 0;
    esp_err_t ret = da7280_read_reg(DA7280_REG_CHIP_REV, &rev);
    if (ret != ESP_OK) return ret;

    /* P4 单独复位而 DCDC1 未掉电时，DA7280 可能仍在播上一段波形；
     * 先强制回 Inactive，再改配置/波形内存。 */
    ret = da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2));

    /* 1) 寄存器写使用自增模式（单字节写同样有效；波形批量写需要）。 */
    ret = da7280_update_reg(DA7280_REG_CIF_I2C1, DA7280_CIF_WR_MODE_BIT, 0);
    if (ret != ESP_OK) return ret;

    /* 2) LRA + 频率跟踪 + Active Acceleration + Rapid Stop + Embedded Mode。 */
    ret = da7280_update_reg(DA7280_REG_TOP_CFG1, DA7280_CFG1_VALUE_MASK,
                            HAPTIC_TOP_CFG1_VALUE);
    if (ret != ESP_OK) return ret;

    /* 3) 加速度使能时必须使用无符号波形数据：清 MEM_DATA_SIGNED。 */
    if (HAPTIC_TOP_CFG1_VALUE & DA7280_CFG1_ACCELERATION_EN) {
        ret = da7280_update_reg(DA7280_REG_TOP_CFG2,
                                DA7280_CFG2_MEM_DATA_SIGNED, 0);
        if (ret != ESP_OK) return ret;
    }

    /* 4) 快速时基 1.36/5.44/21.76/43.52 ms；普通波形模式，不连续续播。 */
    ret = da7280_update_reg(DA7280_REG_SEQ_CTL1, DA7280_SEQ_CTL1_MASK,
                            DA7280_SEQ_CTL1_FAST_TIMEBASE);
    if (ret != ESP_OK) return ret;

    /* 5) 默认 LRA 参数（等待实际马达规格后替换宏值）。 */
    ret = da7280_update_reg(DA7280_REG_ACTUATOR1, 0xFF,
                            HAPTIC_ACTUATOR_NOMMAX);
    if (ret != ESP_OK) return ret;
    ret = da7280_update_reg(DA7280_REG_ACTUATOR2, 0xFF,
                            HAPTIC_ACTUATOR_ABSMAX);
    if (ret != ESP_OK) return ret;
    ret = da7280_update_reg(DA7280_REG_ACTUATOR3, 0x1F,
                            HAPTIC_ACTUATOR_IMAX);
    if (ret != ESP_OK) return ret;
    ret = da7280_update_reg(DA7280_REG_FRQ_LRA_PER_H, 0xFF,
                            HAPTIC_LRA_PER_H);
    if (ret != ESP_OK) return ret;
    ret = da7280_update_reg(DA7280_REG_FRQ_LRA_PER_L, 0x7F,
                            HAPTIC_LRA_PER_L);
    if (ret != ESP_OK) return ret;

    /* 6) 先确保 Inactive（§5.6.4：至少等待 1.5 ms），再解锁写波形内存。 */
    ret = da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(2));
    ret = da7280_upload_waveform();
    if (ret != ESP_OK) return ret;

    /* 7) 进入 RTWM 待机（SEQ_START=0），等待 I2C 触发。 */
    ret = da7280_write_reg(DA7280_REG_TOP_CTL1, DA7280_OP_MODE_RTWM);
    if (ret != ESP_OK) return ret;

    ESP_LOGI(TAG, "DA7280 ready: rev=0x%02X, LRA NFP-ELV081530 170Hz/0.936Vrms/2.808Vp/129.6mA",
             (unsigned)rev);
    return ESP_OK;
}

/* RTWM 触发：先清 SEQ_START 停止上一段（同时保证 RTWM 模式），清旧
 * 事件、选择 sequence，再写 SEQ_START=1 产生起始事件。四次短 I2C 写，
 * 约 0.3~0.4 ms；之后芯片约 0.75 ms 开始输出。 */
static esp_err_t da7280_play_sequence(uint8_t seq_id)
{
    esp_err_t ret = da7280_write_reg(DA7280_REG_TOP_CTL1, DA7280_OP_MODE_RTWM);
    if (ret != ESP_OK) return ret;
    /* 无 nIRQ/未等待完成：顺手 W1C 清除上一段的 SEQ_DONE/故障事件，
     * 避免旧事件残留影响下一次触发判断（Embedded Mode 也会自动清）。 */
    ret = da7280_write_reg(DA7280_REG_IRQ_EVENT1, 0xFF);
    if (ret != ESP_OK) return ret;
    ret = da7280_write_reg(DA7280_REG_SEQ_CTL2, (uint8_t)(seq_id & 0x0F));
    if (ret != ESP_OK) return ret;
    return da7280_write_reg(DA7280_REG_TOP_CTL1,
                            DA7280_OP_MODE_RTWM | DA7280_CTL1_SEQ_START);
}

/* ============================ worker ============================ */

static uint8_t sequence_for_event(uint8_t event)
{
    switch ((haptic_event_t)event) {
    case HAPTIC_EVENT_CLICK_DOWN: return HAPTIC_SEQ_CLICK_DOWN;
    case HAPTIC_EVENT_CLICK_UP:   return HAPTIC_SEQ_CLICK_UP;
    case HAPTIC_EVENT_SWITCH:     return HAPTIC_SEQ_SWITCH;
    case HAPTIC_EVENT_POWER:      return HAPTIC_SEQ_POWER;
    case HAPTIC_EVENT_RATCHET:    return HAPTIC_SEQ_RATCHET;
    default: return 0xFF;
    }
}

static void haptic_task(void *arg)
{
    (void)arg;
    int64_t next_init_us = 0;
    int64_t last_log_us = 0;
    bool logged_wait = false;

    for (;;) {
        if (!atomic_load(&s_ready)) {
            int64_t now = esp_timer_get_time();
            if (now < next_init_us) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (!logged_wait) {
                ESP_LOGI(TAG, "Initializing DA7280 on I2C0 (0x%02X)...",
                         HAPTIC_I2C_ADDR);
                logged_wait = true;
            }
            /* DA7280 由 DCDC1 3.3 V 常供电（不在此配置 PMIC）；上电复位
             * 后的内部 boot 约 1.5 ms，I2C0 由 app_touch_init() 建立。 */
            vTaskDelay(pdMS_TO_TICKS(2));
            esp_err_t ret = da7280_init_device();
            if (ret == ESP_OK) {
                atomic_store(&s_ready, true);
                next_init_us = 0;
                if (s_queue) xQueueReset(s_queue);
                /* 开机反馈：每次 DA7280 波形加载完成后播放一次长震动。 */
                esp_err_t boot_ret = da7280_play_sequence(HAPTIC_SEQ_POWER);
                if (boot_ret == ESP_OK) {
                    ESP_LOGI(TAG, "Boot haptic: long vibration (%u ms)",
                             (unsigned)HAPTIC_POWER_SEQ_MS);
                } else {
                    ESP_LOGW(TAG, "Boot haptic failed: %s; reinitializing",
                             esp_err_to_name(boot_ret));
                    atomic_store(&s_ready, false);
                    next_init_us = esp_timer_get_time() + 1000000LL;
                }
                continue;
            }
            if (now - last_log_us >= 5000000LL) {
                last_log_us = now;
                ESP_LOGW(TAG, "DA7280 init failed: %s; retrying", esp_err_to_name(ret));
            }
            next_init_us = now + 2000000LL;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        uint8_t event = 0;
        if (xQueueReceive(s_queue, &event, pdMS_TO_TICKS(1000)) != pdTRUE)
            continue;
        uint8_t seq = sequence_for_event(event);
        if (seq == 0xFF) continue;

        esp_err_t ret = da7280_play_sequence(seq);
        if (ret != ESP_OK) {
            /* 触发失败（例如 I2C 瞬时 NACK）标记重新初始化；不阻塞 UI，
             * 后续事件在重新上传波形前会被丢弃。 */
            ESP_LOGW(TAG, "DA7280 trigger seq %u failed: %s",
                     (unsigned)seq, esp_err_to_name(ret));
            atomic_store(&s_ready, false);
            next_init_us = esp_timer_get_time() + 1000000LL;
        }
    }
}

/* ============================ 公共接口 ============================ */

esp_err_t haptic_init(void)
{
    if (s_task) return ESP_OK;
    s_queue = xQueueCreate(HAPTIC_QUEUE_LEN, sizeof(uint8_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    if (worker_task_create(haptic_task, "haptic", HAPTIC_TASK_STACK, NULL,
                           HAPTIC_TASK_PRIO, &s_task, HAPTIC_TASK_CORE) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        s_task = NULL;
        worker_task_log_create_failure(TAG, "haptic");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void haptic_play(haptic_event_t event)
{
    if (!s_queue) return;
    const uint8_t value = (uint8_t)event;
    /* 超时 0：绝不在 LVGL 回调中等待；队列满时丢弃本次震动。 */
    (void)xQueueSend(s_queue, &value, 0);
}

bool haptic_power_feedback(uint32_t timeout_ms)
{
    if (!s_queue || !atomic_load(&s_ready)) return false;
    const uint8_t value = (uint8_t)HAPTIC_EVENT_POWER;
    if (xQueueSend(s_queue, &value, 0) != pdTRUE) return false;

    uint32_t wait_ms = HAPTIC_POWER_SEQ_MS + HAPTIC_POWER_WAIT_MARGIN_MS;
    if (timeout_ms < wait_ms) wait_ms = timeout_ms;
    if (wait_ms) vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return true;
}
