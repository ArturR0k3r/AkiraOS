/**
 * @file mac_csma.c
 * @brief AkiraMesh CSMA/CA MAC: listen before send, random backoff
 *
 * @copyright Copyright (c) 2026 PenEngineering S.R.L
 */

#include "../mesh_mac_ops.h"
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>

#define CSMA_LOCK_TIMEOUT_MS 2000

/* CCA: only meaningful on radios that advertise it (CC1121/LR2021 today;
 * BLE's extended-adv send doesn't set RADIO_CAP_CCA, so this is skipped for
 * it automatically — no special-casing needed). Locked like every other
 * radio access in the MAC (RX thread's recv() included) — an RSSI read
 * is its own SPI transaction on the same chip and must not interleave with
 * an in-flight send()/recv(). */
static bool csma_cca_busy(radio_handle_t *r)
{
    if (!radio_has_capability(r, RADIO_CAP_CCA)) {
        return false;
    }
    if (k_mutex_lock(&r->lock, K_MSEC(CSMA_LOCK_TIMEOUT_MS)) != 0) {
        return false; /* can't sense, just send */
    }
    int16_t rssi;
    int ret = radio_get_rssi(r, &rssi);
    k_mutex_unlock(&r->lock);
    if (ret != 0) {
        return false; /* can't sense, just send */
    }
    return rssi >= CONFIG_AKIRA_MESH_CCA_BUSY_RSSI_DBM;
}

/* CCA never blocks a send indefinitely: after CCA_MAX_RETRIES busy requeues it
 * sends anyway, since CCA reduces collisions but the ACK/retry layer above is
 * the actual reliability backstop. */
static uint32_t csma_frame_backoff_ms(radio_handle_t *r, uint8_t *attempts)
{
    if (*attempts >= CONFIG_AKIRA_MESH_CCA_MAX_RETRIES || !csma_cca_busy(r)) {
        return 0;
    }
    (*attempts)++;
    return 1 + (sys_rand32_get() % CONFIG_AKIRA_MESH_CCA_BACKOFF_MAX_MS);
}

const mesh_mac_ops_t mesh_mac_csma_ops = {
    .frame_backoff_ms = csma_frame_backoff_ms,
};
