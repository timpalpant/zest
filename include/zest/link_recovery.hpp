/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>
#include <zest/json_writer.hpp>
#include <zest/retained_value.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace zest
{

/** Where joining, or staying on, a Wi-Fi network failed. */
enum class WifiFailureStage : std::uint8_t {
	/** Nothing has failed. */
	none = 0,
	/** An established link was lost. */
	link_lost,
	/** The access point was not found, or did not let the station in. */
	association,
	/** Associated, but no address arrived. */
	address,
};

[[nodiscard]] constexpr std::string_view to_string(WifiFailureStage stage) noexcept
{
	switch (stage) {
	case WifiFailureStage::none:
		break;
	case WifiFailureStage::link_lost:
		return "link_lost";
	case WifiFailureStage::association:
		return "association";
	case WifiFailureStage::address:
		return "address";
	}
	return "none";
}

/*
 * The structs below live in retained memory, so they have no default member
 * initializers: those would clear the memory at every boot.
 */

struct WifiFailure {
	WifiFailureStage stage;
	/** `wifi_disconn_reason` when the link was lost, else `wifi_conn_status`. */
	std::uint8_t status;
	/** 802.11 status code of the last association response, or zero. */
	std::uint16_t status_code;
	/** 802.11 reason code of the last deauthentication frame, or zero. */
	std::uint16_t reason_code;

	friend constexpr bool operator==(const WifiFailure &, const WifiFailure &) = default;
};

struct WifiFailures {
	/** How the link was last lost. */
	WifiFailure lost;
	/** How the last attempt to join ended, if it failed. */
	WifiFailure refused;
};

/** One stretch of time without a working network. */
struct LinkOutage {
	/** Length, not counting the time spent rebooting. */
	std::uint32_t seconds;
	std::uint32_t restarts;
	std::uint16_t rejoins;
	/** Whether Wi-Fi still looked connected when the last step was taken. */
	std::uint16_t associated;
	WifiFailures failures;
};

static_assert(std::is_trivially_default_constructible_v<RetainedStorage<LinkOutage>>);
static_assert(std::has_unique_object_representations_v<LinkOutage>,
	      "padding would be part of the retained checksum");

/** Whether @p error is an answer from the other end, which proves that the link works. */
[[nodiscard]] inline bool is_answer(const Error &error) noexcept
{
	return error == errors::connection_refused || error == errors::permission_denied;
}

/** @p outage as a JSON object. */
[[nodiscard]] inline Result<std::string_view> write_link_outage(std::span<char> out,
								const LinkOutage &outage) noexcept
{
	JsonWriter json{out};
	const auto failure = [&json](std::string_view name, const WifiFailure &content) noexcept {
		json.begin_object(name);
		json.member("stage", to_string(content.stage));
		json.member("status", content.status);
		json.member("status_code", content.status_code);
		json.member("reason_code", content.reason_code);
		json.end_object();
	};
	json.begin_object();
	json.member("seconds", outage.seconds);
	json.member("restarts", outage.restarts);
	json.member("rejoins", outage.rejoins);
	json.member("associated", outage.associated != 0U);
	failure("lost", outage.failures.lost);
	failure("refused", outage.failures.refused);
	json.end_object();
	return json.finish();
}

struct LinkRecoveryConfig {
	/** Leave and rejoin Wi-Fi after this long, and again each time it passes. */
	std::chrono::milliseconds rejoin_after{std::chrono::minutes{5}};
	/** Restart after this long; each restart in a row doubles it. */
	std::chrono::milliseconds restart_after{std::chrono::minutes{15}};
	std::chrono::milliseconds maximum_restart_after{std::chrono::hours{4}};
};

enum class LinkStep : std::uint8_t {
	none,
	/** Leave the Wi-Fi network, if joined, and join it again. */
	rejoin,
	/** Restart the device. The outage is already saved. */
	restart,
};

/**
 * Decides when a device without a working network should rejoin Wi-Fi, and when
 * it should restart.
 *
 * Retrying cannot repair a Wi-Fi driver that is stuck, or a link that still looks
 * associated but carries no traffic, and a watchdog does not see either: the
 * loop that retries is alive. This class judges by results instead. The owner
 * reports each success, such as an answer from the MQTT broker, and polls
 * while there is none. An error for which `is_answer()` holds is a success too: the
 * broker is reachable.
 *
 * ```cpp
 * RTC_NOINIT_ATTR zest::RetainedStorage<zest::LinkOutage> outage_storage;
 * zest::LinkRecovery recovery{outage_storage};
 *
 * if (mqtt_connected) {
 *         if (const auto outage = recovery.working(zest::uptime())) {
 *                 publish(*outage);
 *         }
 * } else {
 *         switch (recovery.poll(zest::uptime(), wifi.connected(), wifi.failures())) {
 *         case zest::LinkStep::rejoin:
 *                 (void)wifi.disconnect();
 *                 break;
 *         case zest::LinkStep::restart:
 *                 sys_reboot(SYS_REBOOT_COLD);
 *         case zest::LinkStep::none:
 *                 break;
 *         }
 * }
 * ```
 *
 * Poll only once a network is configured: a device waiting for its first
 * credentials has nothing to recover. The storage must survive a restart; if it
 * does not, restarts stay `restart_after` apart and the cause is lost.
 */
class LinkRecovery
{
      public:
	/** Continues the outage saved in @p storage, if the device restarted in one. */
	explicit LinkRecovery(RetainedStorage<LinkOutage> &storage,
			      LinkRecoveryConfig config = {}) noexcept
		: saved_{storage}, config_{config}, outage_{saved_.value_or(LinkOutage{})}
	{
	}

	/**
	 * The network works. Returns the outage this ends, unless it was over
	 * before it took a rejoin or a restart.
	 */
	std::optional<LinkOutage> working(std::chrono::milliseconds now) noexcept
	{
		std::optional<LinkOutage> ended;
		if (outage_.rejoins != 0U || outage_.restarts != 0U) {
			ended = outage_at(now);
		}
		if (outage_.restarts != 0U) {
			saved_.clear();
		}
		outage_ = LinkOutage{};
		since_.reset();
		restarting_ = false;
		return ended;
	}

	/**
	 * The network does not work. The first call after `working()` starts the
	 * outage; call it about once a minute or more until the next.
	 */
	[[nodiscard]] LinkStep poll(std::chrono::milliseconds now, bool associated,
				    const WifiFailures &failures) noexcept
	{
		if (restarting_) {
			return LinkStep::restart;
		}
		if (!since_) {
			since_ = now;
			last_rejoin_ = now;
		}
		if (failures.lost.stage != WifiFailureStage::none) {
			outage_.failures.lost = failures.lost;
		}
		if (failures.refused.stage != WifiFailureStage::none) {
			outage_.failures.refused = failures.refused;
		}
		if (now - *since_ >= restart_after()) {
			outage_.associated = associated ? 1U : 0U;
			outage_ = outage_at(now);
			++outage_.restarts;
			saved_.store(outage_);
			restarting_ = true;
			return LinkStep::restart;
		}
		if (now - last_rejoin_ >= config_.rejoin_after) {
			last_rejoin_ = now;
			outage_.associated = associated ? 1U : 0U;
			++outage_.rejoins;
			return LinkStep::rejoin;
		}
		return LinkStep::none;
	}

      private:
	[[nodiscard]] std::chrono::milliseconds restart_after() const noexcept
	{
		/* 2^10 times any sensible delay is past the maximum. */
		const auto grown = config_.restart_after *
				   (1 << std::min<std::uint32_t>(outage_.restarts, 10U));
		return std::min(grown,
				std::max(config_.maximum_restart_after, config_.restart_after));
	}

	[[nodiscard]] LinkOutage outage_at(std::chrono::milliseconds now) const noexcept
	{
		LinkOutage outage = outage_;
		if (since_) {
			outage.seconds += static_cast<std::uint32_t>(
				std::chrono::duration_cast<std::chrono::seconds>(now - *since_)
					.count());
		}
		return outage;
	}

	RetainedValue<LinkOutage> saved_;
	LinkRecoveryConfig config_;
	LinkOutage outage_;
	std::optional<std::chrono::milliseconds> since_;
	std::chrono::milliseconds last_rejoin_{};
	bool restarting_{false};
};

} /* namespace zest */
