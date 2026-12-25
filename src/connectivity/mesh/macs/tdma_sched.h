#ifndef AKIRA_MESH_TDMA_SCHED_H
#define AKIRA_MESH_TDMA_SCHED_H

/* TDMA slot arithmetic, free of Zephyr so it can be tested on the host.
 * A cycle is slot_count slots followed by a contention window one slot long. */

#include <stdbool.h>
#include <stdint.h>

#define TDMA_MAX_SLOTS 32
/* Narrowest contention-window opening a beacon can be aimed at. */
#define TDMA_CONT_MIN_WINDOW_MS 30
/* How far one beacon may move the cycle start later: covers crystal drift. */
#define TDMA_DRIFT_STEP_US      1000
/* Beacons in a row outside the limit before the cycle counts as lost. */
#define TDMA_PHASE_MISS_LIMIT   2

struct tdma_params {
    uint8_t  slot_count;
    uint16_t slot_ms;
};

/* slot_count in range and a frame of airtime_ms plus the guard fits a slot. */
bool tdma_params_valid(const struct tdma_params *p, uint32_t airtime_ms, uint32_t guard_ms);

/* Where a contention beacon may start, picked from rnd, within room_ms. */
/* delta_us: how far a beacon says the cycle start is from ours. Sets how far to
 * move it; false once it has been beyond limit_us too often to still be synced. */
bool tdma_follow(int64_t delta_us, int64_t limit_us, uint8_t *misses, int64_t *move_us);

uint32_t tdma_cont_offset_ms(uint32_t room_ms, uint32_t rnd);

uint32_t tdma_cycle_ms(const struct tdma_params *p);

/* ms from cycle position pos_ms until a frame of airtime_ms may start in slot;
 * 0 while it still ends guard_ms before the slot does. */
uint32_t tdma_ms_until_slot(const struct tdma_params *p, uint32_t pos_ms, uint8_t slot,
                            uint32_t airtime_ms, uint32_t guard_ms);

/* owners[i] is the tag of the node using slot i, 0 = free. */
int tdma_pick_slot(const uint16_t owners[TDMA_MAX_SLOTS], uint8_t slot_count, uint32_t rnd);

/* True when a lower tag holds my slot: the higher of the two moves. */
bool tdma_must_repick(const uint16_t owners[TDMA_MAX_SLOTS], uint8_t my_slot, uint16_t my_tag);

/* Serial-number compare, so a wrapped sequence still counts as newer. */
bool tdma_seq_newer(uint16_t a, uint16_t b);

#endif /* AKIRA_MESH_TDMA_SCHED_H */
