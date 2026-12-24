/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

/**
 * @file
 * A one-connection-at-a-time TCP server on 127.0.0.1 for the loopback tests.
 *
 * The test supplies what the server does with each accepted connection; the
 * server closes the socket when that returns.
 */

#include <zest/function.hpp>
#include <zest/kernel.hpp>
#include <zest/network.hpp>

#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace loopback
{

inline zest::ResolvedAddress address(std::uint16_t port) noexcept
{
	zest::ResolvedAddress result{};
	auto *in = reinterpret_cast<sockaddr_in *>(&result.storage);
	in->sin_family = AF_INET;
	in->sin_port = htons(port);
	in->sin_addr.s_addr = htonl(0x7f000001U);
	result.length = sizeof(sockaddr_in);
	return result;
}

/** Declare with static storage duration: it embeds a thread stack. */
class Server
{
      public:
	/** @p index counts accepted connections from zero. */
	using Serve = zest::InplaceFunction<void(int socket, int index) noexcept, 32>;

	template <typename F> void start(std::uint16_t port, F &&serve) noexcept
	{
		serve_ = std::forward<F>(serve);
		accepted_ = 0;
		listener_ = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		zassert_true(listener_ >= 0, "listener: %d", errno);
		const auto local = address(port);
		zassert_ok(zsock_bind(listener_, local.address(), local.length));
		zassert_ok(zsock_listen(listener_, 4));
		zassert_true(thread_.start([this]() noexcept { run(); }, 5, "server").has_value());
	}

	/** Connections accepted so far. */
	[[nodiscard]] int accepted() const noexcept
	{
		return accepted_.load();
	}

      private:
	void run() noexcept
	{
		for (;;) {
			const int socket = zsock_accept(listener_, nullptr, nullptr);
			if (socket < 0) {
				return;
			}
			serve_(socket, accepted_.fetch_add(1));
			(void)zsock_close(socket);
		}
	}

	zest::StaticThread<8192> thread_;
	Serve serve_{};
	int listener_{-1};
	std::atomic<int> accepted_{0};
};

/** Block until the peer closes, discarding what it sends. */
inline void drain(int socket) noexcept
{
	char scratch[128];
	while (zsock_recv(socket, scratch, sizeof(scratch), 0) > 0) {
	}
}

inline void send(int socket, std::string_view bytes) noexcept
{
	(void)zsock_send(socket, bytes.data(), bytes.size(), 0);
}

} /* namespace loopback */
