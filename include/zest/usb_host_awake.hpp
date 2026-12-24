/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <chrono>
#include <cstdint>

namespace zest
{

/**
 * Decides when a sleeping chip must stay awake for its USB host.
 *
 * Fed with whether the host was heard since the last look, it answers whether to
 * hold sleep off and when to look again. It holds from the start, because after
 * deep sleep a host takes a few hundred milliseconds to enumerate the port again,
 * and probes now and then while nothing is attached, because a host plugged into a
 * sleeping chip cannot enumerate it at all.
 */
class UsbHostPresence
{
      public:
	static constexpr std::chrono::milliseconds probe_period{100};
	static constexpr std::chrono::milliseconds poll_period{1000};
	/** Silent looks that end a probe. */
	static constexpr unsigned probe_looks = 5U;
	/** Silent looks after which an attached host is gone. */
	static constexpr unsigned gone_looks = 3U;
	/** Silent looks between probes. */
	static constexpr unsigned idle_looks = 30U;

	/** Record a look and return the time until the next one. */
	constexpr std::chrono::milliseconds look(bool heard) noexcept
	{
		if (heard) {
			at_boot_ = at_boot_ || first_probe_;
			attached_ = true;
			holding_ = true;
			end_probe();
			return poll_period;
		}
		++silent_;
		if (probing_) {
			if (silent_ < probe_looks) {
				return probe_period;
			}
			holding_ = false;
			end_probe();
		} else if (attached_) {
			if (silent_ >= gone_looks) {
				attached_ = false;
				holding_ = false;
				silent_ = 0U;
			}
		} else if (silent_ >= idle_looks) {
			probing_ = true;
			holding_ = true;
			silent_ = 0U;
			return probe_period;
		}
		return poll_period;
	}

	/** Whether sleep must be held off: a host is attached, or might be. */
	[[nodiscard]] constexpr bool holding() const noexcept
	{
		return holding_;
	}
	[[nodiscard]] constexpr bool attached() const noexcept
	{
		return attached_;
	}
	/** Whether the first probe found a host. */
	[[nodiscard]] constexpr bool attached_at_boot() const noexcept
	{
		return at_boot_;
	}

      private:
	constexpr void end_probe() noexcept
	{
		probing_ = false;
		first_probe_ = false;
		silent_ = 0U;
	}

	unsigned silent_{0U};
	bool probing_{true};
	bool first_probe_{true};
	bool holding_{true};
	bool attached_{false};
	bool at_boot_{false};
};

/** What CONFIG_ZEST_USB_HOST_AWAKE has seen. */
struct UsbHostStatus {
	bool attached{};
	/** Sleep is held off, for a host or while probing for one. */
	bool holding{};
	bool attached_at_boot{};
	/** Uptime when the last host went away; negative if none has. */
	std::int32_t released_ms{-1};
};

/**
 * With CONFIG_ZEST_USB_HOST_AWAKE, a USB host on the chip's USB Serial/JTAG port
 * keeps it out of light sleep, starting before the application does: there is
 * nothing to call. Deep sleep is the application's, which asks here first.
 *
 * A host is recognized by its start-of-frame packets, so a charger or power bank
 * does not count.
 */
[[nodiscard]] UsbHostStatus usb_host_status() noexcept;

} /* namespace zest */
