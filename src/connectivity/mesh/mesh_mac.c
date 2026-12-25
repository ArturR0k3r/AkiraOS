/**
 * @file mesh_mac.c
 * @brief AkiraMesh MAC layer — priority TX queue, TX/RX threads, pluggable MAC
 *
 * Sole owner of the radio's send/recv calls. Everything above this file
 * enqueues frames instead of touching the radio directly, so a slow
 * transport (BLE's extended-adv send blocks ~240ms) never stalls the caller
 * — only this file's dedicated TX thread pays that cost.
 *
 * @copyright Copyright (c) 2026 PenEngineering S.R.L
 */

#include "mesh_mac.h"
#include "mesh_mac_ops.h"
#include "mesh_router.h"
#include "connectivity/akira_mesh.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <errno.h>
#include "lib/mem_helper.h"

LOG_MODULE_REGISTER(akira_mesh_mac, CONFIG_AKIRA_LOG_LEVEL);

/* TX thread wake: given when a frame is enqueued and when mesh starts/stops, so
 * the thread blocks (zero wake-ups) instead of polling at 100 Hz while idle.
 * A plain k_sem lives in internal RAM (.bss) as required for kernel objects. */
static K_SEM_DEFINE(s_mac_tx_wake, 0, 1);

/* Deep-sleep keep-awake while mesh is running (it needs the radio in continuous
 * RX — sys_poweroff would drop mesh traffic). Held across start..stop, renewed
 * from the RX thread so a long-running mesh isn't dropped at the max_hold
 * deadline. */
struct mac_frame {
    uint16_t len;
    uint8_t  data[MESH_MAC_PACKET_BUF_SIZE];
    int64_t  retry_at;      /* k_uptime_get() ms; not sent before this. 0 = ready now */
    uint8_t  cca_attempts;  /* CCA-busy requeues so far, caps at CCA_MAX_RETRIES */
    int64_t  queued_at;     /* k_uptime_get() ms at mesh_mac_send() — diagnostic: isolates queue+CCA delay from airtime */
};

/* K_MSGQ_DEFINE's backing buffer is internal-DRAM-only (__noinit). These 4
 * lanes cost ~4-9 KB depending on queue depth, so the buffers are placed in
 * PSRAM by hand instead — mac_frame is plain data, never touched by DMA or
 * from an ISR, so .ext_ram.bss is safe here. k_msgq_init() runs in
 * mesh_mac_start(), before s_mac.running is set — both threads gate on that
 * flag before ever calling k_msgq_get/put, so there is no race. */
static struct k_msgq s_txq_critical;
static struct k_msgq s_txq_high;
static struct k_msgq s_txq_medium;
static struct k_msgq s_txq_low;

static char AKIRA_BULK_BSS __aligned(4)
    s_txq_critical_buf[CONFIG_AKIRA_MESH_MAC_TXQ_CRITICAL_LEN * sizeof(struct mac_frame)];
static char AKIRA_BULK_BSS __aligned(4)
    s_txq_high_buf[CONFIG_AKIRA_MESH_MAC_TXQ_HIGH_LEN * sizeof(struct mac_frame)];
static char AKIRA_BULK_BSS __aligned(4)
    s_txq_medium_buf[CONFIG_AKIRA_MESH_MAC_TXQ_MEDIUM_LEN * sizeof(struct mac_frame)];
static char AKIRA_BULK_BSS __aligned(4)
    s_txq_low_buf[CONFIG_AKIRA_MESH_MAC_TXQ_LOW_LEN * sizeof(struct mac_frame)];

/* Priority order: index 0 is polled first every TX thread iteration. */
static struct k_msgq * const s_txq_lanes[] = {
    [MESH_MAC_PRIO_CRITICAL] = &s_txq_critical,
    [MESH_MAC_PRIO_HIGH]     = &s_txq_high,
    [MESH_MAC_PRIO_MEDIUM]   = &s_txq_medium,
    [MESH_MAC_PRIO_LOW]      = &s_txq_low,
};

static struct {
    radio_handle_t   *radio;
    const mesh_mac_ops_t *ops;
    mesh_mac_rx_cb_t  rx_cb;
    void             *rx_ctx;
    bool              running;
    uint8_t           max_hops;
} s_mac;

static uint8_t s_rx_buf[MESH_MAC_PACKET_BUF_SIZE]
#if defined(CONFIG_SPIRAM)
  __attribute__((section(".ext_ram.bss")))
#endif
;

int mesh_mac_start(radio_handle_t *radio, const akira_mesh_config_t *cfg)
{
    if (!radio) {
        return -EINVAL;
    }
    k_msgq_init(&s_txq_critical, s_txq_critical_buf, sizeof(struct mac_frame),
                CONFIG_AKIRA_MESH_MAC_TXQ_CRITICAL_LEN);
    k_msgq_init(&s_txq_high, s_txq_high_buf, sizeof(struct mac_frame),
                CONFIG_AKIRA_MESH_MAC_TXQ_HIGH_LEN);
    k_msgq_init(&s_txq_medium, s_txq_medium_buf, sizeof(struct mac_frame),
                CONFIG_AKIRA_MESH_MAC_TXQ_MEDIUM_LEN);
    k_msgq_init(&s_txq_low, s_txq_low_buf, sizeof(struct mac_frame),
                CONFIG_AKIRA_MESH_MAC_TXQ_LOW_LEN);
    s_mac.ops = NULL;
#if defined(CONFIG_AKIRA_MESH_MAC_CSMA)
    if (cfg->mac == AKIRA_MESH_MAC_CSMA) {
        s_mac.ops = &mesh_mac_csma_ops;
    }
#endif
#if defined(CONFIG_AKIRA_MESH_MAC_TDMA)
    if (cfg->mac == AKIRA_MESH_MAC_TDMA) {
        s_mac.ops = &mesh_mac_tdma_ops;
    }
#endif
    if (!s_mac.ops) {
        return -ENOTSUP;
    }
    if (s_mac.ops->start) {
        int ret = s_mac.ops->start(radio, cfg);
        if (ret) {
            return ret;
        }
    }
    s_mac.radio = radio;
    s_mac.max_hops = cfg->max_hops;
    s_mac.running = true;
    k_sem_give(&s_mac_tx_wake);   /* release the TX thread from its idle block */
    return 0;
}

int mesh_mac_deinit(void)
{
    if (s_mac.running && s_mac.ops->stop) {
        s_mac.ops->stop();
    }
    s_mac.running = false;
    s_mac.radio = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(s_txq_lanes); i++) {
        k_msgq_purge(s_txq_lanes[i]);
    }
    /* Wake the TX thread so it observes !running and re-blocks on K_FOREVER
     * instead of lingering on a stale CCA-backoff timeout. */
    k_sem_give(&s_mac_tx_wake);
    return 0;
}

int mesh_mac_register_rx_cb(mesh_mac_rx_cb_t cb, void *ctx)
{
    s_mac.rx_cb = cb;
    s_mac.rx_ctx = ctx;
    return 0;
}

/* Single-frame LoRa time-on-air estimate, us. Tsym = 2^SF / BW and the
 * 8-symbol preamble are the LR2021 datasheet's own basis (SF = chips/symbol
 * = 2^SF; 8-symbol preamble recommended for SF != 5,6); the payload-symbol
 * count and the low-data-rate-optimization threshold below are the standard
 * public LoRa PHY formula, not datasheet-specific values. Assumes explicit
 * header, CRC on — the driver's own TX default. */
static uint32_t lora_airtime_us(uint8_t sf, uint32_t bw_hz, uint8_t cr, size_t payload_bytes)
{
    if (sf < 5 || sf > 12 || bw_hz == 0) {
        return 0;
    }
    uint64_t tsym_us = ((uint64_t)1 << sf) * 1000000ULL / bw_hz;
    bool de = tsym_us > 16000; /* LDRO mandatory once a symbol exceeds 16ms */

    int32_t num = (int32_t)(8 * payload_bytes) - (4 * sf) + 28 + 16;
    int32_t denom = 4 * (sf - (de ? 2 : 0));
    int32_t n_payload_sym = 8; /* preamble's symbol-8 sync/header floor */
    if (num > 0 && denom > 0) {
        n_payload_sym += ((num + denom - 1) / denom) * (cr + 4);
    }

    uint64_t preamble_us = 49ULL * tsym_us / 4; /* (8 + 4.25) symbols */
    uint64_t payload_us = (uint64_t)n_payload_sym * tsym_us;
    return (uint32_t)(preamble_us + payload_us);
}

uint32_t mesh_mac_airtime_us(radio_handle_t *r, size_t len)
{
    uint8_t sf, cr;
    uint32_t bw_hz;

    if (!r || !r->ops || !r->ops->get_lora_params ||
        r->ops->get_lora_params(r, &sf, &bw_hz, &cr) != 0) {
        return 0;
    }
    return lora_airtime_us(sf, bw_hz, cr, len);
}

static uint32_t contention_ack_timeout_ms(void)
{
    uint32_t base = CONFIG_AKIRA_MESH_ACK_TIMEOUT_MS;
    uint32_t frame_ms = DIV_ROUND_UP(mesh_mac_airtime_us(s_mac.radio,
                                     MESH_MAC_PACKET_BUF_SIZE), USEC_PER_MSEC);
    if (frame_ms == 0) {
        return base;
    }
    /* Request + reply airtime, plus the ~200ms MAC-queue/RX-window
     * contention margin measured on real hardware (RX thread's blocking
     * recv() window holding the radio lock against a pending TX). */
    uint32_t round_trip = 2 * frame_ms + 200;
    return (round_trip > base) ? round_trip : base;
}

static uint32_t ack_timeout_for_hops(uint8_t hops)
{
    uint32_t csma_ms = contention_ack_timeout_ms();

    if (!s_mac.ops || !s_mac.ops->ack_timeout_ms) {
        return csma_ms;
    }
    return s_mac.ops->ack_timeout_ms(csma_ms, hops);
}

uint32_t mesh_mac_ack_timeout_ms(void)
{
    return ack_timeout_for_hops(s_mac.max_hops);
}

uint32_t mesh_mac_ack_timeout_for_ms(const uint8_t *dest)
{
    const mesh_router_ops_t *router = mesh_router_get_active();
    int hops = (router && router->hop_count) ? router->hop_count(dest) : -1;

    return ack_timeout_for_hops(hops < 0 ? s_mac.max_hops : (uint8_t)hops);
}

bool mesh_mac_slotted(void)
{
    return s_mac.ops && s_mac.ops->slot_wait_ms;
}

bool mesh_mac_ready(void)
{
    return !s_mac.ops || !s_mac.ops->ready || s_mac.ops->ready();
}

int mesh_mac_send(mesh_mac_prio_t prio, const uint8_t *buf, size_t len)
{
    if (!s_mac.running || !s_mac.radio){
        return -ENODEV;
    }
    if (len > MESH_MAC_PACKET_BUF_SIZE){
        return -EMSGSIZE;
    }
    if ((unsigned)prio >= ARRAY_SIZE(s_txq_lanes)){
        return -EINVAL;
    }
    if (!mesh_mac_ready()) {
        return -ENOTCONN;
    }
    struct mac_frame f = { .len = (uint16_t)len, .retry_at = 0, .cca_attempts = 0,
                           .queued_at = k_uptime_get() };
    memcpy(f.data, buf, len);
    if (k_msgq_put(s_txq_lanes[prio], &f, K_NO_WAIT) != 0) {
        return -EBUSY;
    }
    k_sem_give(&s_mac_tx_wake);   /* wake the TX thread to send it now */
    return 0;
}

int akira_mesh_tdma_get_status(akira_mesh_tdma_status_t *out)
{
    if (!out) {
        return -EINVAL;
    }
#if defined(CONFIG_AKIRA_MESH_MAC_TDMA)
    if (s_mac.running && s_mac.ops == &mesh_mac_tdma_ops) {
        return mesh_mac_tdma_status(out);
    }
#endif
    return -ENOTSUP;
}

mesh_mac_prio_t mesh_mac_prio_for_msg_type(uint8_t msg_type)
{
    switch (msg_type) {
    case AKIRA_MESH_MSG_BEACON:
    case AKIRA_MESH_MSG_ROUTE_REQ:
    case AKIRA_MESH_MSG_ROUTE_REPLY:
    case AKIRA_MESH_MSG_ROUTE_ERROR:
    case AKIRA_MESH_MSG_ROUTE_REQ_SIG:
    case AKIRA_MESH_MSG_ROUTE_REPLY_SIG:
        return MESH_MAC_PRIO_CRITICAL;
    case AKIRA_MESH_MSG_ACK:
        return MESH_MAC_PRIO_HIGH;
    case AKIRA_MESH_MSG_APP_STATUS_REQ:
    case AKIRA_MESH_MSG_APP_STATUS_RESP:
    case AKIRA_MESH_MSG_STREAM_STATUS_REQ:
    case AKIRA_MESH_MSG_STREAM_STATUS_RESP:
        return MESH_MAC_PRIO_MEDIUM;
    default: /* DATA, APP_CHUNK, APP_START, STREAM_DATA */
        return MESH_MAC_PRIO_LOW;
    }
}

static void mesh_mac_tx_thread_fn(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    while (1) {
        if (!s_mac.running || !s_mac.radio || !s_mac.radio->ops || !s_mac.radio->ops->send) {
            /* Mesh not running: block indefinitely — zero wake-ups. The
             * semaphore is given by mesh_mac_start() when mesh (re)starts. */
            k_sem_take(&s_mac_tx_wake, K_FOREVER);
            continue;
        }
        radio_handle_t *r = s_mac.radio; /* latch: deinit() can NULL s_mac.radio concurrently */
        const mesh_mac_ops_t *ops = s_mac.ops;

        uint32_t slot_ms = ops->slot_wait_ms ? ops->slot_wait_ms() : 0;
        if (slot_ms) {
            k_sem_take(&s_mac_tx_wake, K_MSEC(slot_ms));
            continue;
        }

        struct mac_frame f;
        struct k_msgq *from = NULL;
        bool ready = false;
        int64_t now = k_uptime_get();
        int64_t earliest_retry = 0;   /* 0 = no frame waiting on a backoff */
        size_t own_len;

        if (ops->own_frame && ops->own_frame(f.data, sizeof(f.data), &own_len)) {
            f.len = (uint16_t)own_len;
            f.queued_at = now;
            f.cca_attempts = 0;
            ready = true;
        }

        /* Top-down over all 4 lanes every pass, not just the first non-empty
         * one — a CRITICAL frame mid-backoff must not block a ready LOW
         * frame from going out just because it happened to be checked first. */
        for (size_t i = MESH_MAC_PRIO_CRITICAL; i <= MESH_MAC_PRIO_LOW && !ready; i++) {
            if (k_msgq_get(s_txq_lanes[i], &f, K_NO_WAIT) != 0) {
                continue;
            }
            from = s_txq_lanes[i];

            if (f.retry_at && now < f.retry_at) {
                if (earliest_retry == 0 || f.retry_at < earliest_retry) {
                    earliest_retry = f.retry_at;
                }
                if (k_msgq_put(from, &f, K_NO_WAIT) != 0) {
                    LOG_ERR("mesh_mac: frame dropped, lane %zu full re-queuing backoff wait", i);
                }
                continue;
            }

            uint32_t defer_ms = ops->frame_backoff_ms ?
                                ops->frame_backoff_ms(r, &f.cca_attempts) : 0;
            if (defer_ms) {
                f.retry_at = now + defer_ms;
                if (earliest_retry == 0 || f.retry_at < earliest_retry) {
                    earliest_retry = f.retry_at;
                }
                if (k_msgq_put(from, &f, K_NO_WAIT) != 0) {
                    LOG_ERR("mesh_mac: frame dropped, lane %zu full re-queuing backoff", i);
                }
                continue;
            }

            ready = true;
        }

        if (!ready) {
            /* Nothing sendable right now. If frames are parked on a CCA
             * backoff, sleep only until the earliest retry_at; otherwise block
             * until a new frame is enqueued (mesh_mac_send gives the sem). A
             * give arriving before the take is remembered, so no wakeup is
             * lost. A slotted MAC looks again while its slot
             * is open, since its own frames do not give the sem. */
            k_timeout_t wait = ops->slot_wait_ms ? K_MSEC(CONFIG_AKIRA_MESH_MAC_POLL_MS)
                                                 : K_FOREVER;
            if (earliest_retry != 0) {
                int64_t dt = earliest_retry - k_uptime_get();
                wait = (dt > 0) ? K_MSEC(dt) : K_NO_WAIT;
            }
            k_sem_take(&s_mac_tx_wake, wait);
            continue;
        }

        int lret = k_mutex_lock(&r->lock, K_MSEC(2000));
        if (lret != 0) {
            LOG_ERR("mesh_mac: radio lock timeout, frame dropped (len=%u)", f.len);
            continue;
        }
        LOG_DBG("mesh_mac TX: len=%u queue_delay=%lldms cca_attempts=%u",
               f.len, k_uptime_get() - f.queued_at, f.cca_attempts);
        int ret = r->ops->send(r, f.data, f.len);
        k_mutex_unlock(&r->lock);
        if (ret) {
            LOG_ERR("mesh_mac send failed: %d (len=%u)", ret, f.len);
        }
    }
}

K_THREAD_DEFINE(mesh_mac_tx_thread, CONFIG_AKIRA_MESH_RX_STACK_SIZE,
                mesh_mac_tx_thread_fn, NULL, NULL, NULL,
                CONFIG_AKIRA_MESH_TX_PRIORITY, 0, 0);

static void mesh_mac_rx_thread_fn(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    while (1) {
        if (!s_mac.running || !s_mac.radio) {
            k_msleep(CONFIG_AKIRA_MESH_RX_POLL_MS);
            continue;
        }
        radio_handle_t *r = s_mac.radio;
        int n = -ENODEV;
        int16_t rssi = 0;
        int64_t rx_time_us = 0;
        if (r->ops && r->ops->recv) {
            if (k_mutex_lock(&r->lock, K_MSEC(2000)) == 0) {
                /* Short window: chip stays in continuous RX between cycles,
                 * so ISR fires immediately on packet arrival regardless.
                 * Keeping the window short lets beacon/TX grab the bus. */
                n = r->ops->recv(r, s_rx_buf, sizeof(s_rx_buf), 500);
                /* Same lock as recv() — this is another SPI transaction on
                 * the same chip, and radio->lock is what keeps MAC-layer
                 * traffic from interleaving with itself (see mesh_stop's
                 * deinit fix for what happens when that's skipped). Best
                 * effort: a failure here just leaves rssi at 0 ("unknown"),
                 * it doesn't invalidate the frame that was received. */
                if (n > 0) {
                    radio_get_last_rx_rssi(r, &rssi);
                    if (r->ops->get_rx_time) {
                        r->ops->get_rx_time(r, &rx_time_us);
                    }
                }
                k_mutex_unlock(&r->lock);
            }
        }
        if (n > 0 && s_mac.ops->on_rx && s_mac.ops->on_rx(s_rx_buf, (size_t)n, rx_time_us)) {
            continue;
        }
        if (n > 0) {
            LOG_DBG("mesh_mac RX: %d bytes, rssi=%d dBm", n, rssi);
            if (s_mac.rx_cb) {
                s_mac.rx_cb(s_rx_buf, (size_t)n, rssi, s_mac.rx_ctx);
            }
        } else if (r->ops && r->ops->rx_wait) {
            /* Blocks on IRQ semaphore for radio's that implement IRQ receive */
            r->ops->rx_wait(r, CONFIG_AKIRA_MESH_RX_IDLE_YIELD_MS);
        } else {
            /* Sleeps and keeps polling recv for radio's that don't implement IRQ receive */
            k_msleep(CONFIG_AKIRA_MESH_RX_IDLE_YIELD_MS);
        }
    }
}

K_THREAD_DEFINE(mesh_mac_rx_thread, CONFIG_AKIRA_MESH_RX_STACK_SIZE,
                mesh_mac_rx_thread_fn, NULL, NULL, NULL,
                CONFIG_AKIRA_MESH_RX_PRIORITY, 0, 0);
