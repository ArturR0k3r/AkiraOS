/*
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AKIRA_RF_SHARED_RESET_H
#define AKIRA_RF_SHARED_RESET_H

#include <stdbool.h>

/**
 * RF_RST is shared between LR2021 and CC1121: only the first caller since boot
 * gets true and may pulse it, so a later driver does not reset a configured one.
 */
bool rf_claim_shared_reset(void);

#endif /* AKIRA_RF_SHARED_RESET_H */
