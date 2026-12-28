/*
 * SDIO slave transport for the ESP32-U4WDH Bluetooth coprocessor.
 *
 * The SDIO receive task writes PCM into a 32 KiB internal-RAM ring; the A2DP
 * source data callback consumes it. Any valid packet from the P4 marks the
 * host as present, disables the standalone test tone and updates the flags
 * register. Commands are dispatched to the Bluetooth application task by the
 * caller-provided callback (never call Bluedroid from the SDIO task directly).
 *
 * The link is optional: if SDIO initialization fails, Bluetooth keeps running
 * with the test tone so the board can still be validated.
 */
#ifndef SDIO_LINK_H
#define SDIO_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called from the SDIO receive task. The pointer is only valid during the
 * call; the callback must copy what it needs. */
typedef void (*link_cmd_cb_t)(const uint8_t *payload, size_t len);

/* Initialize the SDIO slave, ring and tasks. Safe to call once at boot. */
void link_init(link_cmd_cb_t cmd_cb);

/* Pop up to bytes from the PCM ring. Returns the number of bytes written. */
size_t link_pcm_read(void *dst, size_t bytes);

/* Fill the remainder of an A2DP data buffer: a 440 Hz test tone until a real
 * host has been seen, otherwise silence. */
void link_fill_silence_or_tone(uint8_t *dst, size_t bytes);

bool link_host_present(void);

/* Publish state to registers and, when a host is connected, as an event. */
void link_update_bt_state(int bt_state, int media_state);
void link_send_ready(void);
void link_send_scan_result(const uint8_t bda[6], const char *name,
                           int8_t rssi, uint32_t cod);
void link_send_connected(const uint8_t bda[6]);
void link_send_disconnected(void);
void link_send_error(uint8_t code);
/* v2 OTA events. version is copied into a NUL-padded 32-byte field. */
void link_send_fw_info(uint8_t running_slot, uint8_t flags, const char *version);
void link_send_fw_ack(uint8_t opcode, uint8_t status, uint32_t next_offset);
/* Wi-Fi STA events forwarded to the P4. */
void link_send_wifi_state(uint8_t state, uint8_t reason);
void link_send_wifi_scan_result(const char *ssid, uint8_t ssid_len,
                                int8_t rssi, uint8_t authmode);
void link_send_wifi_connected(const char *ssid, uint8_t ssid_len);
void link_send_wifi_disconnected(uint8_t reason);

/* DSH v3 TCP relay: large events (up to LINK_DSH_DATA_MAX bytes) use a
 * dedicated 4-slot SDIO event pool. Call link_dsh_event_available() before
 * reading a socket to apply TCP backpressure; link_send_dsh_event() returns
 * false when the pool is full or the host is absent. */
bool link_dsh_event_available(void);
bool link_send_dsh_event(uint8_t code, const void *payload, size_t len);
void link_send_dsh_connected(uint8_t conn_id, const uint8_t ipv4[4], uint16_t port);
void link_send_dsh_closed(uint8_t conn_id, uint8_t reason);
void link_send_dsh_ack(uint8_t conn_id, uint16_t seq, uint8_t status);
void link_send_dsh_error(uint8_t code);

/* Update the negotiated SBC sample rate; resets the test-tone phase. */
void link_set_audio_rate(uint32_t rate);

/* Publish current/minimum free heap and largest free block (1 KiB units) into
 * the optional diagnostic registers; call periodically so the P4 can log U4
 * memory health without a separate UART connection. */
void link_update_heap_diag(void);

#ifdef __cplusplus
}
#endif

#endif /* SDIO_LINK_H */
