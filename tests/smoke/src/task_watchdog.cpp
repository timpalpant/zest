/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <zest/kernel.hpp>
#include <zest/task_watchdog.hpp>

#include <zephyr/ztest.h>

#include <atomic>
#include <chrono>

namespace
{

using namespace std::chrono_literals;

ZTEST_SUITE(zest_task_watchdog, nullptr, nullptr, nullptr, nullptr, nullptr);

std::atomic<int> missed{0};

void on_miss(int, void *user_data)
{
	static_cast<std::atomic<int> *>(user_data)->fetch_add(1);
}

/* One test: the watchdog can only be started once. */
ZTEST(zest_task_watchdog, test_feeding_prevents_a_miss)
{
	zest::TaskWatchdogChannel unset;
	zassert_false(unset.watching());
	unset.feed();
	unset.remove();

	zassert_equal(zest::TaskWatchdog::add(1s).error(), zest::errors::permission_denied);
	zassert_true(zest::TaskWatchdog::init().has_value());
	zassert_equal(zest::TaskWatchdog::init().error(), zest::errors::already);
	zassert_false(zest::TaskWatchdog::add(0ms).has_value());

	auto fed = zest::TaskWatchdog::add(300ms, on_miss, &missed);
	zassert_true(fed.has_value());
	auto removed = zest::TaskWatchdog::add(200ms, on_miss, &missed);
	zassert_true(removed.has_value());
	zassert_false(zest::TaskWatchdog::add(1s).has_value()); /* only two channels */
	removed->remove();
	zassert_false(removed->watching());

	for (int i = 0; i < 10; ++i) {
		zest::sleep_for(100ms);
		fed->feed();
	}
	zassert_equal(missed.load(), 0);
	zest::sleep_for(500ms);
	zassert_equal(missed.load(), 1);
	fed->remove();
}

} /* namespace */
