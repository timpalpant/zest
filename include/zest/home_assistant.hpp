/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

/**
 * @file
 * Home Assistant's MQTT conventions: topics, device ids and device discovery.
 *
 * Text in, text out: nothing here sends anything, so it runs on the host. Pair it
 * with `MqttSession`: publish the discovery message, retained, from the connected
 * handler, and give the connection a will on the availability topic.
 *
 * Discovery is a single message on `<prefix>/device/<id>/config` that describes
 * the device and all its entities, with Home Assistant's abbreviated keys.
 */

#include <zest/error.hpp>
#include <zest/json_writer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>

namespace zest::home_assistant
{

/** The payloads an availability topic carries unless configured otherwise. */
inline constexpr std::string_view online = "online";
inline constexpr std::string_view offline = "offline";
inline constexpr std::string_view default_prefix = "homeassistant";
/** Home Assistant publishes `online` here after a restart: send discovery again. */
inline constexpr std::string_view status_topic = "homeassistant/status";

/** Join @p parts into @p out, NUL-terminated; an error, not a cut, if too long. */
[[nodiscard]] inline Result<std::string_view>
concatenate(std::span<char> out, std::initializer_list<std::string_view> parts) noexcept
{
	std::size_t length = 0U;
	for (const std::string_view part : parts) {
		if (part.size() >= out.size() - length || out.empty()) {
			return fail(errors::no_buffer_space);
		}
		std::copy(part.begin(), part.end(), out.data() + length);
		length += part.size();
	}
	if (out.empty()) {
		return fail(errors::no_buffer_space);
	}
	out[length] = '\0';
	return std::string_view{out.data(), length};
}

/**
 * "<name>_<last six digits>" from a hexadecimal hardware id such as
 * `DeviceIdentity::read_hex()` gives, or just the name without one.
 */
[[nodiscard]] inline Result<std::string_view>
make_device_id(std::span<char> out, std::string_view name, std::string_view hardware_hex) noexcept
{
	if (hardware_hex.empty()) {
		return concatenate(out, {name});
	}
	const std::size_t digits = std::min<std::size_t>(hardware_hex.size(), 6U);
	return concatenate(out, {name, "_", hardware_hex.substr(hardware_hex.size() - digits)});
}

/** "<prefix>/device/<device_id>/config". */
[[nodiscard]] inline Result<std::string_view>
discovery_topic(std::span<char> out, std::string_view device_id,
		std::string_view prefix = default_prefix) noexcept
{
	return concatenate(out, {prefix, "/device/", device_id, "/config"});
}

/** The `<name>` of a message on "<base>/<name>", if the topic is one of those. */
[[nodiscard]] constexpr std::optional<std::string_view> command_name(std::string_view topic,
								     std::string_view base) noexcept
{
	if (base.empty() || topic.size() <= base.size() + 1U || !topic.starts_with(base) ||
	    topic[base.size()] != '/') {
		return std::nullopt;
	}
	return topic.substr(base.size() + 1U);
}

/** A finite number that is the whole payload, as a number entity sends it. */
[[nodiscard]] inline std::optional<float> parse_number(std::string_view payload) noexcept
{
	std::array<char, 32> text{};
	if (payload.empty() || payload.size() >= text.size()) {
		return std::nullopt;
	}
	std::copy(payload.begin(), payload.end(), text.begin());
	char *end = nullptr;
	const float value = std::strtof(text.data(), &end);
	if (end != text.data() + payload.size() || !std::isfinite(value)) {
		return std::nullopt;
	}
	return value;
}

/** What Home Assistant shows about the device. Empty fields are left out. */
struct Device {
	/** Also the prefix of every entity's unique id, so it must never change. */
	std::string_view id;
	std::string_view name;
	std::string_view manufacturer{};
	std::string_view model{};
	std::string_view software_version{};
	std::string_view hardware_version{};
	std::string_view configuration_url{};
};

/** Which program wrote the message, for Home Assistant's log. */
struct Origin {
	std::string_view name;
	std::string_view software_version{};
};

/** Topics every entity uses unless it names its own. */
struct SharedTopics {
	std::string_view state{};
	std::string_view availability{};
};

/** One entity. Empty fields are left out. */
struct Entity {
	/** "sensor", "binary_sensor", "number", "button", "switch", ... */
	std::string_view platform;
	/** Names the entity within the device; its unique id is `<device id>_<key>`. */
	std::string_view key;
	std::string_view name{};
	std::string_view device_class{};
	std::string_view unit{};
	std::string_view state_class{};
	std::string_view icon{};
	/** "config" or "diagnostic". */
	std::string_view category{};
	std::string_view state_topic{};
	/** Read this member of the JSON on the state topic. */
	std::string_view value_key{};
	/** A template instead of `value_key`. */
	std::string_view value_template{};
	std::string_view command_topic{};
	/** Limits of a number, as text so they appear as written: "0.1". */
	std::string_view minimum{};
	std::string_view maximum{};
	std::string_view step{};
	/** Decimals to show; negative leaves it to Home Assistant. */
	int display_precision{-1};
	/** False adds the entity disabled, to be enabled by hand. */
	bool enabled{true};
};

/**
 * Builds a device-discovery message.
 *
 * ```cpp
 * ha::DiscoveryWriter discovery{buffer, device, origin, {.state = state, .availability = status}};
 * discovery.add({.platform = "sensor", .key = "temperature", .name = "Temperature",
 *                .device_class = "temperature", .unit = "°C", .state_class = "measurement",
 *                .value_key = "temperature"});
 * const auto message = discovery.finish();
 * ```
 *
 * As with `JsonWriter`, only `finish()` can fail.
 */
class DiscoveryWriter
{
      public:
	DiscoveryWriter(std::span<char> out, const Device &device, const Origin &origin,
			const SharedTopics &topics) noexcept
		: json_{out}, device_id_{device.id}
	{
		json_.begin_object();
		json_.begin_object("dev");
		json_.begin_array("ids");
		json_.value(device.id);
		json_.end_array();
		text("name", device.name);
		text("mf", device.manufacturer);
		text("mdl", device.model);
		text("sw", device.software_version);
		text("hw", device.hardware_version);
		text("cu", device.configuration_url);
		json_.end_object();
		json_.begin_object("o");
		text("name", origin.name);
		text("sw", origin.software_version);
		json_.end_object();
		text("stat_t", topics.state);
		text("avty_t", topics.availability);
		json_.begin_object("cmps");
	}

	void add(const Entity &entity) noexcept
	{
		add(entity, [](JsonWriter &) noexcept {});
	}

	/** @p extra writes members this has no field for, such as a select's options. */
	template <typename F> void add(const Entity &entity, F &&extra) noexcept
	{
		json_.begin_object(entity.key);
		json_.member("p", entity.platform);
		json_.member("uniq_id", {device_id_, "_", entity.key});
		text("name", entity.name);
		text("dev_cla", entity.device_class);
		text("unit_of_meas", entity.unit);
		text("stat_cla", entity.state_class);
		text("ic", entity.icon);
		text("ent_cat", entity.category);
		text("stat_t", entity.state_topic);
		if (!entity.value_template.empty()) {
			text("val_tpl", entity.value_template);
		} else if (!entity.value_key.empty()) {
			json_.member("val_tpl", {"{{ value_json.", entity.value_key, " }}"});
		}
		text("cmd_t", entity.command_topic);
		number("min", entity.minimum);
		number("max", entity.maximum);
		number("step", entity.step);
		if (entity.display_precision >= 0) {
			json_.member("sug_dsp_prc", entity.display_precision);
		}
		if (!entity.enabled) {
			json_.member("en", false);
		}
		extra(json_);
		json_.end_object();
	}

	/** The message, or `errors::no_buffer_space`. Call once. */
	[[nodiscard]] Result<std::string_view> finish() noexcept
	{
		json_.end_object();
		json_.end_object();
		return json_.finish();
	}

      private:
	void text(std::string_view key, std::string_view value) noexcept
	{
		if (!value.empty()) {
			json_.member(key, value);
		}
	}
	void number(std::string_view key, std::string_view value) noexcept
	{
		if (!value.empty()) {
			json_.key(key);
			json_.raw(value);
		}
	}

	JsonWriter json_;
	std::string_view device_id_;
};

} /* namespace zest::home_assistant */
