/**
 * @file dsh_monitor.h
 * @brief DSH 监控后端：协议 v5 分页状态机、配对凭据、审批/停止与 UI 对接。
 *
 * U4 负责 UDP 47320 发现响应、TCP 47321 监听及原始字节转发；本模块在
 * P4 侧解析 4 字节大端长度 + JSON 帧，维护配对/认证/时间线/审批状态，
 * 通过 ui_dsh_monitor 接口驱动现有 UI，并把按键动作/令牌保存到 NVS。
 *
 * 线程模型：
 * - link_* 回调由 bt_link worker 调用，只复制事件到 PSRAM 事件槽并通知
 *   dsh worker，不做 JSON/UI/NVS 操作；
 * - dsh worker 使用内部 RAM 栈（会调用 NVS 保存配对凭据），周期 20ms
 *   处理事件、定时器、TX 队列与 UI 刷新；UI 操作统一在 LVGL 锁内完成；
 * - UI 按钮回调运行在 LVGL 任务中，只把动作枚举非阻塞投递回 worker。
 *
 * 网络生命周期按用户确认策略：仅当 DSH 监控模式在前台、屏幕点亮未锁屏
 * 且 Wi-Fi 已连接时启用 U4 的 UDP/TCP 服务；锁屏、熄屏、打开设置/电源
 * 弹窗、退出 DSH 模式或 Wi-Fi 断开时立即关闭连接与监听，重新满足条件
 * 后恢复监听并等待电脑后台 UDP 发现 + token auth 自动重连。token 保留在
 * NVS，不因锁屏/熄屏/退出模式删除。
 */
#ifndef DSH_MONITOR_H
#define DSH_MONITOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化后端状态、加载 NVS 配对凭据、创建 worker 与队列。 */
esp_err_t dsh_monitor_init(void);

/* ---- bt_link worker 回调（非阻塞、只投递事件） ---- */
void dsh_monitor_link_connected(uint8_t conn_id, const uint8_t ipv4[4],
                                uint16_t port);
void dsh_monitor_link_data(uint8_t conn_id, const uint8_t *data, size_t len);
void dsh_monitor_link_closed(uint8_t conn_id, uint8_t reason);
void dsh_monitor_link_ack(uint8_t conn_id, uint16_t seq, uint8_t status);
void dsh_monitor_link_error(uint8_t code);
void dsh_monitor_link_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_MONITOR_H */
