/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "rf_shared_reset.h"
#include <zephyr/sys/atomic.h>

bool rf_claim_shared_reset(void)
{
    static atomic_t claimed;

    return atomic_cas(&claimed, 0, 1);
}
