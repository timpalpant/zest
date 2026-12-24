/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "check.hpp"

#include <zest/usb_host_awake.hpp>

using zest::UsbHostPresence;

namespace
{

constexpr auto kProbe = UsbHostPresence::probe_period;
constexpr auto kPoll = UsbHostPresence::poll_period;

/** @p count silent looks. */
constexpr void silence(UsbHostPresence &host, unsigned count)
{
	for (unsigned i = 0U; i < count; ++i) {
		(void)host.look(false);
	}
}

void test_no_host_releases_after_the_first_probe()
{
	UsbHostPresence host;
	CHECK(host.holding());
	for (unsigned i = 1U; i < UsbHostPresence::probe_looks; ++i) {
		CHECK_EQ(host.look(false), kProbe);
		CHECK(host.holding());
	}
	CHECK_EQ(host.look(false), kPoll);
	CHECK(!host.holding());
	CHECK(!host.attached_at_boot());
}

void test_host_at_boot_holds_until_it_leaves()
{
	UsbHostPresence host;
	silence(host, UsbHostPresence::probe_looks - 1U);
	CHECK_EQ(host.look(true), kPoll);
	CHECK(host.attached() && host.holding() && host.attached_at_boot());

	/* A gap shorter than the limit does not count as leaving. */
	silence(host, UsbHostPresence::gone_looks - 1U);
	CHECK(host.attached());
	(void)host.look(true);
	silence(host, UsbHostPresence::gone_looks - 1U);
	CHECK(host.attached() && host.holding());
	CHECK_EQ(host.look(false), kPoll);
	CHECK(!host.attached() && !host.holding());
	CHECK(host.attached_at_boot());
}

void test_probes_again_while_nothing_is_attached()
{
	UsbHostPresence host;
	silence(host, UsbHostPresence::probe_looks);
	for (int round = 0; round < 2; ++round) {
		silence(host, UsbHostPresence::idle_looks - 1U);
		CHECK(!host.holding());
		CHECK_EQ(host.look(false), kProbe);
		CHECK(host.holding() && !host.attached());
		silence(host, UsbHostPresence::probe_looks - 1U);
		CHECK(host.holding());
		(void)host.look(false);
		CHECK(!host.holding());
	}
	/* Heard without a probe, because something else kept the chip awake. */
	(void)host.look(true);
	CHECK(host.attached() && host.holding() && !host.attached_at_boot());
}

} /* namespace */

int main()
{
	test_no_host_releases_after_the_first_probe();
	test_host_at_boot_holds_until_it_leaves();
	test_probes_again_while_nothing_is_attached();
	return zest::test::summary("usb_host_awake");
}
