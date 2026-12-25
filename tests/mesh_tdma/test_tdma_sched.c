/* Host test, not a twister suite:
 * cc -Wall -Werror -Isrc/connectivity/mesh/macs tests/mesh_tdma/test_tdma_sched.c \
 *    src/connectivity/mesh/macs/tdma_sched.c -o /tmp/t && /tmp/t
 */
#include <assert.h>
#include "tdma_sched.h"

int main(void)
{
    struct tdma_params p = {16, 120};

    assert(tdma_cycle_ms(&p) == 2040);
    assert(tdma_ms_until_slot(&p, 0, 0, 100, 10) == 0);
    assert(tdma_ms_until_slot(&p, 11, 0, 100, 10) == 2029); /* too late for this slot */
    assert(tdma_ms_until_slot(&p, 0, 3, 100, 10) == 360);
    assert(tdma_ms_until_slot(&p, 10, 0, 100, 10) == 0);   /* exact fit */

    uint16_t o[TDMA_MAX_SLOTS] = {5, 0, 7};
    assert(tdma_pick_slot(o, 3, 0) == 1);
    uint16_t full[TDMA_MAX_SLOTS] = {5, 6};
    assert(tdma_pick_slot(full, 2, 0) == -1);
    assert(tdma_must_repick(o, 0, 9));
    assert(!tdma_must_repick(o, 0, 3));
    assert(!tdma_must_repick(o, 1, 9));
    assert(tdma_seq_newer(1, 65535));
    assert(!tdma_seq_newer(5, 5));

    struct tdma_params none = {0, 120}, many = {33, 120}, shrt = {16, 105};
    assert(tdma_params_valid(&p, 100, 10));
    assert(!tdma_params_valid(&none, 100, 10));
    assert(!tdma_params_valid(&many, 100, 10));
    assert(!tdma_params_valid(&shrt, 100, 10));

    /* Every offset leaves the contention window at least its minimum width. */
    for (uint32_t rnd = 0; rnd < 500; rnd++) {
        assert(tdma_cont_offset_ms(169, rnd) <= 169 - TDMA_CONT_MIN_WINDOW_MS);
    }
    assert(tdma_cont_offset_ms(169, 169 - TDMA_CONT_MIN_WINDOW_MS) == 169 - TDMA_CONT_MIN_WINDOW_MS);
    assert(tdma_cont_offset_ms(TDMA_CONT_MIN_WINDOW_MS - 1, 7) == 0);

    /* Cycle phase: small errors are followed, a lasting large one drops sync. */
    uint8_t misses = 0;
    int64_t move;
    assert(tdma_follow(-80000, 90000, &misses, &move) && move == -80000); /* earlier: at once */
    assert(tdma_follow(80000, 90000, &misses, &move) && move == TDMA_DRIFT_STEP_US);
    assert(tdma_follow(-900000, 90000, &misses, &move) && move == 0);     /* one bad stamp */
    assert(tdma_follow(0, 90000, &misses, &move) && misses == 0);
    assert(tdma_follow(1200000, 90000, &misses, &move));
    assert(!tdma_follow(1200000, 90000, &misses, &move));                  /* host restarted */
    return 0;
}
