/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/*
 * WifiManager against a fake station driver that answers late, the way real
 * ones do: requests return at once and the result arrives as an event.
 */

#include "fake_station.h"

#include <zest/kernel.hpp>
#include <zest/link_recovery.hpp>
#include <zest/wifi_manager.hpp>

#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/ztest.h>

#include <chrono>

namespace
{

using namespace std::chrono_literals;

ZTEST_SUITE(zest_wifi, nullptr, nullptr, nullptr, nullptr, nullptr);

constexpr zest::WifiManager::Credentials kNetwork{.ssid = "net", .password = "password"};

ZTEST(zest_wifi, test_disconnect_waits_for_the_driver)
{
	fake_station_drops_address = true;
	zest::WifiManager wifi;
	zassert_true(wifi.owns_interface());
	zassert_equal(wifi.signal().error(), zest::errors::not_connected);
	zassert_true(wifi.connect(kNetwork, 10s).has_value());

	const auto signal = wifi.signal();
	zassert_true(signal.has_value());
	zassert_equal(signal->rssi, fake_station_rssi);
	zassert_equal(signal->channel, 6);
	const auto status = wifi.status();
	zassert_equal(status.rssi, fake_station_rssi);
	zassert_true(status.address_view() == "192.0.2.2");

	const auto started = zest::uptime();
	zassert_true(wifi.disconnect(5s).has_value());
	zassert_true(zest::uptime() - started >= 450ms);
	zassert_equal(wifi.status().rssi, 0);
	zassert_equal(wifi.state(), zest::WifiManager::State::disconnected);

	/* A driver that never answers is a timeout, not a success. */
	zassert_true(wifi.connect(kNetwork, 10s).has_value());
	zassert_equal(wifi.disconnect(100ms).error(), zest::errors::timed_out);
	zest::sleep_for(1s);
	zassert_equal(wifi.state(), zest::WifiManager::State::disconnected);
}

/* An address left over from the last network does not make this one connected. */
ZTEST(zest_wifi, test_connect_does_not_trust_a_leftover_address)
{
	fake_station_drops_address = false;
	zest::WifiManager wifi;
	zassert_true(wifi.connect(kNetwork, 10s).has_value());
	zassert_true(wifi.disconnect(5s).has_value());

	const auto started = zest::uptime();
	const int before = fake_station_connects;
	zassert_true(wifi.connect(kNetwork, 10s).has_value());
	zassert_true(zest::uptime() - started >= 450ms);
	zassert_equal(fake_station_connects, before + 1);

	fake_station_drops_address = true;
	zassert_true(wifi.disconnect(5s).has_value());
}

/* What an outage report needs to know: why the link went, and why it stays gone. */
ZTEST(zest_wifi, test_failures_are_kept_until_connected)
{
	using enum zest::WifiFailureStage;
	fake_station_drops_address = true;
	zest::WifiManager wifi;
	zassert_true(wifi.connect(kNetwork, 10s).has_value());
	zassert_equal(wifi.failures().lost.stage, none);
	zassert_equal(wifi.failures().refused.stage, none);

	fake_station_lose_link(WIFI_REASON_DISCONN_INACTIVITY);
	zest::sleep_for(100ms);
	zassert_false(wifi.connected());
	zassert_equal(wifi.failures().lost.stage, link_lost);
	zassert_equal(wifi.failures().lost.status, WIFI_REASON_DISCONN_INACTIVITY);

	fake_station_refusal = {
		.conn_status = WIFI_STATUS_CONN_WRONG_PASSWORD,
		.status_code = 17,
		.reason_code = 15,
	};
	zassert_false(wifi.connect(kNetwork, 3s).has_value());
	const zest::WifiFailures refused = wifi.failures();
	zassert_equal(refused.lost.stage, link_lost);
	zassert_equal(refused.refused.stage, association);
	zassert_equal(refused.refused.status, WIFI_STATUS_CONN_WRONG_PASSWORD);
	zassert_equal(refused.refused.status_code, 17);
	zassert_equal(refused.refused.reason_code, 15);
	fake_station_refusal = {};

	/* Associated, but the network hands out no address. */
	fake_station_associates_only = true;
	net_if_dormant_on(net_if_get_default());
	zassert_equal(wifi.connect(kNetwork, 3s).error(), zest::errors::timed_out);
	zassert_equal(wifi.failures().refused.stage, address);
	fake_station_associates_only = false;

	/* No answer at all. */
	net_if_dormant_on(net_if_get_default());
	zassert_equal(wifi.connect(kNetwork, 100ms).error(), zest::errors::timed_out);
	zassert_equal(wifi.failures().refused.stage, association);
	zassert_equal(wifi.failures().refused.status, WIFI_STATUS_CONN_TIMEOUT);
	zest::sleep_for(1s);

	net_if_dormant_off(net_if_get_default());
	zassert_true(wifi.connect(kNetwork, 10s).has_value());
	zassert_equal(wifi.failures().lost.stage, none);
	zassert_equal(wifi.failures().refused.stage, none);

	/* Leaving on purpose is not a failure. */
	zassert_true(wifi.disconnect(5s).has_value());
	zassert_equal(wifi.failures().lost.stage, none);
}

/* The link looks associated and carries nothing: rejoining is the first repair, a restart
 * the second. */
ZTEST(zest_wifi, test_dead_link_is_rejoined_then_restarted)
{
	fake_station_drops_address = true;
	zest::RetainedStorage<zest::LinkOutage> storage{};
	zest::LinkRecovery recovery{storage, {.rejoin_after = 5s, .restart_after = 12s}};
	zest::WifiManager wifi;
	unsigned rejoins = 0U;
	auto step = zest::LinkStep::none;

	const auto deadline = zest::uptime() + 60s;
	while (step != zest::LinkStep::restart && zest::uptime() < deadline) {
		if (!wifi.connected()) {
			zassert_true(wifi.connect(kNetwork, 10s).has_value());
		}
		zest::sleep_for(500ms); /* the broker does not answer */
		step = recovery.poll(zest::uptime(), wifi.connected(), wifi.failures());
		if (step == zest::LinkStep::rejoin) {
			++rejoins;
			zassert_true(wifi.disconnect(5s).has_value());
			zassert_false(wifi.connected());
		}
	}
	zassert_equal(step, zest::LinkStep::restart);
	zassert_equal(rejoins, 2U);

	/* The restarted device, with the network back. */
	zest::LinkRecovery restarted{storage, {.rejoin_after = 5s, .restart_after = 12s}};
	const auto outage = restarted.working(zest::uptime());
	zassert_true(outage.has_value());
	zassert_equal(outage->restarts, 1U);
	zassert_equal(outage->rejoins, 2U);
	zassert_equal(outage->associated, 1U);
	zassert_true(wifi.disconnect(5s).has_value());
}

} /* namespace */
