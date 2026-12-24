/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <zest/firmware_update.hpp>
#include <zest/ota_updater.hpp>

#include <zephyr/storage/flash_map.h>

#include <memory>
#include <new>
#include <utility>

namespace zest
{
namespace
{

std::unexpected<OtaError> failed(OtaStage stage, Error cause) noexcept
{
	return std::unexpected(OtaError{stage, cause});
}

/** Refuse an image that cannot fit before erasing anything for it. */
Result<> check_fits(std::int32_t size) noexcept
{
	const flash_area *area = nullptr;
	ZEST_TRY(check(flash_area_open(FirmwareUpdate::partition_id(ImageSlot::upload), &area)));
	const std::size_t capacity = area->fa_size;
	flash_area_close(area);
	if (static_cast<std::size_t>(size) > capacity) {
		return fail(errors::too_big);
	}
	return {};
}

} /* namespace */

OtaUpdater::OtaUpdater(Options options) noexcept
	: running_version_{std::move(options.running_version)},
	  client_{OtaClient::Options{
		  .base_url = std::move(options.base_url),
		  .timeout = options.timeout,
		  .user_agent = std::move(options.user_agent),
	  }}
{
}

OtaUpdater::Progress OtaUpdater::progress() const noexcept
{
	return {
		.state = state_.load(std::memory_order_relaxed),
		.done = done_.load(std::memory_order_relaxed),
		.total = total_.load(std::memory_order_relaxed),
	};
}

Result<OtaUpdater::Outcome, OtaError> OtaUpdater::poll() noexcept
{
	const auto carry_on = [](std::size_t, std::size_t) noexcept { return true; };
	return poll(carry_on);
}

Result<OtaUpdater::Outcome, OtaError> OtaUpdater::poll(OtaClient::Progress progress) noexcept
{
	if (state_.load(std::memory_order_relaxed) == State::pending) {
		return Outcome::staged;
	}
	state_.store(State::checking, std::memory_order_relaxed);
	const auto result = check_and_stage(progress);
	client_.close();
	done_.store(0U, std::memory_order_relaxed);
	total_.store(0U, std::memory_order_relaxed);

	State state = State::failed;
	if (result) {
		switch (*result) {
		case Outcome::current:
			state = State::current;
			break;
		case Outcome::staged:
			state = State::pending;
			break;
		case Outcome::cancelled:
			state = State::idle;
			break;
		}
	}
	state_.store(state, std::memory_order_relaxed);
	return result;
}

Result<OtaUpdater::Outcome, OtaError>
OtaUpdater::check_and_stage(OtaClient::Progress progress) noexcept
{
	const auto running = ImageVersion::parse(running_version_);
	if (!running) {
		return failed(OtaStage::running_version, running.error());
	}
	const auto manifest = client_.fetch_manifest();
	if (!manifest) {
		return std::unexpected(manifest.error());
	}
	offered_ = *manifest;
	const auto offered = offered_.image_version();
	if (!offered) {
		return failed(OtaStage::manifest_invalid, offered.error());
	}
	if (*offered <= *running) {
		return Outcome::current;
	}

	if (const auto fits = check_fits(offered_.size); !fits) {
		return failed(OtaStage::slot, fits.error());
	}
	/* Holds a flash block, which can be most of a small thread's stack. */
	const std::unique_ptr<FirmwareUpdate::Writer> writer{new (std::nothrow)
								     FirmwareUpdate::Writer};
	if (!writer) {
		return failed(OtaStage::no_memory, errors::no_memory);
	}
	if (const auto begun = writer->begin(); !begun) {
		return failed(OtaStage::slot, begun.error());
	}

	total_.store(static_cast<std::uint32_t>(offered_.size), std::memory_order_relaxed);
	state_.store(State::downloading, std::memory_order_relaxed);
	const auto write = [&writer](std::span<const std::byte> chunk, bool last) noexcept {
		return writer->write(chunk, last);
	};
	const auto report = [this, &progress](std::size_t done, std::size_t total) noexcept {
		done_.store(static_cast<std::uint32_t>(done), std::memory_order_relaxed);
		return progress(done, total);
	};
	const auto downloaded = client_.download(offered_, write, report);
	if (!downloaded) {
		return std::unexpected(downloaded.error());
	}
	if (*downloaded == OtaDownload::cancelled) {
		return Outcome::cancelled;
	}

	const auto staged = FirmwareUpdate::version(ImageSlot::upload);
	if (!staged) {
		return failed(OtaStage::image_header, staged.error());
	}
	if (*staged != *offered) {
		return failed(OtaStage::image_header, errors::bad_message);
	}
	if (const auto armed = FirmwareUpdate::request_upgrade(); !armed) {
		return failed(OtaStage::arm, armed.error());
	}
	return Outcome::staged;
}

} /* namespace zest */
