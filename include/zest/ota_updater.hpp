/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

/**
 * @file
 * The usual pull update, end to end: `OtaClient` says what is on offer,
 * `FirmwareUpdate` puts it in the spare slot, and this is the policy most devices
 * want between the two.
 *
 * That policy: install a strictly newer version than the one running, check that
 * what landed carries the version the manifest promised, and arm MCUboot for a
 * trial boot. A device that wants something else --- downgrades, another slot ---
 * composes the two halves itself.
 *
 * Trust is the image signature, which MCUboot checks when it swaps. The checks
 * here only avoid spending a reboot on a download that cannot be it.
 */

#include <zest/error.hpp>
#include <zest/ota_client.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace zest
{

class OtaUpdater
{
      public:
	struct Options {
		/** The update directory, with a trailing slash. */
		std::string base_url;
		/**
		 * "major.minor.revision+build" of the running image. The default is
		 * the version this build is signed with, which, unlike the header in
		 * the primary slot, is right under every MCUboot mode.
		 */
		std::string running_version{
#if defined(CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION)
			CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION
#endif
		};
		/** Bounds one manifest fetch or one range request. */
		std::chrono::milliseconds timeout{10'000};
		/** Empty selects OtaClient's. */
		std::string user_agent{};
	};

	/** How a check ended, when it did not fail. */
	enum class Outcome : std::uint8_t {
		/** The running image is at least as new as the one offered. */
		current,
		/** A newer image is staged and armed; reboot to install it. */
		staged,
		/** The progress callback stopped the download; nothing is armed. */
		cancelled,
	};

	enum class State : std::uint8_t {
		/** No check has finished since boot, or the last one was cancelled. */
		idle,
		checking,
		downloading,
		current,
		failed,
		/** A newer image is staged; a reboot installs it. */
		pending,
	};

	struct Progress {
		State state{State::idle};
		/** Bytes of the image written so far. */
		std::uint32_t done{};
		/** Size of the image; zero outside a download. */
		std::uint32_t total{};

		[[nodiscard]] constexpr int percent() const noexcept
		{
			return total == 0U ? 0
					   : static_cast<int>(std::uint64_t{done} * 100U / total);
		}
	};

	explicit OtaUpdater(Options options) noexcept;

	OtaUpdater(const OtaUpdater &) = delete;
	OtaUpdater &operator=(const OtaUpdater &) = delete;

	/**
	 * Check once and, if a newer image is offered, stage it.
	 *
	 * Blocks for the whole download, on the stack `OtaClient` documents.
	 * @p progress is called before each chunk; feed a watchdog there, and
	 * return false to stop. No connection is left open.
	 *
	 * Rebooting is the caller's, and so is confirming the new image afterwards
	 * with `FirmwareUpdate::confirm_running_image()`: until then MCUboot puts
	 * the old one back at the next reset. Once an image is staged, further
	 * calls return `staged` without touching the network or the flash.
	 */
	[[nodiscard]] Result<Outcome, OtaError> poll(OtaClient::Progress progress) noexcept;
	[[nodiscard]] Result<Outcome, OtaError> poll() noexcept;

	/** Where the updater is. Callable from any thread. */
	[[nodiscard]] Progress progress() const noexcept;

	/**
	 * The manifest most recently fetched, all zero before the first. For the
	 * thread that calls `poll()`, its progress callback included.
	 */
	[[nodiscard]] const OtaManifest &offered() const noexcept
	{
		return offered_;
	}
	[[nodiscard]] std::string_view running_version() const noexcept
	{
		return running_version_;
	}

      private:
	[[nodiscard]] Result<Outcome, OtaError>
	check_and_stage(OtaClient::Progress progress) noexcept;

	std::string running_version_;
	OtaClient client_;
	OtaManifest offered_{};
	std::atomic<State> state_{State::idle};
	std::atomic<std::uint32_t> done_{0U};
	std::atomic<std::uint32_t> total_{0U};
};

[[nodiscard]] constexpr const char *to_string(OtaUpdater::State state) noexcept
{
	switch (state) {
	case OtaUpdater::State::idle:
		return "idle";
	case OtaUpdater::State::checking:
		return "checking";
	case OtaUpdater::State::downloading:
		return "downloading";
	case OtaUpdater::State::current:
		return "current";
	case OtaUpdater::State::failed:
		return "failed";
	case OtaUpdater::State::pending:
		return "pending reboot";
	}
	return "unknown";
}

} /* namespace zest */
