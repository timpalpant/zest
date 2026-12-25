/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/*
 * A Wi-Fi station with no radio. In C because Zephyr's device macros do not
 * compile as C++.
 */

#include "fake_station.h"

#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/version.h>

bool fake_station_drops_address = true;
int fake_station_connects;
int8_t fake_station_rssi = -61;
struct wifi_status fake_station_refusal;
bool fake_station_associates_only;

static struct net_if *station;
static uint8_t mac[6] = {0x00, 0x00, 0x5e, 0x00, 0x53, 0x01};
static const struct net_in_addr address = {{{192, 0, 2, 2}}};

static void associated(struct k_work *work)
{
	struct net_in_addr copy = address;

	if (fake_station_refusal.status != 0) {
		wifi_mgmt_raise_connect_result_status_event(station, &fake_station_refusal);
		return;
	}
	if (fake_station_associates_only) {
		net_if_dormant_off(station);
		return;
	}
	(void)net_if_ipv4_addr_add(station, &copy, NET_ADDR_MANUAL, 0);
	wifi_mgmt_raise_connect_result_event(station, WIFI_STATUS_CONN_SUCCESS);
}
static K_WORK_DELAYABLE_DEFINE(associated_work, associated);

static void left(struct k_work *work)
{
	if (fake_station_drops_address) {
		(void)net_if_ipv4_addr_rm(station, &address);
	}
	wifi_mgmt_raise_disconnect_result_event(station, 0);
}
static K_WORK_DELAYABLE_DEFINE(left_work, left);

void fake_station_lose_link(int reason)
{
	(void)net_if_ipv4_addr_rm(station, &address);
	net_if_dormant_on(station);
	wifi_mgmt_raise_disconnect_result_event(station, reason);
}

static int connect(const struct device *dev, struct net_if *iface,
		   struct wifi_connect_req_params *params)
{
	fake_station_connects++;
	(void)k_work_reschedule(&associated_work, K_MSEC(500));
	return 0;
}

static int disconnect(const struct device *dev, struct net_if *iface)
{
	(void)k_work_reschedule(&left_work, K_MSEC(500));
	return 0;
}

static int iface_status(const struct device *dev, struct net_if *iface,
			struct wifi_iface_status *status)
{
	status->state = WIFI_STATE_COMPLETED;
	status->rssi = fake_station_rssi;
	status->channel = 6;
	return 0;
}

static const struct wifi_mgmt_ops ops = {
	.connect = connect,
	.disconnect = disconnect,
	.iface_status = iface_status,
};

static void init(struct net_if *iface)
{
	station = iface;
	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
	net_eth_set_if_type_wifi(iface);
	ethernet_init(iface);
}

static int send(const struct device *dev, struct net_pkt *pkt)
{
	return 0;
}

/* Zephyr after 4.5 checks that interface drivers are declared this way. */
#if ZEPHYR_VERSION_CODE > ZEPHYR_VERSION(4, 5, 0)
static DEVICE_API(wifi_native, api) = {
#else
static const struct net_wifi_mgmt_offload api = {
#endif
	.wifi_iface = {.iface_api.init = init, .send = send},
	.wifi_mgmt_api = &ops,
};

ETH_NET_DEVICE_INIT(fake_station, "fake_station", NULL, NULL, NULL, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &api, NET_ETH_MTU);
