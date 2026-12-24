/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

/**
 * @file
 * Shell commands that set and show a `NetworkSettingsStore`.
 *
 * Handlers rather than a registered command, so they join the application's own
 * command tree, next to its other settings:
 *
 * ```cpp
 * int cmd_wifi(const struct shell *sh, size_t argc, char **argv)
 * {
 *         return zest::shell_set_wifi(sh, {argc, argv}, store);
 * }
 * SHELL_CMD_ARG(wifi, NULL, "<ssid> [psk]", cmd_wifi, 1, 2),
 * ```
 */

#include <zest/network_settings.hpp>
#include <zest/shell.hpp>

#include <cerrno>
#include <cstdint>
#include <string_view>

namespace zest
{

namespace detail
{

[[nodiscard]] inline int shell_save(const struct shell *shell, NetworkSettingsStore &store,
				    const NetworkSettings &settings) noexcept
{
	const auto saved = store.save(settings);
	if (saved) {
		shell_print(shell, "saved");
	}
	return shell_finish(shell, saved, "save");
}

} /* namespace detail */

/** `<ssid> [psk]`; no psk means an open network. */
[[nodiscard]] inline int shell_set_wifi(const struct shell *shell, const ShellArgs &args,
					NetworkSettingsStore &store) noexcept
{
	NetworkSettings settings = store.get();
	if (args.count() > 2U || !settings.set_wifi(args[1], args[2])) {
		shell_error(shell,
			    "usage: %s <ssid> [psk]  (quote an SSID with spaces; WPA2 psk "
			    "8..64 characters, none for an open network)",
			    args[0].data());
		return -EINVAL;
	}
	return detail::shell_save(shell, store, settings);
}

/** `<host> [port] [user] [password]`; the port defaults to 1883. */
[[nodiscard]] inline int shell_set_mqtt(const struct shell *shell, const ShellArgs &args,
					NetworkSettingsStore &store) noexcept
{
	const auto port = args.has(2) ? args.integer<std::uint16_t>(2, 1U)
				      : Result<std::uint16_t>{NetworkSettings::default_mqtt_port};
	NetworkSettings settings = store.get();
	if (args.count() > 4U || !port || !settings.set_mqtt(args[1], *port, args[3], args[4])) {
		shell_error(shell, "usage: %s <host> [port] [user] [password]", args[0].data());
		return -EINVAL;
	}
	return detail::shell_save(shell, store, settings);
}

/** Print the settings, saying only whether there are passwords. */
inline int shell_show_network(const struct shell *shell, const NetworkSettingsStore &store) noexcept
{
	const NetworkSettings settings = store.get();
	if (settings.has_wifi()) {
		shell_print(shell, "wifi: \"%s\" (%s)", settings.ssid.data(),
			    settings.psk[0] != '\0' ? "psk set" : "open");
	} else {
		shell_print(shell, "wifi: not set");
	}
	if (settings.has_mqtt()) {
		shell_print(shell, "mqtt: %s:%u user \"%s\"%s", settings.mqtt_host.data(),
			    static_cast<unsigned>(settings.mqtt_port), settings.mqtt_user.data(),
			    settings.mqtt_password[0] != '\0' ? " (password set)" : "");
	} else {
		shell_print(shell, "mqtt: not set");
	}
	return 0;
}

} /* namespace zest */
