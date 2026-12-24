/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <zest/usb_host_awake.hpp>

#include <hal/usb_serial_jtag_ll.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/policy.h>

#include <atomic>

namespace zest
{
namespace
{

/*
 * Light sleep turns the peripheral's pad and clock off and can reset it, so an
 * attached host loses the port. A host sends a start-of-frame packet every
 * millisecond, which latches a raw interrupt bit that the serial driver neither
 * enables nor clears.
 */
bool heard_since_last_look() noexcept
{
	const bool heard = (usb_serial_jtag_ll_get_intraw_mask() & USB_SERIAL_JTAG_INTR_SOF) != 0U;
	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SOF);
	return heard;
}

/* Touched only by start() and then the system workqueue. */
constinit UsbHostPresence presence{};

constinit std::atomic<bool> attached{false};
constinit std::atomic<bool> holding{false};
constinit std::atomic<bool> at_boot{false};
constinit std::atomic<std::int32_t> released_ms{-1};

void look(k_work *work);
K_WORK_DELAYABLE_DEFINE(look_work, look);

void hold(bool wanted) noexcept
{
	if (wanted == holding.load(std::memory_order_relaxed)) {
		return;
	}
	if (wanted) {
		pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	} else {
		pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	}
	holding.store(wanted, std::memory_order_release);
}

void look(k_work *)
{
	const bool was_attached = presence.attached();
	const auto next = presence.look(heard_since_last_look());
	if (was_attached && !presence.attached()) {
		released_ms.store(static_cast<std::int32_t>(k_uptime_get()),
				  std::memory_order_relaxed);
	}
	attached.store(presence.attached(), std::memory_order_release);
	at_boot.store(presence.attached_at_boot(), std::memory_order_relaxed);
	hold(presence.holding());
	(void)k_work_reschedule(&look_work, K_MSEC(next.count()));
}

int start()
{
	hold(true);
	(void)heard_since_last_look();
	(void)k_work_schedule(&look_work, K_MSEC(UsbHostPresence::probe_period.count()));
	return 0;
}

} /* namespace */

UsbHostStatus usb_host_status() noexcept
{
	return {
		.attached = attached.load(std::memory_order_acquire),
		.holding = holding.load(std::memory_order_acquire),
		.attached_at_boot = at_boot.load(std::memory_order_relaxed),
		.released_ms = released_ms.load(std::memory_order_relaxed),
	};
}

/* First in POST_KERNEL: nothing can sleep before the idle thread runs. The system
 * workqueue is not up yet, but scheduling only arms a timeout. */
SYS_INIT(start, POST_KERNEL, 0);

} /* namespace zest */
