#ifndef AKIRA_MESH_MAC_H
#define AKIRA_MESH_MAC_H

#include <stdint.h>
#include <stddef.h>
#include "connectivity/akira_mesh.h"
#include "connectivity/radio_interface.h"

#define MESH_MAC_PACKET_BUF_SIZE 256

typedef enum {
    MESH_MAC_PRIO_CRITICAL = 0,  /* RREQ/RREP/RERR — routing/topology */
    MESH_MAC_PRIO_HIGH,          /* ACK — per-packet reliability */
    MESH_MAC_PRIO_MEDIUM,        /* STATUS_QUERY/STATUS_RESP/STREAM_STATUS_* */
    MESH_MAC_PRIO_LOW,           /* DATA/APP_CHUNK/STREAM_DATA */
} mesh_mac_prio_t;

/* rssi: signal strength of this specific reception in dBm (see
 * radio_get_last_rx_rssi), or 0 on radios/conditions where it's unavailable —
 * callers that care (BEACON, for the discovered-node list) should treat 0 as
 * "unknown" rather than a real reading. */
typedef void (*mesh_mac_rx_cb_t)(const uint8_t *buf, size_t len, int16_t rssi, void *ctx);

/* Takes ownership of radio (already ops->init()'d by the caller — MAC only
 * drives send/recv/get_rssi, it doesn't bring the hardware up or down). */
int mesh_mac_start(radio_handle_t *radio, const akira_mesh_config_t *cfg);
int mesh_mac_deinit(void);

/* Enqueue for transmission. Non-blocking — copies into the priority lane's
 * queue and returns immediately; the dedicated MAC TX thread does the actual
 * (possibly slow, e.g. ~240ms over BLE) radio send. -EBUSY if that lane is
 * full, -ENODEV if mesh_mac_start hasn't been called. */
/* False while a slotted MAC has no time source or slot. */
bool mesh_mac_ready(void);

/* True when frames wait for the MAC's own time slot (TDMA). */
bool mesh_mac_slotted(void);

int mesh_mac_send(mesh_mac_prio_t prio, const uint8_t *buf, size_t len);

/* Maps an AKIRA_MESH_MSG_* wire type to its TX lane — for relay/retransmit
 * paths that forward an already-built frame and don't know its priority
 * from context the way a direct sender does. */
mesh_mac_prio_t mesh_mac_prio_for_msg_type(uint8_t msg_type);

/* Exactly one callback at a time (matches akira_mesh_register_rx_callback's
 * existing single-callback contract) — called from the MAC RX thread. */
int mesh_mac_register_rx_cb(mesh_mac_rx_cb_t cb, void *ctx);

/* CONFIG_AKIRA_MESH_ACK_TIMEOUT_MS, widened to fit a request+reply round
 * trip at the radio's current SF/BW when that would exceed the configured
 * default (e.g. LoRa at high SF) — never narrower than the config value.
 * Falls back to the config value on radios without get_lora_params (e.g.
 * BLE/802.15.4) or when the radio isn't in LoRa mode. */
uint32_t mesh_mac_ack_timeout_ms(void);

/* The same, for the route to dest: a MAC may scale it with the hop count
 * (TDMA does). Without a route it assumes max_hops, like the call above. */
uint32_t mesh_mac_ack_timeout_for_ms(const uint8_t *dest);

/* Time on air of a len-byte frame at the radio's LoRa settings, 0 if not LoRa. */
uint32_t mesh_mac_airtime_us(radio_handle_t *r, size_t len);

#endif /* AKIRA_MESH_MAC_H */
