/**
 * @file tdma_sched.c
 * @brief AkiraMesh TDMA slot arithmetic
 *
 * @copyright Copyright (c) 2026 PenEngineering S.R.L
 */

#include "tdma_sched.h"

bool tdma_params_valid(const struct tdma_params *p, uint32_t airtime_ms, uint32_t guard_ms)
{
    return p->slot_count >= 1 && p->slot_count <= TDMA_MAX_SLOTS &&
           airtime_ms + guard_ms <= p->slot_ms;
}

uint32_t tdma_cycle_ms(const struct tdma_params *p)
{
    return ((uint32_t)p->slot_count + 1) * p->slot_ms;
}

uint32_t tdma_ms_until_slot(const struct tdma_params *p, uint32_t pos_ms, uint8_t slot,
                            uint32_t airtime_ms, uint32_t guard_ms)
{
    uint32_t cycle = tdma_cycle_ms(p);
    uint32_t start = (uint32_t)slot * p->slot_ms;
    uint32_t into = (pos_ms % cycle + cycle - start) % cycle; /* since the slot began */

    if (into + airtime_ms + guard_ms <= p->slot_ms) {
        return 0;
    }
    return cycle - into;
}

int tdma_pick_slot(const uint16_t owners[TDMA_MAX_SLOTS], uint8_t slot_count, uint32_t rnd)
{
    uint8_t free_slots[TDMA_MAX_SLOTS];
    uint32_t n = 0;

    for (uint8_t i = 0; i < slot_count && i < TDMA_MAX_SLOTS; i++) {
        if (owners[i] == 0) {
            free_slots[n++] = i;
        }
    }
    return n ? free_slots[rnd % n] : -1;
}

bool tdma_must_repick(const uint16_t owners[TDMA_MAX_SLOTS], uint8_t my_slot, uint16_t my_tag)
{
    return my_slot < TDMA_MAX_SLOTS && owners[my_slot] != 0 && owners[my_slot] < my_tag;
}

bool tdma_seq_newer(uint16_t a, uint16_t b)
{
    return (int16_t)(a - b) > 0;
}

uint32_t tdma_cont_offset_ms(uint32_t room_ms, uint32_t rnd)
{
    if (room_ms < TDMA_CONT_MIN_WINDOW_MS) {
        return 0;
    }
    return rnd % (room_ms - TDMA_CONT_MIN_WINDOW_MS + 1);
}
