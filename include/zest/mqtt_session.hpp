/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>
#include <zest/function.hpp>
#include <zest/kernel.hpp>
#include <zest/mqtt_client.hpp>
#include <zest/network.hpp>
#include <zest/retry.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace zest
{

/**
 * How an `MqttSession` reaches its broker.
 *
 * Every view is read again on each connection attempt, so what it points at must
 * outlive the session or the next `configure()`.
 */
struct MqttSessionOptions {
	/** A name or a numeric address, resolved again on each attempt. */
	std::string_view host;
	std::uint16_t port{1883U};
	MqttConnectionOptions connection{};
	/** Delay between attempts. `maximum_attempts` is ignored: a session never gives up. */
	RetryConfig backoff{
		.maximum_attempts = 0U,
		.initial_delay = std::chrono::seconds{1},
		.maximum_delay = std::chrono::seconds{60},
		.multiplier_percent = 200U,
		.jitter_percent = 20U,
	};
	/** How long the broker may take to accept a connection. */
	std::chrono::milliseconds reply_timeout{std::chrono::seconds{5}};
	int family{AF_INET};
#if defined(CONFIG_MQTT_LIB_TLS)
	/** Credentials to connect over TLS with, verified against `host`; empty for plain TCP. */
	std::span<const sec_tag_t> security_tags{};
#endif
};

/** One message from the broker. Valid during the handler call only. */
struct MqttMessage {
	std::string_view topic;
	/** As much as fit the session's payload buffer. */
	MqttPayload payload;
	/** Stored by the broker and sent because of the subscription, not published just now. */
	bool retained{};
};

enum class MqttSessionState {
	/** Between attempts, or not configured. */
	waiting,
	connected,
};

/**
 * An MQTT connection that is kept up: it resolves the broker, connects, services
 * the connection, and reconnects with backoff.
 *
 * It is a step function rather than a thread, so the loop that owns it can also
 * watch Wi-Fi, a watchdog and its own deadlines:
 *
 * ```cpp
 * zest::MqttSession<> mqtt;
 * ZEST_TRY(mqtt.configure(
 *         {.host = "broker.local",
 *          .connection = {.client_id = id,
 *                         .will = {.topic = status, .payload = "offline", .retain = true}}},
 *         [](auto &client) noexcept -> zest::Result<> {
 *                 ZEST_TRY(client.publish(status, "online", MQTT_QOS_0_AT_MOST_ONCE, true));
 *                 return client.subscribe(commands);
 *         },
 *         [](const zest::MqttMessage &message) noexcept { handle(message); }));
 * for (;;) {
 *         const auto state = mqtt.step(1s);
 *         if (!state) {
 *                 LOG_WRN("MQTT: %d", state.error().value());
 *         } else if (*state == zest::MqttSessionState::connected) {
 *                 (void)mqtt.client().publish(topic, reading());
 *         }
 * }
 * ```
 *
 * Owned by one thread, like the client. Handlers run on it, inside `step()`.
 */
template <typename Client = MqttClient<>, std::size_t PayloadCapacity = 256U> class MqttSession
{
      public:
	/**
	 * Runs on every new connection, before `step()` reports it: announce and
	 * subscribe here. An error drops the connection and counts as a failed
	 * attempt.
	 */
	using ConnectedHandler = InplaceFunction<Result<>(Client &) noexcept, 4 * sizeof(void *)>;
	/** Receives every message. QoS 1 is acknowledged once it returns. */
	using MessageHandler =
		InplaceFunction<void(const MqttMessage &) noexcept, 4 * sizeof(void *)>;

	MqttSession() noexcept = default;
	MqttSession(const MqttSession &) = delete;
	MqttSession &operator=(const MqttSession &) = delete;

	/**
	 * Set the broker and the handlers. The next `step()` connects.
	 *
	 * An open connection is left first, politely. Invalid options surface from
	 * `step()`, except an empty host.
	 */
	template <typename Connected, typename Message>
	[[nodiscard]] Result<> configure(const MqttSessionOptions &options, Connected &&connected,
					 Message &&message) noexcept
	{
		if (options.host.empty() || options.port == 0U) {
			return fail(errors::invalid_argument);
		}
		stop();
		options_ = options;
		connected_handler_ = std::forward<Connected>(connected);
		message_handler_ = std::forward<Message>(message);
		backoff_ = ExponentialBackoff{options.backoff};
		next_attempt_ = uptime();
		running_ = true;
		return {};
	}

	/**
	 * Do one round of work, taking about @p slice at most when idle.
	 *
	 * A connection attempt takes longer: name resolution, the TCP connection
	 * and `reply_timeout` add up. Size a watchdog for that.
	 *
	 * An error reports the event once --- this attempt failed, or the
	 * connection was just lost --- and the retry is already scheduled, so
	 * logging it is all there is to do.
	 */
	[[nodiscard]] Result<MqttSessionState> step(std::chrono::milliseconds slice) noexcept
	{
		if (!running_) {
			sleep_for(slice);
			return MqttSessionState::waiting;
		}
		if (established_) {
			const auto serviced = client_.service(slice);
			if (serviced) {
				return MqttSessionState::connected;
			}
			lost();
			return fail(serviced.error());
		}
		if (const auto left = retry_in(); left > std::chrono::milliseconds::zero()) {
			sleep_for(std::min(slice, left));
			return MqttSessionState::waiting;
		}
		if (const auto attempted = attempt(); !attempted) {
			client_.abort();
			schedule();
			return fail(attempted.error());
		}
		established_ = true;
		connected_at_ = uptime();
		return MqttSessionState::connected;
	}

	/** Leave the broker politely and stay away until `restart()` or `configure()`. */
	void stop() noexcept
	{
		(void)client_.disconnect();
		established_ = false;
		running_ = false;
	}

	/** Reconnect on the next `step()`, without waiting out a backoff. */
	[[nodiscard]] Result<> restart() noexcept
	{
		if (options_.host.empty()) {
			return fail(errors::permission_denied);
		}
		stop();
		backoff_.reset();
		next_attempt_ = uptime();
		running_ = true;
		return {};
	}

	[[nodiscard]] bool connected() const noexcept
	{
		return established_ && client_.connected();
	}

	/** Time until the next attempt; zero when connected or when one is due. */
	[[nodiscard]] std::chrono::milliseconds retry_in() const noexcept
	{
		if (established_) {
			return std::chrono::milliseconds::zero();
		}
		return std::max(next_attempt_ - uptime(), std::chrono::milliseconds::zero());
	}

	/** For publishing. A failed write closes the connection; the next `step()` reports it. */
	[[nodiscard]] Client &client() noexcept
	{
		return client_;
	}
	[[nodiscard]] const Client &client() const noexcept
	{
		return client_;
	}

      private:
	[[nodiscard]] Result<> attempt() noexcept
	{
		const auto broker = DnsResolver{}.resolve<1>(options_.host, options_.port,
							     SocketType::tcp, options_.family);
		if (!broker) {
			return fail(errors::host_unreachable);
		}
		ZEST_TRY(client_.configure(
			broker->front(), options_.connection,
			[this](const mqtt_evt &event) noexcept { on_event(event); }));
#if defined(CONFIG_MQTT_LIB_TLS)
		if (!options_.security_tags.empty()) {
			ZEST_TRY(client_.use_tls(options_.security_tags, options_.host));
		}
#endif
		ZEST_TRY(client_.connect(options_.reply_timeout));
		if (connected_handler_) {
			ZEST_TRY(connected_handler_(client_));
		}
		return {};
	}

	void on_event(const mqtt_evt &event) noexcept
	{
		if (event.type != MQTT_EVT_PUBLISH || event.result != 0) {
			return;
		}
		const mqtt_publish_param &publish = event.param.publish;
		const auto payload = client_.read_payload(publish, payload_);
		if (!payload) {
			return; /* the connection is closed, which step() reports */
		}
		if (message_handler_) {
			const mqtt_utf8 &topic = publish.message.topic.topic;
			message_handler_(MqttMessage{
				.topic = {reinterpret_cast<const char *>(topic.utf8), topic.size},
				.payload = *payload,
				.retained = publish.retain_flag != 0U,
			});
		}
		if (publish.message.topic.qos == MQTT_QOS_1_AT_LEAST_ONCE) {
			(void)client_.acknowledge(publish.message_id);
		}
	}

	void lost() noexcept
	{
		client_.abort();
		established_ = false;
		/* A broker that accepts and then drops us keeps the backoff growing;
		 * only a connection that lasted starts it over. */
		if (uptime() - connected_at_ >= options_.backoff.maximum_delay) {
			backoff_.reset();
		}
		schedule();
	}

	void schedule() noexcept
	{
		next_attempt_ = uptime() + backoff_.next_delay();
	}

	Client client_{};
	MqttSessionOptions options_{};
	ConnectedHandler connected_handler_{};
	MessageHandler message_handler_{};
	ExponentialBackoff backoff_{};
	std::array<std::byte, PayloadCapacity> payload_{};
	std::chrono::milliseconds next_attempt_{};
	std::chrono::milliseconds connected_at_{};
	bool running_{};
	bool established_{};
};

} /* namespace zest */
