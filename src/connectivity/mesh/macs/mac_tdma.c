/**
 * @file mac_tdma.c
 * @brief AkiraMesh multi-hop TDMA MAC
 *
 * The host defines the cycle. Every other node takes time from a neighbor
 * closer to the host and picks a slot no node within two hops reports. The own
 * slot carries queued frames for as long as a full one still fits; every few
 * cycles it starts with the TDMA beacon, sometimes moved to the contention window so that two nodes sharing a
 * slot can hear each other.
 *
 * @copyright Copyright (c) 2026 PenEngineering S.R.L
 */

#include "../mesh_mac_ops.h"
#include "../mesh_mac.h"
#include "../mesh_routing.h"
#include "tdma_sched.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>
#include <string.h>
#include <errno.h>
#include "lib/mem_helper.h"

LOG_MODULE_REGISTER(akira_mesh_tdma, CONFIG_AKIRA_LOG_LEVEL);

/* How often an unsynced node looks again. */
#define TDMA_UNSYNCED_WAIT_MS 1000

struct __packed tdma_beacon {
    uint8_t  level;       /* hops from the host */
    uint16_t host_seq;    /* host's cycle counter, relayed unchanged */
    uint32_t offset_us;   /* sender's position in the cycle at TX start */
    uint8_t  slot_count;
    uint16_t slot_ms;
    uint8_t  slot;
    uint16_t owners[TDMA_MAX_SLOTS]; /* sender and its direct neighbors */
};

#define TDMA_FRAME_LEN (sizeof(struct mesh_header) + sizeof(struct tdma_beacon))
BUILD_ASSERT(TDMA_FRAME_LEN <= MESH_MAC_PACKET_BUF_SIZE);

struct tdma_neighbor {
    uint16_t tag;         /* 0 = unused entry */
    uint8_t  slot;
    uint16_t host_seq;
    int64_t  heard_us;
    uint16_t owners[TDMA_MAX_SLOTS];
};

static K_MUTEX_DEFINE(s_lock);
static struct tdma_neighbor AKIRA_BULK_BSS s_neighbors[TDMA_MAX_SLOTS];

static struct {
    radio_handle_t *radio;
    struct tdma_params p;
    uint8_t  node_id[AKIRA_MESH_NODE_ID_LEN];
    uint16_t tag;
    bool     host;
    bool     synced;
    uint8_t  level;
    uint8_t  max_level;
    uint8_t  slot;          /* AKIRA_MESH_TDMA_SLOT_AUTO = none yet */
    uint8_t  fixed_slot;
    uint16_t host_seq;
    uint16_t conflicts;
    uint32_t frame_air_ms;  /* a full-size frame */
    uint32_t beacon_air_ms;
    int64_t  origin_us;     /* local time of a cycle start */
    int64_t  fresh_us;      /* when host_seq last advanced */
    int64_t  time_us;       /* when origin_us was last taken */
    int64_t  listen_until_us;
    int64_t  beacon_us;     /* last beacon sent */
    uint32_t cont_offset_ms;   /* random start inside the window */
    bool     beacon_in_cont;   /* a beacon waits for the contention window */
    bool     claim_is_cont;    /* what the last gate opening was */
    uint8_t  phase_misses;     /* beacons in a row that disagree on the cycle */
} s;

static int64_t now_us(void)
{
    return k_ticks_to_us_floor64(k_uptime_ticks());
}

static int64_t cycle_us(void)
{
    return (int64_t)tdma_cycle_ms(&s.p) * USEC_PER_MSEC;
}

static bool is_stale(int64_t since_us, int64_t now)
{
    return now - since_us > CONFIG_AKIRA_MESH_TDMA_STALE_CYCLES * cycle_us();
}

static uint32_t airtime_ms(size_t len)
{
    return DIV_ROUND_UP(mesh_mac_airtime_us(s.radio, len), USEC_PER_MSEC);
}

static uint16_t node_tag(const uint8_t *id)
{
    uint16_t tag = (id[AKIRA_MESH_NODE_ID_LEN - 2] << 8) | id[AKIRA_MESH_NODE_ID_LEN - 1];

    return tag ? tag : UINT16_MAX; /* 0 marks a free slot */
}

/* The lowest tag wins a slot, which is what tells the other node to move. */
static void claim_owner(uint16_t owners[TDMA_MAX_SLOTS], uint8_t slot, uint16_t tag)
{
    if (slot < TDMA_MAX_SLOTS && tag != 0 && (owners[slot] == 0 || tag < owners[slot])) {
        owners[slot] = tag;
    }
}

/* Slots taken by others, one hop (direct) or two (their reports). */
static void collect_owners(uint16_t owners[TDMA_MAX_SLOTS], bool two_hops, int64_t now)
{
    memset(owners, 0, TDMA_MAX_SLOTS * sizeof(owners[0]));
    ARRAY_FOR_EACH_PTR(s_neighbors, n) {
        if (n->tag == 0 || is_stale(n->heard_us, now)) {
            continue;
        }
        claim_owner(owners, n->slot, n->tag);
        for (uint8_t i = 0; two_hops && i < TDMA_MAX_SLOTS; i++) {
            if (n->owners[i] != s.tag) {
                claim_owner(owners, i, n->owners[i]);
            }
        }
    }
}

/* The next beacon goes to a random point of the contention window. */
static void beacon_to_cont(void)
{
    uint32_t room = s.p.slot_ms - s.beacon_air_ms - CONFIG_AKIRA_MESH_TDMA_GUARD_MS;

    s.cont_offset_ms = tdma_cont_offset_ms(room, sys_rand32_get());
    s.beacon_in_cont = true;
}

static void pick_slot(int64_t now)
{
    uint16_t owners[TDMA_MAX_SLOTS];

    collect_owners(owners, true, now);
    if (s.fixed_slot != AKIRA_MESH_TDMA_SLOT_AUTO) {
        if (s.fixed_slot >= s.p.slot_count || owners[s.fixed_slot] != 0) {
            LOG_WRN("fixed slot %u refused", s.fixed_slot);
            s.listen_until_us = now + cycle_us(); /* look again later */
            return;
        }
        s.slot = s.fixed_slot;
    } else {
        int slot = tdma_pick_slot(owners, s.p.slot_count, sys_rand32_get());

        if (slot < 0) {
            LOG_WRN("no free slot");
            s.listen_until_us = now + cycle_us();
            return;
        }
        s.slot = (uint8_t)slot;
    }
    beacon_to_cont(); /* announce it */
    LOG_INF("slot %u, level %u", s.slot, s.level);
}

static int tdma_start(radio_handle_t *r, const akira_mesh_config_t *cfg)
{
    const akira_mesh_tdma_config_t *t = &cfg->tdma;
    int64_t rx_time;

    if (!r->ops || !r->ops->get_rx_time || r->ops->get_rx_time(r, &rx_time) != 0) {
        return -ENOTSUP;
    }
    k_mutex_lock(&s_lock, K_FOREVER);
    memset(&s, 0, sizeof(s));
    memset(s_neighbors, 0, sizeof(s_neighbors));
    s.radio = r;
    s.frame_air_ms = airtime_ms(MESH_MAC_PACKET_BUF_SIZE);
    s.beacon_air_ms = airtime_ms(TDMA_FRAME_LEN);
    memcpy(s.node_id, cfg->node_id, sizeof(s.node_id));
    s.tag = node_tag(cfg->node_id);
    s.host = t->role == AKIRA_MESH_TDMA_HOST;
    s.max_level = cfg->max_hops;
    s.slot = AKIRA_MESH_TDMA_SLOT_AUTO;
    s.fixed_slot = t->slot;
    s.cont_offset_ms = 0;

    int ret = 0;

    if (s.frame_air_ms == 0) {
        ret = -ENOTSUP;
    } else if (s.fixed_slot != AKIRA_MESH_TDMA_SLOT_AUTO && s.fixed_slot >= TDMA_MAX_SLOTS) {
        ret = -EINVAL;
    } else if (s.host) {
        s.p.slot_count = t->slot_count;
        s.p.slot_ms = t->slot_ms;
        if (!tdma_params_valid(&s.p, s.frame_air_ms, CONFIG_AKIRA_MESH_TDMA_GUARD_MS) ||
            (s.fixed_slot != AKIRA_MESH_TDMA_SLOT_AUTO && s.fixed_slot >= s.p.slot_count)) {
            ret = -EINVAL;
        } else {
            s.synced = true;
            s.slot = s.fixed_slot != AKIRA_MESH_TDMA_SLOT_AUTO ? s.fixed_slot : 0;
            s.origin_us = now_us();
        }
    }
    k_mutex_unlock(&s_lock);
    return ret;
}

static uint32_t gate_locked(void)
{
    int64_t now = now_us();

    if (!s.host && s.synced && is_stale(s.fresh_us, now)) {
        LOG_WRN("host lost, listening");
        s.synced = false;
        s.slot = AKIRA_MESH_TDMA_SLOT_AUTO;
    }
    if (!s.synced) {
        return TDMA_UNSYNCED_WAIT_MS;
    }
    if (s.slot == AKIRA_MESH_TDMA_SLOT_AUTO) {
        if (now < s.listen_until_us) {
            return DIV_ROUND_UP(s.listen_until_us - now, USEC_PER_MSEC);
        }
        pick_slot(now);
        if (s.slot == AKIRA_MESH_TDMA_SLOT_AUTO) {
            return TDMA_UNSYNCED_WAIT_MS;
        }
    }

    uint32_t cycle = tdma_cycle_ms(&s.p);
    uint32_t pos = (uint32_t)(((now - s.origin_us) % cycle_us() + cycle_us()) %
                              cycle_us() / USEC_PER_MSEC);
    uint32_t wait = UINT32_MAX;

    if (s.beacon_in_cont) {
        uint32_t start = s.p.slot_count * s.p.slot_ms + s.cont_offset_ms;
        uint32_t end = (s.p.slot_count + 1) * s.p.slot_ms -
                       s.beacon_air_ms - CONFIG_AKIRA_MESH_TDMA_GUARD_MS;

        if (pos >= start && pos <= end) {
            s.claim_is_cont = true;
            return 0;
        }
        wait = pos < start ? start - pos : cycle - pos + start;
    }

    uint32_t slot_wait = tdma_ms_until_slot(&s.p, pos, s.slot, s.frame_air_ms,
                                            CONFIG_AKIRA_MESH_TDMA_GUARD_MS);
    if (slot_wait == 0) {
        s.claim_is_cont = false;
        return 0;
    }
    return MIN(wait, slot_wait);
}

static uint32_t tdma_slot_wait_ms(void)
{
    k_mutex_lock(&s_lock, K_FOREVER);
    uint32_t wait = gate_locked();
    k_mutex_unlock(&s_lock);
    return wait;
}

static void build_beacon(uint8_t *buf, int64_t now)
{
    struct mesh_header h = {
        .version = MESH_PROTOCOL_VERSION,
        .msg_type = AKIRA_MESH_MSG_TDMA_BEACON,
        .ttl = 1,
    };
    struct tdma_beacon b = {
        .level = s.level,
        .host_seq = s.host ? (uint16_t)((now - s.origin_us) / cycle_us()) : s.host_seq,
        .offset_us = (uint32_t)((now - s.origin_us) % cycle_us()),
        .slot_count = s.p.slot_count,
        .slot_ms = s.p.slot_ms,
        .slot = s.slot,
    };
    uint16_t owners[TDMA_MAX_SLOTS];

    collect_owners(owners, false, now);
    claim_owner(owners, s.slot, s.tag);
    memcpy(b.owners, owners, sizeof(b.owners));
    memcpy(h.src_id, s.node_id, sizeof(h.src_id));
    memset(h.dest_id, UINT8_MAX, sizeof(h.dest_id));
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), &b, sizeof(b));
}

static bool tdma_own_frame(uint8_t *buf, size_t cap, size_t *len)
{
    bool send = false;

    if (cap < TDMA_FRAME_LEN) {
        return false;
    }
    k_mutex_lock(&s_lock, K_FOREVER);
    int64_t now = now_us();

    if (s.claim_is_cont) {
        send = true;
        s.beacon_in_cont = false;
    } else if (!s.beacon_in_cont &&
               now - s.beacon_us >= CONFIG_AKIRA_MESH_TDMA_BEACON_CYCLES * cycle_us() -
                                    (int64_t)s.p.slot_ms * USEC_PER_MSEC) {
        /* One in PROBE/BEACON beacons moves to the contention window. */
        if (sys_rand32_get() % CONFIG_AKIRA_MESH_TDMA_PROBE_CYCLES <
            CONFIG_AKIRA_MESH_TDMA_BEACON_CYCLES) {
            beacon_to_cont();
        } else {
            send = true;
        }
    }
    if (send) {
        build_beacon(buf, now);
        s.beacon_us = now;
        *len = TDMA_FRAME_LEN;
    }
    k_mutex_unlock(&s_lock);
    return send;
}

static struct tdma_neighbor *neighbor_entry(uint16_t tag)
{
    struct tdma_neighbor *oldest = &s_neighbors[0];

    ARRAY_FOR_EACH_PTR(s_neighbors, n) {
        if (n->tag == tag) {
            return n;
        }
        if (n->heard_us < oldest->heard_us) {
            oldest = n;
        }
    }
    memset(oldest, 0, sizeof(*oldest));
    return oldest;
}

static void take_time(const struct tdma_beacon *b, int64_t start_us, int64_t now)
{
    int64_t origin = start_us - b->offset_us;

    s.p.slot_count = b->slot_count;
    s.p.slot_ms = b->slot_ms;
    if (s.synced) {
        int64_t c = cycle_us();
        int64_t delta = ((origin - s.origin_us) % c + c + c / 2) % c - c / 2;
        int64_t move;

        if (!tdma_follow(delta, CONFIG_AKIRA_MESH_TDMA_GUARD_MS * USEC_PER_MSEC,
                         &s.phase_misses, &move)) {
            LOG_WRN("cycle moved %lld us, resyncing", delta);
            s.synced = false;
            s.slot = AKIRA_MESH_TDMA_SLOT_AUTO;
            s.beacon_in_cont = false;
            return;
        }
        s.origin_us += move;
    } else {
        s.origin_us = origin;
        s.phase_misses = 0;
    }
    s.level = MIN(b->level + 1, s.max_level);
    s.time_us = now;
}

static void beacon_rx_locked(const struct mesh_header *h, const struct tdma_beacon *b,
                             int64_t start_us)
{
    struct tdma_params p = { .slot_count = b->slot_count, .slot_ms = b->slot_ms };
    int64_t now = now_us();
    uint16_t tag = node_tag(h->src_id);

    if (!tdma_params_valid(&p, s.frame_air_ms, CONFIG_AKIRA_MESH_TDMA_GUARD_MS)) {
        return;
    }
    struct tdma_neighbor *n = neighbor_entry(tag);
    /* Advancing on one sender proves the host is still counting. */
    bool advanced = n->tag == tag && tdma_seq_newer(b->host_seq, n->host_seq);

    n->tag = tag;
    n->slot = b->slot;
    n->host_seq = b->host_seq;
    n->heard_us = now;
    memcpy(n->owners, b->owners, sizeof(n->owners));

    if (!s.host) {
        if (s.synced && (p.slot_count != s.p.slot_count || p.slot_ms != s.p.slot_ms)) {
            s.synced = false;
            s.slot = AKIRA_MESH_TDMA_SLOT_AUTO;
        }
        if (!s.synced) {
            if (!advanced) {
                return;
            }
            take_time(b, start_us, now);
            s.synced = true;
            s.host_seq = b->host_seq;
            s.fresh_us = now;
            /* Hear every neighbor's beacon before picking a slot. */
            s.listen_until_us = now + (CONFIG_AKIRA_MESH_TDMA_BEACON_CYCLES + 1) * cycle_us();
            LOG_INF("synced, level %u", s.level);
        } else {
            if (tdma_seq_newer(b->host_seq, s.host_seq)) {
                s.host_seq = b->host_seq;
                s.fresh_us = now;
            }
            if (b->level + 1 <= s.level ||
                now - s.time_us > CONFIG_AKIRA_MESH_TDMA_STALE_CYCLES * cycle_us() / 2) {
                take_time(b, start_us, now);
            }
        }
    }

    if (s.slot != AKIRA_MESH_TDMA_SLOT_AUTO) {
        uint16_t owners[TDMA_MAX_SLOTS];

        collect_owners(owners, true, now);
        if (tdma_must_repick(owners, s.slot, s.tag)) {
            LOG_WRN("slot %u also used by node %04x", s.slot, owners[s.slot]);
            s.conflicts++;
            s.slot = AKIRA_MESH_TDMA_SLOT_AUTO;
            s.beacon_in_cont = false;
        }
    }
}

static bool tdma_on_rx(const uint8_t *buf, size_t len, int64_t rx_time_us)
{
    struct mesh_header h;
    struct tdma_beacon b;

    if (len < sizeof(h)) {
        return false;
    }
    memcpy(&h, buf, sizeof(h));
    if (h.msg_type != AKIRA_MESH_MSG_TDMA_BEACON || h.version != MESH_PROTOCOL_VERSION) {
        return false;
    }
    if (len == TDMA_FRAME_LEN) {
        memcpy(&b, buf + sizeof(h), sizeof(b));
        k_mutex_lock(&s_lock, K_FOREVER);
        beacon_rx_locked(&h, &b, rx_time_us - mesh_mac_airtime_us(s.radio, len));
        k_mutex_unlock(&s_lock);
    }
    return true;
}

static bool tdma_ready(void)
{
    /* Without a slot nothing queued would ever go out. */
    return s.synced && s.slot != AKIRA_MESH_TDMA_SLOT_AUTO;
}

int mesh_mac_tdma_status(akira_mesh_tdma_status_t *out)
{
    k_mutex_lock(&s_lock, K_FOREVER);
    out->synced = s.synced;
    out->level = s.level;
    out->slot = s.slot;
    out->conflicts = s.conflicts;
    k_mutex_unlock(&s_lock);
    return 0;
}

/* A frame waits up to one cycle for its slot on every hop, there and back. */
static uint32_t tdma_ack_timeout_ms(uint32_t csma_ms, uint8_t hops)
{
    uint32_t round_trip_ms = 2U * hops * tdma_cycle_ms(&s.p);

    return MAX(round_trip_ms, csma_ms);
}

const mesh_mac_ops_t mesh_mac_tdma_ops = {
    .start = tdma_start,
    .on_rx = tdma_on_rx,
    .slot_wait_ms = tdma_slot_wait_ms,
    .own_frame = tdma_own_frame,
    .ready = tdma_ready,
    .ack_timeout_ms = tdma_ack_timeout_ms,
};
