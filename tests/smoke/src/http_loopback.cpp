/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "loopback.hpp"

#include <zest/http_client.hpp>

#include <zephyr/ztest.h>

#include <array>
#include <chrono>
#include <string_view>

namespace
{

using namespace std::chrono_literals;

ZTEST_SUITE(zest_http, nullptr, nullptr, nullptr, nullptr, nullptr);

constexpr std::string_view kReply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";

/** Read one request (these have no body) and return false once the peer is gone. */
bool read_request(int socket) noexcept
{
	std::array<char, 1024> buffer{};
	std::size_t used = 0U;
	while (used < buffer.size()) {
		const auto got = zsock_recv(socket, buffer.data() + used, buffer.size() - used, 0);
		if (got <= 0) {
			return false;
		}
		used += static_cast<std::size_t>(got);
		if (std::string_view{buffer.data(), used}.ends_with("\r\n\r\n")) {
			return true;
		}
	}
	return false;
}

/* The server answers one request per connection, then closes it while idle. */
ZTEST(zest_http, test_pooled_connection_the_server_closed_is_retried)
{
	static loopback::Server server;
	server.start(18080, [](int socket, int) noexcept {
		if (read_request(socket)) {
			loopback::send(socket, kReply);
		}
	});
	zest::HttpClient client{zest::HttpClient::Options{.timeout = 5s, .keep_alive = true}};
	std::array<std::byte, 64> body{};
	for (int i = 0; i < 4; ++i) {
		const auto response = client.get("http://127.0.0.1:18080/", body);
		zassert_true(response.has_value(), "request %d", i);
		zassert_equal(response->status_code, 200, "request %d: status %u", i,
			      response->status_code);
		zassert_equal(response->body.size(), 2U);
		zest::sleep_for(100ms);
	}
	zassert_equal(server.accepted(), 4);
}

/* The server reads the request on a reused connection and closes unanswered. */
ZTEST(zest_http, test_reused_connection_closed_without_a_reply_is_retried)
{
	static loopback::Server server;
	server.start(18081, [](int socket, int) noexcept {
		if (read_request(socket)) {
			loopback::send(socket, kReply);
			(void)read_request(socket);
		}
	});
	zest::HttpClient client{zest::HttpClient::Options{.timeout = 5s, .keep_alive = true}};
	std::array<std::byte, 64> body{};
	for (int i = 0; i < 3; ++i) {
		const auto response = client.get("http://127.0.0.1:18081/", body);
		zassert_true(response.has_value(), "request %d", i);
		zassert_equal(response->status_code, 200, "request %d: status %u", i,
			      response->status_code);
	}
	client.close();
}

/* On a fresh connection there is nothing to retry: no answer is a failure. */
ZTEST(zest_http, test_no_reply_at_all_is_an_error)
{
	static loopback::Server server;
	server.start(18082, [](int socket, int) noexcept { (void)read_request(socket); });
	zest::HttpClient client{zest::HttpClient::Options{.timeout = 5s, .keep_alive = true}};
	std::array<std::byte, 64> body{};
	const auto response = client.get("http://127.0.0.1:18082/", body);
	zassert_false(response.has_value());
	zassert_equal(response.error().stage, zest::HttpErrorStage::request);
	zassert_equal(response.error().cause, zest::errors::connection_reset);
	zassert_equal(server.accepted(), 1);
}

} /* namespace */
