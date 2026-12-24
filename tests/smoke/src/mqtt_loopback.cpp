/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "loopback.hpp"

#include <zest/mqtt_client.hpp>
#include <zest/mqtt_session.hpp>
#include <zest/poller.hpp>

#include <zephyr/ztest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>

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

/* ----------------------------------------------------- a broker that talks --- */

constexpr std::string_view kAccepted{"\x20\x02\x00\x00", 4};

/** One MQTT packet, its length byte included. Only for packets under 128 bytes. */
struct Packet {
	std::array<char, 130> bytes{};
	std::size_t size{};

	[[nodiscard]] int type() const noexcept
	{
		return size == 0U ? 0 : (static_cast<unsigned char>(bytes[0]) >> 4);
	}
	[[nodiscard]] std::string_view view() const noexcept
	{
		return {bytes.data(), size};
	}
};

enum : int {
	kConnect = 1,
	kPublish = 3,
	kPuback = 4,
	kSubscribe = 8,
	kPing = 12,
	kLeave = 14
};

/** Read one packet; `type()` is zero once the peer is gone. */
Packet read_packet(int socket) noexcept
{
	Packet packet{};
	std::size_t wanted = 2U;
	while (packet.size < wanted) {
		const auto got = zsock_recv(socket, packet.bytes.data() + packet.size,
					    wanted - packet.size, 0);
		if (got <= 0) {
			return {};
		}
		packet.size += static_cast<std::size_t>(got);
		if (packet.size == 2U) {
			wanted += static_cast<std::size_t>(packet.bytes[1]);
		}
	}
	return packet;
}

ZTEST(zest_mqtt, test_connect_waits_for_the_broker_to_accept)
{
	static loopback::Server broker;
	static Packet connect;
	static Packet farewell;
	broker.start(18833, [](int socket, int) noexcept {
		connect = read_packet(socket);
		zest::sleep_for(50ms);
		loopback::send(socket, kAccepted);
		farewell = read_packet(socket);
	});
	zest::MqttClient<> client;
	{
		/* The options need not outlive configure(). */
		char topic[] = "dev/status";
		char payload[] = "offline";
		zassert_true(client.configure(loopback::address(18833),
					      {.client_id = "t",
					       .will = {.topic = topic,
							.payload = payload,
							.qos = MQTT_QOS_1_AT_LEAST_ONCE,
							.retain = true}})
				     .has_value());
		std::fill(std::begin(topic), std::end(topic), 'x');
		std::fill(std::begin(payload), std::end(payload), 'x');
	}
	zassert_false(client.connected());
	zassert_true(client.connect(1s).has_value());
	zassert_true(client.connected());
	zassert_equal(client.connect_code().value_or(-1), 0);
	zassert_equal(connect.type(), kConnect);
	/* Flags: will, will QoS 1, will retained, clean session. */
	zassert_equal(static_cast<unsigned char>(connect.bytes[9]), 0x2e);
	zassert_true(
		connect.view().ends_with(std::string_view{"\0\012dev/status\0\007offline", 21}));
	zassert_true(client.disconnect().has_value());
	zassert_false(client.connected());
	zest::sleep_for(50ms);
	zassert_equal(farewell.type(), kLeave);
}

ZTEST(zest_mqtt, test_connect_reports_refusal_and_silence)
{
	static loopback::Server broker;
	static std::atomic<int> closed{0};
	broker.start(18834, [](int socket, int index) noexcept {
		(void)read_packet(socket);
		if (index == 0) {
			loopback::send(socket, {"\x20\x02\x00\x05", 4}); /* not authorized */
		}
		loopback::drain(socket);
		++closed;
	});
	zest::MqttClient<> client;
	zassert_true(client.configure(loopback::address(18834), {.client_id = "t"}).has_value());
	const auto refused = client.connect(1s);
	zassert_false(refused.has_value());
	zassert_equal(refused.error().value(), -EACCES);
	zassert_equal(client.connect_code().value_or(-1), 5);
	zassert_equal(client.poll_fd(), -1);

	const auto start = zest::uptime();
	const auto silent = client.connect(300ms);
	zassert_false(silent.has_value());
	zassert_equal(silent.error().value(), -ETIMEDOUT);
	zassert_false(client.connect_code().has_value());
	zassert_equal(client.poll_fd(), -1);
	zassert_within((zest::uptime() - start).count(), 300, 100);
	zest::sleep_for(50ms);
	zassert_equal(closed.load(), 2);
}

ZTEST(zest_mqtt, test_oversized_will_is_refused)
{
	zest::MqttClient<128, 128, 32, 1, 8> client;
	zassert_true(
		client.configure(loopback::address(1),
				 {.client_id = "t", .will = {.topic = "abcd", .payload = "efgh"}})
			.has_value());
	zassert_false(
		client.configure(loopback::address(1),
				 {.client_id = "t", .will = {.topic = "abcd", .payload = "efghi"}})
			.has_value());
	zassert_false(
		client.configure(loopback::address(1), {.client_id = "t", .will = {.payload = "x"}})
			.has_value());
}

/* A peer that vanishes without closing is found out by the unanswered ping. */
ZTEST(zest_mqtt, test_unanswered_ping_ends_the_connection)
{
	static loopback::Server broker;
	broker.start(18835, [](int socket, int) noexcept {
		(void)read_packet(socket);
		loopback::send(socket, kAccepted);
		loopback::drain(socket);
	});
	zest::MqttClient<> client;
	zassert_true(client.configure(loopback::address(18835), {.client_id = "t", .keepalive = 1s})
			     .has_value());
	const auto connected = client.connect(1s);
	zassert_true(connected.has_value(), "%d", connected ? 0 : connected.error().value());
	const auto lost = client.service_until([]() noexcept { return false; }, 5s);
	zassert_false(lost.has_value());
	zassert_equal(lost.error().value(), -ETIMEDOUT);
	zassert_false(client.connected());
}

ZTEST(zest_mqtt, test_answered_pings_keep_the_connection)
{
	static loopback::Server broker;
	static std::atomic<int> pings{0};
	broker.start(18836, [](int socket, int) noexcept {
		(void)read_packet(socket);
		loopback::send(socket, kAccepted);
		while (read_packet(socket).type() == kPing) {
			++pings;
			loopback::send(socket, {"\xd0\x00", 2});
		}
	});
	zest::MqttClient<> client;
	zassert_true(client.configure(loopback::address(18836), {.client_id = "t", .keepalive = 1s})
			     .has_value());
	zassert_true(client.connect(1s).has_value());
	const auto waited = client.service_until([]() noexcept { return false; }, 3500ms);
	zassert_true(client.connected());
	zassert_equal(waited.error().value(), -ETIMEDOUT);
	zassert_equal(pings.load(), 3);
}

/* ---------------------------------------------------------------- sessions --- */

using Session = zest::MqttSession<zest::MqttClient<128, 256>, 8>;

template <typename Done> bool step_until(Session &session, Done done, int &errors) noexcept
{
	for (const auto start = zest::uptime(); zest::uptime() - start < 5s;) {
		if (done()) {
			return true;
		}
		if (!session.step(50ms)) {
			++errors;
		}
	}
	return false;
}

ZTEST(zest_mqtt, test_session_delivers_messages_and_acknowledges)
{
	static loopback::Server broker;
	static std::atomic<int> acknowledged{0};
	broker.start(18837, [](int socket, int) noexcept {
		(void)read_packet(socket);
		loopback::send(socket, kAccepted);
		if (read_packet(socket).type() != kSubscribe) {
			return;
		}
		/* Retained QoS 0; QoS 1, id 7, too long and in two pieces; empty. */
		loopback::send(socket, {"\x31\x05\x00\x01"
					"a"
					"on",
					7});
		loopback::send(socket, {"\x32\x0f\x00\x01"
					"b"
					"\x00\x07"
					"0123",
					11});
		zest::sleep_for(100ms);
		loopback::send(socket, "456789");
		loopback::send(socket, {"\x30\x03\x00\x01"
					"c",
					5});
		const Packet ack = read_packet(socket);
		if (ack.type() == kPuback && ack.bytes[3] == 7) {
			++acknowledged;
		}
		loopback::drain(socket);
	});
	static int received;
	static bool as_expected;
	received = 0;
	as_expected = true;
	Session session;
	zassert_true(session.configure(
				    {.host = "127.0.0.1",
				     .port = 18837,
				     .connection = {.client_id = "t"}},
				    [](auto &client) noexcept -> zest::Result<> {
					    return client.subscribe("#");
				    },
				    [](const zest::MqttMessage &m) noexcept {
					    switch (received++) {
					    case 0:
						    as_expected &= m.topic == "a" && m.retained &&
								   m.payload.text() == "on" &&
								   !m.payload.truncated;
						    break;
					    case 1:
						    as_expected &= m.topic == "b" && !m.retained &&
								   m.payload.text() == "01234567" &&
								   m.payload.truncated;
						    break;
					    default:
						    as_expected &= m.topic == "c" &&
								   m.payload.text().empty() &&
								   !m.payload.truncated;
						    break;
					    }
				    })
			     .has_value());
	int errors = 0;
	zassert_true(
		step_until(session, [] { return received == 3 && acknowledged == 1; }, errors));
	zassert_equal(errors, 0);
	zassert_true(as_expected);
	zassert_true(session.connected());
}

ZTEST(zest_mqtt, test_session_reconnects_and_stops)
{
	static loopback::Server broker;
	static std::atomic<int> farewells{0};
	broker.start(18838, [](int socket, int index) noexcept {
		(void)read_packet(socket);
		if (index == 0) {
			return; /* closes unanswered */
		}
		loopback::send(socket, kAccepted);
		if (index == 1) {
			zest::sleep_for(50ms);
			return; /* accepts, then drops the connection */
		}
		while (const int type = read_packet(socket).type()) {
			farewells += type == kLeave ? 1 : 0;
		}
	});
	static int announced;
	announced = 0;
	Session session;
	zassert_false(session.restart().has_value());
	zassert_equal(session.step(1ms).value(), zest::MqttSessionState::waiting);
	zassert_true(session.configure(
				    {.host = "127.0.0.1",
				     .port = 18838,
				     .connection = {.client_id = "t"},
				     .backoff = {.initial_delay = 100ms, .maximum_delay = 1s}},
				    [](auto &) noexcept -> zest::Result<> {
					    /* The third connection's setup fails. */
					    return ++announced == 2
							   ? zest::Result<>{zest::fail(
								     zest::errors::no_memory)}
							   : zest::Result<>{};
				    },
				    [](const zest::MqttMessage &) noexcept {})
			     .has_value());
	int errors = 0;
	zassert_true(
		step_until(session, [&] { return announced == 3 && session.connected(); }, errors));
	/* Closed unanswered, dropped, setup failed: each reported once. */
	zassert_equal(errors, 3, "%d", errors);
	zassert_equal(broker.accepted(), 4);

	session.stop();
	zassert_false(session.connected());
	zassert_equal(session.step(100ms).value(), zest::MqttSessionState::waiting);
	zassert_equal(farewells.load(), 1);
	zassert_true(session.restart().has_value());
	zassert_equal(session.step(100ms).value(), zest::MqttSessionState::connected);
}

} /* namespace */
