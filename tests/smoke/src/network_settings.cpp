/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <zest/network_settings.hpp>
#include <zest/network_shell.hpp>
#include <zest/settings.hpp>

#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace
{

using zest::NetworkSettings;

/* The simulated flash is a file that outlives a run. */
void forget(void *) noexcept
{
	zest::Settings<> settings{"smoke"};
	(void)settings.init();
	(void)settings.erase("net");
}
ZTEST_SUITE(zest_network_settings, nullptr, nullptr, forget, nullptr, nullptr);

ZTEST(zest_network_settings, test_validation_changes_nothing_on_failure)
{
	NetworkSettings settings;
	zassert_false(settings.has_wifi());
	zassert_true(settings.set_wifi("net", "").has_value());
	zassert_false(settings.set_wifi("other", "1234567").has_value());
	zassert_false(settings.set_wifi("", "12345678").has_value());
	zassert_false(settings.set_wifi("123456789012345678901234567890123", "").has_value());
	zassert_true(NetworkSettings::text(settings.ssid) == "net");
	zassert_false(settings.set_mqtt("host", 0).has_value());
	zassert_false(settings.set_mqtt("host", 1, "", "password").has_value());
	zassert_false(settings.has_mqtt());
	/* The longest text leaves nothing of a longer predecessor behind. */
	zassert_true(settings.set_wifi("12345678901234567890123456789012", "").has_value());
	zassert_equal(NetworkSettings::text(settings.ssid).size(), 32U);
	zassert_true(settings.set_wifi("a", "").has_value());
	zassert_true(NetworkSettings::text(settings.ssid) == "a");
}

ZTEST(zest_network_settings, test_store_round_trip)
{
	int changes = 0;
	NetworkSettings settings;
	{
		zest::NetworkSettingsStore store{"smoke"};
		store.on_change([&changes]() noexcept { ++changes; });
		zassert_false(store.load().value());
		zassert_false(store.get().has_wifi());
		zassert_equal(store.get().mqtt_port, 1883);
		zassert_true(settings.set_wifi("net", "12345678").has_value());
		zassert_true(store.save(settings).has_value());
		zassert_equal(changes, 1);
	}
	zest::NetworkSettingsStore store{"smoke"};
	zassert_true(store.load().value());
	const NetworkSettings loaded = store.get();
	zassert_mem_equal(&loaded, &settings, sizeof(settings));
}

/* Fielded devices hold this record; its bytes must keep their meaning. */
ZTEST(zest_network_settings, test_stored_format)
{
	std::array<char, 268> record{};
	record[0] = 1; /* version, little endian like the port */
	std::strcpy(&record[4], "attic wifi");
	std::strcpy(&record[37], "secret psk");
	std::strcpy(&record[102], "192.0.2.1");
	record[166] = 0x5c;
	record[167] = 0x07;
	std::strcpy(&record[168], "user");
	std::strcpy(&record[201], "password");
	const zest::Settings<> settings{"smoke"};
	zassert_true(settings.set("net", std::as_bytes(std::span{record})).has_value());

	zest::NetworkSettingsStore store{"smoke"};
	zassert_true(store.load().value());
	const NetworkSettings loaded = store.get();
	zassert_true(NetworkSettings::text(loaded.ssid) == "attic wifi");
	zassert_true(NetworkSettings::text(loaded.psk) == "secret psk");
	zassert_true(NetworkSettings::text(loaded.mqtt_host) == "192.0.2.1");
	zassert_equal(loaded.mqtt_port, 1884);
	zassert_true(NetworkSettings::text(loaded.mqtt_user) == "user");
	zassert_true(NetworkSettings::text(loaded.mqtt_password) == "password");

	/* Another version, or another size, is not this record. */
	record[0] = 2;
	zassert_true(settings.set("net", std::as_bytes(std::span{record})).has_value());
	zest::NetworkSettingsStore newer{"smoke"};
	zassert_false(newer.load().value());
	zassert_true(settings.set("net", std::string_view{"short"}).has_value());
	zassert_false(newer.load().value());
	zassert_false(newer.get().has_wifi());
}

template <std::size_t N>
int run(auto command, zest::NetworkSettingsStore &store, const char *const (&words)[N]) noexcept
{
	char *argv[N];
	for (std::size_t i = 0; i < N; ++i) {
		argv[i] = const_cast<char *>(words[i]);
	}
	return command(shell_backend_dummy_get_ptr(), zest::ShellArgs{N, argv}, store);
}

ZTEST(zest_network_settings, test_shell_commands)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	zassert_true(WAIT_FOR(shell_ready(sh), 1000000, k_msleep(1)));
	zest::NetworkSettingsStore store{"smoke"};

	zassert_equal(run(zest::shell_set_wifi, store, {"wifi"}), -EINVAL);
	zassert_equal(run(zest::shell_set_wifi, store, {"wifi", "net", "short"}), -EINVAL);
	zassert_ok(run(zest::shell_set_wifi, store, {"wifi", "my net", "12345678"}));
	zassert_equal(run(zest::shell_set_mqtt, store, {"mqtt"}), -EINVAL);
	zassert_equal(run(zest::shell_set_mqtt, store, {"mqtt", "host", "0"}), -EINVAL);
	zassert_equal(run(zest::shell_set_mqtt, store, {"mqtt", "host", "70000"}), -EINVAL);
	zassert_ok(run(zest::shell_set_mqtt, store, {"mqtt", "host"}));
	zassert_equal(store.get().mqtt_port, 1883);
	zassert_ok(run(zest::shell_set_mqtt, store, {"mqtt", "host", "1884", "me", "hunter22"}));

	zest::NetworkSettingsStore reloaded{"smoke"};
	zassert_true(reloaded.load().value());
	zassert_true(NetworkSettings::text(reloaded.get().ssid) == "my net");
	zassert_equal(reloaded.get().mqtt_port, 1884);

	shell_backend_dummy_clear_output(sh);
	zassert_ok(zest::shell_show_network(sh, reloaded));
	std::size_t size = 0U;
	const char *output = shell_backend_dummy_get_output(sh, &size);
	const std::string_view shown{output, size};
	zassert_true(shown.contains("wifi: \"my net\" (psk set)"));
	zassert_true(shown.contains("mqtt: host:1884 user \"me\" (password set)"));
	zassert_false(shown.contains("12345678"));
	zassert_false(shown.contains("hunter22"));
}

} /* namespace */
