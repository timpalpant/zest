/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <zest/retry.hpp>
#include <zest/wifi_manager.hpp>

#if defined(CONFIG_WIFI_ESP32)
#include <esp_wifi.h>
#endif

#include <zephyr/net/net_ip.h>
#include <zephyr/net/wifi_mgmt.h>

#include <algorithm>
#include <cstring>

namespace zest
{
namespace
{

[[nodiscard]] wifi_security_type to_zephyr_security(WifiSecurity security) noexcept
{
	switch (security) {
	case WifiSecurity::open:
		return WIFI_SECURITY_TYPE_NONE;
	case WifiSecurity::psk:
		return WIFI_SECURITY_TYPE_PSK;
	case WifiSecurity::psk_sha256:
		return WIFI_SECURITY_TYPE_PSK_SHA256;
	case WifiSecurity::wpa3_sae:
		return WIFI_SECURITY_TYPE_SAE;
	case WifiSecurity::wpa2_enterprise:
		return WIFI_SECURITY_TYPE_EAP;
	}
	return WIFI_SECURITY_TYPE_NONE;
}

[[nodiscard]] WifiSecurity from_zephyr_security(int security) noexcept
{
	switch (security) {
	case WIFI_SECURITY_TYPE_NONE:
		return WifiSecurity::open;
	case WIFI_SECURITY_TYPE_PSK:
		return WifiSecurity::psk;
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		return WifiSecurity::psk_sha256;
	case WIFI_SECURITY_TYPE_SAE:
		return WifiSecurity::wpa3_sae;
	case WIFI_SECURITY_TYPE_EAP:
		return WifiSecurity::wpa2_enterprise;
	default:
		break;
	}
	return WifiSecurity::open;
}

[[nodiscard]] WifiBand from_zephyr_band(int band) noexcept
{
	switch (band) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		return WifiBand::band_2_4_ghz;
	case WIFI_FREQ_BAND_5_GHZ:
		return WifiBand::band_5_ghz;
	case WIFI_FREQ_BAND_6_GHZ:
		return WifiBand::band_6_ghz;
	default:
		break;
	}
	return WifiBand::any;
}

/* WifiFailure in one word. The 802.11 codes are below 256. */
[[nodiscard]] atomic_val_t pack(WifiFailureStage stage, const struct wifi_status &status) noexcept
{
	const auto word = static_cast<std::uint32_t>(stage) |
			  (static_cast<std::uint32_t>(status.status) & 0x0fU) << 4U |
			  (static_cast<std::uint32_t>(status.status_code) & 0xfffU) << 8U |
			  (static_cast<std::uint32_t>(status.reason_code) & 0xfffU) << 20U;
	return static_cast<atomic_val_t>(word);
}

[[nodiscard]] WifiFailure unpack(atomic_val_t packed) noexcept
{
	const auto word = static_cast<std::uint32_t>(packed);
	return {
		.stage = static_cast<WifiFailureStage>(word & 0x0fU),
		.status = static_cast<std::uint8_t>((word >> 4U) & 0x0fU),
		.status_code = static_cast<std::uint16_t>((word >> 8U) & 0xfffU),
		.reason_code = static_cast<std::uint16_t>((word >> 20U) & 0xfffU),
	};
}

[[nodiscard]] std::uint8_t to_zephyr_band(WifiBand band) noexcept
{
	switch (band) {
	case WifiBand::band_2_4_ghz:
		return WIFI_FREQ_BAND_2_4_GHZ;
	case WifiBand::band_5_ghz:
		return WIFI_FREQ_BAND_5_GHZ;
	case WifiBand::band_6_ghz:
		return WIFI_FREQ_BAND_6_GHZ;
	case WifiBand::any:
		break;
	}
	return WIFI_FREQ_BAND_UNKNOWN;
}

} /* namespace */

WifiManager *WifiManager::instance_ = nullptr;

WifiManager::WifiManager() noexcept : iface_{net_if_get_default()}
{
	/*
	 * One manager owns the interface's event callbacks. A second instance stays
	 * inert and reports errors::no_device rather than fighting over them.
	 */
	if (instance_ != nullptr) {
		return;
	}
	instance_ = this;

	net_mgmt_init_event_callback(&wifi_callback_, event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_COMPLETE |
					     NET_EVENT_WIFI_SCAN_RESULT | NET_EVENT_WIFI_SCAN_DONE);
	net_mgmt_add_event_callback(&wifi_callback_);

	/* Event masks can only combine events from the same management layer. */
	net_mgmt_init_event_callback(&ipv4_callback_, event_handler,
				     NET_EVENT_IPV4_DHCP_BOUND | NET_EVENT_IPV4_DHCP_STOP);
	net_mgmt_add_event_callback(&ipv4_callback_);
	callbacks_registered_ = true;
}

WifiManager::~WifiManager() noexcept
{
	if (callbacks_registered_) {
		net_mgmt_del_event_callback(&wifi_callback_);
		net_mgmt_del_event_callback(&ipv4_callback_);
	}
	if (instance_ == this) {
		instance_ = nullptr;
	}
}

bool WifiManager::owns_interface() const noexcept
{
	return instance_ == this && iface_ != nullptr;
}

bool WifiManager::ipv4_ready() const noexcept
{
	return iface_ != nullptr &&
	       net_if_ipv4_get_global_addr(iface_, NET_ADDR_PREFERRED) != nullptr;
}

void WifiManager::set_state(State state, bool notify_waiters) noexcept
{
	if (state == State::connected) {
		lost_.store(0);
		refused_.store(0);
	}
	state_.store(state);
	if (state_handler_) {
		state_handler_(state);
	}
	if (notify_waiters) {
		state_changed_.give();
	}
}

void WifiManager::event_handler(struct net_mgmt_event_callback *callback, std::uint64_t event,
				struct net_if *iface) noexcept
{
	if (instance_ != nullptr) {
		instance_->handle_event(event, iface, callback->info);
	}
}

void WifiManager::record_scan_result(const void *info) noexcept
{
	if (!scanning_ || info == nullptr || scan_count_ >= scan_results_.size()) {
		return;
	}
	const auto *entry = static_cast<const struct wifi_scan_result *>(info);

	auto &slot = scan_results_[scan_count_];
	slot = WifiScanResult{};
	const auto length = std::min<std::size_t>(entry->ssid_length, slot.ssid.size() - 1U);
	std::memcpy(slot.ssid.data(), entry->ssid, length);
	slot.ssid_length = static_cast<std::uint8_t>(length);
	std::memcpy(slot.bssid.data(), entry->mac,
		    std::min<std::size_t>(entry->mac_length, slot.bssid.size()));
	slot.security = from_zephyr_security(entry->security);
	slot.band = from_zephyr_band(entry->band);
	slot.channel = entry->channel;
	slot.rssi = static_cast<std::int8_t>(entry->rssi);
	++scan_count_;
}

void WifiManager::handle_event(std::uint64_t event, struct net_if *iface, const void *info) noexcept
{
	if (iface != iface_) {
		return;
	}

	if (event == NET_EVENT_WIFI_SCAN_RESULT) {
		record_scan_result(info);
		return;
	}
	if (event == NET_EVENT_WIFI_SCAN_DONE) {
		scan_done_.give();
		return;
	}

	if (event == NET_EVENT_WIFI_CONNECT_RESULT) {
		const auto *result = static_cast<const struct wifi_status *>(info);
		if (result != nullptr) {
			/* Association alone is not a usable connection when DHCP is
			 * enabled. Wait for DHCP_BOUND unless an address is already
			 * installed (for example, by static configuration). */
			if (result->status != 0) {
				refused_.store(pack(WifiFailureStage::association, *result));
				refusal_reported_.store(true);
				set_state(State::disconnected);
				return;
			}
			link_reported_.store(true);
			if (!IS_ENABLED(CONFIG_NET_DHCPV4) && ipv4_ready()) {
				set_state(State::connected);
			}
		}
	} else if (event == NET_EVENT_IPV4_DHCP_BOUND) {
		link_reported_.store(true);
		set_state(State::connected);
	} else if (event == NET_EVENT_WIFI_DISCONNECT_RESULT ||
		   event == NET_EVENT_WIFI_DISCONNECT_COMPLETE ||
		   event == NET_EVENT_IPV4_DHCP_STOP) {
		const auto *result = event == NET_EVENT_WIFI_DISCONNECT_RESULT
					     ? static_cast<const struct wifi_status *>(info)
					     : nullptr;
		if (result != nullptr && result->disconn_reason != WIFI_REASON_DISCONN_SUCCESS &&
		    result->disconn_reason != WIFI_REASON_DISCONN_USER_REQUEST) {
			lost_.store(pack(WifiFailureStage::link_lost, *result));
		}
		set_state(State::disconnected);
	}
}

Result<WifiManager::ConnectionInfo> WifiManager::connect(const Credentials &credentials,
							 std::chrono::milliseconds timeout) noexcept
{
	if (!owns_interface()) {
		return fail(errors::no_device);
	}
	if (credentials.ssid.empty() || credentials.ssid.size() > 32U ||
	    credentials.password.size() > 64U) {
		return fail(errors::invalid_argument);
	}
	/* Refuse a contradictory pairing rather than reinterpreting it. */
	if (credentials.security == WifiSecurity::open && !credentials.password.empty()) {
		return fail(errors::invalid_argument);
	}
	if (credentials.security != WifiSecurity::open && credentials.password.empty()) {
		return fail(errors::invalid_argument);
	}
	if (!credentials.bssid.empty() && credentials.bssid.size() != 6U) {
		return fail(errors::invalid_argument);
	}
	if (timeout <= std::chrono::milliseconds::zero()) {
		return fail(errors::timed_out);
	}

	ScopedLock lock{mutex_};
	if (connected()) {
		return addresses();
	}

	std::ranges::fill(ssid_, 0U);
	std::ranges::fill(password_, 0U);
	std::ranges::copy(credentials.ssid, ssid_.begin());
	std::ranges::copy(credentials.password, password_.begin());

	struct wifi_connect_req_params params{};
	params.ssid = ssid_.data();
	params.ssid_length = static_cast<std::uint8_t>(credentials.ssid.size());
	params.channel = credentials.channel == 0U ? WIFI_CHANNEL_ANY : credentials.channel;
	params.security = to_zephyr_security(credentials.security);
	params.band = to_zephyr_band(credentials.band);
	if (credentials.security != WifiSecurity::open) {
		params.psk = password_.data();
		params.psk_length = static_cast<std::uint8_t>(credentials.password.size());
	}
	if (!credentials.bssid.empty()) {
		std::ranges::copy(credentials.bssid, bssid_.begin());
		std::memcpy(params.bssid, bssid_.data(), bssid_.size());
	}

	const auto deadline = uptime() + timeout;
	RetryPolicy retry{{
		.maximum_attempts = 0U,
		.initial_delay = std::chrono::seconds{1},
		.maximum_delay = std::chrono::seconds{5},
		.multiplier_percent = 200U,
		.jitter_percent = 20U,
	}};

	for (;;) {
		/*
		 * An address on the interface is the ground truth. A DHCP-bound
		 * notification can be lost if the net management event queue backs
		 * up, which would otherwise strand the wait below on a signal that
		 * never comes and waste the whole timeout.
		 */
		const auto remaining = deadline - uptime();
		if (remaining <= std::chrono::milliseconds::zero()) {
			abandon_attempt();
			return fail(errors::timed_out);
		}

		/*
		 * A failed association can be followed by another disconnect
		 * notification. Drain it before the next attempt; a stale event that
		 * arrives afterwards merely causes an early retry rather than
		 * escaping as a false terminal failure.
		 */
		state_changed_.reset();
		/* Report the transition without waking our own wait below. Only a
		 * driver/network event may complete this attempt. */
		set_state(State::connecting, false);

		/* An address that is already there --- static, or a lease the last
		 * network left behind --- says nothing about this attempt, so then
		 * the driver has to report the link too. */
		link_reported_.store(false);
		refusal_reported_.store(false);
		const bool had_address = ipv4_ready();

		const int rc = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_, &params, sizeof(params));
		if (rc != 0 && rc != -EALREADY) {
			set_state(State::disconnected);
			return fail(rc);
		}
		if (rc == -EALREADY) {
			link_reported_.store(true); /* up already: no event will say so */
		}

		/* Events provide prompt wakeups, but the address installed on the
		 * interface remains the source of truth. Recheck it periodically so
		 * a dropped or driver-specific DHCP notification cannot strand this
		 * call until its full timeout. A polling timeout is not an association
		 * failure and must not cause another connect request. */
		constexpr auto poll_interval = std::chrono::milliseconds{250};
		for (;;) {
			/* The address table is authoritative. Some drivers install the
			 * DHCP lease before (or without) delivering DHCP_BOUND to this
			 * callback, so requiring both signals can strand a usable link. */
			if (ipv4_ready() && (!had_address || link_reported_.load())) {
				set_state(State::connected, false);
				return addresses();
			}
			if (state() == State::disconnected) {
				break;
			}

			const auto wait_remaining = deadline - uptime();
			if (wait_remaining <= std::chrono::milliseconds::zero()) {
				abandon_attempt();
				return fail(errors::timed_out);
			}
			(void)state_changed_.take(std::min(poll_interval, wait_remaining));
		}

		/* Some drivers own an optional reconnect loop. A failed connect result
		 * can therefore leave another association running in the background.
		 * WIFI_DISCONNECT is the portable way to cancel that driver activity
		 * before WifiManager applies its own retry policy. Drivers that are
		 * already idle may reject the request; that is the desired state, so the
		 * result is intentionally ignored. */
		(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_, nullptr, 0);

		const auto before_retry = deadline - uptime();
		if (before_retry <= std::chrono::milliseconds::zero()) {
			set_state(State::disconnected);
			return fail(errors::timed_out);
		}
		/* Unlimited attempts, so failure() always yields a delay; be explicit. */
		const auto delay = retry.failure().value_or(std::chrono::seconds{5});
		sleep_for(std::min(delay, before_retry));
	}
}

void WifiManager::abandon_attempt() noexcept
{
	if (net_if_oper_state(iface_) == NET_IF_OPER_UP) {
		refused_.store(pack(WifiFailureStage::address, {}));
	} else if (!refusal_reported_.load()) {
		struct wifi_status silent{};
		silent.conn_status = WIFI_STATUS_CONN_TIMEOUT;
		refused_.store(pack(WifiFailureStage::association, silent));
	}
	/* A driver may keep retrying after its connect result. Use the
	 * generic disconnect request to leave the interface quiescent when
	 * this manager gives up. */
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_, nullptr, 0);
	set_state(State::disconnected);
}

WifiFailures WifiManager::failures() const noexcept
{
	return {.lost = unpack(lost_.load()), .refused = unpack(refused_.load())};
}

Result<> WifiManager::request_disconnect() noexcept
{
	if (!owns_interface()) {
		return fail(errors::no_device);
	}
	return check(net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_, nullptr, 0));
}

Result<> WifiManager::disconnect(std::chrono::milliseconds timeout) noexcept
{
	if (!owns_interface()) {
		return fail(errors::no_device);
	}

	ScopedLock lock{mutex_};
	if (state() == State::disconnected) {
		return {};
	}

	const State before = state();
	const auto deadline = uptime() + timeout;
	state_changed_.reset();
	/* Report the transition without waking our own wait below. */
	set_state(State::disconnecting, false);
	if (const int rc = net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_, nullptr, 0); rc != 0) {
		/* Refused, so nothing changed --- unless an event said otherwise. */
		if (state() == State::disconnecting) {
			set_state(before, false);
		}
		return fail(rc);
	}

	/* Any event signals the semaphore; only the state says it is over. */
	while (state() != State::disconnected) {
		const auto remaining = deadline - uptime();
		if (remaining <= std::chrono::milliseconds::zero() ||
		    !state_changed_.take(remaining)) {
			return state() == State::disconnected ? Result<>{}
							      : fail(errors::timed_out);
		}
	}
	return {};
}

Result<std::span<const WifiScanResult>>
WifiManager::scan(std::span<WifiScanResult> results, std::chrono::milliseconds timeout) noexcept
{
	if (!owns_interface()) {
		return fail(errors::no_device);
	}
	if (results.empty()) {
		return fail(errors::invalid_argument);
	}

	ScopedLock lock{mutex_};
	scan_results_ = results;
	scan_count_ = 0U;
	scan_done_.reset();
	scanning_ = true;

	const int rc = net_mgmt(NET_REQUEST_WIFI_SCAN, iface_, nullptr, 0);
	if (rc != 0) {
		scanning_ = false;
		scan_results_ = {};
		return fail(rc);
	}

	const bool completed = scan_done_.take(timeout).has_value();
	scanning_ = false;
	const auto found = scan_count_;
	scan_results_ = {};

	if (!completed) {
		return fail(errors::timed_out);
	}
	return std::span<const WifiScanResult>{results.data(), found};
}

Result<> WifiManager::set_power_save(bool enabled) noexcept
{
	if (!owns_interface()) {
		return fail(errors::no_device);
	}

	struct wifi_ps_params params{};
	params.enabled = enabled ? WIFI_PS_ENABLED : WIFI_PS_DISABLED;
	params.type = WIFI_PS_PARAM_STATE;
	return check(net_mgmt(NET_REQUEST_WIFI_PS, iface_, &params, sizeof(params)));
}

WifiManager::ConnectionInfo WifiManager::addresses() const noexcept
{
	ConnectionInfo result{};
	result.state = state();
	if (iface_ == nullptr) {
		return result;
	}

	const struct net_in_addr *address = net_if_ipv4_get_global_addr(iface_, NET_ADDR_PREFERRED);
	if (address != nullptr) {
		const struct net_in_addr netmask = net_if_ipv4_get_netmask_by_addr(iface_, address);
		net_addr_ntop(AF_INET, address, result.address.data(), result.address.size());
		net_addr_ntop(AF_INET, &netmask, result.netmask.data(), result.netmask.size());
	}
	const struct net_in_addr gateway = net_if_ipv4_get_gw(iface_);
	net_addr_ntop(AF_INET, &gateway, result.gateway.data(), result.gateway.size());
	return result;
}

WifiManager::ConnectionInfo WifiManager::status() const noexcept
{
	ConnectionInfo result = addresses();
	if (const auto heard = signal(); heard) {
		result.rssi = heard->rssi;
		result.channel = heard->channel;
	}
	return result;
}

Result<WifiSignal> WifiManager::signal() const noexcept
{
	if (iface_ == nullptr) {
		return fail(errors::no_device);
	}
	if (!connected()) {
		return fail(errors::not_connected);
	}
#if defined(CONFIG_WIFI_ESP32)
	/* The driver's own status request makes several more calls and ignores
	 * whether this one worked. */
	wifi_ap_record_t ap{};
	if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
		return fail(errors::not_connected);
	}
	return WifiSignal{.rssi = ap.rssi, .channel = ap.primary};
#else
	struct wifi_iface_status status{};
	ZEST_TRY(check(net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface_, &status, sizeof(status))));
	return WifiSignal{
		.rssi = static_cast<std::int8_t>(status.rssi),
		.channel = static_cast<std::uint8_t>(status.channel),
	};
#endif
}

WifiManager::State WifiManager::state() const noexcept
{
	return state_.load();
}

const char *to_string(WifiManager::State state) noexcept
{
	switch (state) {
	case WifiManager::State::disconnected:
		return "disconnected";
	case WifiManager::State::connecting:
		return "connecting";
	case WifiManager::State::connected:
		return "connected";
	case WifiManager::State::disconnecting:
		return "disconnecting";
	}
	return "unknown";
}

const char *to_string(WifiSecurity security) noexcept
{
	switch (security) {
	case WifiSecurity::open:
		return "open";
	case WifiSecurity::psk:
		return "WPA2-PSK";
	case WifiSecurity::psk_sha256:
		return "WPA2-PSK-SHA256";
	case WifiSecurity::wpa3_sae:
		return "WPA3-SAE";
	case WifiSecurity::wpa2_enterprise:
		return "WPA2-Enterprise";
	}
	return "unknown";
}

} /* namespace zest */
