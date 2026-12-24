/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "check.hpp"

#include <zest/home_assistant.hpp>

#include <array>

namespace ha = zest::home_assistant;

namespace
{

void test_ids_and_topics()
{
	std::array<char, 32> id{};
	CHECK_EQ(ha::make_device_id(id, "attic_c6", "a0b1c2d3e4f5").value(),
		 std::string_view{"attic_c6_d3e4f5"});
	CHECK_EQ(ha::make_device_id(id, "attic_c6", "e4f5").value(),
		 std::string_view{"attic_c6_e4f5"});
	CHECK_EQ(ha::make_device_id(id, "attic_c6", "").value(), std::string_view{"attic_c6"});

	std::array<char, 28> topic{};
	CHECK_EQ(ha::discovery_topic(topic, "dev_1", "ha").value(),
		 std::string_view{"ha/device/dev_1/config"});
	CHECK_EQ(ha::discovery_topic(topic, "dev_1").error(), zest::errors::no_buffer_space);
	CHECK_EQ(ha::concatenate(std::span<char>{}, {}).error(), zest::errors::no_buffer_space);
	std::array<char, 4> exact{};
	CHECK_EQ(ha::concatenate(exact, {"ab", "c"}).value(), std::string_view{"abc"});
	CHECK(!ha::concatenate(exact, {"ab", "cd"}).has_value());
}

void test_commands()
{
	CHECK_EQ(ha::command_name("a/set/reset", "a/set").value_or("?"), std::string_view{"reset"});
	CHECK(!ha::command_name("a/set/", "a/set"));
	CHECK(!ha::command_name("a/set", "a/set"));
	CHECK(!ha::command_name("a/settle", "a/set"));
	CHECK(!ha::command_name("b/set/x", "a/set"));

	CHECK_EQ(ha::parse_number("21.5").value_or(0.0F), 21.5F);
	CHECK_EQ(ha::parse_number("-3").value_or(0.0F), -3.0F);
	for (const std::string_view bad :
	     {"", "x", "1x", "nan", "inf", "None", "1234567890123456789012345678901234567890"}) {
		CHECK(!ha::parse_number(bad));
	}
	CHECK(!ha::parse_number(std::string_view{"1\0002", 3}));
}

void test_discovery()
{
	std::array<char, 1024> buffer{};
	ha::DiscoveryWriter discovery{buffer,
				      {.id = "dev_1",
				       .name = "Attic \"A\"",
				       .manufacturer = "DIY",
				       .software_version = "1.2.3+4"},
				      {.name = "attic"},
				      {.state = "a/state", .availability = "a/status"}};
	discovery.add({.platform = "sensor",
		       .key = "temperature",
		       .name = "Temperature",
		       .device_class = "temperature",
		       .unit = "°C",
		       .state_class = "measurement",
		       .value_key = "temperature",
		       .display_precision = 1});
	discovery.add({.platform = "number",
		       .key = "ref",
		       .category = "config",
		       .state_topic = "a/cal",
		       .value_template = "{{ value_json.r | float }}",
		       .command_topic = "a/set/ref",
		       .minimum = "-20",
		       .maximum = "80",
		       .step = "0.1",
		       .enabled = false},
		      [](zest::JsonWriter &json) { json.member("mode", "box"); });
	const auto message = discovery.finish();
	CHECK(message.has_value());
	CHECK_EQ(
		*message,
		std::string_view{
			R"({"dev":{"ids":["dev_1"],"name":"Attic \"A\"","mf":"DIY","sw":"1.2.3+4"},)"
			R"("o":{"name":"attic"},"stat_t":"a/state","avty_t":"a/status","cmps":{)"
			R"("temperature":{"p":"sensor","uniq_id":"dev_1_temperature",)"
			R"("name":"Temperature","dev_cla":"temperature","unit_of_meas":"°C",)"
			R"("stat_cla":"measurement","val_tpl":"{{ value_json.temperature }}",)"
			R"("sug_dsp_prc":1},)"
			R"("ref":{"p":"number","uniq_id":"dev_1_ref","ent_cat":"config",)"
			R"("stat_t":"a/cal","val_tpl":"{{ value_json.r | float }}",)"
			R"("cmd_t":"a/set/ref","min":-20,"max":80,"step":0.1,"en":false,)"
			R"("mode":"box"}}})"});

	std::array<char, 40> small{};
	ha::DiscoveryWriter cramped{small, {.id = "dev_1", .name = "x"}, {.name = "y"}, {}};
	CHECK_EQ(cramped.finish().error(), zest::errors::no_buffer_space);
}

} /* namespace */

int main()
{
	test_ids_and_topics();
	test_commands();
	test_discovery();
	return zest::test::summary("home_assistant");
}
