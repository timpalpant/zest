/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>
#include <zest/function.hpp>
#include <zest/kernel.hpp>
#include <zest/network.hpp>
#include <zest/poller.hpp>

#include <zephyr/net/mqtt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace zest
{

/**
 * What the broker publishes on the client's behalf when the connection ends
 * without `disconnect()`. An empty topic means no will.
 */
struct MqttWill {
	std::string_view topic{};
	std::string_view payload{};
	mqtt_qos qos{MQTT_QOS_0_AT_MOST_ONCE};
	bool retain{false};
};

struct MqttConnectionOptions {
	std::string_view client_id;
	std::string_view username{};
	std::string_view password{};
	std::chrono::seconds keepalive{60};
	bool clean_session{true};
	/** Copied, like every other option. */
	MqttWill will{};
};

/** A received payload, or as much of it as fit. */
struct MqttPayload {
	std::span<const std::byte> data{};
	/** The message was longer than the buffer. */
	bool truncated{};

	[[nodiscard]] std::string_view text() const noexcept
	{
		return {reinterpret_cast<const char *>(data.data()), data.size()};
	}
};

/**
 * Fixed-buffer MQTT client driven from the application's event loop.
 *
 * `connect(timeout)` waits for the broker's answer and `service()` does one
 * round of waiting, reading and keepalive, which is all a loop with nothing else
 * to wait for needs. `MqttSession` adds reconnecting on top.
 *
 * The transmit buffer holds a packet's header and topic, and CONNECT whole,
 * credentials and will included; a publish payload is sent from the caller's
 * memory. The receive buffer holds a packet's header and topic; payloads are
 * read separately, with `read_payload()`.
 *
 * A loop with several descriptors gets what it needs directly: the pollable
 * descriptor, the time until the next keepalive is due, and a way to service
 * both.
 *
 * ```cpp
 * zest::Poller<1> poller;
 * (void)poller.add(client.poll_fd(), zest::PollEvent::readable);
 * for (;;) {
 *         auto ready = poller.wait(client.keepalive_time_left());
 *         if (ready && *ready > 0) {
 *                 ZEST_TRY(client.input());
 *         }
 *         ZEST_TRY(client.keep_alive());
 * }
 * ```
 */
template <std::size_t ReceiveBufferSize = 1024U, std::size_t TransmitBufferSize = 1024U,
	  std::size_t MaximumCredentialLength = 64U, std::size_t MaximumSecurityTags = 4U,
	  std::size_t MaximumWillLength = 96U>
class MqttClient
{
      public:
	/** Receives every MQTT event. Accepts a capturing lambda. */
	using EventHandler = InplaceFunction<void(const mqtt_evt &) noexcept, 4 * sizeof(void *)>;

	MqttClient() noexcept
	{
		mqtt_client_init(&client_);
	}
	~MqttClient() noexcept
	{
		/* Leave politely, so the broker does not publish the will, but without
		 * calling a handler whose captures may be gone. */
		handler_.reset();
		(void)disconnect();
	}
	MqttClient(const MqttClient &) = delete;
	MqttClient &operator=(const MqttClient &) = delete;
	MqttClient(MqttClient &&) = delete;
	MqttClient &operator=(MqttClient &&) = delete;

	/**
	 * Set the broker, the credentials and the event handler.
	 *
	 * A connection still open is dropped first, without an event to either
	 * handler. Invalid options are refused and change nothing.
	 */
	template <typename F>
	[[nodiscard]] Result<> configure(const ResolvedAddress &broker,
					 const MqttConnectionOptions &options, F &&handler) noexcept
	{
		ZEST_TRY(configure_internal(broker, options));
		handler_ = std::forward<F>(handler);
		return {};
	}

	[[nodiscard]] Result<> configure(const ResolvedAddress &broker,
					 const MqttConnectionOptions &options) noexcept
	{
		return configure_internal(broker, options);
	}

#if defined(CONFIG_MQTT_LIB_TLS)
	[[nodiscard]] Result<> use_tls(std::span<const sec_tag_t> tags, std::string_view hostname,
				       int peer_verify = TLS_PEER_VERIFY_REQUIRED) noexcept
	{
		if (!configured_) {
			return fail(errors::permission_denied);
		}
		if (tags.empty() || tags.size() > security_tags_.size() || hostname.empty() ||
		    hostname.size() >= hostname_.size()) {
			return fail(errors::invalid_argument);
		}
		std::copy(tags.begin(), tags.end(), security_tags_.begin());
		copy(hostname, hostname_);
		client_.transport.type = MQTT_TRANSPORT_SECURE;
		client_.transport.tls.config.peer_verify = peer_verify;
		client_.transport.tls.config.sec_tag_list = security_tags_.data();
		client_.transport.tls.config.sec_tag_count = tags.size();
		client_.transport.tls.config.hostname =
			reinterpret_cast<const char *>(hostname_.data());
		return {};
	}
#endif

	/**
	 * Open the connection and send CONNECT, without waiting for the answer.
	 *
	 * Nothing can be published until the broker accepts, which `connected()`
	 * and an `MQTT_EVT_CONNACK` event report.
	 */
	[[nodiscard]] Result<> connect() noexcept
	{
		if (!configured_) {
			return fail(errors::permission_denied);
		}
		accepted_ = false;
		connect_code_.reset();
		ZEST_TRY(check(mqtt_connect(&client_)));
		open_ = true;
		return {};
	}

	/**
	 * Connect and wait up to @p timeout for the broker to accept.
	 *
	 * The timeout covers the broker's answer, not the TCP connection before
	 * it, which the network stack bounds. On failure the connection is closed.
	 * `errors::permission_denied` means the broker answered and refused;
	 * `connect_code()` says why.
	 */
	[[nodiscard]] Result<> connect(std::chrono::milliseconds timeout) noexcept
	{
		ZEST_TRY(connect());
		const auto answered =
			service_until([this]() noexcept { return connected(); }, timeout);
		if (answered) {
			return {};
		}
		abort();
		return fail(connect_code_.value_or(0) != 0 ? errors::permission_denied
							   : answered.error());
	}

	/** Whether the broker has accepted the connection and it is still open. */
	[[nodiscard]] bool connected() const noexcept
	{
		return open_ && accepted_;
	}

	/**
	 * The broker's answer to the latest `connect()`: zero is accepted, 4 and 5
	 * are the MQTT 3.1.1 codes for bad credentials. Empty until it answers.
	 */
	[[nodiscard]] std::optional<int> connect_code() const noexcept
	{
		return connect_code_;
	}

	/**
	 * One round of the event loop: wait up to @p slice for the broker, dispatch
	 * what it sent, and send a ping if one is due.
	 *
	 * An error means the connection is gone. `errors::timed_out` is the
	 * keepalive's verdict: a whole interval passed without an answer to a ping,
	 * so the peer vanished without closing.
	 */
	[[nodiscard]] Result<> service(std::chrono::milliseconds slice) noexcept
	{
		if (!open_) {
			return fail(errors::not_connected);
		}
		Poller<1> poller;
		ZEST_TRY(poller.add(poll_fd(), PollEvent::readable));
		const auto ready = poller.wait(std::min(slice, keepalive_time_left()));
		if (!ready) {
			return fail(ready.error());
		}
		if (*ready > 0U) {
			/* Reading is also what turns a hangup into an error. */
			ZEST_TRY(input());
		}
		if (!open_) {
			return fail(errors::connection_reset);
		}
		if (!accepted_) {
			return {}; /* no pings before CONNACK */
		}
		/* An answer may still be behind other packets, hence the first test. */
		if (*ready == 0U && client_.unacked_ping > 0 &&
		    keepalive_time_left() == std::chrono::milliseconds::zero()) {
			abort();
			return fail(errors::timed_out);
		}
		return keep_alive();
	}

	/**
	 * Service the connection until @p done returns true, for at most
	 * @p timeout. For waiting on a reply such as SUBACK or PUBACK.
	 */
	template <typename Predicate>
	[[nodiscard]] Result<> service_until(Predicate &&done,
					     std::chrono::milliseconds timeout) noexcept
	{
		const auto start = uptime();
		while (!done()) {
			const auto spent = uptime() - start;
			if (spent >= timeout) {
				return fail(errors::timed_out);
			}
			ZEST_TRY(service(timeout - spent));
		}
		return {};
	}

	/**
	 * Read the payload of a received PUBLISH into @p buffer.
	 *
	 * Call it from the event handler, for every `MQTT_EVT_PUBLISH`: the payload
	 * is still in the socket, and nothing else can be read until it is out.
	 * All of it is consumed; what does not fit is discarded and reported as
	 * `truncated`. An empty buffer discards the whole payload.
	 *
	 * A peer that stalls mid-message for longer than @p timeout is dropped.
	 */
	[[nodiscard]] Result<MqttPayload>
	read_payload(const mqtt_publish_param &publish, std::span<std::byte> buffer,
		     std::chrono::milliseconds timeout = std::chrono::seconds{10}) noexcept
	{
		const std::size_t total = publish.message.payload.len;
		std::size_t consumed = 0U;
		auto progress = uptime();
		while (consumed < total) {
			std::array<std::byte, 32> discard;
			const std::span<std::byte> target = consumed < buffer.size()
								    ? buffer.subspan(consumed)
								    : std::span<std::byte>{discard};
			const int rc = mqtt_read_publish_payload(
				&client_, target.data(), std::min(target.size(), total - consumed));
			if (rc > 0) {
				consumed += static_cast<std::size_t>(rc);
				progress = uptime();
				continue;
			}
			if (rc != -EAGAIN) {
				/* Zephyr has closed the connection already. */
				return fail(rc < 0 ? Error{rc} : errors::connection_reset);
			}
			const auto idle = uptime() - progress;
			if (idle >= timeout) {
				abort();
				return fail(errors::timed_out);
			}
			Poller<1> poller;
			ZEST_TRY(poller.add(poll_fd(), PollEvent::readable));
			if (const auto ready = poller.wait(timeout - idle); !ready) {
				abort();
				return fail(ready.error());
			}
		}
		return MqttPayload{
			.data = buffer.first(std::min(total, buffer.size())),
			.truncated = total > buffer.size(),
		};
	}

	/**
	 * Acknowledge a QoS 1 message once it has been dealt with. The broker
	 * sends it again, on the next connection, until this happens.
	 */
	[[nodiscard]] Result<> acknowledge(std::uint16_t message_id) noexcept
	{
		const mqtt_puback_param request{.message_id = message_id};
		return check(mqtt_publish_qos1_ack(&client_, &request));
	}

	/**
	 * Publish a payload.
	 *
	 * A @p message_id of 0 draws the next value from an internal counter, so
	 * QoS 1 and 2 acknowledgements stay correlatable.
	 */
	[[nodiscard]] Result<> publish(std::string_view topic, std::span<const std::byte> payload,
				       mqtt_qos qos = MQTT_QOS_0_AT_MOST_ONCE, bool retain = false,
				       std::uint16_t message_id = 0U) noexcept
	{
		if (!configured_) {
			return fail(errors::permission_denied);
		}
		if (topic.empty()) {
			return fail(errors::invalid_argument);
		}
		mqtt_publish_param request{};
		request.message.topic.topic = view(topic);
		request.message.topic.qos = qos;
		request.message.payload.data =
			reinterpret_cast<std::uint8_t *>(const_cast<std::byte *>(payload.data()));
		request.message.payload.len = payload.size();
		request.message_id = message_id != 0U ? message_id : next_message_id();
		request.dup_flag = 0U;
		request.retain_flag = retain ? 1U : 0U;
		return check(mqtt_publish(&client_, &request));
	}

	/** Publish text without the caller reinterpreting it as bytes. */
	[[nodiscard]] Result<> publish(std::string_view topic, std::string_view payload,
				       mqtt_qos qos = MQTT_QOS_0_AT_MOST_ONCE,
				       bool retain = false) noexcept
	{
		return publish(topic, std::as_bytes(std::span{payload.data(), payload.size()}), qos,
			       retain);
	}

	[[nodiscard]] Result<> subscribe(std::string_view topic,
					 mqtt_qos qos = MQTT_QOS_0_AT_MOST_ONCE,
					 std::uint16_t message_id = 0U) noexcept
	{
		if (topic.empty()) {
			return fail(errors::invalid_argument);
		}
		mqtt_topic subscription{.topic = view(topic), .qos = qos};
		mqtt_subscription_list request{
			.list = &subscription,
			.list_count = 1U,
			.message_id = message_id != 0U ? message_id : next_message_id(),
		};
		return check(mqtt_subscribe(&client_, &request));
	}

	[[nodiscard]] Result<> unsubscribe(std::string_view topic,
					   std::uint16_t message_id = 0U) noexcept
	{
		if (topic.empty()) {
			return fail(errors::invalid_argument);
		}
		mqtt_topic subscription{.topic = view(topic), .qos = MQTT_QOS_0_AT_MOST_ONCE};
		mqtt_subscription_list request{
			.list = &subscription,
			.list_count = 1U,
			.message_id = message_id != 0U ? message_id : next_message_id(),
		};
		return check(mqtt_unsubscribe(&client_, &request));
	}

	/** Read and dispatch whatever the broker has sent. */
	[[nodiscard]] Result<> input() noexcept
	{
		return check(mqtt_input(&client_));
	}

	/** Send a ping if the keepalive interval is due. */
	[[nodiscard]] Result<> keep_alive() noexcept
	{
		const int rc = mqtt_live(&client_);
		if (rc == 0 || rc == -EAGAIN) {
			return {};
		}
		return fail(rc);
	}

	/** Retained name for `keep_alive()`. */
	[[nodiscard]] Result<> live() noexcept
	{
		return keep_alive();
	}

	/** Force a ping regardless of the keepalive schedule. */
	[[nodiscard]] Result<> ping() noexcept
	{
		return check(mqtt_ping(&client_));
	}

	/**
	 * Leave the broker and close the connection. The socket is released
	 * whatever this returns.
	 *
	 * A DISCONNECT packet, which tells the broker not to publish the will, is
	 * only possible once the broker has accepted the connection. Before that
	 * the socket is just closed, which counts as success.
	 */
	[[nodiscard]] Result<> disconnect() noexcept
	{
		if (!configured_) {
			return {};
		}
		const int rc = mqtt_disconnect(&client_, nullptr);
		if (rc != 0) {
			/* mqtt_disconnect() refuses before CONNACK and leaves the
			 * socket open; the next configure() would lose track of it. */
			abort();
		}
		if (rc == 0 || rc == -ENOTCONN) {
			return {};
		}
		return fail(rc);
	}

	/**
	 * Close the connection without telling the broker, which then publishes
	 * the will. A no-op when nothing is open.
	 */
	void abort() noexcept
	{
		(void)mqtt_abort(&client_);
		open_ = false;
		accepted_ = false;
	}

	/**
	 * The descriptor to poll for readability.
	 *
	 * Returns -1 unless a connection is open. Without this the caller has
	 * to reach through `native_handle()` into the transport union and know which
	 * arm is live.
	 */
	[[nodiscard]] int poll_fd() const noexcept
	{
		if (!open_) {
			return -1;
		}
		switch (client_.transport.type) {
		case MQTT_TRANSPORT_NON_SECURE:
			return client_.transport.tcp.sock;
#if defined(CONFIG_MQTT_LIB_TLS)
		case MQTT_TRANSPORT_SECURE:
			return client_.transport.tls.sock;
#endif
		default:
			break;
		}
		return -1;
	}

	/**
	 * Time until the next keepalive is due.
	 *
	 * Pass this straight to a poller as its timeout, so the loop wakes exactly
	 * when it must ping and not before. `milliseconds::max()`, a poller's
	 * "forever", when keepalive is disabled.
	 */
	[[nodiscard]] std::chrono::milliseconds keepalive_time_left() const noexcept
	{
		const int left = mqtt_keepalive_time_left(const_cast<mqtt_client *>(&client_));
		return left < 0 ? std::chrono::milliseconds::max()
				: std::chrono::milliseconds{left};
	}

	/** Next message id from the internal counter. Never returns zero. */
	[[nodiscard]] std::uint16_t next_message_id() noexcept
	{
		if (++message_id_ == 0U) {
			message_id_ = 1U;
		}
		return message_id_;
	}

	[[nodiscard]] bool configured() const noexcept
	{
		return configured_;
	}
	[[nodiscard]] mqtt_client *native_handle() noexcept
	{
		return &client_;
	}

      private:
	[[nodiscard]] Result<> configure_internal(const ResolvedAddress &broker,
						  const MqttConnectionOptions &options) noexcept
	{
		if (options.client_id.empty() ||
		    options.client_id.size() > client_id_.size() - 1U ||
		    options.username.size() > username_.size() - 1U ||
		    options.password.size() > password_.size() - 1U ||
		    (!options.password.empty() && options.username.empty())) {
			return fail(errors::invalid_argument);
		}
		/* The protocol carries the interval in 16 bits. */
		if (options.keepalive < std::chrono::seconds::zero() ||
		    options.keepalive > std::chrono::seconds{UINT16_MAX}) {
			return fail(errors::invalid_argument);
		}

		if (options.will.topic.size() + options.will.payload.size() > will_.size() ||
		    (options.will.topic.empty() && !options.will.payload.empty())) {
			return fail(errors::invalid_argument);
		}

		/* mqtt_client_init() zeroes the client, socket descriptor included. */
		release();
		mqtt_client_init(&client_);
		broker_ = broker.storage;
		copy(options.client_id, client_id_);
		copy(options.username, username_);
		copy(options.password, password_);

		client_.broker = &broker_;
		client_.client_id = utf8(client_id_, options.client_id.size());
		if (!options.username.empty()) {
			username_value_ = utf8(username_, options.username.size());
			client_.user_name = &username_value_;
		}
		if (!options.password.empty()) {
			password_value_ = utf8(password_, options.password.size());
			client_.password = &password_value_;
		}
		client_.rx_buf = receive_buffer_.data();
		client_.rx_buf_size = receive_buffer_.size();
		client_.tx_buf = transmit_buffer_.data();
		client_.tx_buf_size = transmit_buffer_.size();
		client_.keepalive = static_cast<std::uint16_t>(options.keepalive.count());
		client_.clean_session = options.clean_session ? 1U : 0U;
		if (const MqttWill &will = options.will; !will.topic.empty()) {
			const auto payload =
				std::copy(will.topic.begin(), will.topic.end(), will_.begin());
			std::copy(will.payload.begin(), will.payload.end(), payload);
			will_topic_ = {.topic = utf8(will_, will.topic.size()), .qos = will.qos};
			will_message_ = {.utf8 = will_.data() + will.topic.size(),
					 .size = static_cast<std::uint32_t>(will.payload.size())};
			client_.will_topic = &will_topic_;
			client_.will_message = &will_message_;
			client_.will_retain = will.retain ? 1U : 0U;
		}
		client_.transport.type = MQTT_TRANSPORT_NON_SECURE;
		client_.evt_cb = event_callback;
		client_.user_data = this;
		configured_ = true;
		return {};
	}

	template <std::size_t N>
	static void copy(std::string_view source, std::array<std::uint8_t, N> &destination) noexcept
	{
		std::fill(destination.begin(), destination.end(), 0U);
		std::copy(source.begin(), source.end(), destination.begin());
	}
	template <std::size_t N>
	static mqtt_utf8 utf8(std::array<std::uint8_t, N> &value, std::size_t size) noexcept
	{
		return {.utf8 = value.data(), .size = static_cast<std::uint32_t>(size)};
	}
	static mqtt_utf8 view(std::string_view value) noexcept
	{
		return {.utf8 = reinterpret_cast<const std::uint8_t *>(value.data()),
			.size = static_cast<std::uint32_t>(value.size())};
	}
	static void event_callback(mqtt_client *client, const mqtt_evt *event) noexcept
	{
		auto *self = static_cast<MqttClient *>(client->user_data);
		if (self == nullptr || event == nullptr) {
			return;
		}
		if (event->type == MQTT_EVT_DISCONNECT) {
			self->open_ = false;
			self->accepted_ = false;
		} else if (event->type == MQTT_EVT_CONNACK && event->result >= 0) {
			const int code = event->param.connack.return_code;
			self->connect_code_ = code;
			self->accepted_ = code == MQTT_CONNECTION_ACCEPTED;
		}
		if (self->handler_) {
			self->handler_(*event);
		}
	}

	/** Close without calling the handler, whose captures may be gone. */
	void release() noexcept
	{
		handler_.reset();
		abort();
	}

	mqtt_client client_{};
	sockaddr_storage broker_{};
	std::array<std::uint8_t, ReceiveBufferSize> receive_buffer_{};
	std::array<std::uint8_t, TransmitBufferSize> transmit_buffer_{};
	std::array<std::uint8_t, MaximumCredentialLength + 1U> client_id_{};
	std::array<std::uint8_t, MaximumCredentialLength + 1U> username_{};
	std::array<std::uint8_t, MaximumCredentialLength + 1U> password_{};
	mqtt_utf8 username_value_{};
	mqtt_utf8 password_value_{};
	/** The will's topic, then its payload. */
	std::array<std::uint8_t, MaximumWillLength> will_{};
	mqtt_topic will_topic_{};
	mqtt_utf8 will_message_{};
#if defined(CONFIG_MQTT_LIB_TLS)
	std::array<sec_tag_t, MaximumSecurityTags> security_tags_{};
	std::array<std::uint8_t, 254> hostname_{};
#endif
	EventHandler handler_{};
	std::uint16_t message_id_{0U};
	bool configured_{};
	/** Whether the transport's descriptor is ours to use. */
	bool open_{};
	bool accepted_{};
	std::optional<int> connect_code_{};
};

} /* namespace zest */
