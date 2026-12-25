#ifndef AKIRA_MESH_MAC_OPS_H
#define AKIRA_MESH_MAC_OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "connectivity/akira_mesh.h"
#include "connectivity/radio_interface.h"

/* What one MAC protocol plugs into mesh_mac.c, which owns the priority
 * queues and the TX/RX threads. Every member may be NULL. */
typedef struct {
    /* False while the MAC cannot send yet; mesh_mac_send then fails. */
    bool (*ready)(void);
    int (*start)(radio_handle_t *r, const akira_mesh_config_t *cfg);
    void (*stop)(void);
    /* Every received frame, before the upper layers; true = consumed. */
    bool (*on_rx)(const uint8_t *buf, size_t len, int64_t rx_time_us);
    /* Gate before a frame is dequeued: ms to wait, 0 = may send now. */
    uint32_t (*slot_wait_ms)(void);
    /* Per dequeued frame: ms to defer it, 0 = send. attempts counts deferrals. */
    uint32_t (*frame_backoff_ms)(radio_handle_t *r, uint8_t *attempts);
    /* A frame of the MAC's own that is due now; sent before anything queued. */
    bool (*own_frame)(uint8_t *buf, size_t cap, size_t *len);
    uint32_t (*ack_timeout_ms)(uint32_t csma_ms, uint8_t hops);
} mesh_mac_ops_t;

extern const mesh_mac_ops_t mesh_mac_csma_ops;
extern const mesh_mac_ops_t mesh_mac_tdma_ops;
int mesh_mac_tdma_status(akira_mesh_tdma_status_t *out);

#endif /* AKIRA_MESH_MAC_OPS_H */
