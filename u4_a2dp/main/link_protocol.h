/*
 * ESP32-P4 <-> ESP32-U4WDH SDIO link protocol.
 *
 * One packet may be PCM, a command (P4 -> U4) or an event (U4 -> P4).
 * Little-endian. CRC8 is calculated over header bytes type/len/seq/flags
 * (magic and crc excluded) followed by the payload, polynomial 0x07.
 * The SDIO transfer is padded to a 32-bit boundary with zero bytes; header.len
 * and the CRC cover only the real payload, so the receiver accepts 0..3
 * trailing padding bytes.
 *
 * Host -> slave:
 *   type=1 (PCM): interleaved int16 stereo frames, len <= 1024, even length.
 *                 The host must first check LINK_REG_PCM_CREDIT: it may send
 *                 at most credit*256 bytes.
 *   type=2 (CMD): payload[0] = opcode, payload[1..] = arguments.
 *
 * Slave -> host:
 *   type=3 (EVENT): payload[0] = event code, payload[1..] = arguments.
 *                   The slave raises host interrupt 0 after queueing an event.
 *
 * Registers (8-bit, read with CMD52 or ESSL register API):
 *   0 LINK_REG_VERSION      protocol version (1)
 *   1 LINK_REG_BT_STATE     APP_AV_STATE_* from the U4 firmware
 *   2 LINK_REG_MEDIA_STATE  APP_AV_MEDIA_STATE_*
 *   3 LINK_REG_FLAGS        bit0 host present, bit1 test tone enabled
 *   4 LINK_REG_PCM_CREDIT   free PCM ring in 256-byte units (0..255)
 *   5 LINK_REG_AUDIO_RATE   0=44100, 1=48000, 2=other/unknown
 *
 * The PCM sample rate follows the negotiated A2DP SBC rate and is also sent
 * as LINK_EVT_AUDIO_RATE (uint16 little-endian Hz). The P4 must resample its
 * decoded PCM to that rate before sending it.
 */
#ifndef LINK_PROTOCOL_H
#define LINK_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

/* v2 adds the FW_INFO/OTA command/event set. All v1 commands keep their
 * original encoding; an old P4 simply never sends the new opcodes. */
#define LINK_PROTO_VERSION     2
#define LINK_MAGIC             0xA5
#define LINK_HEADER_BYTES      8
#define LINK_MAX_PAYLOAD       1024
#define LINK_MAX_PACKET        (LINK_HEADER_BYTES + LINK_MAX_PAYLOAD)

/* Message types. */
enum {
    LINK_MSG_PCM    = 1,
    LINK_MSG_CMD    = 2,
    LINK_MSG_EVENT  = 3,
};

/* Commands (P4 -> U4). */
enum {
    LINK_CMD_HELLO          = 1, /* no args: host present, disable test tone */
    LINK_CMD_SCAN_START     = 2, /* no args */
    LINK_CMD_SCAN_STOP      = 3, /* no args */
    LINK_CMD_CONNECT        = 4, /* 6-byte Bluetooth address */
    LINK_CMD_DISCONNECT     = 5, /* no args */
    LINK_CMD_VOLUME         = 6, /* 1 byte absolute volume 0..127 */
    LINK_CMD_MEDIA_START    = 7, /* no args */
    LINK_CMD_MEDIA_STOP     = 8, /* no args */
    LINK_CMD_FORGET         = 9, /* 6-byte Bluetooth address: remove bond */
    /* v2 coprocessor OTA. Data is stop-and-wait: the host sends one
     * FW_DATA packet and waits for LINK_EVT_FW_ACK before the next. */
    LINK_CMD_FW_INFO        = 10, /* no args -> LINK_EVT_FW_INFO */
    LINK_CMD_FW_BEGIN       = 11, /* u32 image_size (LE) */
    LINK_CMD_FW_DATA        = 12, /* u32 offset (LE) + up to 1019 bytes */
    LINK_CMD_FW_END         = 13, /* no args: esp_ota_end() */
    LINK_CMD_FW_COMMIT      = 14, /* no args: esp_ota_set_boot_partition() */
    LINK_CMD_FW_ABORT       = 15, /* no args: esp_ota_abort() */
    /* Wi-Fi STA control on the U4 radio (added without changing v2 encoding;
     * old peers ignore the new opcodes). Wi-Fi and Classic BT are mutually
     * exclusive at application level: WIFI_ENABLE stops BT discovery/A2DP
     * before starting Wi-Fi, WIFI_DISABLE stops/deinitializes Wi-Fi. */
    LINK_CMD_WIFI_ENABLE    = 16, /* no args */
    LINK_CMD_WIFI_DISABLE   = 17, /* no args */
    LINK_CMD_WIFI_SCAN_START= 18, /* no args */
    LINK_CMD_WIFI_SCAN_STOP = 19, /* no args */
    LINK_CMD_WIFI_CONNECT   = 20, /* u8 ssid_len, u8 pass_len,
                                     ssid[ssid_len], pass[pass_len] */
    LINK_CMD_WIFI_FORGET    = 21, /* no args: disconnect + clear STA config */
    /* DSH device bridge network relay (v3 plaintext TCP/UDP server on U4).
     * P4 owns the DSH protocol/state machine/UI; U4 only runs discovery and
     * relays raw TCP bytes tagged with a small connection id (0..3). */
    LINK_CMD_DSH_STATE      = 22, /* u8 flags(active=1,paired=2,pairingOpen=4),
                                     u16 tcpPort(LE), u8 id_len, id[id_len],
                                     u8 name_len, name[name_len] */
    LINK_CMD_DSH_SEND       = 23, /* u8 conn_id, u16 seq(LE), data[..] */
    LINK_CMD_DSH_CLOSE      = 24, /* u8 conn_id */
};

/* Events (U4 -> P4). */
enum {
    LINK_EVT_READY          = 1, /* u8 version */
    LINK_EVT_STATE          = 2, /* u8 bt_state, u8 media_state */
    LINK_EVT_SCAN_RESULT    = 3, /* u8 bda[6], i8 rssi, u32 cod(LE),
                                    u8 name_len, char name[name_len] */
    LINK_EVT_CONNECTED      = 4, /* u8 bda[6] */
    LINK_EVT_DISCONNECTED   = 5, /* no args */
    LINK_EVT_MEDIA          = 6, /* u8 media_state */
    LINK_EVT_ERROR          = 7, /* u8 error code */
    LINK_EVT_AUDIO_RATE     = 8, /* u16 sample rate (LE) */
    LINK_EVT_FW_INFO        = 9, /* u8 running_slot, u8 flags,
                                    char version[32] (NUL padded) */
    LINK_EVT_FW_ACK         = 10, /* u8 opcode, u8 status,
                                     u32 next_offset (LE) */
    /* Wi-Fi U4 -> P4 events. */
    LINK_EVT_WIFI_STATE     = 11, /* u8 state (LINK_WIFI_*), u8 reason */
    LINK_EVT_WIFI_SCAN_RESULT = 12, /* u8 ssid_len, char ssid[32],
                                       i8 rssi, u8 authmode */
    LINK_EVT_WIFI_CONNECTED = 13, /* u8 ssid_len, char ssid[32] */
    LINK_EVT_WIFI_DISCONNECTED = 14, /* u8 reason */
    /* DSH device bridge relay events. TCP data may be up to
     * LINK_DSH_DATA_MAX bytes and uses the large SDIO event pool. */
    LINK_EVT_DSH_CONNECTED  = 15, /* u8 conn_id, u8 ipv4[4] (network order),
                                     u16 peer_port(LE) */
    LINK_EVT_DSH_DATA       = 16, /* u8 conn_id, u8 data[..] */
    LINK_EVT_DSH_CLOSED     = 17, /* u8 conn_id, u8 reason */
    LINK_EVT_DSH_ACK        = 18, /* u8 conn_id, u16 seq(LE), u8 status */
    LINK_EVT_DSH_ERROR      = 19, /* u8 code */
};

/* DSH bridge constants (protocol v3 JSON bridge, plaintext TCP/UDP). */
#define LINK_DSH_UDP_PORT          47320U
#define LINK_DSH_TCP_PORT_DEFAULT  47321U
#define LINK_DSH_DEVICE_ID_MAX     64U
#define LINK_DSH_DEVICE_NAME_MAX   64U
#define LINK_DSH_CONN_MAX          4U
#define LINK_DSH_DATA_MAX          1000U
#define LINK_DSH_STATE_ACTIVE      0x01U
#define LINK_DSH_STATE_PAIRED      0x02U
#define LINK_DSH_STATE_PAIRING_OPEN 0x04U
/* LINK_EVT_DSH_ACK.status */
#define LINK_DSH_ACK_OK            0U
#define LINK_DSH_ACK_BAD_CONN      1U
#define LINK_DSH_ACK_IO_ERROR      2U
#define LINK_DSH_ACK_TIMEOUT       3U
#define LINK_DSH_ACK_BUSY          4U
#define LINK_DSH_ACK_BAD_ARGS      5U
/* LINK_EVT_DSH_CLOSED.reason */
#define LINK_DSH_CLOSE_PEER        0U
#define LINK_DSH_CLOSE_LOCAL       1U
#define LINK_DSH_CLOSE_ERROR       2U

/* LINK_EVT_FW_ACK.status */
#define LINK_FW_STATUS_OK          0
#define LINK_FW_STATUS_ERROR       1
#define LINK_FW_STATUS_BAD_OFFSET  2

/* LINK_EVT_FW_INFO.flags */
#define LINK_FW_FLAG_OTA_CAPABLE   0x01
#define LINK_FW_FLAG_WIFI_CAPABLE  0x02

/* Wi-Fi protocol limits and state values (LINK_EVT_WIFI_STATE.state). */
#define LINK_WIFI_SSID_MAX         32U
#define LINK_WIFI_PASS_MAX         64U
enum {
    LINK_WIFI_IDLE = 0,
    LINK_WIFI_ON,
    LINK_WIFI_SCANNING,
    LINK_WIFI_CONNECTING,
    LINK_WIFI_CONNECTED,
    LINK_WIFI_ERROR,
};

/* FW_DATA payload layout: [opcode][u32 offset][data].
 * Keep the chunk size in sync with the P4 host. */
#define LINK_FW_DATA_HEADER        5U
#define LINK_FW_MAX_CHUNK          (LINK_MAX_PAYLOAD - LINK_FW_DATA_HEADER)

#define LINK_REG_VERSION        0
#define LINK_REG_BT_STATE       1
#define LINK_REG_MEDIA_STATE    2
#define LINK_REG_FLAGS          3
#define LINK_REG_PCM_CREDIT     4
#define LINK_REG_AUDIO_RATE     5
/* Optional U4 online heap diagnostics (1 KiB units, saturated at 255).
 * Written by newer U4 firmware roughly once per second; old firmware leaves
 * them at 0 so the host treats all-zero as unavailable. Read-only for P4. */
#define LINK_REG_U4_HEAP_FREE_KB    6
#define LINK_REG_U4_HEAP_MIN_KB     7
#define LINK_REG_U4_HEAP_LARGEST_KB 8

#define LINK_FLAG_HOST_PRESENT  0x01
#define LINK_FLAG_TEST_TONE     0x02

#define LINK_AUDIO_RATE_44K     0
#define LINK_AUDIO_RATE_48K     1
#define LINK_AUDIO_RATE_OTHER   2

/* Keep in sync with the A2DP application state machine in main.c. */
enum {
    LINK_BT_IDLE = 0,
    LINK_BT_DISCOVERING,
    LINK_BT_DISCOVERED,
    LINK_BT_UNCONNECTED,
    LINK_BT_CONNECTING,
    LINK_BT_CONNECTED,
    LINK_BT_DISCONNECTING,
};

enum {
    LINK_MEDIA_IDLE = 0,
    LINK_MEDIA_STARTING,
    LINK_MEDIA_STARTED,
    LINK_MEDIA_STOPPING,
};

/* All link structures are packed and little-endian on both MCUs. */
typedef struct __attribute__((packed)) {
    uint8_t  magic;
    uint8_t  type;
    uint16_t len;   /* payload length */
    uint16_t seq;
    uint8_t  crc;
    uint8_t  flags;
} link_header_t;

static inline uint8_t link_crc8_byte(uint8_t crc, uint8_t data)
{
    crc ^= data;
    for (unsigned i = 0; i < 8; ++i)
        crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    return crc;
}

static inline uint8_t link_crc_packet(const uint8_t *header, const uint8_t *payload,
                                      size_t payload_len)
{
    uint8_t crc = 0;
    crc = link_crc8_byte(crc, header[1]);
    crc = link_crc8_byte(crc, header[2]);
    crc = link_crc8_byte(crc, header[3]);
    crc = link_crc8_byte(crc, header[4]);
    crc = link_crc8_byte(crc, header[5]);
    crc = link_crc8_byte(crc, header[7]);
    for (size_t i = 0; i < payload_len; ++i)
        crc = link_crc8_byte(crc, payload[i]);
    return crc;
}

#endif /* LINK_PROTOCOL_H */
