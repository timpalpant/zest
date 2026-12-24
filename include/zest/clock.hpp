/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <chrono>
#include <cstdint>

#if defined(__ZEPHYR__)
#include <zephyr/kernel.h>
#endif

namespace zest
{

#if defined(__ZEPHYR__)

/** Monotonic time since boot, as the kernel reports it. */
[[nodiscard]] inline std::chrono::milliseconds uptime() noexcept
{
	return std::chrono::milliseconds{k_uptime_get()};
}

/**
 * `uptime()` dressed as a standard clock.
 *
 * Prefer this over `std::chrono::steady_clock` on Zephyr. libstdc++ keeps both
 * standard clocks in one object file, so a single call to `steady_clock::now()`
 * drags in `system_clock::now()` too -- and that one calls `gettimeofday`, which
 * most Zephyr configurations do not provide. The result is a link failure that
 * names a function nobody called, from an object nobody asked for. This clock
 * reads the kernel's counter directly and links everywhere.
 */
struct UptimeClock {
	using rep = std::int64_t;
	using period = std::milli;
	using duration = std::chrono::milliseconds;
	using time_point = std::chrono::time_point<UptimeClock, duration>;

	/** The counter is monotonic: it does not step for wall-clock corrections. */
	static constexpr bool is_steady = true;

	[[nodiscard]] static time_point now() noexcept
	{
		return time_point{uptime()};
	}
};

/** What the timing helpers in this library use unless told otherwise. */
using DefaultClock = UptimeClock;

#else

/** What the timing helpers in this library use unless told otherwise. */
using DefaultClock = std::chrono::steady_clock;

#endif

} /* namespace zest */
