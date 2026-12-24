/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Whether a disconnect takes the address away, as losing a DHCP lease does. */
extern bool fake_station_drops_address;
/** Connect requests received. */
extern int fake_station_connects;
/** What the driver reports for the current access point. */
extern int8_t fake_station_rssi;

#ifdef __cplusplus
}
#endif
