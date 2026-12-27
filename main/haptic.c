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
 *   启动都重新上传点击、开关、棘轮、计时/通知等 RTWM 波形。
 *   DCDC1 3.3 V 是系统主供电，已由硬件/eFuse 配置，本驱动不操作 PMIC。
 * - 板载 LRA 型号由下方“马达型号选择”中的 HAPTIC_MOTOR_SELECT 编译期
 *   开关选择，两颗马达的芯片寄存器数据彼此独立：
 *     0) 旧 NFP-ELV081530（170±8 Hz、0.9 Vrms 额定、9±1 Ω、130 mArms）：
 *        保留已验证的 176 Hz / 0.936 Vrms 寄存器值，不改变旧机手感；
 *     1) 新 LRA（额定 130 Hz、1.2 Vrms、8±10% Ω、最大 170 mA、
 *        上升/下降时间 ≤40 ms、X 轴）：NOMMAX=1.193 Vrms、
 *        ABSMAX=1.685 Vp、IMAX=216 mAp（≈152.7 mArms）；装壳后实测
 *        谐振约 137 Hz，固定驱动周期按 137 Hz 设置。
 *   两套配置均采用固定频率 RTWM：关闭 Active Acceleration，波形使用
 *   关闭 AA 的有符号 4-bit 幅度（+7/-7 满幅），每个脉冲末尾用显式反相
 *   刹车尾收束。默认关闭 Frequency Tracking 与 Rapid Stop；实验开关
 *   HAPTIC_TEST_RAPID_STOP_EN=1 可重新打开二者，让芯片在序列末尾补零时
 *   叠加 BEMF 闭环制动。波形内存的包络均按时间（ms）定义，由两颗马达共用。
 * - 当前触觉策略：固定频率驱动避免低幅度短脉冲内频率跟踪在
 *   132↔141 Hz 间摆动；点击按下/抬起以及开关、棘轮、计时/通知短长脉冲
 *   均采用“快速上升 + 保持 + 反相刹车尾”，序列结束自动归零。
 *   开机/关机与充放电仍使用下方 DRO 连续长震动/扫频。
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

/* ============================ 诊断开关 ============================
 * 排查故障时开启：初始化后打印一次配置/校准寄存器，并在每次触发 sequence
 * 的过程中/结束后读取频率、阻抗、VDD 与 IRQ 状态。诊断期间暂时关闭
 * Embedded Mode，使警告/故障位保留到主机读取；定位完成后改回 0 恢复
 * 正常 Embedded Mode 自清除行为。 */
#define HAPTIC_DIAG_LOG                0
#define HAPTIC_DIAG_DISABLE_EMBEDDED   0

/* Rapid Stop 实验开关：
 * 1 = 在固定 137 Hz + 手动反相刹车基础上重新打开 FREQ_TRACK_EN 与
 *     RAPID_STOP_EN（Active Acceleration 仍关闭），让芯片在序列末尾
 *     自动补零时用 BEMF 做闭环制动，尝试抑制手动刹车后的残余震荡；
 * 0 = 保持纯固定频率 + 手动反相刹车基线（不跟踪、不启用 Rapid Stop）。
 * RAPID_STOP_LIM 可试 4..7（默认 6）；必须大于低 4 位 FRQ_TRACK_BEMF_LIM
 * （默认 3）。 */
#define HAPTIC_TEST_RAPID_STOP_EN      0
#define HAPTIC_TEST_RAPID_STOP_LIM     6U
#define HAPTIC_TEST_FRQ_TRACK_BEMF_LIM 3U
#if HAPTIC_TEST_RAPID_STOP_EN
_Static_assert(HAPTIC_TEST_RAPID_STOP_LIM > HAPTIC_TEST_FRQ_TRACK_BEMF_LIM,
               "RAPID_STOP_LIM must be greater than FRQ_TRACK_BEMF_LIM");
#endif

/* 当前 RTWM 波形内存使用关闭 AA 的有符号 4-bit 幅度：
 * 点击按下 +6/7 → 刹车 -7/7、抬起 +4/7 → 刹车 -5/7，均为
 * “1 tb 快速上升 + 6 tb 保持 + 3 tb 反相刹车”；其他 RTWM 效果沿用
 * 相同的“快上升 + 保持 + 显式反相刹车尾”逻辑。 */
#define HAPTIC_SNP1_CLICK_BYTES 0x86, 0x56, 0x29  /* +6 1tb, +6 6tb, -7 3tb */
#define HAPTIC_SNP2_CLICK_BYTES 0x84, 0x54, 0x2B  /* +4 1tb, +4 6tb, -5 3tb */

/* ============================ 硬件/任务配置 ============================ */

#define HAPTIC_I2C_PORT       I2C_NUM_0   /* CST820 触摸已在 main.c 创建 I2C0 */
#define HAPTIC_I2C_ADDR       0x4A
#define HAPTIC_I2C_SPEED_HZ   400000      /* 不因 DA7280 支持 1 MHz 而提高触摸总线 */
#define HAPTIC_I2C_TIMEOUT_MS 50
#define HAPTIC_QUEUE_LEN      8
#define HAPTIC_TASK_STACK     4096
#define HAPTIC_TASK_PRIO      5
#define HAPTIC_TASK_CORE      1           /* 与 LVGL/UI 同核，降低按键触发延迟 */
/* 开机/关机连续长震动：500 ms DRO 连续嗡鸣（不再使用旧的 207 ms 三段式）。
 * 关机同步等待加 40 ms 余量，确保 PMIC 断电前扫频已经完成。 */
#define HAPTIC_POWER_MS            500U
#define HAPTIC_POWER_WAIT_MARGIN_MS 40U

/* DA7280 寄存器地址（Rev.3.0 寄存器表） */
#define DA7280_REG_CHIP_REV        0x00
#define DA7280_REG_IRQ_EVENT1      0x03
#define DA7280_REG_IRQ_EVENT_WARNING_DIAG 0x04
#define DA7280_REG_IRQ_EVENT_SEQ_DIAG     0x05
#define DA7280_REG_IRQ_STATUS1     0x06
#define DA7280_REG_CIF_I2C1        0x08
#define DA7280_REG_FRQ_LRA_PER_H   0x0A
#define DA7280_REG_FRQ_LRA_PER_L   0x0B
#define DA7280_REG_ACTUATOR1       0x0C
#define DA7280_REG_ACTUATOR2       0x0D
#define DA7280_REG_ACTUATOR3       0x0E
#define DA7280_REG_CALIB_V2I_H     0x0F
#define DA7280_REG_CALIB_V2I_L     0x10
#define DA7280_REG_CALIB_IMP_H     0x11
#define DA7280_REG_CALIB_IMP_L     0x12
#define DA7280_REG_TOP_CFG1        0x13
#define DA7280_REG_TOP_CFG2        0x14
#define DA7280_REG_TOP_CFG3        0x15
#define DA7280_REG_TOP_CFG4        0x16
#define DA7280_REG_TOP_INT_CFG1    0x17
#define DA7280_REG_TOP_INT_CFG6_H  0x1C
#define DA7280_REG_TOP_INT_CFG6_L  0x1D
#define DA7280_REG_TOP_INT_CFG7_H  0x1E
#define DA7280_REG_TOP_INT_CFG7_L  0x1F
#define DA7280_REG_TOP_INT_CFG8    0x20
#define DA7280_REG_TOP_CTL1        0x22
#define DA7280_REG_TOP_CTL2        0x23
#define DA7280_REG_SEQ_CTL1        0x24
#define DA7280_REG_SEQ_CTL2        0x28
#define DA7280_REG_MEM_CTL1        0x2C
#define DA7280_REG_MEM_CTL2        0x2D
#define DA7280_REG_ADC_DATA_H1     0x2E
#define DA7280_REG_ADC_DATA_L1     0x2F
#define DA7280_REG_LRA_AVR_H       0x44
#define DA7280_REG_LRA_AVR_L       0x45
#define DA7280_REG_FRQ_LRA_PER_ACT_H 0x46
#define DA7280_REG_FRQ_LRA_PER_ACT_L 0x47
#define DA7280_REG_FRQ_CTL         0x4C
#define DA7280_REG_TOP_CFG5        0x6E   /* D2602_TOP_CFG5：频率暂停/延迟配置 */
#define DA7280_REG_IRQ_EVENT_ACTUATOR_FAULT 0x81
#define DA7280_REG_IRQ_STATUS2     0x82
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
#define DA7280_OP_MODE_DRO         0x01U
#define DA7280_OP_MODE_RTWM        0x03U

/* SEQ_CTL1：bit2 FREQ_WAVEFORM_TIMEBASE(1=快速时基)，bit1 WAVEGEN_MODE，
 * bit0 SEQ_CONTINUE */
#define DA7280_SEQ_CTL1_FAST_TIMEBASE (1U << 2)
#define DA7280_SEQ_CTL1_MASK          0x07U

/* CIF_I2C1：bit7 I2C_WR_MODE(0=自增，1=重复) */
#define DA7280_CIF_WR_MODE_BIT  (1U << 7)

/* MEM_CTL2：bit7 WAV_MEM_LOCK(1=解锁，0=锁定) */
#define DA7280_MEM_UNLOCK_BIT   (1U << 7)

/* ============================ 马达型号选择 ============================ */

/*
 * 编译期开关：为不同马达的设备烧录固件时，只需修改 HAPTIC_MOTOR_SELECT。
 *   HAPTIC_MOTOR_NFP_ELV081530：旧款 NFP-ELV081530（170±8 Hz、0.9 Vrms 额定、
 *                               9±1 Ω、130 mArms max），沿用已验证的芯片参数。
 *   HAPTIC_MOTOR_LRA130_8OHM ：新款 130 Hz LRA（1.2 Vrms 额定、8±10% Ω、
 *                               170 mA max、上升/下降 ≤40 ms、X 轴方向）。
 * 两颗马达的 ACTUATOR_NOMMAX/ABSMAX/IMAX 与初始 LRA 周期完全独立；
 * 切换型号不会改写另一套数据。也支持编译命令 -DHAPTIC_MOTOR_SELECT=...
 * 覆盖这里的默认值（#ifndef 保护）。当前默认选择新款以便上板调教。
 */
#define HAPTIC_MOTOR_NFP_ELV081530 0
#define HAPTIC_MOTOR_LRA130_8OHM   1
#ifndef HAPTIC_MOTOR_SELECT
#define HAPTIC_MOTOR_SELECT        HAPTIC_MOTOR_LRA130_8OHM
#endif

#if HAPTIC_MOTOR_SELECT == HAPTIC_MOTOR_NFP_ELV081530

/* 旧款 NFP-ELV081530：以下寄存器值完全沿用已实机验证的旧配置，不做重算，
 * 保证旧设备烧录后手感/行为不变。
 * - NOMMAX=0x28 → 40×23.4 mV = 0.936 Vrms（额定 0.9 Vrms 工作范围内）。
 * - ABSMAX=0x38 → 56×23.4 mV = 1.3104 Vp（旧机实际调参值，保留）。
 * - IMAX=0x16   → 7.2×(22+4) = 187.2 mA 峰值（旧机实际调参值，保留）。
 * - LRA_PER=4261 → H=4261/128=33(0x21)，L=4261%128=37(0x25)，
 *   对应 176.0 Hz（旧马达实测谐振约 176 Hz，位于 170±8 Hz 规格内）。 */
#define HAPTIC_MOTOR_PROFILE_NAME "NFP-ELV081530"
#define HAPTIC_MOTOR_NOMINAL_HZ   176U
#define HAPTIC_ACTUATOR_NOMMAX    0x28
#define HAPTIC_ACTUATOR_ABSMAX    0x38
#define HAPTIC_ACTUATOR_IMAX      0x16
#define HAPTIC_LRA_PER_H          0x21
#define HAPTIC_LRA_PER_L          0x25

#elif HAPTIC_MOTOR_SELECT == HAPTIC_MOTOR_LRA130_8OHM

/* 新款 130 Hz LRA（规格：Rated 1.2 Vrms AC sine、8 Ω±10%、Rated Current
 * Max 170 mA、130 Hz、Rising/Falling ≤40 ms、X 轴、1.4 G min）。按 DA7280
 * 数据手册 Rev.3.0 §5.6.2 换算：
 * - ACTUATOR_NOMMAX：每步 23.4 mV，1.2 Vrms / 23.4 mV = 51.28。
 *   取 51(0x33) → 1.1934 Vrms，最接近且不超过额定 1.2 Vrms
 *   （52=1.2168 Vrms 已超过额定值）。AMP=15/15 的稳态满幅即该电压。
 * - ACTUATOR_ABSMAX：手册只给出额定有效值，没有额外过驱动峰值规格，
 *   因此把绝对峰值上限保守地设为额定正弦峰值：
 *   1.2 Vrms × √2 = 1.697 Vp，取 72(0x48) → 72×23.4 mV = 1.6848 Vp
 *   （73=1.7082 Vp 超过正弦峰值）。Active Acceleration/Rapid Stop 只能
 *   在 NOMMAX 与此 ABSMAX 之间短时过驱动/制动，不会超过额定正弦峰值。
 * - ACTUATOR_IMAX：最高峰值 ABSMAX/Znom = 1.6848 Vp / 8 Ω = 210.6 mA。
 *   IMAX=0x1A → 7.2×(26+4) = 216 mA 峰值，略高于 210.6 mA，避免 8 Ω
 *   标称阻抗下电流环削顶（0x19=208.8 mA 不够）。对应正弦有效值
 *   216/√2 ≈ 152.7 mArms < 规格 170 mA Max；即使 8 Ω-10%=7.2 Ω 时
 *   峰值 1.6848/7.2 ≈ 234 mAp（有效值 165.5 mArms）也未超过额定。
 * - LRA_PER：装壳后实测谐振约 137 Hz（Frequency Tracking 曾在低幅度
 *   短脉冲间于 132↔141 Hz 摆动）；固定驱动采用 137.0 Hz：
 *   周期计数 = 1/(137 × 1333.32e-9) ≈ 5474.5，取 5474；
 *   H=5474/128=42(0x2A)，L=5474%128=98(0x62)，对应 137.01 Hz。
 * - V2I_FACTOR：与旧款相同，不预先覆盖；首播首个半周期自动测阻抗并更新
 *   （§5.7.3）；实测样片约 9.0~9.8 Ω（标称 8 Ω±10%，样片偏高）。 */
#define HAPTIC_MOTOR_PROFILE_NAME "LRA-137Hz-8ohm"
#define HAPTIC_MOTOR_NOMINAL_HZ   137U
#define HAPTIC_ACTUATOR_NOMMAX    0x33
#define HAPTIC_ACTUATOR_ABSMAX    0x48
#define HAPTIC_ACTUATOR_IMAX      0x1A
#define HAPTIC_LRA_PER_H          0x2A	
#define HAPTIC_LRA_PER_L          0x63

#else
#error "Unsupported HAPTIC_MOTOR_SELECT: use HAPTIC_MOTOR_NFP_ELV081530 or HAPTIC_MOTOR_LRA130_8OHM"
#endif

/* TOP_CFG1：
 * - BASE 用于 DRO 宽频扫频：LRA + Embedded Mode（诊断时可关闭）+
 *   BEMF_SENSE_EN，关闭 FREQ_TRACK_EN/ACCELERATION_EN/RAPID_STOP_EN；
 * - RUN 用于 RTWM 单次波形：默认与 BASE 相同（纯固定频率 + 手动反相刹车）；
 *   HAPTIC_TEST_RAPID_STOP_EN=1 时追加 FREQ_TRACK_EN 与 RAPID_STOP_EN。 */
#if HAPTIC_DIAG_LOG && HAPTIC_DIAG_DISABLE_EMBEDDED
#define HAPTIC_CFG1_EMBEDDED_VALUE 0
#else
#define HAPTIC_CFG1_EMBEDDED_VALUE DA7280_CFG1_EMBEDDED_MODE
#endif
#define HAPTIC_TOP_CFG1_BASE_VALUE \
    (HAPTIC_CFG1_EMBEDDED_VALUE | DA7280_CFG1_BEMF_SENSE_EN)
#if HAPTIC_TEST_RAPID_STOP_EN
#define HAPTIC_TOP_CFG1_RUN_VALUE \
    (HAPTIC_TOP_CFG1_BASE_VALUE | DA7280_CFG1_FREQ_TRACK_EN | \
     DA7280_CFG1_RAPID_STOP_EN)
#else
#define HAPTIC_TOP_CFG1_RUN_VALUE HAPTIC_TOP_CFG1_BASE_VALUE
#endif

/* 关闭 Active Acceleration 时，PWL 与 DRO OVERRIDE_VAL 都使用有符号
 * 二补码格式（MEM_DATA_SIGNED=1）。 */
#define HAPTIC_CFG2_SIGNED_VALUE   DA7280_CFG2_MEM_DATA_SIGNED
#define HAPTIC_CFG2_STANDARD_VALUE DA7280_CFG2_MEM_DATA_SIGNED

/* DRO 连续震动参数：
 * - 充电插入/结束：800 ms 连续宽频扫频，20 ms 更新一次（约 40 个连续
 *   台阶），频率 84↔232 Hz 线性升降；幅度包络两端 6%(约48ms)平滑淡入/
 *   淡出，本体从 30% 线性升到 100%（反向波形为严格时间反演）。
 * - 开机/关机：500 ms 固定谐振频率连续嗡鸣；开机平滑淡入-保持-淡出，
 *   关机淡入更快、尾部淡出更长（能量衰减感），全程无静音分段。 */
#define HAPTIC_DRO_TICK_MS            20U
#define HAPTIC_CHARGE_MS              800U
#define HAPTIC_CHARGE_FADE_PERMILLE   60U
#define HAPTIC_CHARGE_FREQ_LOW_HZ     84U
#define HAPTIC_CHARGE_FREQ_HIGH_HZ    232U
#define HAPTIC_CHARGE_AMP_START_PERM  300U
#define HAPTIC_POWER_ON_FADE_IN_MS    100U
#define HAPTIC_POWER_ON_FADE_OUT_MS   100U
#define HAPTIC_POWER_OFF_FADE_IN_MS   60U
#define HAPTIC_POWER_OFF_FADE_OUT_MS  250U

typedef enum {
    DRO_PATTERN_CHARGE_IN = 0,
    DRO_PATTERN_CHARGE_OUT,
    DRO_PATTERN_POWER_ON,
    DRO_PATTERN_POWER_OFF,
} dro_pattern_t;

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
 * bits3:0=AMP：关闭 AA 时为 4-bit 二补码（+7/-7 满幅，0xD=-3、0xE=-2，
 * 0x8=-8 硬件按 -7 解释）。
 *
 * 装壳调参结论：装壳后裸马达残余杂音主要来自外壳耦合；关闭 Active
 * Acceleration 与频率跟踪后，固定 137 Hz 驱动避免短脉冲内跟踪在
 * 132↔141 Hz 摆动。每个 RTWM 脉冲采用“1 tb 快速上升 + 保持 + 反相
 * 刹车尾”：刹车方向与驱动相反，点击按下 +6→-7、抬起 +4→-5（比驱动深
 * 一档更干脆），棘轮 +6→-7；刹车 3 tb=4.08 ms，长脉冲 5.44 ms 时基下
 * 刹车 1 tb=5.44 ms；序列末尾非零值由芯片自动补零停止。
 *
 * Snippet 1 —— 点击按下 / 开关落位：+6/7：
 *   ramp 0→+6 over 1 tb (0x86，1.36 ms)
 *   step hold +6 for 6 tb (0x56，8.16 ms)
 *   显式反相刹车：step to -7 for 3 tb (0x29，4.08 ms；比驱动深一档)，
 *   序列末尾非零值由硬件自动补零停止，总 1+6+3=10 tb = 13.6 ms。
 * Snippet 2 —— 点击抬起：+4/7（轻于按下）：
 *   ramp 0→+4 over 1 tb (0x84，1.36 ms)
 *   step hold +4 for 6 tb (0x54，8.16 ms)
 *   显式反相刹车：step to -5 for 3 tb (0x2B，4.08 ms)，总 13.6 ms。
 * Snippet 3 —— 开关起始（拨动第一段，重点加强冲击力）：
 *   ramp 0→+7 over 1 tb   (0x87，1.36 ms 快上升)
 *   step hold +7 for 8 tb (0x77，10.88 ms 满幅保持)
 *   step to -7 for 3 tb   (0x29，4.08 ms 反相刹车；随后静音帧归零)
 *   总 1+8+3=12 tb × 1.36 ms = 16.32 ms。旧版仅保持 2 tb（总 8.16 ms），
 *   正向驱动时间只有 4.08 ms，用户反馈第一段“冲击力不足”；现在保持满幅
 *   +7 并把正向驱动延长到 12.24 ms（约为单击按下的 1.3 倍），反相刹车
 *   仍为 3 tb，收束干脆且不增加峰值幅度。
 * Snippet 4 —— 开机/关机长震动：第一/第三段渐强 (~48.96 ms @5.44 ms 时基)
 *   +6：ramp 0→+6 over 3 tb (0xA6)
 *       hold +6 for 3 tb    (0x26)
 *       ramp +6→0 over 3 tb (0xA0)
 * Snippet 5 —— 开机/关机长震动：中间主段 (~65.28 ms @5.44 ms 时基)
 *   +7：ramp 0→+7 over 4 tb (0xB7)
 *       hold +7 for 4 tb    (0x37)
 *       ramp +7→0 over 4 tb (0xB0)
 * Snippet 6 —— 滚轮棘轮：“咔哒”单档短震动（+6/7，数据 0x86/0x56/0x29）
 *   ramp 0→+6 over 1 tb    (0x86)
 *   step hold +6 for 6 tb  (0x56)
 *   step to -7 for 3 tb    (0x29，刹车 4.08 ms)
 *   总 1+6+3=10 tb × 1.36 ms = 13.6 ms，序列结束自动归零。
 *   实机微调后与点击按下使用相同幅度与刹车深度。
 * Snippet 7 —— 计时结束/通知展开“短”脉冲（+7，fast 1.36 ms 时基）
 *   ramp 0→+7 over 2 tb   (0x97)
 *   step hold +7 for 8 tb (0x77)
 *   step hold +7 for 3 tb (0x27)
 *   step to -7 for 3 tb   (0x29，反相刹车 4.08 ms)
 *   2+8+3+3 = 16 tb × 1.36 ms = 21.76 ms，序列结束自动归零。
 * Snippet 8 —— 计时结束/通知展开“长”脉冲（+7，5.44 ms 时基）
 *   ramp 0→+7 over 4 tb   (0xB7)
 *   step hold +7 for 8 tb (0x77)
 *   step hold +7 for 8 tb (0x77)
 *   step hold +7 for 8 tb (0x77)
 *   step to -7 for 1 tb   (0x09，反相刹车 5.44 ms)
 *   4+8+8+8+1 = 29 tb × 5.44 ms = 157.76 ms；长脉冲尾部也由反相刹车
 *   收束，之后由静音帧/序列结束归零。
 *
 * 帧编码（手册 §5.8.3，FREQ_WAVEFORM_TIMEBASE=1）：
 *   Byte1 = COMMAND_TYPE(0) | GAIN[1:0] | TIMEBASE[1:0] | SNP_ID_L[2:0]
 *           TIMEBASE 00=1.36 ms，01=5.44 ms
 *   Byte2（可选，COMMAND_TYPE=1）：
 *           bit7=1 | SNP_ID_LOOP[3:0]<<3 | FREQ_CMD<<2 | FREQ[8]<<1 | SNP_ID_H
 *   现有 SNP1..SNP7 的 ID 可直接放入 SNP_ID_L（<=7）；新增的 SNP8 需要
 *   Byte2 的 SNP_ID_H=1（0x81 = 命令字节 | SNP_ID_H），循环次数为 0
 *   （即播放 1 次）。
 *
 * Sequence 0 —— click down：frame SNP1，gain 0 dB，fast 1.36 ms → 0x01
 * Sequence 1 —— click up  ：frame SNP2，gain 0 dB，fast 1.36 ms → 0x02
 * Sequence 2 —— switch：与 LVGL 默认 switch 旋钮 120 ms 动画同步
 *   frame 0: SNP3，fast 1.36 ms → 0x03（加强后的起始脉冲 16.32 ms，
 *            满幅保持 10.88 ms + 4.08 ms 反相刹车）
 *   frame 1: 内置 SNP0 静音（2 tb），5.44 ms 时基，循环 9 次：
 *            Byte1=0x08(COMMAND_TYPE=0, GAIN=0, TIMEBASE=01, SNP=0)
 *            Byte2=0xC0(COMMAND_TYPE=1, SNP_ID_LOOP=8 → 9 次)
 *            9 × 2 × 5.44 ms = 97.92 ms
 *   frame 2: 复用 SNP1，fast 1.36 ms → 0x01（落位脉冲 10 tb=13.6 ms，含反相刹车）
 *   起始脉冲加长 8.16 ms 后，静音由 10 次减为 9 次（少 10.88 ms），
 *   落位脉冲从 16.32 + 97.92 = 114.24 ms 开始，中心约 121.04 ms，
 *   仍落在 120 ms 动画末尾附近，不改变开关动画时长与落位同步。
 * Sequence 3 —— 开机/关机长震动：三段“中—强—中”渐强波形，约 206.72 ms
 *   frame 0: SNP4，5.44 ms 时基 → 0x0C（48.96 ms）
 *   frame 1: 静音 SNP0，5.44 ms 时基，循环 2 次 → 0x08,0x88（21.76 ms）
 *   frame 2: SNP5，5.44 ms 时基 → 0x0D（65.28 ms）
 *   frame 3: 静音 SNP0，5.44 ms 时基，循环 2 次 → 0x08,0x88（21.76 ms）
 *   frame 4: SNP4，5.44 ms 时基 → 0x0C（48.96 ms）
 *   总时长 206.72 ms；这是旧版三段式开关机序列（现已不再触发，
 *   开机/关机改用下方 DRO 连续长震动，仅保留波形内存布局兼容）。
 * Sequence 4 —— 滚轮棘轮：frame SNP6，gain 0 dB，fast 1.36 ms → 0x06
 *   （13.6 ms 单个轻短“咔哒”，含反相刹车，时钟滚轮跨档时触发）
 * Sequence 5 —— 计时结束“短”脉冲：frame SNP7，fast 1.36 ms → 0x07
 *   （21.76 ms，含反相刹车；由 worker 在两短一长节拍和十轮循环中反复触发）
 * Sequence 6 —— 计时结束“长”脉冲：frame SNP8，5.44 ms 时基 → 0x08,0x81
 *   （157.76 ms，含 5.44 ms 反相刹车；SNP8 的 ID 高位由 Byte2 的 SNP_ID_H=1 提供）
 * Sequence 7 —— 通知栏展开“一长一短”：一次触发即可由硬件顺序播放
 *   frame 0: SNP8，5.44 ms → 0x08,0x81（157.76 ms 长震动，含反相刹车）
 *   frame 1: 内置 SNP0 静音，5.44 ms 时基，循环 5 次 → 0x08,0xA0
 *            Byte2=0xA0：COMMAND_TYPE=1 | SNP_ID_LOOP=4（播放 5 次），
 *            每次 2×5.44=10.88 ms，共 54.4 ms 静音间隔。
 *            原实现是两个独立静音 frame（仅 21.76 ms），两下震动间隔
 *            太短、不易分辨；增大到 54.4 ms 后长、短两段明显分开。
 *   frame 2: SNP7，fast 1.36 ms → 0x07（21.76 ms 短震动，含反相刹车）
 *   总时长约 233.92 ms（157.76 + 54.4 + 21.76）。
 *
 * 充电充能/泄放连续扫频不再使用 RTWM 波形内存，而由 worker 通过 DRO
 * 模式（OVERRIDE_VAL + LRA_PER 实时更新）以 20 ms 步进连续插值输出，
 * 详见下方 dro_* 实现；这里仅保留原来的 8 snippets / 8 sequences，
 * 波形内存仍占用 67 字节，剩余字节填 0。
 *
 * 内存布局（8 snippets / 8 sequences）：
 *   0x00..0x01 header：0x08, 0x08
 *   0x02..0x09 snippet end pointers: 0x14,0x17,0x1A,0x1D,0x20,0x23,0x27,0x2C
 *   0x0A..0x11 sequence end pointers: 0x2D,0x2E,0x32,0x39,0x3A,0x3B,0x3D,0x42
 *   0x12..0x2C snippet data（SNP1..SNP8，共 27 字节）
 *   0x2D..0x42 sequence data（SEQ0..SEQ7，共 22 字节）
 * 总占用 67 字节（0..66 / 0x00..0x42），剩余字节填 0。
 */
static const uint8_t s_waveform_mem[100] = {
    /* header: 8 snippets, 8 sequences */
    0x08, 0x08,
    /* snippet end pointers: SNP1..SNP8 */
    0x14, 0x17, 0x1A, 0x1D, 0x20, 0x23, 0x27, 0x2C,
    /* sequence end pointers: SEQ0..SEQ7 */
    0x2D, 0x2E, 0x32, 0x39, 0x3A, 0x3B, 0x3D, 0x42,
    /* 以下片段低 4 位均为关闭 AA 时的有符号二补码幅度 */
    /* index 0x12..0x14: SNP1 click-down / switch-end (+6, 刹车 -7) */
    HAPTIC_SNP1_CLICK_BYTES,
    /* index 0x15..0x17: SNP2 click-up (+4, 刹车 -5) */
    HAPTIC_SNP2_CLICK_BYTES,
    /* index 0x18..0x1A: SNP3 switch-start (+7 1+8 tb, 刹车 -7 3 tb=16.32 ms) */
    0x87, 0x77, 0x29,
    /* index 0x1B..0x1D: SNP4 long swell A (+6 @5.44 ms, 旧序列保留) */
    0xA6, 0x26, 0xA0,
    /* index 0x1E..0x20: SNP5 long swell B (+7 @5.44 ms, 旧序列保留) */
    0xB7, 0x37, 0xB0,
    /* index 0x21..0x23: SNP6 roller ratchet tick (+6 1+6 tb, 刹车 -7 3 tb=13.6 ms) */
    0x86, 0x56, 0x29,
    /* index 0x24..0x27: SNP7 timer short pulse (+7, 刹车 -7 3 tb=21.76 ms) */
    0x97, 0x77, 0x27, 0x29,
    /* index 0x28..0x2C: SNP8 timer long pulse (+7 @5.44 ms, 刹车 -7 1 tb=157.76 ms) */
    0xB7, 0x77, 0x77, 0x77, 0x09,
    /* index 0x2D: SEQ0 click-down */
    0x01,
    /* index 0x2E: SEQ1 click-up */
    0x02,
    /* index 0x2F..0x32: SEQ2 switch (16.32 ms start + 97.92 ms silence + SNP1 end) */
    0x03, 0x08, 0xC0, 0x01,
    /* index 0x33..0x39: SEQ3 boot/shutdown long pattern (206.72 ms) */
    0x0C, 0x08, 0x88, 0x0D, 0x08, 0x88, 0x0C,
    /* index 0x3A: SEQ4 roller ratchet tick */
    0x06,
    /* index 0x3B: SEQ5 timer short pulse (SNP7 @1.36 ms) */
    0x07,
    /* index 0x3C..0x3D: SEQ6 timer long pulse (SNP8 @5.44 ms, SNP_ID_H=1) */
    0x08, 0x81,
    /* index 0x3E..0x42: SEQ7 notify expand long + 54.4 ms silence + short */
    0x08, 0x81, 0x08, 0xA0, 0x07,
};

_Static_assert(sizeof(s_waveform_mem) == 100, "DA7280 waveform memory is 100 bytes");

/* ============================ 运行时状态 ============================ */

enum {
    HAPTIC_SEQ_CLICK_DOWN = 0,
    HAPTIC_SEQ_CLICK_UP = 1,
    HAPTIC_SEQ_SWITCH = 2,
    HAPTIC_SEQ_POWER = 3, /* 旧三段式序列（保留索引，不再触发） */
    HAPTIC_SEQ_RATCHET = 4, /* 滚轮棘轮：单个轻短“咔哒” */
    HAPTIC_SEQ_TIMER_SHORT = 5, /* 计时结束提醒：短脉冲（21.76 ms） */
    HAPTIC_SEQ_TIMER_LONG = 6, /* 计时结束提醒：长脉冲（157.76 ms） */
    HAPTIC_SEQ_NOTIFY = 7, /* 通知栏展开：一长一短 */
};

/* 计时结束/闹钟“两短一长”提醒节拍（由 haptic worker 用单调时钟驱动）：
 *   0 ms 短、100 ms 短、200 ms 长（实际 157.76 ms），下一轮在 800 ms
 *   开始；一轮周期约 800 ms。番茄钟请求 10 轮（最后一段约 7588 ms 结束），
 * 闹钟请求 60 轮（最后一段约 47588 ms 结束），轮数由启动命令传入。
 * 逻辑 active 覆盖最后一段长震动的实际时长，通知栏在 active 为 false
 * 之前（即震动真正结束前）不得自动收起。 */
#define HAPTIC_TIMER_ALARM_ROUNDS    10U
#define HAPTIC_ALARM_STEP_MS         100U
#define HAPTIC_ALARM_ROUND_MS        800U
#define HAPTIC_ALARM_LONG_MS         158U
#define HAPTIC_ALARM_END_MARGIN_MS   30U

/* 队列内部使用的控制消息：高于公开 haptic_event_t 的取值范围。 */
#define HAPTIC_MSG_ALARM_START       0x80U
#define HAPTIC_MSG_ALARM_STOP        0x81U

/* 队列元素：普通事件 rounds=0；闹钟启动携带总轮数（1..255）。 */
typedef struct {
    uint8_t code;
    uint8_t rounds;
} haptic_queue_msg_t;

static i2c_master_dev_handle_t s_dev;
/* 仅 haptic worker 访问：当前 DA7280 是否为宽频扫频配置（关闭频率跟踪、
 * Active Acceleration、Rapid Stop）。播放普通序列前自动恢复标准配置。 */
static bool s_wideband_mode;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static atomic_bool s_ready;
/* active 由 API 在入队成功时立即置 true，worker 在自然播完/停止/故障时
 * 清 false；stop_requested 是队列满时的兜底停止请求。 */
static atomic_bool s_alarm_active;
static atomic_bool s_alarm_stop_requested;
/* 以下计时提醒状态只由 haptic worker 读写。 */
static bool s_alarm_running;
static uint8_t s_alarm_round;
static uint8_t s_alarm_rounds_total;
static uint8_t s_alarm_step;
static int64_t s_alarm_next_us;
static int64_t s_alarm_end_us;
/* 连续震动（充电/开关机）DRO 状态（仅 haptic worker 读写）。
 * 每 20 ms 通过 I2C 更新 LRA_PER 与 OVERRIDE_VAL：充电做 84~232 Hz 线性
 * 扫频（800 ms），开关机在谐振频率输出连续长震动（500 ms），不再使用
 * RTWM 波形内存的三段式开关机序列。 */
static bool s_dro_running;
static dro_pattern_t s_dro_pattern;
static int64_t s_dro_t0_us;
static int64_t s_dro_next_us;
static uint8_t s_dro_last_h;
static uint8_t s_dro_last_l;
static uint8_t s_dro_last_amp;
/* FRQ_LRA_PER_L bit7 为保留位；DRO 频繁更新低频字节时只读一次保留原值，
 * 避免每 20 ms 做读-改-写回读触发异步回读误判。 */
static uint8_t s_dro_lra_per_l_rsv;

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

    const uint8_t value = (uint8_t)((before & (uint8_t)~mask) | target);
    ret = da7280_write_reg(reg, value);
    if (ret != ESP_OK) return ret;

    uint8_t after = 0;
    ret = da7280_read_reg(reg, &after);
    if (ret != ESP_OK) return ret;
    if ((after & mask) != target) {
        /* 实板看到 P4 单独复位（DA7280 仍带电）后的第一次初始化里，
         * FRQ_LRA_PER_L(0x0B) 写入返回成功但立即回读仍是旧值，导致整次
         * 初始化失败并推迟 2 s 重试；第二次初始化即正常。这里针对
         * 回读不一致做一次有界重写（等待 1 ms 再回读），避免为一次
         * 瞬时写入/回读不同步付出整个启动反馈延迟。 */
        ESP_LOGW(TAG, "reg 0x%02X readback mismatch: want 0x%02X got 0x%02X (mask 0x%02X); retrying",
                 (unsigned)reg, (unsigned)target, (unsigned)after,
                 (unsigned)mask);
        vTaskDelay(pdMS_TO_TICKS(1));
        ret = da7280_write_reg(reg, value);
        if (ret != ESP_OK) return ret;
        ret = da7280_read_reg(reg, &after);
        if (ret != ESP_OK) return ret;
        if ((after & mask) != target) {
            ESP_LOGW(TAG, "reg 0x%02X readback still mismatched: want 0x%02X got 0x%02X (mask 0x%02X)",
                     (unsigned)reg, (unsigned)target, (unsigned)after,
                     (unsigned)mask);
            return ESP_ERR_INVALID_RESPONSE;
        }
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

    uint8_t payload[sizeof(s_waveform_mem)];
    memcpy(payload, s_waveform_mem, sizeof(payload));

    uint8_t tx[1 + sizeof(s_waveform_mem)];
    tx[0] = base;
    memcpy(tx + 1, payload, sizeof(payload));
    ret = i2c_master_transmit(s_dev, tx, sizeof(tx), HAPTIC_I2C_TIMEOUT_MS);

    if (ret == ESP_OK) {
        uint8_t verify[sizeof(s_waveform_mem)];
        ret = i2c_master_transmit_receive(s_dev, &base, 1, verify,
                                          sizeof(verify), HAPTIC_I2C_TIMEOUT_MS);
        if (ret == ESP_OK && memcmp(verify, payload, sizeof(verify)) != 0) {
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

    /* 2) RTWM 运行配置：默认固定频率（关闭跟踪/AA/Rapid Stop）；实验开启
     *    HAPTIC_TEST_RAPID_STOP_EN 时追加频率跟踪 + Rapid Stop。 */
    ret = da7280_update_reg(DA7280_REG_TOP_CFG1, DA7280_CFG1_VALUE_MASK,
                            HAPTIC_TOP_CFG1_RUN_VALUE);
    if (ret != ESP_OK) return ret;

    /* 3) 关闭 Active Acceleration 时波形使用有符号二补码格式。 */
    ret = da7280_update_reg(DA7280_REG_TOP_CFG2,
                            DA7280_CFG2_MEM_DATA_SIGNED,
                            HAPTIC_CFG2_STANDARD_VALUE);
    if (ret != ESP_OK) return ret;

    /* 4) 快速时基 1.36/5.44/21.76/43.52 ms；普通波形模式，不连续续播。 */
    ret = da7280_update_reg(DA7280_REG_SEQ_CTL1, DA7280_SEQ_CTL1_MASK,
                            DA7280_SEQ_CTL1_FAST_TIMEBASE);
    if (ret != ESP_OK) return ret;

#if HAPTIC_TEST_RAPID_STOP_EN
    /* 4b) Rapid Stop 实验：配置 TOP_INT_CFG8[6:4] 制动阈值与 [3:0]
     * BEMF 跟踪下限（保留 bit7）。 */
    ret = da7280_update_reg(
        DA7280_REG_TOP_INT_CFG8, 0x7FU,
        (uint8_t)(((HAPTIC_TEST_RAPID_STOP_LIM & 7U) << 4) |
                  (HAPTIC_TEST_FRQ_TRACK_BEMF_LIM & 0x0FU)));
    if (ret != ESP_OK) return ret;
#endif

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
    s_wideband_mode = false; /* 初始化已写回标准 CFG1 与默认 LRA_PER */

    ESP_LOGI(TAG, "DA7280 ready: rev=0x%02X, motor=%s (fixed %u Hz)",
             (unsigned)rev, HAPTIC_MOTOR_PROFILE_NAME,
             (unsigned)HAPTIC_MOTOR_NOMINAL_HZ);
    ESP_LOGI(TAG, "Motor cfg: NOMMAX=0x%02X (%u mVrms) ABSMAX=0x%02X (%u mVp) "
             "IMAX=0x%02X (%u mAp) LRA_PER=0x%02X/0x%02X CFG1=0x%02X",
             (unsigned)HAPTIC_ACTUATOR_NOMMAX,
             ((unsigned)HAPTIC_ACTUATOR_NOMMAX * 234U) / 10U,
             (unsigned)HAPTIC_ACTUATOR_ABSMAX,
             ((unsigned)HAPTIC_ACTUATOR_ABSMAX * 234U) / 10U,
             (unsigned)HAPTIC_ACTUATOR_IMAX,
             (72U * ((unsigned)HAPTIC_ACTUATOR_IMAX + 4U)) / 10U,
             (unsigned)HAPTIC_LRA_PER_H, (unsigned)HAPTIC_LRA_PER_L,
             (unsigned)HAPTIC_TOP_CFG1_RUN_VALUE);
    ESP_LOGI(TAG, "Waveform mode: signed PWL + reverse brake; "
             "RAPID_STOP=%d", HAPTIC_TEST_RAPID_STOP_EN);
#if HAPTIC_TEST_RAPID_STOP_EN
    ESP_LOGI(TAG, "Rapid Stop cfg: LIM=%u BEMF_LIM=%u",
             (unsigned)HAPTIC_TEST_RAPID_STOP_LIM,
             (unsigned)HAPTIC_TEST_FRQ_TRACK_BEMF_LIM);
#endif
    return ESP_OK;
}

/* DRO 播放中的频率实时更新：直接写寄存器、不做立即回读校验。
 * 实机现象：DRO 运行中写入 LRA_PER 后芯片按半周期异步切换，立即回读
 * 可能仍是旧值，da7280_update_reg() 会把这种正常时序误判为写失败，
 * 导致扫频中途/结束后重新初始化并误播开机长震动。
 * bit7 保留位在 dro_start() 进入 DRO 前读取一次并保存。 */
static esp_err_t da7280_write_lra_period_dro(uint8_t per_h, uint8_t per_l)
{
    esp_err_t ret = da7280_write_reg(DA7280_REG_FRQ_LRA_PER_H, per_h);
    if (ret != ESP_OK) return ret;
    return da7280_write_reg(DA7280_REG_FRQ_LRA_PER_L,
                            (uint8_t)(per_l | s_dro_lra_per_l_rsv));
}

/* 读一次保留其他位、写目标值但不立即回读校验；用于 DRO 退出恢复：
 * 停止输出后芯片内部周期/模拟状态可能还需要一个半周期稳定，立即回读
 * 同样可能得到过渡值，不能据此判定 I2C 写失败。 */
static esp_err_t da7280_write_masked_no_readback(uint8_t reg, uint8_t mask,
                                                 uint8_t target)
{
    uint8_t before = 0;
    esp_err_t ret = da7280_read_reg(reg, &before);
    if (ret != ESP_OK) return ret;
    return da7280_write_reg(reg,
                            (uint8_t)((before & (uint8_t)~mask) | target));
}

/* 退出宽频 DRO 配置，恢复普通 RTWM 固定频率运行配置：
 * MEM_DATA_SIGNED=1（有符号 4-bit 波形）、HAPTIC_LRA_PER（固定频率周期）
 * 与 HAPTIC_TOP_CFG1_RUN_VALUE（默认关闭 tracking/AA/Rapid Stop；
 * Rapid Stop 实验开启时恢复跟踪 + Rapid Stop）。
 *
 * 两个实机时序问题都在这里处理：
 * 1) DRO 播放中/刚停止时芯片按半周期异步更新，立即回读 LRA_PER 可能是
 *    旧值，update_reg() 会误判写失败并触发 1 秒后的重新初始化/开机长震；
 *    因此恢复使用无回读校验的直接写。
 * 2) OVERRIDE_VAL=0/停止输出需要在过零处生效。充电结束扫频的低频终点是
 *    84 Hz（半周期约 6 ms），若马上把 LRA_PER 改回固定工作频率并恢复
 *    CFG1，低频段残留输出会短暂变成一段无频率变化的拖尾（充电插入终点
 *    232 Hz 半周期短，所以不明显）。这里等待 12 ms（超过 84 Hz 的一个
 *    完整周期）确保静音/停止确实生效，再写回固定频率与配置。 */
static esp_err_t da7280_restore_standard_mode(void)
{
    if (!s_wideband_mode) return ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(12));
    esp_err_t ret = da7280_write_masked_no_readback(
        DA7280_REG_TOP_CFG2, DA7280_CFG2_MEM_DATA_SIGNED,
        HAPTIC_CFG2_STANDARD_VALUE);
    if (ret == ESP_OK)
        ret = da7280_write_lra_period_dro(HAPTIC_LRA_PER_H,
                                          HAPTIC_LRA_PER_L);
    if (ret == ESP_OK)
        ret = da7280_write_masked_no_readback(
            DA7280_REG_TOP_CFG1, DA7280_CFG1_VALUE_MASK,
            HAPTIC_TOP_CFG1_RUN_VALUE);
    if (ret == ESP_OK) {
        s_wideband_mode = false;
        ESP_LOGI(TAG, "Output config: fixed-frequency RTWM");
    }
    return ret;
}

/* RTWM 触发：先清 SEQ_START 停止上一段（同时保证 RTWM 模式），若芯片
 * 仍处于充电宽频 DRO 配置则先恢复标准配置，再清旧事件、选择 sequence，
 * 最后写 SEQ_START=1 触发。普通序列正常路径不产生额外 I2C 写。 */
static esp_err_t da7280_play_sequence(uint8_t seq_id)
{
    esp_err_t ret = da7280_write_reg(DA7280_REG_TOP_CTL1, DA7280_OP_MODE_RTWM);
    if (ret != ESP_OK) return ret;
    ret = da7280_restore_standard_mode();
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

/* ============================ 连续震动（DRO） ============================ */

/* 频率 → LRA_PER 周期计数：1/(Hz × 1333.32 ns)
 * = 750007.5 / Hz，四舍五入用定点整数除法避免浮点/库依赖。 */
static uint32_t dro_period_count(uint32_t hz)
{
    if (hz < 25U) hz = 25U;
    return (750007500U + hz * 500U) / (hz * 1000U);
}

static bool dro_is_charge(dro_pattern_t pattern)
{
    return pattern == DRO_PATTERN_CHARGE_IN ||
           pattern == DRO_PATTERN_CHARGE_OUT;
}

static uint32_t dro_duration_ms(dro_pattern_t pattern)
{
    return dro_is_charge(pattern) ? HAPTIC_CHARGE_MS : HAPTIC_POWER_MS;
}

static uint32_t charge_hz_at(uint32_t phase)
{
    return HAPTIC_CHARGE_FREQ_LOW_HZ +
           ((HAPTIC_CHARGE_FREQ_HIGH_HZ - HAPTIC_CHARGE_FREQ_LOW_HZ) *
            phase + 500U) / 1000U;
}

/* phase 0..1000：0=充能起点(84Hz/最低能量)，1000=充能终点(232Hz/最高能量)。
 * 幅度包络：首尾各 6% 平滑淡入/淡出；本体从 30% 线性升到 100%。
 * 返回 DRO OVERRIDE_VAL 0..127（ACCELERATION_EN=0 时正半幅 0..+100%）。 */
static uint8_t charge_amp_at(uint32_t phase)
{
    const uint32_t fade = HAPTIC_CHARGE_FADE_PERMILLE;
    uint32_t base = HAPTIC_CHARGE_AMP_START_PERM +
        ((1000U - HAPTIC_CHARGE_AMP_START_PERM) * phase) / 1000U;
    uint32_t edge = 1000U;
    if (phase < fade)
        edge = phase * 1000U / fade;
    else if (phase > 1000U - fade)
        edge = (1000U - phase) * 1000U / fade;
    const uint32_t permille = base * edge / 1000U;
    return (uint8_t)((permille * 127U + 500U) / 1000U);
}

/* 开机/关机连续长震动的幅度包络（0..127，线性上升/保持/线性下降）。
 * 开机：100 ms 淡入、300 ms 满幅、100 ms 淡出；
 * 关机：60 ms 淡入、190 ms 满幅、250 ms 长淡出（能量泄放感）。 */
static uint8_t power_amp_at(dro_pattern_t pattern, uint32_t elapsed_ms)
{
    if (elapsed_ms > HAPTIC_POWER_MS) elapsed_ms = HAPTIC_POWER_MS;
    const bool off = pattern == DRO_PATTERN_POWER_OFF;
    const uint32_t fade_in = off ? HAPTIC_POWER_OFF_FADE_IN_MS
                                 : HAPTIC_POWER_ON_FADE_IN_MS;
    const uint32_t fade_out = off ? HAPTIC_POWER_OFF_FADE_OUT_MS
                                  : HAPTIC_POWER_ON_FADE_OUT_MS;
    uint32_t permille = 1000U;
    if (elapsed_ms < fade_in) {
        permille = elapsed_ms * 1000U / fade_in;
    } else if (elapsed_ms > HAPTIC_POWER_MS - fade_out) {
        permille = (HAPTIC_POWER_MS - elapsed_ms) * 1000U / fade_out;
    }
    return (uint8_t)((permille * 127U + 500U) / 1000U);
}

/* 按已流逝毫秒计算并写入当前频率/幅度（只在值变化时写对应寄存器）。
 * 充电：rising 使用 phase 0→1000，falling 使用 1000-phase 时间反演。
 * 开关机：频率固定为马达标称谐振频率，只更新幅度包络。 */
static esp_err_t dro_apply_at(uint32_t elapsed_ms)
{
    esp_err_t ret = ESP_OK;
    if (dro_is_charge(s_dro_pattern)) {
        if (elapsed_ms > HAPTIC_CHARGE_MS) elapsed_ms = HAPTIC_CHARGE_MS;
        const uint32_t u = (uint32_t)(((uint64_t)elapsed_ms * 1000ULL) /
                                      HAPTIC_CHARGE_MS);
        const uint32_t phase = (s_dro_pattern == DRO_PATTERN_CHARGE_IN)
                                   ? u : (1000U - u);
        const uint32_t count = dro_period_count(charge_hz_at(phase));
        const uint8_t per_h = (uint8_t)(count / 128U);
        const uint8_t per_l = (uint8_t)(count % 128U);
        const uint8_t amp = charge_amp_at(phase);
        if (per_h != s_dro_last_h || per_l != s_dro_last_l) {
            ret = da7280_write_lra_period_dro(per_h, per_l);
            if (ret == ESP_OK) {
                s_dro_last_h = per_h;
                s_dro_last_l = per_l;
            }
        }
        if (ret == ESP_OK && amp != s_dro_last_amp) {
            ret = da7280_write_reg(DA7280_REG_TOP_CTL2, amp);
            if (ret == ESP_OK) s_dro_last_amp = amp;
        }
    } else {
        const uint8_t amp = power_amp_at(s_dro_pattern, elapsed_ms);
        if (amp != s_dro_last_amp) {
            ret = da7280_write_reg(DA7280_REG_TOP_CTL2, amp);
            if (ret == ESP_OK) s_dro_last_amp = amp;
        }
    }
    return ret;
}

static void dro_clear_state(void)
{
    s_dro_running = false;
    s_dro_pattern = DRO_PATTERN_CHARGE_IN;
    s_dro_t0_us = 0;
    s_dro_next_us = 0;
    s_dro_last_h = 0xFF;
    s_dro_last_l = 0xFF;
    s_dro_last_amp = 0xFF;
    s_dro_lra_per_l_rsv = 0;
}

/* 启动一次连续 DRO 震动（充电 800 ms 扫频 / 开关机 500 ms 固定频率长震）。
 * 配置流程：
 *   停止当前输出 -> 必要时恢复标准配置 -> CFG2 有符号(OVERRIDE_VAL) ->
 *   CFG1 关闭频率跟踪/加速/Rapid Stop -> 读一次保留位并写初始 LRA_PER
 *   与 OVERRIDE_VAL=0 -> TOP_CTL1.OPERATION_MODE=DRO(1) 开始输出；
 * 随后由 worker 每 20 ms 更新幅度/频率。 */
static esp_err_t dro_start(dro_pattern_t pattern)
{
    esp_err_t ret = da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
    if (ret == ESP_OK) ret = da7280_restore_standard_mode();
    if (ret == ESP_OK) {
        ret = da7280_update_reg(DA7280_REG_TOP_CFG2,
                                DA7280_CFG2_MEM_DATA_SIGNED,
                                HAPTIC_CFG2_SIGNED_VALUE);
    }
    if (ret == ESP_OK) {
        ret = da7280_update_reg(DA7280_REG_TOP_CFG1,
                                DA7280_CFG1_VALUE_MASK,
                                HAPTIC_TOP_CFG1_BASE_VALUE);
    }
    /* 进入 DRO 前先读一次 LRA_PER_L，保存 bit7 保留位供后续直接写回；
     * 此时输出已停止，回读值稳定。 */
    uint8_t per_l_now = 0;
    if (ret == ESP_OK) ret = da7280_read_reg(DA7280_REG_FRQ_LRA_PER_L, &per_l_now);
    if (ret != ESP_OK) return ret;
    s_wideband_mode = true;
    s_dro_pattern = pattern;
    s_dro_last_h = 0xFF;
    s_dro_last_l = 0xFF;
    s_dro_last_amp = 0xFF;
    s_dro_lra_per_l_rsv = per_l_now & 0x80U;

    uint32_t hz;
    if (pattern == DRO_PATTERN_CHARGE_IN) {
        hz = HAPTIC_CHARGE_FREQ_LOW_HZ;
    } else if (pattern == DRO_PATTERN_CHARGE_OUT) {
        hz = HAPTIC_CHARGE_FREQ_HIGH_HZ;
    } else {
        hz = HAPTIC_MOTOR_NOMINAL_HZ;
    }
    const uint32_t count = dro_period_count(hz);
    ret = da7280_write_lra_period_dro((uint8_t)(count / 128U),
                                      (uint8_t)(count % 128U));
    if (ret == ESP_OK) {
        s_dro_last_h = (uint8_t)(count / 128U);
        s_dro_last_l = (uint8_t)(count % 128U);
    }
    if (ret == ESP_OK) ret = da7280_write_reg(DA7280_REG_TOP_CTL2, 0);
    if (ret == ESP_OK) s_dro_last_amp = 0;
    if (ret == ESP_OK) ret = da7280_write_reg(DA7280_REG_TOP_CTL1,
                                              DA7280_OP_MODE_DRO);
    if (ret != ESP_OK) return ret;

    const int64_t now = esp_timer_get_time();
    s_dro_t0_us = now;
    s_dro_next_us = now + (int64_t)HAPTIC_DRO_TICK_MS * 1000LL;
    s_dro_running = true;
    if (dro_is_charge(pattern)) {
        const bool rising = pattern == DRO_PATTERN_CHARGE_IN;
        ESP_LOGI(TAG, "Charge sweep start: %s %u->%u Hz, %u ms",
                 rising ? "rise" : "fall",
                 (unsigned)(rising ? HAPTIC_CHARGE_FREQ_LOW_HZ
                                   : HAPTIC_CHARGE_FREQ_HIGH_HZ),
                 (unsigned)(rising ? HAPTIC_CHARGE_FREQ_HIGH_HZ
                                   : HAPTIC_CHARGE_FREQ_LOW_HZ),
                 (unsigned)HAPTIC_CHARGE_MS);
    } else {
        ESP_LOGI(TAG, "Power vibration start: %s %u Hz, %u ms",
                 pattern == DRO_PATTERN_POWER_ON ? "on" : "off",
                 (unsigned)HAPTIC_MOTOR_NOMINAL_HZ,
                 (unsigned)HAPTIC_POWER_MS);
    }
    return ESP_OK;
}

/* 立即终止 DRO 连续震动（用于新事件抢占/错误清理）：停止输出并恢复标准模式。 */
static esp_err_t dro_abort(void)
{
    if (!s_dro_running && !s_wideband_mode) return ESP_OK;
    s_dro_running = false;
    esp_err_t ret = da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
    if (ret == ESP_OK) ret = da7280_restore_standard_mode();
    if (ret != ESP_OK) s_wideband_mode = false; /* 状态不确定：由上层重新初始化 */
    return ret;
}

/* worker 周期服务：每 20 ms 更新一档频率/幅度，结束后自动停止并恢复配置。 */
static esp_err_t dro_service_tick(void)
{
    if (!s_dro_running) return ESP_OK;
    const int64_t now = esp_timer_get_time();
    if (now < s_dro_next_us) return ESP_OK;

    const uint32_t duration = dro_duration_ms(s_dro_pattern);
    const int64_t elapsed_us = now - s_dro_t0_us;
    if (elapsed_us >= (int64_t)duration * 1000LL) {
        esp_err_t ret = dro_apply_at(duration); /* 淡出到 0 */
        if (ret == ESP_OK)
            ret = da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
        if (ret == ESP_OK) ret = da7280_restore_standard_mode();
        s_dro_running = false;
        if (ret == ESP_OK) ESP_LOGI(TAG, "DRO vibration finished");
        return ret;
    }

    esp_err_t ret = dro_apply_at((uint32_t)(elapsed_us / 1000LL));
    if (ret != ESP_OK) return ret;
    /* 固定 20 ms 网格推进；若调度延迟则直接跳过已错过的中间点。 */
    while (s_dro_next_us <= now)
        s_dro_next_us += (int64_t)HAPTIC_DRO_TICK_MS * 1000LL;
    return ESP_OK;
}

static TickType_t dro_wait_ticks(int64_t now_us)
{
    if (!s_dro_running) return pdMS_TO_TICKS(1000);
    int64_t remain_us = s_dro_next_us - now_us;
    int64_t ms = (remain_us + 999LL) / 1000LL;
    if (ms < 1) ms = 1;
    if (ms > 1000) ms = 1000;
    TickType_t ticks = pdMS_TO_TICKS((uint32_t)ms);
    return ticks ? ticks : 1;
}

/* ============================ 临时诊断 ============================ */
#if HAPTIC_DIAG_LOG
static uint8_t diag_get(uint8_t reg, bool *ok)
{
    uint8_t v = 0xFF;
    if (da7280_read_reg(reg, &v) != ESP_OK) {
        if (ok) *ok = false;
        return 0xFF;
    }
    return v;
}

static void haptic_diag_dump_config(void)
{
    bool ok = true;
    uint8_t cfg1 = diag_get(DA7280_REG_TOP_CFG1, &ok);
    uint8_t cfg2 = diag_get(DA7280_REG_TOP_CFG2, &ok);
    uint8_t cfg3 = diag_get(DA7280_REG_TOP_CFG3, &ok);
    uint8_t cfg4 = diag_get(DA7280_REG_TOP_CFG4, &ok);
    uint8_t cfg5 = diag_get(DA7280_REG_TOP_CFG5, &ok);
    uint8_t seq1 = diag_get(DA7280_REG_SEQ_CTL1, &ok);
    uint8_t int1 = diag_get(DA7280_REG_TOP_INT_CFG1, &ok);
    uint8_t int8 = diag_get(DA7280_REG_TOP_INT_CFG8, &ok);
    uint8_t frqctl = diag_get(DA7280_REG_FRQ_CTL, &ok);
    uint8_t act1 = diag_get(DA7280_REG_ACTUATOR1, &ok);
    uint8_t act2 = diag_get(DA7280_REG_ACTUATOR2, &ok);
    uint8_t act3 = diag_get(DA7280_REG_ACTUATOR3, &ok);
    uint8_t lrah = diag_get(DA7280_REG_FRQ_LRA_PER_H, &ok);
    uint8_t lral = diag_get(DA7280_REG_FRQ_LRA_PER_L, &ok);
    uint8_t topctl = diag_get(DA7280_REG_TOP_CTL1, &ok);
    ESP_LOGI(TAG, "DIAG cfg ok=%d: CFG1=%02X CFG2=%02X CFG3=%02X CFG4=%02X "
             "CFG5=%02X SEQ1=%02X INT1=%02X INT8=%02X FRQCTL=%02X TOPCTL=%02X "
             "ACT=%02X/%02X/%02X LRA=%02X/%02X",
             ok ? 1 : 0, cfg1, cfg2, cfg3, cfg4, cfg5, seq1, int1, int8,
             frqctl, topctl, act1, act2, act3, lrah, lral);

    ok = true;
    uint8_t imph = diag_get(DA7280_REG_CALIB_IMP_H, &ok);
    uint8_t impl = diag_get(DA7280_REG_CALIB_IMP_L, &ok);
    uint8_t v2ih = diag_get(DA7280_REG_CALIB_V2I_H, &ok);
    uint8_t v2il = diag_get(DA7280_REG_CALIB_V2I_L, &ok);
    uint8_t kph = diag_get(DA7280_REG_TOP_INT_CFG6_H, &ok);
    uint8_t kpl = diag_get(DA7280_REG_TOP_INT_CFG6_L, &ok);
    uint8_t kih = diag_get(DA7280_REG_TOP_INT_CFG7_H, &ok);
    uint8_t kil = diag_get(DA7280_REG_TOP_INT_CFG7_L, &ok);
    uint32_t imp_raw = (uint32_t)imph * 4U + (uint32_t)(impl & 0x03U);
    uint32_t imp_c100 = imp_raw * 625U / 100U;
    ESP_LOGI(TAG, "DIAG cal ok=%d: IMP=%02X/%02X (%u.%02u ohm) "
             "V2I=%02X%02X Kp=%02X%02X Ki=%02X%02X",
             ok ? 1 : 0, imph, impl, (unsigned)(imp_c100 / 100U),
             (unsigned)(imp_c100 % 100U), v2ih, v2il, kph, kpl, kih, kil);
}

static void haptic_diag_dump_state(uint8_t seq, uint8_t step, uint32_t elapsed_ms)
{
    bool ok = true;
    uint8_t irq1 = diag_get(DA7280_REG_IRQ_EVENT1, &ok);
    uint8_t warn = diag_get(DA7280_REG_IRQ_EVENT_WARNING_DIAG, &ok);
    uint8_t seqdiag = diag_get(DA7280_REG_IRQ_EVENT_SEQ_DIAG, &ok);
    uint8_t sta1 = diag_get(DA7280_REG_IRQ_STATUS1, &ok);
    uint8_t sta2 = diag_get(DA7280_REG_IRQ_STATUS2, &ok);
    uint8_t actf = diag_get(DA7280_REG_IRQ_EVENT_ACTUATOR_FAULT, &ok);
    uint8_t acth = diag_get(DA7280_REG_FRQ_LRA_PER_ACT_H, &ok);
    uint8_t actl = diag_get(DA7280_REG_FRQ_LRA_PER_ACT_L, &ok);
    uint8_t avrh = diag_get(DA7280_REG_LRA_AVR_H, &ok);
    uint8_t avrl = diag_get(DA7280_REG_LRA_AVR_L, &ok);
    uint8_t adch = diag_get(DA7280_REG_ADC_DATA_H1, &ok);
    uint8_t adcl = diag_get(DA7280_REG_ADC_DATA_L1, &ok);
    uint8_t imph = diag_get(DA7280_REG_CALIB_IMP_H, &ok);
    uint8_t impl = diag_get(DA7280_REG_CALIB_IMP_L, &ok);
    uint8_t v2ih = diag_get(DA7280_REG_CALIB_V2I_H, &ok);
    uint8_t v2il = diag_get(DA7280_REG_CALIB_V2I_L, &ok);

    uint32_t act_cnt = ((uint32_t)acth << 7) | (uint32_t)(actl & 0x7FU);
    uint32_t avr_cnt = ((uint32_t)avrh << 7) | (uint32_t)(avrl & 0x7FU);
    uint32_t act_hz10 = act_cnt
        ? (uint32_t)(10000000000.0 / (1333.32 * (double)act_cnt) + 0.5) : 0U;
    uint32_t avr_hz10 = avr_cnt
        ? (uint32_t)(10000000000.0 / (1333.32 * (double)avr_cnt) + 0.5) : 0U;
    uint32_t vdd_raw = (uint32_t)adch * 128U + (uint32_t)(adcl & 0x7FU);
    /* 手册 §5.7.13 / 表 58-59：VDD(mV) = (ADC_VDD_H×128 + ADC_VDD_L[6:0])
     * × 0.1831。旧诊断按 ×183.1 算成 3314.842 V，放大 1000 倍；改用
     * raw×1831/10000 得到 mV，再由下面的日志按 x.xxx V 输出
     * （实测 raw=0x8D/0x38 → 18104 → 3314 mV ≈ 3.314 V）。 */
    uint32_t vdd_mv = vdd_raw * 1831U / 10000U;
    /* 5.7.3：首个半周期自动测得的阻抗和更新后的 V2I_FACTOR，用于确认
     * 新马达的 8 Ω 阻抗已被芯片正确识别（阻抗单位 Ω = raw × 0.0625）。 */
    uint32_t imp_raw = (uint32_t)imph * 4U + (uint32_t)(impl & 0x03U);
    uint32_t imp_c100 = imp_raw * 625U / 100U;

    ESP_LOGI(TAG, "DIAG seq=%u step=%u +%ums ok=%d: IRQ1=%02X WARN=%02X "
             "SEQDIAG=%02X STA1=%02X STA2=%02X ACTF=%02X",
             (unsigned)seq, (unsigned)step, (unsigned)elapsed_ms,
             ok ? 1 : 0, irq1, warn, seqdiag, sta1, sta2, actf);
    ESP_LOGI(TAG, "DIAG freq: ACT=%u (%u.%u Hz) AVG=%u (%u.%u Hz) "
             "VDD=%u.%03u V raw=%02X/%02X",
             (unsigned)act_cnt, (unsigned)(act_hz10 / 10U),
             (unsigned)(act_hz10 % 10U), (unsigned)avr_cnt,
             (unsigned)(avr_hz10 / 10U), (unsigned)(avr_hz10 % 10U),
             (unsigned)(vdd_mv / 1000U), (unsigned)(vdd_mv % 1000U),
             adch, adcl);
    ESP_LOGI(TAG, "DIAG cal: IMP=%02X/%02X (%u.%02u ohm) V2I=%02X%02X",
             imph, impl, (unsigned)(imp_c100 / 100U),
             (unsigned)(imp_c100 % 100U), v2ih, v2il);
}

static const uint16_t s_diag_sched_click_down[] = {5, 25, 0xFFFFU};
static const uint16_t s_diag_sched_click_up[]   = {4, 22, 0xFFFFU};
static const uint16_t s_diag_sched_switch[]     = {20, 70, 125, 155, 0xFFFFU};
static const uint16_t s_diag_sched_power[]      = {30, 90, 170, 235, 0xFFFFU};
static const uint16_t s_diag_sched_ratchet[]    = {4, 22, 0xFFFFU};
static const uint16_t s_diag_sched_notify[]     = {20, 180, 235, 260, 0xFFFFU};
static const uint16_t s_diag_sched_short[]      = {4, 26, 0xFFFFU};
static const uint16_t s_diag_sched_long[]       = {30, 100, 180, 0xFFFFU};
/* DRO 连续震动诊断采样计划：索引 8/9=充电升/降（800 ms），
 * 10/11=开机/关机（500 ms），不对应 RTWM sequence。 */
static const uint16_t s_diag_sched_charge[]     = {40, 180, 320, 460, 600, 740, 820, 0xFFFFU};
static const uint16_t s_diag_sched_power_dro[]  = {40, 140, 260, 390, 520, 0xFFFFU};
static const uint16_t *const s_diag_sched[] = {
    s_diag_sched_click_down, s_diag_sched_click_up, s_diag_sched_switch,
    s_diag_sched_power, s_diag_sched_ratchet, s_diag_sched_short,
    s_diag_sched_long, s_diag_sched_notify,
    s_diag_sched_charge, s_diag_sched_charge,
    s_diag_sched_power_dro, s_diag_sched_power_dro,
};
static const uint16_t *s_diag_offsets;
static uint8_t s_diag_seq;
static uint8_t s_diag_step;
static int64_t s_diag_t0_us;

static void haptic_diag_arm(uint8_t seq)
{
    if (seq >= sizeof(s_diag_sched) / sizeof(s_diag_sched[0])) return;
    s_diag_seq = seq;
    s_diag_offsets = s_diag_sched[seq];
    s_diag_step = 0;
    s_diag_t0_us = esp_timer_get_time();
    ESP_LOGI(TAG, "DIAG trigger seq=%u", (unsigned)seq);
}

static int32_t haptic_diag_next_delay_ms(void)
{
    if (!s_diag_offsets) return -1;
    uint16_t off = s_diag_offsets[s_diag_step];
    if (off == 0xFFFFU) {
        s_diag_offsets = NULL;
        return -1;
    }
    int64_t target = s_diag_t0_us + (int64_t)off * 1000LL;
    int64_t remain = target - esp_timer_get_time();
    if (remain <= 0) return 0;
    int32_t ms = (int32_t)((remain + 999LL) / 1000LL);
    return ms > 0 ? ms : 1;
}

static void haptic_diag_service(void)
{
    while (s_diag_offsets) {
        uint16_t off = s_diag_offsets[s_diag_step];
        if (off == 0xFFFFU) {
            s_diag_offsets = NULL;
            break;
        }
        int64_t target = s_diag_t0_us + (int64_t)off * 1000LL;
        if (esp_timer_get_time() < target) break;
        uint8_t step = s_diag_step;
        ++s_diag_step;
        haptic_diag_dump_state(s_diag_seq, step, off);
    }
}
#endif /* HAPTIC_DIAG_LOG */

/* ============================ worker ============================ */

static uint8_t sequence_for_event(uint8_t event)
{
    switch ((haptic_event_t)event) {
    case HAPTIC_EVENT_CLICK_DOWN: return HAPTIC_SEQ_CLICK_DOWN;
    case HAPTIC_EVENT_CLICK_UP:   return HAPTIC_SEQ_CLICK_UP;
    case HAPTIC_EVENT_SWITCH:     return HAPTIC_SEQ_SWITCH;
    case HAPTIC_EVENT_RATCHET:    return HAPTIC_SEQ_RATCHET;
    case HAPTIC_EVENT_NOTIFY:     return HAPTIC_SEQ_NOTIFY;
    default: return 0xFF;
    }
}

/* 停止 DA7280 当前 RTWM 输出但保持 RTWM 待机模式（清 SEQ_START）。 */
static esp_err_t da7280_stop_sequence(void)
{
    if (!s_dev) return ESP_OK;
    return da7280_write_reg(DA7280_REG_TOP_CTL1, DA7280_OP_MODE_RTWM);
}

/* 清空计时提醒状态（不访问 I2C；用于自然结束/初始化失败）。 */
static void alarm_clear_state(void)
{
    s_alarm_running = false;
    s_alarm_round = 0;
    s_alarm_step = 0;
    s_alarm_next_us = 0;
    s_alarm_end_us = 0;
    atomic_store(&s_alarm_active, false);
    atomic_store(&s_alarm_stop_requested, false);
}

/* 立即停止计时提醒：需要时写 I2C 停止当前序列，然后清状态。 */
static void alarm_stop(void)
{
    if (s_alarm_running) {
        esp_err_t ret = da7280_stop_sequence();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Timer alarm stop write failed: %s",
                     esp_err_to_name(ret));
        }
        ESP_LOGI(TAG, "Timer alarm stopped by request");
    }
    alarm_clear_state();
}

/* 计时结束提醒节拍推进：到期触发短/长序列并更新下一次动作时间。
 * 返回序列触发错误时由调用方按既有“重新初始化 DA7280”流程处理。 */
static esp_err_t alarm_service_tick(void)
{
    if (!s_alarm_running) return ESP_OK;
    const int64_t now = esp_timer_get_time();

    /* 最后一轮长震动触发了但真正的震动还未结束：保持 active 直到
     * 长序列标称时长 + 余量走完，通知栏 hold 才释放。 */
    if (s_alarm_end_us && now >= s_alarm_end_us) {
        s_alarm_running = false;
        s_alarm_end_us = 0;
        atomic_store(&s_alarm_active, false);
        ESP_LOGI(TAG, "Alarm vibration finished: %u rounds",
                 (unsigned)s_alarm_rounds_total);
        return ESP_OK;
    }
    if (now < s_alarm_next_us) return ESP_OK;

    const uint8_t seq = (s_alarm_step < 2U) ? HAPTIC_SEQ_TIMER_SHORT
                                            : HAPTIC_SEQ_TIMER_LONG;
    esp_err_t ret = da7280_play_sequence(seq);
    if (ret != ESP_OK) return ret;

    if (s_alarm_step < 2U) {
        /* 第一短 → 第二短 → 长：每段起点间隔 100 ms。 */
        s_alarm_step++;
        s_alarm_next_us += (int64_t)HAPTIC_ALARM_STEP_MS * 1000LL;
    } else if (s_alarm_round + 1U < s_alarm_rounds_total) {
        /* 长段在 200 ms 处触发，下一轮在 800 ms 处开始：
         * 再加 600 ms（800 - 2×100）形成完整一轮节奏。 */
        s_alarm_round++;
        s_alarm_step = 0;
        s_alarm_next_us += (int64_t)(HAPTIC_ALARM_ROUND_MS -
                                     2U * HAPTIC_ALARM_STEP_MS) * 1000LL;
    } else {
        /* 第十轮的长段已触发，等待它实际播放完再释放 active。 */
        s_alarm_end_us = now + (int64_t)(HAPTIC_ALARM_LONG_MS +
                                         HAPTIC_ALARM_END_MARGIN_MS) * 1000LL;
        s_alarm_next_us = INT64_MAX;
    }
    return ESP_OK;
}

/* 计算下一次等待 length：计时提醒运行中按最近节拍/结束时刻唤醒，
 * 空闲时沿用原来的 1000 ms 队列等待。 */
static TickType_t alarm_wait_ticks(int64_t now_us)
{
    if (!s_alarm_running) return pdMS_TO_TICKS(1000);
    int64_t target = INT64_MAX;
    if (s_alarm_next_us < target) target = s_alarm_next_us;
    if (s_alarm_end_us && s_alarm_end_us < target) target = s_alarm_end_us;
    if (target == INT64_MAX) return pdMS_TO_TICKS(1000);
    int64_t remain_ms = (target - now_us + 999LL) / 1000LL;
    if (remain_ms < 1) remain_ms = 1;
    if (remain_ms > 1000) remain_ms = 1000;
    TickType_t ticks = pdMS_TO_TICKS((uint32_t)remain_ms);
    return ticks ? ticks : 1;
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
                /* 重新上传波形会清掉芯片内的播放状态；任何进行中的计时
                 * 提醒/充电扫频都不能跨初始化继续，先清逻辑状态再开放 ready。 */
                alarm_clear_state();
                dro_clear_state();
                atomic_store(&s_ready, true);
                next_init_us = 0;
                if (s_queue) xQueueReset(s_queue);
#if HAPTIC_DIAG_LOG
                haptic_diag_dump_config();
#endif
                /* 开机反馈：DA7280 每次加载完成后播放 500 ms 连续长震动
                 * （DRO 固定谐振频率 + 平滑包络），不再使用原三段式序列。 */
                esp_err_t boot_ret = dro_start(DRO_PATTERN_POWER_ON);
                if (boot_ret == ESP_OK) {
                    ESP_LOGI(TAG, "Boot haptic: continuous long vibration (%u ms)",
                             (unsigned)HAPTIC_POWER_MS);
#if HAPTIC_DIAG_LOG
                    haptic_diag_arm(10U);
#endif
                } else {
                    ESP_LOGW(TAG, "Boot haptic failed: %s; reinitializing",
                             esp_err_to_name(boot_ret));
                    atomic_store(&s_ready, false);
                    next_init_us = esp_timer_get_time() + 1000000LL;
                }
                continue;
            }
            alarm_clear_state();
            dro_clear_state();
            if (now - last_log_us >= 5000000LL) {
                last_log_us = now;
                ESP_LOGW(TAG, "DA7280 init failed: %s; retrying", esp_err_to_name(ret));
            }
            next_init_us = now + 2000000LL;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        /* 停止请求先于状态检查生效：即使 worker 刚在一次长等待中醒来，
         * 也先停下芯片输出再处理其他消息。 */
        if (atomic_load(&s_alarm_stop_requested) && s_alarm_running) {
            alarm_stop();
        }
        if (s_alarm_running) {
            esp_err_t alarm_ret = alarm_service_tick();
            if (alarm_ret != ESP_OK) {
                ESP_LOGW(TAG, "Timer alarm trigger failed: %s; reinitializing",
                         esp_err_to_name(alarm_ret));
                (void)da7280_stop_sequence();
                alarm_clear_state();
                atomic_store(&s_ready, false);
                next_init_us = esp_timer_get_time() + 1000000LL;
                continue;
            }
        }
        if (s_dro_running) {
            esp_err_t dro_ret = dro_service_tick();
            if (dro_ret != ESP_OK) {
                ESP_LOGW(TAG, "DRO vibration update failed: %s; reinitializing",
                         esp_err_to_name(dro_ret));
                (void)da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
                dro_clear_state();
                alarm_clear_state();
                s_wideband_mode = false;
                atomic_store(&s_ready, false);
                next_init_us = esp_timer_get_time() + 1000000LL;
                continue;
            }
        }

        haptic_queue_msg_t msg = {0};
#if HAPTIC_DIAG_LOG
        /* 先处理到期的诊断读取，再按最近诊断时刻缩短队列等待，避免
         * 诊断窗口只有几毫秒时被 1000 ms 的队列等待跳过。 */
        haptic_diag_service();
#endif
        TickType_t wait = alarm_wait_ticks(esp_timer_get_time());
        {
            const TickType_t cwait = dro_wait_ticks(esp_timer_get_time());
            if (cwait < wait) wait = cwait;
        }
#if HAPTIC_DIAG_LOG
        int32_t diag_ms = haptic_diag_next_delay_ms();
        if (diag_ms >= 0) {
            TickType_t dt = pdMS_TO_TICKS((uint32_t)diag_ms);
            if (dt < 1) dt = 1;
            if (dt < wait) wait = dt;
        }
#endif
        if (xQueueReceive(s_queue, &msg, wait) != pdTRUE)
            continue;

        if (msg.code == HAPTIC_MSG_ALARM_START) {
            if (s_dro_running) {
                esp_err_t abort_ret = dro_abort();
                if (abort_ret != ESP_OK) {
                    ESP_LOGW(TAG, "Charge sweep abort failed: %s; reinitializing",
                             esp_err_to_name(abort_ret));
                    dro_clear_state();
                    alarm_clear_state();
                    atomic_store(&s_ready, false);
                    next_init_us = esp_timer_get_time() + 1000000LL;
                    continue;
                }
            }
            /* API 已经同步置 active=true；这里只启动 worker 节拍状态。
             * 若同时存在尚未处理的停止请求（极快 start→stop），让停止
             * 消息/标志优先，避免多播出一段短脉冲。 */
            if (atomic_load(&s_alarm_stop_requested)) continue;
            if (msg.rounds == 0) continue;
            s_alarm_running = true;
            s_alarm_round = 0;
            s_alarm_rounds_total = msg.rounds;
            s_alarm_step = 0;
            s_alarm_next_us = esp_timer_get_time();
            s_alarm_end_us = 0;
            ESP_LOGI(TAG, "Alarm vibration started: two short + one long x %u",
                     (unsigned)s_alarm_rounds_total);
            continue;
        }
        if (msg.code == HAPTIC_MSG_ALARM_STOP) {
            alarm_stop();
            continue;
        }
        /* 提醒期间忽略普通点击震动，避免打断两短一长节拍；只有关机同步
         * 反馈优先停止提醒并照常播放 POWER。 */
        if (s_alarm_running) {
            if (msg.code != (uint8_t)HAPTIC_EVENT_POWER) continue;
            alarm_stop();
        }
        /* 充电插入/结束：启动 800 ms 连续 DRO 宽频扫频。若上一次 DRO
         * 震动尚在播放（极短时间内连续插拔），先中止并恢复标准配置。 */
        if (msg.code == (uint8_t)HAPTIC_EVENT_CHARGE_IN ||
            msg.code == (uint8_t)HAPTIC_EVENT_CHARGE_OUT) {
            const bool rising = msg.code == (uint8_t)HAPTIC_EVENT_CHARGE_IN;
            if (s_dro_running) {
                esp_err_t abort_ret = dro_abort();
                if (abort_ret != ESP_OK) {
                    ESP_LOGW(TAG, "DRO vibration abort failed: %s; reinitializing",
                             esp_err_to_name(abort_ret));
                    dro_clear_state();
                    alarm_clear_state();
                    s_wideband_mode = false;
                    atomic_store(&s_ready, false);
                    next_init_us = esp_timer_get_time() + 1000000LL;
                    continue;
                }
            }
            esp_err_t charge_ret = dro_start(rising ? DRO_PATTERN_CHARGE_IN
                                                    : DRO_PATTERN_CHARGE_OUT);
            if (charge_ret != ESP_OK) {
                ESP_LOGW(TAG, "Charge sweep start failed: %s; reinitializing",
                         esp_err_to_name(charge_ret));
                (void)da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
                dro_clear_state();
                alarm_clear_state();
                s_wideband_mode = false;
                atomic_store(&s_ready, false);
                next_init_us = esp_timer_get_time() + 1000000LL;
                continue;
            }
#if HAPTIC_DIAG_LOG
            haptic_diag_arm(rising ? 8U : 9U);
#endif
            continue;
        }
        /* 开关机 POWER 事件：统一改为 500 ms 连续长震动 DRO（关机为长
         * 淡出包络），不再使用旧三段式 RTWM 序列；可抢占充电扫频或闹钟。 */
        if (msg.code == (uint8_t)HAPTIC_EVENT_POWER) {
            if (s_dro_running) {
                esp_err_t abort_ret = dro_abort();
                if (abort_ret != ESP_OK) {
                    ESP_LOGW(TAG, "DRO vibration abort failed: %s; reinitializing",
                             esp_err_to_name(abort_ret));
                    dro_clear_state();
                    alarm_clear_state();
                    s_wideband_mode = false;
                    atomic_store(&s_ready, false);
                    next_init_us = esp_timer_get_time() + 1000000LL;
                    continue;
                }
            }
            esp_err_t power_ret = dro_start(DRO_PATTERN_POWER_OFF);
            if (power_ret != ESP_OK) {
                ESP_LOGW(TAG, "Power vibration start failed: %s; reinitializing",
                         esp_err_to_name(power_ret));
                (void)da7280_write_reg(DA7280_REG_TOP_CTL1, 0x00);
                dro_clear_state();
                alarm_clear_state();
                s_wideband_mode = false;
                atomic_store(&s_ready, false);
                next_init_us = esp_timer_get_time() + 1000000LL;
                continue;
            }
#if HAPTIC_DIAG_LOG
            haptic_diag_arm(11U);
#endif
            continue;
        }
        /* 其他 DRO 连续震动（充电/开关机）播放期间忽略普通点击/开关等
         * 事件，避免中途打断产生突变；1.2 s 内自动结束或由 POWER 抢占。 */
        if (s_dro_running) continue;
        uint8_t seq = sequence_for_event(msg.code);
        if (seq == 0xFF) continue;

        esp_err_t ret = da7280_play_sequence(seq);
        if (ret != ESP_OK) {
            /* 触发失败（例如 I2C 瞬时 NACK）标记重新初始化；不阻塞 UI，
             * 后续事件在重新上传波形前会被丢弃。 */
            ESP_LOGW(TAG, "DA7280 trigger seq %u failed: %s",
                     (unsigned)seq, esp_err_to_name(ret));
            alarm_clear_state();
            dro_clear_state();
            s_wideband_mode = false;
            atomic_store(&s_ready, false);
            next_init_us = esp_timer_get_time() + 1000000LL;
        }
#if HAPTIC_DIAG_LOG
        else {
            haptic_diag_arm(seq);
        }
#endif
    }
}

/* ============================ 公共接口 ============================ */

esp_err_t haptic_init(void)
{
    if (s_task) return ESP_OK;
    s_queue = xQueueCreate(HAPTIC_QUEUE_LEN, sizeof(haptic_queue_msg_t));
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
    haptic_queue_msg_t msg = {
        .code = (uint8_t)event,
        .rounds = 0,
    };
    /* 超时 0：绝不在 LVGL 回调中等待；队列满时丢弃本次震动。 */
    (void)xQueueSend(s_queue, &msg, 0);
}

bool haptic_start_alarm_rounds(uint8_t rounds)
{
    if (!s_queue || !atomic_load(&s_ready) || rounds == 0U) return false;
    /* 先清旧停止请求，再入队；失败时恢复 active=false，不让上层误以为
     * 提醒已经开始。active 在 API 返回前即为 true，通知栏借此立即进入
     * hold 状态，不依赖 worker 何时被调度。 */
    atomic_store(&s_alarm_stop_requested, false);
    haptic_queue_msg_t msg = {
        .code = HAPTIC_MSG_ALARM_START,
        .rounds = rounds,
    };
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) return false;
    atomic_store(&s_alarm_active, true);
    return true;
}

bool haptic_start_timer_alarm(void)
{
    return haptic_start_alarm_rounds(HAPTIC_TIMER_ALARM_ROUNDS);
}

void haptic_stop_timer_alarm(void)
{
    if (!s_queue) return;
    /* active 立即清 false，便于 UI/上层查询；stop_requested 与停止消息
     * 双保险，即使队列已满也会在 worker 下一轮循环被检查。 */
    atomic_store(&s_alarm_active, false);
    atomic_store(&s_alarm_stop_requested, true);
    haptic_queue_msg_t msg = {
        .code = HAPTIC_MSG_ALARM_STOP,
        .rounds = 0,
    };
    (void)xQueueSend(s_queue, &msg, 0);
}

bool haptic_timer_alarm_active(void)
{
    return atomic_load(&s_alarm_active);
}

bool haptic_power_feedback(uint32_t timeout_ms)
{
    if (!s_queue || !atomic_load(&s_ready)) return false;
    haptic_queue_msg_t msg = {
        .code = (uint8_t)HAPTIC_EVENT_POWER,
        .rounds = 0,
    };
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) return false;

    uint32_t wait_ms = HAPTIC_POWER_MS + HAPTIC_POWER_WAIT_MARGIN_MS;
    if (timeout_ms < wait_ms) wait_ms = timeout_ms;
    if (wait_ms) vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return true;
}
