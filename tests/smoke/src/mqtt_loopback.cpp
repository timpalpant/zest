/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "loopback.hpp"

#include <zest/mqtt_client.hpp>
#include <zest/poller.hpp>

#include <zephyr/ztest.h>

#include <chrono>

namespace
{

using namespace std::chrono_literals;

ZTEST_SUITE(zest_mqtt, nullptr, nullptr, nullptr, nullptr, nullptr);

loopback::Server silent_broker;

/* A broker that accepts TCP and never answers must not cost a socket per try. */
ZTEST(zest_mqtt, test_disconnect_before_connack_releases_the_socket)
{
	static std::atomic<int> closed{0};
	zest::MqttClient<> client;
	silent_broker.start(18831, [](int socket, int) noexcept {
		loopback::drain(socket);
		++closed;
	});
	/* More attempts than there are contexts or descriptors. */
	constexpr int attempts = 24;
	for (int i = 0; i < attempts; ++i) {
		zassert_true(
			client.configure(loopback::address(18831), {.client_id = "t"}).has_value());
		const auto connected = client.connect();
		zassert_true(connected.has_value(), "attempt %d: %d", i,
			     connected ? 0 : connected.error().value());
		zassert_true(client.poll_fd() >= 0);
		zassert_true(client.disconnect().has_value());
		zassert_equal(client.poll_fd(), -1);
		zest::sleep_for(50ms);
	}
	zassert_equal(closed.load(), attempts);
}

/* Reconfiguring a live client must close what it had open. */
ZTEST(zest_mqtt, test_configure_releases_an_open_connection)
{
	static loopback::Server broker;
	static std::atomic<int> closed{0};
	broker.start(18832, [](int socket, int) noexcept {
		loopback::drain(socket);
		++closed;
	});
	zest::MqttClient<> local;
	zassert_true(local.configure(loopback::address(18832), {.client_id = "t"}).has_value());
	zassert_true(local.connect().has_value());
	zassert_true(local.configure(loopback::address(18832), {.client_id = "t"}).has_value());
	zest::sleep_for(100ms);
	zassert_equal(closed.load(), 1);
}

ZTEST(zest_mqtt, test_no_descriptor_before_connecting)
{
	zest::MqttClient<> local;
	zassert_equal(local.poll_fd(), -1);
	zassert_true(local.configure(loopback::address(1), {.client_id = "t"}).has_value());
	zassert_equal(local.poll_fd(), -1);
}

/* With keepalive off there is no deadline: a poller must block, not spin. */
ZTEST(zest_mqtt, test_disabled_keepalive_waits_forever)
{
	zest::MqttClient<> local;
	zassert_true(local.configure(loopback::address(1), {.client_id = "t", .keepalive = 0s})
			     .has_value());
	zassert_equal(local.keepalive_time_left(), std::chrono::milliseconds::max());
}

} /* namespace */
