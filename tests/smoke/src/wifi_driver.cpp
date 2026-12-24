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
#include <zest/wifi_manager.hpp>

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

} /* namespace */
