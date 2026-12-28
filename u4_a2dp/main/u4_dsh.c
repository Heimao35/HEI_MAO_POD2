/*
 * U4 DSH device bridge network relay (protocol v5).
 *
 * Responsibilities on U4:
 * - UDP 47320 discovery responder: parse `discover`, reply unicast `announce`
 *   with the state/config last pushed by P4 (deviceId/deviceName/tcpPort/
 *   paired/pairingOpen).
 * - TCP 47321 listener: accept up to LINK_DSH_CONN_MAX raw connections,
 *   forward received bytes to P4 as LINK_EVT_DSH_DATA and write bytes sent by
 *   P4 via LINK_CMD_DSH_SEND. TCP backpressure: read from a socket only when
 *   a large SDIO event slot is free.
 * - P4 owns the protocol/auth/approval state machine; U4 never validates
 *   tokens and closes all sockets when active=false or Wi-Fi is disconnected.
 */

#include "u4_dsh.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "link_protocol.h"
#include "sdio_link.h"
#include "u4_wifi.h"

static const char *TAG = "u4_dsh";

#define DSH_TASK_STACK       4096U
#define DSH_TASK_PRIO        4U
#define DSH_CMD_QUEUE_LEN    8U
#define DSH_POLL_MS          20U
#define DSH_TX_TIMEOUT_US    (2LL * 1000 * 1000)
#define DSH_OPEN_RETRY_US    (1LL * 1000 * 1000)
#define DSH_MAX_ID           LINK_DSH_DEVICE_ID_MAX
#define DSH_MAX_NAME         LINK_DSH_DEVICE_NAME_MAX
#define DSH_UDP_RX_MAX       512U
#define DSH_UDP_TX_MAX       768U

typedef struct {
    uint8_t opcode;
    uint16_t len;
    uint8_t data[]; /* command arguments (payload[1..]) */
} dsh_cmd_t;

typedef struct {
    bool used;
    int fd;
    uint8_t ip[4];      /* network byte order */
    uint16_t port;      /* host byte order */
} dsh_conn_t;

static QueueHandle_t s_cmd_q;
static TaskHandle_t s_task;

/* Config/state owned by the DSH task after command dequeue. */
static bool s_active;
static bool s_paired;
static bool s_pairing_open;
static bool s_servers_open;
static int s_udp_fd = -1;
static int s_tcp_fd = -1;
static uint16_t s_tcp_port = LINK_DSH_TCP_PORT_DEFAULT;
static uint16_t s_opened_tcp_port;
static char s_device_id[DSH_MAX_ID + 1];
static char s_device_name[DSH_MAX_NAME + 1];
static dsh_conn_t s_conns[LINK_DSH_CONN_MAX];
static int64_t s_last_open_try_us;

/* One in-flight P4->TCP send (stop-and-wait with P4 ACK). */
static dsh_cmd_t *s_tx_cmd;
static uint8_t s_tx_conn;
static uint16_t s_tx_seq;
static size_t s_tx_off;
static int64_t s_tx_t0_us;

/* Scratch buffers/state used only by the DSH task. */
static uint8_t s_rx_buf[LINK_DSH_DATA_MAX];
static uint8_t s_evt_buf[1 + LINK_DSH_DATA_MAX];
static uint8_t s_udp_rx[DSH_UDP_RX_MAX];
static uint8_t s_udp_tx[DSH_UDP_TX_MAX];

static void set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        (void)close(*fd);
        *fd = -1;
    }
}

static dsh_conn_t *conn_by_id(uint8_t conn_id)
{
    if (conn_id >= LINK_DSH_CONN_MAX) return NULL;
    dsh_conn_t *c = &s_conns[conn_id];
    return c->used ? c : NULL;
}

static void close_conn(uint8_t conn_id, uint8_t reason)
{
    dsh_conn_t *c = conn_by_id(conn_id);
    if (!c) return;
    close_fd(&c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    if (s_tx_cmd && s_tx_conn == conn_id) {
        link_send_dsh_ack(s_tx_conn, s_tx_seq, LINK_DSH_ACK_BAD_CONN);
        free(s_tx_cmd);
        s_tx_cmd = NULL;
    }
    link_send_dsh_closed(conn_id, reason);
}

static void close_all_conns(uint8_t reason)
{
    for (uint8_t i = 0; i < LINK_DSH_CONN_MAX; ++i) {
        if (s_conns[i].used) close_conn(i, reason);
    }
    if (s_tx_cmd) {
        free(s_tx_cmd);
        s_tx_cmd = NULL;
    }
}

static void close_servers(void)
{
    close_all_conns(LINK_DSH_CLOSE_LOCAL);
    close_fd(&s_tcp_fd);
    close_fd(&s_udp_fd);
    s_servers_open = false;
}

static bool open_servers(void)
{
    uint16_t port = s_tcp_port ? s_tcp_port : LINK_DSH_TCP_PORT_DEFAULT;
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    if (udp < 0 || tcp < 0) {
        ESP_LOGW(TAG, "socket create failed: udp=%d tcp=%d errno=%d",
                 udp, tcp, errno);
        if (udp >= 0) close(udp);
        if (tcp >= 0) close(tcp);
        return false;
    }
    int yes = 1;
    (void)setsockopt(udp, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    (void)setsockopt(udp, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    (void)setsockopt(tcp, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in a4;
    memset(&a4, 0, sizeof(a4));
    a4.sin_family = AF_INET;
    a4.sin_port = htons(LINK_DSH_UDP_PORT);
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(udp, (struct sockaddr *)&a4, sizeof(a4)) != 0) {
        ESP_LOGW(TAG, "UDP bind %u failed errno=%d", (unsigned)LINK_DSH_UDP_PORT, errno);
        close(udp);
        close(tcp);
        return false;
    }
    memset(&a4, 0, sizeof(a4));
    a4.sin_family = AF_INET;
    a4.sin_port = htons(port);
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(tcp, (struct sockaddr *)&a4, sizeof(a4)) != 0 ||
        listen(tcp, LINK_DSH_CONN_MAX) != 0) {
        ESP_LOGW(TAG, "TCP listen %u failed errno=%d", (unsigned)port, errno);
        close(udp);
        close(tcp);
        return false;
    }
    set_nonblocking(udp);
    set_nonblocking(tcp);
    s_udp_fd = udp;
    s_tcp_fd = tcp;
    s_opened_tcp_port = port;
    s_servers_open = true;
    ESP_LOGI(TAG, "DSH network started: UDP %u, TCP %u",
             (unsigned)LINK_DSH_UDP_PORT, (unsigned)port);
    return true;
}

/* ============================ UDP discovery ============================ */

static void handle_udp_packet(const uint8_t *buf, size_t len,
                              const struct sockaddr_in *from)
{
    cJSON *root = cJSON_ParseWithLength((const char *)buf, len);
    if (!root) return;
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *proto = cJSON_GetObjectItemCaseSensitive(root, "protocol");
    cJSON *nonce = cJSON_GetObjectItemCaseSensitive(root, "nonce");
    if (!cJSON_IsNumber(v) || v->valueint != 5 ||
        !cJSON_IsString(type) || strcmp(type->valuestring, "discover") != 0 ||
        !cJSON_IsString(proto) ||
        strcmp(proto->valuestring, "dsh-device-bridge/5") != 0 ||
        !cJSON_IsString(nonce) || !nonce->valuestring ||
        !nonce->valuestring[0]) {
        cJSON_Delete(root);
        return;
    }
    cJSON *rep = cJSON_CreateObject();
    if (!rep) {
        cJSON_Delete(root);
        return;
    }
    cJSON_AddNumberToObject(rep, "v", 5);
    cJSON_AddStringToObject(rep, "type", "announce");
    cJSON_AddStringToObject(rep, "protocol", "dsh-device-bridge/5");
    cJSON_AddStringToObject(rep, "nonce", nonce->valuestring);
    cJSON_AddStringToObject(rep, "deviceId",
                            s_device_id[0] ? s_device_id : "hei-mao-pod");
    cJSON_AddStringToObject(rep, "deviceName",
                            s_device_name[0] ? s_device_name : "HEI MAO POD");
    cJSON_AddNumberToObject(rep, "tcpPort",
                            s_servers_open ? s_opened_tcp_port : s_tcp_port);
    cJSON_AddBoolToObject(rep, "paired", s_paired);
    /* pairingOpen is only true for an unpaired device in an eligible UI state
     * (P4 sets the flag only while DSH page is foreground and screen is on). */
    cJSON_AddBoolToObject(rep, "pairingOpen",
                          !s_paired && s_pairing_open);
    char *out = cJSON_PrintUnformatted(rep);
    if (out) {
        size_t out_len = strlen(out);
        if (out_len <= sizeof(s_udp_tx)) {
            memcpy(s_udp_tx, out, out_len);
            (void)sendto(s_udp_fd, s_udp_tx, out_len, 0,
                         (const struct sockaddr *)from, sizeof(*from));
        }
        cJSON_free(out);
    }
    cJSON_Delete(rep);
    cJSON_Delete(root);
}

static void service_udp(void)
{
    if (s_udp_fd < 0) return;
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        ssize_t n = recvfrom(s_udp_fd, s_udp_rx, sizeof(s_udp_rx), 0,
                             (struct sockaddr *)&from, &from_len);
        if (n > 0) {
            handle_udp_packet(s_udp_rx, (size_t)n, &from);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0) break;
    }
}

/* ============================ TCP server ============================ */

static void accept_conns(void)
{
    if (s_tcp_fd < 0) return;
    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(s_tcp_fd, (struct sockaddr *)&peer, &plen);
        if (fd < 0) break;
        int slot = -1;
        for (int i = 0; i < (int)LINK_DSH_CONN_MAX; ++i) {
            if (!s_conns[i].used) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            close(fd);
            continue;
        }
        set_nonblocking(fd);
        dsh_conn_t *c = &s_conns[slot];
        memset(c, 0, sizeof(*c));
        c->used = true;
        c->fd = fd;
        memcpy(c->ip, &peer.sin_addr.s_addr, 4);
        c->port = ntohs(peer.sin_port);
        link_send_dsh_connected((uint8_t)slot, c->ip, c->port);
        ESP_LOGI(TAG, "DSH TCP conn %d from %u.%u.%u.%u:%u", slot,
                 c->ip[0], c->ip[1], c->ip[2], c->ip[3],
                 (unsigned)c->port);
    }
}

static void service_tcp_rx(void)
{
    for (uint8_t i = 0; i < LINK_DSH_CONN_MAX; ++i) {
        dsh_conn_t *c = &s_conns[i];
        if (!c->used) continue;
        if (!link_dsh_event_available()) break; /* TCP backpressure */
        ssize_t n = recv(c->fd, s_rx_buf, sizeof(s_rx_buf), 0);
        if (n > 0) {
            s_evt_buf[0] = i;
            memcpy(s_evt_buf + 1, s_rx_buf, (size_t)n);
            if (!link_send_dsh_event(LINK_EVT_DSH_DATA, s_evt_buf,
                                     (size_t)n + 1U)) {
                /* Should not happen after availability check; close to avoid
                 * silently corrupting the TCP stream. */
                close_conn(i, LINK_DSH_CLOSE_ERROR);
            }
            continue;
        }
        if (n == 0) {
            close_conn(i, LINK_DSH_CLOSE_PEER);
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
        close_conn(i, LINK_DSH_CLOSE_ERROR);
    }
}

static void service_pending_tx(int64_t now)
{
    if (!s_tx_cmd) return;
    dsh_conn_t *c = conn_by_id(s_tx_conn);
    if (!c) {
        link_send_dsh_ack(s_tx_conn, s_tx_seq, LINK_DSH_ACK_BAD_CONN);
        free(s_tx_cmd);
        s_tx_cmd = NULL;
        return;
    }
    while (s_tx_off < s_tx_cmd->len) {
        size_t remain = (size_t)s_tx_cmd->len - s_tx_off;
        ssize_t n = send(c->fd, s_tx_cmd->data + s_tx_off, remain, 0);
        if (n > 0) {
            s_tx_off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        link_send_dsh_ack(s_tx_conn, s_tx_seq, LINK_DSH_ACK_IO_ERROR);
        free(s_tx_cmd);
        s_tx_cmd = NULL;
        close_conn(s_tx_conn, LINK_DSH_CLOSE_ERROR);
        return;
    }
    if (s_tx_off >= s_tx_cmd->len) {
        link_send_dsh_ack(s_tx_conn, s_tx_seq, LINK_DSH_ACK_OK);
        free(s_tx_cmd);
        s_tx_cmd = NULL;
        return;
    }
    if (now - s_tx_t0_us > DSH_TX_TIMEOUT_US) {
        link_send_dsh_ack(s_tx_conn, s_tx_seq, LINK_DSH_ACK_TIMEOUT);
        free(s_tx_cmd);
        s_tx_cmd = NULL;
        close_conn(s_tx_conn, LINK_DSH_CLOSE_ERROR);
    }
}

/* ============================ Host commands ============================ */

static void handle_state_cmd(const dsh_cmd_t *cmd)
{
    if (cmd->len < 4) return;
    const uint8_t *p = cmd->data;
    uint8_t flags = p[0];
    uint16_t port = (uint16_t)(p[1] | (p[2] << 8));
    size_t id_len = p[3];
    size_t off = 4;
    if (id_len > DSH_MAX_ID || off + id_len + 1 > cmd->len) return;
    char id[DSH_MAX_ID + 1];
    memcpy(id, p + off, id_len);
    id[id_len] = '\0';
    off += id_len;
    size_t name_len = p[off++];
    if (name_len > DSH_MAX_NAME || off + name_len > cmd->len) return;
    char name[DSH_MAX_NAME + 1];
    memcpy(name, p + off, name_len);
    name[name_len] = '\0';

    bool was_active = s_active;
    s_active = (flags & LINK_DSH_STATE_ACTIVE) != 0;
    s_paired = (flags & LINK_DSH_STATE_PAIRED) != 0;
    s_pairing_open = (flags & LINK_DSH_STATE_PAIRING_OPEN) != 0;
    if (port) s_tcp_port = port;
    memcpy(s_device_id, id, sizeof(s_device_id));
    memcpy(s_device_name, name, sizeof(s_device_name));
    if (s_servers_open && s_opened_tcp_port != s_tcp_port) {
        close_servers();
    }
    if (!was_active && s_active) {
        s_last_open_try_us = 0;
    }
}

static void handle_close_cmd(const dsh_cmd_t *cmd)
{
    if (cmd->len < 1) return;
    close_conn(cmd->data[0], LINK_DSH_CLOSE_LOCAL);
}

static void handle_send_cmd(dsh_cmd_t *cmd)
{
    if (!cmd || cmd->len < 3) {
        if (cmd) free(cmd);
        return;
    }
    uint8_t conn_id = cmd->data[0];
    uint16_t seq = (uint16_t)(cmd->data[1] | (cmd->data[2] << 8));
    if (s_tx_cmd) {
        link_send_dsh_ack(conn_id, seq, LINK_DSH_ACK_BUSY);
        free(cmd);
        return;
    }
    if (cmd->len - 3U > LINK_DSH_DATA_MAX) {
        link_send_dsh_ack(conn_id, seq, LINK_DSH_ACK_BAD_ARGS);
        free(cmd);
        return;
    }
    if (!conn_by_id(conn_id)) {
        link_send_dsh_ack(conn_id, seq, LINK_DSH_ACK_BAD_CONN);
        free(cmd);
        return;
    }
    s_tx_cmd = cmd;
    s_tx_conn = conn_id;
    s_tx_seq = seq;
    s_tx_off = 3; /* skip conn_id + seq */
    s_tx_t0_us = esp_timer_get_time();
    service_pending_tx(s_tx_t0_us);
}

static void service_cmds(void)
{
    for (;;) {
        dsh_cmd_t *cmd = NULL;
        if (xQueueReceive(s_cmd_q, &cmd, 0) != pdTRUE) break;
        if (!cmd) continue;
        if (cmd->opcode == LINK_CMD_DSH_STATE) {
            handle_state_cmd(cmd);
            free(cmd);
            if (!s_active && s_servers_open) {
                /* active=0 must take effect immediately even if a socket
                 * write is still pending. */
                close_servers();
            }
        } else if (cmd->opcode == LINK_CMD_DSH_CLOSE) {
            handle_close_cmd(cmd);
            free(cmd);
        } else if (cmd->opcode == LINK_CMD_DSH_SEND) {
            handle_send_cmd(cmd); /* ownership kept as s_tx_cmd if started */
        } else {
            free(cmd);
        }
    }
}

static void dsh_task(void *arg)
{
    (void)arg;
    int64_t last_log_us = 0;
    int64_t last_heap_log_us = 0;
    int64_t last_heap_reg_us = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now - last_heap_reg_us >= 1000000LL) {
            last_heap_reg_us = now;
            link_update_heap_diag();
        }
        service_cmds();
        service_pending_tx(now);

        bool want_net = s_active && u4_wifi_is_connected();
        if (want_net && !s_servers_open) {
            if (now - s_last_open_try_us >= DSH_OPEN_RETRY_US) {
                s_last_open_try_us = now;
                if (!open_servers() && now - last_log_us > 5000000LL) {
                    last_log_us = now;
                    link_send_dsh_error(1);
                }
            }
        } else if (!want_net && s_servers_open) {
            close_servers();
            ESP_LOGI(TAG, "DSH network stopped (active=%d wifi=%d)",
                     s_active ? 1 : 0, u4_wifi_is_connected() ? 1 : 0);
        }

        if (s_servers_open) {
            service_udp();
            accept_conns();
            service_tcp_rx();
            service_pending_tx(esp_timer_get_time());
        }
        /* Wi-Fi/DSH 启用时每 10 秒报告 U4 内部堆，配合 P4 侧日志定位
         * 是 U4 堆紧张、P4 PSRAM 不足还是 SDMMC/SDIO 链路问题。 */
        now = esp_timer_get_time();
        if (now - last_heap_log_us >= 10000000LL) {
            last_heap_log_us = now;
            if (u4_wifi_is_enabled() || s_servers_open) {
                ESP_LOGI(TAG,
                         "heap free=%lu min=%lu largest=%lu servers=%d active=%d",
                         (unsigned long)esp_get_free_heap_size(),
                         (unsigned long)heap_caps_get_minimum_free_size(
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned long)heap_caps_get_largest_free_block(
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         s_servers_open ? 1 : 0, s_active ? 1 : 0);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(DSH_POLL_MS));
    }
}

/* ============================ Public API ============================ */

void u4_dsh_init(void)
{
    if (s_task) return;
    for (int i = 0; i < (int)LINK_DSH_CONN_MAX; ++i) s_conns[i].fd = -1;
    s_tcp_port = LINK_DSH_TCP_PORT_DEFAULT;
    strcpy(s_device_name, "HEI MAO POD");
    s_cmd_q = xQueueCreate(DSH_CMD_QUEUE_LEN, sizeof(dsh_cmd_t *));
    if (!s_cmd_q) {
        ESP_LOGE(TAG, "DSH command queue allocation failed");
        return;
    }
    if (xTaskCreate(dsh_task, "u4_dsh", DSH_TASK_STACK, NULL,
                    DSH_TASK_PRIO, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "DSH task creation failed");
        vQueueDelete(s_cmd_q);
        s_cmd_q = NULL;
        s_task = NULL;
        return;
    }
    ESP_LOGI(TAG, "DSH relay task ready");
}

bool u4_dsh_handle_host_cmd(const uint8_t *payload, size_t len)
{
    if (!payload || len == 0) return false;
    uint8_t opcode = payload[0];
    if (opcode != LINK_CMD_DSH_STATE && opcode != LINK_CMD_DSH_SEND &&
        opcode != LINK_CMD_DSH_CLOSE)
        return false;
    if (!s_cmd_q) return true; /* consumed but unavailable; P4 retries state */
    size_t arg_len = len - 1U;
    if (arg_len > LINK_MAX_PAYLOAD - 1U) return true;
    dsh_cmd_t *cmd = malloc(sizeof(*cmd) + arg_len);
    if (!cmd) {
        static int64_t last_oom_log_us;
        int64_t now = esp_timer_get_time();
        if (now - last_oom_log_us >= 5000000LL) {
            last_oom_log_us = now;
            ESP_LOGE(TAG,
                     "command alloc failed (%u B): free=%lu min=%lu largest=%lu",
                     (unsigned)(sizeof(*cmd) + arg_len),
                     (unsigned long)esp_get_free_heap_size(),
                     (unsigned long)heap_caps_get_minimum_free_size(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned long)heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        if (opcode == LINK_CMD_DSH_SEND && arg_len >= 3) {
            link_send_dsh_ack(payload[1],
                              (uint16_t)(payload[2] | (payload[3] << 8)),
                              LINK_DSH_ACK_BUSY);
        }
        return true;
    }
    cmd->opcode = opcode;
    cmd->len = (uint16_t)arg_len;
    if (arg_len) memcpy(cmd->data, payload + 1, arg_len);
    if (xQueueSend(s_cmd_q, &cmd, 0) != pdTRUE) {
        if (opcode == LINK_CMD_DSH_SEND && arg_len >= 3) {
            link_send_dsh_ack(payload[1],
                              (uint16_t)(payload[2] | (payload[3] << 8)),
                              LINK_DSH_ACK_BUSY);
        }
        free(cmd);
    }
    return true;
}
