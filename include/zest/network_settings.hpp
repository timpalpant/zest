/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>
#include <zest/function.hpp>
#include <zest/kernel.hpp>
#include <zest/settings.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>

namespace zest
{

/**
 * The Wi-Fi network and MQTT broker of a device, as stored.
 *
 * Persisted byte for byte, so its layout is a format: it changes only together
 * with `current_version`, and a record of another version is ignored.
 */
struct NetworkSettings {
	static constexpr std::uint32_t current_version = 1U;
	static constexpr std::uint16_t default_mqtt_port = 1883U;

	std::uint32_t version{current_version};
	/* NUL-terminated text; the sizes are the protocols' limits. */
	std::array<char, 33> ssid{};
	std::array<char, 65> psk{};
	std::array<char, 64> mqtt_host{};
	std::uint16_t mqtt_port{default_mqtt_port};
	std::array<char, 33> mqtt_user{};
	std::array<char, 65> mqtt_password{};

	/** View one of the text fields. */
	template <std::size_t N>
	[[nodiscard]] static std::string_view text(const std::array<char, N> &field) noexcept
	{
		return {field.data(), strnlen(field.data(), N)};
	}

	/**
	 * Set the network. An empty @p new_psk is an open one; otherwise it needs
	 * the 8 characters WPA2 asks for. Changes nothing when it fails.
	 */
	[[nodiscard]] Result<> set_wifi(std::string_view new_ssid,
					std::string_view new_psk) noexcept
	{
		if (new_ssid.empty() || new_ssid.size() >= ssid.size() ||
		    new_psk.size() >= psk.size() || (!new_psk.empty() && new_psk.size() < 8U)) {
			return fail(errors::invalid_argument);
		}
		assign(ssid, new_ssid);
		assign(psk, new_psk);
		return {};
	}

	/** Set the broker. A password needs a user. Changes nothing when it fails. */
	[[nodiscard]] Result<> set_mqtt(std::string_view host, std::uint16_t port,
					std::string_view user = {},
					std::string_view password = {}) noexcept
	{
		if (host.empty() || host.size() >= mqtt_host.size() || port == 0U ||
		    user.size() >= mqtt_user.size() || password.size() >= mqtt_password.size() ||
		    (!password.empty() && user.empty())) {
			return fail(errors::invalid_argument);
		}
		assign(mqtt_host, host);
		mqtt_port = port;
		assign(mqtt_user, user);
		assign(mqtt_password, password);
		return {};
	}

	[[nodiscard]] bool has_wifi() const noexcept
	{
		return ssid[0] != '\0';
	}
	[[nodiscard]] bool has_mqtt() const noexcept
	{
		return mqtt_host[0] != '\0';
	}

      private:
	template <std::size_t N>
	static void assign(std::array<char, N> &field, std::string_view value) noexcept
	{
		field.fill('\0');
		std::copy(value.begin(), value.end(), field.begin());
	}
};

static_assert(std::is_standard_layout_v<NetworkSettings> && sizeof(NetworkSettings) == 268U &&
		      offsetof(NetworkSettings, mqtt_port) == 166U,
	      "the stored layout of NetworkSettings has changed");

/**
 * The current `NetworkSettings`, kept in a settings subtree under "net".
 *
 * Thread-safe. Credentials live here, set over a shell or by provisioning, and
 * so stay out of the firmware image.
 */
class NetworkSettingsStore
{
      public:
	using ChangeHandler = InplaceFunction<void() noexcept, 2 * sizeof(void *)>;

	/** @p root is the application's settings subtree, up to 60 characters. */
	explicit NetworkSettingsStore(std::string_view root) noexcept : settings_{root}
	{
	}

	/**
	 * Read the stored record, initializing the settings backend if needed.
	 *
	 * Returns whether there was one. Without one, or with one in another
	 * layout, the defaults stay: no network and no broker.
	 */
	[[nodiscard]] Result<bool> load() noexcept
	{
		ZEST_TRY(settings_.init());
		const auto stored = settings_.get<NetworkSettings>(key);
		if (!stored || stored->version != NetworkSettings::current_version) {
			return false;
		}
		ScopedLock lock{mutex_};
		current_ = *stored;
		return true;
	}

	[[nodiscard]] NetworkSettings get() const noexcept
	{
		ScopedLock lock{mutex_};
		return current_;
	}

	/** Persist @p settings and use them from now on; on failure keep the old ones. */
	[[nodiscard]] Result<> save(const NetworkSettings &settings) noexcept
	{
		{
			ScopedLock lock{mutex_};
			ZEST_TRY(settings_.set(key, settings));
			current_ = settings;
		}
		if (changed_) {
			changed_();
		}
		return {};
	}

	/**
	 * Call @p handler after every `save()`, on the thread that saved: the place
	 * to ask the network thread to reconnect. Install it before sharing the
	 * store between threads.
	 */
	template <typename F> void on_change(F &&handler) noexcept
	{
		changed_ = std::forward<F>(handler);
	}

      private:
	static constexpr std::string_view key = "net";

	mutable Mutex mutex_{};
	Settings<> settings_;
	NetworkSettings current_{};
	ChangeHandler changed_{};
};

} /* namespace zest */
