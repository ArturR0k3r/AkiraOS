/*
 * Copyright (c) 2026 PenEngineering S.R.L
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file sx1262.h
 * @brief Semtech SX1262 LoRa transceiver driver interface
 */

#ifndef SX1262_H
#define SX1262_H

#include "connectivity/radio_interface.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Get the SX1262 radio handle */
radio_handle_t *sx1262_get_handle(void);

#ifdef __cplusplus
}
#endif

#endif /* SX1262_H */
