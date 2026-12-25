/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/wifi_mgmt.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Whether a disconnect takes the address away, as losing a DHCP lease does. */
extern bool fake_station_drops_address;
/** Connect requests received. */
extern int fake_station_connects;
/** What the driver reports for the current access point. */
extern int8_t fake_station_rssi;
/** Refuse to associate with this result, unless its status is zero. */
extern struct wifi_status fake_station_refusal;
/** Associate, but never get an address. */
extern bool fake_station_associates_only;

/** Drop the link with a `wifi_disconn_reason`, as when the access point goes away. */
void fake_station_lose_link(int reason);

#ifdef __cplusplus
}
#endif
