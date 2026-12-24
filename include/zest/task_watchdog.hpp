/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>

#include <zephyr/device.h>
#include <zephyr/task_wdt/task_wdt.h>

#include <chrono>
#include <cstdint>

namespace zest
{

/**
 * One thread's deadline with the task watchdog.
 *
 * A value handle. A default-constructed one watches nothing and feeding it does
 * nothing, so a thread can feed its channel unconditionally whether or not the
 * watchdog came up.
 */
class TaskWatchdogChannel
{
      public:
	constexpr TaskWatchdogChannel() noexcept = default;

	/** Push the deadline one full timeout away. Safe from any thread. */
	void feed() const noexcept
	{
		if (watching()) {
			(void)task_wdt_feed(channel_);
		}
	}

	/** Stop watching. Every copy of this handle must be given up with it. */
	void remove() noexcept
	{
		if (watching()) {
			(void)task_wdt_delete(channel_);
			channel_ = -1;
		}
	}

	[[nodiscard]] constexpr bool watching() const noexcept
	{
		return channel_ >= 0;
	}
	[[nodiscard]] constexpr int channel_id() const noexcept
	{
		return channel_;
	}

      private:
	friend class TaskWatchdog;

	constexpr explicit TaskWatchdogChannel(int channel) noexcept : channel_{channel}
	{
	}

	int channel_{-1};
};

/**
 * Zephyr's task watchdog: many software deadlines over one kernel timer,
 * optionally backed by a hardware watchdog in case the timer itself stops.
 *
 * Use this to watch several threads. `WatchdogDevice` is the bare peripheral,
 * which often has a single channel and accepts none once it runs; channels here
 * come and go at any time.
 *
 * ```cpp
 * ZEST_TRY(zest::TaskWatchdog::init(DEVICE_DT_GET(DT_ALIAS(watchdog0))));
 * const auto network = zest::TaskWatchdog::add(3min);
 * ...
 * network->feed();
 * ```
 */
class TaskWatchdog
{
      public:
	/**
	 * Start the task watchdog. Call once, before the first `add()`.
	 *
	 * @p hardware is the fallback, or null for none; it needs
	 * CONFIG_TASK_WDT_HW_FALLBACK, and starts with the first channel. If this
	 * fails nothing is running, and calling it again, for instance without the
	 * fallback, is allowed.
	 */
	[[nodiscard]] static Result<> init(const struct device *hardware = nullptr) noexcept
	{
		if (running_) {
			return fail(errors::already);
		}
		if (hardware != nullptr && !device_is_ready(hardware)) {
			return fail(errors::no_device);
		}
		ZEST_TRY(check(task_wdt_init(hardware)));
		running_ = true;
		return {};
	}

	/**
	 * Watch for a missed deadline, starting now.
	 *
	 * Without a @p callback a miss cold-reboots the chip. A callback runs in
	 * interrupt context, once, and gets the channel id and @p user_data.
	 * CONFIG_TASK_WDT_CHANNELS bounds how many there can be.
	 */
	[[nodiscard]] static Result<TaskWatchdogChannel> add(std::chrono::milliseconds timeout,
							     task_wdt_callback_t callback = nullptr,
							     void *user_data = nullptr) noexcept
	{
		if (!running_) {
			return fail(errors::permission_denied);
		}
		if (timeout <= std::chrono::milliseconds::zero() || timeout.count() > UINT32_MAX) {
			return fail(errors::invalid_argument);
		}
		const auto channel = check_value(task_wdt_add(
			static_cast<std::uint32_t>(timeout.count()), callback, user_data));
		if (!channel) {
			return fail(channel.error());
		}
		return TaskWatchdogChannel{*channel};
	}

	[[nodiscard]] static bool running() noexcept
	{
		return running_;
	}

      private:
	static inline bool running_{false};
};

} /* namespace zest */
