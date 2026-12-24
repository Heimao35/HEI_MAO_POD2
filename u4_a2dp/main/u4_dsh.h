/**
 * @file u4_dsh.h
 * @brief U4 DSH device bridge network relay (v5 UDP discovery + TCP server).
 *
 * The P4 has no Wi-Fi radio. The U4 owns the STA netif and runs the plaintext
 * UDP discovery responder (47320) and TCP listener (47321) only while the
 * P4 commands state.active && Wi-Fi has an IP. Raw TCP bytes are relayed to
 * and from the P4 over the SDIO link tagged with a connection id (0..3); all
 * JSON framing, pairing/token state, approvals and display state stay on P4.
 */
#ifndef U4_DSH_H
#define U4_DSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start the relay task/queue (safe to call once from app_main before link). */
void u4_dsh_init(void);

/**
 * @brief Handle a host SDIO command if it is a DSH command.
 * @return true when the opcode belongs to DSH (consumed), false otherwise.
 * Called from the SDIO receive task; only copies/queues, never blocks on
 * sockets.
 */
bool u4_dsh_handle_host_cmd(const uint8_t *payload, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* U4_DSH_H */
