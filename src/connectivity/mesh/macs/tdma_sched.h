#ifndef AKIRA_MESH_TDMA_SCHED_H
#define AKIRA_MESH_TDMA_SCHED_H

/* TDMA slot arithmetic, free of Zephyr so it can be tested on the host.
 * A cycle is slot_count slots followed by a contention window one slot long. */

#include <stdbool.h>
#include <stdint.h>

#define TDMA_MAX_SLOTS 32
/* Narrowest contention-window opening a beacon can be aimed at. */
#define TDMA_CONT_MIN_WINDOW_MS 30

struct tdma_params {
    uint8_t  slot_count;
    uint16_t slot_ms;
};

/* slot_count in range and a frame of airtime_ms plus the guard fits a slot. */
bool tdma_params_valid(const struct tdma_params *p, uint32_t airtime_ms, uint32_t guard_ms);

/* Where a contention beacon may start, picked from rnd, within room_ms. */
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
