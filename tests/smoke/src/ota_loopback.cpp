/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "loopback.hpp"

#include <zest/firmware_update.hpp>
#include <zest/ota_updater.hpp>

#include <zephyr/ztest.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace
{

/* More than two ranges, and not a multiple of one. */
constexpr std::size_t kImageSize = 5000U;

/** What the server offers, set by each test before it polls. */
struct Offer {
	std::array<char, 256> manifest{};
	std::array<char, kImageSize> image{};
	std::atomic<int> requests{0};
};
Offer offer;
loopback::Server server;

void offer_image(int minor_in_manifest, int minor_in_image,
		 std::size_t size_in_manifest = kImageSize) noexcept
{
	(void)std::snprintf(offer.manifest.data(), offer.manifest.size(),
			    "{\"version_major\": 1, \"version_minor\": %d, "
			    "\"version_revision\": 3, \"version_build\": 4, \"size\": %zu, "
			    "\"image\": \"app.bin\", \"version\": \"1.%d.3+4\"}",
			    minor_in_manifest, size_in_manifest, minor_in_manifest);
	for (std::size_t i = 0; i < offer.image.size(); ++i) {
		offer.image[i] = static_cast<char>(i * 7U);
	}
	/* MCUboot's header: magic, load address, header size, ..., version. */
	std::array<std::uint8_t, 32> header{0x3d, 0xb8, 0xf3, 0x96};
	header[8] = 32U;
	header[20] = 1U;
	header[21] = static_cast<std::uint8_t>(minor_in_image);
	header[22] = 3U;
	header[24] = 4U;
	std::memcpy(offer.image.data(), header.data(), header.size());
	offer.requests = 0;
}

/** Answer requests on one connection until the peer closes it. */
void serve(int socket, int) noexcept
{
	std::array<char, 1024> request{};
	std::size_t used = 0U;
	for (;;) {
		const auto got =
			zsock_recv(socket, request.data() + used, request.size() - used, 0);
		if (got <= 0) {
			return;
		}
		used += static_cast<std::size_t>(got);
		const std::string_view text{request.data(), used};
		if (!text.ends_with("\r\n\r\n")) {
			continue;
		}
		used = 0U;
		++offer.requests;
		std::string_view body{offer.manifest.data()};
		const char *status = "200 OK";
		if (text.starts_with("GET /fw/app.bin ")) {
			const auto range = text.find("Range: bytes=");
			std::size_t first = 0U;
			std::size_t last = 0U;
			const char *cursor = text.data() + range + 13U;
			cursor = std::from_chars(cursor, text.data() + text.size(), first).ptr;
			(void)std::from_chars(cursor + 1, text.data() + text.size(), last);
			status = "206 Partial Content";
			body = std::string_view{offer.image.data(), offer.image.size()}.substr(
				first, last - first + 1U);
		} else if (!text.starts_with("GET /fw/manifest.json ")) {
			status = "404 Not Found";
			body = {};
		}
		std::array<char, 96> head{};
		const int length = std::snprintf(head.data(), head.size(),
						 "HTTP/1.1 %s\r\nContent-Length: %zu\r\n\r\n",
						 status, body.size());
		loopback::send(socket, {head.data(), static_cast<std::size_t>(length)});
		loopback::send(socket, body);
	}
}

zest::OtaUpdater::Options options(const char *running = "1.2.3+4") noexcept
{
	return {.base_url = "http://127.0.0.1:18090/fw/", .running_version = running};
}

void *setup() noexcept
{
	server.start(18090, serve);
	return nullptr;
}
ZTEST_SUITE(zest_ota, nullptr, setup, nullptr, nullptr, nullptr);

/** Fail with the stage and cause, which is what a broken setup needs to show. */
#define EXPECT_OUTCOME(result, expected)                                                           \
	do {                                                                                       \
		zassert_true((result).has_value(), "%s: %d (HTTP %u)",                             \
			     (result) ? "" : (result).error().stage_name(),                        \
			     (result) ? 0 : (result).error().cause.value(),                        \
			     (result) ? 0U : (result).error().http_status);                        \
		zassert_equal(*(result), expected);                                                \
	} while (false)

using State = zest::OtaUpdater::State;
using Outcome = zest::OtaUpdater::Outcome;

ZTEST(zest_ota, test_same_or_older_version_is_current)
{
	zest::OtaUpdater updater{options()};
	zassert_equal(updater.progress().state, State::idle);
	for (const int minor : {1, 2}) {
		offer_image(minor, minor);
		const auto outcome = updater.poll();
		EXPECT_OUTCOME(outcome, Outcome::current);
		zassert_equal(offer.requests.load(), 1);
		zassert_equal(updater.progress().state, State::current);
		zassert_equal(updater.offered().version_minor, minor);
	}
}

ZTEST(zest_ota, test_newer_image_is_staged_once)
{
	offer_image(3, 3);
	zest::OtaUpdater updater{options()};
	int calls = 0;
	bool consistent = true;
	const auto watch = [&](std::size_t done, std::size_t total) noexcept {
		++calls;
		const auto progress = updater.progress();
		consistent &= progress.state == State::downloading && progress.done == done &&
			      progress.total == total && total == kImageSize;
		return true;
	};
	const auto outcome = updater.poll(watch);
	EXPECT_OUTCOME(outcome, Outcome::staged);
	zassert_true(calls >= 3);
	zassert_true(consistent);
	zassert_equal(updater.progress().state, State::pending);
	zassert_equal(updater.progress().total, 0U);

	const auto version = zest::FirmwareUpdate::version(zest::ImageSlot::upload);
	zassert_true(version.has_value());
	zassert_equal(version->minor, 3);
	const flash_area *slot = nullptr;
	zassert_ok(flash_area_open(zest::FirmwareUpdate::partition_id(zest::ImageSlot::upload),
				   &slot));
	static std::array<char, kImageSize> written{};
	zassert_ok(flash_area_read(slot, 0, written.data(), written.size()));
	flash_area_close(slot);
	zassert_mem_equal(written.data(), offer.image.data(), kImageSize);
	zassert_equal(mcuboot_swap_type(), BOOT_SWAP_TYPE_TEST);

	const int requests = offer.requests;
	zassert_equal(updater.poll().value(), Outcome::staged);
	zassert_equal(offer.requests.load(), requests);
}

ZTEST(zest_ota, test_download_can_be_cancelled)
{
	offer_image(3, 3);
	zest::OtaUpdater updater{options()};
	const auto first_only = [](std::size_t done, std::size_t) noexcept { return done == 0U; };
	const auto outcome = updater.poll(first_only);
	EXPECT_OUTCOME(outcome, Outcome::cancelled);
	zassert_equal(updater.progress().state, State::idle);
}

ZTEST(zest_ota, test_failures_name_their_stage)
{
	const auto stage_of = [](const char *running) noexcept {
		zest::OtaUpdater updater{options(running)};
		const auto outcome = updater.poll();
		zassert_false(outcome.has_value());
		zassert_equal(updater.progress().state, State::failed);
		TC_PRINT("%s: %d\n", outcome.error().stage_name(), outcome.error().cause.value());
		return outcome.error().stage;
	};
	offer_image(3, 3);
	zassert_equal(stage_of("1.2"), zest::OtaStage::running_version);
	zassert_equal(offer.requests.load(), 0);

	/* The image is not what the manifest promised. */
	offer_image(4, 3);
	zassert_equal(stage_of("1.2.3+4"), zest::OtaStage::image_header);

	/* Refused before anything is erased or fetched. */
	offer_image(3, 3, 64U * 1024U * 1024U);
	zassert_equal(stage_of("1.2.3+4"), zest::OtaStage::slot);
	zassert_equal(offer.requests.load(), 1);
}

} /* namespace */
