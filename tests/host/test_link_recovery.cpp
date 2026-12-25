/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "check.hpp"

#include <zest/link_recovery.hpp>

#include <array>
#include <chrono>
#include <string_view>

using namespace zest;
using namespace std::chrono_literals;

namespace
{

using Storage = RetainedStorage<LinkOutage>;

constexpr LinkRecoveryConfig kConfig{
	.rejoin_after = 5min,
	.restart_after = 15min,
	.maximum_restart_after = 1h,
};

constexpr WifiFailures kFailures{
	.lost = {WifiFailureStage::link_lost, 1, 0, 0},
	.refused = {WifiFailureStage::association, 3, 17, 15},
};

void rejoins_then_restarts()
{
	Storage storage{};
	LinkRecovery recovery{storage, kConfig};
	CHECK(!recovery.working(1min));
	/* The outage starts at the first poll, not at the last success. */
	CHECK(recovery.poll(2min, true, {}) == LinkStep::none);
	CHECK(recovery.poll(7min - 1ms, true, {}) == LinkStep::none);
	CHECK(recovery.poll(7min, true, {}) == LinkStep::rejoin);
	CHECK(recovery.poll(7min + 1s, true, {}) == LinkStep::none);
	CHECK(recovery.poll(12min, true, {}) == LinkStep::rejoin);
	CHECK(recovery.poll(17min, false, kFailures) == LinkStep::restart);
	/* A caller that is slow to restart does not count twice. */
	CHECK(recovery.poll(18min, false, kFailures) == LinkStep::restart);

	LinkRecovery next{storage, kConfig};
	const auto outage = next.working(10s);
	CHECK(outage.has_value());
	CHECK_EQ(outage->restarts, 1U);
	CHECK_EQ(outage->rejoins, 2U);
	CHECK_EQ(outage->seconds, 900U);
	CHECK_EQ(outage->associated, 0U);
	CHECK(outage->failures.lost == kFailures.lost);
	CHECK(outage->failures.refused == kFailures.refused);
}

void short_outage_is_not_reported()
{
	Storage storage{};
	LinkRecovery recovery{storage, kConfig};
	CHECK(recovery.poll(1min, false, kFailures) == LinkStep::none);
	CHECK(!recovery.working(3min));
	/* The next outage is timed afresh. */
	CHECK(recovery.poll(10min, false, {}) == LinkStep::none);
	CHECK(recovery.poll(14min, false, {}) == LinkStep::none);
	CHECK(recovery.poll(15min, false, {}) == LinkStep::rejoin);
}

/* An access point that is off for days must not restart its devices all day. */
void restarts_grow_apart()
{
	Storage storage{};
	const std::array expected{15min, 30min, 60min, 60min};
	for (const auto wait : expected) {
		LinkRecovery recovery{storage, kConfig};
		CHECK(recovery.poll(0ms, false, {}) == LinkStep::none);
		CHECK(recovery.poll(wait - 1s, false, {}) != LinkStep::restart);
		CHECK(recovery.poll(wait, false, {}) == LinkStep::restart);
	}
	LinkRecovery recovery{storage, kConfig};
	CHECK(recovery.poll(0ms, false, {}) == LinkStep::none);
	const auto outage = recovery.working(30s);
	CHECK_EQ(outage->restarts, 4U);
	CHECK_EQ(outage->seconds, (15U + 30U + 60U + 60U) * 60U + 30U);

	/* The link came back, so the next outage starts over. */
	LinkRecovery after{storage, kConfig};
	CHECK(!after.working(1s));
	CHECK(after.poll(1min, false, {}) == LinkStep::none);
	CHECK(after.poll(16min, false, {}) == LinkStep::restart);
}

/* What was known before the restart is kept until something newer is. */
void keeps_the_cause_across_a_restart()
{
	Storage storage{};
	{
		LinkRecovery recovery{storage, kConfig};
		CHECK(recovery.poll(0ms, false, kFailures) == LinkStep::none);
		CHECK(recovery.poll(15min, false, kFailures) == LinkStep::restart);
	}
	LinkRecovery recovery{storage, kConfig};
	const WifiFailures no_address{
		.lost = {},
		.refused = {WifiFailureStage::address, 0, 0, 0},
	};
	CHECK(recovery.poll(0ms, false, no_address) == LinkStep::none);
	const auto outage = recovery.working(1min);
	CHECK(outage->failures.lost == kFailures.lost);
	CHECK(outage->failures.refused == no_address.refused);
}

void ignores_garbage_in_retained_memory()
{
	Storage storage{};
	storage.magic = 0x5a455354U;
	storage.checksum = 1U;
	storage.value.restarts = 9000U;
	LinkRecovery recovery{storage, kConfig};
	CHECK(!recovery.working(1s));
}

void writes_json()
{
	std::array<char, 256> buffer{};
	const auto text = write_link_outage(buffer, LinkOutage{.seconds = 1830,
							       .restarts = 1,
							       .rejoins = 2,
							       .associated = 1,
							       .failures = kFailures});
	CHECK_OK(text);
	CHECK(*text ==
	      std::string_view{R"({"seconds":1830,"restarts":1,"rejoins":2,"associated":true,)"
			       R"("lost":{"stage":"link_lost","status":1,"status_code":0,)"
			       R"("reason_code":0},"refused":{"stage":"association","status":3,)"
			       R"("status_code":17,"reason_code":15}})"});
	CHECK(is_answer(errors::connection_refused));
	CHECK(is_answer(errors::permission_denied));
	CHECK(!is_answer(errors::timed_out));
	std::array<char, 20> small{};
	CHECK(!write_link_outage(small, LinkOutage{}));
}

} /* namespace */

int main()
{
	rejoins_then_restarts();
	short_outage_is_not_reported();
	restarts_grow_apart();
	keeps_the_cause_across_a_restart();
	ignores_garbage_in_retained_memory();
	writes_json();
	return zest::test::summary("link_recovery");
}
