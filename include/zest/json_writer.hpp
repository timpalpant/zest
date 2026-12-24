/*
 * Copyright (c) 2026 Timothy Palpant
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include <zest/error.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace zest
{

/**
 * Writes JSON piece by piece into a caller-supplied buffer.
 *
 * For documents a `ZEST_SCHEMA` struct does not fit: members that come and go,
 * readings that may be absent, numbers with a fixed count of decimals. Text is
 * escaped, commas are placed, and printf's float support is not needed.
 *
 * Nothing is checked per call. Running out of room, or closing what was not
 * opened, makes `finish()` fail, so the calls in between need no error handling:
 *
 * ```cpp
 * zest::JsonWriter json{buffer};
 * json.begin_object();
 * json.decimal("temperature", celsius, 2); // null when the optional is empty
 * json.member("rssi", rssi);
 * json.end_object();
 * const auto text = json.finish();
 * ```
 */
class JsonWriter
{
      public:
	/** One byte of @p out is kept for a terminating NUL. */
	explicit JsonWriter(std::span<char> out) noexcept : out_{out}, ok_{!out.empty()}
	{
	}

	void begin_object() noexcept
	{
		open('{');
	}
	void begin_object(std::string_view key) noexcept
	{
		this->key(key);
		open('{');
	}
	void end_object() noexcept
	{
		close('}');
	}
	void begin_array() noexcept
	{
		open('[');
	}
	void begin_array(std::string_view key) noexcept
	{
		this->key(key);
		open('[');
	}
	void end_array() noexcept
	{
		close(']');
	}

	/** Write a member's name; a value or a container must follow. */
	void key(std::string_view name) noexcept
	{
		value(name);
		put(':');
		separate_ = false;
	}

	void value(std::string_view text) noexcept
	{
		value(std::initializer_list<std::string_view>{text});
	}
	/** Without this a string literal would convert to bool. */
	void value(const char *text) noexcept
	{
		value(std::string_view{text});
	}
	/** One string made of several parts. */
	void value(std::initializer_list<std::string_view> parts) noexcept
	{
		separate();
		put('"');
		for (const std::string_view part : parts) {
			for (const char c : part) {
				escape(c);
			}
		}
		put('"');
	}
	template <std::same_as<bool> T> void value(T flag) noexcept
	{
		separate();
		append(flag ? "true" : "false");
	}
	template <std::integral T>
		requires(!std::same_as<T, bool> && !std::same_as<T, char>)
	void value(T number) noexcept
	{
		separate();
		append_number(number);
	}
	void null() noexcept
	{
		separate();
		append("null");
	}
	/** Null when empty. */
	template <typename T> void value(const std::optional<T> &maybe) noexcept
	{
		if (maybe) {
			value(*maybe);
		} else {
			null();
		}
	}

	/**
	 * A number rounded to @p decimals places (at most 9). Null when it is
	 * not finite, which JSON cannot express, or too large to scale.
	 */
	void decimal(double number, int decimals) noexcept
	{
		decimals = std::clamp(decimals, 0, 9);
		std::int64_t divisor = 1;
		for (int i = 0; i < decimals; ++i) {
			divisor *= 10;
		}
		const double scaled = number * static_cast<double>(divisor);
		if (!(std::fabs(scaled) < 9.0e18)) { /* false for a NaN too */
			null();
			return;
		}
		const std::int64_t rounded = std::llround(scaled);
		const std::uint64_t magnitude =
			rounded < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(rounded)
				    : static_cast<std::uint64_t>(rounded);
		separate();
		if (rounded < 0) {
			put('-');
		}
		append_number(magnitude / static_cast<std::uint64_t>(divisor));
		if (decimals > 0) {
			put('.');
			std::uint64_t rest = magnitude % static_cast<std::uint64_t>(divisor);
			for (std::int64_t place = divisor / 10; place > 0; place /= 10) {
				put(static_cast<char>('0' +
						      rest / static_cast<std::uint64_t>(place)));
				rest %= static_cast<std::uint64_t>(place);
			}
		}
	}

	/** Text that already is JSON, such as a number kept as written. */
	void raw(std::string_view json) noexcept
	{
		separate();
		append(json);
	}

	template <typename T> void member(std::string_view name, const T &content) noexcept
	{
		key(name);
		value(content);
	}
	void member(std::string_view name, std::initializer_list<std::string_view> parts) noexcept
	{
		key(name);
		value(parts);
	}
	void decimal(std::string_view name, double number, int decimals) noexcept
	{
		key(name);
		decimal(number, decimals);
	}
	template <typename T>
		requires std::is_floating_point_v<T>
	void decimal(std::string_view name, const std::optional<T> &number, int decimals) noexcept
	{
		key(name);
		if (number) {
			decimal(static_cast<double>(*number), decimals);
		} else {
			null();
		}
	}

	/**
	 * The document, NUL-terminated in the buffer.
	 *
	 * `errors::no_buffer_space` if it did not fit, `errors::invalid_argument`
	 * if containers are left open or were closed too often. The buffer then
	 * holds an empty string, so a truncated document cannot be sent.
	 */
	[[nodiscard]] Result<std::string_view> finish() noexcept
	{
		if (!ok_ || depth_ != 0) {
			if (!out_.empty()) {
				out_[0] = '\0';
			}
			return fail(ok_ ? errors::invalid_argument : errors::no_buffer_space);
		}
		out_[length_] = '\0';
		return std::string_view{out_.data(), length_};
	}

      private:
	void put(char c) noexcept
	{
		if (!ok_ || length_ + 1U >= out_.size()) {
			ok_ = false;
			return;
		}
		out_[length_++] = c;
	}
	void append(std::string_view text) noexcept
	{
		if (!ok_ || text.size() >= out_.size() - length_) {
			ok_ = false;
			return;
		}
		std::copy(text.begin(), text.end(), out_.data() + length_);
		length_ += text.size();
	}
	template <typename T> void append_number(T number) noexcept
	{
		char digits[24];
		const auto written = std::to_chars(digits, digits + sizeof(digits), number);
		append({digits, static_cast<std::size_t>(written.ptr - digits)});
	}
	void escape(char c) noexcept
	{
		constexpr char kHex[] = "0123456789abcdef";
		const auto code = static_cast<unsigned char>(c);
		if (c == '"' || c == '\\') {
			put('\\');
			put(c);
		} else if (c == '\n') {
			append("\\n");
		} else if (code < 0x20U) {
			append("\\u00");
			put(kHex[code >> 4U]);
			put(kHex[code & 0x0FU]);
		} else {
			put(c); /* UTF-8 needs no escaping */
		}
	}
	/** Put a comma before anything that follows a sibling. */
	void separate() noexcept
	{
		if (separate_) {
			put(',');
		}
		separate_ = true;
	}
	void open(char bracket) noexcept
	{
		separate();
		put(bracket);
		separate_ = false;
		++depth_;
	}
	void close(char bracket) noexcept
	{
		put(bracket);
		separate_ = true;
		--depth_;
	}

	std::span<char> out_;
	std::size_t length_{0U};
	int depth_{0};
	bool separate_{false};
	bool ok_;
};

} /* namespace zest */
