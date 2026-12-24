/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "check.hpp"

#include <zest/json_writer.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>

using namespace zest;

namespace
{

template <typename F> std::string_view write(std::span<char> buffer, F &&body)
{
	JsonWriter json{buffer};
	body(json);
	const auto text = json.finish();
	return text ? *text : std::string_view{"(failed)"};
}

void test_structure()
{
	std::array<char, 256> buffer{};
	CHECK_EQ(write(buffer,
		       [](JsonWriter &json) {
			       json.begin_object();
			       json.member("a", 1);
			       json.begin_object("b");
			       json.end_object();
			       json.begin_array("c");
			       json.value(true);
			       json.value("x");
			       json.begin_array();
			       json.end_array();
			       json.null();
			       json.end_array();
			       json.member("d", false);
			       json.end_object();
		       }),
		 std::string_view{R"({"a":1,"b":{},"c":[true,"x",[],null],"d":false})"});
}

void test_values()
{
	std::array<char, 256> buffer{};
	CHECK_EQ(write(buffer,
		       [](JsonWriter &json) {
			       json.begin_array();
			       json.value(std::numeric_limits<std::int64_t>::min());
			       json.value(std::numeric_limits<std::uint64_t>::max());
			       json.value(std::uint8_t{65});
			       json.value(std::optional<int>{});
			       json.value(std::optional<int>{-3});
			       json.value({"a", "", "b"});
			       json.raw("1e3");
			       json.end_array();
		       }),
		 std::string_view{
			 R"([-9223372036854775808,18446744073709551615,65,null,-3,"ab",1e3])"});
}

void test_escaping()
{
	std::array<char, 64> buffer{};
	CHECK_EQ(write(buffer, [](JsonWriter &json) { json.value("q\"b\\n\nu\x01°"); }),
		 std::string_view{"\"q\\\"b\\\\n\\nu\\u0001°\""});
}

void test_decimals()
{
	std::array<char, 256> buffer{};
	CHECK_EQ(write(buffer,
		       [](JsonWriter &json) {
			       json.begin_array();
			       json.decimal(31.416, 2);
			       json.decimal(-0.05, 1);
			       json.decimal(-0.04, 1);
			       json.decimal(2.0, 3);
			       json.decimal(1.999, 2);
			       json.decimal(7.5, 0);
			       json.decimal(std::numeric_limits<double>::quiet_NaN(), 1);
			       json.decimal(std::numeric_limits<double>::infinity(), 1);
			       json.decimal(1e300, 1);
			       json.end_array();
		       }),
		 std::string_view{"[31.42,-0.1,0.0,2.000,2.00,8,null,null,null]"});
	CHECK_EQ(write(buffer,
		       [](JsonWriter &json) {
			       json.begin_object();
			       json.decimal("t", std::optional<float>{21.5F}, 1);
			       json.decimal("h", std::optional<float>{}, 1);
			       json.end_object();
		       }),
		 std::string_view{R"({"t":21.5,"h":null})"});
}

/* Every buffer too small by any amount fails and leaves no partial document. */
void test_overflow()
{
	const auto body = [](JsonWriter &json) {
		json.begin_object();
		json.member("key", "va\"lue");
		json.member("n", 12345);
		json.end_object();
	};
	const std::string_view whole{R"({"key":"va\"lue","n":12345})"};
	std::array<char, 64> buffer{};
	for (std::size_t size = 0U; size <= whole.size(); ++size) {
		buffer.fill('#');
		JsonWriter json{std::span{buffer}.first(size)};
		body(json);
		CHECK_EQ(json.finish().error(), errors::no_buffer_space);
		CHECK_EQ(buffer[size], '#');
		CHECK_EQ(buffer[0], size == 0U ? '#' : '\0');
	}
	CHECK_EQ(write(std::span{buffer}.first(whole.size() + 1U), body), whole);
}

void test_unbalanced()
{
	std::array<char, 16> buffer{};
	JsonWriter json{buffer};
	json.begin_object();
	CHECK_EQ(json.finish().error(), errors::invalid_argument);
}

} /* namespace */

int main()
{
	test_structure();
	test_values();
	test_escaping();
	test_decimals();
	test_overflow();
	test_unbalanced();
	return zest::test::summary("json_writer");
}
